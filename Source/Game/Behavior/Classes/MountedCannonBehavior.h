#pragma once

#include <vector>

#include "Game/Behavior/Classes/MountedGunBehavior.h"

// ---------------------------------------------------------------------------
// MountedCannonBehavior — a twin-barrelled flak cannon emplacement, on
// content/mesh/object/puckle_1718.glb (re-pivoted by Tools/reorient_glb.py,
// its revolving breech cut into its own buffers by Tools/split_glb_part.py).
//
// Everything about taking, aiming and leaving the gun is MountedGunBehavior's:
// USE from behind, the view held in the arcs, the barrels turning toward the
// crosshair at turnRate, the heat lockout. What differs is the round:
//
//  - The barrels fire IN TURN, +X then -X. Each has its own flash and casing
//    pool, and the one that just fired flushes brighter on the barrel_heat
//    shader (heatFlush) on top of the shared heat.
//  - A round is an explosive SHELL in flight, not a hitscan bullet: shellSpeed
//    with a little gravity, stepped and swept every frame, so a target can walk
//    into it or out of its way. It goes off on contact, on passing within
//    proximityRadius of anything hostile to the player (the flak fuze), or at
//    fuseRange in the open air (a black puff). Inside armDistance it is a dud:
//    the direct hit still lands, the blast does not — which is also what stops
//    a gunner shelling the wall in front of them from killing themselves.
//  - The blast is Explosion::blast(): the same sound, fireball, scorch, splash
//    and shove as the dynamite.
//  - Each round kicks the gun: the barrels jump up (recoilPitch, shown only —
//    the aim is untouched) and the whole gun shifts back a little along the
//    bore (recoilSlide) and runs out again. The breech cylinder indexes a
//    chamber.
//  - Moving parts, cut into their own glTF nodes (split_glb_part.py) and
//    copied into child nodes as the breech is (detachBuffers):
//      barrel_r / barrel_l  the barrel that fired runs back (barrelRecoil)
//                           and out again; each keeps its heat glow
//      feed_drum            the caged three-tube drum under the -X barrel
//                           indexes a third of a turn (feedStep) per round
//      spring_coil          the recuperator spring over the -X barrel squashes
//                           toward the receiver on that barrel's round
//                           (springSquash), rod and nut riding with it
//      lever                the trip lever on the receiver flicks (leverFlick)
//
// The recoil slide moves the ENTITY: the placed position is captured in init()
// and the gun is written back to it exactly once the slide has run out.
// ---------------------------------------------------------------------------
class MountedCannonBehavior : public MountedGunBehavior
{
public:
    MountedCannonBehavior();

    void init(anax::Entity& entity) override;
    void update(anax::Entity& entity, float dt) override;
    void persist(anax::Entity& entity, float dt) override;
    void destroy(anax::Entity& entity) override;

    std::vector<BehaviorProperty> getProperties() override;

protected:
    void  buildEffects(irr::scene::IAnimatedMeshSceneNode* node) override;
    void  fire(anax::Entity& entity) override;
    float shownHeat(int side) const override;

private:
    // --- Properties ---------------------------------------------------------
    // Inherited and reused: "damage" is the DIRECT hit, on top of the blast;
    // "spread", "range" (how far the crosshair probe reaches), the arcs, the
    // heat set, "muzzleOffset" (the +X barrel; -X mirrors it), "ejectOffset"
    // (the +X side's port; mirrored likewise) and "fireSound".
    float m_shellSpeed      = 140.0f;  // m/s
    float m_shellGravity    = 3.0f;    // m/s^2 of drop; a light arc, not the 4x world gravity
    float m_fuseRange       = 150.0f;  // airburst this far out if nothing was struck
    float m_armDistance     = 6.0f;    // a dud before this
    float m_proximityRadius = 1.75f;   // bursts passing this close to a hostile (0 = contact only)
    float m_blastRadius     = 4.5f;
    int   m_blastDamage     = 90;      // at the centre, linear falloff
    float m_blastForce      = 1400.0f;
    float m_recoilPitch     = 2.5f;    // degrees the barrels jump per round
    float m_recoilSlide     = 0.03f;   // metres the whole gun shifts back per round
    float m_heatFlush       = 0.12f;   // extra glow on the barrel that just fired, fading
    float m_barrelRecoil    = 0.09f;   // metres the firing barrel runs back
    float m_feedStep        = 120.0f;  // degrees the feed drum indexes per round
    float m_springSquash    = 0.3f;    // fraction of its length the spring gives
    float m_leverFlick      = 35.0f;   // degrees the trip lever throws

    // --- State --------------------------------------------------------------
    int   m_nextBarrel = 0;            // 0 = +X, 1 = -X
    float m_flush[2]   = { 0.0f, 0.0f };

    WeaponEffects m_fxLeft;            // the -X barrel's flash, light and casings

    irr::core::vector3df m_basePosition;
    float m_slide     = 0.0f;          // metres back from the placed position, shown
    bool  m_slideLive = false;         // the entity is off its placed position

    struct Shell
    {
        irr::core::vector3df pos, vel;
        float travelled = 0.0f;
        bool  active    = false;
        irr::scene::IBillboardSceneNode* glow = nullptr;   // grabbed
    };
    std::vector<Shell> m_shells;

    struct BlastLight
    {
        irr::scene::ILightSceneNode* node = nullptr;       // grabbed
        float time   = 1.0e9f;         // ms since the blast
        bool  active = false;
    };
    std::vector<BlastLight> m_lights;

    Shell* acquireShell();
    void   stepShells(anax::Entity& gun, float dt);

    // Ends a shell at 'at'. 'struck' is the node it hit, or null for a fuze
    // burst in the air. Unarmed: the direct hit and sparks only.
    void   detonate(Shell& shell, const irr::core::vector3df& at, const irr::core::vector3df& normal,
                    irr::scene::ISceneNode* struck);

    void   flashLight(const irr::core::vector3df& at);
    void   updateLights(float dt);

    // --- Moving parts -------------------------------------------------------
    enum class PartMotion { Slide, Spin, Squash };
    struct Part
    {
        const char*          name;
        irr::core::aabbox3df select;   // gun-local: every buffer lying wholly inside
        irr::core::vector3df pivot;    // gun-local: the node sits (turns, squashes) here
        irr::core::vector3df axis;     // unit: slide direction, spin axis, or squash axis
        PartMotion           motion;
        int                  side;     // the barrel whose round moves it; -1 = either
        bool                 heats;    // a barrel: carries the heat glow
        const float*         amount;   // per round (a property): metres, degrees, fraction
        float                tau;      // seconds back to rest; 0 = it INDEXES, keeping each step
        irr::scene::IMeshSceneNode* node = nullptr;   // grabbed
        float shown = 0.0f;
        float owed  = 0.0f;            // indexing only: where 'shown' is easing to
    };
    std::vector<Part> m_parts;

    void buildParts(irr::scene::IAnimatedMeshSceneNode* gun);
    void kickParts(int side);
    void updateParts(float dt);
    void destroyParts();
};
