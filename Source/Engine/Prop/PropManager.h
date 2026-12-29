#pragma once

#include <vector>
#include <string>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>

#include "irrlicht.h"

#include "Engine/World/Components/ScriptComponent.h"

#include "cereal/cereal.hpp"
#include "cereal/archives/xml.hpp"
#include "cereal/types/vector.hpp"
#include "cereal/types/string.hpp"

// Forward declarations
struct MeshLightmap;
struct SplatMap;
namespace physx { class PxRigidStatic; }

// ---------------------------------------------------------------------------
// PropBufferShader
// Overrides the default shader for a specific material buffer index.
// ---------------------------------------------------------------------------
struct PropBufferShader
{
    uint32_t    bufferIndex = 0;
    std::string shaderName;

    template<class Archive>
    void serialize(Archive& ar)
    {
        ar(CEREAL_NVP(bufferIndex), CEREAL_NVP(shaderName));
    }
};

// ---------------------------------------------------------------------------
// StaticProp
// A lightweight non-ECS decorative scene object with its own shader and
// optional lightmap participation.  No gameplay interaction.
// ---------------------------------------------------------------------------
struct StaticProp
{
    uint32_t    id     = 0;
    std::string mesh;                                   // content-relative path
    std::vector<std::string>     textures;              // per slot, same as MeshComponent
    std::string defaultShader    = "phong_perpixel";    // ShaderMaterialManager key
    std::vector<PropBufferShader> bufferShaderOverrides; // optional per-buffer overrides

    // Transform (world space)
    irr::core::vector3df position = { 0.f, 0.f, 0.f };
    irr::core::vector3df rotation = { 0.f, 0.f, 0.f };
    irr::core::vector3df scale    = { 1.f, 1.f, 1.f };

    // Lightmap control
    bool receivesLightmap = true;  // if true, this prop is baked by LightmapBaker
    bool castShadows      = true;  // contributes shadow geometry even if not baked

    // Collision
    bool hasCollision      = false; // if true, a PxRigidStatic is created for this prop
    bool useConvexCollision = false; // false = exact triangle mesh, true = convex hull

    // Vegetation
    bool  isVegetation  = false;   // disables backface culling on all material slots
    float cullDistance  = 0.0f;    // world-unit radius beyond which node is hidden; 0 = the global prop draw distance
    bool  inBatch       = false;   // runtime only: merged into a VegetationBatch (play mode)

    // Animation
    // Playback rate for the handful of props whose mesh carries an animation,
    // in frames per second. 0 means "use the rate stored in the mesh file"
    // (IAnimatedMesh::getAnimationSpeed), which is what every prop did before
    // this field existed - so an old .pak with no value keeps its old look.
    // Negative values play the clip backwards. Ignored by meshes with a single
    // frame, which is nearly all of them.
    float animationFPS = 0.0f;

    // PBR material
    float roughness = 0.0f;  // maps to Shininess on all material buffers
    float emissive  = 0.0f;  // maps to SpecularColor alpha [0-1] on all material buffers

    // Fresnel / glass params (active when defaultShader == "phong_perpixel_transparent" or legacy "crystal")
    // crystalGlow → MaterialTypeParams[2] (uFresnelStrength), crystalTransparency → DiffuseColor.alpha
    // crystalShimmer → MaterialTypeParams[3] (uFresnelPower)
    float crystalRefraction   = 0.02f; // legacy — no longer used
    float crystalTransparency = 0.5f;  // 0=fully see-through, 1=fully opaque
    float crystalGlow         = 0.6f;  // Fresnel rim brightness  → MaterialTypeParams[2]
    float crystalShimmer      = 4.0f;  // Fresnel power exponent  → MaterialTypeParams[3]
    float crystalColorR       = 1.0f;  // legacy — no longer used
    float crystalColorG       = 1.0f;
    float crystalColorB       = 1.0f;

    // Generic per-material shader params — applied to all material buffers before shader-specific overrides.
    // Slots 2 and 3 are overridden by the transparent shader block (crystalGlow / crystalShimmer).
    float materialTypeParams[8] = {};

    // Texture painting — serialized fields
    bool        isPaintable      = false;
    std::string splatMapPath;                    // content-relative path for save/load
    std::string detailTextures[4];               // paths for blend layers A-D
    float       detailTiling[4] = {8,8,8,8};    // UV tiling per layer

    // Scripting
    // Attached .asc files, in dispatch order. Props are not ECS entities, so
    // ScriptSystem drives these from PropManager's list rather than from a
    // ScriptComponent; the hooks are handed propHandleFromId(id) instead of an
    // entity id. See Types.h.
    std::vector<ScriptInstance> scripts;

    // Runtime — NOT serialized
    // Script-to-script blackboard, the prop's equivalent of ScriptComponent::vars.
    std::unordered_map<std::string, std::string> vars;
    // Set by the player's use raycast, consumed by ScriptSystem as onInteraction.
    bool                                   interact      = false;

    MeshLightmap*                          lightmap      = nullptr;
    SplatMap*                              splatMap      = nullptr;
    irr::scene::IAnimatedMesh*             trimesh       = nullptr;
    irr::scene::IAnimatedMeshSceneNode*    node          = nullptr;
    physx::PxRigidStatic*                  physicsActor  = nullptr;

    template<class Archive>
    void save(Archive& ar) const
    {
        ar(CEREAL_NVP(id),
           CEREAL_NVP(mesh),
           CEREAL_NVP(textures),
           CEREAL_NVP(defaultShader),
           CEREAL_NVP(bufferShaderOverrides),
           CEREAL_NVP(position.X), CEREAL_NVP(position.Y), CEREAL_NVP(position.Z),
           CEREAL_NVP(rotation.X), CEREAL_NVP(rotation.Y), CEREAL_NVP(rotation.Z),
           CEREAL_NVP(scale.X),    CEREAL_NVP(scale.Y),    CEREAL_NVP(scale.Z),
           CEREAL_NVP(receivesLightmap),
           CEREAL_NVP(castShadows),
           CEREAL_NVP(hasCollision),
           CEREAL_NVP(useConvexCollision),
           CEREAL_NVP(isVegetation),
           CEREAL_NVP(cullDistance),
           CEREAL_NVP(isPaintable),
           CEREAL_NVP(splatMapPath),
           CEREAL_NVP(detailTextures[0]), CEREAL_NVP(detailTextures[1]),
           CEREAL_NVP(detailTextures[2]), CEREAL_NVP(detailTextures[3]),
           CEREAL_NVP(detailTiling[0]),   CEREAL_NVP(detailTiling[1]),
           CEREAL_NVP(detailTiling[2]),   CEREAL_NVP(detailTiling[3]),
           CEREAL_NVP(roughness),
           CEREAL_NVP(emissive),
           CEREAL_NVP(crystalRefraction),
           CEREAL_NVP(crystalTransparency),
           CEREAL_NVP(crystalGlow),
           CEREAL_NVP(crystalShimmer),
           CEREAL_NVP(crystalColorR),
           CEREAL_NVP(crystalColorG),
           CEREAL_NVP(crystalColorB),
           cereal::make_nvp("mtp0", materialTypeParams[0]),
           cereal::make_nvp("mtp1", materialTypeParams[1]),
           cereal::make_nvp("mtp2", materialTypeParams[2]),
           cereal::make_nvp("mtp3", materialTypeParams[3]),
           cereal::make_nvp("mtp4", materialTypeParams[4]),
           cereal::make_nvp("mtp5", materialTypeParams[5]),
           cereal::make_nvp("mtp6", materialTypeParams[6]),
           cereal::make_nvp("mtp7", materialTypeParams[7]),
           CEREAL_NVP(scripts),
           CEREAL_NVP(animationFPS));
    }

    template<class Archive>
    void load(Archive& ar)
    {
        ar(CEREAL_NVP(id),
           CEREAL_NVP(mesh),
           CEREAL_NVP(textures),
           CEREAL_NVP(defaultShader),
           CEREAL_NVP(bufferShaderOverrides),
           CEREAL_NVP(position.X), CEREAL_NVP(position.Y), CEREAL_NVP(position.Z),
           CEREAL_NVP(rotation.X), CEREAL_NVP(rotation.Y), CEREAL_NVP(rotation.Z),
           CEREAL_NVP(scale.X),    CEREAL_NVP(scale.Y),    CEREAL_NVP(scale.Z),
           CEREAL_NVP(receivesLightmap),
           CEREAL_NVP(castShadows),
           CEREAL_NVP(hasCollision),
           CEREAL_NVP(useConvexCollision),
           CEREAL_NVP(isVegetation),
           CEREAL_NVP(cullDistance),
           CEREAL_NVP(isPaintable),
           CEREAL_NVP(splatMapPath),
           CEREAL_NVP(detailTextures[0]), CEREAL_NVP(detailTextures[1]),
           CEREAL_NVP(detailTextures[2]), CEREAL_NVP(detailTextures[3]),
           CEREAL_NVP(detailTiling[0]),   CEREAL_NVP(detailTiling[1]),
           CEREAL_NVP(detailTiling[2]),   CEREAL_NVP(detailTiling[3]));
        try { ar(CEREAL_NVP(roughness), CEREAL_NVP(emissive)); }
        catch (cereal::Exception&) {}
        try { ar(CEREAL_NVP(crystalRefraction), CEREAL_NVP(crystalTransparency)); }
        catch (cereal::Exception&) {}
        try { ar(CEREAL_NVP(crystalGlow), CEREAL_NVP(crystalShimmer)); }
        catch (cereal::Exception&) {}
        try { ar(CEREAL_NVP(crystalColorR), CEREAL_NVP(crystalColorG), CEREAL_NVP(crystalColorB)); }
        catch (cereal::Exception&) {}
        try { ar(cereal::make_nvp("mtp0", materialTypeParams[0]),
                 cereal::make_nvp("mtp1", materialTypeParams[1]),
                 cereal::make_nvp("mtp2", materialTypeParams[2]),
                 cereal::make_nvp("mtp3", materialTypeParams[3]),
                 cereal::make_nvp("mtp4", materialTypeParams[4]),
                 cereal::make_nvp("mtp5", materialTypeParams[5]),
                 cereal::make_nvp("mtp6", materialTypeParams[6]),
                 cereal::make_nvp("mtp7", materialTypeParams[7])); }
        catch (cereal::Exception&) {}
        // Scripts were added later; a file without them leaves the list empty.
        try { ar(CEREAL_NVP(scripts)); }
        catch (cereal::Exception&) {}
        // Animation rate was added later still; absent means "mesh default".
        try { ar(CEREAL_NVP(animationFPS)); }
        catch (cereal::Exception&) {}
    }
};

// ---------------------------------------------------------------------------
// VegetationBatch
// A single merged scene node covering all vegetation instances that share a
// mesh path.  Owned by PropManager; exists only while batched mode is active.
// ---------------------------------------------------------------------------
struct VegetationBatch
{
    std::string                  meshPath;
    irr::scene::IMeshSceneNode*  node = nullptr;
    // Props are grouped by (mesh, castShadows), so one batch never mixes
    // casting and non-casting props.
    bool                         castShadows = true;
    // Largest member cullDistance; 0 when any member is never culled.
    float                        cullDistance = 0.0f;
};

// ---------------------------------------------------------------------------
// PropManager
// Singleton that owns all static props in the current scene.
// Manages scene nodes directly — no ECS involvement.
// ---------------------------------------------------------------------------
class PropManager
{
public:
    PropManager();
    ~PropManager();

	static void destroy() {
		delete s_Instance;
		s_Instance = nullptr;
	}

    static PropManager* Get() { return s_Instance; }

    // -----------------------------------------------------------------------
    // Lifecycle
    // -----------------------------------------------------------------------

    // Create a scene node for the prop, assign shaders, and add to list.
    // Returns the prop's id, or UINT32_MAX on failure.
    uint32_t addProp(StaticProp prop);

    // Destroy the scene node and remove from list.
    void removeProp(uint32_t id);

    // Destroy all props and their scene nodes.  Called alongside killAllEntities.
    void clearAll();

    // Per-frame: distance culling, from each prop's own cullDistance or else the
    // global prop draw distance.
    void update();

    // -----------------------------------------------------------------------
    // Access
    // -----------------------------------------------------------------------
    StaticProp*                       getProp(uint32_t id);
    const std::vector<StaticProp>&    getAllProps() const { return m_props; }
    // Mutable access, for the systems that tick prop state (ScriptSystem).
    std::vector<StaticProp>&          props() { return m_props; }
    const std::vector<VegetationBatch>& getVegetationBatches() const { return m_vegetationBatches; }

    // Adds every scene node (prop or vegetation batch) whose castShadows is
    // off. The real-time shadow pass skips these.
    void collectNonShadowCasters(std::unordered_set<irr::scene::ISceneNode*>& out) const;

    // Sync scene node position/rotation/scale from the prop's stored data.
    // Call after editing transform in the editor.
    void applyTransform(uint32_t id);

    // Re-assign shader materials on the scene node from the prop's data.
    // Call after editing shader fields in the editor.
    void applyShaders(uint32_t id);

    // Push animationFPS onto the scene node. 0 restores the mesh file's own
    // rate. Call after editing the rate in the editor.
    void applyAnimation(uint32_t id);

    // Rebuild (or destroy) the PhysX actor from the prop's current collision settings.
    // Call after toggling hasCollision or useConvexCollision in the editor.
    void applyCollision(uint32_t id);

    // Return the prop whose scene node matches the given pointer, or nullptr.
    // Used by SceneInteractionManager for click-selection.
    StaticProp* getPropFromNode(irr::scene::ISceneNode* node);

    // -----------------------------------------------------------------------
    // Scripting
    // -----------------------------------------------------------------------

    // Resolve a prop script handle (see Types.h) back to its prop. Returns
    // nullptr for an entity id or an id no prop owns.
    StaticProp* getPropFromHandle(unsigned int handle);

    // Compile every attached instance that has no module yet. Called after
    // addProp and after deserialize; the editor calls it when a script is added
    // or its file is swapped.
    void compileScripts(uint32_t id);

    // destroy() + discard every instance on the prop. Called before the prop is
    // erased. Takes the id, not a reference: a destroy() hook can add or remove
    // props, which reallocates the list a reference would point into.
    void teardownScripts(uint32_t id);

    // True if any prop has at least one attached script. ScriptSystem skips its
    // prop pass entirely when this is false.
    bool hasAnyScripts() const;

    // Flag this prop for an onInteraction dispatch next ScriptSystem::update.
    // Returns false if the node is not a prop or the prop has no onInteraction.
    bool requestInteract(irr::scene::ISceneNode* node);

    // True if the node belongs to a prop that defines onInteraction — the HUD
    // uses it to show the "Interact" prompt.
    bool isInteractableNode(irr::scene::ISceneNode* node);

    // -----------------------------------------------------------------------
    // Vegetation batching
    // -----------------------------------------------------------------------

    // Merge all vegetation props that share a mesh path into single scene
    // nodes and hide the individual nodes.  Call when entering play mode.
    void setVegetationBatched(bool batched);

    bool isVegetationBatched() const { return m_batchedMode; }

    // -----------------------------------------------------------------------
    // Texture painting
    // -----------------------------------------------------------------------

    // Enable splat-map texture painting on a prop.
    // Generates UV1 (via LightmapBaker::unwrapMesh) if the mesh lacks it,
    // creates a blank splat map, and switches the prop to the terrain_blend shader.
    // splatResolution should be a power of two (256, 512, 1024).
    void enablePainting(uint32_t id, int splatResolution = 512);

    // Write all dirty splat maps to their savePath on disk.
    void saveSplatMaps();

    // Load splat maps from disk for all paintable props after scene load.
    void loadSplatMaps();

    // -----------------------------------------------------------------------
    // Lightmap integration
    // -----------------------------------------------------------------------

    // Entry used by LightmapBaker — a prop pointer plus its cached world transform.
    struct BakeTarget
    {
        StaticProp*         prop;
        irr::core::matrix4  worldTransform;
    };

    // Return all props that have receivesLightmap == true.
    std::vector<BakeTarget> getBakeTargets();

    // In-memory representation of one prop's baked lightmap files.
    struct PropLightmapFiles
    {
        uint32_t             propId;
        std::vector<uint8_t> pngBytes;
        std::vector<uint8_t> uvmeshBytes;
    };

    // Encode baked lightmaps for all props to PNG + uvmesh byte buffers.
    // tempDir must be writable; temporary PNG files are deleted on return.
    std::vector<PropLightmapFiles> collectPropLightmapFiles(
        irr::video::IVideoDriver* driver,
        const std::string&        tempDir);

    // Read and apply prop lightmaps from the currently mounted ZIP archive.
    void loadPropLightmaps(
        irr::io::IFileSystem*     fs,
        irr::video::IVideoDriver* driver);

    // -----------------------------------------------------------------------
    // Serialization  (called by WorldManager during import/export)
    // -----------------------------------------------------------------------
    void serialize(cereal::XMLOutputArchive& ar);
    void deserialize(cereal::XMLInputArchive& ar);

private:
    static PropManager* s_Instance;

    std::vector<StaticProp>        m_props;
    uint32_t                       m_nextId = 0;

    std::vector<VegetationBatch>   m_vegetationBatches;
    bool                           m_batchedMode = false;

    void rebuildVegetationBatches();

    // Spawn an IAnimatedMeshSceneNode for an already-configured prop.
    void spawnNode(StaticProp& prop);

    // Apply all shader assignments from prop data to the live scene node.
    void applyNodeShaders(StaticProp& prop);

    // Push animationFPS (or the mesh's own rate) onto the live scene node.
    void applyNodeAnimation(StaticProp& prop);
};
