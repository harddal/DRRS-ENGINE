#pragma once
#include "Engine/Types.h"
#include "Game/Behavior/CharacterBehavior.h"
#include "Game/Player/Weapon/WeaponEffects.h"
#include <irrlicht.h>
#include <string>
#include <vector>


struct MeshComponent;
struct TransformComponent;

// A ranged NPC that carries a rifle in both hands and shoots its target in
// aimed bursts. Built for the cultist (content/entity/npc/cultist_rifleman.ent)
// but nothing in here is specific to that rig or that rifle -- every joint name,
// clip name, hand offset and weapon dimension is a property.
//
// ---------------------------------------------------------------------------
// HOW THE RIFLE IS HELD
// ---------------------------------------------------------------------------
// The rifle is a raw scene node parented to the CHARACTER's mesh node, NOT to a
// hand joint. Each frame a scene-node animator on the rifle (RifleGripAnimator,
// in the .cpp) reads both wrists straight out of the skinned mesh and builds the
// rifle's transform from them:
//
//   - position  : the right fist  (Right Grip, in R-wrist space) sits on the
//                 weapon's pistol grip (Weapon Grip, in weapon space)
//   - aim       : weapon grip -> handguard (Weapon Support) is laid along
//                 right fist -> left fist
//   - roll      : the weapon's grip axis is laid as close as it will go to the
//                 right hand's index->pinky knuckle line (Right Knuckles)
//
// So no per-clip rotation is ever tuned: whatever the clip does with the two
// hands, the rifle follows. On this asset that gives a shouldered, level rifle
// in "Idle" and "Run Forward" and a low-ready carry across the body in
// "Rifle Walk", all from the same three numbers. (Prototyped offline against the
// GLB's own animation data before any of this was written.)
//
// Why not getJointNode() + a child node, the way PlayerControllerTPS hangs its
// sword? Two reasons, both about corpses:
//   1. Joint scene nodes block RagdollSystem::bake() (it refuses any node with
//      IBoneSceneNode children), so every dead rifleman would stay CPU-skinned
//      in every pass forever -- the exact 40-corpse frame-rate collapse that
//      bake() was written to fix.
//   2. They also need EJUOR_READ to follow an externally posed body at all.
// Reading the joints ourselves costs one animateMesh() call that the render was
// about to make anyway (same frame -> CSkinnedMesh's early-out) plus two short
// matrix chains.
//
// The animator runs inside drawAll(), right after the character's own
// OnAnimate advanced its frame, so the rifle is placed for the frame that is
// actually drawn -- no one-frame lag, and it is held correctly in the editor
// too, where behaviours never update.
//
// On death the rifle is DROPPED: detached, re-parented to the scene root and
// handed to a small PhysX box body (RHG_RAGDOLL query word, like corpses, so no
// AI probe or the player's capsule sweep treats it as level geometry). Once it
// settles the body is released and the node stays where it fell.
class RiflemanBehavior : public CharacterBehavior
{
public:
    // Overrides of base defaults go HERE, not in init(): the factory applies the
    // .ent's properties BEFORE init(), so an init() assignment would stomp them.
    RiflemanBehavior()
    {
        // Spreads the bearings a group closes in on while it is still out of
        // range; abandoned inside the ring. A rifleman never needs a token to
        // close -- it stops on its own as soon as it has a shot.
        m_squadMode   = SQUAD_APPROACH;
        m_squadRing   = 10.0f;
        m_squadTokens = 2;

        // A bit wider than the base 120: a sentry with a rifle should not be
        // trivially flanked, but you can still get behind one.
        m_visionCone  = 140.0f;

        // Fast enough to track a strafing player while aiming, slow enough that
        // a flank costs it a visible half-second.
        m_turnRate    = 240.0f;
    }

    // Cult unless a placed NPCComponent says otherwise.
    FACTION defaultFaction() const override { return FACTION::CULT; }

    void init(anax::Entity& entity) override;
    void update(anax::Entity& entity, float dt) override;
    void persist(anax::Entity& entity, float dt) override;

    // Releases the rifle, its effects and any falling-rifle body, then chains to
    // CharacterBehavior::destroy (crowd agent + squad slot) -- that call is not
    // optional, see the base header.
    void destroy(anax::Entity& entity) override;

    std::vector<BehaviorProperty> getProperties() override
    {
        // baseProperties() FIRST. getProperties() does not compose, and the
        // editor rebuilds the whole serialized string from this vector on every
        // edit -- leaving the base rows out would erase them from the save.
        std::vector<BehaviorProperty> props = baseProperties();

        // --- Combat ---
        props.push_back({ "Detection Range",  BehaviorPropType::FLOAT, &m_detectionRange });
        props.push_back({ "Fire Range",       BehaviorPropType::FLOAT, &m_fireRange      });
        props.push_back({ "Damage",           BehaviorPropType::INT,   &m_damage         });
        props.push_back({ "Fire Rate",        BehaviorPropType::FLOAT, &m_fireRate       });
        props.push_back({ "Burst Min",        BehaviorPropType::INT,   &m_burstMin       });
        props.push_back({ "Burst Max",        BehaviorPropType::INT,   &m_burstMax       });
        props.push_back({ "Burst Pause",      BehaviorPropType::FLOAT, &m_burstPause     });
        props.push_back({ "Spread",           BehaviorPropType::FLOAT, &m_spread         });
        props.push_back({ "Focus Time",       BehaviorPropType::FLOAT, &m_focusTime      });
        props.push_back({ "Reaction Time",    BehaviorPropType::FLOAT, &m_reactionTime   });
        props.push_back({ "Aim Tolerance",    BehaviorPropType::FLOAT, &m_aimTolerance   });
        props.push_back({ "Reposition Every", BehaviorPropType::INT,   &m_repositionEvery});
        props.push_back({ "Search Time",      BehaviorPropType::FLOAT, &m_searchTime     });

        // --- Movement / clips ---
        props.push_back({ "Run Speed",        BehaviorPropType::FLOAT,  &m_runSpeed       });
        props.push_back({ "Walk Speed",       BehaviorPropType::FLOAT,  &m_walkSpeed      });
        props.push_back({ "Patrol Route",     BehaviorPropType::ENTITY_LIST, &m_patrolRoute });
        props.push_back({ "Idle Clip",        BehaviorPropType::STRING, &m_idleClip       });
        props.push_back({ "Aim Clip",         BehaviorPropType::STRING, &m_aimClip        });
        props.push_back({ "Walk Clip",        BehaviorPropType::STRING, &m_walkClip       });
        props.push_back({ "Run Clip",         BehaviorPropType::STRING, &m_runClip        });

        // --- Weapon asset and how the hands hold it ---
        props.push_back({ "Weapon Mesh",      BehaviorPropType::STRING,  &m_weaponMesh     });
        props.push_back({ "Fire Sound",       BehaviorPropType::STRING,  &m_fireSound      });
        props.push_back({ "Drop Weapon",      BehaviorPropType::BOOL,    &m_dropWeapon     });
        props.push_back({ "Right Hand Joint", BehaviorPropType::STRING,  &m_rightJoint     });
        props.push_back({ "Left Hand Joint",  BehaviorPropType::STRING,  &m_leftJoint      });
        props.push_back({ "Right Grip",       BehaviorPropType::VECTOR3, &m_rightGrip      });
        props.push_back({ "Left Grip",        BehaviorPropType::VECTOR3, &m_leftGrip       });
        props.push_back({ "Right Knuckles",   BehaviorPropType::VECTOR3, &m_rightKnuckles  });
        props.push_back({ "Weapon Grip",      BehaviorPropType::VECTOR3, &m_weaponGrip     });
        props.push_back({ "Weapon Support",   BehaviorPropType::VECTOR3, &m_weaponSupport  });
        props.push_back({ "Weapon Grip Axis", BehaviorPropType::VECTOR3, &m_weaponGripAxis });
        props.push_back({ "Muzzle",           BehaviorPropType::VECTOR3, &m_muzzle         });
        props.push_back({ "Eject Port",       BehaviorPropType::VECTOR3, &m_ejectPort      });
        return props;
    }

private:
    // COMBAT owns everything from first sighting until the target is either
    // dead (back to IDLE/PATROL) or lost: pursuing the last known position is
    // part of COMBAT, exactly like the zombie's CHASE. SEARCH is only the
    // look-round on ARRIVAL -- a corner must not flip the state, which is the
    // lesson the zombie's maze test paid for.
    enum class State { IDLE, PATROL, COMBAT, SEARCH, DEAD };

    // ---- Tunables (all persisted by name -- never rename a key) ----------
    float m_detectionRange  = 30.0f;
    float m_fireRange       = 24.0f;
    int   m_damage          = 6;
    float m_fireRate        = 7.0f;     // rounds per second inside a burst
    int   m_burstMin        = 3;
    int   m_burstMax        = 5;
    float m_burstPause      = 900.0f;   // ms, jittered +/-35%
    float m_spread          = 2.0f;     // deg, cone half-angle once focused
    float m_focusTime       = 1500.0f;  // ms of unbroken sight to reach m_spread
    float m_reactionTime    = 450.0f;   // ms from first sighting to first shot
    float m_aimTolerance    = 12.0f;    // deg of yaw error it will fire through
    int   m_repositionEvery = 3;        // bursts between side-steps; 0 = never
    float m_searchTime      = 4000.0f;  // ms of looking round at the last known spot

    float m_runSpeed        = 4.5f;     // "Run Forward" is ~5.0 m/s in place
    float m_walkSpeed       = 1.3f;     // "Rifle Walk"  is ~1.3 m/s in place
    std::string m_patrolRoute;

    // CAPITALISED names from cultist.anim: findAnimation is case-sensitive.
    // This asset's "Idle" is already a shouldered aim, so it doubles as Aim.
    std::string m_idleClip  = "Idle";
    std::string m_aimClip   = "Idle";
    std::string m_walkClip  = "Rifle Walk";
    std::string m_runClip   = "Run Forward";

    std::string m_weaponMesh = "content/mesh/npc/cultist/madson_rifle.glb";
    std::string m_fireSound  = "content/sound/weapon/rifle/fire.wav";
    bool        m_dropWeapon = true;

    // Hand data for the cultist rig. Wrist-local, in the rig's own joint units
    // (the skeleton carries a 0.012 scale, so 13 here is ~16 cm), Irrlicht
    // space. Measured off cultist.glb by forward kinematics: the grips are the
    // centroid of the curled finger joints, which lands inside the fist.
    std::string m_rightJoint = "R_wrist";
    std::string m_leftJoint  = "L_wrist";
    irr::core::vector3df m_rightGrip     = irr::core::vector3df(-1.1f, 13.0f, 2.0f);
    irr::core::vector3df m_leftGrip      = irr::core::vector3df( 1.5f, 13.0f, 2.0f);
    irr::core::vector3df m_rightKnuckles = irr::core::vector3df( 8.234f, -1.132f, 3.214f); // index1 -> pinky1

    // Weapon-local points, metres, Irrlicht space (the importer has already
    // mirrored Z: this rifle's muzzle is down -Z, its top is +Y).
    irr::core::vector3df m_weaponGrip     = irr::core::vector3df(0.0f,  0.0f,   0.0f);  // middle of the pistol grip
    irr::core::vector3df m_weaponSupport  = irr::core::vector3df(0.0f,  0.12f, -0.45f); // handguard centre
    irr::core::vector3df m_weaponGripAxis = irr::core::vector3df(0.0f, -0.135f, 0.075f); // grip top -> bottom
    irr::core::vector3df m_muzzle         = irr::core::vector3df(0.0f,  0.125f, -1.12f);
    irr::core::vector3df m_ejectPort      = irr::core::vector3df(-0.03f, 0.13f, -0.15f);

    // ---- State ------------------------------------------------------------
    State m_state            = State::IDLE;

    float m_reactionTimer    = 0.0f;   // ms until the first shot is allowed
    float m_focus            = 0.0f;   // ms of unbroken sight, capped at m_focusTime
    float m_shotTimer        = 0.0f;   // ms until the next round (or burst)
    int   m_burstLeft        = 0;
    int   m_burstsSinceMove  = 0;
    float m_searchTimer      = 0.0f;
    float m_stillTimer       = 0.0f;   // ms followPath has reported no movement
    float m_flinchTimer      = 0.0f;   // ms of hit-flinch left

    // Side-step after a few bursts so it is not a stationary target.
    irr::core::vector3df m_repositionGoal;
    bool  m_repositioning    = false;
    float m_repositionTimer  = 0.0f;

    // Shot at by something it has not seen: turn toward where it came from so
    // the vision cone can pick the shooter up.
    irr::core::vector3df m_alertDir;
    float m_alertTimer       = 0.0f;

    bool m_routeResolved = false;
    std::vector<irr::core::vector3df> m_routePoints;
    int  m_routeIndex    = 0;

    // ---- Weapon -----------------------------------------------------------
    // GRABBED: the rifle is a child of the character's mesh node, which the
    // scene teardown may free before destroy() runs. Our reference keeps the
    // rifle alive (merely unlinked) until we drop it.
    irr::scene::IAnimatedMeshSceneNode* m_weapon = nullptr;
    bool          m_weaponFailed = false;   // load failed; latched, logged once
    bool          m_dropped      = false;
    WeaponEffects m_fx;

    // ---- Helpers ----------------------------------------------------------
    void ensureWeapon(anax::Entity& entity);
    void releaseWeapon();
    void dropWeapon(anax::Entity& entity);

    void resolveRoute();
    void enterCombat(anax::Entity& entity);
    void leaveCombat(MeshComponent& mc);

    // Slew the body's yaw toward 'dir' at m_turnRate. Returns the remaining
    // error, degrees, absolute.
    float turnTowards(TransformComponent& tc, const irr::core::vector3df& dir, float dt);

    // Torso of 'target', the point shots are aimed at.
    irr::core::vector3df aimPointOf(const anax::Entity& target) const;

    // One round. Returns false if it was NOT fired because a friendly was in
    // the line of fire -- the caller then holds the burst.
    bool fireShot(anax::Entity& self, const irr::core::vector3df& aimPoint);
};
