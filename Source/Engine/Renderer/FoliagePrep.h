#pragma once

// Load-time preparation for meshes drawn with the foliage / grass shaders.
//
// Leaf cards modelled as single quads point in every direction, so lighting
// them with their own normals gives each card its own N.L: a patchwork of lit
// and black cards. The fix every foliage pipeline uses (SpeedTree, the Unreal /
// Unity foliage workflows) is to replace leaf normals with ones pointing out
// of the canopy as a whole. This does that at load:
//
//  - classifyTexture(): a buffer is a LEAF buffer when its diffuse texture's
//    alpha is a real cut-out. That is the reliable signal across importers:
//    GltfImport drops alphaMode:BLEND, and bark / rock textures are RGB.
//  - prepareMesh(): on leaf buffers, overwrites normals with the gradient of
//    an ellipsoid fitted around all of the mesh's leaf vertices, and writes a
//    canopy AO term into vertex colour ALPHA (foliage.vert reads gl_Color.a).
//
// Both are computed from positions only, so prepareMesh() is idempotent: the
// mesh is shared through Irrlicht's mesh cache and every prop using it calls
// this again. Batched vegetation copies vertices from the same mesh, so it
// inherits the result as long as this runs first (it does: at spawn).
//
// The mesh is modified IN PLACE, so any other node drawing the same mesh with
// a different shader also sees the canopy normals.

#include <cstdint>
#include <vector>

namespace irr
{
    namespace video { class ITexture; }
    namespace scene { class IMesh; class ISceneNode; }
}

namespace FoliagePrep
{
    // Copies a texture's alpha channel to the CPU, point-sampled down so
    // neither side exceeds maxDim. Row 0 is the TOP of the image, matching
    // Irrlicht's UV convention (v = 0 at the top). Returns false when the
    // texture has no readable alpha format. Needs the GL context (main thread).
    // Shared with the lightmap baker's alpha-tested occluders.
    bool readAlpha(irr::video::ITexture* texture, uint32_t maxDim,
                   std::vector<uint8_t>& alpha, uint32_t& width, uint32_t& height);

    // Reads the texture's alpha (from the CPU copy Irrlicht keeps, or a GPU
    // read-back) and caches the verdict by texture name. Needs the GL context:
    // call at load time, never from inside a draw.
    bool classifyTexture(irr::video::ITexture* texture);

    // Lookup only: safe from a shader callback. A texture never classified
    // reads as "not a leaf", i.e. it shades like phong_perpixel.
    bool isLeafTexture(const irr::video::ITexture* texture);

    // True when any of the node's materials uses the foliage or grass shader.
    bool usesFoliageShader(irr::scene::ISceneNode* node);

    // Bakes canopy normals + canopy AO into the leaf buffers of `mesh`.
    // `node` supplies the per-buffer materials (it may override textures);
    // pass nullptr to use the mesh buffers' own materials. Skinned meshes with
    // weights are skipped: skinning would overwrite the normals every frame.
    void prepareMesh(irr::scene::IMesh* mesh, irr::scene::ISceneNode* node);
}
