#include "Engine/Renderer/FoliagePrep.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <spdlog/spdlog.h>

#include "Engine/Renderer/RenderManager.h"

using namespace irr;
using namespace core;
using namespace scene;
using namespace video;

namespace
{
    // A texture counts as a cut-out when at least this share of the sampled
    // texels is below 50% alpha. Bark and rock textures arrive as RGB, which
    // Irrlicht promotes to ARGB with alpha 255, so they score exactly 0.
    constexpr float kCutoutFraction = 0.02f;

    // Leaf clouds shorter than this (mesh units) are ground cover: grass,
    // ferns, small plants. Their normals fan upward from below the base like
    // the ground they sit on, instead of out from a canopy centre.
    constexpr float kGroundCoverHeight = 1.5f;

    // Verdict per texture NAME, so a texture is only ever read back once.
    std::unordered_map<std::string, bool> s_verdictByName;

    // Render-time lookup: leaf texture pointer -> its name. The name is kept
    // so a pointer Irrlicht has since freed and reused for an unrelated
    // texture is not mistaken for a leaf.
    std::unordered_map<const ITexture*, io::path> s_leafByPointer;

    // Meshes already reported, so 1400 props sharing a mesh log once.
    std::unordered_set<const IMesh*> s_logged;

    std::string textureKey(const ITexture* texture)
    {
        return core::stringc(texture->getName().getPath()).c_str();
    }

    // Share of sampled texels below 50% alpha, from a 256-texel sampling.
    float cutoutShare(ITexture* texture)
    {
        std::vector<uint8_t> alpha;
        uint32_t w = 0, h = 0;
        if (!FoliagePrep::readAlpha(texture, 256, alpha, w, h) || alpha.empty())
            return 0.0f;

        size_t below = 0;
        for (uint8_t a : alpha)
            below += (a < 128) ? 1 : 0;
        return static_cast<float>(below) / static_cast<float>(alpha.size());
    }

    // The ellipsoid the canopy normals are taken from.
    struct Canopy
    {
        vector3df center;      // normal origin (sunk below the base for ground cover)
        vector3df radii;       // ellipsoid half-extents
        vector3df mid;         // box centre — AO measures depth from here
        vector3df halfExtent;  // box half-extents
        float     minY = 0.0f;
        float     height = 1.0f;
        bool      groundCover = false;
    };

    S3DVertex& vertexAt(IMeshBuffer* buffer, u32 pitch, u32 i)
    {
        return *reinterpret_cast<S3DVertex*>(static_cast<u8*>(buffer->getVertices()) + static_cast<size_t>(i) * pitch);
    }
}

bool FoliagePrep::readAlpha(ITexture* texture, uint32_t maxDim,
                            std::vector<uint8_t>& alpha, uint32_t& outWidth, uint32_t& outHeight)
{
    alpha.clear();
    outWidth = outHeight = 0;
    if (!texture || maxDim == 0)
        return false;

    // Irrlicht keeps a CPU copy of every texture (COpenGLTexture KeepImage), so
    // this is normally a plain memory read; without one it reads back from the
    // GPU. The locked image is getSize() in the texture's own colour format.
    void* data = texture->lock(ETLM_READ_ONLY, 0);
    if (!data)
        return false;

    const ECOLOR_FORMAT format = texture->getColorFormat();
    const u32 pitch  = texture->getPitch();
    const u32 width  = texture->getSize().Width;
    const u32 height = texture->getSize().Height;

    u32 bytesPerPixel = 0;
    if (format == ECF_A8R8G8B8)      bytesPerPixel = 4;
    else if (format == ECF_A1R5G5B5) bytesPerPixel = 2;

    const bool ok = bytesPerPixel && pitch && width && height;
    if (ok)
    {
        const u32 usableWidth = std::min(width, pitch / bytesPerPixel);
        const u32 stepX = std::max(1u, (usableWidth + maxDim - 1) / maxDim);
        const u32 stepY = std::max(1u, (height + maxDim - 1) / maxDim);
        outWidth  = (usableWidth + stepX - 1) / stepX;
        outHeight = (height + stepY - 1) / stepY;
        alpha.resize(static_cast<size_t>(outWidth) * outHeight);

        const u8* bytes = static_cast<const u8*>(data);
        size_t o = 0;
        for (u32 y = 0; y < height; y += stepY)
        {
            const u8* row = bytes + static_cast<size_t>(y) * pitch;
            for (u32 x = 0; x < usableWidth; x += stepX)
            {
                if (bytesPerPixel == 4)
                    alpha[o++] = static_cast<uint8_t>(reinterpret_cast<const u32*>(row)[x] >> 24);
                else
                    alpha[o++] = (reinterpret_cast<const u16*>(row)[x] & 0x8000u) ? 255 : 0;
            }
        }
    }

    texture->unlock();
    return ok;
}

bool FoliagePrep::classifyTexture(ITexture* texture)
{
    if (!texture)
        return false;

    const std::string key = textureKey(texture);
    auto it = s_verdictByName.find(key);
    if (it == s_verdictByName.end())
    {
        const float share = cutoutShare(texture);
        const bool  leaf  = share >= kCutoutFraction;
        it = s_verdictByName.emplace(key, leaf).first;
        spdlog::info("FoliagePrep: '{}' {} ({:.1f}% of texels cut out)",
            key, leaf ? "is a LEAF texture" : "is opaque", share * 100.0f);
    }

    if (it->second)
        s_leafByPointer[texture] = texture->getName().getPath();
    else
        s_leafByPointer.erase(texture);
    return it->second;
}

bool FoliagePrep::isLeafTexture(const ITexture* texture)
{
    if (!texture)
        return false;
    auto it = s_leafByPointer.find(texture);
    return it != s_leafByPointer.end() && it->second == texture->getName().getPath();
}

bool FoliagePrep::usesFoliageShader(ISceneNode* node)
{
    if (!node)
        return false;
    const E_MATERIAL_TYPE foliage = ShaderMaterialManager::get("foliage");
    const E_MATERIAL_TYPE grass   = ShaderMaterialManager::get("grass");
    for (u32 i = 0; i < node->getMaterialCount(); ++i)
    {
        const E_MATERIAL_TYPE t = node->getMaterial(i).MaterialType;
        // EMT_SOLID is what the manager returns for an unknown name.
        if ((foliage != EMT_SOLID && t == foliage) || (grass != EMT_SOLID && t == grass))
            return true;
    }
    return false;
}

void FoliagePrep::prepareMesh(IMesh* mesh, ISceneNode* node)
{
    if (!mesh)
        return;

    if (auto* skinned = dynamic_cast<ISkinnedMesh*>(mesh))
    {
        const auto& joints = skinned->getAllJoints();
        for (u32 j = 0; j < joints.size(); ++j)
            if (joints[j]->Weights.size() > 0)
            {
                if (s_logged.insert(mesh).second)
                    spdlog::warn("FoliagePrep: skipping a skinned mesh - skinning would "
                                 "overwrite the canopy normals every frame");
                return;
            }
    }

    const u32 bufferCount = mesh->getMeshBufferCount();
    std::vector<bool> leaf(bufferCount, false);

    // Pass 1: which buffers are leaves, and the box around all leaf vertices.
    aabbox3df box;
    bool any = false;
    for (u32 b = 0; b < bufferCount; ++b)
    {
        IMeshBuffer* buffer = mesh->getMeshBuffer(b);
        if (!buffer || buffer->getVertexCount() == 0)
            continue;

        const SMaterial& material = (node && b < node->getMaterialCount())
            ? node->getMaterial(b) : buffer->getMaterial();
        leaf[b] = classifyTexture(material.getTexture(0));
        if (!leaf[b])
            continue;

        for (u32 i = 0; i < buffer->getVertexCount(); ++i)
        {
            if (!any) { box.reset(buffer->getPosition(i)); any = true; }
            else      box.addInternalPoint(buffer->getPosition(i));
        }
    }
    if (!any)
        return;

    Canopy c;
    c.mid        = box.getCenter();
    c.halfExtent = box.getExtent() * 0.5f;
    c.minY       = box.MinEdge.Y;
    c.height     = std::max(box.MaxEdge.Y - box.MinEdge.Y, 1e-3f);
    c.groundCover = c.height < kGroundCoverHeight;

    // Keep the ellipsoid from collapsing on a flat leaf cloud.
    const float maxHalf = std::max(c.halfExtent.X, std::max(c.halfExtent.Y, c.halfExtent.Z));
    c.halfExtent.X = std::max(c.halfExtent.X, maxHalf * 0.1f);
    c.halfExtent.Y = std::max(c.halfExtent.Y, maxHalf * 0.1f);
    c.halfExtent.Z = std::max(c.halfExtent.Z, maxHalf * 0.1f);

    if (c.groundCover)
    {
        // Origin one clump-height below the base: normals fan out and UP.
        c.center = vector3df(c.mid.X, c.minY - c.height, c.mid.Z);
        c.radii  = vector3df(c.halfExtent.X, c.height, c.halfExtent.Z);
    }
    else
    {
        c.center = c.mid;
        c.radii  = c.halfExtent;
    }

    // Pass 2: canopy normals + AO on the leaf buffers.
    u32 written = 0;
    for (u32 b = 0; b < bufferCount; ++b)
    {
        if (!leaf[b])
            continue;
        IMeshBuffer* buffer = mesh->getMeshBuffer(b);
        const u32 pitch = getVertexPitchFromType(buffer->getVertexType());

        for (u32 i = 0; i < buffer->getVertexCount(); ++i)
        {
            S3DVertex& v = vertexAt(buffer, pitch, i);
            const vector3df& p = v.Pos;

            // Gradient of the ellipsoid ((p-c)/r)^2 — its surface normal.
            const vector3df d = p - c.center;
            vector3df n(d.X / (c.radii.X * c.radii.X),
                        d.Y / (c.radii.Y * c.radii.Y),
                        d.Z / (c.radii.Z * c.radii.Z));
            if (n.getLengthSQ() < 1e-12f)
                n.set(0.0f, 1.0f, 0.0f);   // the exact centre: point up
            n.normalize();
            v.Normal = n;

            // AO: depth into the leaf cloud (0 at the centre, 1 at the shell)
            // and height (the bottom of a tree or clump sees less sky).
            const float heightFrac = core::clamp((p.Y - c.minY) / c.height, 0.0f, 1.0f);
            float ao;
            if (c.groundCover)
                ao = 0.45f + 0.55f * heightFrac;
            else
            {
                const vector3df q((p.X - c.mid.X) / c.halfExtent.X,
                                  (p.Y - c.mid.Y) / c.halfExtent.Y,
                                  (p.Z - c.mid.Z) / c.halfExtent.Z);
                const float depth = core::clamp((q.getLength() - 0.15f) / 0.85f, 0.0f, 1.0f);
                const float shell = depth * depth * (3.0f - 2.0f * depth);   // smoothstep
                ao = (0.35f + 0.65f * shell) * (0.7f + 0.3f * heightFrac);
            }
            v.Color.setAlpha(static_cast<u32>(core::clamp(ao, 0.0f, 1.0f) * 255.0f + 0.5f));
        }

        buffer->setDirty(EBT_VERTEX);
        ++written;
    }

    if (s_logged.insert(mesh).second)
        spdlog::info("FoliagePrep: canopy normals + AO baked into {} of {} buffer(s) "
                     "({}; leaf box {:.2f} x {:.2f} x {:.2f})",
            written, bufferCount, c.groundCover ? "ground cover" : "canopy",
            c.halfExtent.X * 2.0f, c.height, c.halfExtent.Z * 2.0f);
}
