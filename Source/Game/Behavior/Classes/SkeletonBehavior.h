#pragma once
#include "Engine/Types.h"
#include "Game/Behavior/CharacterBehavior.h"
#include <irrlicht.h>
#include <vector>
#include <string>

struct MeshComponent;
struct AnimationComponent;
struct TransformComponent;

// Horde skeleton. Weak alone, dangerous in numbers.
//
//   - Low damage, low health. Two swings: a quick LIGHT one and a slow,
//     committed HEAVY one that stops tracking during its wind-up, so it can be
//     sidestepped. Damage lands on the clip's swing frame, not at clip start,
//     and only if the target is still in reach and in front.
//   - Shambles very slowly (the Mixamo walk's natural speed is ~0.42 m/s) and
//     RUNS when the point it is pursuing is far away -- so a horde closes the
//     gap fast, then slows to a menacing shuffle for the last few metres.
//   - The first skeleton to spot a target SCREAMS, and every skeleton within
//     Alert Radius adopts that target as a last-known position (see
//     CharacterBehavior::adoptTarget). Alerted skeletons do not scream again,
//     so one sighting wakes one crowd, not the whole map.
//   - Badly damaged (health under Crawl Health of its maximum) it loses its
//     legs: it drops to the floor and CRAWLS for the rest of its life, gnawing
//     at the target's ankles when it reaches them. Crawlers leave the squad
//     (ring slots/tokens) and go straight at the target.
//   - Bone, not flesh: no blood, no gibs. Hits throw bone chips instead.
//
// Clip names are PROPERTIES, defaulting to the Mixamo filenames that
// Tools/mixamo_to_glb.py writes into skeleton.anim, so re-running the importer
// cannot break the behaviour. Loop mode is forced per use here rather than
// trusted from the .anim, whose loop flags are guessed from clip names.
class SkeletonBehavior : public CharacterBehavior
{
public:
    // Base defaults overridden in the CONSTRUCTOR, never init(): the factory runs
    // applyPropertiesToBehavior() BEFORE init(), so an init() assignment would
    // stomp the value loaded from the .ent.
    SkeletonBehavior()
    {
        // Crowd-steered, so a finite turn rate (see MeleeZombieBehavior).
        m_turnRate = 300.0f;

        // Horde: more attack tokens than the zombie's 3 and a tighter ring, so a
        // crowd presses in close and several swing at once -- but the tokens
        // still stop twenty of them stacking in one doorway.
        m_squadMode   = SQUAD_HOLD;
        m_squadTokens = 5;
        m_squadRing   = 3.0f;

        // Wider than the base 120: there are many of them and the scream shares
        // what one sees, so a cone mostly decides WHO screams.
        m_visionCone = 200.0f;

        // Tighter than the zombie's 1.5 -- a horde should look like a crowd.
        m_separationRadius = 1.0f;

        // m_yawOffset stays at the base 180: this is a glTF cast.
    }

    FACTION defaultFaction() const override { return FACTION::UNDEAD; }

    // Bone. IMPACT_NONE: no blood, no gib ladder, no surface decal (a decal
    // would be left hanging in the air the moment the skeleton moved). The
    // behaviour throws its own bone chips from the hit point in persist().
    IMPACT_SURFACE bloodType() const override { return IMPACT_NONE; }
    // Every bone is its own mesh buffer in skeleton.glb, so a gib-sized hit
    // scatters the actual bones (GoreManager::shatter).
    bool shattersIntoParts() const override { return true; }

    // Points and bullets pass between the ribs; a blast takes it all apart.
    float damageScale(DAMAGE_TYPE type) const override
    {
        switch (type)
        {
        case DAMAGE_TYPE::PIERCE:    return m_pierceScale;
        case DAMAGE_TYPE::BULLET:    return m_bulletScale;
        case DAMAGE_TYPE::EXPLOSIVE: return m_explosiveScale;
        default:                     return 1.0f;
        }
    }

    void init(anax::Entity& entity) override;
    void update(anax::Entity& entity, float dt) override;
    void persist(anax::Entity& entity, float dt) override;

    // Called on OTHER skeletons by a screamer. Returns true if adopted.
    bool hearAlert(anax::Entity& self, const anax::Entity& target,
                   const irr::core::vector3df& seenAt);

    std::vector<BehaviorProperty> getProperties() override
    {
        // baseProperties() FIRST -- see CharacterBehavior::baseProperties for
        // why forgetting it erases the base tunables from the save data.
        // Keys are persisted by exact string: never rename one.
        std::vector<BehaviorProperty> props = baseProperties();

        props.push_back({ "Light Damage",        BehaviorPropType::INT,    &m_lightDamage       });
        props.push_back({ "Heavy Damage",        BehaviorPropType::INT,    &m_heavyDamage       });
        props.push_back({ "Heavy Chance",        BehaviorPropType::FLOAT,  &m_heavyChance       });
        props.push_back({ "Attack Range",        BehaviorPropType::FLOAT,  &m_attackRange       });
        props.push_back({ "Attack Reach",        BehaviorPropType::FLOAT,  &m_attackReach       });
        props.push_back({ "Attack Cooldown Min", BehaviorPropType::FLOAT,  &m_cooldownMin       });
        props.push_back({ "Attack Cooldown Max", BehaviorPropType::FLOAT,  &m_cooldownMax       });
        props.push_back({ "Light Hit Frac",      BehaviorPropType::FLOAT,  &m_lightHitFrac      });
        props.push_back({ "Heavy Hit Frac",      BehaviorPropType::FLOAT,  &m_heavyHitFrac      });
        props.push_back({ "Light End Frac",      BehaviorPropType::FLOAT,  &m_lightEndFrac      });
        props.push_back({ "Heavy End Frac",      BehaviorPropType::FLOAT,  &m_heavyEndFrac      });
        props.push_back({ "Heavy Track Frac",    BehaviorPropType::FLOAT,  &m_heavyTrackFrac    });

        props.push_back({ "Pierce Taken",        BehaviorPropType::FLOAT,  &m_pierceScale       });
        props.push_back({ "Bullet Taken",        BehaviorPropType::FLOAT,  &m_bulletScale       });
        props.push_back({ "Explosive Taken",     BehaviorPropType::FLOAT,  &m_explosiveScale    });

        props.push_back({ "Detection Range",     BehaviorPropType::FLOAT,  &m_detectionRange    });
        props.push_back({ "Give Up Range",       BehaviorPropType::FLOAT,  &m_giveUpRange       });
        props.push_back({ "Walk Speed",          BehaviorPropType::FLOAT,  &m_walkSpeed         });
        props.push_back({ "Run Speed",           BehaviorPropType::FLOAT,  &m_runSpeed          });
        props.push_back({ "Run Distance",        BehaviorPropType::FLOAT,  &m_runDistance       });
        // The clips' own ground speeds. Playback rate = actual speed / these, so a
        // Walk Speed above the clip's pace speeds the legs up instead of sliding.
        props.push_back({ "Walk Clip Speed",     BehaviorPropType::FLOAT,  &m_walkClipSpeed     });
        props.push_back({ "Run Clip Speed",      BehaviorPropType::FLOAT,  &m_runClipSpeed      });
        props.push_back({ "Crawl Clip Speed",    BehaviorPropType::FLOAT,  &m_crawlClipSpeed    });

        props.push_back({ "Alert Radius",        BehaviorPropType::FLOAT,  &m_alertRadius       });
        props.push_back({ "Scream Chance",       BehaviorPropType::FLOAT,  &m_screamChance      });
        props.push_back({ "Scream Time",         BehaviorPropType::FLOAT,  &m_screamTime        });
        props.push_back({ "Alert Delay Max",     BehaviorPropType::FLOAT,  &m_alertDelayMax     });

        props.push_back({ "Crawl Health",        BehaviorPropType::FLOAT,  &m_crawlHealth       });
        props.push_back({ "Crawl Chance",        BehaviorPropType::FLOAT,  &m_crawlChance       });
        props.push_back({ "Crawl Speed",         BehaviorPropType::FLOAT,  &m_crawlSpeed        });
        props.push_back({ "Crawl Damage",        BehaviorPropType::INT,    &m_crawlDamage       });
        // NOT "Crawl Attack Range": applyPropertiesToBehavior matches with a
        // substring find, so "Attack Range=" would also hit inside it.
        props.push_back({ "Crawl Reach",         BehaviorPropType::FLOAT,  &m_crawlAttackRange  });
        props.push_back({ "Crawl Bite Delay",    BehaviorPropType::FLOAT,  &m_crawlAttackDelay  });

        props.push_back({ "Search Delay",        BehaviorPropType::FLOAT,  &m_searchDelay       });
        props.push_back({ "Search Look Time",    BehaviorPropType::FLOAT,  &m_searchLookTime    });
        props.push_back({ "Stagger Time",        BehaviorPropType::FLOAT,  &m_staggerTime       });

        props.push_back({ "Clip Idle",           BehaviorPropType::STRING, &m_clipIdle          });
        props.push_back({ "Clip Idle Alt",       BehaviorPropType::STRING, &m_clipIdleAlt       });
        props.push_back({ "Clip Walk",           BehaviorPropType::STRING, &m_clipWalk          });
        props.push_back({ "Clip Run",            BehaviorPropType::STRING, &m_clipRun           });
        props.push_back({ "Clip Light",          BehaviorPropType::STRING, &m_clipLight         });
        props.push_back({ "Clip Heavy",          BehaviorPropType::STRING, &m_clipHeavy         });
        props.push_back({ "Clip Scream",         BehaviorPropType::STRING, &m_clipScream        });
        props.push_back({ "Clip Fall",           BehaviorPropType::STRING, &m_clipFall          });
        props.push_back({ "Clip Crawl",          BehaviorPropType::STRING, &m_clipCrawl         });
        props.push_back({ "Clip Crawl Attack",   BehaviorPropType::STRING, &m_clipCrawlAttack   });
        props.push_back({ "Clip Die",            BehaviorPropType::STRING, &m_clipDie           });
        return props;
    }

private:
    // SCREAM: standing still, announcing the target to the horde.
    // CHASE/SEARCH: as the zombie -- CHASE pursues the last known position while
    // blind, SEARCH is entered only on ARRIVING there without a sighting.
    // ATTACK: in reach; swings with a cooldown between them.
    // FALL: the one-way drop into crawl mode (only if a Clip Fall is set).
    // Crawling is a MODE (m_crawling), not a state: a crawler still chases,
    // searches and attacks, it just does each of them on the floor.
    enum class State { IDLE, SCREAM, CHASE, SEARCH, ATTACK, FALL, DEAD };

    enum class Swing { NONE, LIGHT, HEAVY };

    // ---- Combat ----
    int   m_lightDamage    = 5;
    int   m_heavyDamage    = 12;
    float m_heavyChance    = 0.3f;
    float m_attackRange    = 1.3f;    // closes to this before swinging
    float m_attackReach    = 1.8f;    // still connects if the target is this close at the swing frame
    float m_cooldownMin    = 300.0f;  // ms between swings, randomised per swing
    float m_cooldownMax    = 1000.0f;

    // Where in each clip the blow lands / the swing is over, as a fraction of
    // the clip. Measured by forward kinematics off skeleton.glb (peak hand
    // speed): light frame ~31 of 80, heavy ~45 of 140.
    float m_lightHitFrac   = 0.39f;
    float m_heavyHitFrac   = 0.32f;
    float m_lightEndFrac   = 1.0f;
    float m_heavyEndFrac   = 1.0f;

    // The heavy swing stops turning to follow the target after this fraction of
    // its wind-up. That is what makes it dodgeable: commit, then sidestep.
    float m_heavyTrackFrac = 0.6f;

    // ---- Damage taken, by type (1 = normal) ----
    float m_pierceScale    = 0.4f;
    float m_bulletScale    = 0.5f;
    float m_explosiveScale = 2.5f;

    // ---- Perception / locomotion ----
    float m_detectionRange = 12.0f;
    float m_giveUpRange    = 35.0f;
    // 0.45 (the clip's own pace) read as far too slow in play. The clip now
    // plays at Walk Speed / Walk Clip Speed (~2.4x) so the feet still match.
    float m_walkSpeed      = 1.0f;
    float m_runSpeed       = 3.6f;    // run clip's natural ground speed is ~3.7
    // Run while the pursued point is further than this. 0 = ALWAYS run (the
    // default): walking at any speed made them too easy to kite and kill. Set
    // it per .ent to bring the shamble back for a slower variant.
    float m_runDistance    = 0.0f;
    float m_walkClipSpeed  = 0.42f;   // measured off skeleton.glb (Tools/measure_clip_phase.py)
    float m_runClipSpeed   = 3.71f;
    float m_crawlClipSpeed = 0.39f;

    // ---- Horde alert ----
    float m_alertRadius    = 20.0f;
    float m_screamChance   = 1.0f;
    float m_screamTime     = 1800.0f; // ms stood screaming before joining the chase
    float m_alertDelayMax  = 700.0f;  // alerted skeletons react after 0..this ms, staggered

    // ---- Crawl ----
    float m_crawlHealth      = 0.4f;   // fraction of max health at/below which the legs go
    float m_crawlChance      = 1.0f;   // rolled once per skeleton at spawn
    float m_crawlSpeed       = 0.8f;   // ~2x the crawl clip's own pace; see m_walkSpeed
    int   m_crawlDamage      = 3;
    float m_crawlAttackRange = 1.1f;
    float m_crawlAttackDelay = 1500.0f;

    // ---- Search / reactions ----
    float m_searchDelay    = 1500.0f;
    float m_searchLookTime = 2500.0f;
    float m_staggerTime    = 300.0f;

    // ---- Clips ----
    std::string m_clipIdle        = "Zombie Idle 1";
    std::string m_clipIdleAlt     = "Zombie Idle 2";
    std::string m_clipWalk        = "Walking";
    std::string m_clipRun         = "Zombie Running";
    std::string m_clipLight       = "Zombie Attack Light";
    std::string m_clipHeavy       = "Zombie Attack Heavy";
    std::string m_clipScream      = "Zombie Scream";
    std::string m_clipFall        = "";   // optional stand->floor clip; empty = cut straight to crawl
    std::string m_clipCrawl       = "Zombie Crawl";
    std::string m_clipCrawlAttack = "Zombie Eating On Floor";
    std::string m_clipDie         = "";   // only used when the body does NOT ragdoll (Death Mode 0, 'ragdoll 0')

    // ---- State ----
    State m_state      = State::IDLE;
    Swing m_swing      = Swing::NONE;
    bool  m_swingHit   = false;     // the blow of the current swing has been resolved
    float m_swingTimer = 0.0f;      // ms into the swing -- watchdog in case the frame counter stalls
    float m_cooldown   = 0.0f;      // ms until the next swing may start

    bool  m_running    = false;     // run/walk choice, with hysteresis
    bool  m_crawling   = false;
    bool  m_willCrawl  = true;      // rolled from Crawl Chance in init()
    bool  m_alerted    = false;     // told about the target by another skeleton's scream
    bool  m_hasScreamed = false;
    float m_alertDelay = 0.0f;      // ms before an alerted skeleton starts moving

    float m_stateTimer   = 0.0f;    // ms in SCREAM / SEARCH
    float m_stillTimer   = 0.0f;
    float m_staggerTimer = 0.0f;
    float m_staggerLockout = 0.0f;  // ms before another hit may flinch it again
    float m_crawlBiteTimer = 0.0f;

    bool  m_useAltIdle = false;     // per-skeleton idle variant, so a horde is not in lockstep

    // AnimGraph playback (cross-faded). Attached on the first game-mode update;
    // null in the editor and before that, where play() falls back to the
    // node's own setFrameLoop path. Re-fetched at the top of every call, never
    // held across frames.
    AnimationComponent* m_anim = nullptr;
    float m_animRateJitter = 1.0f;  // per skeleton, 0.92..1.08: desyncs a horde over time
    float m_locoRate       = 1.0f;  // playback rate for walk/run/crawl, from measured ground speed
    float m_groundSpeed    = 0.0f;  // smoothed actual XZ speed, units/s
    bool  m_dmgToggle  = false;

    // ---- Helpers ----
    const std::string& idleClip() const { return m_useAltIdle && !m_clipIdleAlt.empty() ? m_clipIdleAlt : m_clipIdle; }

    // playAnim plus a forced loop mode, and optionally a random start frame so
    // a crowd entering the same clip together does not move in unison.
    // 'restart' replays a clip that is already the current one (playAnim's
    // re-issue guard would otherwise swallow a second swing).
    // 'fade' >= 0 overrides the per-clip cross-fade (graph path only).
    void play(MeshComponent& mc, const std::string& clip, bool loop,
              bool randomPhase = false, bool restart = false, float fade = -1.0f);

    // 0..1 through the current clip, from the node's own frame counter, so it
    // stays right whatever playback rate the clip is running at.
    float clipProgress(MeshComponent& mc) const;

    // Name of the clip on screen now, from whichever playback path is active.
    std::string currentClip(MeshComponent& mc) const;

    // Keep 'clip' on screen with its playback frozen (a crawler lying still).
    void holdStill(MeshComponent& mc, const std::string& clip);

    // Derive m_locoRate from how far the body actually moved this frame.
    void measureLoco(const irr::core::vector3df& before, const irr::core::vector3df& after,
                     float dt, float clipSpeed);

    void attachGraph(anax::Entity& entity);

    void startSwing(anax::Entity& entity, MeshComponent& mc);
    void updateSwing(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc,
                     entityid targetId, const irr::core::vector3df& delta, float dist, float dt);
    void enterCrawl(anax::Entity& entity, MeshComponent& mc);
    void screamAlert(anax::Entity& self);
    void updateCrawler(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc,
                       entityid targetId, const irr::core::vector3df& targetPos,
                       const irr::core::vector3df& delta, float dist, bool staggered, float dt);
};
