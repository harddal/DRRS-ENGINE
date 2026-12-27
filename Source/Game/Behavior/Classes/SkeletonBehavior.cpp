#include "SkeletonBehavior.h"

#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Engine/World/Components/SoundComponent.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/AnimationComponent.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Game/Components/BehaviorComponent.h"
#include "Game/Components/DamageReceiverComponent.h"
#include "Utility/Utility.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

// windows.h leaks min/max macros in through the engine headers; they turn
// every std::min/std::max below into "illegal token on right side of '::'".
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

using namespace irr::core;

namespace
{
    // Same values and reasoning as MeleeZombieBehavior.
    const float k_searchTurnRate  = 70.0f;   // deg/s, looking round on arrival
    const float k_staggerAnimRate = 0.35f;
    const float k_stillClipSwapMs = 250.0f;

    // After a flinch, further hits do not flinch it again for this long. Without
    // it, steady fire (anything faster than one hit per Stagger Time) kept the
    // skeleton permanently staggered -- and a staggered skeleton never starts a
    // swing, so the player took no damage at all while shooting it.
    const float k_staggerLockoutMs = 1000.0f;

    // Run/walk hysteresis: stop running this much INSIDE Run Distance, so a
    // target hovering at the boundary does not flip the clip every frame.
    const float k_runHysteresis = 2.0f;

    // A swing connects only if the target is roughly in front at the swing
    // frame -- cos(60 deg). Sidestepping a committed heavy is the counterplay.
    const float k_swingFrontCos = 0.5f;

    // Cross-fade lengths, per kind of transition (see AnimGraph::play): a strike
    // wants a short fade or the wind-up reads as mush; settling back to idle
    // after a swing wants a long one -- that is the jump cut being fixed.
    const float k_fadeStrike  = 0.12f;
    const float k_fadeShout   = 0.15f;
    const float k_fadeLoco    = 0.20f;
    const float k_fadeSettle  = 0.30f;
    // Swing -> idle. 0.3 left a visible head snap (the attack ends head-down).
    const float k_fadeRecover = 0.50f;
    // Standing -> crawl. Long, because there is no fall clip yet and a short
    // blend reads as a teleport to the floor. Set Clip Fall to replace it.
    const float k_fadeDrop    = 0.60f;

    // Locomotion playback rate is actual speed / clip speed, capped so a body
    // shoved by the crowd does not flail at 10x.
    const float k_locoRateMax = 3.0f;

    float rand01() { return static_cast<float>(rand() % 1001) * 0.001f; }

    float flatDist(const vector3df& a, const vector3df& b)
    {
        vector3df d = b - a;
        d.Y = 0.0f;
        return d.getLength();
    }
}

// ---------------------------------------------------------------------------

void SkeletonBehavior::init(anax::Entity& entity)
{
    // Rolled per skeleton so a horde is not uniform: half idle on the alt clip,
    // and Crawl Chance decides which ones lose their legs. init() runs AFTER
    // applyPropertiesToBehavior, so these read the .ent's values.
    m_useAltIdle     = (rand() % 2) == 1;
    m_animRateJitter = 0.92f + rand01() * 0.16f;
    m_willCrawl  = rand01() < m_crawlChance;

    // ParticleManager only spawns effects it has been told about -- spawn()
    // by name alone logs "unknown effect" and draws nothing.
    if (auto* pm = ParticleManager::Get())
        pm->precache("bone_chips", _asset_psys("bone_chips"));

    m_state = State::IDLE;
    if (!entity.hasComponent<MeshComponent>()) return;
    play(entity.getComponent<MeshComponent>(), idleClip(), true, true);
}

// ---------------------------------------------------------------------------
// Clip helpers
// ---------------------------------------------------------------------------

void SkeletonBehavior::play(MeshComponent& mc, const std::string& clip, bool loop,
                            bool randomPhase, bool restart, float fadeOverride)
{
    if (clip.empty()) return;

    if (m_anim)
    {
        const bool loco = (clip == m_clipWalk || clip == m_clipRun || clip == m_clipCrawl);
        const float rate = loco ? m_locoRate : m_animRateJitter;

        float fade = k_fadeLoco;
        if (fadeOverride >= 0.0f)                             fade = fadeOverride;
        else if (clip == m_clipLight || clip == m_clipHeavy)       fade = k_fadeStrike;
        else if (clip == m_clipScream || clip == m_clipFall)  fade = k_fadeShout;
        else if (clip == m_clipIdle || clip == m_clipIdleAlt ||
                 clip == m_clipCrawlAttack)                  fade = k_fadeSettle;

        // Re-issuing the clip already playing only updates its rate (that is
        // what lets callers do this every frame). A one-shot that must start
        // over goes through idle first, which opens a fresh state.
        if (restart && m_anim->graph.activeClip() == clip)
            m_anim->graph.play(mc, idleClip().c_str(), 0, -1, true, m_animRateJitter, 0.0f);

        m_anim->graph.play(mc, clip.c_str(), 0, -1, loop, rate, fade);
        return;
    }

    if (!mc.node) return;

    // playAnim refuses to re-issue the clip already playing (that guard is what
    // keeps looping clips from pinning to frame 0). A second swing in a row
    // needs exactly that re-issue, so clear the name first.
    if (restart) mc.lastPlayedAnimation.name.clear();

    const bool changed = (mc.lastPlayedAnimation.name != clip);
    playAnim(mc, clip);

    if (!changed || mc.lastPlayedAnimation.name != clip) return;   // unchanged, or missing clip

    // Forced here, not trusted from the .anim: the importer guesses loop flags
    // from clip names, and "Zombie Crawl" / "Zombie Eating On Floor" come out
    // as one-shots.
    mc.node->setLoopMode(loop);

    if (randomPhase)
    {
        const vector2di& f = mc.lastPlayedAnimation.frames;
        if (f.Y > f.X)
            mc.node->setCurrentFrame(static_cast<irr::f32>(f.X + rand() % (f.Y - f.X + 1)));
    }
}

float SkeletonBehavior::clipProgress(MeshComponent& mc) const
{
    if (m_anim)
    {
        const AnimGraph& g = m_anim->graph;
        const float span = static_cast<float>(g.activeClipLast() - g.activeClipBase());
        if (span <= 0.0f) return 1.0f;
        const float p = (g.frame() - static_cast<float>(g.activeClipBase())) / span;
        return std::max(0.0f, std::min(1.0f, p));
    }

    if (!mc.node) return 1.0f;
    const vector2di& f = mc.lastPlayedAnimation.frames;
    const float span = static_cast<float>(f.Y - f.X);
    if (span <= 0.0f) return 1.0f;
    const float p = (mc.node->getFrameNr() - static_cast<float>(f.X)) / span;
    return std::max(0.0f, std::min(1.0f, p));
}

std::string SkeletonBehavior::currentClip(MeshComponent& mc) const
{
    return m_anim ? m_anim->graph.activeClip() : mc.lastPlayedAnimation.name;
}

void SkeletonBehavior::holdStill(MeshComponent& mc, const std::string& clip)
{
    m_locoRate = 0.0f;
    play(mc, clip, true);
    if (!m_anim && mc.node) mc.node->setAnimationSpeed(0.0f);
}

void SkeletonBehavior::measureLoco(const vector3df& before, const vector3df& after,
                                   float dt, float clipSpeed)
{
    const float secs  = std::max(dt * 0.001f, 0.0001f);
    const float speed = flatDist(before, after) / secs;

    // Smoothed: per-frame displacement is noisy (ground smoothing, wall slide,
    // crowd nudges) and the legs should not stutter with it.
    m_groundSpeed += (speed - m_groundSpeed) * 0.25f;

    const float rate = (clipSpeed > 0.001f) ? m_groundSpeed / clipSpeed : 1.0f;
    m_locoRate = std::max(0.0f, std::min(k_locoRateMax, rate)) * m_animRateJitter;
}

void SkeletonBehavior::attachGraph(anax::Entity& entity)
{
    m_anim = nullptr;
    if (!entity.hasComponent<MeshComponent>()) return;

    // Added here, at runtime, exactly as PlayerControllerTPS does: the .ent
    // does not carry it, and init() also runs in the editor.
    if (!entity.hasComponent<AnimationComponent>())
    {
        entity.addComponent<AnimationComponent>();

        // LOAD-BEARING: anax re-filters systems only for entities in its
        // activated queue. Without this AnimationSystem never sees the entity
        // and the skeleton freezes in its bind pose.
        entity.activate();
    }
    m_anim = &entity.getComponent<AnimationComponent>();
}

// ---------------------------------------------------------------------------

void SkeletonBehavior::update(anax::Entity& entity, float dt)
{
    if (!entity.hasComponent<TransformComponent>()) return;
    auto& tc = entity.getComponent<TransformComponent>();

    snapToGround(tc, dt);

    if (m_isDead) return;
    if (!entity.hasComponent<MeshComponent>()) return;
    attachGraph(entity);
    auto& mc = entity.getComponent<MeshComponent>();

    if (m_staggerTimer > 0.0f) m_staggerTimer -= dt;
    if (m_staggerLockout > 0.0f) m_staggerLockout -= dt;
    const bool staggered = (m_staggerTimer > 0.0f);

    // The drop to the floor. Nothing else happens until it has landed.
    if (m_state == State::FALL)
    {
        m_stateTimer += dt;
        const sAnimationData* a = mc.findAnimation(m_clipFall);
        const float lenMs = a ? (a->frames.Y - a->frames.X) * 1000.0f / std::max(1, mc.fps) : 0.0f;
        if (clipProgress(mc) >= 0.999f || m_stateTimer > lenMs + 500.0f)
        {
            m_state = State::CHASE;
            resetMovement();
            play(mc, m_clipCrawl, true);
        }
        return;
    }

    const entityid targetId = findTarget(entity, dt);
    if (targetId == _entity_null_value)
    {
        if (m_state != State::IDLE)
        {
            m_state = State::IDLE;
            m_swing = Swing::NONE;
            resetMovement();
        }
        m_alerted     = false;
        m_hasScreamed = false;

        if (m_crawling)
        {
            holdStill(mc, m_clipCrawl);   // lie still
        }
        else
        {
            play(mc, idleClip(), true, true);
        }
        return;
    }

    const anax::Entity& target = this->target();
    const vector3df myPos     = tc.getPosition();
    const vector3df targetPos = target.getComponent<TransformComponent>().getPosition();

    vector3df delta = targetPos - myPos;
    delta.Y = 0.0f;
    const float dist = delta.getLength();

    if (m_crawling)
    {
        updateCrawler(entity, tc, mc, targetId, targetPos, delta, dist, staggered, dt);
        return;
    }

    // ---- State transitions ----
    if (m_state == State::IDLE)
    {
        if (m_alerted)
        {
            // Told by a scream. Staggered start so a woken horde does not lurch
            // off in perfect unison.
            m_alertDelay -= dt;
            if (m_alertDelay > 0.0f)
            {
                if (dist > 0.01f) faceTowards(tc, delta / dist);
                play(mc, idleClip(), true, true);
                return;
            }
            m_state = State::CHASE;
            resetMovement();
            m_stillTimer  = 0.0f;
            m_repathTimer = 99999.0f;
        }
        else if (dist <= m_detectionRange && hasFreshTarget())
        {
            // First to see it shouts. Range-gated AND fresh, for the same reason
            // as the zombie: retention is permanent, so range alone would
            // re-engage through a wall.
            if (!m_hasScreamed && !m_clipScream.empty() && rand01() < m_screamChance)
            {
                m_hasScreamed = true;
                m_state       = State::SCREAM;
                m_stateTimer  = 0.0f;
                resetMovement();
                if (dist > 0.01f) faceTowards(tc, delta / dist);
                play(mc, m_clipScream, false, false, true);
                if (entity.hasComponent<SoundComponent>())
                    entity.getComponent<SoundComponent>().play("alert");
                screamAlert(entity);
                return;
            }

            m_hasScreamed = true;   // one chance per engagement
            m_state = State::CHASE;
            resetMovement();
            m_stillTimer  = 0.0f;
            m_repathTimer = 99999.0f;
        }
        else
        {
            play(mc, idleClip(), true, true);
            return;
        }
    }

    if (m_state == State::SCREAM)
    {
        m_stateTimer += dt;
        if (dist > 0.01f) faceTowards(tc, delta / dist);

        // Something walked right up to it mid-scream: stop shouting and swing.
        if (dist <= m_attackRange || m_stateTimer >= m_screamTime)
        {
            m_state = State::CHASE;
            resetMovement();
            m_stillTimer  = 0.0f;
            m_repathTimer = 99999.0f;
        }
        else
        {
            return;
        }
    }

    if (m_state == State::CHASE)
    {
        if (dist <= m_attackRange)
        {
            m_state    = State::ATTACK;
            m_swing    = Swing::NONE;
            m_cooldown = rand01() * m_cooldownMin;   // first swing comes quickly
            resetMovement();
        }
        else if (dist > m_giveUpRange)
        {
            m_state       = State::IDLE;
            m_alerted     = false;
            m_hasScreamed = false;
            resetMovement();
            play(mc, idleClip(), true, true);
            return;
        }
    }

    if (m_state == State::SEARCH)
    {
        if (hasFreshTarget())
        {
            m_state       = State::CHASE;
            m_stillTimer  = 0.0f;
            resetMovement();
            m_repathTimer = 99999.0f;
        }
        else if (m_stateTimer >= m_searchLookTime)
        {
            m_state       = State::IDLE;
            m_alerted     = false;
            m_hasScreamed = false;
            resetMovement();
            play(mc, idleClip(), true, true);
            return;
        }
    }

    // Never abandon a swing half way: leave ATTACK only between swings.
    if (m_state == State::ATTACK && m_swing == Swing::NONE && dist > m_attackRange * 1.25f)
    {
        m_state       = State::CHASE;
        m_stillTimer  = 0.0f;
        resetMovement();
        m_repathTimer = 99999.0f;
    }

    // ---- CHASE ----
    if (m_state == State::CHASE)
    {
        const bool      seen   = hasFreshTarget();
        const vector3df pursue = (seen || !hasLastKnown()) ? targetPos : lastKnownPos();

        // Asked BEFORE the stagger return: AICoordinator drops any member that
        // misses one 50 ms pass, so a flinch would otherwise cost the token.
        const SquadOrder order = requestSquadOrder(entity, targetId, pursue);

        if (staggered)
        {
            m_locoRate = k_staggerAnimRate * m_animRateJitter;
            if (m_anim)
                play(mc, currentClip(mc), true);
            else if (mc.node)
                mc.node->setAnimationSpeed(static_cast<irr::f32>(mc.fps) * k_staggerAnimRate);
            return;
        }

        // Run while the thing it is after is far away; shamble once close. The
        // test is against the PURSUED point, not the ring slot, so a skeleton
        // holding its slot 3 m out walks rather than sprinting on the spot.
        const float pursueDist = flatDist(myPos, pursue);
        if (!m_running && pursueDist > m_runDistance)
            m_running = true;
        else if (m_running && pursueDist < m_runDistance - k_runHysteresis)
            m_running = false;

        const float speed = m_running ? m_runSpeed : m_walkSpeed;
        const bool  moved = followPath(entity, order.goal, speed, dt);
        measureLoco(myPos, tc.getPosition(), dt, m_running ? m_runClipSpeed : m_walkClipSpeed);

        m_stillTimer = moved ? 0.0f : (m_stillTimer + dt);

        if (shouldStartSearch(moved, seen, tc.getPosition(), order.goal,
                              m_searchDelay, m_stillTimer))
        {
            m_state      = State::SEARCH;
            m_stateTimer = 0.0f;
            resetMovement();
            play(mc, idleClip(), true);
            return;
        }

        if (m_stillTimer > k_stillClipSwapMs)
            play(mc, idleClip(), true, true);
        else
            play(mc, m_running ? m_clipRun : m_clipWalk, true, true);
        return;
    }

    // ---- SEARCH: stand on the last known position and look round ----
    if (m_state == State::SEARCH)
    {
        if (staggered) return;
        m_stateTimer += dt;
        m_heading    += k_searchTurnRate * (dt * 0.001f);
        while (m_heading >  180.0f) m_heading -= 360.0f;
        while (m_heading < -180.0f) m_heading += 360.0f;
        tc.setRotation(vector3df(0.0f, m_heading + m_yawOffset, 0.0f));
        return;
    }

    // ---- ATTACK ----
    if (m_state == State::ATTACK)
    {
        // Keep asking while swinging. The squad prunes members that stop
        // asking, and a token released on reaching the target lets the NEXT
        // skeleton close too -- the cap would only limit approachers, never
        // attackers. Holding it is what makes Squad Tokens mean "this many
        // swing at once". (Revocation is on lost LOS only, so a skeleton in
        // melee keeps it.)
        requestSquadOrder(entity, targetId, targetPos);

        if (m_swing != Swing::NONE)
        {
            updateSwing(entity, tc, mc, targetId, delta, dist, dt);
            return;
        }

        if (dist > 0.01f) faceTowards(tc, delta / dist);
        play(mc, idleClip(), true);

        // Keep a little room from the others while waiting between swings.
        if (!staggered)
        {
            const vector3df drift = calcSeparation(myPos, entity);
            if (drift.getLength() > 0.001f)
            {
                const vector3df step = slideAlongWall(myPos, drift);
                tc.setPosition(myPos + step * m_walkSpeed * (dt * 0.001f));
                snapToGround(tc, dt);
            }
        }

        m_cooldown -= dt;
        if (m_cooldown <= 0.0f && !staggered)
            startSwing(entity, mc);
    }
}

// ---------------------------------------------------------------------------
// Swings
// ---------------------------------------------------------------------------

void SkeletonBehavior::startSwing(anax::Entity& entity, MeshComponent& mc)
{
    m_swing      = (rand01() < m_heavyChance) ? Swing::HEAVY : Swing::LIGHT;
    m_swingHit   = false;
    m_swingTimer = 0.0f;

    const std::string& clip = (m_swing == Swing::HEAVY) ? m_clipHeavy : m_clipLight;
    play(mc, clip, false, false, true);

    if (entity.hasComponent<SoundComponent>())
        entity.getComponent<SoundComponent>().play("attack");
}

void SkeletonBehavior::updateSwing(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc,
                                   entityid targetId, const vector3df& delta, float dist, float dt)
{
    const bool        heavy   = (m_swing == Swing::HEAVY);
    const std::string& clip   = heavy ? m_clipHeavy : m_clipLight;
    const float       hitFrac = heavy ? m_heavyHitFrac : m_lightHitFrac;
    const float       endFrac = heavy ? m_heavyEndFrac : m_lightEndFrac;

    m_swingTimer += dt;

    // A missing clip, or a clip that is somehow not the one now playing, must
    // not hang the skeleton in ATTACK forever: resolve the blow, finish.
    const bool clipOk = (currentClip(mc) == clip);
    const float p = clipOk ? clipProgress(mc) : 1.0f;

    // Track the target through the wind-up. A heavy stops tracking part way
    // through it -- that is the window to sidestep.
    const float trackUntil = heavy ? hitFrac * m_heavyTrackFrac : hitFrac;
    if (p < trackUntil && dist > 0.01f)
        faceTowards(tc, delta / dist);

    if (!m_swingHit && p >= hitFrac)
    {
        m_swingHit = true;

        const float facingRad = deg2rad(tc.getRotation().Y - m_yawOffset);
        const vector3df facing(sinf(facingRad), 0.0f, cosf(facingRad));
        const bool inFront = dist < 0.01f || facing.dotProduct(delta / dist) >= k_swingFrontCos;

        if (dist <= m_attackReach && inFront)
        {
            WorldManager::Get()->gameplaySystem()->damageEntity(
                targetId, static_cast<unsigned int>(heavy ? m_heavyDamage : m_lightDamage),
                heavy ? DAMAGE_TYPE::BLUNT : DAMAGE_TYPE::SLASH, DamageContext::fromMelee(tc.getPosition()));
        }
    }

    // Watchdog: the clip's own length plus a margin. Covers a node whose frame
    // counter is not advancing (speed 0) and the missing-clip case above.
    const sAnimationData* a = mc.findAnimation(clip);
    const float lenMs = a ? (a->frames.Y - a->frames.X) * 1000.0f / std::max(1, mc.fps) : 0.0f;

    if (p >= endFrac - 0.001f || m_swingTimer > lenMs + 1000.0f)
    {
        m_swing    = Swing::NONE;
        m_cooldown = m_cooldownMin + rand01() * std::max(0.0f, m_cooldownMax - m_cooldownMin);
        play(mc, idleClip(), true, false, false, k_fadeRecover);
    }
}

// ---------------------------------------------------------------------------
// Crawl
// ---------------------------------------------------------------------------

void SkeletonBehavior::enterCrawl(anax::Entity& entity, MeshComponent& mc)
{
    m_crawling     = true;
    m_swing        = Swing::NONE;
    m_running      = false;
    m_staggerTimer = 0.0f;
    m_crawlBiteTimer = 0.0f;
    resetMovement();

    // Out of the squad now, so its attack token frees this frame. A crawler
    // never asks again: it goes straight for the ankles, and it must NOT ask
    // with a different mode -- the squad's mode is last-writer-wins and would
    // flip for every standing skeleton on the same target.
    if (entity.hasComponent<DescriptorComponent>())
        AICoordinator::Get()->release(entity.getComponent<DescriptorComponent>().id);

    if (!m_clipFall.empty() && mc.findAnimation(m_clipFall))
    {
        m_state      = State::FALL;
        m_stateTimer = 0.0f;
        play(mc, m_clipFall, false, false, true);
    }
    else
    {
        // No fall clip: a long blend down to the crawl stands in for one.
        if (m_state != State::IDLE) m_state = State::CHASE;
        play(mc, m_clipCrawl, true, true, false, k_fadeDrop);
    }
}

void SkeletonBehavior::updateCrawler(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc,
                                     entityid targetId, const vector3df& targetPos,
                                     const vector3df& delta, float dist, bool /*staggered*/, float dt)
{
    const bool seen = hasFreshTarget();

    if (m_state == State::IDLE || m_state == State::SCREAM)
    {
        if ((dist <= m_detectionRange && seen) || m_alerted)
        {
            m_state = State::CHASE;
            resetMovement();
            m_repathTimer = 99999.0f;
        }
        else
        {
            holdStill(mc, m_clipCrawl);
            return;
        }
    }

    if (m_state == State::SEARCH)
    {
        if (seen)
        {
            m_state = State::CHASE;
            resetMovement();
            m_repathTimer = 99999.0f;
        }
        else
        {
            // A crawler does not spin round on the floor; it just lies there
            // for the look time and then gives up.
            m_stateTimer += dt;
            holdStill(mc, m_clipCrawl);
            if (m_stateTimer >= m_searchLookTime)
            {
                m_state       = State::IDLE;
                m_alerted     = false;
                m_hasScreamed = false;
            }
            return;
        }
    }

    // Gnaw. Enter at Crawl Reach, keep at it out to 1.25x so a target shuffling
    // on the spot does not flip it in and out every frame.
    const float biteRange = (m_state == State::ATTACK) ? m_crawlAttackRange * 1.25f : m_crawlAttackRange;
    if (dist <= biteRange)
    {
        if (m_state != State::ATTACK)
        {
            m_state          = State::ATTACK;
            m_crawlBiteTimer = m_crawlAttackDelay * 0.5f;   // first bite comes quickly
            resetMovement();
        }

        if (dist > 0.01f) faceTowards(tc, delta / dist);
        play(mc, m_clipCrawlAttack, true, true);

        m_crawlBiteTimer += dt;
        if (m_crawlBiteTimer >= m_crawlAttackDelay)
        {
            m_crawlBiteTimer = 0.0f;
            WorldManager::Get()->gameplaySystem()->damageEntity(
                targetId, static_cast<unsigned int>(m_crawlDamage),
                DAMAGE_TYPE::PIERCE, DamageContext::fromMelee(tc.getPosition())); // a bite
            if (entity.hasComponent<SoundComponent>())
                entity.getComponent<SoundComponent>().play("attack");
        }
        return;
    }

    if (m_state == State::ATTACK)
    {
        m_state = State::CHASE;
        resetMovement();
        m_repathTimer = 99999.0f;
    }

    if (dist > m_giveUpRange)
    {
        m_state       = State::IDLE;
        m_alerted     = false;
        m_hasScreamed = false;
        resetMovement();
        return;
    }

    // CHASE on the floor. No squad order -- see enterCrawl.
    const vector3df pursue = (seen || !hasLastKnown()) ? targetPos : lastKnownPos();
    const vector3df before = tc.getPosition();
    const bool moved = followPath(entity, pursue, m_crawlSpeed, dt);
    measureLoco(before, tc.getPosition(), dt, m_crawlClipSpeed);

    // The crawl clip stays on even when blocked: applyAnimSpeed fades it to a
    // stop, which on the floor reads as resting, not as walking in place.
    play(mc, m_clipCrawl, true, true);

    m_stillTimer = moved ? 0.0f : (m_stillTimer + dt);

    if (shouldStartSearch(moved, seen, tc.getPosition(), pursue,
                          m_searchDelay, m_stillTimer))
    {
        m_state      = State::SEARCH;
        m_stateTimer = 0.0f;
        resetMovement();
    }
}

// ---------------------------------------------------------------------------
// Horde alert
// ---------------------------------------------------------------------------

void SkeletonBehavior::screamAlert(anax::Entity& self)
{
    if (m_alertRadius <= 0.0f) return;

    const anax::Entity& tgt = target();
    if (!tgt.isValid() || !tgt.hasComponent<TransformComponent>()) return;
    if (!self.hasComponent<TransformComponent>()) return;

    const vector3df seenAt = tgt.getComponent<TransformComponent>().getPosition();
    const vector3df myPos  = self.getComponent<TransformComponent>().getPosition();
    const float     r2     = m_alertRadius * m_alertRadius;

    for (auto& other : WorldManager::Get()->world()->getEntities())
    {
        if (!other.isValid() || other == self) continue;
        if (!other.hasComponent<BehaviorComponent>() || !other.hasComponent<TransformComponent>()) continue;

        auto* sk = dynamic_cast<SkeletonBehavior*>(other.getComponent<BehaviorComponent>().behavior.get());
        if (!sk) continue;

        if (other.getComponent<TransformComponent>().getPosition().getDistanceFromSQ(myPos) > r2) continue;

        anax::Entity e = other;   // hearAlert wants a mutable handle; Entity is a cheap copy
        sk->hearAlert(e, tgt, seenAt);
    }
}

bool SkeletonBehavior::hearAlert(anax::Entity& self, const anax::Entity& tgt, const vector3df& seenAt)
{
    // Only a skeleton that is not already busy reacts. One already chasing,
    // swinging or screaming has its own picture of the fight.
    if (m_isDead || m_state != State::IDLE || m_alerted) return false;
    if (!adoptTarget(self, tgt, seenAt)) return false;

    m_alerted     = true;
    m_hasScreamed = true;   // alerted ones do not scream again: one sighting, one shout
    m_alertDelay  = rand01() * m_alertDelayMax;
    return true;
}

// ---------------------------------------------------------------------------

void SkeletonBehavior::persist(anax::Entity& entity, float dt)
{
    if (m_isDead) return;
    if (!entity.hasComponent<DamageReceiverComponent>()) return;
    auto& drc = entity.getComponent<DamageReceiverComponent>();

    // Never ADDED here -- update() owns that. Only picked up, so enterCrawl and
    // the death fallback below play through the same path as everything else.
    m_anim = entity.hasComponent<AnimationComponent>() ? &entity.getComponent<AnimationComponent>() : nullptr;

    // The ONE didReceiveDamage() read for this entity -- it is consuming, see
    // CharacterBehavior::handleDeath. Stagger, sounds and bone chips all hang
    // off this single call site.
    if (drc.didReceiveDamage())
    {
        // A swing in progress is not interrupted: a horde that flinches out of
        // every attack would never land one. Crawlers do not flinch either.
        if (!m_crawling && m_swing == Swing::NONE && m_staggerLockout <= 0.0f)
        {
            m_staggerTimer   = m_staggerTime;
            m_staggerLockout = m_staggerTime + k_staggerLockoutMs;
        }

        if (entity.hasComponent<SoundComponent>())
        {
            m_dmgToggle = !m_dmgToggle;
            entity.getComponent<SoundComponent>().play(m_dmgToggle ? "damage_1" : "damage_2");
        }

        // Bone, not blood: bloodType() is IMPACT_NONE, so GameplaySystem draws
        // nothing for this hit and the chips are ours to throw.
        if (drc.lastHit.valid)
        {
            if (auto* pm = ParticleManager::Get())
            {
                const vector3df& p = drc.lastHit.point;
                const uint32_t h = pm->spawn("bone_chips", SPK::Vector3D(p.X, p.Y, p.Z));
                if (h)
                {
                    vector3df n = drc.lastHit.normal;
                    if (n.getLengthSQ() < 0.0001f) n.set(0.0f, 1.0f, 0.0f);
                    pm->setEmitterDirection(h, n.normalize());
                }
            }
        }
    }

    if (handleDeath(entity, m_clipDie, "die"))
    {
        m_state = State::DEAD;

        // No ragdoll. handleDeath already played the die clip on the node's own
        // path, which is invisible while the graph drives it -- so play it here.
        // No die clip either: stop dead rather than keep walking.
        if (!m_ragdolled && entity.hasComponent<MeshComponent>())
        {
            auto& mc = entity.getComponent<MeshComponent>();
            if (!m_clipDie.empty())
                play(mc, m_clipDie, false);
            else
                holdStill(mc, currentClip(mc));
        }
        return;
    }

    // Legs go. Measured from damageReceived against the maximum rather than
    // from 'health', so it reads the same number GameplaySystem kills on.
    if (!m_crawling && m_willCrawl && drc.threshold > 0)
    {
        const float frac = static_cast<float>(drc.threshold - drc.damageReceived) /
                           static_cast<float>(drc.threshold);
        if (frac > 0.0f && frac <= m_crawlHealth && entity.hasComponent<MeshComponent>())
            enterCrawl(entity, entity.getComponent<MeshComponent>());
    }
}
