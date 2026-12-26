#pragma once

#include <vector>

#include "anax/Component.hpp"

#include "irrlicht.h"

#include "cereal/cereal.hpp"
#include "cereal/types/vector.hpp"
#include "cereal/types/string.hpp"

class AnimationCallback;

// Forward-declare so MeshComponent can hold a pointer without pulling in the
// full LightmapBaker header (and xatlas) everywhere MeshComponent is used.
struct MeshLightmap;

enum TRIANGLE_PICKING_FLAG
{
	TPF_NOT_PICKABLE = 0,
	TPF_PICKABLE = 1
};

struct sAnimationData
{
	bool loop;
	std::string name;
	irr::core::vector2di frames;

    sAnimationData() : loop(false) {}
    sAnimationData(std::string name, unsigned int start, unsigned int end, bool loop = false)
    {
        this->loop = loop;
        this->name = name;
        frames = irr::core::vector2di(start, end);
    }
};

// One mesh buffer drawn with a different shader than the rest of the node.
//
// A character is the case this exists for: the paladin is thirty buffers, of
// which one is skin, four are hair and one is the eyes, and each of those wants
// a BRDF the other twenty-four must not get. setMaterialType() is node-wide, so
// without this there is no way to say it.
//
// Two ways to name the buffer, because neither is right on its own:
//   * `match` — a substring of the buffer's DIFFUSE TEXTURE name. Survives a
//     re-export of the source mesh, which reorders buffers. glTF embedded
//     images are named "<file>_embedded_<imageIndex>", external ones keep their
//     path, so both are matchable. Checked first when non-empty.
//   * `bufferIndex` — positional fallback, same as the props' override list.
//     Fragile across a re-export; the apply pass logs what it resolved so a
//     silent mismatch is at least visible.
struct MeshBufferShader
{
    irr::u32    bufferIndex = 0;
    std::string match;
    std::string shaderName;

    // Uploaded as MaterialTypeParams[0..3] on the matched buffer(s) AFTER the
    // node-wide params, so an override can tune its own shader without
    // disturbing the rest of the mesh. Meaning is per shader — see the header
    // comment of skin.frag / hair.frag. All-zero means "shader defaults".
    float params[4] = {};

    template <class Archive>
    void serialize(Archive& archive)
    {
        archive(CEREAL_NVP(bufferIndex), CEREAL_NVP(match), CEREAL_NVP(shaderName),
                cereal::make_nvp("p0", params[0]), cereal::make_nvp("p1", params[1]),
                cereal::make_nvp("p2", params[2]), cereal::make_nvp("p3", params[3]));
    }
};

struct MeshComponent : anax::Component
{
	std::string mesh;

	bool
		isPrimitive,
		isVisible,
		isAnimated,
		receiveShadows,
		castShadows,
		transparent,
		disableZDraw,
		isPreview,

		recalculateNormals,
		texturePointFilter,
		isViewmodel,
		navCookable;

	irr::s32 fps;

	irr::u32 currentFrame;
	std::vector<sAnimationData> animationList;
    sAnimationData lastPlayedAnimation;

    // Look up a clip by name; null if the mesh has no such animation.
    // Linear scan is the right call here: animationList holds a handful of
    // entries in one contiguous block, so a hash map's hashing + indirection
    // would cost more than the string compares it saves.
    // NOTE: the result points into animationList — don't hold it across an
    // edit to the list.
    const sAnimationData* findAnimation(const std::string& name) const
    {
        for (const auto& a : animationList)
            if (a.name == name)
                return &a;

        return nullptr;
    }

	std::shared_ptr<AnimationCallback> animation_call_back;

	std::vector<std::string> textures;

    // PBR texture maps — bound to their fixed slots at load time.
    // Leave empty to fall back to uniform-based roughness/metallic (fully backward compatible).
    std::string texNormal;
    std::string texRoughness;
    std::string texMetallic;
    std::string texEmission;

    irr::scene::IAnimatedMesh* trimesh;
	irr::scene::IAnimatedMeshSceneNode* node;

	irr::scene::ITriangleSelector* selector;

    irr::video::E_MATERIAL_TYPE renderMaterial;
    std::string shaderName; // shader key for ShaderMaterialManager; empty = "phong_perpixel"

    // Per-buffer shader assignment, applied after shaderName so it wins.
    // Empty on every asset that does not need it, which is nearly all of them.
    std::vector<MeshBufferShader> bufferShaderOverrides;

    // Lightmap data — populated by LightmapBaker after a bake pass.
    // Null until the entity has been baked.
    MeshLightmap* lightmap = nullptr;

    // Opts a NON-static entity into lightmap baking. ET_STATIC entities are
    // baked unconditionally and ignore this flag entirely; it exists for the
    // entities that must stay ET_DYNAMIC because GameplaySystem::update()
    // skips ET_STATIC outright (no interaction, damage, death, logic, marker
    // or trigger-zone handling), yet never actually move — a bolted-down
    // breakable crate, a switch housing, a sign panel.
    //
    // Baked light is frozen where the bake found it: if such an entity DOES
    // move at runtime its baked shadows travel with it, which looks wrong but
    // breaks nothing (the lightmap rides in UV2 on the node's own rebuilt mesh
    // plus material slot 1). Skinned and rigid-animated meshes are rejected
    // regardless, by LightmapBaker::meshIsAnimated().
    //
    // Paired with castShadows, it also makes the entity a bake OCCLUDER —
    // without that a lightmapped door is lit on both faces and throws nothing
    // onto the floor.
    bool receivesLightmap = false;

    // Per-material shader params uploaded as MaterialTypeParams[0..7] on node creation.
    float materialTypeParams[8] = {};

    // Per-material opacity multiplier (uAlpha in phong_perpixel.frag), applied via
    // the material's DiffuseColor alpha. 1.0 = fully opaque (default, matches the
    // previous hardcoded behavior). Only visible on transparent material types —
    // used to fade skybox cloud layers and other alpha-blended geometry.
    float opacity = 1.0f;

    // Runtime-only: tracks whether this node is currently registered with the
    // RenderManager 3D-skybox pass. Kept in sync each frame by RenderSystem
    // against the presence of a SkyboxComponent. Not serialized.
    bool registeredSky = false;

	template <class Archive>
	void serialize(Archive& archive)
	{
		archive(
			CEREAL_NVP(mesh), CEREAL_NVP(textures), CEREAL_NVP(isVisible), CEREAL_NVP(isAnimated),
			CEREAL_NVP(receiveShadows), CEREAL_NVP(castShadows), CEREAL_NVP(transparent), CEREAL_NVP(disableZDraw), CEREAL_NVP(recalculateNormals), CEREAL_NVP(texturePointFilter),
			CEREAL_NVP(renderMaterial), CEREAL_NVP(isViewmodel),
			CEREAL_NVP(navCookable));
        try { archive(CEREAL_NVP(shaderName)); } catch (cereal::Exception&) {}
        try { archive(cereal::make_nvp("mtp0", materialTypeParams[0]),
                      cereal::make_nvp("mtp1", materialTypeParams[1]),
                      cereal::make_nvp("mtp2", materialTypeParams[2]),
                      cereal::make_nvp("mtp3", materialTypeParams[3]),
                      cereal::make_nvp("mtp4", materialTypeParams[4]),
                      cereal::make_nvp("mtp5", materialTypeParams[5]),
                      cereal::make_nvp("mtp6", materialTypeParams[6]),
                      cereal::make_nvp("mtp7", materialTypeParams[7])); }
        catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(texNormal));    } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(texRoughness)); } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(texMetallic));  } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(texEmission));  } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(opacity));      } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(bufferShaderOverrides)); } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(receivesLightmap)); } catch (cereal::Exception&) {}
	}

	MeshComponent() :
		isPrimitive(false), isVisible(true), isAnimated(false), receiveShadows(false), castShadows(false),
		transparent(false), disableZDraw(false), isPreview(false), recalculateNormals(false), texturePointFilter(false), isViewmodel(false), navCookable(false),
        fps(60), currentFrame(0), trimesh(nullptr), node(nullptr), selector(nullptr), 
        renderMaterial(irr::video::EMT_SOLID) {}
};
