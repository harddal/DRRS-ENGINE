#include "Game/Behavior/Classes/MountedCannonBehavior.h"

#include "Engine/Engine.h"
#include "Engine/Renderer/DecalManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Sound/SoundManager.h"
#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Game/Components/DamageReceiverComponent.h"
#include "Game/Components/Faction.h"
#include "Game/Explosion.h"
#include "Game/GameplaySystem.h"
#include "Game/Player/CameraFX.h"
#include "Game/Player/PlayerController.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

#undef max
#undef min

using namespace irr::core;
using namespace SPK;
using namespace SPK::IRR;

namespace
{
    // Shells in flight at once. ~1.6 rounds a second over a ~1 s flight is two
    // or three; the oldest is reused past this, which never shows.
    const size_t kShellPool = 8;

    // Blast flashes alive at once (each ~180 ms).
    const size_t kLightPool   = 3;
    const float  kLightTime   = 180.0f;   // ms
    const float  kLightRadius = 12.0f;

    // Counter-recoil: how fast the kick and the slide run out, seconds. The
    // recoil itself is instant; the gun runs back out over ~3 time constants.
    const float kKickTau  = 0.09f;
    const float kSlideTau = 0.08f;
    const float kFlushTau = 0.35f;

    // NPC transforms sit at the feet: the proximity fuze measures to the chest.
    const float kTargetCentreHeight = 1.0f;
}

MountedCannonBehavior::MountedCannonBehavior()
{
    // --- The gun as a whole: heavy, slow, and it elevates like flak --------
    m_yawRange         = 70.0f;
    m_pitchUp          = 60.0f;
    m_pitchDown        = 12.0f;
    m_turnRate         = 75.0f;

    m_fireRate         = 1.6f;     // rounds a second, the barrels taking turns
    m_damage           = 60;       // the direct hit, on top of the blast
    m_spread           = 0.35f;
    m_range            = 300.0f;

    // The breech is 1.04 m behind the pivot; the gunner stands just clear.
    m_operatorDistance = 1.55f;

    // puckle_1718.glb as re-pivoted (pivot under the receiver, between the
    // barrels; 0.16 scale): bores at x +-0.105, y 0.469, muzzles at z 1.865.
    m_muzzleOffset     = vector3df(0.105f, 0.469f, 1.90f);
    m_ejectOffset      = vector3df(0.36f, 0.40f, -0.25f);
    m_fireSound        = "content/sound/weapon/flak/fire";
    m_tracerEvery      = 1;        // unused: the shell is its own tracer

    // ~15 rounds (~9 s at the full rate) from cold to lockout; it takes ~5 s
    // to come back from there.
    m_heatPerShot      = 0.07f;
    m_coolRate         = 0.2f;
    m_coolDelay        = 0.8f;
    m_overheatReset    = 0.4f;

    // The barrels leave the receiver at z -0.07 and run to the muzzle. The
    // bore mask keeps the ammo box, sight and feed chute (same buffers, same
    // Z span) cold.
    m_barrelZMin       = -0.07f;
    m_barrelZMax       = 1.865f;
    m_boreX            = 0.105f;
    m_boreY            = 0.469f;
    m_boreRadius       = 0.05f;

    // The breech cylinder (split_glb_part.py "breech_wheel": the only buffers
    // wholly behind z -0.65) turns a sixth — one chamber — per round, about
    // the bore, slower and heavier than the Lewis pan.
    m_drumStep         = 60.0f;
    m_drumAxis         = vector3df(0.0f, 0.0f, 1.0f);
    m_drumBehindZ      = -0.65f;
    m_drumEase         = 12.0f;
}

std::vector<BehaviorProperty> MountedCannonBehavior::getProperties()
{
    std::vector<BehaviorProperty> props = MountedGunBehavior::getProperties();
    const std::vector<BehaviorProperty> own = {
        { "shellSpeed",      BehaviorPropType::FLOAT, &m_shellSpeed      },
        { "shellGravity",    BehaviorPropType::FLOAT, &m_shellGravity    },
        { "fuseRange",       BehaviorPropType::FLOAT, &m_fuseRange       },
        { "armDistance",     BehaviorPropType::FLOAT, &m_armDistance     },
        { "proximityRadius", BehaviorPropType::FLOAT, &m_proximityRadius },
        { "blastRadius",     BehaviorPropType::FLOAT, &m_blastRadius     },
        { "blastDamage",     BehaviorPropType::INT,   &m_blastDamage     },
        { "blastForce",      BehaviorPropType::FLOAT, &m_blastForce      },
        { "recoilPitch",     BehaviorPropType::FLOAT, &m_recoilPitch     },
        { "recoilSlide",     BehaviorPropType::FLOAT, &m_recoilSlide     },
        { "heatFlush",       BehaviorPropType::FLOAT, &m_heatFlush       },
        { "barrelRecoil",    BehaviorPropType::FLOAT, &m_barrelRecoil    },
        { "feedStep",        BehaviorPropType::FLOAT, &m_feedStep        },
        { "springSquash",    BehaviorPropType::FLOAT, &m_springSquash    },
        { "leverFlick",      BehaviorPropType::FLOAT, &m_leverFlick      },
    };
    props.insert(props.end(), own.begin(), own.end());
    return props;
}

// ---------------------------------------------------------------------------
// Lifetime
// ---------------------------------------------------------------------------

void MountedCannonBehavior::init(anax::Entity& entity)
{
    MountedGunBehavior::init(entity);   // warms m_fireSound's variants

    m_basePosition = entity.hasComponent<TransformComponent>()
        ? entity.getComponent<TransformComponent>().position
        : vector3df(0.0f, 0.0f, 0.0f);

    m_nextBarrel = 0;
    m_flush[0]   = m_flush[1] = 0.0f;
    m_slide      = 0.0f;
    m_slideLive  = false;

    SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/effect/explosion1.wav", true);
    SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/effect/explosion2.wav", true);
    SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/grenade_launcher/bounce.wav", true);

    ParticleManager::Get()->precache("explosion",       "content/particle/explosion.psys");
    ParticleManager::Get()->precache("explosion_smoke", "content/particle/explosion_smoke.psys");
}

void MountedCannonBehavior::destroy(anax::Entity& entity)
{
    // Never leave the gun parked mid-recoil.
    if (m_slideLive && entity.isValid() && entity.hasComponent<TransformComponent>())
        entity.getComponent<TransformComponent>().position = m_basePosition;
    m_slide     = 0.0f;
    m_slideLive = false;

    MountedGunBehavior::destroy(entity);
    m_fxLeft.destroy();
    destroyParts();

    // Grabbed root nodes: remove() + drop() is safe in any teardown order.
    for (Shell& s : m_shells)
    {
        if (!s.glow) continue;
        RenderManager::Get()->unregisterLDREffectNode(s.glow);
        s.glow->remove();
        s.glow->drop();
    }
    m_shells.clear();

    for (BlastLight& l : m_lights)
    {
        if (!l.node) continue;
        l.node->remove();
        l.node->drop();
    }
    m_lights.clear();
}

// ---------------------------------------------------------------------------
// Effects
// ---------------------------------------------------------------------------

void MountedCannonBehavior::buildEffects(irr::scene::IAnimatedMeshSceneNode* node)
{
    WeaponEffectsDesc fx;
    fx.muzzleJointName      = "";
    fx.muzzleFallbackOffset = m_muzzleOffset;
    fx.flashColor           = irr::video::SColor(255, 255, 190, 110);
    fx.flashSize            = 1.6f;
    fx.flashSizeVariance    = 0.2f;
    fx.flashDuration        = 70.0f;
    fx.lightColor           = irr::video::SColorf(1.0f, 0.7f, 0.3f);
    fx.lightRadius          = 9.0f;

    // The LMG's cones, every round and much bigger: a cannon's flash is a
    // fireball out of the mouth, not a star.
    fx.flashMeshes[0]        = "content/mesh/effect/muzzle_meshes/muzzlemesh.glb";
    fx.flashMeshTextures[0]  = "content/mesh/effect/muzzle_meshes/textures/muzzle2_emissive.png";
    fx.flashMeshes[1]        = "content/mesh/effect/muzzle_meshes/muzzlemesh_1.glb";
    fx.flashMeshTextures[1]  = "content/mesh/effect/muzzle_meshes/textures/muzzle1_emissive.png";
    fx.flashMeshCount        = 2;
    fx.flashMeshRotation     = vector3df(0.0f, 180.0f, 0.0f);   // the barrels run down +Z
    fx.flashMeshSize         = 1.3f;
    fx.flashMeshStretch      = 2.2f;
    fx.flashMeshSizeVariance = 0.2f;
    fx.flashMeshDuration     = 60.0f;
    fx.flashMeshGapMin       = 1;
    fx.flashMeshGapMax       = 1;

    fx.tracerPoolSize       = 0;   // the shell glows its own way to the target

    // Big brass: a 65 mm case. 1.6 rounds a second over a 10 s casing life is
    // eight a side.
    fx.shellMesh            = "content/mesh/prop/shells/shellmedium.obj";   // the bottlenecked rifle case, scaled up
    fx.shellEjectJoint      = nullptr;
    fx.shellPoolSize        = 12;
    fx.impactParticle       = "spark";
    fx.impactDecal          = nullptr;   // a dud leaves a dent, not a bullet hole

    m_fx.init(node, fx);

    fx.muzzleFallbackOffset.X = -fx.muzzleFallbackOffset.X;
    m_fxLeft.init(node, fx);

    buildParts(node);
}

float MountedCannonBehavior::shownHeat(int side) const
{
    // The shader's ramp is already deep red by 0.3, and a cannon heats in big
    // steps: shown linearly, two rounds painted the barrels red. The curve
    // holds the glow back early (2 rounds ~0.03, half heat ~0.33) and still
    // reaches white at the lockout.
    const float flush = m_flush[side & 1];
    return std::min(1.0f, powf(m_heat, 1.6f) + m_heatFlush * flush * flush);
}

// ---------------------------------------------------------------------------
// Update
// ---------------------------------------------------------------------------

void MountedCannonBehavior::update(anax::Entity& entity, float dt)
{
    // Seat, traverse, trigger (fire() below), heat, the breech.
    MountedGunBehavior::update(entity, dt);

    if (!entity.hasComponent<TransformComponent>())
        return;
    auto& tc = entity.getComponent<TransformComponent>();

    const float s = dt / 1000.0f;
    m_kickPitch *= expf(-s / kKickTau);
    m_slide     *= expf(-s / kSlideTau);
    m_flush[0]  *= expf(-s / kFlushTau);
    m_flush[1]  *= expf(-s / kFlushTau);

    updateParts(dt);

    // Back along the bore as the gun points NOW (the base just set it).
    if (m_slide > 1.0e-4f)
    {
        matrix4 r;
        r.setRotationDegrees(tc.rotation);
        vector3df forward(0.0f, 0.0f, 1.0f);
        r.rotateVect(forward);
        tc.position = m_basePosition - forward * m_slide;
        m_slideLive = true;
    }
    else if (m_slideLive)
    {
        // Run out: home exactly, and stop writing the position at all.
        m_slide     = 0.0f;
        tc.position = m_basePosition;
        m_slideLive = false;
    }
}

void MountedCannonBehavior::persist(anax::Entity& entity, float dt)
{
    MountedGunBehavior::persist(entity, dt);   // m_fx

    if (m_fxReady)
        m_fxLeft.update(dt);

    // Shells keep flying after the gunner lets go.
    stepShells(entity, dt);
    updateLights(dt);
}

// ---------------------------------------------------------------------------
// One round
// ---------------------------------------------------------------------------

void MountedCannonBehavior::fire(anax::Entity& entity)
{
    auto& mc = entity.getComponent<MeshComponent>();

    // The pose as drawn this frame, kick included, so the shell leaves the
    // barrel the player can see.
    mc.node->updateAbsolutePosition();
    const matrix4& W = mc.node->getAbsoluteTransformation();

    const int side = m_nextBarrel;
    m_nextBarrel ^= 1;
    WeaponEffects& fx = (side == 0) ? m_fx : m_fxLeft;
    const float sideSign = (side == 0) ? 1.0f : -1.0f;

    const vector3df muzzle = fx.muzzleWorldPosition();

    vector3df forward(0.0f, 0.0f, 1.0f), right(1.0f, 0.0f, 0.0f), up(0.0f, 1.0f, 0.0f);
    W.rotateVect(forward); forward.normalize();
    W.rotateVect(right);   right.normalize();
    W.rotateVect(up);      up.normalize();

    // Uniform over the cone's disc; a hot barrel throws wider, as on the Lewis.
    const float spreadDeg = m_spread * (1.0f + 0.75f * m_heat);
    const float r     = tanf(degToRad(spreadDeg)) * sqrtf(Engine::Get()->rng()->getFloat(0.0f, 1.0f));
    const float theta = Engine::Get()->rng()->getFloat(0.0f, 2.0f * PI);
    const vector3df dir = (forward + right * (r * cosf(theta)) + up * (r * sinf(theta))).normalize();

    // --- The shell ----------------------------------------------------------
    if (Shell* shell = acquireShell())
    {
        shell->pos       = muzzle;
        shell->vel       = dir * m_shellSpeed;
        shell->travelled = 0.0f;
        shell->active    = true;
        if (shell->glow)
        {
            shell->glow->setPosition(muzzle);
            shell->glow->setVisible(true);
        }
    }

    // --- Theatre ----------------------------------------------------------------
    fx.muzzleFlash();

    // Smoke out of the mouth, blown forward.
    const uint32_t smoke = ParticleManager::Get()->spawn("spark_smoke", irr2spk(muzzle + forward * 0.3f));
    if (smoke)
    {
        ParticleManager::Get()->setEmitterDirection(smoke, forward);
        ParticleManager::Get()->setScale(smoke, 0.9f);
    }

    // The case out of this barrel's side of the receiver, outward and down.
    {
        vector3df port(m_ejectOffset.X * sideSign, m_ejectOffset.Y, m_ejectOffset.Z);
        W.transformVect(port);

        const float j = Engine::Get()->rng()->getFloat(0.85f, 1.15f);
        const vector3df vel = (right * (1.4f * sideSign) + up * 0.6f - forward * 0.5f) * j;
        fx.spawnShellAt(port, W.getRotationDegrees(), vel, vector3df(3.5f, 3.5f, 4.5f));   // shellmedium 20x59 mm -> ~70x270 mm
    }

    g_CameraFX.addRecoil(-1.4f, Engine::Get()->rng()->getFloat(-0.3f, 0.3f));
    g_CameraFX.addShake(1.2f, 220.0f);
    g_CameraFX.addFovKick(-1.2f);

    SoundManager::Get()->sound()->playRandomized2D(m_fireSound.c_str(), 0.04f, 4, 0.9f, "mounted_cannon_fire");

    // --- The gun ------------------------------------------------------------------
    m_kickPitch  -= m_recoilPitch;   // pitch positive is DOWN: the barrels jump up
    m_slide       = m_recoilSlide;
    m_flush[side] = 1.0f;
    m_drumTarget += m_drumStep;
    kickParts(side);

    m_sinceShot = 0.0f;
    if (m_heatPerShot > 0.0f)
    {
        m_heat = std::min(1.0f, m_heat + m_heatPerShot);
        if (m_heat >= 1.0f && !m_overheated)
            onOverheat(entity);
    }
}

// ---------------------------------------------------------------------------
// Shells in flight
// ---------------------------------------------------------------------------

MountedCannonBehavior::Shell* MountedCannonBehavior::acquireShell()
{
    if (m_shells.empty())
    {
        m_shells.resize(kShellPool);
        auto* tex = RenderManager::Get()->driver()->getTexture("content/texture/particle/flare_01.png");
        for (Shell& s : m_shells)
        {
            s.glow = RenderManager::Get()->sceneManager()->addBillboardSceneNode(
                nullptr, dimension2df(0.55f, 0.55f));
            if (!s.glow) continue;
            s.glow->grab();
            s.glow->setMaterialFlag(irr::video::EMF_LIGHTING, false);
            s.glow->setMaterialFlag(irr::video::EMF_ZWRITE_ENABLE, false);
            s.glow->setMaterialFlag(irr::video::EMF_BLEND_OPERATION, true);
            s.glow->setMaterialType(irr::video::EMT_TRANSPARENT_ADD_COLOR);
            s.glow->setMaterialTexture(0, tex);
            // ADD_COLOR reads the vertex colours, never the material's.
            s.glow->setColor(irr::video::SColor(255, 255, 185, 100));
            s.glow->setVisible(false);
            RenderManager::Get()->registerLDREffectNode(s.glow);
        }
    }

    for (Shell& s : m_shells)
        if (!s.active)
            return &s;

    // All in flight: the one that has gone furthest gives way.
    Shell* oldest = &m_shells[0];
    for (Shell& s : m_shells)
        if (s.travelled > oldest->travelled)
            oldest = &s;
    return oldest;
}

void MountedCannonBehavior::stepShells(anax::Entity& gun, float dt)
{
    bool any = false;
    for (const Shell& s : m_shells)
        any = any || s.active;
    if (!any)
        return;

    // The gun is hidden for the casts, as for the Lewis's rounds: the first
    // step starts at the mouth of the barrel.
    irr::scene::ISceneNode* gunNode = nullptr;
    if (gun.isValid() && gun.hasComponent<MeshComponent>())
        gunNode = gun.getComponent<MeshComponent>().node;
    const bool wasVisible = gunNode && gunNode->isVisible();
    if (gunNode) gunNode->setVisible(false);

    auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
    const float t = dt / 1000.0f;

    for (Shell& s : m_shells)
    {
        if (!s.active)
            continue;

        vector3df step = s.vel * t;
        float     len  = step.getLength();

        // The fuze runs out partway along this step: stop there.
        bool fuzeOut = false;
        if (s.travelled + len >= m_fuseRange && len > 0.0f)
        {
            step   *= (m_fuseRange - s.travelled) / len;
            len     = m_fuseRange - s.travelled;
            fuzeOut = true;
        }

        const vector3df from = s.pos;
        const vector3df to   = s.pos + step;
        const bool armed = s.travelled + len >= m_armDistance;

        // --- Contact ----------------------------------------------------------
        const RaycastResultData hit = RenderManager::Get()->raycastWorldPosition(from, to, true);
        float hitAlong = hit.hit ? (hit.point - from).getLength() : len;

        // --- Proximity fuze: anything hostile to the player the step passes ----
        // close by, before anything it would strike.
        if (armed && m_proximityRadius > 0.0f && player.isValid() && len > 1.0e-4f)
        {
            const vector3df axis = step / len;
            float bestAlong = hitAlong;
            bool  found     = false;

            for (auto& other : WorldManager::Get()->managerSystem()->getEntities())
            {
                if (!other.isValid() || !other.hasComponent<TransformComponent>()) continue;
                if (!other.hasComponent<DescriptorComponent>()) continue;
                if (!other.getComponent<DescriptorComponent>().isAlive) continue;
                if (!isHostile(player, other)) continue;

                const vector3df centre = other.getComponent<TransformComponent>().getPosition()
                                       + vector3df(0.0f, kTargetCentreHeight, 0.0f);
                const float along = clamp((centre - from).dotProduct(axis), 0.0f, len);
                if (along >= bestAlong) continue;
                if ((from + axis * along - centre).getLength() > m_proximityRadius) continue;

                bestAlong = along;
                found     = true;
            }

            if (found)
            {
                s.travelled += bestAlong;
                detonate(s, from + axis * bestAlong, vector3df(0.0f, 0.0f, 0.0f), nullptr);
                continue;
            }
        }

        if (hit.hit)
        {
            s.travelled += hitAlong;
            detonate(s, hit.point, hit.normal, hit.node);
            continue;
        }

        s.pos        = to;
        s.travelled += len;
        s.vel.Y     -= m_shellGravity * t;

        if (fuzeOut)
        {
            detonate(s, s.pos, vector3df(0.0f, 0.0f, 0.0f), nullptr);
            continue;
        }

        if (s.glow)
            s.glow->setPosition(s.pos);
    }

    if (gunNode) gunNode->setVisible(wasVisible);
}

void MountedCannonBehavior::detonate(Shell& shell, const vector3df& at, const vector3df& normal,
                                     irr::scene::ISceneNode* struck)
{
    shell.active = false;
    if (shell.glow)
        shell.glow->setVisible(false);

    vector3df dir = shell.vel;
    dir.normalize();
    const bool armed = shell.travelled >= m_armDistance;

    // --- The direct hit -----------------------------------------------------
    // World geometry first: an unset node id reads as 0, and 0 is a valid
    // entity id.
    bool hitEntity = false;
    if (struck && !RenderManager::isWorldGeometryNode(struck))
    {
        auto& target = WorldManager::Get()->managerSystem()->getEntityByID(struck->getID());
        if (target.isValid() && target.hasComponent<DescriptorComponent>())
        {
            auto& desc = target.getComponent<DescriptorComponent>();
            if (desc.type == ET_STATIC || desc.type == ET_DYNAMIC)
            {
                const HIT_RESULT result = WorldManager::Get()->gameplaySystem()->damageEntity(
                    desc.id, static_cast<unsigned int>(std::max(0, m_damage)), DAMAGE_TYPE::DEFAULT,
                    DamageContext::fromImpact(at, normal, dir));

                // Kills count for the gunner's skills, as the Lewis's do.
                if (g_PlayerController)
                    if (auto* weapons = g_PlayerController->weaponController())
                        if (auto* hands = weapons->weapon(WEAP_NONE))
                            hands->registerHitFeedback(result);

                hitEntity = target.hasComponent<DamageReceiverComponent>();
            }
        }
    }

    spdlog::debug("MountedCannon: shell {} at ({:.1f}, {:.1f}, {:.1f}) after {:.1f} m{}",
                  armed ? (struck ? "burst" : "airburst") : "dud", at.X, at.Y, at.Z, shell.travelled,
                  hitEntity ? ", direct hit" : "");

    if (!armed)
    {
        // A dud: it hits like a thrown anvil and does not go off.
        if (struck && !hitEntity)
            m_fx.impact(at, normal);
        SoundManager::Get()->sound()->play3D("content/sound/weapon/grenade_launcher/bounce.wav", at,
                                             false, false, true, 0, 0.8f);
        return;
    }

    // --- The blast ----------------------------------------------------------
    // Off the surface a touch, so the splash's line to a target is not
    // starting inside the wall it struck.
    Explosion::Params blast;
    blast.epicentre = at + normal * 0.15f;
    blast.radius    = m_blastRadius;
    blast.damage    = m_blastDamage;
    blast.force     = m_blastForce;
    Explosion::blast(blast);

    // Explosion::blast() scorches only the floor under the burst: a shell
    // that struck a wall or a ceiling marks it too.
    if (struck && normal.Y < 0.5f)
        RenderManager::Get()->decals()->spawn(at, normal, 2.2f,
            "content/texture/decal/scorch/Burn Mark 4.png", 60.0f, DECAL_GENERIC, struck);

    // In the open air the classic flak burst: a hanging black puff.
    if (!struck)
    {
        const uint32_t puff = ParticleManager::Get()->spawn("explosion_smoke", irr2spk(at));
        if (puff)
            ParticleManager::Get()->setScale(puff, 0.8f);
    }

    flashLight(blast.epicentre);
}

// ---------------------------------------------------------------------------
// Blast light
// ---------------------------------------------------------------------------

void MountedCannonBehavior::flashLight(const vector3df& at)
{
    BlastLight* slot = nullptr;
    for (BlastLight& l : m_lights)
        if (!l.active) { slot = &l; break; }
    if (!slot && m_lights.size() < kLightPool)
    {
        m_lights.emplace_back();
        slot = &m_lights.back();
    }
    if (!slot)
    {
        // All lit: the oldest goes again from here.
        slot = &m_lights[0];
        for (BlastLight& l : m_lights)
            if (l.time > slot->time) slot = &l;
    }

    if (!slot->node)
    {
        slot->node = RenderManager::Get()->sceneManager()->addLightSceneNode(
            nullptr, at, irr::video::SColorf(1.0f, 0.7f, 0.35f), kLightRadius);
        if (!slot->node)
            return;
        slot->node->grab();
    }

    slot->node->setPosition(at + vector3df(0.0f, 0.5f, 0.0f));
    slot->node->setRadius(kLightRadius);
    slot->node->setVisible(true);
    slot->time   = 0.0f;
    slot->active = true;
}

void MountedCannonBehavior::updateLights(float dt)
{
    for (BlastLight& l : m_lights)
    {
        if (!l.active || !l.node)
            continue;

        l.time += dt;
        if (l.time >= kLightTime)
        {
            l.node->setVisible(false);
            l.active = false;
            continue;
        }

        // A hot flash that dies fast.
        float fade = 1.0f - l.time / kLightTime;
        fade *= fade;
        l.node->getLightData().DiffuseColor = irr::video::SColorf(1.0f * fade, 0.7f * fade, 0.35f * fade);
    }
}

// ---------------------------------------------------------------------------
// Moving parts
// ---------------------------------------------------------------------------

void MountedCannonBehavior::buildParts(irr::scene::IAnimatedMeshSceneNode* gun)
{
    using namespace irr::scene;

    destroyParts();

    IAnimatedMesh* mesh = gun ? gun->getMesh() : nullptr;
    if (!mesh)
        return;

    // Gun-local, as GltfImport leaves puckle_1718.glb: x and y as the file's
    // composed coordinates, z mirrored. Each box holds its part's node (cut by
    // split_glb_part.py) and nothing else; a buffer is taken only if it lies
    // WHOLLY inside, so the big merged buffers round them never are.
    auto box = [](float x0, float y0, float z0, float x1, float y1, float z1)
    {
        return aabbox3df(vector3df(x0, y0, z0), vector3df(x1, y1, z1));
    };

    const float kBarrelTau = 0.10f;   // run-out after the recoil
    const float kSpringTau = 0.12f;
    const float kLeverTau  = 0.14f;

    m_parts = {
        // The barrels: pivot at the origin, so the copies' object space is the
        // gun's and the bore mask and the heat span still line up.
        { "barrel_r",    box( 0.03f,  0.39f, -0.09f,   0.18f,  0.55f,  1.88f),
          vector3df(0.0f, 0.0f, 0.0f), vector3df(0.0f, 0.0f, -1.0f),
          PartMotion::Slide,  0, true,  &m_barrelRecoil, kBarrelTau },
        { "barrel_l",    box(-0.18f,  0.39f, -0.09f,  -0.03f,  0.55f,  1.88f),
          vector3df(0.0f, 0.0f, 0.0f), vector3df(0.0f, 0.0f, -1.0f),
          PartMotion::Slide,  1, true,  &m_barrelRecoil, kBarrelTau },

        // The feed drum turns about its own cage, along the bore.
        { "feed_drum",   box(-0.34f, -0.30f,  0.30f,   0.03f,  0.07f,  0.68f),
          vector3df(-0.1535f, -0.1105f, 0.5f), vector3df(0.0f, 0.0f, 1.0f),
          PartMotion::Spin,  -1, false, &m_feedStep, 0.0f },

        // The spring squashes toward its housing end, at the back (z -0.485);
        // the nut on its free front end rides back with it.
        { "spring_coil", box(-0.15f,  0.57f, -0.50f,  -0.045f, 0.68f, -0.22f),
          vector3df(-0.0965f, 0.625f, -0.485f), vector3df(0.0f, 0.0f, 1.0f),
          PartMotion::Squash, 1, false, &m_springSquash, kSpringTau },

        // The lever turns on its cross pin; -X throws the tip back.
        { "lever",       box(-0.04f,  0.59f, -0.55f,   0.045f, 0.75f, -0.48f),
          vector3df(0.0f, 0.626f, -0.5135f), vector3df(-1.0f, 0.0f, 0.0f),
          PartMotion::Spin,  -1, false, &m_leverFlick, kLeverTau },
    };

    for (Part& part : m_parts)
    {
        std::vector<irr::u32> bufs;
        for (irr::u32 i = 0; i < mesh->getMeshBufferCount(); ++i)
            if (mesh->getMeshBuffer(i)->getBoundingBox().isFullInside(part.select))
                bufs.push_back(i);

        if (!bufs.empty())
            part.node = detachBuffers(gun, bufs, part.pivot);

        if (!part.node)
            spdlog::warn("MountedCannon: no buffer for moving part '{}' - it stays still "
                         "(was puckle_1718.glb re-cut?)", part.name);
        else
            spdlog::debug("MountedCannon: moving part '{}' = {} buffer(s)", part.name, bufs.size());
    }
}

void MountedCannonBehavior::kickParts(int side)
{
    for (Part& part : m_parts)
    {
        if (!part.node || (part.side >= 0 && part.side != side))
            continue;

        if (part.tau > 0.0f)
            part.shown = *part.amount;   // instant: recoil is faster than a frame
        else
            part.owed += *part.amount;
    }
}

void MountedCannonBehavior::updateParts(float dt)
{
    const float s = dt / 1000.0f;

    BarrelHeatShaderCallback::BoreMask bore;
    bore.x      = m_boreX;
    bore.y      = m_boreY;
    bore.radius = m_boreRadius;
    const float right = shownHeat(0);
    const float left  = shownHeat(1);

    for (Part& part : m_parts)
    {
        if (!part.node)
            continue;

        if (part.tau > 0.0f)
        {
            part.shown *= expf(-s / part.tau);
        }
        else
        {
            // Indexing: ease to the owed angle, a heavy clunk round rather
            // than a snap (~0.1 s), and keep both small.
            part.shown += (part.owed - part.shown) * (1.0f - expf(-10.0f * s));
            if (part.owed >= 360.0f)
            {
                part.owed  -= 360.0f;
                part.shown -= 360.0f;
            }
        }

        switch (part.motion)
        {
        case PartMotion::Slide:
            part.node->setPosition(part.pivot + part.axis * part.shown);
            break;
        case PartMotion::Spin:
            part.node->setRotation(part.axis * part.shown);
            break;
        case PartMotion::Squash:
        {
            const float k = std::min(0.9f, std::max(0.0f, part.shown));
            part.node->setScale(vector3df(1.0f, 1.0f, 1.0f) - part.axis * k);
            break;
        }
        }

        if (part.heats)
            for (irr::u32 m = 0; m < part.node->getMaterialCount(); ++m)
                BarrelHeatShaderCallback::writeMaterialHeat(part.node->getMaterial(m), right,
                                                            m_barrelZMin, m_barrelZMax, true, left, bore);
    }
}

void MountedCannonBehavior::destroyParts()
{
    // Grabbed children of the gun: remove() is a no-op if it already went.
    for (Part& part : m_parts)
    {
        if (!part.node) continue;
        part.node->remove();
        part.node->drop();
        part.node = nullptr;
    }
    m_parts.clear();
}
