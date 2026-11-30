#pragma once

#include "Engine/Physics/Ragdoll/RagdollProfile.h"

#include <irrlicht.h>

#include <string>
#include <vector>

// One clip of the mesh's concatenated timeline, in absolute mesh frames.
struct RagdollClip
{
    std::string name;
    float       first = 0.0f;
    float       last  = 0.0f;
};

struct RagdollGeneratorOptions
{
    // A joint gets a body if it owns at least this fraction of the vertices
    // AND its segment is at least this fraction of the character's height.
    // Short single-child runs (spines, tails, necks) are merged downward until
    // they are long enough; anything still too small merges into its parent.
    float minShare  = 0.015f;
    float minLength = 0.04f;
    int   maxBodies = 40;      // PhysX's limit is 64 links; headroom kept

    // A leaf (a hand, a head, a tail tip) must be this much longer than
    // minLength: its length runs to the far edge of its own vertices, which
    // flattered the cultist's toes into bodies at 1.0.
    float leafLengthFactor = 1.5f;

    // A body whose bone is shorter than this x its radius is "stubby" - a
    // pelvis, a torso section - and gets a capsule fitted to the mesh's cross-
    // section across the bone instead of along it.
    float stubbyRatio = 1.2f;

    // Capsule ends pulled in by this x radius where they meet the parent, so
    // a fat thigh does not start out overlapping its neighbour.
    float endShrink = 0.15f;

    // Non-adjacent bodies that overlap at rest (the cultist's robe makes its
    // thighs touch) have both radii scaled down until they clear by this
    // fraction. Adjacent links never collide, so only the rest matter - and a
    // pair that starts interpenetrating is flung apart on the first step.
    float overlapClearance = 0.95f;

    // --- Joint limits ---------------------------------------------------------
    float sampleRate = 30.0f;  // samples per second of animation
    float marginDeg  = 15.0f;  // added to every mined range: animation never shows a dead body's slack
    float minSwingDeg = 5.0f;
    float maxSwingDeg = 120.0f;
    float maxTwistDeg = 90.0f;

    // A joint that never moves more than this in any clip gets the template
    // (or default) limits instead of a mined one.
    float staticDeg = 3.0f;
};

// Builds a RagdollProfile from a loaded skinned mesh and its clips.
//
// IN-ENGINE, on the ISkinnedMesh the renderer uses, on purpose: it sees joint
// space exactly as the renderer does - after the glTF Z mirror, after
// Irrlicht's joint ordering, and with the .b3d loader's unweighted helper
// nodes still in the chain.
//
//   bodies    dominant-weight vertex sets, share and length thresholds, chain
//             collapse, a 40-body cap
//   shapes    capsule per body: bone-aligned with a median radius, or fitted
//             across the cross-section for stubby bodies; rest-pose overlaps
//             between non-adjacent bodies shrunk away
//   limits    every clip sampled at 30 Hz; each body's rotation relative to its
//             parent split into swing and twist in the joint frame the rig
//             will build; cone centre + extents + margin; humanoid name caps
//
// Touches the SHARED mesh: it skins it once in the rest pose to read rest
// vertex positions. Every node re-applies its own pose before it is next
// skinned, so nothing on screen is disturbed.
class RagdollGenerator
{
public:
    static bool generate(irr::scene::ISkinnedMesh* mesh, const std::vector<RagdollClip>& clips,
                         float fps, const RagdollGeneratorOptions& options,
                         RagdollProfile& out, std::string* report = nullptr);
};
