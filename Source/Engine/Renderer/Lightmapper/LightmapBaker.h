#pragma once

#include <vector>
#include <cstdint>
#include <string>

#include "irrlicht.h"

#include "Engine/Types.h"

struct SceneDescriptor;
namespace baketrace { struct Scene; }   // BakeTracer.h

// ---------------------------------------------------------------------------
// MeshLightmap
// Holds all lightmap data for a single static mesh entity.
// Populated in stages:
//   Phase 1 (unwrapMesh)            - buffers, width, height
//   Phase 3 (rasterize)             - texels coverage + world-space lookup
//   Phase 4 (bake)                  - pixels
//   Phase 5 (dilate/upload)         - dilated pixels + GPU texture
//   Phase 5 (applyLightmapUVsToNode)- new EVT_2TCOORDS mesh set on scene node
// ---------------------------------------------------------------------------
struct MeshLightmap
{
    uint32_t width  = 0;
    uint32_t height = 0;

    // One vertex in the xatlas-remapped mesh.
    // May be more than the input vertex count (seam splits).
    struct Vertex
    {
        // Object-space data — needed to rebuild the GPU mesh with UV2.
        irr::core::vector3df objPos;
        irr::core::vector3df objNormal;

        // World-space data — needed for shadow ray casting during bake.
        irr::core::vector3df worldPos;
        irr::core::vector3df worldNormal;

        irr::core::vector2df uv1;  // original diffuse UV
        irr::core::vector2df uv2;  // lightmap UV, normalised [0,1]
    };

    // One entry per source mesh buffer (one per material slot).
    struct BufferData
    {
        std::vector<Vertex>   vertices;
        std::vector<uint32_t> indices;
    };
    std::vector<BufferData> buffers;

    // One entry per lightmap texel, row-major [y * width + x].
    // Filled by rasterizeTexels().
    struct Texel
    {
        irr::core::vector3df worldPos;
        irr::core::vector3df worldNormal;
        bool covered = false;   // a triangle covers the texel centre
        bool filled  = false;   // holds a usable value (see LightmapBaker::dilate)
    };
    std::vector<Texel> texels;

    // Baked values, row-major [kChannels * (y * width + x)], all linear sums:
    //   0-2  light arriving (E), RGB
    //   3-5  world-space direction it comes from, weighted by its luminance
    //   6    ambient visibility: 1 = open, 0 = fully occluded
    // Alive only while its target is being baked.
    static const int   kChannels = 7;
    std::vector<float> pixels;

    // The finished RGBA8 texture, waiting for the main thread to upload it.
    std::vector<uint32_t> encoded;
    uint32_t encodedWidth  = 0;
    uint32_t encodedHeight = 0;

    float worldDensity = 1.0f;          // measured texels per metre
    float peak         = 0.0f;          // brightest baked value
    irr::core::matrix4 worldToObject;

    // GPU texture — null until uploadLightmap() is called.
    irr::video::ITexture* texture = nullptr;

    // `texture` as PNG file bytes, so saving a map does not re-encode lightmaps
    // that have not changed. Empty until the first save after a bake, or filled
    // from the pak on load (editor only). See LightmapBaker::getLightmapPng().
    // A bake replaces the whole MeshLightmap, which is what invalidates this.
    std::vector<uint8_t> png;
};

// ---------------------------------------------------------------------------
// LightmapBaker
// ---------------------------------------------------------------------------
class LightmapBaker
{
public:
    struct BakeSettings
    {
        // Atlas size. Its meaning depends on texelDensity:
        //   texelDensity >  0 - a CAP. The atlas is sized by density; if that
        //                       would exceed the cap, the density is lowered
        //                       until it fits.
        //   texelDensity == 0 - a TARGET the packer is obliged to FILL, which
        //                       is xatlas' own default behaviour.
        uint32_t resolution     = 256;
        // Lightmap texels per world unit (metre) - the real quality control.
        // This, not `resolution`, is what sets bake cost and shadow sharpness:
        // at 0 a 1 m crate and a whole building both get a `resolution`-sized
        // atlas, so the bake does ~100x the work the map needs. 0 is kept as
        // the default because PropManager's splat-map UV generation wants an
        // atlas of exactly `resolution`; the editor's bake always sets it.
        float    texelDensity   = 0.0f;
        uint32_t padding        = 2;     // chart padding in texels
        float    shadowBias     = 0.05f; // world-unit ray offset to avoid self-hits
        uint32_t dilationPasses = 2;     // outward-fill iterations for seam texels
        uint32_t blurRadius     = 0;     // Gaussian blur radius in texels applied to direct light; 1–3 smooths shadow edges
        uint32_t shadowSamples  = 24;    // rays per light inside a penumbra (4 decide whether it is one)

        // Indirect light: bounces, sky and ambient occlusion. 0 rays = off.
        uint32_t indirectRays    = 64;   // per sample; quality against noise
        uint32_t bounces         = 2;
        float    indirectDensity = 8.0f; // samples per metre, whatever the texel density
        float    aoRadius        = 2.5f; // metres within which geometry darkens the ambient
        float    bounceIntensity = 1.0f;
        float    skyIntensity    = 1.0f; // the skydome as a light source

        // The settings a map is stored with. What the toolbar button and a bare
        // `lm_bake` both use.
        static BakeSettings fromScene(const SceneDescriptor& scene);
    };

    // Compact light descriptor used during baking.
    struct BakeLight
    {
        irr::core::vector3df position;   // world-space
        irr::core::vector3df direction;  // spot: normalised forward, unused for point
        irr::video::SColorf  color;
        float                radius;
        float                cosOuter;   // spot cone, cosines of the half-angles
        float                cosInner;
        int                  type;       // mirrors LIGHT_TYPE: 0=point,1=spot,2=area
        float                sourceRadius; // point/spot: size of the lamp in metres, softens shadows
        float                sourceAngle;  // area: half-angle of the sun's disc in degrees
    };

    // True when a mesh's buffers are NOT placed by their own stored vertex
    // positions: either skin weights move them, or a joint drives
    // SSkinMeshBuffer::Transformation (glTF rigid node animation). Every path
    // in this file reads the vertex buffers straight, so such a mesh can be
    // neither baked nor used as an occluder - see meshIsAnimated() in
    // LightmapBaker.cpp for the full why.
    static bool meshIsAnimated(const irr::scene::IAnimatedMesh* mesh);

    // Phase 1: UV unwrap via xatlas.
    static bool unwrapMesh(
        irr::scene::IAnimatedMesh*  animMesh,
        const irr::core::matrix4&   worldTransform,
        const BakeSettings&         settings,
        MeshLightmap&               outLightmap);

    // Phase 3: Rasterize triangles into lightmap texels.
    static void rasterizeTexels(MeshLightmap& lightmap);

    // Phase 4: Direct light per texel, with soft shadows. The scene is only
    // read. Work is spread over the bake's thread pool.
    static void bake(
        MeshLightmap&           lightmap,
        const baketrace::Scene& scene,
        const BakeSettings&     settings,
        uint32_t                seed);

    // Phase 4b: Gaussian blur — smooths shadow edges in texel space.
    // Only blurs covered texels; seam and uncovered texels are untouched.
    static void blurLightmap(MeshLightmap& lightmap, uint32_t radius);

    // Phase 4c: Adds bounced light and sky light, and fills in the ambient
    // occlusion, from a sparse set of hemisphere samples.
    static void bakeIndirect(
        MeshLightmap&           lightmap,
        const baketrace::Scene& scene,
        const BakeSettings&     settings,
        uint32_t                seed);

    // Phase 5a: Dilation — fill chart-border texels to prevent seam gaps.
    static void dilate(MeshLightmap& lightmap, uint32_t passes);

    // Phase 5b: Pack light, direction and AO into the RGBA8 texture the shaders
    // read, and move the mesh's lightmap UVs onto it. `div` is how much coarser
    // the direction is stored: 1, 2 or 4.
    static void encode(MeshLightmap& lightmap, uint32_t div);

    // Phase 5c: Upload the encoded pixels to an ITexture.
    static irr::video::ITexture* uploadLightmap(
        irr::video::IVideoDriver* driver,
        MeshLightmap&             lightmap,
        const std::string&        name);

    // Phase 5d: Rebuild the scene node's mesh with S3DVertex2TCoords so that
    // UV2 (lightmap coords) reach the vertex shader via gl_MultiTexCoord1.
    // Also applies the lightmap texture to material slot 1.
    // Must be called after uploadLightmap().
    static void applyLightmapUVsToNode(
        const MeshLightmap&                  lightmap,
        irr::scene::IAnimatedMeshSceneNode*  node);

    // Full pipeline: bakes ET_STATIC mesh entities, non-static entities with
    // MeshComponent::receivesLightmap, receivesLightmap props and brush
    // chunks; CPU work runs on a background thread.
    // Call flushPendingUploads(driver) every frame from the main thread until
    // both isBaking() and hasPendingUploads() return false.
    static void bakeSceneAsync(const BakeSettings& settings = BakeSettings());
    static void flushPendingUploads(irr::video::IVideoDriver* driver);

    // Drops every lightmap in the scene (entities, props, brush chunks): GPU
    // textures freed, material slot 1 unbound. In memory only; the next save
    // writes the pak without them. Refused while a bake is running or its
    // uploads are pending, since those would put lightmaps straight back.
    static void clearAllLightmaps(irr::video::IVideoDriver* driver);

    static float getBakeProgress();   // 0..1 — fraction of entities CPU-baked
    static bool  isBaking();          // true while background thread is running
    static bool  hasPendingUploads(); // true while GPU uploads are still queued

    // ---------------------------------------------------------------------------
    // Serialization helpers — called by WorldManager during scene save/load.
    // ---------------------------------------------------------------------------

    // In-memory representation of all lightmap files for one baked entity.
    // pngBytes    — PNG-encoded lightmap texture (ready to add to a zip).
    // uvmeshBytes — binary UV2 mesh data (LMSV format, see LightmapBaker.cpp).
    struct LightmapFiles
    {
        entityid             id;
        std::vector<uint8_t> pngBytes;
        std::vector<uint8_t> uvmeshBytes;
    };

    // Collect lightmap data for every baked entity into memory buffers.
    // tempDir must be a writable directory; it is used briefly to encode PNGs
    // via Irrlicht's image writer — all temporary files are deleted on return.
    static std::vector<LightmapFiles> collectLightmapFiles(
        irr::video::IVideoDriver* driver,
        const std::string&        tempDir);

    // The lightmap's texture as PNG bytes: cached if possible, otherwise encoded
    // through the temporary file tmpPath (deleted on return) and cached. Empty
    // on failure. Main thread only.
    static const std::vector<uint8_t>& getLightmapPng(
        irr::video::IVideoDriver* driver,
        MeshLightmap&             lightmap,
        const std::string&        tmpPath);

    // Fill the PNG cache with the file a lightmap's texture was just loaded
    // from. Does nothing outside the editor, where maps are not saved.
    static void cacheLightmapPng(
        irr::io::IFileSystem* fs,
        MeshLightmap&         lightmap,
        const std::string&    pngName);

    // Read and apply baked lightmaps for every entity the bake accepts:
    // ET_STATIC mesh entities plus any with MeshComponent::receivesLightmap.
    // The zip must already be mounted on `fs` (addFileArchive) before calling;
    // it is NOT unmounted here — that is the caller's responsibility.
    static void loadLightmaps(
        irr::io::IFileSystem*     fs,
        irr::video::IVideoDriver* driver);

private:
    static bool barycentricCoords(
        const irr::core::vector2df& p,
        const irr::core::vector2df& a,
        const irr::core::vector2df& b,
        const irr::core::vector2df& c,
        float& u, float& v, float& w);
};
