#pragma once

#include "irrlicht.h"

#include <map>
#include <string>
#include <vector>

// A ragdoll, described in the terms of one mesh's skeleton: which joints get a
// rigid body, how big, and how far each joint may bend.
//
// This is the `.ragdoll` sidecar that sits beside a mesh the way `.anim` does
// (content/mesh/npc/foo/foo.glb -> foo.ragdoll). It is kept FREE OF PHYSX TYPES:
// a swing cone plus a twist range maps equally onto a maximal PxArticulation
// joint, a PxD6Joint, or whatever PhysX 5 calls it next. Everything here is in
// MESH space (the space the vertices and the joint globals live in) and in
// degrees; RagdollRig resolves it against the loaded mesh, and RagdollInstance
// scales it by the node at activation.
//
//   <ragdoll version="1" totalMass="70">
//     <body joint="mixamorig:LeftLeg" to="mixamorig:LeftFoot" radius="0.06">
//       <joint swingY="75" swingZ="8" twistLo="-10" twistHi="10"
//              bend="0 0 1" centre="70"/>
//     </body>
//   </ragdoll>
//
// Joints with no <body> are MERGED into the nearest ancestor that has one: they
// keep whatever local rotation they had at the moment of death, for as long as
// the ragdoll lives.
//
// Phase 0 profiles are hand-written. The generator (phase 2) will write the same
// format, and will keep <override> elements verbatim - see the plan.

// Swing cone + twist about the child bone, relative to the REST pose.
struct RagdollJointSpec
{
    // Half-angles of the swing cone, degrees. The cone's axis is the child bone
    // at rest; swingY is the rotation allowed ABOUT the joint's Y axis, which
    // moves the bone toward/away from 'bend'; swingZ is the rotation about Z,
    // which moves it sideways out of that plane.
    float swingY = 30.0f;
    float swingZ = 30.0f;

    // Twist about the bone itself, degrees.
    float twistLo = -20.0f;
    float twistHi =  20.0f;

    // Hinge-like joints (knees, elbows) do not bend symmetrically about their
    // rest pose - a straight knee sits at one END of its range. 'bend' is the
    // MESH-SPACE direction the child bone swings toward when the joint flexes
    // (for a knee on a -Z-facing glTF character: backwards, 0 0 1), and
    // 'centre' tilts the cone that many degrees toward it, so a cone of 75
    // centred at 70 gives -5..145 in the bend plane.
    //
    // Without 'bend' the Y/Z axes are arbitrary but stable, and only a
    // symmetric cone (swingY == swingZ) means anything.
    bool                 hasBend = false;
    irr::core::vector3df bend;
    float                centre  = 0.0f;
};

struct RagdollBodySpec
{
    // The joint this body drives. Required.
    std::string joint;

    // Body this one hangs off, by its joint name. Empty = the nearest ancestor
    // joint that has a body - which is right for every normal skeleton, and is
    // what makes a merged clavicle hand the upper arm to the chest.
    std::string parent;

    // The capsule runs between the REST positions of these two joints. 'from'
    // defaults to 'joint'. A leaf with nothing to aim at uses 'length' along
    // 'axis' instead.
    std::string from;
    std::string to;

    // Mesh units to carry the capsule on past 'to' - a forearm swallowing a hand
    // that has no body of its own.
    float extend = 0.0f;

    // Explicit REST-pose segment endpoints, mesh space. Override from/to (and
    // length/extend) when present. This is what the generator writes: its
    // segments end at the centroid of several child joints, or at the far end
    // of a leaf's own vertices, neither of which is a single joint.
    bool                 hasA = false;
    bool                 hasB = false;
    irr::core::vector3df a;
    irr::core::vector3df b;

    // Capsule centre, mesh space, at rest. Default: the middle of the segment.
    // A stubby body (a pelvis, a torso section) is fitted to its own vertices
    // rather than to its bone, and its capsule sits where the flesh is.
    bool                 hasCapsuleCentre = false;
    irr::core::vector3df capsuleCentre;

    // Capsule axis, MESH space, at rest. Overrides the from->to direction for
    // the SHAPE only; the joint's twist axis is still from->to. That split is
    // what lets a torso section be a horizontal capsule (it is wide, not tall)
    // while its spine joint still twists about the spine.
    bool                 hasAxis = false;
    irr::core::vector3df axis;

    // Only used when 'to' is empty: a segment of this length from 'from' along
    // 'axis' (or +Y of the joint's own frame if there is no axis either).
    float length = 0.0f;

    float radius = 0.05f;

    // < 0 = derived: half the segment minus the radius, so the capsule's tips
    // land on the joints. Set it explicitly for a capsule that is wider than
    // its segment is long (a pelvis).
    float halfHeight = -1.0f;

    // Relative density. Masses are density x volume, then normalised to the
    // profile's total.
    float density = 1.0f;

    RagdollJointSpec limits;
};

struct RagdollProfile
{
    std::string path;   // for log lines

    // Written by RagdollGenerator. A profile WITHOUT this is hand-written, and
    // 'ragdoll_generate write' refuses to overwrite it.
    bool generated = false;

    // Total mass the bodies are normalised to. 0 = 70 x (height / 1.8)^3, so a
    // big monster weighs proportionally more than a man.
    float totalMass = 0.0f;

    // No parent/child mass ratio beyond this. The articulation solver copes
    // badly with a light link driving a heavy one; 10:1 is the usual line.
    float maxMassRatio = 10.0f;

    std::vector<RagdollBodySpec> bodies;

    // Reads <body> elements, then applies <override> elements on top:
    //
    //   <override joint="J" radius="0.07"/>        change attributes of J's body
    //   <override joint="J"><joint twistHi="5"/></override>   ... or its limits
    //   <override joint="J" remove="1"/>           drop J's body (it merges)
    //   <override joint="J" to="K" radius=".."/>   add a body the generator skipped
    //
    // Overrides are the hand edits on a generated profile, and save() carries
    // them across a regeneration VERBATIM - an explicit setting always beats
    // the generated default (the Mixamo-sidecar lesson).
    bool load(const std::string& file);

    // Writes the bodies. Any <override> elements already in 'file' are copied
    // into the new document unchanged.
    bool save(const std::string& file) const;

    // "content/mesh/npc/foo/foo.glb" -> "content/mesh/npc/foo/foo.ragdoll"
    static std::string sidecarPath(const std::string& meshPath);

    // Merge edits into 'file''s <override> elements - one per joint, created
    // if missing, attributes set or replaced, nothing else in the file touched.
    // 'body' holds <body> attributes (radius, halfHeight, density), 'limits'
    // the <joint> ones (swingY, swingZ, twistLo, twistHi, centre). The file
    // must already exist.
    using EditMap = std::map<std::string, std::map<std::string, float>>;
    static bool writeOverrides(const std::string& file, const EditMap& body, const EditMap& limits);
};
