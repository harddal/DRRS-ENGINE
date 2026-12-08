#include "Game/Behavior/Classes/RiflemanBehavior.h"
#include "Game/Behavior/HeldProp.h"

#include "Engine/Engine.h"
#include "Engine/Navigation/NavigationManager.h"
#include "Engine/Physics/ImpactEvents.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Sound/SoundManager.h"
#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/CameraComponent.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Game/Components/BehaviorComponent.h"
#include "Game/Components/DamageReceiverComponent.h"
#include "Game/Components/Faction.h"
#include "Game/GameplaySystem.h"
#include "Utility/Utility.h"

#include <PxPhysicsAPI.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <unordered_map>

#undef max
#undef min

using namespace irr::core;

namespace
{
    // Turning on the spot while searching, deg/sec. Slow enough to read as
    // looking around rather than as a spin.
    const float k_searchTurnRate = 70.0f;

    // followPath must report no movement for this long before the run clip is
    // swapped for the aim pose. Debounced: a clip flipping every frame on a
    // marginal reading looks worse than either clip.
    const float k_stillClipSwapMs = 250.0f;

    // Broken sight this long, AND arrived at the last known position, before
    // the target counts as lost and the look-round starts. A corner costs
    // nothing: the pursuit never stopped.
    const float k_lostDelayMs = 1500.0f;

    // How long an unexplained hit keeps it turned toward where the shot came
    // from, waiting for the vision cone to pick the shooter up.
    const float k_alertMs = 3000.0f;

    // A hit interrupts the burst and freezes it briefly. Short: a rifleman that
    // can be stun-locked by a pistol is not a threat.
    const float k_flinchMs = 220.0f;

    // Side-steps give up after this long, reached or not.
    const float k_repositionMaxMs = 3000.0f;

    // Shot length. Long enough for any indoor or outdoor engagement the fire
    // range allows, with room for a miss to fly on and hit a back wall.
    const float k_shotLength = 250.0f;

    const float k_dropMass = 4.0f;    // kg; a loaded rifle

    float wrap180(float a)
    {
        // floor-based, not a while loop: exact for any float input. See the
        // angle-wrap note in project memory -- loops on 360 drift.
        return a - 360.0f * std::floor((a + 180.0f) / 360.0f);
    }

    float jitter(float lo, float hi)
    {
        return Engine::Get()->rng()->getFloat(lo, hi);
    }

    // -----------------------------------------------------------------------
    // RifleGripAnimator
    //
    // Two-handed hold. Lives on the rifle node, a child of the character's mesh
    // node: the rifle's aim axis runs from the right fist to the left, and the
    // right hand's knuckle line fixes its roll. See HeldProp.h for the spaces.
    //
    // It holds NO pointer back into the behaviour. The rifle node owns it, so
    // it lives and dies with the rifle and there is nothing to dangle.
    // -----------------------------------------------------------------------
    class RifleGripAnimator : public irr::scene::ISceneNodeAnimator
    {
    public:
        struct Params
        {
            std::string rightJoint, leftJoint;
            vector3df   rightGrip, leftGrip, rightKnuckles;
            vector3df   weaponGrip, weaponSupport, weaponGripAxis;
        };

        explicit RifleGripAnimator(const Params& p) : m_p(p)
        {
            // The weapon's own frame, fixed: aim axis (grip -> support) and the
            // grip axis made orthogonal to it.
            m_weaponOk = HeldProp::makeFrame(p.weaponSupport - p.weaponGrip, p.weaponGripAxis, m_weapon);
        }

        void animateNode(irr::scene::ISceneNode* node, irr::u32 /*timeMs*/) override
        {
            if (!m_weaponOk) return;

            irr::scene::ISkinnedMesh* sk = HeldProp::posedParentMesh(node);
            if (!sk) return;

            if (sk != m_mesh)
            {
                m_mesh = sk;
                m_right.resolve(sk, m_p.rightJoint, "RiflemanBehavior");
                m_left.resolve(sk,  m_p.leftJoint,  "RiflemanBehavior");
            }
            if (m_right.empty() || m_left.empty())
                return;

            matrix4 R, L;
            if (!m_right.global(sk, R) || !m_left.global(sk, L))
                return;

            vector3df rFist = m_p.rightGrip;     R.transformVect(rFist);
            vector3df lFist = m_p.leftGrip;      L.transformVect(lFist);
            vector3df knuck = m_p.rightKnuckles; R.rotateVect(knuck);

            // A degenerate pose (hands on top of each other, knuckles along the
            // aim) keeps last frame's transform rather than snapping.
            HeldProp::Frame hands;
            if ((lFist - rFist).getLengthSQ() < 1.0e-6f) return;
            if (!HeldProp::makeFrame(lFist - rFist, knuck, hands)) return;

            HeldProp::place(node, hands, m_weapon, rFist, m_p.weaponGrip);
        }

        irr::scene::ISceneNodeAnimator* createClone(irr::scene::ISceneNode*,
                                                    irr::scene::ISceneManager* = 0) override
        {
            return nullptr;
        }

    private:
        Params              m_p;
        HeldProp::Frame     m_weapon{};
        bool                m_weaponOk = false;

        irr::scene::ISkinnedMesh* m_mesh = nullptr;
        HeldProp::JointPath       m_right, m_left;
    };
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void RiflemanBehavior::init(anax::Entity& entity)
{
    SoundManager::Get()->sound()->addSoundSourceFromFile(m_fireSound.c_str(), true);
    ParticleManager::Get()->precache("spark", _asset_psys("spark"));

    m_state           = State::IDLE;
    m_burstLeft       = 0;
    m_shotTimer       = 0.0f;
    m_focus           = 0.0f;
    m_alertTimer      = 0.0f;
    m_flinchTimer     = 0.0f;
    m_repositioning   = false;
    m_burstsSinceMove = 0;

    if (!entity.hasComponent<MeshComponent>()) return;
    playAnim(entity.getComponent<MeshComponent>(), m_idleClip);

    // Built here as well as lazily from update(), so a rifleman placed in the
    // editor -- where behaviours never update -- is visibly holding its rifle.
    // If RenderSystem has not made the mesh node yet (anax system order is not
    // ours to choose) this is a no-op and update() builds it instead.
    ensureWeapon(entity);
}

void RiflemanBehavior::destroy(anax::Entity& entity)
{
    // Killed, but persist() never saw it: a gib removes the entity at the end
    // of the very frame that killed it. Let go of the rifle now, so it falls
    // out of the burst instead of vanishing with the body. A living rifleman
    // (scene teardown, editor delete) takes its rifle with it.
    if (!m_dropped && m_weapon && HeldProp::carrierDied(entity))
        dropWeapon(entity);

    if (m_dropped)
    {
        // Dropped: the scene owns the rifle now. Only our own reference and
        // the muzzle flash hanging off it go.
        m_fx.destroy();
        if (m_weapon)
        {
            m_weapon->drop();
            m_weapon = nullptr;
        }
    }
    else
    {
        releaseWeapon();
    }

    // Crowd agent + squad slot. Not optional -- see CharacterBehavior.h.
    CharacterBehavior::destroy(entity);
}

// ---------------------------------------------------------------------------
// The rifle
// ---------------------------------------------------------------------------

void RiflemanBehavior::ensureWeapon(anax::Entity& entity)
{
    if (m_dropped || m_weaponFailed) return;
    if (!entity.hasComponent<MeshComponent>()) return;

    MeshComponent& mc = entity.getComponent<MeshComponent>();
    if (!mc.node) return;

    // Healthy. Compared through the PARENT rather than a stored owner pointer:
    // if the character node was destroyed (mesh swap, scene teardown) our
    // reference kept the rifle alive and the dying parent unlinked it, so its
    // parent is null -- which also catches a new node allocated at the old
    // node's address.
    if (m_weapon && m_weapon->getParent() == mc.node) return;

    releaseWeapon();

    m_weapon = HeldProp::createPropNode(m_weaponMesh, mc.node, "RiflemanBehavior");
    if (!m_weapon)
    {
        m_weaponFailed = true;
        return;
    }

    RifleGripAnimator::Params p;
    p.rightJoint     = m_rightJoint;
    p.leftJoint      = m_leftJoint;
    p.rightGrip      = m_rightGrip;
    p.leftGrip       = m_leftGrip;
    p.rightKnuckles  = m_rightKnuckles;
    p.weaponGrip     = m_weaponGrip;
    p.weaponSupport  = m_weaponSupport;
    p.weaponGripAxis = m_weaponGripAxis;

    RifleGripAnimator* anim = new RifleGripAnimator(p);
    m_weapon->addAnimator(anim);
    anim->drop();

    // Place it once now, so the very first frame -- and the editor -- is not a
    // rifle at the character's feet. Harmless if the mesh is not posed yet.
    anim->animateNode(m_weapon, 0);

    // Flash/light/tracers/casings. "" = hang the flash off the weapon node at
    // muzzleFallbackOffset: this model has no joints to name.
    WeaponEffectsDesc fx;
    fx.muzzleJointName      = "";
    fx.muzzleFallbackOffset = m_muzzle;
    fx.flashColor           = irr::video::SColor(255, 255, 210, 140);
    fx.flashSize            = 0.55f;
    fx.flashDuration        = 55.0f;
    fx.lightColor           = irr::video::SColorf(1.0f, 0.78f, 0.3f);
    fx.lightRadius          = 4.0f;

    // Every second round. Slower than the player's so a tracer coming AT you
    // is readable: it is the main cue for where the fire is from.
    fx.tracerFrequency      = 2;
    fx.tracerSpeed          = 180.0f;
    fx.tracerSegmentLength  = 2.5f;
    fx.tracerWidth          = 0.06f;
    fx.tracerPoolSize       = 6;

    fx.shellMesh            = "content/mesh/prop/shells/shellmedium.obj";
    fx.shellEjectJoint      = nullptr;   // spawnShellAt() only
    fx.shellPoolSize        = 10;        // ~2 bursts' worth; the pool recycles
    fx.impactParticle       = "spark";
    m_fx.init(m_weapon, fx);
}

void RiflemanBehavior::releaseWeapon()
{
    // Effects first: the flash and its light are children of the rifle.
    m_fx.destroy();

    if (m_weapon)
    {
        m_weapon->removeAnimators();
        m_weapon->remove();   // no-op if a dying parent already unlinked it
        m_weapon->drop();
        m_weapon = nullptr;
    }
}

// Detach and let it fall. Called on the frame the body dies, BEFORE
// handleDeath() hands the body to the ragdoll -- the rifle's transform is the
// one it was last drawn at, which is where the hands were. From here on the
// SCENE owns the rifle (HeldProp::addDropBody); we only keep our reference
// for the muzzle-flash effects that still point at it.
void RiflemanBehavior::dropWeapon(anax::Entity& entity)
{
    if (m_dropped || !m_weapon) return;
    m_dropped = true;

    HeldProp::detachToRoot(m_weapon);

    if (!m_dropWeapon)
    {
        // Unwanted: off the scene now, so it does not linger after the corpse.
        m_weapon->remove();
        return;
    }

    // Carry the body's momentum. No physics: it stays where it was let go,
    // which is better than vanishing.
    const float headingRad = deg2rad(m_heading);
    const DamageReceiverComponent* drc = entity.hasComponent<DamageReceiverComponent>()
        ? &entity.getComponent<DamageReceiverComponent>() : nullptr;

    HeldProp::DropParams dp;
    dp.mass            = k_dropMass;
    dp.material        = static_cast<uint16_t>(MAT_METAL);   // metal clatter
    dp.velocity        = HeldProp::tossVelocity(
        vector3df(sinf(headingRad), 0.0f, cosf(headingRad)) * m_currentSpeed, drc);
    dp.angularVelocity = HeldProp::tossSpin(3.0f);
    HeldProp::addDropBody(m_weapon, dp);
}

// ---------------------------------------------------------------------------
// Update
// ---------------------------------------------------------------------------

void RiflemanBehavior::resolveRoute()
{
    m_routeResolved = true;
    m_routePoints.clear();
    m_routeIndex = 0;

    if (m_patrolRoute.empty()) return;

    std::stringstream ss(m_patrolRoute);
    std::string name;
    while (std::getline(ss, name, ','))
    {
        const size_t b = name.find_first_not_of(" \t");
        const size_t e = name.find_last_not_of(" \t");
        if (b == std::string::npos) continue;
        name = name.substr(b, e - b + 1);

        auto& marker = WorldManager::Get()->managerSystem()->getEntityByName(name);
        if (marker.isValid() && marker.hasComponent<TransformComponent>())
            m_routePoints.push_back(marker.getComponent<TransformComponent>().getPosition());
        else
            spdlog::warn("RiflemanBehavior: patrol marker '{}' not found", name);
    }
}

void RiflemanBehavior::enterCombat(anax::Entity& entity)
{
    m_state           = State::COMBAT;
    resetMovement();
    m_repathTimer     = 99999.0f;   // force an immediate repath
    m_stillTimer      = 0.0f;
    m_alertTimer      = 0.0f;
    m_focus           = 0.0f;
    m_burstLeft       = 0;
    m_shotTimer       = 0.0f;
    m_burstsSinceMove = 0;
    m_repositioning   = false;

    // Jittered so a squad that sees you on the same frame does not open fire on
    // the same frame -- one volley from six rifles reads as a single shot.
    m_reactionTimer = m_reactionTime * jitter(0.75f, 1.35f);
}

void RiflemanBehavior::leaveCombat(MeshComponent& mc)
{
    m_state         = m_routePoints.empty() ? State::IDLE : State::PATROL;
    resetMovement();
    m_repathTimer   = 99999.0f;
    m_burstLeft     = 0;
    m_repositioning = false;
    m_focus         = 0.0f;
    playAnim(mc, m_routePoints.empty() ? m_idleClip : m_walkClip);
}

float RiflemanBehavior::turnTowards(TransformComponent& tc, const vector3df& dir, float dt)
{
    const vector3df flat(dir.X, 0.0f, dir.Z);
    if (flat.getLengthSQ() < 1.0e-6f) return 0.0f;

    const float want = rad2deg(atan2f(flat.X, flat.Z));
    const float err  = wrap180(want - m_heading);
    const float step = m_turnRate * dt * 0.001f;

    if (m_turnRate <= 0.0f || std::fabs(err) <= step)
        m_heading = want;
    else
        m_heading = wrap180(m_heading + (err > 0.0f ? step : -step));

    m_headingInit = true;
    tc.setRotation(vector3df(0.0f, m_heading + m_yawOffset, 0.0f));

    return std::fabs(wrap180(want - m_heading));
}

vector3df RiflemanBehavior::aimPointOf(const anax::Entity& target) const
{
    // Anything with a body: two thirds of the way up its box. Covers NPCs and a
    // third-person player alike.
    if (target.hasComponent<MeshComponent>())
    {
        const MeshComponent& tmc = target.getComponent<MeshComponent>();
        if (tmc.node && tmc.node->isVisible())
        {
            const aabbox3df bb = tmc.node->getTransformedBoundingBox();
            vector3df p = bb.getCenter();
            p.Y = bb.MinEdge.Y + (bb.MaxEdge.Y - bb.MinEdge.Y) * 0.65f;
            return p;
        }
    }

    // The first-person player has no mesh: a hand's width below the eyes. This
    // does not depend on where the CCT keeps its origin, which is the point.
    if (target.hasComponent<CameraComponent>())
    {
        const CameraComponent& cam = target.getComponent<CameraComponent>();
        if (cam.camera)
            return cam.camera->getAbsolutePosition() - vector3df(0.0f, 0.4f, 0.0f);
    }

    return target.getComponent<TransformComponent>().getPosition() + vector3df(0.0f, 1.0f, 0.0f);
}

void RiflemanBehavior::update(anax::Entity& entity, float dt)
{
    if (!entity.hasComponent<TransformComponent>()) return;
    auto& tc = entity.getComponent<TransformComponent>();

    // Pin to the floor every frame, rate-limited -- see the zombie.
    snapToGround(tc, dt);

    if (m_isDead) return;
    if (!entity.hasComponent<MeshComponent>()) return;

    auto& mc = entity.getComponent<MeshComponent>();

    ensureWeapon(entity);

    // Markers may not have been spawned yet when init() ran.
    if (!m_routeResolved) resolveRoute();

    // Seed the heading from the placement, so the first turn starts from the
    // way it is actually standing and not from 0.
    if (!m_headingInit)
    {
        m_heading     = wrap180(tc.getRotation().Y - m_yawOffset);
        m_headingInit = true;
    }

    if (m_flinchTimer > 0.0f) m_flinchTimer -= dt;
    const bool flinching = (m_flinchTimer > 0.0f);

    // Nearest hostile, LOS-gated acquisition, permanent retention -- the base's
    // perception. CULT is hostile to the player AND to the undead, so a
    // rifleman will happily shoot zombies too.
    const entityid targetId  = findTarget(entity, dt);
    const bool     hasTarget = (targetId != _entity_null_value);

    // hasFreshTarget() and not just a target: retention is forever, so without
    // this a rifleman that once saw you would open fire through a wall.
    const bool seen = hasTarget && hasFreshTarget();

    const vector3df myPos = tc.getPosition();

    vector3df targetPos = myPos;
    float     dist      = 1.0e18f;
    if (hasTarget)
    {
        targetPos = target().getComponent<TransformComponent>().getPosition();
        vector3df d = targetPos - myPos;
        d.Y = 0.0f;
        dist = d.getLength();
    }

    // ---- Transitions --------------------------------------------------------
    if (m_state == State::IDLE || m_state == State::PATROL)
    {
        if (seen && dist <= m_detectionRange)
            enterCombat(entity);
        else if (m_state == State::IDLE && !m_routePoints.empty() && m_alertTimer <= 0.0f)
        {
            m_state = State::PATROL;
            resetMovement();
            m_repathTimer = 99999.0f;
        }
    }
    else if (m_state == State::COMBAT)
    {
        // Dead, despawned or pacified. Not merely unseen -- that is handled
        // inside COMBAT, by pursuing the last known position.
        if (!hasTarget)
            leaveCombat(mc);
    }
    else if (m_state == State::SEARCH)
    {
        if (!hasTarget)
            leaveCombat(mc);
        else if (seen)
        {
            enterCombat(entity);
            // It was already looking for you: quicker on the trigger.
            m_reactionTimer *= 0.5f;
        }
        else if (m_searchTimer >= m_searchTime)
            leaveCombat(mc);
    }

    // ---- IDLE / PATROL -------------------------------------------------------
    if (m_state == State::IDLE || m_state == State::PATROL)
    {
        // Shot by something it never saw: stop, turn to face the shot, rifle up.
        if (m_alertTimer > 0.0f)
        {
            m_alertTimer -= dt;
            resetMovement();
            playAnim(mc, m_aimClip);
            turnTowards(tc, m_alertDir, dt);
            return;
        }

        if (m_state == State::IDLE)
        {
            playAnim(mc, m_idleClip);
            return;
        }

        playAnim(mc, m_walkClip);

        const vector3df goal = m_routePoints[m_routeIndex];
        vector3df toGoal = goal - myPos;
        toGoal.Y = 0.0f;

        // Skip an unreachable leg rather than standing on it forever.
        if (toGoal.getLength() <= m_arrivalRadius || !followPath(entity, goal, m_walkSpeed, dt))
        {
            m_routeIndex = (m_routeIndex + 1) % static_cast<int>(m_routePoints.size());
            resetMovement();
            m_repathTimer = 99999.0f;
        }
        return;
    }

    // ---- SEARCH: stand on the last known position and look round ------------
    if (m_state == State::SEARCH)
    {
        m_searchTimer += dt;
        playAnim(mc, m_aimClip);

        m_heading = wrap180(m_heading + k_searchTurnRate * dt * 0.001f);
        tc.setRotation(vector3df(0.0f, m_heading + m_yawOffset, 0.0f));
        return;
    }

    // ---- COMBAT ---------------------------------------------------------------
    if (m_state != State::COMBAT) return;

    // Aim error narrows the longer it has you in sight, and opens back up when
    // it loses you. A first burst at someone who just stepped out is the one to
    // survive; standing in the open is what gets punished.
    m_focus = seen ? std::min(m_focus + dt, m_focusTime)
                   : std::max(0.0f, m_focus - dt * 2.0f);

    if (m_reactionTimer > 0.0f) m_reactionTimer -= dt;
    m_shotTimer -= dt;

    if (flinching)
    {
        // Rooted for the flinch. The legs keep whatever clip they had.
        resetMovement();
        return;
    }

    // --- Side-step in progress ---
    if (m_repositioning)
    {
        m_repositionTimer += dt;

        vector3df toGoal = m_repositionGoal - myPos;
        toGoal.Y = 0.0f;

        const bool arrived = toGoal.getLength() <= m_arrivalRadius;
        const bool moved   = !arrived && followPath(entity, m_repositionGoal, m_runSpeed, dt);

        if (arrived || !moved || m_repositionTimer > k_repositionMaxMs)
        {
            m_repositioning = false;
            resetMovement();
        }
        else
        {
            playAnim(mc, m_runClip);
            return;
        }
    }

    // --- Holding a shot: stand, turn, fire bursts ---
    if (seen && dist <= m_fireRange)
    {
        if (m_currentSpeed > 0.0f || !m_path.empty())
            resetMovement();

        playAnim(mc, m_aimClip);

        const vector3df aim    = aimPointOf(target());
        const float     yawErr = turnTowards(tc, aim - myPos, dt);

        if (yawErr > m_aimTolerance || m_reactionTimer > 0.0f)
            return;

        if (m_burstLeft <= 0 && m_shotTimer <= 0.0f)
        {
            const int lo = std::max(1, m_burstMin);
            const int hi = std::max(lo, m_burstMax);
            m_burstLeft  = Engine::Get()->rng()->getInt(lo, hi);
        }

        if (m_burstLeft <= 0 || m_shotTimer > 0.0f)
            return;

        bool endOfBurst = false;
        bool blocked    = false;

        if (fireShot(entity, aim))
        {
            --m_burstLeft;
            if (m_burstLeft > 0)
                m_shotTimer = 1000.0f / std::max(0.5f, m_fireRate);
            else
                endOfBurst = true;
        }
        else
        {
            // A friendly is in the line of fire. Hold it and move, rather than
            // either shooting him or standing there waiting for him to leave.
            blocked = true;
        }

        if (endOfBurst || blocked)
        {
            m_burstLeft = 0;
            m_shotTimer = m_burstPause * jitter(0.65f, 1.35f);

            if (endOfBurst) ++m_burstsSinceMove;

            const bool timeToMove = blocked ||
                (m_repositionEvery > 0 && m_burstsSinceMove >= m_repositionEvery);

            NavigationManager* nav = NavigationManager::Get();
            if (timeToMove && nav)
            {
                m_burstsSinceMove = 0;

                // Sideways relative to the target, 3-5 m, either hand. Taken
                // off the navmesh, so it is always somewhere it can walk to;
                // with no navmesh it simply keeps standing its ground.
                vector3df toT = targetPos - myPos;
                toT.Y = 0.0f;
                if (toT.getLengthSQ() > 1.0e-4f)
                {
                    toT.normalize();
                    const float     side   = (Engine::Get()->rng()->getInt(0, 1) == 0) ? -1.0f : 1.0f;
                    const vector3df across(toT.Z * side, 0.0f, -toT.X * side);
                    const vector3df want = myPos + across * jitter(3.0f, 5.0f);

                    vector3df goal;
                    if (nav->randomPointNear(want, 1.5f, goal))
                    {
                        m_repositionGoal  = goal;
                        m_repositioning   = true;
                        m_repositionTimer = 0.0f;
                        resetMovement();
                        m_repathTimer     = 99999.0f;
                    }
                }
            }
        }
        return;
    }

    // --- No shot: close in, or go to where it last saw you ---
    m_burstLeft = 0;

    // Pursue what it can actually SEE; with the sight line broken, where the
    // target WAS. Same commitment, no wallhack.
    const vector3df pursue = (seen || !hasLastKnown()) ? targetPos : lastKnownPos();

    const SquadOrder order = requestSquadOrder(entity, targetId, pursue);
    const bool       moved = followPath(entity, order.goal, m_runSpeed, dt);

    m_stillTimer = moved ? 0.0f : (m_stillTimer + dt);

    // ARRIVED and still blind. Only now is the target really lost.
    if (!moved && !seen && hasLastKnown() && timeSinceSeen() > k_lostDelayMs)
    {
        m_state       = State::SEARCH;
        m_searchTimer = 0.0f;
        resetMovement();
        playAnim(mc, m_aimClip);
        return;
    }

    // Held by the crowd or boxed in: rifle up rather than running on the spot.
    playAnim(mc, (m_stillTimer > k_stillClipSwapMs) ? m_aimClip : m_runClip);
}

// ---------------------------------------------------------------------------
// One round
// ---------------------------------------------------------------------------

bool RiflemanBehavior::fireShot(anax::Entity& self, const vector3df& aimPoint)
{
    irr::scene::ISceneNode* selfNode = self.hasComponent<MeshComponent>()
        ? self.getComponent<MeshComponent>().node
        : nullptr;

    // The same point the flash is drawn at. No rifle (failed to load): from the
    // chest, with no flash or casing -- it still shoots.
    const vector3df muzzle = m_weapon
        ? m_fx.muzzleWorldPosition()
        : self.getComponent<TransformComponent>().getPosition() + vector3df(0.0f, 1.4f, 0.0f);

    vector3df dir = aimPoint - muzzle;
    if (dir.getLengthSQ() < 1.0e-6f) return true;
    dir.normalize();

    // ---- Aim error -----------------------------------------------------------
    // Four times the settled spread when it has only just seen you, narrowing to
    // Spread over Focus Time. Uniform over the disc, not over the radius, or the
    // shots would cluster dead centre.
    const float focusFrac = (m_focusTime > 0.0f) ? (m_focus / m_focusTime) : 1.0f;
    const float errDeg    = m_spread * (1.0f + 3.0f * (1.0f - focusFrac));

    vector3df right = dir.crossProduct(vector3df(0.0f, 1.0f, 0.0f));
    if (right.getLengthSQ() < 1.0e-6f) right = vector3df(1.0f, 0.0f, 0.0f);
    right.normalize();
    vector3df up = right.crossProduct(dir);
    up.normalize();

    const float ang = jitter(0.0f, 6.2831853f);
    const float rad = std::tan(deg2rad(errDeg)) * std::sqrt(jitter(0.0f, 1.0f));
    dir = (dir + right * (std::cos(ang) * rad) + up * (std::sin(ang) * rad)).normalize();

    const vector3df end = muzzle + dir * k_shotLength;

    // ---- Trace ---------------------------------------------------------------
    // Our own body's selector is a BOUNDING BOX, and the muzzle can sit inside
    // it -- a ray that starts there comes back as a hit on ourselves (the
    // engine only skips that for the player). Step through and recast.
    RaycastResultData hit;
    vector3df from = muzzle;
    for (int i = 0; i < 4; ++i)
    {
        hit = RenderManager::Get()->raycastWorldPosition(from, end, true);
        if (!hit.hit || !hit.node || hit.node != selfNode) break;
        from = hit.point + dir * 0.02f;
        hit  = RaycastResultData();
    }

    // ---- Resolve -------------------------------------------------------------
    if (hit.hit && hit.node)
    {
        anax::Entity& hitEnt = WorldManager::Get()->managerSystem()->getEntityByID(hit.node->getID());

        // getID() defaults to 0 on any node nobody numbered, and 0 is a real
        // entity id -- so outside the player's hitbox, believe the lookup only
        // if that entity's own mesh node is what was hit.
        bool entityHit = hitEnt.isValid() && hitEnt.hasComponent<DescriptorComponent>();
        if (entityHit && hitEnt.getComponent<DescriptorComponent>().type != ET_PLAYER)
            entityHit = hitEnt.hasComponent<MeshComponent>() &&
                        hitEnt.getComponent<MeshComponent>().node == hit.node;

        if (entityHit)
        {
            const DescriptorComponent& desc = hitEnt.getComponent<DescriptorComponent>();

            // A LIVING friendly in the way: don't fire at all. Checked on the
            // real shot ray, after the spread, so this is exactly the round
            // that would have hit him. Corpses and neutral props are fair game.
            if (desc.isAlive && !isHostile(self, hitEnt) && factionOf(hitEnt) != FACTION::NEUTRAL)
                return false;

            WorldManager::Get()->gameplaySystem()->damageEntity(
                desc.id, static_cast<unsigned int>(std::max(0, m_damage)), DAMAGE_TYPE::DEFAULT,
                DamageContext::fromImpact(hit.point, hit.normal, dir));

            // Flesh is GoreManager's; sparks and a hole are for hard things.
            if (!hitEnt.hasComponent<DamageReceiverComponent>())
                m_fx.impact(hit.point, hit.normal);
        }
        else if (RenderManager::isWorldGeometryNode(hit.node))
        {
            m_fx.impact(hit.point, hit.normal);
        }
    }

    // ---- Theatre -------------------------------------------------------------
    m_fx.spawnTracer(muzzle, hit.hit ? hit.point : end);
    m_fx.muzzleFlash();

    if (m_weapon)
    {
        // Casing out of the port on the rifle's right, up and back a little.
        const matrix4& W = m_weapon->getAbsoluteTransformation();

        vector3df port = m_ejectPort;
        W.transformVect(port);

        vector3df rifleRight(-1.0f, 0.0f, 0.0f);   // the rifle's right is -X (muzzle down -Z, +Y up)
        vector3df rifleUp   ( 0.0f, 1.0f, 0.0f);
        vector3df rifleBack ( 0.0f, 0.0f, 1.0f);
        W.rotateVect(rifleRight); rifleRight.normalize();
        W.rotateVect(rifleUp);    rifleUp.normalize();
        W.rotateVect(rifleBack);  rifleBack.normalize();

        const vector3df vel = (rifleRight * 2.2f + rifleUp * 1.6f + rifleBack * 0.4f) * jitter(0.8f, 1.2f);
        m_fx.spawnShellAt(port, W.getRotationDegrees(), vel, vector3df(0.8f, 0.8f, 0.8f));
    }

    SoundManager::Get()->sound()->play3D(m_fireSound.c_str(), muzzle, false, false, true,
                                         8, 0.8f, "npc_rifle", jitter(0.94f, 1.06f));
    return true;
}

// ---------------------------------------------------------------------------
// Persist: effects, the falling rifle, hits and death
// ---------------------------------------------------------------------------

void RiflemanBehavior::persist(anax::Entity& entity, float dt)
{
    // Tracers, flash fade and casings keep simulating after death.
    m_fx.update(dt);

    if (m_isDead) return;

    if (!entity.hasComponent<DamageReceiverComponent>()) return;
    auto& drc = entity.getComponent<DamageReceiverComponent>();

    // THE ONLY didReceiveDamage() CALL SITE IN THIS CLASS. It is a consuming
    // read; a second one would race this and silently lose hits.
    if (drc.didReceiveDamage())
    {
        m_flinchTimer = k_flinchMs;
        m_burstLeft   = 0;
        m_shotTimer   = std::max(m_shotTimer, 350.0f);
        m_focus      *= 0.5f;   // being hit ruins the aim

        // Shot by someone it has not seen: face the shot. lastHit is plain
        // latched state, not a consuming read. Its direction is the way the
        // round was TRAVELLING, so the shooter is back along it.
        if (m_state != State::COMBAT && drc.lastHit.valid &&
            drc.lastHit.direction.getLengthSQ() > 1.0e-6f)
        {
            m_alertDir   = -drc.lastHit.direction;
            m_alertTimer = k_alertMs;
            if (m_state == State::SEARCH)
                m_searchTimer = 0.0f;   // keep looking, now this way
        }
    }

    // Let go of the rifle on the frame it dies -- before handleDeath() makes
    // the body limp, while the rifle is still where the hands were. Gibbed
    // bodies drop it too: it falls out of the cloud of meat.
    if (drc.health <= 0)
        dropWeapon(entity);

    // No die clip on this asset: Death Mode 1 (ragdoll, the default) is what
    // puts the body down.
    if (handleDeath(entity, "", nullptr))
        m_state = State::DEAD;
}
