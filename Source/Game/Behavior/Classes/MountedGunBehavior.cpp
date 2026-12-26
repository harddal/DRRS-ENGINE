#include "Game/Behavior/Classes/MountedGunBehavior.h"

#include "Engine/Engine.h"
#include "Engine/Input/InputManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Sound/SoundManager.h"
#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/CameraComponent.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Game/Components/DamageReceiverComponent.h"
#include "Game/Components/InteractionComponent.h"
#include "Game/GameplaySystem.h"
#include "Game/Player/CameraFX.h"
#include "Game/Player/PlayerController.h"
#include "Game/Player/Weapon/WaterBallistics.h"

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
    // Move 'current' toward 'target' by at most maxStep. Both are relative to
    // the rest pose and clamped well inside +/-180, so no wrapping is needed.
    float approach(float current, float target, float maxStep)
    {
        const float delta = target - current;
        if (fabsf(delta) <= maxStep) return target;
        return current + (delta > 0.0f ? maxStep : -maxStep);
    }

    // How far beyond the stand position the gunner may end up (pushed by a
    // prop, an explosion's shove) before the gun lets go of them.
    const float kMaxGunnerDrift = 1.25f;

    // Below this horizontal distance from the bore, the point under the
    // crosshair says nothing useful about where to aim — the player is looking
    // at the floor in front of the gun — so the view direction is used instead.
    const float kMinAimDistance = 1.5f;
}

// ---------------------------------------------------------------------------
// Lifetime
// ---------------------------------------------------------------------------

void MountedGunBehavior::init(anax::Entity& entity)
{
    m_baseRotation = entity.hasComponent<TransformComponent>()
        ? entity.getComponent<TransformComponent>().rotation
        : vector3df(0.0f, 0.0f, 0.0f);

    m_yaw          = 0.0f;
    m_pitch        = 0.0f;
    m_mounted      = false;
    m_useLatched   = false;
    m_fireCooldown = 0.0f;
    m_fxReady      = false;

    m_heat           = 0.0f;
    m_overheated     = false;
    m_drumAngle      = 0.0f;
    m_drumTarget     = 0.0f;
    m_sinceShot      = 1.0e9f;
    m_triggerWasDown = false;

    SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/cock_rifle.wav",  true);
    SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/unequip.wav",     true);
    SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/dryfire.wav",     true);
    SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/effect/sizzle_short.wav", true);

    // Warm the fire variants (base1.wav, base2.wav, ... as playRandomized2D
    // scans them, else the plain base.wav) so the first burst doesn't hitch
    // on a disk load. Same source cache the variant scan uses.
    for (int i = 1;; i++)
    {
        const std::string variant = m_fireSound + std::to_string(i) + ".wav";
        FILE* f = fopen(variant.c_str(), "rb");
        if (!f)
        {
            if (i == 1)
                SoundManager::Get()->sound()->addSoundSourceFromFile((m_fireSound + ".wav").c_str(), true);
            break;
        }
        fclose(f);
        SoundManager::Get()->sound()->addSoundSourceFromFile(variant.c_str(), true);
    }

    ParticleManager::Get()->precache("spark_smoke", "content/particle/spark_smoke.psys");
}

void MountedGunBehavior::destroy(anax::Entity& entity)
{
    // Never leave the player seated on a gun that no longer exists: the
    // controller would keep the view clamped and the weapon holstered forever.
    if (m_mounted)
        release(false);

    m_fx.destroy();
    m_fxReady = false;

    // remove() is a no-op if the gun node already went and unlinked it; our
    // own reference keeps the node alive until this drop().
    if (m_drumNode)
    {
        m_drumNode->remove();
        m_drumNode->drop();
        m_drumNode = nullptr;
    }
}

void MountedGunBehavior::onLogicSignal(anax::Entity& entity)
{
    m_enabled = !m_enabled;

    if (!m_enabled && m_mounted)
        release(true);
}

// ---------------------------------------------------------------------------
// Seat
// ---------------------------------------------------------------------------

matrix4 MountedGunBehavior::baseMatrix() const
{
    matrix4 m;
    m.setRotationDegrees(m_baseRotation);
    return m;
}

bool MountedGunBehavior::tryMount(anax::Entity& entity)
{
    if (!g_PlayerController || !entity.hasComponent<TransformComponent>())
        return false;

    const auto& tc = entity.getComponent<TransformComponent>();

    // The rest facing, in the camera's angle convention (yaw 0 = +Z, pitch
    // positive = down).
    vector3df forward(0.0f, 0.0f, 1.0f);
    baseMatrix().rotateVect(forward);
    forward.normalize();

    PlayerMount seat;
    seat.yawCenter   = radToDeg(atan2f(forward.X, forward.Z));
    seat.pitchCenter = radToDeg(-asinf(clamp(forward.Y, -1.0f, 1.0f)));
    seat.yawRange    = m_yawRange;
    seat.pitchUp     = m_pitchUp;
    seat.pitchDown   = m_pitchDown;

    vector3df flat(forward.X, 0.0f, forward.Z);
    if (flat.getLengthSQ() < 1.0e-6f)
        flat = vector3df(0.0f, 0.0f, 1.0f);   // a gun pointing straight up: stand anywhere sensible
    flat.normalize();

    // Only from behind, as in HL2. Taken from the muzzle end, the walk to the
    // stand position would go straight through the gun, or pin the player
    // against whatever the gun is mounted on.
    auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
    if (player.isValid() && player.hasComponent<TransformComponent>())
    {
        const vector3df toPlayer = player.getComponent<TransformComponent>().getPosition() - tc.getPosition();
        if (toPlayer.X * flat.X + toPlayer.Z * flat.Z > 0.0f)
            return false;
    }

    if (m_operatorDistance > 0.0f)
    {
        const vector3df stand = tc.getPosition() - flat * m_operatorDistance;
        seat.standX   = stand.X;
        seat.standZ   = stand.Z;
        seat.hasStand = true;
    }

    if (!g_PlayerController->mount(seat, this))
        return false;

    m_mounted      = true;
    m_useLatched   = true;    // the press that took the gun is still down
    m_fireCooldown = 0.0f;

    SoundManager::Get()->sound()->play3D("content/sound/weapon/cock_rifle.wav", tc.getPosition(),
                                         false, false, true, 0, 0.8f);
    return true;
}

void MountedGunBehavior::release(bool playSound)
{
    if (g_PlayerController)
        g_PlayerController->dismount(this);   // no-op if the seat is someone else's now

    m_mounted    = false;
    m_useLatched = false;

    if (playSound)
        SoundManager::Get()->sound()->playRandomized2D("content/sound/weapon/unequip", 0.04f, 2, 0.7f);
}

// ---------------------------------------------------------------------------
// Aim
// ---------------------------------------------------------------------------

bool MountedGunBehavior::desiredAim(anax::Entity& entity, float& outYaw, float& outPitch)
{
    auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
    if (!player.isValid() || !player.hasComponent<CameraComponent>())
        return false;

    auto* camera = player.getComponent<CameraComponent>().camera;
    if (!camera)
        return false;

    const auto& tc = entity.getComponent<TransformComponent>();
    auto& mc = entity.getComponent<MeshComponent>();

    const vector3df eye  = camera->getAbsolutePosition();
    vector3df       look = camera->getTarget() - eye;
    if (look.getLengthSQ() < 1.0e-8f)
        return false;
    look.normalize();

    // What is under the crosshair. The ray starts behind the gun and runs
    // straight through its receiver, so the gun is hidden for the cast —
    // invisible nodes are skipped by the scene-graph raycast.
    const vector3df farPoint = eye + look * m_range;

    const bool wasVisible = mc.node->isVisible();
    mc.node->setVisible(false);
    const RaycastResultData hit = RenderManager::Get()->raycastWorldPosition(eye, farPoint, true);
    mc.node->setVisible(wasVisible);

    const vector3df aimPoint = hit.hit ? hit.point : farPoint;

    // Aim from the bore line, not the pivot: the barrel rides above the pivot,
    // and at close range that offset is a visible miss.
    vector3df up(0.0f, 1.0f, 0.0f);
    const matrix4 base = baseMatrix();
    base.rotateVect(up);
    const vector3df bore = tc.getPosition() + up * (m_muzzleOffset.Y * tc.scale.Y);

    vector3df dir = aimPoint - bore;
    if (vector3df(dir.X, 0.0f, dir.Z).getLength() < kMinAimDistance)
        dir = look;

    // Into the rest pose's frame. A rotation's inverse is its transpose, which
    // is exactly what inverseRotateVect applies.
    base.inverseRotateVect(dir);

    const float horiz = sqrtf(dir.X * dir.X + dir.Z * dir.Z);
    outYaw   = radToDeg(atan2f(dir.X, dir.Z));
    outPitch = radToDeg(atan2f(-dir.Y, horiz));

    if (m_yawRange < 180.0f)
        outYaw = clamp(outYaw, -m_yawRange, m_yawRange);
    outPitch = clamp(outPitch, -m_pitchUp, m_pitchDown);
    return true;
}

// ---------------------------------------------------------------------------
// Update
// ---------------------------------------------------------------------------

void MountedGunBehavior::update(anax::Entity& entity, float dt)
{
    if (!entity.hasComponent<TransformComponent>() || !entity.hasComponent<MeshComponent>())
        return;

    auto& tc = entity.getComponent<TransformComponent>();
    auto& mc = entity.getComponent<MeshComponent>();
    if (!mc.node)
        return;

    // Effects pools are built here rather than in init(): behaviours are also
    // constructed in the editor, which has no use for them, and the mesh node
    // is guaranteed to exist by the first game-mode update.
    if (!m_fxReady)
    {
        buildEffects(mc.node);
        m_fxReady = true;

        // A buffer carries barrel when it reaches past the middle of the heat
        // span. The gun's own buffer runs to the muzzle; the pan magazine stops
        // just ahead of the chamber. With a bore mask every buffer heats: the
        // mask is what keeps the parts off the barrels cold.
        const float midZ = 0.5f * (m_barrelZMin + m_barrelZMax);
        auto* mesh = mc.node->getMesh();
        m_heatsBuffer.assign(mc.node->getMaterialCount(), true);
        if (mesh && m_boreRadius <= 0.0f)
            for (irr::u32 i = 0; i < m_heatsBuffer.size() && i < mesh->getMeshBufferCount(); ++i)
                m_heatsBuffer[i] = mesh->getMeshBuffer(i)->getBoundingBox().MaxEdge.Z > midZ;

        if (m_drumStep != 0.0f)
            buildDrum(mc.node);
    }

    // --- Has the controller let go of us? --------------------------------
    // Death, noclip and an editor<->game swap all end the seat from the player
    // side. The owner pointer is the only thing both sides agree on.
    if (m_mounted && (!g_PlayerController || g_PlayerController->mountOwner() != this))
    {
        m_mounted    = false;
        m_useLatched = false;
    }

    // --- Take the gun ---------------------------------------------------------
    if (entity.hasComponent<InteractionComponent>())
    {
        auto& interaction = entity.getComponent<InteractionComponent>();

        if (interaction.interact)
        {
            // One-shot flag from GameplaySystem::interact(); consumed whatever
            // happens, or a refused mount would retry every frame.
            interaction.interact = false;

            if (!m_mounted && m_enabled)
                tryMount(entity);
        }
    }

    // --- Let go -------------------------------------------------------------
    if (m_mounted)
    {
        // Not while the inventory is open, where USE uses the selected item.
        const bool usePressed = InputManager::Get()->isActionPressed("use")
            && !g_PlayerInventoryIsDisplaying;

        if (!usePressed)
            m_useLatched = false;
        else if (!m_useLatched)
            release(true);
    }

    if (m_mounted && m_operatorDistance > 0.0f)
    {
        // Shoved well clear of the stand position (a prop, a blast): the
        // gunner has been knocked off the gun.
        auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
        if (player.isValid() && player.hasComponent<TransformComponent>())
        {
            vector3df forward(0.0f, 0.0f, 1.0f);
            baseMatrix().rotateVect(forward);
            vector3df flat(forward.X, 0.0f, forward.Z);
            if (flat.getLengthSQ() < 1.0e-6f) flat = vector3df(0.0f, 0.0f, 1.0f);
            flat.normalize();

            vector3df off = player.getComponent<TransformComponent>().getPosition()
                          - (tc.getPosition() - flat * m_operatorDistance);
            off.Y = 0.0f;

            // Generous: the walk to the stand position starts from wherever
            // the player pressed USE, which is up to the interact distance away.
            if (off.getLength() > m_operatorDistance + kMaxGunnerDrift + 1.5f)
                release(true);
        }
    }

    // --- Traverse ---------------------------------------------------------------
    // Unmanned, the gun stays where it was left, as a real one would.
    if (m_mounted)
    {
        float wantYaw = m_yaw, wantPitch = m_pitch;
        if (desiredAim(entity, wantYaw, wantPitch))
        {
            const float step = m_turnRate * (dt / 1000.0f);
            m_yaw   = approach(m_yaw,   wantYaw,   step);
            m_pitch = approach(m_pitch, wantPitch, step);
        }
    }

    // Rest pose first, then the aim inside it: pitch about the gun's own X,
    // then yaw about the rest pose's Y. Irrlicht's operator* applies the RIGHT
    // operand first.
    {
        matrix4 local;
        local.setRotationDegrees(vector3df(m_pitch + m_kickPitch, m_yaw, 0.0f));
        const matrix4 world = baseMatrix() * local;

        // TransformSystem pushes this to the node next update; the node itself
        // is never written from here.
        tc.rotation = world.getRotationDegrees();
    }

    // --- Fire -------------------------------------------------------------------
    const bool triggerDown = m_mounted
        && !g_PlayerInventoryIsDisplaying
        && InputManager::Get()->isMouseButtonPressed(MB_LEFT);

    // Locked out: one click per pull, so the player knows the trigger was
    // heard and it is the gun that is refusing.
    if (triggerDown && m_overheated && !m_triggerWasDown)
        SoundManager::Get()->sound()->playRandomized2D("content/sound/weapon/dryfire", 0.05f, 1, 0.8f);
    m_triggerWasDown = triggerDown;

    if (triggerDown && !m_overheated)
    {
        m_fireCooldown -= dt;

        // A long frame owes more than one round; the cap keeps a hitch from
        // dumping a burst on one frame.
        int rounds = 0;
        while (m_fireCooldown <= 0.0f && rounds < 3 && !m_overheated)
        {
            fire(entity);
            m_fireCooldown += 1000.0f / std::max(0.1f, m_fireRate);
            ++rounds;
        }
        if (m_fireCooldown < 0.0f)
            m_fireCooldown = 0.0f;
    }
    else
    {
        // Cocked and ready: the first round of the next burst leaves at once.
        m_fireCooldown = std::max(0.0f, m_fireCooldown - dt);
    }

    updateHeat(entity, dt);

    // The pan indexes round by round: each shot owes it a step, and the shown
    // angle catches up fast (~33 ms time constant) — a click round, not a smear,
    // even at the full cyclic rate. Positive Y is clockwise seen from above.
    if (m_drumNode)
    {
        m_drumAngle += (m_drumTarget - m_drumAngle) * (1.0f - expf(-m_drumEase * (dt / 1000.0f)));
        if (m_drumTarget >= 360.0f)
        {
            m_drumTarget -= 360.0f;
            m_drumAngle  -= 360.0f;
        }
        m_drumNode->setRotation(m_drumAxis * m_drumAngle);
    }

    if (m_mounted)
    {
        PlayerWeapon::drawPreciseCrosshair(irr::video::SColor(220, 255, 255, 255));
    }
}

void MountedGunBehavior::persist(anax::Entity& entity, float dt)
{
    // Flash fade, tracers in flight and brass on the floor keep going after
    // the gunner has let go.
    if (m_fxReady)
        m_fx.update(dt);
}

// ---------------------------------------------------------------------------
// Effects
// ---------------------------------------------------------------------------

void MountedGunBehavior::buildEffects(irr::scene::IAnimatedMeshSceneNode* node)
{
    WeaponEffectsDesc fx;
    fx.muzzleJointName      = "";           // the gun node itself, no warning
    fx.muzzleFallbackOffset = m_muzzleOffset;
    fx.flashColor           = irr::video::SColor(255, 255, 205, 120);
    fx.flashSize            = 0.7f;
    fx.flashDuration        = 50.0f;        // inside the ~110 ms cadence, so it blinks
    fx.lightColor           = irr::video::SColorf(1.0f, 0.75f, 0.3f);
    fx.lightRadius          = 5.0f;

    // 3D flash cones on top of the billboard every 1-3 rounds, as on the
    // LMG: a round burst and a four-pointed star (the EMISSIVE maps — the
    // additive blend needs the black-background ones). WeaponEffects aims
    // them down muzzle-local -Z, the viewmodel forward; this gun's barrel
    // runs down +Z, so they are turned round. The roll about the bore is
    // applied before this, so it still spins about the barrel.
    fx.flashMeshes[0]        = "content/mesh/effect/muzzle_meshes/muzzlemesh.glb";
    fx.flashMeshTextures[0]  = "content/mesh/effect/muzzle_meshes/textures/muzzle2_emissive.png";
    fx.flashMeshes[1]        = "content/mesh/effect/muzzle_meshes/muzzlemesh_1.glb";
    fx.flashMeshTextures[1]  = "content/mesh/effect/muzzle_meshes/textures/muzzle1_emissive.png";
    fx.flashMeshCount        = 2;
    fx.flashMeshRotation     = vector3df(0.0f, 180.0f, 0.0f);
    fx.flashMeshSize         = 0.6f;  // world units across the mouth
    fx.flashMeshStretch      = 2.0f;  // the cones are natively twice as wide as long
    fx.flashMeshSizeVariance = 0.25f;
    fx.flashMeshDuration     = 35.0f; // ~2 frames, inside the ~110 ms cadence
    fx.flashMeshGapMin       = 1;
    fx.flashMeshGapMax       = 3;

    fx.tracerFrequency      = std::max(1, m_tracerEvery);
    fx.tracerSpeed          = 400.0f;
    fx.tracerSegmentLength  = 4.0f;
    fx.tracerWidth          = 0.1f;
    fx.tracerPoolSize       = 16;

    fx.shellMesh            = "content/mesh/prop/shells/shellmedium.obj";
    fx.shellEjectJoint      = nullptr;      // spawnShellAt() only
    // Casings live 10 s. Overheat caps fire at about 75 rounds in any 10 s
    // window (a ~71-round cook-off from cold, then the lockout), so 96
    // never visibly recycles a casing off the floor.
    fx.shellPoolSize        = 96;
    fx.impactParticle       = "spark";

    m_fx.init(node, fx);
}

// ---------------------------------------------------------------------------
// One round
// ---------------------------------------------------------------------------

void MountedGunBehavior::fire(anax::Entity& entity)
{
    auto& mc = entity.getComponent<MeshComponent>();

    // The node as it will be DRAWN this frame (TransformSystem pushed last
    // update's pose into it), so the flash, the tracer and the shot all leave
    // the barrel the player can see.
    mc.node->updateAbsolutePosition();
    const matrix4& W = mc.node->getAbsoluteTransformation();

    const vector3df muzzle = m_fx.muzzleWorldPosition();

    vector3df forward(0.0f, 0.0f, 1.0f), right(1.0f, 0.0f, 0.0f), up(0.0f, 1.0f, 0.0f);
    W.rotateVect(forward); forward.normalize();
    W.rotateVect(right);   right.normalize();
    W.rotateVect(up);      up.normalize();

    // Uniform over the cone's disc, not its radius, or rounds bunch at the centre.
    // A hot barrel throws wider: up to 1.75x the cold cone at full heat.
    const float spreadDeg = m_spread * (1.0f + 0.75f * m_heat);
    const float r     = tanf(degToRad(spreadDeg)) * sqrtf(Engine::Get()->rng()->getFloat(0.0f, 1.0f));
    const float theta = Engine::Get()->rng()->getFloat(0.0f, 2.0f * PI);
    vector3df dir = (forward + right * (r * cosf(theta)) + up * (r * sinf(theta))).normalize();

    // Hidden for the cast, like the aim ray: a muzzle offset a hair inside the
    // barrel must not shoot the gun.
    const bool wasVisible = mc.node->isVisible();
    mc.node->setVisible(false);
    const WaterBallistics::Shot shot = WaterBallistics::pierce(muzzle, muzzle + dir * m_range);
    mc.node->setVisible(wasVisible);

    const RaycastResultData& hit = shot.hit;

    if (hit.hit && hit.node)
    {
        auto& hitEntity = WorldManager::Get()->managerSystem()->getEntityByID(hit.node->getID());

        if (hitEntity.isValid() && hitEntity.hasComponent<DescriptorComponent>())
        {
            auto& desc = hitEntity.getComponent<DescriptorComponent>();

            if (desc.type == ET_STATIC || desc.type == ET_DYNAMIC)
            {
                const HIT_RESULT result = WorldManager::Get()->gameplaySystem()->damageEntity(
                    desc.id, shot.scaled(static_cast<float>(m_damage)), DAMAGE_TYPE::DEFAULT,
                    DamageContext::fromImpact(hit.point, hit.normal, dir));

                // The player is the one shooting, so kills award them skill
                // points. Any registered weapon will do for the call; WEAP_NONE
                // is the one always there.
                if (g_PlayerController)
                    if (auto* weapons = g_PlayerController->weaponController())
                        if (auto* hands = weapons->weapon(WEAP_NONE))
                            hands->registerHitFeedback(result);

                // Flesh is GoreManager's; sparks and a hole are for hard things.
                if (!hitEntity.hasComponent<DamageReceiverComponent>())
                    m_fx.impact(hit.point, hit.normal);
            }
        }
        else if (RenderManager::isWorldGeometryNode(hit.node))
        {
            m_fx.impact(hit.point, hit.normal);
        }
    }

    m_fx.spawnTracer(muzzle, shot.endPoint);
    m_fx.muzzleFlash();

    // Brass out of the right side of the receiver, up and a little back.
    {
        vector3df port = m_ejectOffset;
        W.transformVect(port);

        const float j = Engine::Get()->rng()->getFloat(0.8f, 1.2f);
        const vector3df vel = (right * 2.4f + up * 1.6f - forward * 0.4f) * j;
        m_fx.spawnShellAt(port, W.getRotationDegrees(), vel, vector3df(0.9f, 0.9f, 0.9f));
    }

    // A nudge per round, recovered by CameraFX. The barrel follows the view,
    // so this is also what makes a long burst climb a little.
    g_CameraFX.addRecoil(-0.35f, Engine::Get()->rng()->getFloat(-0.15f, 0.15f));
    g_CameraFX.addShake(0.15f, 60.0f);

    SoundManager::Get()->sound()->playRandomized2D(m_fireSound.c_str(), 0.06f, 5, 0.4f, "mounted_gun_fire");

    m_drumTarget += m_drumStep;

    // --- Heat ---------------------------------------------------------------
    m_sinceShot = 0.0f;
    if (m_heatPerShot > 0.0f)
    {
        m_heat = std::min(1.0f, m_heat + m_heatPerShot);
        if (m_heat >= 1.0f && !m_overheated)
            onOverheat(entity);
    }
}

// ---------------------------------------------------------------------------
// Barrel heat
// ---------------------------------------------------------------------------

void MountedGunBehavior::updateHeat(anax::Entity& entity, float dt)
{
    // Ticks manned or not: a gun abandoned white-hot keeps cooling.
    m_sinceShot += dt;

    if (m_sinceShot >= m_coolDelay * 1000.0f)
        m_heat = std::max(0.0f, m_heat - m_coolRate * (dt / 1000.0f));

    if (m_overheated && m_heat <= m_overheatReset)
        m_overheated = false;

    // Onto THIS gun's own materials, so two emplacements glow independently.
    // Harmless on any other shader: nothing else reads the slot. Buffers that
    // carry no barrel get 0, so they stay cold even on the barrel_heat shader.
    BarrelHeatShaderCallback::BoreMask bore;
    bore.x      = m_boreX;
    bore.y      = m_boreY;
    bore.radius = m_boreRadius;

    const float right = shownHeat(0);
    const float left  = shownHeat(1);

    auto& mc = entity.getComponent<MeshComponent>();
    for (irr::u32 i = 0; i < mc.node->getMaterialCount(); ++i)
    {
        const bool heats = (i >= m_heatsBuffer.size()) || m_heatsBuffer[i];
        BarrelHeatShaderCallback::writeMaterialHeat(mc.node->getMaterial(i), heats ? right : 0.0f,
                                                    m_barrelZMin, m_barrelZMax, true,
                                                    heats ? left : 0.0f, bore);
    }
}

void MountedGunBehavior::onOverheat(anax::Entity& entity)
{
    m_overheated   = true;
    m_fireCooldown = 0.0f;

    const vector3df muzzle = m_fx.muzzleWorldPosition();

    SoundManager::Get()->sound()->play3D("content/sound/effect/sizzle_short.wav", muzzle,
                                         false, false, true, 0, 0.9f);

    const uint32_t puff = ParticleManager::Get()->spawn("spark_smoke", irr2spk(muzzle));
    ParticleManager::Get()->setScale(puff, 0.5f);
}

// ---------------------------------------------------------------------------
// The pan magazine
// ---------------------------------------------------------------------------

void MountedGunBehavior::buildDrum(irr::scene::IAnimatedMeshSceneNode* gun)
{
    using namespace irr::scene;

    IAnimatedMesh* mesh = gun ? gun->getMesh() : nullptr;
    if (!mesh || m_drumNode)
        return;

    // The pan = every buffer that carries no barrel; or, with a drum plane,
    // every buffer wholly behind it. Their combined box gives the axis:
    // through its centre, along m_drumAxis.
    std::vector<irr::u32> pan;
    aabbox3df box;
    for (irr::u32 i = 0; i < m_heatsBuffer.size() && i < mesh->getMeshBufferCount(); ++i)
    {
        const bool isDrum = (m_drumBehindZ < kNoDrumPlane)
            ? mesh->getMeshBuffer(i)->getBoundingBox().MaxEdge.Z < m_drumBehindZ
            : !m_heatsBuffer[i];
        if (!isDrum)
            continue;
        if (mesh->getMeshBuffer(i)->getIndexType() != irr::video::EIT_16BIT)
            continue;   // append() takes u16 indices; GltfImport only makes those

        const aabbox3df& b = mesh->getMeshBuffer(i)->getBoundingBox();
        if (pan.empty()) box = b; else box.addInternalBox(b);
        pan.push_back(i);
    }
    if (pan.empty())
    {
        spdlog::warn("MountedGunBehavior: drumStep is set but no buffer is the drum - nothing to spin");
        return;
    }

    m_drumNode = detachBuffers(gun, pan, box.getCenter());
}

irr::scene::IMeshSceneNode* MountedGunBehavior::detachBuffers(irr::scene::IAnimatedMeshSceneNode* gun,
                                                              const std::vector<irr::u32>& bufs,
                                                              const vector3df& pivot)
{
    using namespace irr::scene;

    IAnimatedMesh* mesh = gun ? gun->getMesh() : nullptr;
    if (!mesh)
        return nullptr;

    matrix4 toAxis;
    toAxis.setTranslation(-pivot);

    // Our OWN copy: the cached mesh is shared by every gun of this model.
    std::vector<irr::u32> copied;
    SMesh* part = new SMesh();
    for (irr::u32 i : bufs)
    {
        if (i >= mesh->getMeshBufferCount() || i >= gun->getMaterialCount())
            continue;
        if (mesh->getMeshBuffer(i)->getIndexType() != irr::video::EIT_16BIT)
            continue;   // append() takes u16 indices; GltfImport only makes those

        IMeshBuffer* src = mesh->getMeshBuffer(i);
        IMeshBuffer* dst = nullptr;
        switch (src->getVertexType())
        {
        case irr::video::EVT_STANDARD: dst = new SMeshBuffer();          break;
        case irr::video::EVT_2TCOORDS: dst = new SMeshBufferLightMap();  break;
        case irr::video::EVT_TANGENTS: dst = new SMeshBufferTangents();  break;
        default: break;
        }
        if (!dst)
            continue;

        dst->append(src->getVertices(), src->getVertexCount(), src->getIndices(), src->getIndexCount());
        RenderManager::Get()->sceneManager()->getMeshManipulator()->transform(dst, toAxis);
        dst->recalculateBoundingBox();

        // The gun's own material for this buffer: textures, shader, flags. A
        // part starts cold, whatever shader the gun is on (the cannon writes
        // its barrels' heat onto their copies every frame).
        dst->getMaterial() = gun->getMaterial(i);
        BarrelHeatShaderCallback::writeMaterialHeat(dst->getMaterial(), 0.0f, m_barrelZMin, m_barrelZMax, true);

        // A gun node that outlived an earlier game session still has this
        // buffer hidden from then: the copy must draw regardless.
        if (dst->getMaterial().ColorMask == irr::video::ECP_NONE)
        {
            dst->getMaterial().ColorMask    = irr::video::ECP_ALL;
            dst->getMaterial().ZWriteEnable = true;
        }

        part->addMeshBuffer(dst);
        dst->drop();
        copied.push_back(i);
    }
    part->recalculateBoundingBox();

    IMeshSceneNode* node = nullptr;
    if (part->getMeshBufferCount() > 0)
        node = RenderManager::Get()->sceneManager()->addMeshSceneNode(part, gun, -1, pivot);
    part->drop();   // the node holds it now (or nothing does, and it is freed)

    if (!node)
        return nullptr;
    node->grab();   // see the header: survives the gun node going first

    // Only now that the copy exists: the original buffers stop drawing. No
    // colour and no depth, so the moving copy is never fighting a still one.
    for (irr::u32 i : copied)
    {
        auto& material = gun->getMaterial(i);
        material.ColorMask    = irr::video::ECP_NONE;
        material.ZWriteEnable = false;
    }
    return node;
}
