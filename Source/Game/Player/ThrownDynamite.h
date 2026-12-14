#pragma once
#include "Engine/Types.h"
#include <irrlicht.h>

// The player's grenade: a lit stick of dynamite, thrown from the eye with no
// viewmodel animation (there is none yet), that tumbles about as a PhysX body
// and goes off when its fuse burns down. In water it sinks slowly and is
// dragged to a stop within a few metres; the fuse keeps burning, and the blast
// goes off as an underwater one (see Explosion::blast).
//
// The stick is the suicide cultist's (content/mesh/item/dynamite_stick.glb,
// same fuse effect) and the blast is his too -- Explosion::blast() -- so the
// two read and hit identically.
//
// Sticks are raw root scene nodes owned by no entity, like a dropped HeldProp,
// so they would survive a scene load. Engine::clearScene() calls clearAll()
// before the PhysX scene goes; PlayerController::destroy() does too, since a
// game->editor switch tears the controller down.
namespace ThrownDynamite
{
    struct Throw
    {
        irr::core::vector3df origin;            // where the stick appears, world
        irr::core::vector3df velocity;          // m/s
        irr::core::vector3df angularVelocity;   // rad/s
        float                fuseMs = 2500.0f;
    };

    // Precache the mesh, effects and sounds. Cheap to call again.
    void precache();

    // False if the mesh or the physics scene is unavailable.
    bool spawn(const Throw& t);

    // Ticks every live stick: follows its body, keeps the fuse burning, and
    // detonates the ones whose fuse is out. dt is MILLISECONDS.
    void update(float dtMs);

    // Remove every live stick WITHOUT detonating it.
    void clearAll();

    int liveCount();

    // ---- Tuning (metres, seconds; PhysX gravity here is 4x real, -39.24) ----
    extern float g_throwSpeed;   // along the look vector
    extern float g_throwLift;    // added straight up, so a level throw arcs
    extern float g_fuseMs;
    extern float g_blastRadius;
    extern int   g_blastDamage;
    extern float g_blastForce;

    // Throw timing, used by PlayerController's placeholder throw animation
    // until a real first-person clip exists (then the clip's frames decide).
    extern float g_windupMs;     // empty hands -> stick leaves the hand
    extern float g_recoverMs;    // stick gone -> weapon starts coming back

    // In water (any water volume, via Engine/Physics/Buoyancy):
    extern float g_waterBuoyancy;   // fraction of its weight the water carries; < 1 sinks
    extern float g_waterDrag;       // per second, on top of Buoyancy's own drag
    extern float g_waterEntryKeep;  // fraction of its velocity a stick keeps through the surface
}
