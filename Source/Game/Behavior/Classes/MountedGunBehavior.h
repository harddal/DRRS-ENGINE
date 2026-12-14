#pragma once

#include <string>

#include <irrlicht.h>

#include "Game/Behavior/EntityBehavior.h"
#include "Game/Player/Weapon/WeaponEffects.h"

// ---------------------------------------------------------------------------
// MountedGunBehavior — a fixed machine gun the player can take over, in the
// manner of HL2's emplacement guns.
//
// USE on the gun takes it: the player is walked to a stand position behind it,
// their own weapon is put away, the view is held inside the gun's traverse and
// elevation arcs, and the left mouse button fires. USE again lets go.
//
// The gun does not point where the player looks; it TURNS toward the point under
// the crosshair at turnRate, and bullets leave along the barrel. Swing the view
// fast and the rounds land where the barrel is, not where the crosshair is — the
// weight of the thing is the point. Infinite ammunition, like HL2's — but the
// barrel heats: each round adds heatPerShot, it cools after coolDelay without
// firing, and at full heat the gun locks out until it is back under
// overheatReset. On the barrel_heat shader the barrel glows with it (per entity:
// the heat rides this gun's own materials). heatPerShot 0 turns all that off.
//
// THE MODEL'S ORIGIN IS THE PIVOT, and its barrel points down local +Z with +Y
// up (yaw 0 = the camera's yaw 0). The whole entity rotates: there are no bones.
// A tripod or sandbags go underneath as a separate static prop, which also gives
// the emplacement a collider — this entity has no physics of its own.
//
// The placed rotation is the REST pose. Arcs are measured from it, so turning the
// entity in the editor is how a designer aims an emplacement's field of fire.
//
// Needs, on the same entity: a MeshComponent and an InteractionComponent (the
// latter is what the player's use-ray reports to).
//
// Logic signal: toggles whether the gun can be used. Switching it off while
// someone is on it throws them off.
//
// MountedCannonBehavior derives from this: the seat, the traverse, the trigger
// cadence and the heat are shared; the effects (buildEffects), the round
// (fire) and the per-barrel glow (shownHeat) are its own.
// ---------------------------------------------------------------------------
class MountedGunBehavior : public EntityBehavior
{
public:
    void init(anax::Entity& entity) override;
    void update(anax::Entity& entity, float dt) override;
    void persist(anax::Entity& entity, float dt) override;
    void destroy(anax::Entity& entity) override;
    void onLogicSignal(anax::Entity& entity) override;

    std::vector<BehaviorProperty> getProperties() override
    {
        return {
            { "enabled",          BehaviorPropType::BOOL,    &m_enabled          },
            { "yawRange",         BehaviorPropType::FLOAT,   &m_yawRange         },
            { "pitchUp",          BehaviorPropType::FLOAT,   &m_pitchUp          },
            { "pitchDown",        BehaviorPropType::FLOAT,   &m_pitchDown        },
            { "turnRate",         BehaviorPropType::FLOAT,   &m_turnRate         },
            { "fireRate",         BehaviorPropType::FLOAT,   &m_fireRate         },
            { "damage",           BehaviorPropType::INT,     &m_damage           },
            { "spread",           BehaviorPropType::FLOAT,   &m_spread           },
            { "range",            BehaviorPropType::FLOAT,   &m_range            },
            { "operatorDistance", BehaviorPropType::FLOAT,   &m_operatorDistance },
            { "muzzleOffset",     BehaviorPropType::VECTOR3, &m_muzzleOffset     },
            { "ejectOffset",      BehaviorPropType::VECTOR3, &m_ejectOffset      },
            { "tracerEvery",      BehaviorPropType::INT,     &m_tracerEvery      },
            { "fireSound",        BehaviorPropType::STRING,  &m_fireSound        },
            { "heatPerShot",      BehaviorPropType::FLOAT,   &m_heatPerShot      },
            { "coolRate",         BehaviorPropType::FLOAT,   &m_coolRate         },
            { "coolDelay",        BehaviorPropType::FLOAT,   &m_coolDelay        },
            { "overheatReset",    BehaviorPropType::FLOAT,   &m_overheatReset    },
            { "barrelZMin",       BehaviorPropType::FLOAT,   &m_barrelZMin       },
            { "barrelZMax",       BehaviorPropType::FLOAT,   &m_barrelZMax       },
            { "drumStep",         BehaviorPropType::FLOAT,   &m_drumStep         },
        };
    }

protected:
    // --- Properties ---------------------------------------------------------
    bool  m_enabled   = true;

    // Arcs, in degrees from the rest pose. yawRange is either side of it;
    // 180 or more is all the way round.
    float m_yawRange  = 60.0f;
    float m_pitchUp   = 25.0f;
    float m_pitchDown = 20.0f;

    // How fast the barrel chases the crosshair, degrees per second.
    float m_turnRate  = 240.0f;

    // A Lewis gun's cyclic rate is about 550 rpm.
    float m_fireRate  = 12.0f;     // rounds per second
    int   m_damage    = 8;
    float m_spread    = 0.8f;     // degrees, half-angle of the cone
    float m_range     = 300.0f;   // units

    // Where the gunner stands: this far behind the pivot along the rest facing,
    // feet on whatever floor is there. 0 or less leaves the player where they
    // were when they took the gun.
    float m_operatorDistance = 0.8f;

    // Model-local, in the mesh's own units (metres for lewis_gun.glb as
    // reoriented by Tools/reorient_glb.py: pivot at the origin, barrel down +Z,
    // +X is the gun's right).
    irr::core::vector3df m_muzzleOffset = irr::core::vector3df(0.0f, 0.14f, 1.24f);
    irr::core::vector3df m_ejectOffset  = irr::core::vector3df(0.07f, 0.11f, -0.06f);

    int         m_tracerEvery = 3;
    std::string m_fireSound   = "content/sound/weapon/lewis/fire";   // fire1..3.wav, picked at random

    // Barrel heat, 0..1. ~71 rounds (~7.9 s of continuous fire) from cold to
    // lockout: a pan and a half.
    float m_heatPerShot   = 0.014f;
    float m_coolRate      = 0.30f;   // heat per second, once cooling has begun
    float m_coolDelay     = 0.35f;   // seconds after the last round before it cools
    float m_overheatReset = 0.35f;   // an overheated gun fires again below this

    // Object-space Z span the glow runs along: the CHAMBER, where it is
    // hottest, to the muzzle, where it has cooled to ~30%. The heat dies out a
    // short way behind the chamber, so the stock stays cold although it shares
    // the barrel's mesh buffer. 0.08 is under the front of the pan.
    float m_barrelZMin = 0.5f;
    float m_barrelZMax = 1.24f;

    // Degrees the pan magazine turns per round, clockwise seen from above. A
    // Lewis pan indexes one round at a time and holds 47, so 360/47. 0 = still.
    // "The pan" is every mesh buffer that carries no barrel (see m_heatsBuffer).
    float m_drumStep = 360.0f / 47.0f;

    // --- Not properties: a subclass's constructor sets these -------------------
    // The drum turns about this model-local axis (a principal axis: the
    // rotation is axis * angle in degrees).
    irr::core::vector3df m_drumAxis = irr::core::vector3df(0.0f, 1.0f, 0.0f);

    // Which buffers are the drum. At kNoDrumPlane (the Lewis), every buffer
    // that carries no barrel; otherwise every buffer lying wholly behind this
    // object-space Z (a revolving breech at the back of the gun).
    static constexpr float kNoDrumPlane = 1.0e9f;
    float m_drumBehindZ = kNoDrumPlane;

    // How fast the shown drum angle catches up with the owed one, 1/s. 30 is
    // a ~33 ms click.
    float m_drumEase = 30.0f;

    // The barrel_heat shader's bore mask (BarrelHeatShaderCallback::BoreMask):
    // bore axes along Z at (+-m_boreX, m_boreY), outer radius m_boreRadius.
    // Radius 0 (the Lewis) = Z alone decides, and only buffers reaching past
    // mid-span heat. With a mask every buffer heats and the mask keeps
    // everything off the barrels cold.
    float m_boreX      = 0.0f;
    float m_boreY      = 0.0f;
    float m_boreRadius = 0.0f;

    // --- State --------------------------------------------------------------
    irr::core::vector3df m_baseRotation;   // the placed rotation: the rest pose
    float m_yaw   = 0.0f;                  // current aim, relative to the rest pose
    float m_pitch = 0.0f;                  //   (pitch positive = barrel DOWN)

    // Shown on top of m_pitch, never aimed: a recoil kick a subclass decays
    // itself. The traverse would otherwise snap a kick back inside a frame.
    float m_kickPitch = 0.0f;

    bool  m_mounted    = false;

    // The press of USE that took the gun is still held on the next frames, and
    // must not also let go of it. Cleared once USE is seen released.
    bool  m_useLatched = false;

    float m_fireCooldown = 0.0f;           // ms until the next round may leave

    float m_heat         = 0.0f;
    bool  m_overheated   = false;
    float m_sinceShot    = 1.0e9f;         // ms since the last round
    bool  m_triggerWasDown = false;        // edge detection for the locked-out click

    WeaponEffects m_fx;
    bool  m_fxReady = false;               // built lazily, on the first game-mode update

    // Sets up m_fx on the gun node (and anything else a subclass draws with).
    // Called once, from the first game-mode update.
    virtual void buildEffects(irr::scene::IAnimatedMeshSceneNode* node);

    irr::core::matrix4 baseMatrix() const;

    bool tryMount(anax::Entity& entity);
    void release(bool playSound);

    // Aim angles (relative to the rest pose) that put the barrel on whatever
    // is under the crosshair.
    bool desiredAim(anax::Entity& entity, float& outYaw, float& outPitch);

    virtual void fire(anax::Entity& entity);

    // The heat the barrel glow SHOWS: side 0 is the +X barrel (or the only
    // one), 1 the -X barrel when the bore mask is on. m_heat is what locks the
    // gun out; this may add a per-shot flush on top.
    virtual float shownHeat(int side) const { return m_heat; }

    void updateHeat(anax::Entity& entity, float dt);
    void onOverheat(anax::Entity& entity);

    // Per material: does this buffer carry barrel? Only those heat. The pan
    // magazine is its own buffer sitting right over the chamber, and would
    // otherwise glow with it. Built with the effects, on the first update.
    std::vector<bool> m_heatsBuffer;

    // The pan, spinning. The importer bakes static node transforms into the
    // vertices, so the pan has no joint to turn: its buffer is COPIED into this
    // child node, recentred on the pan's axis, and the original buffer is drawn
    // with no colour and no depth (it stays in the SSAO prepass, where the
    // copy, turning in place, has the same outline). Grabbed: a dying gun node
    // only unlinks it, so destroy() is safe in any teardown order.
    irr::scene::IMeshSceneNode* m_drumNode = nullptr;
    float m_drumAngle  = 0.0f;   // shown
    float m_drumTarget = 0.0f;   // owed: the shown angle eases toward it

    void buildDrum(irr::scene::IAnimatedMeshSceneNode* gun);

    // The drum's trick, for any moving part: copies the gun's buffers 'bufs'
    // into a new child mesh node placed at 'pivot' (gun-local; the copy is
    // shifted by -pivot, so the node turns and scales about it), then hides the
    // originals. Returns the node GRABBED (remove() + drop() it in destroy()),
    // or null if nothing could be copied. The copies start cold on barrel_heat.
    irr::scene::IMeshSceneNode* detachBuffers(irr::scene::IAnimatedMeshSceneNode* gun,
                                              const std::vector<irr::u32>& bufs,
                                              const irr::core::vector3df& pivot);
};
