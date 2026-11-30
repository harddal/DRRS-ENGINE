#pragma once

#include "Engine/Animation/AnimPose.h"
#include "Engine/Physics/Ragdoll/RagdollGenerator.h"
#include "Engine/Physics/Ragdoll/RagdollInstance.h"
#include "Engine/Physics/Ragdoll/RagdollProfile.h"
#include "Engine/Physics/Ragdoll/RagdollRig.h"
#include "Engine/Types.h"

#include <anax/anax.hpp>
#include <irrlicht.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

// Death ragdolls: which entities are limp, the budget, freezing, and handing
// the simulated pose to each node once per rendered frame.
//
// NOT AN anax SYSTEM, deliberately. A ragdoll starts from inside a behaviour's
// update - the middle of an entity iteration - and anax only re-filters an
// entity into a system at the next world refresh (feedback_anax_addcomponent_
// activate). A corpse would then spend a frame with a live articulation and
// nobody reading it back. So the ragdolls live in a plain list here, keyed by
// entity, and removal is noticed lazily: anax bumps a killed entity's counter,
// so a stale handle reports isValid() == false before its node is deleted.
//
// Engine layer: nothing here knows about damage, gore or behaviours. The game
// calls activate() from CharacterBehavior::handleDeath and applyHit() from
// GameplaySystem::damageEntity, translating its own DamageContext into a
// RagdollHit.
//
// The flow, per activation:
//
//   activate()      fixed step, from the behaviour. Captures the pose ON SCREEN
//                   (the AnimGraph's final pose, or the setFrameLoop clip
//                   re-sampled at getFrameNr()), builds the articulation, seeds
//                   the animation's momentum, applies the killing hit.
//   step()          fixed step, before PhysicsManager::update. Age, gravity
//                   scale, freeze, debug draw.
//   readback()      once per rendered frame, AFTER AnimationSystem - so an
//                   AnimGraph's release() has already cleared its pose and the
//                   ragdoll is the last writer. Moves the node with the root
//                   body and hands the pose to setExternalPose().
//   freeze          sleeping, too old, or evicted by the budget: the last pose
//                   stays on the node, the articulation is released, and the
//                   body is BAKED (below). A corpse then costs what a static
//                   prop does, and wakes again if shot.
//
// Baking. The mesh is shared by every node that loaded it, and a node with an
// external pose re-skins it on the CPU - and re-uploads every vertex - each
// time it is drawn: OnAnimate, render, the prepass, every shadow caster. Live
// NPCs on the same clip mostly hit CSkinnedMesh's same-frame early-out; a
// corpse's pose is unique, so it never does, and it was paying that forever for
// a pose that cannot change. bake() skins it once into a static per-node copy
// (rigid-buffer transforms folded in, the node's own materials) and setMesh()es
// the node onto that. Same node, so visibility, gibbing, hit tests and removal
// are untouched. Nodes with joint scene nodes are left skinned: setMesh() would
// orphan them. Waking a body swaps the shared mesh back FIRST - rigFor() and
// the readback need it skinned.
class RagdollSystem
{
public:
    // --- Game-facing --------------------------------------------------------

    // Make this entity a ragdoll. Returns false if it cannot be one (no
    // profile for its mesh, no skinned node, ragdolls disabled) - the caller
    // then plays its death animation as before.
    //
    // 'hit' is applied only when this call CREATES the ragdoll. An entity that
    // is already limp is left alone: further hits go through applyHit(), which
    // is what lets a console test pre-empt the behaviour's own death call
    // without the killing shot landing twice.
    //
    // 'nodeVelocity' is how fast the body was travelling, world units/sec.
    bool activate(anax::Entity& entity, const RagdollHit* hit,
                  const irr::core::vector3df& nodeVelocity = irr::core::vector3df(0.0f, 0.0f, 0.0f));

    // Push a limp body. A frozen one is woken first if the budget allows.
    // Returns true if a ragdoll took the hit.
    bool applyHit(entityid id, const RagdollHit& hit);

    bool isRagdoll(entityid id) const;   // active or frozen
    bool isActive(entityid id) const;    // simulating right now

    // Where the root body (the pelvis) is now, world space. This, not the
    // node's bounding box, is where a body lying down actually is: the bbox
    // belongs to the SHARED mesh and reflects whichever node skinned last.
    bool rootPosition(entityid id, irr::core::vector3df& out) const;

    // Would activate() find a profile for this entity's mesh? Loads it if not
    // cached yet.
    bool hasProfile(anax::Entity& entity);

    // --- Engine-facing ------------------------------------------------------
    void step(irr::f32 dtMs);
    void readback();

    // Release every articulation. MUST run before PhysicsManager::destroyScene.
    void clear();

    // Drop the cached profiles and rigs so edited .ragdoll files are re-read.
    // Live ragdolls are frozen first, keeping their poses.
    void reloadProfiles();

    // Restart every ragdoll of this mesh from the pose it is in, on a rig
    // rebuilt from the (edited) cached profile - so a tuning change is seen on
    // the bodies already lying there. They restart at rest.
    void restartMesh(const std::string& meshPath);

    // The in-game tuning panel (RagdollPanel.cpp). Drawn every frame from
    // Engine::run next to the console; usable while the console is open, which
    // is when there is a cursor.
    void drawPanel();
    static bool panelOpen;

    // --- Diagnostics (console) ------------------------------------------------

    // Transform round trip on one entity. Checks, and returns as text:
    //  1. SkeletonTopology's composed globals against CSkinnedMesh's own
    //     GlobalAnimatedMatrix for the captured pose;
    //  2. capture -> articulation -> readback, with NO simulation step, against
    //     the captured pose. Both must be ~0 (well under a millimetre).
    //  3. joint anchors that do not coincide, and joints that start outside
    //     their limits (those will pop on the first step).
    std::string roundtrip(anax::Entity& entity);

    // Run the generator on this entity's mesh and return its per-body report.
    //   ""       report only
    //   "use"    also make it this mesh's profile IN MEMORY, until
    //            reloadProfiles() - for judging it by eye against a hand one
    //   "write"  save it as the mesh's .ragdoll sidecar (keeping any <override>
    //            elements) and reload - UNLESS the existing sidecar is
    //            hand-written, in which case it goes to <mesh>.generated.ragdoll
    //            beside it and the hand profile stays in charge
    std::string generate(anax::Entity& entity, const std::string& mode);

    size_t activeCount() const;
    size_t frozenCount() const;
    size_t bakedCount() const;

    // Apply a change of 'bakeFrozen' to the corpses already lying there.
    void applyBakeSetting();

    // --- Tuning (console: ragdoll*) -------------------------------------------
    static bool  enabled;          // master switch; off = death animations everywhere
    static bool  debugDraw;
    static int   maxActive;        // activating one more freezes the OLDEST
    static float maxTimeMs;        // freeze after this long even if still moving
    static float gravityScale;     // x scene gravity; 1 = same as props
    static float hitImpulseScale;  // per point of damage, for a shot
    static float blastImpulseScale;// per point of damage, for an explosion
    static bool  autoGenerate;     // a mesh with no .ragdoll gets one generated in memory
    static float floatRatio;       // body density / water density; < 1 floats, 0 = no buoyancy
    static bool  bakeFrozen;       // frozen corpses render from a static copy, not the skinned mesh
    static RagdollGeneratorOptions generatorOptions;
    static RagdollTuning tuning;

private:
    struct CacheEntry
    {
        bool                        loaded = false;   // tried the disk at all
        bool                        valid  = false;   // ... and found a usable profile
        RagdollProfile              profile;
        irr::scene::ISkinnedMesh*   mesh = nullptr;   // the rig below was built for this
        std::shared_ptr<RagdollRig> rig;
    };

    struct Ragdoll
    {
        anax::Entity entity;
        entityid     id = _entity_null_value;

        std::shared_ptr<RagdollRig>      rig;        // keeps the rig alive for the instance
        std::unique_ptr<RagdollInstance> instance;   // null once frozen

        AnimPose             pose;          // last pose handed to the node
        irr::core::vector3df nodeOrigin;    // transform node position at activation
        irr::core::vector3df rootOrigin;    // root body joint at activation, world
        irr::core::vector3df rootWorld;     // ... and where it is now
        float                ageMs = 0.0f;
        unsigned             serial = 0;    // activation order, for the budget

        // Baked: the node renders a static copy, and this holds the shared
        // skinned mesh (grabbed) and the node's materials to swap back to.
        irr::scene::IAnimatedMesh*      skinnedMesh = nullptr;
        std::vector<irr::video::SMaterial> materials;

        Ragdoll() = default;
        Ragdoll(const Ragdoll&)            = delete;
        Ragdoll& operator=(const Ragdoll&) = delete;

        // The node may already be gone (entity killed); only the grab is ours.
        ~Ragdoll() { if (skinnedMesh) skinnedMesh->drop(); }
    };

    std::shared_ptr<RagdollRig> rigFor(anax::Entity& entity, irr::scene::ISkinnedMesh*& skinned);

    // The entity's clips, in the generator's terms, and the fps they run at.
    static std::vector<RagdollClip> clipsOf(anax::Entity& entity, float& fps);

    // The pose currently on screen, and (for a setFrameLoop node) the same clip
    // a little earlier for the velocity estimate.
    bool capturePose(anax::Entity& entity, irr::scene::ISkinnedMesh* skinned,
                     AnimPose& pose, AnimPose& prev, float& prevDt, bool& havePrev);

    bool startInstance(Ragdoll& r, const AnimPose& pose, const AnimPose* prev, float prevDt,
                       const irr::core::vector3df& nodeVelocity, const RagdollHit* hit);

    void writePose(Ragdoll& r, const irr::core::vector3df& nodeShift);
    void freeze(Ragdoll& r);
    bool bake(Ragdoll& r);
    void unbake(Ragdoll& r);
    void enforceBudget(size_t incoming);
    void drawDebug(const RagdollInstance& inst) const;

    Ragdoll*       find(entityid id);
    const Ragdoll* find(entityid id) const;

    // Panel state: per mesh, per joint, the attributes edited this session -
    // exactly what 'Save overrides' writes.
    struct PanelEdits
    {
        std::map<std::string, std::map<std::string, float>> body;    // joint -> attr -> value
        std::map<std::string, std::map<std::string, float>> limits;  // joint -> attr -> value
    };
    std::map<std::string, PanelEdits> m_edits;
    std::string m_panelMesh;
    std::string m_panelStatus;

    std::map<std::string, CacheEntry> m_cache;
    std::vector<std::unique_ptr<Ragdoll>> m_ragdolls;
    unsigned m_serial = 0;
};
