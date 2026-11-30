#include "Engine/Physics/Ragdoll/RagdollGenerator.h"

#include "Engine/Animation/AnimSampler.h"
#include "Engine/Animation/SkeletonTopology.h"
#include "Engine/Physics/Ragdoll/RagdollRig.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

using namespace irr;
using namespace physx;
using namespace RagdollMath;

namespace
{
    const float k_toRad = PxPi / 180.0f;
    const float k_toDeg = 180.0f / PxPi;

    std::string strFormat(const char* fmt, ...)
    {
        char buf[512];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        return buf;
    }

    // --- Humanoid template ------------------------------------------------------
    // CAPS, intersected with the mined range - never a replacement for it - and
    // the fallback for a joint that no clip ever moves. One row per role, with
    // the name tails of every rig family in the content: Mixamo ("mixamorig:"
    // prefix), sophia (the same limb names, no prefix) and the zombie's
    // Softimage biped ("Biped_Skeleton_LShin").
    struct RoleCaps
    {
        const char* role;
        const char* tails[12];
        float maxSwingY;     // cap on the half-angle in the bend plane
        float maxSwingZ;     // cap on the half-angle out of it
        float twistLo;       // twist is intersected with this range
        float twistHi;
        float hyperext;      // hinge: degrees allowed past straight; < 0 = not a hinge
        float defaultCone;   // static-joint fallback
    };

    const RoleCaps k_roles[] =
    {
        { "knee",      { "LeftLeg", "RightLeg", "LShin", "RShin", "LCalf", "RCalf", "Shin", "Calf" },
                       80.0f, 10.0f, -15.0f, 15.0f,  5.0f, 40.0f },
        { "elbow",     { "LeftForeArm", "RightForeArm", "LForearm", "RForearm", "ForeArm", "Forearm", "LowerArm" },
                       80.0f, 12.0f, -70.0f, 70.0f,  5.0f, 40.0f },
        { "thigh",     { "LeftUpLeg", "RightUpLeg", "LThigh", "RThigh", "Thigh", "UpperLeg" },
                       100.0f, 60.0f, -40.0f, 40.0f, -1.0f, 45.0f },
        { "upper arm", { "LeftArm", "RightArm", "LBicep", "RBicep", "UpperArm" },
                       110.0f, 110.0f, -80.0f, 80.0f, -1.0f, 60.0f },
        { "spine",     { "Spine", "Spine1", "Spine2", "Spine3", "Spine01", "Spine02", "Chest" },
                       35.0f, 35.0f, -30.0f, 30.0f, -1.0f, 20.0f },
        { "neck/head", { "Neck", "Head" },
                       55.0f, 55.0f, -60.0f, 60.0f, -1.0f, 35.0f },
        { "foot",      { "LeftFoot", "RightFoot", "LFoot", "RFoot", "Foot", "Ankle" },
                       45.0f, 35.0f, -20.0f, 20.0f, -1.0f, 25.0f },
        { "hand",      { "LeftHand", "RightHand", "LHand", "RHand", "Hand" },
                       70.0f, 50.0f, -40.0f, 40.0f, -1.0f, 35.0f },
    };

    // Whole name, or a tail that starts at a separator - "Spine" must not match
    // "LeftSpine", and "Leg" is deliberately not a tail at all (monster legs
    // are not knees).
    bool tailMatches(const char* name, const char* tail)
    {
        const size_t n = strlen(name);
        const size_t t = strlen(tail);
        if (t > n || strcmp(name + (n - t), tail) != 0)
            return false;
        if (t == n)
            return true;

        const char before = name[n - t - 1];
        return before == ':' || before == '_' || before == '|' || before == '.' || before == ' ';
    }

    const RoleCaps* roleOf(const char* name)
    {
        for (const RoleCaps& r : k_roles)
            for (const char* tail : r.tails)
                if (tail && tailMatches(name, tail))
                    return &r;
        return nullptr;
    }

    // --- Small statistics ---------------------------------------------------------

    float percentile(std::vector<float> v, float p)
    {
        if (v.empty())
            return 0.0f;

        const size_t k = std::min(v.size() - 1, static_cast<size_t>(p * static_cast<float>(v.size() - 1) + 0.5f));
        std::nth_element(v.begin(), v.begin() + k, v.end());
        return v[k];
    }

    PxVec3 centroid(const std::vector<PxVec3>& pts, const std::vector<int>& idx)
    {
        PxVec3 c(0.0f);
        for (int i : idx)
            c += pts[i];
        return idx.empty() ? c : c / static_cast<float>(idx.size());
    }

    // Major principal axis by power iteration. Robust enough for "which way is
    // this blob long"; exactness is not needed.
    PxVec3 majorAxis(const std::vector<PxVec3>& pts, const std::vector<int>& idx, const PxVec3& mean)
    {
        PxMat33 cov(PxZero);
        for (int i : idx)
        {
            const PxVec3 d = pts[i] - mean;
            cov.column0 += d * d.x;
            cov.column1 += d * d.y;
            cov.column2 += d * d.z;
        }

        PxVec3 v(0.577f, 0.577f, 0.577f);
        for (int it = 0; it < 48; ++it)
        {
            PxVec3 next = cov * v;
            const float len = next.magnitude();
            if (len < 1e-12f)
                return PxVec3(0.0f, 1.0f, 0.0f);
            v = next / len;
        }
        return v;
    }

    float distanceToSegment(const PxVec3& p, const PxVec3& a, const PxVec3& b)
    {
        const PxVec3 ab = b - a;
        const float  d  = ab.magnitudeSquared();
        const float  t  = (d > 1e-12f) ? PxClamp((p - a).dot(ab) / d, 0.0f, 1.0f) : 0.0f;
        return (p - (a + ab * t)).magnitude();
    }

    // Where a LEAF's segment ends: toward its own vertices' centroid, as far as
    // the 90th percentile of them reaches. The centroid direction rather than a
    // principal axis, because a principal axis cannot tell a foot (long forward)
    // from a head (nearly round) - the centroid is always on the flesh side.
    PxVec3 leafEnd(const std::vector<PxVec3>& pts, const std::vector<int>& idx, const PxVec3& origin,
                   const PxVec3& fallbackDir)
    {
        if (idx.empty())
            return origin;

        PxVec3 dir = centroid(pts, idx) - origin;
        if (dir.magnitude() < 1e-4f)
            dir = fallbackDir;
        if (dir.magnitude() < 1e-6f)
            dir = PxVec3(0.0f, 1.0f, 0.0f);
        dir.normalize();

        std::vector<float> proj;
        proj.reserve(idx.size());
        for (int i : idx)
            proj.push_back((pts[i] - origin).dot(dir));

        return origin + dir * std::max(percentile(proj, 0.9f), 0.0f);
    }

    // Closest distance between segments p1-q1 and p2-q2 (Ericson, Real-Time
    // Collision Detection 5.1.9).
    float segmentDistance(const PxVec3& p1, const PxVec3& q1, const PxVec3& p2, const PxVec3& q2)
    {
        const PxVec3 d1 = q1 - p1, d2 = q2 - p2, r = p1 - p2;
        const float  a = d1.dot(d1), e = d2.dot(d2), f = d2.dot(r);
        float s = 0.0f, t = 0.0f;

        if (a <= 1e-12f && e <= 1e-12f)
            return r.magnitude();

        if (a <= 1e-12f)
        {
            t = PxClamp(f / e, 0.0f, 1.0f);
        }
        else
        {
            const float c = d1.dot(r);
            if (e <= 1e-12f)
            {
                s = PxClamp(-c / a, 0.0f, 1.0f);
            }
            else
            {
                const float b     = d1.dot(d2);
                const float denom = a * e - b * b;
                s = (denom > 1e-12f) ? PxClamp((b * f - c * e) / denom, 0.0f, 1.0f) : 0.0f;
                t = (b * s + f) / e;
                if (t < 0.0f)      { t = 0.0f; s = PxClamp(-c / a, 0.0f, 1.0f); }
                else if (t > 1.0f) { t = 1.0f; s = PxClamp((b - c) / a, 0.0f, 1.0f); }
            }
        }

        return ((p1 + d1 * s) - (p2 + d2 * t)).magnitude();
    }

    // The core segment of a spec's capsule at rest, as RagdollRig will build it.
    void capsuleCore(const RagdollBodySpec& s, PxVec3& p, PxVec3& q)
    {
        if (s.hasCapsuleCentre && s.hasAxis)
        {
            const PxVec3 axis = px(s.axis).getNormalized();
            p = px(s.capsuleCentre) - axis * std::max(s.halfHeight, 0.0f);
            q = px(s.capsuleCentre) + axis * std::max(s.halfHeight, 0.0f);
            return;
        }

        const PxVec3 a = px(s.a), b = px(s.b);
        const float  len = (b - a).magnitude();
        const float  hh  = (s.halfHeight >= 0.0f) ? s.halfHeight : std::max(0.0f, 0.5f * len - s.radius);
        const PxVec3 mid = (a + b) * 0.5f;
        const PxVec3 dir = (len > 1e-6f) ? (b - a) / len : PxVec3(0.0f, 1.0f, 0.0f);
        p = mid - dir * hh;
        q = mid + dir * hh;
    }

    struct BodyInfo
    {
        int   joint   = -1;
        int   end     = -1;     // deepest joint collapsed into it
        float share   = 0.0f;   // of all weighted vertices
        bool  stubby  = false;
    };
}

bool RagdollGenerator::generate(scene::ISkinnedMesh* mesh, const std::vector<RagdollClip>& clips,
                                float fps, const RagdollGeneratorOptions& opt,
                                RagdollProfile& out, std::string* report)
{
    std::string rep;

    SkeletonTopology sk;
    if (!sk.bind(mesh))
    {
        spdlog::error("RagdollGenerator: mesh has no skeleton");
        return false;
    }

    const u32 n = sk.count();
    const core::array<scene::ISkinnedMesh::SJoint*>& joints = mesh->getAllJoints();

    // --- Rest pose, as the mesh itself would build it -------------------------
    AnimPose rest;
    rest.reset(n);
    for (u32 j = 0; j < n; ++j)
        if (sk.keyed(j))
            rest.joints[j] = sk.poseFromLocal(j, joints[j]->LocalMatrix, scene::SJointPose());

    std::vector<core::matrix4> G;
    sk.composeGlobals(rest, G);

    std::vector<PxVec3> origin(n);
    for (u32 j = 0; j < n; ++j)
        origin[j] = PxVec3(G[j][12], G[j][13], G[j][14]);

    // --- Rest-pose vertices -----------------------------------------------------
    // SWeight::StaticPos is private, and the buffers hold whatever the last node
    // skinned, so skin the shared mesh in the rest pose and read that back. The
    // rest pose - not the bind pose - because the rig's frames are rest frames.
    mesh->applyPose(rest.joints);
    mesh->skinMesh();

    std::vector<PxVec3> pts;
    std::vector<u32>    base(mesh->getMeshBufferCount() + 1, 0);
    for (u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
    {
        base[b] = static_cast<u32>(pts.size());
        const scene::IMeshBuffer* mb = mesh->getMeshBuffer(b);
        for (u32 v = 0; v < mb->getVertexCount(); ++v)
            pts.push_back(px(mb->getPosition(v)));
    }
    base[mesh->getMeshBufferCount()] = static_cast<u32>(pts.size());

    // Each vertex belongs to the joint with its DOMINANT weight.
    std::vector<float> bestW(pts.size(), 0.0f);
    std::vector<int>   bestJ(pts.size(), -1);
    for (u32 j = 0; j < n; ++j)
    {
        for (u32 w = 0; w < joints[j]->Weights.size(); ++w)
        {
            const scene::ISkinnedMesh::SWeight& weight = joints[j]->Weights[w];
            if (weight.buffer_id >= mesh->getMeshBufferCount())
                continue;

            const u32 i = base[weight.buffer_id] + weight.vertex_id;
            if (i >= base[weight.buffer_id + 1])
                continue;

            if (weight.strength > bestW[i])
            {
                bestW[i] = weight.strength;
                bestJ[i] = static_cast<int>(j);
            }
        }
    }

    std::vector<std::vector<int>> verts(n);
    float lowY = 1e30f, highY = -1e30f;
    size_t weightedCount = 0;
    for (size_t i = 0; i < pts.size(); ++i)
    {
        if (bestJ[i] < 0)
            continue;
        verts[bestJ[i]].push_back(static_cast<int>(i));
        lowY  = std::min(lowY,  pts[i].y);
        highY = std::max(highY, pts[i].y);
        ++weightedCount;
    }

    if (weightedCount == 0)
    {
        spdlog::error("RagdollGenerator: mesh has no skin weights");
        return false;
    }

    const float height = std::max(highY - lowY, 1e-3f);
    const float total  = static_cast<float>(weightedCount);

    // --- Candidates: weighted, or above something weighted --------------------
    // Joints with neither (toe ends, head tops, attachment helpers) are dropped
    // outright. Helpers BETWEEN weighted bones stay in the chain but never get a
    // body - their local rides along at the death pose.
    std::vector<bool> weighted(n, false), candidate(n, false);
    for (u32 j = 0; j < n; ++j)
        weighted[j] = !verts[j].empty();

    for (size_t k = sk.order().size(); k-- > 0; )
    {
        const int j = sk.order()[k];
        if (weighted[j])
            candidate[j] = true;
        if (candidate[j] && sk.parent(j) >= 0)
            candidate[sk.parent(j)] = true;
    }

    std::vector<std::vector<int>> kids(n);
    for (u32 j = 0; j < n; ++j)
        if (candidate[j] && sk.parent(j) >= 0)
            kids[sk.parent(j)].push_back(static_cast<int>(j));

    // Each joint's own segment length, for the thresholds.
    std::vector<float> segLen(n, 0.0f);
    for (u32 j = 0; j < n; ++j)
    {
        if (!candidate[j])
            continue;

        if (!kids[j].empty())
        {
            PxVec3 c(0.0f);
            for (int k : kids[j])
                c += origin[k];
            segLen[j] = (c / static_cast<float>(kids[j].size()) - origin[j]).magnitude();
        }
        else
        {
            const int p = sk.parent(j);
            const PxVec3 fallback = (p >= 0) ? origin[j] - origin[p] : PxVec3(0.0f, 1.0f, 0.0f);
            segLen[j] = (leafEnd(pts, verts[j], origin[j], fallback) - origin[j]).magnitude();
        }
    }

    // --- Who gets a body ----------------------------------------------------------
    std::vector<int>  owner(n, -1);      // body joint this joint's vertices go to
    std::vector<bool> isBody(n, false);
    std::vector<int>  bodyEnd(n, -1);
    std::vector<std::vector<int>> chainOf(n);   // joints collapsed DOWN into each body
    auto shareOf = [&](int x) { return static_cast<float>(verts[x].size()) / total; };
    float minShare = opt.minShare;
    float minLen   = opt.minLength * height;
    int   bodyCount = 0;

    for (int attempt = 0; attempt < 12; ++attempt)
    {
        std::fill(owner.begin(), owner.end(), -1);
        std::fill(isBody.begin(), isBody.end(), false);
        std::fill(bodyEnd.begin(), bodyEnd.end(), -1);
        std::vector<bool> assigned(n, false);
        bodyCount = 0;
        for (auto& c : chainOf)
            c.clear();

        // A LEAF must clear a longer bar: its length runs to the far edge of
        // its own flesh, which flatters a toe into looking like a foot.
        auto need = [&](int x)
        {
            return kids[x].empty() ? minLen * opt.leafLengthFactor : minLen;
        };
        auto alone = [&](int x)
        {
            return weighted[x] && shareOf(x) >= minShare && segLen[x] >= need(x);
        };

        // Share of x plus everything below it too weak to be a body of its own.
        std::vector<float> weak(n, 0.0f);
        for (size_t k = sk.order().size(); k-- > 0; )
        {
            const int x = sk.order()[k];
            weak[x] += shareOf(x);
            const int p = sk.parent(x);
            if (p >= 0 && candidate[x] && !alone(x))
                weak[p] += weak[x];
        }

        for (int j : sk.order())
        {
            if (!candidate[j] || assigned[j])
                continue;

            int up = -1;
            for (int a = sk.parent(j); a >= 0; a = sk.parent(a))
                if (assigned[a] && owner[a] >= 0) { up = owner[a]; break; }

            // Helpers carry no flesh and are never bodies.
            if (!weighted[j])
            {
                owner[j] = up;
                assigned[j] = true;
                continue;
            }

            // Nothing above it: a root, exempt from the thresholds.
            if (up < 0)
            {
                owner[j] = j; assigned[j] = true;
                isBody[j] = true; bodyEnd[j] = j; chainOf[j].assign(1, j); ++bodyCount;
                continue;
            }

            // Chain collapse: too SHORT and a single child that would not be a
            // body on its own - absorb it and carry on. A spine of short
            // vertebrae becomes a few bodies; a centimetre-long neck does NOT
            // swallow the head below it (the head passes alone), so the neck
            // merges up and the head keeps its own joint. The same test stops
            // a clavicle from swallowing the upper arm.
            float share = shareOf(j);
            float len   = segLen[j];
            int   end   = j;
            std::vector<int> chain(1, j);

            while (len < need(end) && kids[end].size() == 1 &&
                   !assigned[kids[end][0]] && !alone(kids[end][0]))
            {
                end = kids[end][0];
                chain.push_back(end);
                share += shareOf(end);
                len   += segLen[end];
            }

            // Flesh that will end up in this body anyway: every branch off the
            // chain that is too weak to stand alone (toes off a foot, the rest
            // of a sparse tail). Without it a monster's thigh + calf + foot
            // fell just short of the share and the whole leg was welded to the
            // spine.
            float extra = 0.0f;
            for (int m : chain)
                for (int c : kids[m])
                    if (std::find(chain.begin(), chain.end(), c) == chain.end() && !alone(c))
                        extra += weak[c];

            if (share + extra >= minShare && len >= need(end))
            {
                for (int c : chain) { owner[c] = j; assigned[c] = true; }
                isBody[j] = true; bodyEnd[j] = end; chainOf[j] = chain; ++bodyCount;
            }
            else
            {
                // Too little flesh (a clavicle) or too short even collapsed (a
                // toe): merge UP. Only this joint - the rest of the would-be
                // chain is judged on its own.
                owner[j] = up;
                assigned[j] = true;
            }
        }

        if (bodyCount <= opt.maxBodies)
            break;

        minShare *= 1.3f;
        minLen   *= 1.3f;
    }

    // --- Body tree, and a single root -------------------------------------------
    std::vector<int> bodyParent(n, -1);
    std::vector<int> roots;
    for (int j : sk.order())
    {
        if (!isBody[j])
            continue;

        for (int a = sk.parent(j); a >= 0; a = sk.parent(a))
            if (owner[a] >= 0) { bodyParent[j] = owner[a]; break; }

        if (bodyParent[j] < 0)
            roots.push_back(j);
    }

    // Vertices per body, then per subtree, to choose the main root.
    std::vector<std::vector<int>> bodyVerts(n);
    for (u32 j = 0; j < n; ++j)
        if (owner[j] >= 0)
            bodyVerts[owner[j]].insert(bodyVerts[owner[j]].end(), verts[j].begin(), verts[j].end());

    std::vector<size_t> subtree(n, 0);
    for (size_t k = sk.order().size(); k-- > 0; )
    {
        const int j = sk.order()[k];
        if (!isBody[j])
            continue;
        subtree[j] += bodyVerts[j].size();
        if (bodyParent[j] >= 0)
            subtree[bodyParent[j]] += subtree[j];
    }

    int mainRoot = roots.empty() ? -1 : roots[0];
    for (int r : roots)
        if (subtree[r] > subtree[mainRoot])
            mainRoot = r;

    if (mainRoot < 0)
    {
        spdlog::error("RagdollGenerator: no bodies");
        return false;
    }

    // --- Shapes -----------------------------------------------------------------
    RagdollProfile profile;
    profile.generated = true;
    profile.path      = out.path;

    std::vector<BodyInfo> info;

    for (int j : sk.order())
    {
        if (!isBody[j])
            continue;

        const std::vector<int>& V = bodyVerts[j];
        const bool root = (j == mainRoot);
        const PxVec3 A  = origin[j];
        const int    e  = bodyEnd[j];

        // The segment ends at the centroid of the children that lead on to
        // other bodies; a body with none of those is a leaf and ends where its
        // own flesh does.
        std::vector<int> onward;
        for (int c : kids[e])
        {
            bool leads = false;
            for (int b = 0; b < static_cast<int>(n) && !leads; ++b)
                leads = isBody[b] && b != j && sk.isAncestor(c, b);
            if (leads)
                onward.push_back(c);
        }

        PxVec3 B;
        if (!onward.empty())
        {
            B = PxVec3(0.0f);
            for (int c : onward)
                B += origin[c];
            B /= static_cast<float>(onward.size());
        }
        else
        {
            const int p = sk.parent(j);
            B = leafEnd(pts, V, A, (p >= 0) ? A - origin[p] : PxVec3(0.0f, 1.0f, 0.0f));
        }

        const PxVec3 seg = B - A;
        const float  len = seg.magnitude();

        const float rMin = 0.01f * height;
        const float rMax = 0.25f * height;

        // Bone radius: the MEDIAN distance of the vertices along the middle of
        // the segment. Not a high percentile and not the ends: the ends are
        // joint regions shared with the neighbours, and clothing (a sleeve, a
        // robe skirt) drags any upper percentile out to the fabric.
        std::vector<float> dist;
        {
            const float lenSq = seg.magnitudeSquared();
            for (int i : V)
            {
                const float t = (lenSq > 1e-12f) ? (pts[i] - A).dot(seg) / lenSq : 0.5f;
                if (t >= 0.1f && t <= 0.9f)
                    dist.push_back(distanceToSegment(pts[i], A, B));
            }
            if (dist.size() < 10)
            {
                dist.clear();
                for (int i : V)
                    dist.push_back(distanceToSegment(pts[i], A, B));
            }
        }
        const float rBone = PxClamp(percentile(dist, 0.5f), rMin, rMax);

        RagdollBodySpec spec;
        spec.joint = sk.name(static_cast<u32>(j));
        spec.hasA  = true;
        spec.hasB  = true;
        spec.a     = irrv(A);
        spec.b     = irrv(B);

        if (j != mainRoot && bodyParent[j] < 0)
            spec.parent = sk.name(static_cast<u32>(mainRoot));

        BodyInfo bi;
        bi.joint = j;
        bi.end   = e;
        bi.share = static_cast<float>(V.size()) / total;

        if (root || len < opt.stubbyRatio * rBone)
        {
            // STUBBY: the bone is shorter than the flesh is thick - a pelvis, a
            // torso section. Fit a capsule to the CROSS-SECTION instead: every
            // vertex of this body, its parent and whatever continues along the
            // bone, that lies in the band between the bone's ends. A torso
            // bone's own dominant vertices are belly and back patches, not a
            // ring, and fitting those alone put the capsule front-to-back.
            //
            // The capsule lies across the character: mesh X, the lateral axis
            // by the art convention every asset here follows (Y up, facing Z),
            // made perpendicular to the bone. A bone that itself runs along X
            // falls back to the band's principal axis.
            const PxVec3 w = (len > 1e-3f) ? seg / len : PxVec3(0.0f, 1.0f, 0.0f);

            // Only joints ON THE BONE PATH: this body's own collapsed chain,
            // the parent body's joint and any child continuing along the bone.
            // Not branches merged into those (a monster's legs merged into its
            // spine made a neck section 3.7 units wide).
            std::vector<int> band;
            if (root || len <= 1e-3f)
            {
                // The root has no bone to band along; it is everything that
                // merged into it.
                band = V;
            }
            else
            {
                std::vector<int> path = chainOf[j];
                if (bodyParent[j] >= 0)
                    path.push_back(bodyParent[j]);
                for (int c = 0; c < static_cast<int>(n); ++c)
                {
                    if (!isBody[c] || bodyParent[c] != j)
                        continue;
                    const PxVec3 toChild = origin[c] - A;
                    if (toChild.magnitude() > 1e-4f && toChild.getNormalized().dot(w) > 0.7f)
                        path.push_back(c);
                }

                for (int pj : path)
                    for (int i : verts[pj])
                    {
                        const float t = (pts[i] - A).dot(w) / len;
                        if (t >= 0.0f && t <= 1.0f)
                            band.push_back(i);
                    }
            }
            if (band.size() < 10)
                band = V;

            PxVec3 u = PxVec3(1.0f, 0.0f, 0.0f) - w * w.x;
            if (u.magnitude() < 0.6f)
            {
                // Principal axis of the band, flattened onto the plane across
                // the bone.
                std::vector<PxVec3> flat;
                std::vector<int>    flatIdx;
                const PxVec3 c = centroid(pts, band);
                for (int i : band)
                {
                    PxVec3 d = pts[i] - c;
                    flat.push_back(d - w * d.dot(w));
                    flatIdx.push_back(static_cast<int>(flat.size()) - 1);
                }
                u = majorAxis(flat, flatIdx, PxVec3(0.0f));
                u = u - w * u.dot(w);
            }
            u.normalize();
            const PxVec3 v = w.cross(u);

            const PxVec3 base = (len > 1e-3f && !root) ? A + w * (0.5f * len) : centroid(pts, V);

            std::vector<float> pu, pv;
            for (int i : band)
            {
                pu.push_back((pts[i] - base).dot(u));
                pv.push_back((pts[i] - base).dot(v));
            }
            const float u0 = percentile(pu, 0.05f), u1 = percentile(pu, 0.95f);
            const float v0 = percentile(pv, 0.05f), v1 = percentile(pv, 0.95f);

            const float r = PxClamp(0.5f * (v1 - v0), rMin, rMax);

            spec.radius           = r;
            spec.halfHeight       = std::max(0.0f, 0.5f * (u1 - u0) - r);
            spec.hasAxis          = true;
            spec.axis             = irrv(u);
            spec.hasCapsuleCentre = true;
            spec.capsuleCentre    = irrv(base + u * (0.5f * (u0 + u1)) + v * (0.5f * (v0 + v1)));
            bi.stubby             = true;
        }
        else
        {
            // Bone-aligned. The parent end is pulled in a little so a fat limb
            // does not start out inside its neighbour; the joint anchor is the
            // joint itself regardless.
            spec.radius = rBone;
            spec.a      = irrv(A + seg * (opt.endShrink * rBone / len));
        }

        profile.bodies.push_back(spec);
        info.push_back(bi);
    }

    // --- Rest-pose overlaps between non-adjacent bodies --------------------------
    {
        const float rFloor = 0.01f * height;
        std::vector<int> parentJoint(profile.bodies.size(), -1);
        for (size_t i = 0; i < info.size(); ++i)
            parentJoint[i] = profile.bodies[i].parent.empty() ? bodyParent[info[i].joint] : mainRoot;

        int shrunk = 0;
        for (int pass = 0; pass < 6; ++pass)
        {
            bool changed = false;
            for (size_t x = 0; x < profile.bodies.size(); ++x)
            {
                for (size_t y = x + 1; y < profile.bodies.size(); ++y)
                {
                    if (parentJoint[x] == info[y].joint || parentJoint[y] == info[x].joint)
                        continue;   // adjacent links never collide

                    RagdollBodySpec& sx = profile.bodies[x];
                    RagdollBodySpec& sy = profile.bodies[y];

                    PxVec3 px0, px1, py0, py1;
                    capsuleCore(sx, px0, px1);
                    capsuleCore(sy, py0, py1);

                    const float d   = segmentDistance(px0, px1, py0, py1);
                    const float sum = sx.radius + sy.radius;
                    if (sum <= d * opt.overlapClearance)
                        continue;

                    const float f = std::max(d * opt.overlapClearance / sum, 0.1f);
                    sx.radius = std::max(sx.radius * f, rFloor);
                    sy.radius = std::max(sy.radius * f, rFloor);
                    changed = true;
                    ++shrunk;
                }
            }
            if (!changed)
                break;
        }

        if (shrunk > 0)
            rep += strFormat("  %d overlapping body pair(s) at rest had their radii reduced\n", shrunk);
    }

    // --- Joint limits, mined from the animation ---------------------------------
    // Build the rig once with placeholder limits: it owns the joint frames, and
    // mining in any other frame would describe a different joint.
    RagdollRig rig;
    if (!rig.build(profile, mesh))
    {
        spdlog::error("RagdollGenerator: the generated profile does not build a rig");
        return false;
    }

    const size_t nb = rig.bodies.size();

    std::vector<core::matrix4> restG;
    rig.skeleton.restGlobals(restG);

    std::vector<PxTransform> childInJoint(nb), jcRest(nb), parentInJoint(nb);
    for (size_t k = 0; k < nb; ++k)
    {
        PxTransform fb;
        rigidFromMatrix(restG[rig.bodies[k].joint], fb);
        childInJoint[k] = rig.bodies[k].offset * rig.bodies[k].childFrame;
        jcRest[k]       = fb * childInJoint[k];
    }
    for (size_t k = 0; k < nb; ++k)
    {
        const int p = rig.bodies[k].parentBody;
        if (p < 0)
            continue;
        PxTransform fp;
        rigidFromMatrix(restG[rig.bodies[p].joint], fp);
        parentInJoint[k] = fp.getInverse() * jcRest[k];
    }

    std::vector<std::vector<PxVec3>> dirs(nb);
    std::vector<std::vector<float>>  twists(nb);

    // The rest pose is a sample: whatever else the clips show, rest is inside.
    for (size_t k = 0; k < nb; ++k)
    {
        dirs[k].push_back(PxVec3(1.0f, 0.0f, 0.0f));
        twists[k].push_back(0.0f);
    }

    size_t samples = 0;
    {
        AnimSampler sampler;
        if (sampler.bind(mesh))
        {
            const float step = std::max((fps > 0.0f ? fps : 30.0f) / opt.sampleRate, 0.01f);

            AnimPose pose;
            std::vector<core::matrix4> SG;
            std::vector<PxTransform>   F(nb);
            std::vector<bool>          ok(nb);

            for (const RagdollClip& clip : clips)
            {
                if (clip.last < clip.first)
                    continue;

                for (float t = clip.first; t <= clip.last + 1e-3f; t += step)
                {
                    sampler.sample(t, clip.first, clip.last, false, pose);
                    rig.skeleton.composeGlobals(pose, SG);
                    ++samples;

                    for (size_t k = 0; k < nb; ++k)
                        ok[k] = rigidFromMatrix(SG[rig.bodies[k].joint], F[k]);

                    for (size_t k = 0; k < nb; ++k)
                    {
                        const int p = rig.bodies[k].parentBody;
                        if (p < 0 || !ok[k] || !ok[p])
                            continue;

                        const PxQuat jc  = (F[k] * childInJoint[k]).q;
                        const PxQuat jp0 = (F[p] * parentInJoint[k]).q;

                        PxQuat rel = (jp0.getConjugate() * jc).getNormalized();
                        if (rel.w < 0.0f)
                            rel = -rel;

                        // rel = swing * twist, twist about X - the decomposition
                        // PhysX's own swing/twist limits use.
                        const float tl = sqrtf(rel.x * rel.x + rel.w * rel.w);
                        const float tw = (tl > 1e-6f) ? 2.0f * atan2f(rel.x / tl, rel.w / tl) : PxPi;

                        dirs[k].push_back(rel.rotate(PxVec3(1.0f, 0.0f, 0.0f)));
                        twists[k].push_back(tw > PxPi ? tw - 2.0f * PxPi : tw);
                    }
                }
            }
        }
    }

    const float margin = opt.marginDeg * k_toRad;
    const float sMin   = opt.minSwingDeg * k_toRad;
    const float sMax   = opt.maxSwingDeg * k_toRad;
    const float tMax   = opt.maxTwistDeg * k_toRad;

    rep += strFormat("generated %zu bodies from %zu weighted vertices, height %.2f, %zu clip samples\n",
                     nb, weightedCount, height, samples);
    rep += "  body                          share  radius  halfH   mass   swingY swingZ centre  twist\n";

    for (size_t k = 0; k < nb; ++k)
    {
        const RagdollRigBody& rb = rig.bodies[k];

        RagdollBodySpec* spec = nullptr;
        size_t infoIndex = 0;
        for (size_t s = 0; s < profile.bodies.size(); ++s)
            if (profile.bodies[s].joint == rb.name) { spec = &profile.bodies[s]; infoIndex = s; }

        if (!spec)
            continue;

        const RoleCaps* role = roleOf(rb.name.c_str());
        std::string note;

        if (rb.parentBody >= 0)
        {
            RagdollJointSpec& lim = spec->limits;
            const std::vector<PxVec3>& D = dirs[k];
            const std::vector<float>&  T = twists[k];

            float maxDev = 0.0f;
            for (const PxVec3& d : D)
                maxDev = std::max(maxDev, acosf(PxClamp(d.x, -1.0f, 1.0f)));

            float tLo = 0.0f, tHi = 0.0f;
            for (float t : T) { tLo = std::min(tLo, t); tHi = std::max(tHi, t); }

            const float staticRad = opt.staticDeg * k_toRad;

            if (maxDev < staticRad && (tHi - tLo) < staticRad)
            {
                // Never moves in any clip. Nothing to mine - use the template.
                const float cone = role ? role->defaultCone : 30.0f;
                lim.swingY  = cone;
                lim.swingZ  = cone;
                lim.twistLo = role ? std::max(role->twistLo * 0.5f, -20.0f) : -20.0f;
                lim.twistHi = role ? std::min(role->twistHi * 0.5f,  20.0f) :  20.0f;
                lim.hasBend = false;
                note = role ? std::string("static, template ") + role->role : "static, default";
            }
            else
            {
                // Bend plane: the mean swing direction, or the axis of widest
                // spread if the swings average out (a ball joint).
                PxVec3 mean(0.0f);
                for (const PxVec3& d : D)
                    mean += PxVec3(0.0f, d.y, d.z);
                mean /= static_cast<float>(D.size());

                PxVec3 bend;
                if (mean.magnitude() > 0.05f)
                {
                    bend = mean.getNormalized();
                }
                else
                {
                    float yy = 0.0f, yz = 0.0f, zz = 0.0f;
                    for (const PxVec3& d : D) { yy += d.y * d.y; yz += d.y * d.z; zz += d.z * d.z; }
                    const float angle = 0.5f * atan2f(2.0f * yz, yy - zz);
                    bend = PxVec3(0.0f, cosf(angle), sinf(angle));
                    if (bend.magnitude() < 1e-3f)
                        bend = PxVec3(0.0f, 0.0f, 1.0f);
                    bend.normalize();
                }

                const PxVec3 zb = bend;
                const PxVec3 yb = zb.cross(PxVec3(1.0f, 0.0f, 0.0f));

                float aLo = 1e9f, aHi = -1e9f, bMax = 0.0f;
                for (const PxVec3& d : D)
                {
                    const float a = atan2f(d.dot(zb), d.x);
                    const float b = atan2f(d.dot(yb), d.x);
                    aLo  = std::min(aLo, a);
                    aHi  = std::max(aHi, a);
                    bMax = std::max(bMax, fabsf(b));
                }

                float lo = aLo - margin;
                float hi = aHi + margin;

                // A hinge may pass straight by only a few degrees. A symmetric
                // margin would otherwise let knees and elbows bend backwards.
                if (role && role->hyperext >= 0.0f)
                {
                    const float h = role->hyperext * k_toRad;
                    if (aHi >= -aLo) lo = std::max(lo, -h);
                    else             hi = std::min(hi,  h);
                }

                float half   = PxClamp(0.5f * (hi - lo), sMin, sMax);
                float centre = PxClamp(0.5f * (hi + lo), -150.0f * k_toRad, 150.0f * k_toRad);
                float swingZ = PxClamp(bMax + margin, sMin, sMax);

                tLo = PxClamp(tLo - margin, -tMax, tMax);
                tHi = PxClamp(tHi + margin, -tMax, tMax);

                bool capped = false;
                if (role)
                {
                    const float capY = role->maxSwingY * k_toRad;
                    const float capZ = role->maxSwingZ * k_toRad;
                    if (half > capY)   { half = capY; capped = true; }
                    if (swingZ > capZ) { swingZ = capZ; capped = true; }

                    const float cLo = role->twistLo * k_toRad;
                    const float cHi = role->twistHi * k_toRad;
                    if (tLo < cLo || tHi > cHi) capped = true;
                    tLo = std::max(tLo, cLo);
                    tHi = std::min(tHi, cHi);
                    if (tHi - tLo < 2.0f * k_toRad)
                    {
                        tLo = cLo * 0.5f;
                        tHi = cHi * 0.5f;
                    }
                }

                lim.swingY  = half * k_toDeg;
                lim.swingZ  = swingZ * k_toDeg;
                lim.twistLo = tLo * k_toDeg;
                lim.twistHi = tHi * k_toDeg;
                lim.hasBend = true;
                lim.bend    = irrv(jcRest[k].q.rotate(bend));
                lim.centre  = centre * k_toDeg;

                note = role ? std::string(role->role) + (capped ? ", capped" : "") : "";
            }
        }
        else
        {
            note = "root";
        }

        const BodyInfo& bi = info[infoIndex];
        const float hh = rig.bodies[k].halfHeight;

        rep += strFormat("  %-28s %5.1f%% %6.3f %6.3f %6.2f  %5.0f  %5.0f  %5.0f  %4.0f..%-4.0f %s%s\n",
                         rb.name.c_str(), bi.share * 100.0f, rb.radius, hh, rb.mass,
                         spec->limits.swingY, spec->limits.swingZ,
                         spec->limits.hasBend ? spec->limits.centre : 0.0f,
                         spec->limits.twistLo, spec->limits.twistHi,
                         bi.stubby ? "[stubby] " : "", note.c_str());
    }

    out = profile;

    if (report)
        *report = rep;

    return true;
}
