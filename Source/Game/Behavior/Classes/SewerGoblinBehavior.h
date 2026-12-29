#pragma once
#include "Engine/Types.h"
#include "Game/Behavior/CharacterBehavior.h"
#include <irrlicht.h>
#include <string>
#include <vector>

struct MeshComponent;
struct AnimationComponent;
struct TransformComponent;

// Sewer goblin: small, fast, weak, and a coward without its pack.
//
//   - One goblin that sees you tells every goblin within Pack Radius, and
//     sometimes stops to beat its chest while it does.
//   - The squad ring lets only Squad Tokens of them come in at once. The rest
//     prowl around you, face you and taunt.
//   - Two swings: a quick PUNCH that needs to be close, and a wide SWIPE that
//     lunges in from further out. The next one is picked before closing in, so
//     it knows how near it has to get.
//   - After a hit it may dart away, which hands its place to another goblin. One
//     on its own nearly always does.
//   - A LEAP from mid range. It turns with the target while it crouches, then
//     commits to a landing spot at takeoff: sidestep and it slams the floor.
//
// THE LEAP CLIP CARRIES ITS OWN TRAVEL: the hips end 2.2 m in front of where
// they began. AnimGraph::setRootMotion takes that out of the pose and this class
// moves the entity instead, in three stages:
//
//   WINDUP  feet on the floor: the entity follows the clip exactly.
//   AIR     nothing touches the ground, so the clip's travel is stretched or
//           shrunk to end at the landing spot. Its own timing is kept.
//   LANDED  feet on the floor again: back to following the clip exactly.
//
// The swipe lunges about 0.7 m and comes back within the clip, so it is left as
// it is and only its reach allows for it.
class SewerGoblinBehavior : public CharacterBehavior
{
public:
    // Base defaults are overridden HERE, never in init(): the .ent's values are
    // applied before init() runs, which would then stomp them.
    SewerGoblinBehavior()
    {
        m_turnRate         = 420.0f;
        m_accel            = 18.0f;
        m_decel            = 22.0f;
        m_squadMode        = SQUAD_HOLD;
        m_squadTokens      = 2;
        m_squadRing        = 4.0f;    // inside leap range, so a goblin let in can pounce from it
        m_visionCone       = 220.0f;
        m_separationRadius = 0.9f;
        m_agentRadius      = 0.3f;
    }

    // UNDEAD is the "monsters" side of the hostility table.
    FACTION defaultFaction() const override { return FACTION::UNDEAD; }

    void init(anax::Entity& entity) override;
    void update(anax::Entity& entity, float dt) override;
    void persist(anax::Entity& entity, float dt) override;

    std::vector<BehaviorProperty> getProperties() override
    {
        // Keys are saved by exact string and looked up with a SUBSTRING find:
        // never rename one, and never let one key end with another.
        std::vector<BehaviorProperty> props = baseProperties();

        props.push_back({ "Punch Damage",      BehaviorPropType::INT,    &m_punchDamage     });
        props.push_back({ "Swipe Damage",      BehaviorPropType::INT,    &m_swipeDamage     });
        props.push_back({ "Swipe Chance",      BehaviorPropType::FLOAT,  &m_swipeChance     });
        props.push_back({ "Punch Range",       BehaviorPropType::FLOAT,  &m_punchRange      });
        props.push_back({ "Punch Reach",       BehaviorPropType::FLOAT,  &m_punchReach      });
        props.push_back({ "Swipe Range",       BehaviorPropType::FLOAT,  &m_swipeRange      });
        props.push_back({ "Swipe Reach",       BehaviorPropType::FLOAT,  &m_swipeReach      });
        props.push_back({ "Attack Speed",      BehaviorPropType::FLOAT,  &m_attackSpeed     });
        props.push_back({ "Cooldown Min",      BehaviorPropType::FLOAT,  &m_cooldownMin     });
        props.push_back({ "Cooldown Max",      BehaviorPropType::FLOAT,  &m_cooldownMax     });
        props.push_back({ "Punch Hit Frac",    BehaviorPropType::FLOAT,  &m_punchHitFrac    });
        props.push_back({ "Punch End Frac",    BehaviorPropType::FLOAT,  &m_punchEndFrac    });
        props.push_back({ "Swipe Hit Frac",    BehaviorPropType::FLOAT,  &m_swipeHitFrac    });
        props.push_back({ "Swipe End Frac",    BehaviorPropType::FLOAT,  &m_swipeEndFrac    });

        props.push_back({ "Leap Damage",       BehaviorPropType::INT,    &m_leapDamage      });
        props.push_back({ "Leap Radius",       BehaviorPropType::FLOAT,  &m_leapRadius      });
        props.push_back({ "Leap Chance",       BehaviorPropType::FLOAT,  &m_leapChance      });
        props.push_back({ "Leap Nearest",      BehaviorPropType::FLOAT,  &m_leapNearest     });
        props.push_back({ "Leap Furthest",     BehaviorPropType::FLOAT,  &m_leapFurthest    });
        props.push_back({ "Leap Standoff",     BehaviorPropType::FLOAT,  &m_leapStandoff    });
        props.push_back({ "Leap Height",       BehaviorPropType::FLOAT,  &m_leapHeight      });
        props.push_back({ "Leap Speed",        BehaviorPropType::FLOAT,  &m_leapSpeed       });
        props.push_back({ "Leap Wait Min",     BehaviorPropType::FLOAT,  &m_leapWaitMin     });
        props.push_back({ "Leap Wait Max",     BehaviorPropType::FLOAT,  &m_leapWaitMax     });
        props.push_back({ "Leap Takeoff Frac", BehaviorPropType::FLOAT,  &m_leapTakeoffFrac });
        props.push_back({ "Leap Land Frac",    BehaviorPropType::FLOAT,  &m_leapLandFrac    });
        props.push_back({ "Leap Hit Frac",     BehaviorPropType::FLOAT,  &m_leapHitFrac     });
        props.push_back({ "Leap End Frac",     BehaviorPropType::FLOAT,  &m_leapEndFrac     });

        props.push_back({ "Detection Range",   BehaviorPropType::FLOAT,  &m_detectionRange  });
        props.push_back({ "Give Up Range",     BehaviorPropType::FLOAT,  &m_giveUpRange     });
        props.push_back({ "Walk Speed",        BehaviorPropType::FLOAT,  &m_walkSpeed       });
        props.push_back({ "Run Speed",         BehaviorPropType::FLOAT,  &m_runSpeed        });
        props.push_back({ "Walk Clip Speed",   BehaviorPropType::FLOAT,  &m_walkClipSpeed   });
        props.push_back({ "Run Clip Speed",    BehaviorPropType::FLOAT,  &m_runClipSpeed    });

        props.push_back({ "Pack Radius",       BehaviorPropType::FLOAT,  &m_packRadius      });
        props.push_back({ "Pack Delay Max",    BehaviorPropType::FLOAT,  &m_packDelayMax    });
        props.push_back({ "Howl Chance",       BehaviorPropType::FLOAT,  &m_howlChance      });
        props.push_back({ "Howl Time",         BehaviorPropType::FLOAT,  &m_howlTime        });
        props.push_back({ "Retreat Chance",    BehaviorPropType::FLOAT,  &m_retreatChance   });
        props.push_back({ "Retreat Alone",     BehaviorPropType::FLOAT,  &m_retreatAlone    });
        props.push_back({ "Retreat Distance",  BehaviorPropType::FLOAT,  &m_retreatDistance });

        props.push_back({ "Search Delay",      BehaviorPropType::FLOAT,  &m_searchDelay     });
        props.push_back({ "Search Look Time",  BehaviorPropType::FLOAT,  &m_searchLookTime  });
        props.push_back({ "Stagger Time",      BehaviorPropType::FLOAT,  &m_staggerTime     });

        props.push_back({ "Clip Idle",         BehaviorPropType::STRING, &m_clipIdle        });
        props.push_back({ "Clip Walk",         BehaviorPropType::STRING, &m_clipWalk        });
        props.push_back({ "Clip Run",          BehaviorPropType::STRING, &m_clipRun         });
        props.push_back({ "Clip Punch",        BehaviorPropType::STRING, &m_clipPunch       });
        props.push_back({ "Clip Swipe",        BehaviorPropType::STRING, &m_clipSwipe       });
        props.push_back({ "Clip Leap",         BehaviorPropType::STRING, &m_clipLeap        });
        props.push_back({ "Clip Howl",         BehaviorPropType::STRING, &m_clipHowl        });
        props.push_back({ "Clip Die",          BehaviorPropType::STRING, &m_clipDie         });
        return props;
    }

private:
    enum class State { IDLE, HOWL, CHASE, SEARCH, ATTACK, LEAP, RETREAT, DEAD };
    enum class Swing { PUNCH, SWIPE };
    enum class LeapStage { WINDUP, AIR, LANDED };

    // ---- Swings ----
    int   m_punchDamage    = 6;
    int   m_swipeDamage    = 10;
    float m_swipeChance    = 0.4f;
    // Range: how close it gets before swinging. Reach: how far the blow still
    // connects. The fist only gets 0.65 m out; the swipe's lunge makes it 1.4 m.
    float m_punchRange     = 1.1f;
    float m_punchReach     = 1.4f;
    float m_swipeRange     = 1.7f;
    float m_swipeReach     = 2.0f;
    float m_attackSpeed    = 1.2f;     // playback rate of both swings
    float m_cooldownMin    = 250.0f;   // ms between swings
    float m_cooldownMax    = 800.0f;

    // Where in each clip things happen, 0..1. Measured off sewer_goblin.glb by
    // forward kinematics: the fist is furthest out at frame 9 of 33, the claws at
    // 39 of 80, and the tail of the swipe only settles back to standing.
    float m_punchHitFrac   = 0.27f;
    float m_punchEndFrac   = 0.90f;
    float m_swipeHitFrac   = 0.49f;
    float m_swipeEndFrac   = 0.82f;

    // ---- Leap ----
    int   m_leapDamage     = 16;
    float m_leapRadius     = 1.1f;     // around the fists, where they hit the floor
    float m_leapChance     = 0.6f;     // rolled each time one is possible
    float m_leapNearest    = 2.6f;
    float m_leapFurthest   = 5.5f;
    float m_leapStandoff   = 0.8f;     // lands this far short of the target
    float m_leapHeight     = 1.0f;     // 1 = as animated, about 1.8 m; lowered under a ceiling
    float m_leapSpeed      = 1.2f;     // playback rate
    float m_leapWaitMin    = 5000.0f;  // ms between leaps
    float m_leapWaitMax    = 9000.0f;

    // Also measured, of 114 frames: the toes leave the floor at 16, touch down at
    // 46, the fists land at 50. It ends at 76, still crouched, because the rest of
    // the clip steps 0.6 m forward, through whatever it landed in front of.
    float m_leapTakeoffFrac = 0.14f;
    float m_leapLandFrac    = 0.405f;
    float m_leapHitFrac     = 0.44f;
    float m_leapEndFrac     = 0.667f;

    // ---- Perception and movement ----
    float m_detectionRange = 14.0f;
    float m_giveUpRange    = 35.0f;
    float m_walkSpeed      = 1.6f;     // prowling on the ring
    float m_runSpeed       = 4.6f;
    float m_walkClipSpeed  = 1.28f;    // the clips' own pace (Tools/measure_clip_phase.py)
    float m_runClipSpeed   = 2.50f;

    // ---- Pack ----
    float m_packRadius      = 18.0f;
    float m_packDelayMax    = 500.0f;  // told goblins start within this many ms
    float m_howlChance      = 0.5f;
    float m_howlTime        = 1300.0f;
    float m_retreatChance   = 0.35f;   // after a swing, with the pack around
    float m_retreatAlone    = 0.85f;   // the same with no other goblin near
    float m_retreatDistance = 5.0f;

    float m_searchDelay    = 1500.0f;
    float m_searchLookTime = 2500.0f;
    float m_staggerTime    = 250.0f;

    // ---- Clips ----
    std::string m_clipIdle  = "MutantBreathingIdle";
    std::string m_clipWalk  = "MutantWalking";
    std::string m_clipRun   = "MutantRun";
    std::string m_clipPunch = "MutantPunch";
    std::string m_clipSwipe = "MutantSwiping";
    std::string m_clipLeap  = "JumpAttack";
    std::string m_clipHowl  = "MutantFlexingMuscles";
    std::string m_clipDie   = "";      // only for a body that does not ragdoll

    // ---- State ----
    State m_state          = State::IDLE;
    float m_stateTimer     = 0.0f;     // ms in the current state
    float m_stillTimer     = 0.0f;
    float m_staggerTimer   = 0.0f;
    float m_staggerLockout = 0.0f;
    bool  m_running        = false;
    bool  m_damageToggle   = false;

    Swing m_swing          = Swing::PUNCH;   // the one under way, or the next one
    bool  m_swinging       = false;
    bool  m_blowDone       = false;          // this swing or leap has been resolved
    float m_cooldown       = 0.0f;

    LeapStage m_leapStage  = LeapStage::WINDUP;
    float m_leapWait       = 0.0f;     // ms until the next leap may be tried
    float m_leapLift       = 1.0f;     // this leap's height, after the ceiling check
    float m_leapFrame      = 0.0f;     // the clip frame the entity has been moved up to
    float m_leapDist       = 0.0f;     // horizontal length of the flight
    float m_leapTravel     = 0.0f;     // how much of it is done
    float m_leapLandY      = 0.0f;
    bool  m_leapBlocked    = false;    // hit a wall in the air
    irr::core::vector3df m_leapFrom;
    irr::core::vector3df m_leapDir;

    bool  m_alerted        = false;    // told by another goblin
    float m_alertDelay     = 0.0f;
    bool  m_taunting       = false;
    float m_tauntTimer     = 0.0f;
    irr::core::vector3df m_retreatGoal;

    // Height of the target's feet. NOT its transform's Y: the player's transform
    // sits at the middle of its capsule, over a metre up.
    float m_targetFeetY    = 0.0f;

    // Null in the editor and before the first update. Re-fetched every call.
    AnimationComponent* m_anim = nullptr;
    float m_rateJitter     = 1.0f;     // so a pack does not breathe in step
    float m_locoRate       = 1.0f;
    float m_groundSpeed    = 0.0f;

    // ---- Helpers ----
    void  attachGraph(anax::Entity& entity);
    void  play(MeshComponent& mc, const std::string& clip, bool loop, float rate, float fade);
    void  playIdle(MeshComponent& mc, float fade = 0.3f);
    bool  playing(const std::string& clip) const;
    float clipProgress() const;
    void  measureLoco(const irr::core::vector3df& before, const irr::core::vector3df& after,
                      float dt, float clipSpeed);
    void  turnTowards(TransformComponent& tc, const irr::core::vector3df& dir, float degPerSec, float dt);
    irr::core::vector3df facing() const;
    void  playSound(anax::Entity& entity, const char* name);

    void  enterChase();
    void  goIdle(MeshComponent& mc);

    int   callPack(anax::Entity& self);
    bool  hearPack(anax::Entity& self, const anax::Entity& target, const irr::core::vector3df& seenAt);
    bool  isAlone(anax::Entity& self) const;

    void  updateChase(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc, entityid targetId,
                      const irr::core::vector3df& targetPos, float dist, float dt);
    void  updateAttack(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc, entityid targetId,
                       const irr::core::vector3df& targetPos, float dist, float dt);
    void  updateRetreat(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc, float dt);

    float swingRange() const { return m_swing == Swing::SWIPE ? m_swipeRange : m_punchRange; }
    void  pickSwing();
    // Dart away or carry on, after a swing or a leap.
    void  afterAttack(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc,
                      const irr::core::vector3df& targetPos, float idleFade);

    // Can it leap at 'targetPos' from here? Checks the landing, the flight path
    // and the ceiling, and returns how high it may go in 'lift'.
    bool  planLeap(const TransformComponent& tc, const irr::core::vector3df& targetPos, float& lift) const;
    bool  findLanding(const irr::core::vector3df& from, const irr::core::vector3df& dir, float dist,
                      float& landY) const;
    void  startLeap(anax::Entity& entity, MeshComponent& mc, float lift);
    void  launch(TransformComponent& tc, const irr::core::vector3df& targetPos, float airSeconds);
    void  updateLeap(anax::Entity& entity, TransformComponent& tc, MeshComponent& mc, entityid targetId,
                     const irr::core::vector3df& targetPos, bool haveTarget, float dt);
    // Move the entity by what the clip's hips did between m_leapFrame and 'frame'.
    void  followRoot(TransformComponent& tc, float frame, const irr::core::vector3df* keepClearOf);
};
