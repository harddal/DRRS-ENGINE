#include "SewerGoblinBehavior.h"

#include "Engine/Navigation/NavigationManager.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/AnimationComponent.h"
#include "Engine/World/Components/CCTComponent.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Engine/World/Components/SoundComponent.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Game/Components/BehaviorComponent.h"
#include "Game/Components/DamageReceiverComponent.h"
#include "Utility/Utility.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

// windows.h leaks these in through the engine headers.
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

using namespace irr::core;

namespace
{
    // After a flinch, more hits do not flinch it again for this long. Without it
    // steady fire keeps an NPC from ever attacking (see SkeletonBehavior).
    const float k_staggerLockoutMs = 1200.0f;
    const float k_staggerAnimRate  = 0.35f;

    const float k_searchTurnRate   = 90.0f;    // deg/s, looking round
    const float k_stillClipSwapMs  = 200.0f;
    const float k_locoRateMax      = 3.0f;

    // Prowl once this close to the ring slot, run again when it gets further.
    const float k_prowlNear        = 1.5f;
    const float k_prowlFar         = 3.0f;

    // A blow needs the target within 60 degrees of straight ahead, and no further
    // above or below than this.
    const float k_swingFrontCos    = 0.5f;
    const float k_blowMaxHeight    = 1.5f;

    // Closer than this the swipe's lunge would carry the body through the target.
    const float k_swipeTooClose    = 1.0f;

    // No point beating its chest with the target already on top of it.
    const float k_howlMinDist      = 5.0f;

    const float k_retreatMaxMs     = 1800.0f;

    // ---- Leap ----
    const float k_leapTurnRate     = 540.0f;   // deg/s while crouching
    const float k_leapFacingCos    = 0.8f;     // roughly facing the target before it starts
    const float k_leapMaxStep      = 1.2f;     // landing height against takeoff height
    const float k_leapMinAir       = 0.8f;     // shortest flight
    const float k_leapRetryMs      = 750.0f;   // after a failed roll or a blocked path
    const float k_slamForward      = 0.55f;    // the fists land this far in front of the feet
    const float k_landedGap        = 0.6f;     // the recovery never slides closer than this
    // Measured off the clip: hips 0.64 up when standing and 1.8 higher at the top,
    // with the hands reaching 3.2.
    const float k_leapRise         = 1.8f;
    const float k_leapHeadroom     = 1.55f;
    const float k_leapMinLift      = 0.3f;     // flatter than this is not a leap

    float rand01() { return static_cast<float>(rand() % 1001) * 0.001f; }
    float randRange(float a, float b) { return a + rand01() * std::max(0.0f, b - a); }

    float feetHeight(const anax::Entity& e)
    {
        if (e.hasComponent<CCTComponent>())
        {
            if (const auto* controller = e.getComponent<CCTComponent>().controller)
                return static_cast<float>(controller->getFootPosition().y);
        }
        return e.getComponent<TransformComponent>().getPosition().Y;
    }

    vector3df flat(vector3df v) { v.Y = 0.0f; return v; }

    float flatLength(const vector3df& v) { return std::sqrt(v.X * v.X + v.Z * v.Z); }

    // World geometry only: the player's capsule is not a wall or a floor.
    RaycastData probe(const vector3df& from, const vector3df& dir, float dist)
    {
        return PhysicsManager::Get()->raycast(from, dir, dist, RHG_ANY_HIT, RHG_CHARACTER);
    }

    bool segmentClear(const vector3df& a, const vector3df& b)
    {
        vector3df d = b - a;
        const float len = d.getLength();
        if (len < 0.01f) return true;
        return !probe(a, d / len, len).hit;
    }
}

// ---------------------------------------------------------------------------

void SewerGoblinBehavior::init(anax::Entity& entity)
{
    m_state      = State::IDLE;
    m_rateJitter = randRange(0.92f, 1.08f);
    m_tauntTimer = randRange(1500.0f, 6000.0f);

    // Spread out, so a pack that arrives together does not pounce together.
    m_leapWait   = randRange(0.0f, m_leapWaitMin * 0.5f);
    pickSwing();

    // Runs in the editor too, where there is no graph: the node plays the idle.
    if (entity.hasComponent<MeshComponent>())
        playIdle(entity.getComponent<MeshComponent>());
}

// ---------------------------------------------------------------------------
// Animation
// ---------------------------------------------------------------------------

void SewerGoblinBehavior::attachGraph(anax::Entity& entity)
{
    if (!entity.hasComponent<AnimationComponent>())
    {
        entity.addComponent<AnimationComponent>();
        // anax only re-filters systems for activated entities. Without this
        // AnimationSystem never sees it and the mesh stays in its bind pose.
        entity.activate();
    }
    m_anim = &entity.getComponent<AnimationComponent>();
}

void SewerGoblinBehavior::play(MeshComponent& mc, const std::string& clip, bool loop, float rate, float fade)
{
    if (clip.empty()) return;

    if (m_anim)
        m_anim->graph.play(mc, clip.c_str(), 0, -1, loop, rate, fade);
    else
        playAnim(mc, clip);
}

void SewerGoblinBehavior::playIdle(MeshComponent& mc, float fade)
{
    play(mc, m_clipIdle, true, m_rateJitter, fade);
}

bool SewerGoblinBehavior::playing(const std::string& clip) const
{
    return m_anim && m_anim->graph.activeClip() == clip;
}

float SewerGoblinBehavior::clipProgress() const
{
    if (!m_anim) return 1.0f;

    const AnimGraph& g    = m_anim->graph;
    const float      span = static_cast<float>(g.activeClipLast() - g.activeClipBase());
    if (span <= 0.0f) return 1.0f;
    return clamp((g.frame() - static_cast<float>(g.activeClipBase())) / span, 0.0f, 1.0f);
}

// The legs run at the speed the body really moved, not the speed it wanted.
void SewerGoblinBehavior::measureLoco(const vector3df& before, const vector3df& after, float dt, float clipSpeed)
{
    const float speed = flatLength(after - before) / std::max(dt * 0.001f, 0.0001f);
    m_groundSpeed += (speed - m_groundSpeed) * 0.25f;

    const float rate = (clipSpeed > 0.001f) ? m_groundSpeed / clipSpeed : 1.0f;
    m_locoRate = clamp(rate, 0.0f, k_locoRateMax) * m_rateJitter;
}

void SewerGoblinBehavior::turnTowards(TransformComponent& tc, const vector3df& dir, float degPerSec, float dt)
{
    if (flatLength(dir) < 0.01f) return;

    if (!m_headingInit)
    {
        m_heading     = tc.getRotation().Y - m_yawOffset;
        m_headingInit = true;
    }

    float delta = rad2deg(atan2f(dir.X, dir.Z)) - m_heading;
    while (delta >  180.0f) delta -= 360.0f;
    while (delta < -180.0f) delta += 360.0f;

    const float step = degPerSec * (dt * 0.001f);
    m_heading += clamp(delta, -step, step);
    while (m_heading >  180.0f) m_heading -= 360.0f;
    while (m_heading < -180.0f) m_heading += 360.0f;

    tc.setRotation(vector3df(0.0f, m_heading + m_yawOffset, 0.0f));
}

vector3df SewerGoblinBehavior::facing() const
{
    const float rad = deg2rad(m_heading);
    return vector3df(sinf(rad), 0.0f, cosf(rad));
}

void SewerGoblinBehavior::playSound(anax::Entity& entity, const char* name)
{
    if (entity.hasComponent<SoundComponent>())
        entity.getComponent<SoundComponent>().play(name);
}

// ---------------------------------------------------------------------------
// Update
// ---------------------------------------------------------------------------

void SewerGoblinBehavior::enterChase()
{
    m_state       = State::CHASE;
    m_stateTimer  = 0.0f;
    m_stillTimer  = 0.0f;
    m_swinging    = false;
    m_taunting    = false;
    resetMovement();
    m_repathTimer = 1.0e6f;   // plan a route now, not at the next interval
}

void SewerGoblinBehavior::goIdle(MeshComponent& mc)
{
    m_state    = State::IDLE;
    m_alerted  = false;
    m_swinging = false;
    m_taunting = false;
    resetMovement();
    playIdle(mc);
}

void SewerGoblinBehavior::update(anax::Entity& entity, float dt)
{
    if (!entity.hasComponent<TransformComponent>()) return;
    auto& tc = entity.getComponent<TransformComponent>();

    // In the air the leap owns the height.
    const bool airborne = (m_state == State::LEAP && m_leapStage == LeapStage::AIR);
    if (!airborne || m_isDead)
        snapToGround(tc, dt);

    if (m_isDead || !entity.hasComponent<MeshComponent>()) return;
    attachGraph(entity);
    auto& mc = entity.getComponent<MeshComponent>();

    if (m_staggerTimer   > 0.0f) m_staggerTimer   -= dt;
    if (m_staggerLockout > 0.0f) m_staggerLockout -= dt;
    if (m_leapWait       > 0.0f) m_leapWait       -= dt;

    const entityid targetId   = findTarget(entity, dt);
    const bool     haveTarget = (targetId != _entity_null_value);

    vector3df targetPos;
    if (haveTarget)
    {
        targetPos     = target().getComponent<TransformComponent>().getPosition();
        m_targetFeetY = feetHeight(target());
    }

    // A leap is finished whatever happens to the target: it is off the ground.
    if (m_state == State::LEAP)
    {
        updateLeap(entity, tc, mc, targetId, targetPos, haveTarget, dt);
        return;
    }

    if (!haveTarget)
    {
        if (m_state != State::IDLE) goIdle(mc);
        else                        playIdle(mc);
        return;
    }

    const vector3df toTarget = flat(targetPos - tc.getPosition());
    const float     dist     = toTarget.getLength();

    if (m_state == State::IDLE)
    {
        if (m_alerted)
        {
            // Staggered, so a pack does not set off as one.
            m_alertDelay -= dt;
            if (m_alertDelay > 0.0f)
            {
                turnTowards(tc, toTarget, m_turnRate, dt);
                playIdle(mc);
                return;
            }
            enterChase();
        }
        else if (dist <= m_detectionRange && hasFreshTarget())
        {
            const int heard = callPack(entity);
            playSound(entity, "alert");

            if (heard > 0 && dist > k_howlMinDist && !m_clipHowl.empty() && rand01() < m_howlChance)
            {
                m_state      = State::HOWL;
                m_stateTimer = 0.0f;
                play(mc, m_clipHowl, false, 1.3f, 0.15f);
                return;
            }
            enterChase();
        }
        else
        {
            playIdle(mc);
            return;
        }
    }

    switch (m_state)
    {
    case State::HOWL:
        m_stateTimer += dt;
        turnTowards(tc, toTarget, m_turnRate, dt);
        if (m_stateTimer >= m_howlTime || dist < k_howlMinDist * 0.6f)
            enterChase();
        break;

    case State::CHASE:
        updateChase(entity, tc, mc, targetId, targetPos, dist, dt);
        break;

    case State::ATTACK:
        updateAttack(entity, tc, mc, targetId, targetPos, dist, dt);
        break;

    case State::RETREAT:
        updateRetreat(entity, tc, mc, dt);
        break;

    case State::SEARCH:
        // Standing where it last saw the target, looking round.
        m_stateTimer += dt;
        if (hasFreshTarget())
        {
            enterChase();
        }
        else if (m_stateTimer >= m_searchLookTime)
        {
            goIdle(mc);
        }
        else
        {
            const float rad = deg2rad(m_heading + 90.0f);
            turnTowards(tc, vector3df(sinf(rad), 0.0f, cosf(rad)), k_searchTurnRate, dt);
            playIdle(mc);
        }
        break;

    default:
        break;
    }
}

void SewerGoblinBehavior::updateChase(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc,
                                      entityid targetId, const vector3df& targetPos, float dist, float dt)
{
    if (dist > m_giveUpRange)
    {
        goIdle(mc);
        return;
    }

    const bool      seen   = hasFreshTarget();
    const vector3df myPos  = tc.getPosition();
    const vector3df pursue = (seen || !hasLastKnown()) ? targetPos : lastKnownPos();

    // Asked before the stagger return: missing one pass loses the token.
    const SquadOrder order = requestSquadOrder(entity, targetId, pursue);

    if (m_staggerTimer > 0.0f)
    {
        // Slow whatever its legs were doing. A taunt is dropped instead.
        m_taunting = false;
        if (playing(m_clipRun))       play(mc, m_clipRun,  true, k_staggerAnimRate, 0.0f);
        else if (playing(m_clipWalk)) play(mc, m_clipWalk, true, k_staggerAnimRate, 0.0f);
        else                          playIdle(mc, 0.15f);
        return;
    }

    if (seen && dist <= swingRange())
    {
        m_state    = State::ATTACK;
        m_swinging = false;
        m_cooldown = rand01() * m_cooldownMin;   // the first one comes quickly
        resetMovement();
        return;
    }

    // Pounce. Only with a token, so Squad Tokens caps these as well.
    if (seen && order.hasToken && m_leapWait <= 0.0f && dist >= m_leapNearest && dist <= m_leapFurthest &&
        m_headingInit && facing().dotProduct(flat(targetPos - myPos) / dist) >= k_leapFacingCos)
    {
        float lift = 1.0f;
        if (mc.findAnimation(m_clipLeap) && rand01() < m_leapChance && planLeap(tc, targetPos, lift))
        {
            startLeap(entity, mc, lift);
            return;
        }
        m_leapWait = k_leapRetryMs;
    }

    const float goalDist = flatLength(order.goal - myPos);
    if (order.hasToken || goalDist > k_prowlFar) m_running = true;
    else if (goalDist < k_prowlNear)             m_running = false;

    const bool moved = followPath(entity, order.goal, m_running ? m_runSpeed : m_walkSpeed, dt);
    measureLoco(myPos, tc.getPosition(), dt, m_running ? m_runClipSpeed : m_walkClipSpeed);

    m_stillTimer = moved ? 0.0f : (m_stillTimer + dt);

    if (shouldStartSearch(moved, seen, tc.getPosition(), order.goal, m_searchDelay, m_stillTimer))
    {
        m_state      = State::SEARCH;
        m_stateTimer = 0.0f;
        m_taunting   = false;
        resetMovement();
        return;
    }

    if (m_stillTimer <= k_stillClipSwapMs)
    {
        m_taunting = false;
        play(mc, m_running ? m_clipRun : m_clipWalk, true, m_locoRate, 0.2f);
        return;
    }

    // Holding its place on the ring: watch the target, and taunt now and then.
    if (seen)
        turnTowards(tc, targetPos - myPos, m_turnRate, dt);

    if (m_taunting)
    {
        if (!order.hasToken && playing(m_clipHowl) && clipProgress() < 0.97f)
            return;
        m_taunting   = false;
        m_tauntTimer = randRange(4000.0f, 9000.0f);
    }
    else if (seen && !order.hasToken && !m_clipHowl.empty())
    {
        m_tauntTimer -= dt;
        if (m_tauntTimer <= 0.0f)
        {
            m_taunting = true;
            play(mc, m_clipHowl, false, 1.3f, 0.25f);
            return;
        }
    }
    playIdle(mc);
}

void SewerGoblinBehavior::updateRetreat(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc, float dt)
{
    // No squad order here, on purpose: a goblin that stops asking gives up its
    // token, and the next one takes the opening.
    m_stateTimer += dt;

    const vector3df before = tc.getPosition();
    const bool      moved  = followPath(entity, m_retreatGoal, m_runSpeed, dt);
    measureLoco(before, tc.getPosition(), dt, m_runClipSpeed);
    m_stillTimer = moved ? 0.0f : (m_stillTimer + dt);

    if (m_stateTimer >= k_retreatMaxMs || m_stillTimer > k_stillClipSwapMs)
    {
        enterChase();
        return;
    }
    play(mc, m_clipRun, true, m_locoRate, 0.25f);
}

// ---------------------------------------------------------------------------
// Punch and swipe
// ---------------------------------------------------------------------------

void SewerGoblinBehavior::pickSwing()
{
    m_swing = (rand01() < m_swipeChance) ? Swing::SWIPE : Swing::PUNCH;
}

void SewerGoblinBehavior::updateAttack(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc,
                                       entityid targetId, const vector3df& targetPos, float dist, float dt)
{
    // Keep asking, or the token goes to someone else while this one is fighting.
    requestSquadOrder(entity, targetId, targetPos);

    const vector3df myPos    = tc.getPosition();
    const vector3df toTarget = flat(targetPos - myPos);

    if (!m_swinging)
    {
        if (dist > swingRange() * 1.25f)
        {
            enterChase();
            return;
        }

        turnTowards(tc, toTarget, m_turnRate, dt);
        playIdle(mc);

        if (m_staggerTimer > 0.0f) return;

        // Keep some room from the others while it waits.
        const vector3df drift = calcSeparation(myPos, entity);
        if (drift.getLength() > 0.001f)
        {
            tc.setPosition(myPos + slideAlongWall(myPos, drift) * m_walkSpeed * (dt * 0.001f));
            snapToGround(tc, dt);
        }

        m_cooldown -= dt;
        if (m_cooldown > 0.0f) return;

        if (m_swing == Swing::SWIPE && dist < k_swipeTooClose)
            m_swing = Swing::PUNCH;

        m_swinging   = true;
        m_blowDone   = false;
        m_stateTimer = 0.0f;
        play(mc, m_swing == Swing::SWIPE ? m_clipSwipe : m_clipPunch, false, m_attackSpeed, 0.1f);
        playSound(entity, "attack");
        return;
    }

    const bool         swipe   = (m_swing == Swing::SWIPE);
    const std::string& clip    = swipe ? m_clipSwipe : m_clipPunch;
    const float        hitFrac = swipe ? m_swipeHitFrac : m_punchHitFrac;
    const float        endFrac = swipe ? m_swipeEndFrac : m_punchEndFrac;

    // A missing clip counts as finished, so it can never hang in here.
    const float p = playing(clip) ? clipProgress() : 1.0f;

    // The swipe stops following part way through its wind-up; the punch is too
    // quick to need that.
    if (p < (swipe ? hitFrac * 0.75f : hitFrac))
        turnTowards(tc, toTarget, m_turnRate, dt);

    if (!m_blowDone && p >= hitFrac)
    {
        m_blowDone = true;

        const bool inFront = dist < 0.01f || facing().dotProduct(toTarget / dist) >= k_swingFrontCos;
        const bool level   = std::fabs(m_targetFeetY - myPos.Y) <= k_blowMaxHeight;

        if (inFront && level && dist <= (swipe ? m_swipeReach : m_punchReach))
        {
            WorldManager::Get()->gameplaySystem()->damageEntity(
                targetId, static_cast<unsigned int>(swipe ? m_swipeDamage : m_punchDamage),
                swipe ? DAMAGE_TYPE::SLASH : DAMAGE_TYPE::BLUNT, DamageContext::fromMelee(myPos));
        }
    }

    // The timer covers a clip whose cursor is not moving (Attack Speed 0).
    m_stateTimer += dt;
    if (p >= endFrac || m_stateTimer > 6000.0f)
        afterAttack(entity, tc, mc, targetPos, 0.4f);
}

void SewerGoblinBehavior::afterAttack(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc,
                                      const vector3df& targetPos, float idleFade)
{
    m_swinging = false;
    m_cooldown = randRange(m_cooldownMin, m_cooldownMax);
    pickSwing();

    if (rand01() < (isAlone(entity) ? m_retreatAlone : m_retreatChance))
    {
        const vector3df myPos = tc.getPosition();

        vector3df away = flat(myPos - targetPos);
        if (away.getLength() < 0.01f) away = facing() * -1.0f;
        away.normalize();
        away.rotateXZBy(randRange(-55.0f, 55.0f));

        m_retreatGoal = myPos + away * m_retreatDistance;

        vector3df onMesh;
        if (NavigationManager::Get() && NavigationManager::Get()->findNearestPoint(m_retreatGoal, onMesh))
            m_retreatGoal = onMesh;

        m_state      = State::RETREAT;
        m_stateTimer = 0.0f;
        m_stillTimer = 0.0f;
        resetMovement();
        m_repathTimer = 1.0e6f;

        // Free the token this frame rather than on the coordinator's next pass.
        if (entity.hasComponent<DescriptorComponent>())
            AICoordinator::Get()->release(entity.getComponent<DescriptorComponent>().id);
        return;
    }

    m_state = State::ATTACK;
    playIdle(mc, idleFade);
}

// ---------------------------------------------------------------------------
// Leap
// ---------------------------------------------------------------------------

bool SewerGoblinBehavior::findLanding(const vector3df& from, const vector3df& dir, float dist, float& landY) const
{
    const vector3df spot = from + dir * dist;

    const RaycastData ground = probe(spot + vector3df(0.0f, k_leapMaxStep + 0.3f, 0.0f),
                                     vector3df(0.0f, -1.0f, 0.0f), 2.0f * k_leapMaxStep + 0.3f);
    if (!ground.hit) return false;

    const auto& hit = ground.data.getAnyHit(0);
    if (hit.normal.y < 0.707f) return false;   // too steep to stand on
    landY = hit.position.y;

    // Off the navmesh it would be stranded.
    NavigationManager* nav = NavigationManager::Get();
    if (nav && nav->isNavMeshBuilt())
    {
        vector3df onMesh;
        if (!nav->findNearestPoint(vector3df(spot.X, landY, spot.Z), onMesh)) return false;
        if (flatLength(onMesh - spot) > 0.5f) return false;
    }
    return true;
}

bool SewerGoblinBehavior::planLeap(const TransformComponent& tc, const vector3df& targetPos, float& lift) const
{
    const vector3df from  = tc.getPosition();
    const float     scale = tc.getScale().Y;

    vector3df dir = flat(targetPos - from);
    const float dist = dir.getLength();
    if (dist < 0.01f || std::fabs(m_targetFeetY - from.Y) > k_leapMaxStep) return false;
    dir /= dist;

    const float air = std::max(k_leapMinAir, dist - m_leapStandoff);
    float landY = from.Y;
    if (!findLanding(from, dir, air, landY)) return false;

    // As high as it was animated, or as high as the ceiling allows. It goes up
    // almost on the spot, so both the start and the middle matter.
    const vector3df up(0.0f, 1.0f, 0.0f);
    const float     full = k_leapHeadroom + k_leapRise * m_leapHeight;

    lift = m_leapHeight;
    for (int i = 0; i < 2; ++i)
    {
        const vector3df   at      = from + dir * (air * 0.5f * static_cast<float>(i));
        const RaycastData ceiling = probe(at + up * 0.3f, up, full * scale);
        if (!ceiling.hit) continue;

        const float room = (ceiling.data.getAnyHit(0).position.y - from.Y) / scale;
        lift = std::min(lift, (room - k_leapHeadroom) / k_leapRise);
    }
    if (lift < k_leapMinLift) return false;

    // The flight itself, up to the top and down again, at both shoulders.
    const vector3df side(dir.Z * 0.3f, 0.0f, -dir.X * 0.3f);
    const vector3df top  = from + dir * (air * 0.5f) + up * ((0.65f + k_leapRise * lift) * scale);
    const vector3df land = vector3df(from.X, landY, from.Z) + dir * air + up * (0.7f * scale);

    for (int s = -1; s <= 1; s += 2)
    {
        const vector3df o = side * static_cast<float>(s);
        if (!segmentClear(from + up * (0.7f * scale) + o, top + o)) return false;
        if (!segmentClear(top + o, land + o)) return false;
    }
    return true;
}

void SewerGoblinBehavior::startLeap(anax::Entity& entity, MeshComponent& mc, float lift)
{
    m_state       = State::LEAP;
    m_leapStage   = LeapStage::WINDUP;
    m_stateTimer  = 0.0f;
    m_leapLift    = lift;
    m_leapTravel  = 0.0f;
    m_leapDist    = 0.0f;
    m_leapBlocked = false;
    m_blowDone    = false;
    m_leapWait    = randRange(m_leapWaitMin, m_leapWaitMax);
    resetMovement();

    // Out of the crowd until it lands: Detour would drag the agent along the mesh
    // after a body that is jumping over it. followPath signs it up again.
    releaseCrowdAgent();

    play(mc, m_clipLeap, false, m_leapSpeed, 0.12f);
    m_anim->graph.setRootMotion(true, m_leapLift);
    m_leapFrame = static_cast<float>(m_anim->graph.activeClipBase());

    playSound(entity, "leap");
}

void SewerGoblinBehavior::followRoot(TransformComponent& tc, float frame, const vector3df* keepClearOf)
{
    const AnimGraph& g = m_anim->graph;

    vector3df step = flat(g.rootOffset(frame) - g.rootOffset(m_leapFrame));
    m_leapFrame = frame;

    const float len = step.getLength() * tc.getScale().X;
    if (len < 0.00001f) return;

    // Mesh space to world. The yaw offset is part of the node's rotation, so the
    // importer's mirrored Z needs no special case.
    matrix4 rotation;
    rotation.setRotationDegrees(tc.getRotation());
    rotation.rotateVect(step);
    step.normalize();

    const vector3df pos  = tc.getPosition();
    const vector3df next = pos + slideAlongWall(pos, step) * len;

    if (keepClearOf)
    {
        const float gap = flatLength(*keepClearOf - next);
        if (gap < k_landedGap && gap < flatLength(*keepClearOf - pos)) return;
    }
    tc.setPosition(next);
}

// Takeoff: choose the landing spot and commit to it.
void SewerGoblinBehavior::launch(TransformComponent& tc, const vector3df& targetPos, float airSeconds)
{
    m_leapStage  = LeapStage::AIR;
    m_leapFrom   = tc.getPosition();
    m_leapDir    = facing();
    m_leapTravel = 0.0f;
    m_leapDist   = clamp(flatLength(targetPos - m_leapFrom) - m_leapStandoff, k_leapMinAir, m_leapFurthest);

    // The target has moved since the leap was planned, so check the new spot and
    // come down shorter if it is no good. On the spot is always allowed.
    int tries = 0;
    while (!findLanding(m_leapFrom, m_leapDir, m_leapDist, m_leapLandY))
    {
        m_leapDist *= 0.65f;
        if (++tries >= 4)
        {
            m_leapDist  = 0.0f;
            m_leapLandY = m_leapFrom.Y;
            break;
        }
    }

    // Base state: a goblin shot out of the air ragdolls with this momentum.
    m_currentSpeed = m_leapDist / std::max(0.05f, airSeconds);
}

void SewerGoblinBehavior::updateLeap(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc,
                                     entityid targetId, const vector3df& targetPos, bool haveTarget, float dt)
{
    const AnimGraph& g = m_anim->graph;

    const float base  = static_cast<float>(g.activeClipBase());
    const float span  = static_cast<float>(g.activeClipLast()) - base;
    const float frame = g.frame();
    // Something else is playing: treat the leap as over.
    const float p     = playing(m_clipLeap) ? clipProgress() : 1.0f;

    const float takeoff = base + m_leapTakeoffFrac * span;
    const float landing = base + m_leapLandFrac * span;

    m_stateTimer += dt;
    const bool timedOut = m_stateTimer > 10000.0f;

    // Not an if/else chain: a long frame may cross more than one of these.
    if (m_leapStage == LeapStage::WINDUP)
    {
        if (haveTarget)
            turnTowards(tc, targetPos - tc.getPosition(), k_leapTurnRate, dt);

        followRoot(tc, std::min(frame, takeoff), nullptr);

        if (p >= m_leapTakeoffFrac)
        {
            const float fps = static_cast<float>(std::max(1, mc.fps)) * std::max(0.05f, m_leapSpeed);
            launch(tc, haveTarget ? targetPos : tc.getPosition() + facing() * m_leapNearest,
                   (landing - takeoff) / fps);
        }
    }

    if (m_leapStage == LeapStage::AIR)
    {
        // How much of the flight is done, by the clip's own travel, so the speed
        // through the air is the animator's. By time if a clip does not travel.
        const float start = flatLength(g.rootOffset(takeoff));
        const float whole = flatLength(g.rootOffset(landing)) - start;
        const float t = clamp((whole > 0.05f)
                                  ? (flatLength(g.rootOffset(std::min(frame, landing))) - start) / whole
                                  : (frame - takeoff) / std::max(1.0f, landing - takeoff),
                              0.0f, 1.0f);

        const vector3df pos  = tc.getPosition();
        const float     next = std::max(m_leapTravel, m_leapDist * t);

        // The path was clear at takeoff. A door may have closed since.
        if (!m_leapBlocked && next > m_leapTravel)
        {
            const float rise = std::max(0.0f, g.rootOffset(frame).Y) * m_leapLift;
            const RaycastData wall = probe(pos + vector3df(0.0f, (0.5f + rise) * tc.getScale().Y, 0.0f),
                                           m_leapDir, (next - m_leapTravel) + m_agentRadius);
            if (wall.hit && wall.data.getAnyHit(0).normal.y < 0.707f)
            {
                m_leapBlocked  = true;
                m_currentSpeed = 0.0f;
            }
        }
        if (!m_leapBlocked)
            m_leapTravel = next;

        vector3df at = m_leapFrom + m_leapDir * m_leapTravel;
        at.Y = m_leapFrom.Y + (m_leapLandY - m_leapFrom.Y) * t;
        tc.setPosition(at);

        if (p >= m_leapLandFrac)
        {
            m_leapStage    = LeapStage::LANDED;
            m_leapFrame    = landing;
            m_currentSpeed = 0.0f;
            playSound(entity, "land");
        }
    }

    if (m_leapStage != LeapStage::LANDED && !timedOut)
        return;

    followRoot(tc, std::max(m_leapFrame, frame), haveTarget ? &targetPos : nullptr);

    if (!m_blowDone && p >= m_leapHitFrac)
    {
        m_blowDone = true;

        const vector3df fists = tc.getPosition() + facing() * k_slamForward;
        if (haveTarget && flatLength(targetPos - fists) <= m_leapRadius &&
            std::fabs(m_targetFeetY - fists.Y) <= k_blowMaxHeight)
        {
            WorldManager::Get()->gameplaySystem()->damageEntity(
                targetId, static_cast<unsigned int>(m_leapDamage), DAMAGE_TYPE::BLUNT,
                DamageContext::fromMelee(tc.getPosition()));
        }
    }

    if (p >= m_leapEndFrac || timedOut)
    {
        // It ends in a deep crouch, so getting up needs the longer blend.
        if (haveTarget) afterAttack(entity, tc, mc, targetPos, 0.5f);
        else            goIdle(mc);
    }
}

// ---------------------------------------------------------------------------
// Pack
// ---------------------------------------------------------------------------

// Tell every goblin in Pack Radius where the target is. Returns how many listened.
int SewerGoblinBehavior::callPack(anax::Entity& self)
{
    const anax::Entity& prey = target();
    if (!prey.isValid() || !prey.hasComponent<TransformComponent>()) return 0;

    const vector3df seenAt = prey.getComponent<TransformComponent>().getPosition();
    const vector3df myPos  = self.getComponent<TransformComponent>().getPosition();

    int heard = 0;
    for (auto& other : WorldManager::Get()->world()->getEntities())
    {
        if (!other.isValid() || other == self) continue;
        if (!other.hasComponent<BehaviorComponent>() || !other.hasComponent<TransformComponent>()) continue;

        auto* goblin = dynamic_cast<SewerGoblinBehavior*>(other.getComponent<BehaviorComponent>().behavior.get());
        if (!goblin) continue;

        const vector3df pos = other.getComponent<TransformComponent>().getPosition();
        if (pos.getDistanceFromSQ(myPos) > m_packRadius * m_packRadius) continue;

        anax::Entity handle = other;
        if (goblin->hearPack(handle, prey, seenAt)) ++heard;
    }
    return heard;
}

bool SewerGoblinBehavior::hearPack(anax::Entity& self, const anax::Entity& prey, const vector3df& seenAt)
{
    if (m_isDead || m_alerted) return false;
    if (m_state != State::IDLE && m_state != State::SEARCH) return false;
    if (!adoptTarget(self, prey, seenAt)) return false;

    m_state      = State::IDLE;
    m_alerted    = true;
    m_alertDelay = rand01() * m_packDelayMax;
    return true;
}

bool SewerGoblinBehavior::isAlone(anax::Entity& self) const
{
    const vector3df myPos = self.getComponent<TransformComponent>().getPosition();

    for (auto& other : WorldManager::Get()->world()->getEntities())
    {
        if (!other.isValid() || other == self) continue;
        if (!other.hasComponent<BehaviorComponent>() || !other.hasComponent<TransformComponent>()) continue;

        const auto* goblin =
            dynamic_cast<const SewerGoblinBehavior*>(other.getComponent<BehaviorComponent>().behavior.get());
        if (!goblin || goblin->m_isDead) continue;

        const vector3df pos = other.getComponent<TransformComponent>().getPosition();
        if (pos.getDistanceFromSQ(myPos) <= m_packRadius * m_packRadius) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------

void SewerGoblinBehavior::persist(anax::Entity& entity, float /*dt*/)
{
    if (m_isDead || !entity.hasComponent<DamageReceiverComponent>()) return;
    auto& drc = entity.getComponent<DamageReceiverComponent>();

    // The one didReceiveDamage() for this entity: reading it clears it.
    if (drc.didReceiveDamage())
    {
        // An attack under way is never interrupted, least of all in mid-air.
        const bool canFlinch = !m_swinging && m_state != State::LEAP && m_state != State::RETREAT;
        if (canFlinch && m_staggerLockout <= 0.0f)
        {
            m_staggerTimer   = m_staggerTime;
            m_staggerLockout = m_staggerTime + k_staggerLockoutMs;
        }

        m_damageToggle = !m_damageToggle;
        playSound(entity, m_damageToggle ? "damage_1" : "damage_2");
    }

    if (!handleDeath(entity, m_clipDie, "die")) return;

    m_state = State::DEAD;

    // No ragdoll: the graph still drives the node, so end on a clip through it.
    if (!m_ragdolled && entity.hasComponent<MeshComponent>())
    {
        m_anim = entity.hasComponent<AnimationComponent>() ? &entity.getComponent<AnimationComponent>() : nullptr;

        auto& mc = entity.getComponent<MeshComponent>();
        if (!m_clipDie.empty()) play(mc, m_clipDie, false, 1.0f, 0.15f);
        else                    play(mc, m_clipIdle, true, 0.0f, 0.15f);
    }
}
