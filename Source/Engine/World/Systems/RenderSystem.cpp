#include "RenderSystem.h"

#include "Engine/Engine.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/FoliagePrep.h"
#include "Engine/Resource/FilePaths.h"
#include "Game/Components/ItemComponent.h"
#include "Game/Components/WaterComponent.h"
#include "Game/Components/TriggerZoneComponent.h"

#include "Editor/SceneInteractionManager.h"
#include "Editor/EditorState.h"

#include <unordered_map>
#include <vector>

#define DEBUG_MESH_LIGHT_SPHERE_SCALE 0.75f;

using namespace anax;
using namespace irr;
using namespace core;
using namespace scene;
using namespace video;

namespace
{
	// Pristine, as-loaded vertex normals for every mesh that has been put through
	// recalculateNormals.
	//
	// The recalculation rewrites the mesh in place, and the mesh cache hands the
	// SAME IMesh to every entity naming that file, so the edit is both shared and
	// permanent. Holding the originals here is what lets the editor checkbox be a
	// real toggle instead of a one-way door.
	using NormalBackup = std::vector<std::vector<vector3df>>;

	std::unordered_map<std::string, NormalBackup>& originalNormalCache()
	{
		static std::unordered_map<std::string, NormalBackup> cache;
		return cache;
	}

	// Key the backup on the path the MESH CACHE registered, not on the string in
	// the component. They usually agree, but the primitives are aliases:
	// "_primitive_cube" and "content/mesh/primitive/cube.obj" resolve to one
	// cached IMesh, and keying on the component string would file two backups for
	// the one set of buffers. Sharing is a property of the mesh, so the key has to
	// be one too.
	std::string meshCacheKey(const IMesh* mesh)
	{
		auto* meshCache = RenderManager::Get()->sceneManager()->getMeshCache();

		return std::string(meshCache->getMeshName(mesh).getPath().c_str());
	}
}

// Rebuilds or restores a loaded mesh's vertex normals and flags the buffers
// dirty, so the change lands on the current frame. The work itself is Irrlicht's
// CMeshManipulator operating on the in-memory IMesh — it is importer-agnostic and
// has nothing to do with whichever backend produced the mesh.
void RenderSystem::applyRecalculateNormals(MeshComponent& meshComponent, bool recalculate,
                                           bool propagateToSharedMeshes)
{
	if (!meshComponent.node || meshComponent.mesh.empty())
		return;

	IAnimatedMesh* mesh = meshComponent.node->getMesh();
	if (!mesh)
		return;

	// The mesh cache hands ONE IMesh to every entity naming the same file, so the
	// normals below are shared - but the flag describing them is stored per entity.
	// Mirror it onto the siblings, or ten crates out of one .glb end up showing
	// nine unticked boxes over geometry that is plainly recalculated. Pointer
	// identity is the sharing relation itself, so primitive aliases and anything
	// the cache de-duplicates in future are covered without a second rule.
	//
	// Off during scene load: setMeshComponentData calls this once per entity, and
	// the entities that would be written to do not all exist yet.
	if (propagateToSharedMeshes)
	{
		for (const auto& other : WorldManager::Get()->world()->getEntities())
		{
			if (!other.isValid() || !other.hasComponent<MeshComponent>())
				continue;

			auto& otherMesh = other.getComponent<MeshComponent>();
			if (&otherMesh != &meshComponent && otherMesh.node && otherMesh.node->getMesh() == mesh)
				otherMesh.recalculateNormals = recalculate;
		}
	}

	const u32 bufferCount = mesh->getMeshBufferCount();
	const std::string key = meshCacheKey(mesh);

	auto& cache = originalNormalCache();
	auto entry = cache.find(key);

	if (recalculate)
	{
		// Snapshot once, before this mesh is touched for the first time.
		if (entry == cache.end())
		{
			NormalBackup backup(bufferCount);
			for (u32 b = 0; b < bufferCount; ++b)
			{
				auto* buf = mesh->getMeshBuffer(b);
				const u32 vtxcnt = buf->getVertexCount();
				backup[b].resize(vtxcnt);
				for (u32 v = 0; v < vtxcnt; ++v)
					backup[b][v] = buf->getNormal(v);
			}
			cache.emplace(key, std::move(backup));
		}

		RenderManager::Get()->manipulator()->recalculateNormals(mesh, true);
	}
	else
	{
		// Never recalculated, so the mesh still holds its authored normals.
		if (entry == cache.end())
			return;

		const NormalBackup& backup = entry->second;
		if (backup.size() != bufferCount)
		{
			// A different mesh now lives under this path; the snapshot no longer
			// describes it, so drop it rather than write garbage into the buffers.
			cache.erase(entry);
			return;
		}

		for (u32 b = 0; b < bufferCount; ++b)
		{
			auto* buf = mesh->getMeshBuffer(b);
			const u32 count = core::min_(buf->getVertexCount(), static_cast<u32>(backup[b].size()));
			for (u32 v = 0; v < count; ++v)
				buf->getNormal(v) = backup[b][v];
		}
	}

	// Once setHardwareMappingHint(EHM_STATIC) has run the vertices live in a VBO,
	// and a CPU-side edit stays invisible until the buffer is flagged dirty.
	// Without this the change would only appear after a mesh reload — which is
	// precisely the wait this function exists to remove.
	for (u32 b = 0; b < bufferCount; ++b)
		mesh->getMeshBuffer(b)->setDirty(EBT_VERTEX);

	// A weighted skinned mesh rebuilds every vertex normal from a per-weight cache
	// of the BIND-POSE normal on each skinning pass, so an edit to the mesh buffers
	// is wiped on the next animated frame. That cache (SWeight::StaticNormal) is
	// private to CSkinnedMesh and only ever filled once, so it cannot be refreshed
	// from here — say so instead of leaving the checkbox silently doing nothing.
	if (recalculate && mesh->getMeshType() == EAMT_SKINNED)
	{
		auto& joints = static_cast<ISkinnedMesh*>(mesh)->getAllJoints();

		bool weighted = false;
		for (u32 j = 0; j < joints.size() && !weighted; ++j)
			weighted = joints[j]->Weights.size() > 0;

		if (weighted)
			spdlog::warn("RenderSystem::applyRecalculateNormals: \"{}\" is a skinned mesh - "
			             "the recalculated normals will be overwritten by the next skinning pass.",
			             meshComponent.mesh);
	}
}

// Full shader assignment for a mesh node: the node-wide shader first, then the
// per-buffer overrides on top. Idempotent, so the editor can call it after every
// edit — which is what makes REMOVING an override restore the default shader
// rather than leaving the buffer on whatever it was last given.
void RenderSystem::applyMeshShaders(MeshComponent& meshComponent)
{
	if (!meshComponent.node)
		return;

	// Resolve shader: named shader takes priority; fall back to renderMaterial for old saves.
	const std::string& sn = meshComponent.shaderName;
	auto resolvedMat = sn.empty()
	    ? ShaderMaterialManager::get("phong_perpixel")
	    : ShaderMaterialManager::get(sn);
	if (resolvedMat != EMT_SOLID)
	{
		// setMaterialType() is node-wide, but alpha-testing is a PER-BUFFER
		// property: a character has one hair buffer among thirty opaque ones.
		// GltfImport already set the masked type on exactly the buffers whose
		// glTF material was alphaMode:MASK, so preserve those and overwrite the
		// rest. Only the default shader defers this way — an explicit
		// shaderName (water, foliage, ...) is an instruction and still wins.
		// Gate on the RESOLVED type, not on sn being empty: several .ent files
		// spell "phong_perpixel" out explicitly, and those must behave exactly
		// like the default rather than losing their cut-outs.
		auto maskedMat = ShaderMaterialManager::get("phong_perpixel_masked");
		const bool keepMasked = maskedMat != EMT_SOLID &&
		                        resolvedMat == ShaderMaterialManager::get("phong_perpixel");

		if (!keepMasked)
			meshComponent.node->setMaterialType(resolvedMat);
		else
		{
			u32 kept = 0;
			for (u32 i = 0; i < meshComponent.node->getMaterialCount(); ++i)
				if (meshComponent.node->getMaterial(i).MaterialType != maskedMat)
					meshComponent.node->getMaterial(i).MaterialType = resolvedMat;
				else
					++kept;
			if (kept)
				spdlog::info("RenderSystem: '{}' keeps {} of {} buffer(s) alpha-tested",
					meshComponent.mesh, kept, meshComponent.node->getMaterialCount());
		}
	}

	// Node-wide params, re-applied here so a removed override's tuning does not
	// survive on the buffer it was attached to.
	for (u32 i = 0; i < meshComponent.node->getMaterialCount(); ++i)
		for (u32 p = 0; p < 8; ++p)
			meshComponent.node->getMaterial(i).MaterialTypeParams[p] = meshComponent.materialTypeParams[p];

	applyBufferShaderOverrides(meshComponent);

	// Canopy normals + canopy AO on leaf buffers (see FoliagePrep.h). The
	// animated mesh itself, never getMesh(frame): that re-poses a skinned mesh.
	if (meshComponent.node->getMesh() && FoliagePrep::usesFoliageShader(meshComponent.node))
		FoliagePrep::prepareMesh(meshComponent.node->getMesh(), meshComponent.node);
}

// Per-buffer shader assignment — see MeshBufferShader in MeshComponent.h.
void RenderSystem::applyBufferShaderOverrides(MeshComponent& meshComponent)
{
    if (!meshComponent.node || meshComponent.bufferShaderOverrides.empty())
        return;

    const u32 bufferCount = meshComponent.node->getMaterialCount();

    for (const auto& ovr : meshComponent.bufferShaderOverrides)
    {
        if (ovr.shaderName.empty())
            continue;

        const E_MATERIAL_TYPE mat = ShaderMaterialManager::get(ovr.shaderName);
        if (mat == EMT_SOLID)
        {
            // EMT_SOLID is what the manager returns for a name it does not know,
            // so a typo would silently leave the buffer on the default shader.
            spdlog::warn("RenderSystem: '{}' buffer override names unknown shader '{}'",
                meshComponent.mesh, ovr.shaderName);
            continue;
        }

        u32 applied = 0;
        for (u32 b = 0; b < bufferCount; ++b)
        {
            auto& material = meshComponent.node->getMaterial(b);

            if (!ovr.match.empty())
            {
                // Name match against the diffuse texture — survives a re-export
                // of the source mesh, which renumbers buffers.
                const ITexture* tex = material.getTexture(SLOT_DIFFUSE);
                if (!tex)
                    continue;
                if (core::stringc(tex->getName().getPath()).find(ovr.match.c_str()) < 0)
                    continue;
            }
            else if (b != ovr.bufferIndex)
                continue;

            material.MaterialType = mat;
            for (u32 p = 0; p < 4; ++p)
                material.MaterialTypeParams[p] = ovr.params[p];
            ++applied;
        }

        if (applied == 0)
            spdlog::warn("RenderSystem: '{}' buffer override '{}' matched NO buffer "
                         "(match='{}', index={}, node has {})",
                meshComponent.mesh, ovr.shaderName, ovr.match, ovr.bufferIndex, bufferCount);
        else
            spdlog::info("RenderSystem: '{}' -> shader '{}' on {} buffer(s)",
                meshComponent.mesh, ovr.shaderName, applied);
    }
}

void RenderSystem::setMeshComponentData(Entity& entity)
{
    auto& meshComponent = entity.getComponent<MeshComponent>();

    if (meshComponent.node) {
        if (meshComponent.isViewmodel)
            RenderManager::Get()->unregisterViewmodelNode(meshComponent.node);
        // This function removes the old node and immediately builds a new one, so
        // the surface-material cache must not keep a recyclable address.
        RenderManager::forgetNodeTriangleCache(meshComponent.node);
        meshComponent.node->remove();
    }
    if (meshComponent.selector) {
        meshComponent.selector->drop();
    }

	bool no_mesh = false;

    if (meshComponent.mesh == "_primitive_cube") {
        meshComponent.isPrimitive = true;
        meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/cube.obj");
    }
    else if (meshComponent.mesh == "_primitive_sphere") {
        meshComponent.isPrimitive = true;
        meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/sphere.obj");
    }
	else if (meshComponent.mesh == "_primitive_cylinder") {
		meshComponent.isPrimitive = true;
		meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/cylinder.obj");
	}
    else if (meshComponent.mesh == "_primitive_double_tetrahedron") {
        meshComponent.isPrimitive = true;
        meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/double_tetrahedron.obj");
    }
    // TODO: Check if a valid file path was specified 
    else if (!meshComponent.mesh.empty()) {

		// Extension-routed load (fbx -> Assimp, glb/gltf -> fastgltf, else Irrlicht)
		meshComponent.trimesh = RenderManager::Get()->loadMesh(meshComponent.mesh);

		if (!meshComponent.trimesh)
			goto error_no_mesh;
    }
    else
    {
	error_no_mesh:

		spdlog::error("Failed to load mesh \'{0}\' for entity \'{1}\'", meshComponent.mesh, entity.getComponent<DescriptorComponent>().name);

		meshComponent.mesh = "_invalid_mesh";
		meshComponent.isPrimitive = true;

		// Load a debug mesh instead
		meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/double_tetrahedron.obj");

		no_mesh = true;
    }

	if (meshComponent.trimesh)
	{
		meshComponent.node = RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(meshComponent.trimesh, nullptr, entity.getComponent<DescriptorComponent>().id);
	}
	else
	{
		Utility::Warning("Unable to load default mesh \'double_tetrahedron\' in RenderSystem::setMeshComponentData, file missing or corrupted. WARNING: meshComponent.trimesh and meshComponent.node are nullptr!");

		return;
	}

	if (no_mesh)
	{
		auto* t = RenderManager::Get()->driver()->getTexture("content/texture/color/magenta.png");
		meshComponent.node->setMaterialTexture(0, t);
	}

	if (meshComponent.recalculateNormals)
	{
		applyRecalculateNormals(meshComponent, true);
	}

	// Upload geometry to GPU buffers (VBOs). Without a mapping hint Irrlicht falls
	// back to client-side vertex arrays and re-uploads every vertex on every draw.
	// Skinned/animated meshes are skipped — they are CPU-deformed each frame.
	if (!meshComponent.isAnimated &&
		meshComponent.trimesh->getMeshType() != irr::scene::EAMT_SKINNED)
	{
		meshComponent.trimesh->setHardwareMappingHint(irr::scene::EHM_STATIC);
	}

	//RenderManager::Get()->driver()->addOcclusionQuery(meshComponent.node, meshComponent.trimesh);
	
    if (!meshComponent.textures.empty())
	{
		auto iter = 0U;
		for (auto t : meshComponent.textures)
		{
			meshComponent.node->setMaterialTexture(iter++, RenderManager::Get()->driver()->getTexture(t.c_str()));
		}
    }

    // PBR texture maps — fixed slots, independent of the textures[] vector.
    // Normal maps used to be uploaded with ETCF_CREATE_MIP_MAPS off, on the
    // theory that the derivative-based TBN went ill-conditioned at low mip
    // levels. That was a misdiagnosis of the determinant guard in
    // phong_perpixel.frag: the guarded quantity is a UV-space pixel AREA, so it
    // collapses as the camera CLOSES IN, not at distance. The guard is gone, so
    // normal maps are mipmapped like every other map — which is what keeps
    // minified detail from aliasing into specular shimmer.
    {
        auto* drv = RenderManager::Get()->driver();
        auto loadPBR = [&](const std::string& path, int slot)
        {
            if (path.empty()) return;
            if (auto* t = drv->getTexture(path.c_str()))
                meshComponent.node->setMaterialTexture(slot, t);
        };
        loadPBR(meshComponent.texNormal,    SLOT_NORMAL);
        loadPBR(meshComponent.texRoughness, SLOT_ROUGHNESS);
        loadPBR(meshComponent.texMetallic,  SLOT_METALLIC);
        loadPBR(meshComponent.texEmission,  SLOT_EMISSION);
    }

    meshComponent.node->setID(entity.getComponent<DescriptorComponent>().id);

    auto transform = entity.getComponent<TransformComponent>();


    if (entity.getComponent<DescriptorComponent>().isDebug && Engine::Get()->isGameMode()) {
        meshComponent.node->setIsDebugObject(true);
    }

    meshComponent.node->setParent(transform.node);

    meshComponent.node->setMaterialFlag(EMF_ANTI_ALIASING, true);

    // Gouraud shading is irrelevant when a GLSL shader is active — the shader
    // handles all lighting. Disable it to avoid confusion.
    meshComponent.node->setMaterialFlag(EMF_GOURAUD_SHADING, false);

    // Per-pixel shader handles lighting; keep the Irrlicht lighting flag on so
    // that light data flows through the pipeline to our GLSL uniforms.
    meshComponent.node->setMaterialFlag(EMF_LIGHTING, true);

    meshComponent.node->setMaterialFlag(EMF_NORMALIZE_NORMALS, true);

	if (meshComponent.texturePointFilter || RenderManager::Get()->getConfiguration().pointFilterOverride)
	{
		meshComponent.node->setMaterialFlag(EMF_BILINEAR_FILTER, false);
		meshComponent.node->setMaterialFlag(EMF_TRILINEAR_FILTER, false);
		meshComponent.node->setMaterialFlag(EMF_ANISOTROPIC_FILTER, true);
	}
	else
	{
		meshComponent.node->setMaterialFlag(EMF_BILINEAR_FILTER, false);
		meshComponent.node->setMaterialFlag(EMF_TRILINEAR_FILTER, true);
		meshComponent.node->setMaterialFlag(EMF_ANISOTROPIC_FILTER, true);
	}

    meshComponent.node->setMaterialFlag(EMF_ZBUFFER, !meshComponent.disableZDraw);

	if (meshComponent.transparent)
	{
		meshComponent.node->setMaterialFlag(EMF_ZWRITE_ENABLE, true);
		meshComponent.node->setMaterialFlag(EMF_BLEND_OPERATION, true);
	}

	/*
		// Painted metal (gun, vehicles)
		node->getMaterial(i).Shininess = 96.f;          // roughness ≈ 0.13
		node->getMaterial(i).SpecularColor.setAlpha(220); // nearly full metal

		// Stone/concrete (walls)
		node->getMaterial(i).Shininess = 0.f;           // roughness = 1.0
		node->getMaterial(i).SpecularColor.setAlpha(0);   // dielectric, no metal

		// Plastic (crates, props)
		node->getMaterial(i).Shininess = 48.f;          // roughness ≈ 0.39
		node->getMaterial(i).SpecularColor.setAlpha(0);   // dielectric
	*/

	// Opacity feeds uAlpha in phong_perpixel.frag via the DiffuseColor alpha.
	// Default 1.0 -> 255, which matches the previous hardcoded behavior.
	const u32 diffuseAlpha = static_cast<u32>(
		irr::core::clamp(meshComponent.opacity, 0.0f, 1.0f) * 255.0f);

	for (auto i = 0; i < meshComponent.node->getMaterialCount(); i++)
	{
		meshComponent.node->getMaterial(i).Shininess = 0.f;
		meshComponent.node->getMaterial(i).SpecularColor.setAlpha(0);
		meshComponent.node->getMaterial(i).DiffuseColor.setAlpha(diffuseAlpha);
        for (u32 p = 0; p < 8; ++p)
            meshComponent.node->getMaterial(i).MaterialTypeParams[p] = meshComponent.materialTypeParams[p];
	}

	// Shader assignment: node-wide first, then the per-buffer overrides. Runs
	// after the params loop above, because an override carries its own
	// MaterialTypeParams[0..3] and this loop would otherwise stomp them.
	applyMeshShaders(meshComponent);

	// Apply water shader if entity has water component
	if (entity.hasComponent<WaterComponent>())
	{
		auto& waterComp = entity.getComponent<WaterComponent>();
		auto* driver    = RenderManager::Get()->driver();

		auto waterMat = ShaderMaterialManager::get("water");
		if (waterMat != EMT_SOLID)
			meshComponent.node->setMaterialType(waterMat);

		// Water DEPTH-WRITES, unlike everything else in the transparent pass.
		// It is opaque (the refraction is the see-through, not the blend), and a
		// water brush is a closed BOX: with back-face culling off and no depth
		// write, its top face and its bottom/side faces all pass the depth test
		// over the same pixels and the last one drawn wins, which seams the
		// surface in half at a grazing angle. drawTransparentPass() has a
		// matching exemption from its blanket ZWriteEnable = false.
		meshComponent.node->setMaterialFlag(EMF_ZWRITE_ENABLE, true);
		meshComponent.node->setMaterialFlag(EMF_LIGHTING, false);
		// Render back faces so the surface is still visible from underwater.
		meshComponent.node->setMaterialFlag(EMF_BACK_FACE_CULLING, false);

		// $normalmap → slot 0. Taken from the WaterComponent rather than
		// meshComponent.textures so water entities authored before the shader
		// rewrite — which carry a scrolling DIFFUSE texture in slot 0 — pick up
		// the tiling wave normal map instead of feeding colour to a normal
		// sampler. Slot 1 is no longer used by water at all.
		irr::video::ITexture* waveNormal = nullptr;
		if (!waterComp.normalMap.empty())
		{
			waveNormal = driver->getTexture(waterComp.normalMap.c_str());
			if (!waveNormal)
				spdlog::warn("Water: normal map '{}' not found - using procedural waves",
					waterComp.normalMap);
		}
		meshComponent.node->setMaterialTexture(0, waveNormal);
		meshComponent.node->setMaterialTexture(1, nullptr);

		applyWaterMaterial(meshComponent.node, waterComp);
	}
	else if (meshComponent.transparent)
	{
		//meshComponent.renderMaterial = EMT_TRANSPARENT_ALPHA_CHANNEL;
		meshComponent.node->setMaterialType(meshComponent.renderMaterial);
		meshComponent.node->setMaterialFlag(EMF_ZWRITE_ENABLE, true);

		meshComponent.node->setMaterialFlag(EMF_BLEND_OPERATION, true);
	}

    /* --- DEBUG DRAWING --- */
    //meshComponent.node->setDebugDataVisible(EDS_NORMALS | EDS_BBOX_ALL);

    meshComponent.node->updateAbsolutePosition();

    if (meshComponent.isAnimated) {
        meshComponent.node->setAnimationSpeed(static_cast<irr::f32>(meshComponent.fps));
        meshComponent.node->setLoopMode(false);
        meshComponent.node->setFrameLoop(0, 0);

        meshComponent.animation_call_back = std::make_shared<AnimationCallback>();
        meshComponent.node->setAnimationEndCallback(meshComponent.animation_call_back.get());
    }

    //if (meshComponent.trimesh && meshComponent.trimesh->getMeshType() == irr::scene::EAMT_SKINNED)
    //{
    //    // IrrAssimp (GLB/GLTF/FBX) produces ISkinnedMesh. Irrlicht's finalize() sets
    //    // Buffer->Transformation = Scale(100) (from aiProcess_GlobalScale on the root
    //    // node), which makes updateBoundingBox() produce a 100x-inflated bounding box.
    //    // Both the AABB pre-filter and the animated-node triangle selector are broken
    //    // as a result. Use the static IMesh* overload instead: it reads the raw
    //    // bind-pose vertex positions (correct 100x engine-unit coordinates) directly
    //    // from the buffer and is immune to skinning/bounding-box corruption.
    //    meshComponent.selector = RenderManager::Get()->sceneManager()->createTriangleSelector(
    //        static_cast<irr::scene::IMesh*>(meshComponent.trimesh),
    //        meshComponent.node);
    //}
    //else 
	// Items are aimed at by their bounding box: the use key and the aim prompt
	// both ray-test this selector, and against the real triangles a key's 6 mm
	// shaft or the hole in its bow is a miss.
	if (meshComponent.isAnimated || entity.hasComponent<ItemComponent>())
    {
        meshComponent.selector = RenderManager::Get()->sceneManager()->createTriangleSelectorFromBoundingBox(meshComponent.node);
    }
    else
    {
        meshComponent.selector = RenderManager::Get()->sceneManager()->createTriangleSelector(meshComponent.node);
    }
    meshComponent.node->setTriangleSelector(meshComponent.selector);

	if (meshComponent.isViewmodel)
	{
		RenderManager::Get()->registerViewmodelNode(meshComponent.node);
		meshComponent.node->setVisible(false);
	}

	if (entity.getComponent<MeshComponent>().isPreview)
	{
		meshComponent.node->setVisible(false);
	}
	else
	{
		meshComponent.node->setVisible(entity.getComponent<RenderComponent>().isVisible);
	}
}
void RenderSystem::setDebugMeshComponentData(anax::Entity& entity)
{
    bool isPointer = false;

    auto& meshComponent = entity.getComponent<DebugMeshComponent>();

    if (meshComponent.node) {
        entity.getComponent<DebugMeshComponent>().node->remove();
    }
    if (meshComponent.selector) {
        meshComponent.selector->drop();
    }

    if (meshComponent.mesh == "_primitive_cube") {
        meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/cube.obj");
        meshComponent.node = RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(meshComponent.trimesh, nullptr, entity.getComponent<DescriptorComponent>().id);
    }
    else if (meshComponent.mesh == "_primitive_sphere") {
        meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/sphere_low.obj");
        meshComponent.node = RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(meshComponent.trimesh, nullptr, entity.getComponent<DescriptorComponent>().id);
    }
    else if (meshComponent.mesh == "_primitive_cylinder") {
        meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/cylinder_low.obj");
        meshComponent.node = RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(meshComponent.trimesh, nullptr, entity.getComponent<DescriptorComponent>().id);
    }
    else if (meshComponent.mesh == "_primitive_double_tetrahedron") {
        meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/double_tetrahedron.obj");
        meshComponent.node = RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(meshComponent.trimesh, nullptr, entity.getComponent<DescriptorComponent>().id);
    }
    else if (meshComponent.mesh == "_primitive_pointer") {
        meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/cube.obj");
        meshComponent.node = RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(meshComponent.trimesh, nullptr, entity.getComponent<DescriptorComponent>().id);
        meshComponent.node->setScale(vector3df(.01f, .01f, 0.5f));
        isPointer = true;
    }
    else
    {
        meshComponent.mesh = "_primitive_cube";
        meshComponent.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/cube.obj");
        meshComponent.node = RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(meshComponent.trimesh, nullptr, entity.getComponent<DescriptorComponent>().id);
    }

    auto* t = RenderManager::Get()->driver()->getTexture(meshComponent.texture.c_str());
    if (t) {
        meshComponent.node->setMaterialTexture(0, t);
    }

    meshComponent.node->setID(entity.getComponent<DescriptorComponent>().id);

    auto transform = entity.getComponent<TransformComponent>();

	if (entity.getComponent<DescriptorComponent>().isDebug && Engine::Get()->isGameMode())
	{
		meshComponent.node->setIsDebugObject(true);
	}

    meshComponent.node->setParent(transform.node);
    if (isPointer) {
        meshComponent.node->setPosition(vector3df(0, 0, .5f));
    }

    // DEPRECATED
    //meshComponent.node->setPosition(transform.position);
    //meshComponent.node->setRotation(transform.rotation);
    //meshComponent.node->setScale(transform.scale);

    meshComponent.node->setMaterialFlag(EMF_ANTI_ALIASING, false);

    meshComponent.node->setMaterialFlag(EMF_WIREFRAME, true);

    if (entity.hasComponent<TriggerZoneComponent>()) {
        meshComponent.node->setMaterialFlag(EMF_WIREFRAME, false);
        meshComponent.node->setMaterialFlag(EMF_BACK_FACE_CULLING, false);
        meshComponent.node->setMaterialFlag(EMF_ZWRITE_ENABLE, false);
        meshComponent.node->setMaterialType(EMT_TRANSPARENT_ALPHA_CHANNEL);
        auto* zoneTex = RenderManager::Get()->driver()->getTexture("content/texture/color/green_transparent.png");
        if (zoneTex)
            meshComponent.node->setMaterialTexture(0, zoneTex);
    }

	if (entity.getComponent<DescriptorComponent>().name == "checkpoint_zone") {
		meshComponent.node->setMaterialFlag(EMF_WIREFRAME, false);
		meshComponent.node->setMaterialFlag(EMF_BACK_FACE_CULLING, false);
		meshComponent.node->setMaterialFlag(EMF_ZWRITE_ENABLE, false);
		meshComponent.node->setMaterialType(EMT_TRANSPARENT_ALPHA_CHANNEL);
		auto* zoneTex = RenderManager::Get()->driver()->getTexture("content/texture/color/yellow_transparent.png");
		if (zoneTex)
			meshComponent.node->setMaterialTexture(0, zoneTex);
	}

    meshComponent.node->setMaterialFlag(EMF_GOURAUD_SHADING, false);

    meshComponent.node->setMaterialFlag(EMF_LIGHTING, false);
    meshComponent.node->setMaterialFlag(EMF_NORMALIZE_NORMALS, false);

    meshComponent.node->setMaterialFlag(EMF_BILINEAR_FILTER, true);
    meshComponent.node->setMaterialFlag(EMF_TRILINEAR_FILTER, true);
    meshComponent.node->setMaterialFlag(EMF_ANISOTROPIC_FILTER, false);


    /* --- DEBUG DRAWING --- */
    //meshComponent.node->setDebugDataVisible(EDS_NORMALS | EDS_BBOX_ALL);

    meshComponent.node->updateAbsolutePosition();

    meshComponent.selector = RenderManager::Get()->sceneManager()->createTriangleSelector(meshComponent.node);
    meshComponent.node->setTriangleSelector(meshComponent.selector);

    //RenderManager::Get()->renderer()->getMaterialSwapper()->swapMaterials(meshComponent.node);

	if (entity.hasComponent<LightComponent>() && meshComponent.mesh == "_primitive_sphere")
	{
		auto lscale = entity.getComponent<LightComponent>().radius * DEBUG_MESH_LIGHT_SPHERE_SCALE;
		meshComponent.node->setScale(irr::core::vector3df(lscale, lscale, lscale));

		meshComponent.node->setVisible(false);

		meshComponent.node->setIsDebugObject(true);
	}
	else
	{
		meshComponent.node->setVisible(m_drawDebugSprites);
	}

    if (entity.getComponent<DescriptorComponent>().isDebug && Engine::Get()->isGameMode()) {
        meshComponent.node->setIsDebugObject(true);
		entity.getComponent<RenderComponent>().isDebug = true;
    }

	RenderManager::Get()->registerDebugNode(meshComponent.node);
}
void RenderSystem::setLightComponentData(anax::Entity& entity)
{
    auto& lightComponent = entity.getComponent<LightComponent>();
    auto& transform = entity.getComponent<TransformComponent>();

	if (lightComponent.coronaNode) {
		RenderManager::Get()->unregisterLDREffectNode(lightComponent.coronaNode);
		lightComponent.coronaNode->remove();
		lightComponent.coronaNode = nullptr;
	}

	if (lightComponent.mode == LM_DYNAMIC || lightComponent.mode == LM_DYNAMIC_SHADOW)
	{
		if (lightComponent.node) {
			lightComponent.node->remove();
		}

		lightComponent.node =
			RenderManager::Get()->sceneManager()->addLightSceneNode(transform.node);

		lightComponent.node->setID(entity.getComponent<DescriptorComponent>().id);

		if (entity.getComponent<DescriptorComponent>().isDebug && Engine::Get()->isGameMode()) {
			lightComponent.node->setIsDebugObject(true);
		}

		setLightData(lightComponent);

		if (lightComponent.showCorona) {
			auto* sm  = RenderManager::Get()->sceneManager();
			auto* drv = RenderManager::Get()->driver();

			lightComponent.coronaNode = sm->addBillboardSceneNode(
				transform.node,
				irr::core::dimension2d<irr::f32>(lightComponent.coronaSize, lightComponent.coronaSize));

			auto* tex = drv->getTexture("content/texture/fx/corona.png");
			if (tex)
				lightComponent.coronaNode->setMaterialTexture(0, tex);

			lightComponent.coronaNode->setMaterialType(EMT_TRANSPARENT_ADD_COLOR);
			lightComponent.coronaNode->setMaterialFlag(EMF_LIGHTING, false);
			lightComponent.coronaNode->setMaterialFlag(EMF_ZWRITE_ENABLE, false);

			RenderManager::Get()->registerLDREffectNode(lightComponent.coronaNode);
		}
	}
}
void RenderSystem::setBillboardComponentData(anax::Entity& entity)
{
    auto& spriteComponent = entity.getComponent<BillboardSpriteComponent>();
    auto &transform = entity.getComponent<TransformComponent>();

    if (spriteComponent.selectorNode) {
        spriteComponent.selectorNode->remove();
    }
    if (spriteComponent.selector) {
        spriteComponent.selector->drop();
    }
    if (spriteComponent.node) {
        spriteComponent.node->remove();
    }

    // Selector
    spriteComponent.selectorMesh =
        RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/sphere_low.obj");

    spriteComponent.selectorNode =
        RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(
            spriteComponent.selectorMesh,
            /*entity.getComponent<TransformComponent>().node*/nullptr,
            entity.getComponent<DescriptorComponent>().id);

    spriteComponent.selectorNode->setScale(vector3df(0.5f, 0.5f, 0.5f));
    spriteComponent.selector = RenderManager::Get()->sceneManager()->createTriangleSelector(spriteComponent.selectorNode);
    spriteComponent.selectorNode->setTriangleSelector(spriteComponent.selector);
    spriteComponent.selectorNode->setMaterialFlag(EMF_LIGHTING, false);
    spriteComponent.selectorNode->setMaterialFlag(EMF_WIREFRAME, true);
    spriteComponent.selectorNode->setMaterialFlag(EMF_FRONT_FACE_CULLING, true);
    spriteComponent.selectorNode->setVisible(m_drawDebugSprites);
    // DEPRECATED
    //spriteComponent.selectorNode->setPosition(transform.position);
    spriteComponent.selectorNode->setID(entity.getComponent<DescriptorComponent>().id);
    RenderManager::Get()->registerDebugNode(spriteComponent.selectorNode);

    if (entity.getComponent<DescriptorComponent>().isDebug && Engine::Get()->isGameMode()) {
        spriteComponent.selectorNode->setIsDebugObject(true);
    }

    spriteComponent.node =
        RenderManager::Get()->sceneManager()->addBillboardSceneNode(entity.getComponent<TransformComponent>().node);

    spriteComponent.node->setSize(dimension2d<f32>(spriteComponent.scale_x, spriteComponent.scale_y));

	///////////////////////////////////////////////////////////////////////////////////
	///// BUG: MASSIVE MEMORY LEAK, ALLOCATES ~30MB per billboard sprite, doesn't release it when entity is destroyed
	/////      Spawn a few to many and you get 1+ GB of memory leaked and a heap corruption crash.
	////
	////       spriteComponent.texture_list stores pointers to the textures used for the animation,
	////       the lists need only to be created once at program start then referenced for each sprite aka resource manager.
	///////////////////////////////////////////////////////////////////////////////////
    if (spriteComponent.animated) {

		/*static bool flag = false;
		static std::vector<irr::video::ITexture*> texture_list;
		if (!flag)
		{
			auto source_image = RenderManager::Get()->driver()->createImageFromFile(std::string(g_texture_path + spriteComponent.sprite).c_str());
			IImage* temp_image = RenderManager::Get()->driver()->createImage(source_image->getColorFormat(), irr::core::dimension2d<u32>(spriteComponent.split_x, spriteComponent.split_y));

			auto counter = 0;
			for (auto i = 0U; i < source_image->getDimension().Height / spriteComponent.split_y; i++) {
				for (auto j = 0U; j < source_image->getDimension().Width / spriteComponent.split_x; j++) {

					source_image->copyTo(temp_image, irr::core::vector2d<s32>(0, 0), irr::core::rect<int>(
						spriteComponent.split_x * j, spriteComponent.split_y * i, spriteComponent.split_x * (i + 8), spriteComponent.split_y * (j + 8)));

					texture_list.push_back(RenderManager::Get()->driver()->addTexture(std::to_string(counter++).c_str(), temp_image));
				}
			}

			temp_image->drop();
			source_image->drop();

			flag = true;
		}*/

		auto animated_sprite = RenderManager::Get()->getAnimatedSprite(spriteComponent.sprite);
		if (animated_sprite.id < 0)
		{
			animated_sprite = RenderManager::Get()->getAnimatedSprite("error");
		}

		spriteComponent.texture_list = animated_sprite.texture_list;

        spriteComponent.node->setMaterialTexture(0, spriteComponent.texture_list.at(0));

        /* for (auto texture : spriteComponent.texture_list) {
             RenderManager::Get()->driver()->makeColorKeyTexture(texture, core::position2d<s32>(0, 0));
         }*/
    } /////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
    else {
        spriteComponent.node->setMaterialTexture(0, RenderManager::Get()->driver()->getTexture(
            std::string(g_texture_path + spriteComponent.sprite).c_str()));
    }

    spriteComponent.node->setMaterialType(EMT_TRANSPARENT_ADD_COLOR); // EMT_TRANSPARENT_ALPHA_CHANNEL_REF might be better for billboards sprites I guess? needs testing...
    spriteComponent.node->setMaterialFlag(EMF_LIGHTING, false);
    spriteComponent.node->setMaterialFlag(EMF_BILINEAR_FILTER, true);
    spriteComponent.node->setMaterialFlag(EMF_TRILINEAR_FILTER, true);
    spriteComponent.node->setMaterialFlag(EMF_ANISOTROPIC_FILTER, true);
    spriteComponent.node->setID(entity.getComponent<DescriptorComponent>().id);

	

    spriteComponent.selectorNode->setPosition(spriteComponent.node->getAbsolutePosition()); 
}
void RenderSystem::setDebugSpriteComponentData(anax::Entity& entity)
{
    auto& debugspriteComponent = entity.getComponent<DebugSpriteComponent>();
    auto &transform = entity.getComponent<TransformComponent>();

    if (debugspriteComponent.selectorNode) {
        debugspriteComponent.selectorNode->remove();
    }
    if (debugspriteComponent.selector) {
        debugspriteComponent.selector->drop();
    }
    if (debugspriteComponent.node) {
        debugspriteComponent.node->remove();
    }

    // Selector
    debugspriteComponent.selectorMesh =
        RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/sphere_low.obj");

    debugspriteComponent.selectorNode =
        RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(
            debugspriteComponent.selectorMesh,
            /*entity.getComponent<TransformComponent>().node*/nullptr,
            entity.getComponent<DescriptorComponent>().id);

    debugspriteComponent.selectorNode->setScale(vector3df(0.5f, 0.5f, 0.5f));
    debugspriteComponent.selector = RenderManager::Get()->sceneManager()->createTriangleSelector(debugspriteComponent.selectorNode);
    debugspriteComponent.selectorNode->setTriangleSelector(debugspriteComponent.selector);
    debugspriteComponent.selectorNode->setMaterialFlag(EMF_LIGHTING, false);
    debugspriteComponent.selectorNode->setMaterialFlag(EMF_WIREFRAME, true);
    debugspriteComponent.selectorNode->setMaterialFlag(EMF_FRONT_FACE_CULLING, true);
    debugspriteComponent.selectorNode->setVisible(m_drawDebugSprites);
    // DEPRECATED
    //debugspriteComponent.selectorNode->setPosition(transform.position);
    debugspriteComponent.selectorNode->setID(entity.getComponent<DescriptorComponent>().id);
    RenderManager::Get()->registerDebugNode(debugspriteComponent.selectorNode);

    if (entity.getComponent<DescriptorComponent>().isDebug && Engine::Get()->isGameMode()) {
        debugspriteComponent.selectorNode->setIsDebugObject(true);
    }

    debugspriteComponent.node =
        RenderManager::Get()->sceneManager()->addBillboardSceneNode(entity.getComponent<TransformComponent>().node);

    debugspriteComponent.node->setSize(dimension2d<f32>(0.5f, 0.5f));
    // DEPRECATED
    //debugspriteComponent.node->setPosition(transform.position);
    if (entity.hasComponent<LightComponent>()) {
        auto color = entity.getComponent<LightComponent>().color_diffuse;
        debugspriteComponent.node->setColor(SColor(255, static_cast<irr::u32>(color.r * 255.0), static_cast<irr::u32>(color.g * 255.0f), static_cast<irr::u32>(color.b * 255.0f)));
    }

    debugspriteComponent.node->setMaterialTexture(0, RenderManager::Get()->driver()->getTexture(
        std::string(g_texture_path + debugspriteComponent.sprite).c_str()));
    debugspriteComponent.node->setMaterialType(EMT_TRANSPARENT_ALPHA_CHANNEL);
    debugspriteComponent.node->setMaterialFlag(EMF_LIGHTING, false);
    debugspriteComponent.node->setMaterialFlag(EMF_BILINEAR_FILTER, true);
    debugspriteComponent.node->setMaterialFlag(EMF_TRILINEAR_FILTER, true);
    debugspriteComponent.node->setMaterialFlag(EMF_ANISOTROPIC_FILTER, true);
    debugspriteComponent.node->setVisible(m_drawDebugSprites);
    debugspriteComponent.node->setID(entity.getComponent<DescriptorComponent>().id);

    if (entity.getComponent<DescriptorComponent>().isDebug && Engine::Get()->isGameMode()) {
        debugspriteComponent.node->setIsDebugObject(true);
    }

    debugspriteComponent.selectorNode->setPosition(debugspriteComponent.node->getAbsolutePosition());

	RenderManager::Get()->registerDebugNode(debugspriteComponent.node);
	entity.getComponent<RenderComponent>().isDebug = true;
}

void RenderSystem::onEntityAdded(Entity& entity)
{
	if (entity.hasComponent<MeshComponent>()) {
        setMeshComponentData(entity);
	}

    if (entity.hasComponent<DebugMeshComponent>()) {
        setDebugMeshComponentData(entity);
    }

	if (entity.hasComponent<LightComponent>()) {
        setLightComponentData(entity);
	}

    if (entity.hasComponent<BillboardSpriteComponent>()) {
        setBillboardComponentData(entity);
    }

	if (entity.hasComponent<DebugSpriteComponent>()) {
        setDebugSpriteComponentData(entity);
	}

    forceTransformUpdate();
}

void RenderSystem::onEntityRemoved(Entity& entity) {
	if (entity.hasComponent<WaterComponent>() && entity.hasComponent<DescriptorComponent>())
		RenderManager::Get()->removeWaterCurrent(entity.getComponent<DescriptorComponent>().id);

	if (entity.hasComponent<MeshComponent>()) {
		//RenderManager::Get()->driver()->removeOcclusionQuery(entity.getComponent<MeshComponent>().node);

		auto& mc = entity.getComponent<MeshComponent>();
		if (mc.isViewmodel && mc.node)
			RenderManager::Get()->unregisterViewmodelNode(mc.node);
		if (entity.getComponent<RenderComponent>().isDebug && mc.node)
			RenderManager::Get()->unregisterDebugNode(mc.node);
		if (mc.node)
			RenderManager::Get()->unregisterSkyboxNode(mc.node); // no-op if not registered

		RenderManager::forgetNodeTriangleCache(mc.node);
		mc.node->remove();
        mc.selector->drop();
	}
	
	if (entity.hasComponent<LightComponent>()) {
		auto& lc = entity.getComponent<LightComponent>();

		if (lc.coronaNode) {
			RenderManager::Get()->unregisterLDREffectNode(lc.coronaNode);
			lc.coronaNode->remove();
			lc.coronaNode = nullptr;
		}

		if (lc.mode != LM_STATIC)
			lc.node->remove();
	}

	if (entity.hasComponent<BillboardSpriteComponent>()) {

		/*for (auto texture : entity.getComponent<BillboardSpriteComponent>().texture_list)
		{
			texture->drop();
		}*/

		entity.getComponent<BillboardSpriteComponent>().node->remove();
		RenderManager::Get()->unregisterDebugNode(entity.getComponent<BillboardSpriteComponent>().selectorNode);
		entity.getComponent<BillboardSpriteComponent>().selectorNode->remove();
        entity.getComponent<BillboardSpriteComponent>().selector->drop();
	}

    if (entity.hasComponent<DebugMeshComponent>()) {
        auto& dmc = entity.getComponent<DebugMeshComponent>();
        if (dmc.node)
            RenderManager::Get()->unregisterDebugNode(dmc.node);
        if (dmc.node)
            dmc.node->remove();
        if (dmc.selector)
            dmc.selector->drop();
    }

    if (entity.hasComponent<DebugSpriteComponent>()) {
		if (entity.getComponent<RenderComponent>().isDebug && entity.getComponent<DebugSpriteComponent>().node)
			RenderManager::Get()->unregisterDebugNode(entity.getComponent<DebugSpriteComponent>().node);
        entity.getComponent<DebugSpriteComponent>().node->remove();
        RenderManager::Get()->unregisterDebugNode(entity.getComponent<DebugSpriteComponent>().selectorNode);
        entity.getComponent<DebugSpriteComponent>().selectorNode->remove();
        entity.getComponent<DebugSpriteComponent>().selector->drop();
    }
}

void RenderSystem::applyWaterMaterial(irr::scene::ISceneNode* node, const WaterComponent& water)
{
	// There is one global WaterShaderCallback shared by every water body, so
	// the per-entity look has to travel inside the SMaterial — that is the
	// only thing OnSetConstants receives per draw. Keep this packing in sync
	// with the unpacking in WaterShaderCallback::OnSetConstants.
	//
	//   AmbientColor            → $refracttint
	//   DiffuseColor            → $fogcolor, alpha = fallback opacity
	//   SpecularColor           → $reflecttint
	//   MaterialTypeParams[0-7] → the scalar knobs
	//   EmissiveColor           → entity id, for the current. Not a look field:
	//                             update() stamps it, since ids can change.
	//
	// The generic MaterialTypeParams copy in setMeshComponentData is deliberately
	// overwritten here: water owns all eight slots. Slot 0 is only safe to
	// use because the water material's base is EMT_TRANSPARENT_VERTEX_ALPHA,
	// which runs no alpha test — see the registration in RenderManager.cpp.
	const auto& sc = water.shallowColor;
	const auto& dc = water.deepColor;
	const auto& rc = water.reflectColor;
	auto to255 = [](float v) {
		return static_cast<u32>(irr::core::clamp(v, 0.0f, 1.0f) * 255.0f);
	};

	for (u32 i = 0; i < node->getMaterialCount(); ++i)
	{
		auto& mat = node->getMaterial(i);
		mat.AmbientColor.set (255, to255(sc[0]), to255(sc[1]), to255(sc[2]));
		mat.DiffuseColor.set (to255(water.alpha),
		                      to255(dc[0]), to255(dc[1]), to255(dc[2]));
		mat.SpecularColor.set(255, to255(rc[0]), to255(rc[1]), to255(rc[2]));

		mat.MaterialTypeParams[0] = water.fogStart;
		mat.MaterialTypeParams[1] = water.fogEnd;
		mat.MaterialTypeParams[2] = water.refractAmount;
		mat.MaterialTypeParams[3] = water.reflectAmount;
		mat.MaterialTypeParams[4] = water.normalTiling;
		mat.MaterialTypeParams[5] = water.flowSpeed;
		mat.MaterialTypeParams[6] = water.fresnelPower;
		mat.MaterialTypeParams[7] = water.waveStrength;
	}
}

void RenderSystem::update()
{
    auto& entities = getEntities();

    for (auto& entity : entities) {
		auto& render = entity.getComponent<RenderComponent>();
		auto& transform = entity.getComponent<TransformComponent>();
        
		if (entity.hasComponent<MeshComponent>()) {
			auto& mc = entity.getComponent<MeshComponent>();
			auto& node = mc.node;

            node->setID(entity.getComponent<DescriptorComponent>().id);

			if (mc.isPreview)
			{
				node->setVisible(false);
			}
			else
			{
				node->setVisible(render.isVisible);
			}

			node->updateAbsolutePosition();

			// Water current. Runs in the editor too, so the preview flows. The id
			// in the material is how WaterShaderCallback finds its offset.
			if (entity.hasComponent<WaterComponent>())
			{
				const u32 id = entity.getComponent<DescriptorComponent>().id;
				RenderManager::Get()->setWaterCurrent(id, entity.getComponent<WaterComponent>().currentVelocity());
				for (u32 i = 0; i < node->getMaterialCount(); ++i)
					node->getMaterial(i).EmissiveColor.color = id;
			}

			// Keep 3D-skybox registration in sync with the SkyboxComponent tag,
			// so toggling the tag in the editor takes effect live.
			bool wantSky = entity.hasComponent<SkyboxComponent>();
			if (wantSky && !mc.registeredSky)
			{
				RenderManager::Get()->registerSkyboxNode(node);
				mc.registeredSky = true;
			}
			else if (!wantSky && mc.registeredSky)
			{
				RenderManager::Get()->unregisterSkyboxNode(node);
				mc.registeredSky = false;
			}
		}
        
		if (entity.hasComponent<LightComponent>()) {
			auto& lightComponent = entity.getComponent<LightComponent>();

			if (lightComponent.mode == LM_DYNAMIC || lightComponent.mode == LM_DYNAMIC_SHADOW)
			{
				lightComponent.node->setID(entity.getComponent<DescriptorComponent>().id);

				lightComponent.node->setVisible(render.isVisible && lightComponent.visible);
				if (lightComponent.coronaNode) {
					bool vis = render.isVisible && lightComponent.visible;
					lightComponent.coronaNode->setVisible(vis);
					if (vis) {
						lightComponent.coronaNode->setSize(
							dimension2d<f32>(lightComponent.coronaSize, lightComponent.coronaSize));
						auto* cam = RenderManager::Get()->sceneManager()->getActiveCamera();
						if (cam) {
							float dist = (cam->getAbsolutePosition() - lightComponent.node->getAbsolutePosition()).getLength();
							float range = lightComponent.coronaFadeFar - lightComponent.coronaFadeNear;
							float fade  = clamp((lightComponent.coronaFadeFar - dist) / (range > 0.001f ? range : 0.001f), 0.0f, 1.0f);
							auto u8c = [&](float f) -> u32 { return static_cast<u32>(clamp(f * fade * 255.0f, 0.0f, 255.0f)); };
							lightComponent.coronaNode->setColor(SColor(255,
								u8c(lightComponent.color_diffuse.r * lightComponent.intensity),
								u8c(lightComponent.color_diffuse.g * lightComponent.intensity),
								u8c(lightComponent.color_diffuse.b * lightComponent.intensity)));
						}
					}
				}

				if (lightComponent.update_component_data) {
					lightComponent.update_component_data = false;
					setLightData(lightComponent);
				}
			}

			if (entity.hasComponent<DebugSpriteComponent>()) {
				auto color = lightComponent.color_diffuse;
				entity.getComponent<DebugSpriteComponent>().node->setColor(SColor(255, static_cast<irr::u32>(color.r * 255.0f), static_cast<irr::u32>(color.g * 255.0f), static_cast<irr::u32>(color.b * 255.0f)));
			}
		}

        if (entity.hasComponent<BillboardSpriteComponent>()) {
            entity.getComponent<BillboardSpriteComponent>().node->setID(entity.getComponent<DescriptorComponent>().id);
            entity.getComponent<BillboardSpriteComponent>().selectorNode->setID(entity.getComponent<DescriptorComponent>().id);
            entity.getComponent<BillboardSpriteComponent>().selectorNode->setPosition(entity.getComponent<BillboardSpriteComponent>().node->getAbsolutePosition());

            if (Engine::Get()->isGameMode()) {
                if (entity.getComponent<BillboardSpriteComponent>().animated) {
                    auto &billboard = entity.getComponent<BillboardSpriteComponent>();

                    if (billboard.counter < billboard.texture_list.size() - 1 && !billboard.finished) {
                        if (Engine::Get()->getCurrentTime() - billboard.last_update_time > (1000.0f / billboard.fps)) {
                            billboard.counter++;
                            billboard.last_update_time = Engine::Get()->getCurrentTime();
                        }
                    } else {
                        if (!billboard.loop) {
                            billboard.finished = true;

							if (billboard.destroyOnFinish)
							{
								WorldManager::Get()->killEntityByID(entity.getComponent<DescriptorComponent>().id);
							}
                        }
                    }

                    billboard.node->setMaterialTexture(0, billboard.texture_list.at(billboard.counter));
                }
            }
        }

		if (entity.hasComponent<DebugSpriteComponent>()) {
			entity.getComponent<DebugSpriteComponent>().node->setID(entity.getComponent<DescriptorComponent>().id);
			entity.getComponent<DebugSpriteComponent>().selectorNode->setID(entity.getComponent<DescriptorComponent>().id);
			entity.getComponent<DebugSpriteComponent>().selectorNode->setPosition(entity.getComponent<DebugSpriteComponent>().node->getAbsolutePosition());
		}

        if (entity.hasComponent<DebugMeshComponent>()) {
            auto& node = entity.getComponent<DebugMeshComponent>().node;

            node->setID(entity.getComponent<DescriptorComponent>().id);

			if (g_sceneInteractor.getConfiguration().drawPointLightBounds)
			{
				if (entity.hasComponent<LightComponent>())
				{
					auto lscale = entity.getComponent<LightComponent>().radius * DEBUG_MESH_LIGHT_SPHERE_SCALE;

					node->setScale(irr::core::vector3df(lscale, lscale, lscale));

					node->setVisible(false);
				}
			}
        }
    }

	if (m_applyDebugSpriteVisSetting) {
		for (auto& entity : entities) {
			if (entity.hasComponent<DebugSpriteComponent>()) {
				entity.getComponent<DebugSpriteComponent>().node->setVisible(m_drawDebugSprites);
				entity.getComponent<DebugSpriteComponent>().selectorNode->setVisible(m_drawDebugSprites);
			}
            if (entity.hasComponent<DebugMeshComponent>()) {
				auto& dmc = entity.getComponent<DebugMeshComponent>();
				if (entity.hasComponent<LightComponent>() && dmc.mesh == "_primitive_sphere")
				{
					dmc.node->setVisible(false);
				}
				else
				{
					dmc.node->setVisible(m_drawDebugSprites);
				}
            }
		}
		m_applyDebugSpriteVisSetting = false;
	}
}

void RenderSystem::forceTransformUpdate(bool updateLights)
{
    auto& entities = getEntities();

    for (auto& entity : entities) {
        auto& render = entity.getComponent<RenderComponent>();
        auto& transform = entity.getComponent<TransformComponent>();

        if (entity.hasComponent<MeshComponent>()) {
            auto& node = entity.getComponent<MeshComponent>().node;

            node->setID(entity.getComponent<DescriptorComponent>().id);

			if (entity.getComponent<MeshComponent>().isPreview)
			{
				node->setVisible(false);
			}
			else
			{
				node->setVisible(render.isVisible);
			}
        }

        if (entity.hasComponent<LightComponent>()) {
            auto& lightComponent = entity.getComponent<LightComponent>();

			if (lightComponent.mode == LM_DYNAMIC || lightComponent.mode == LM_DYNAMIC_SHADOW)
			{
				lightComponent.node->setID(entity.getComponent<DescriptorComponent>().id);

				lightComponent.node->setVisible(render.isVisible && lightComponent.visible);
				if (lightComponent.coronaNode) {
					bool vis = render.isVisible && lightComponent.visible;
					lightComponent.coronaNode->setVisible(vis);
					if (vis) {
						lightComponent.coronaNode->setSize(
							dimension2d<f32>(lightComponent.coronaSize, lightComponent.coronaSize));
						auto* cam = RenderManager::Get()->sceneManager()->getActiveCamera();
						if (cam) {
							float dist = (cam->getAbsolutePosition() - lightComponent.node->getAbsolutePosition()).getLength();
							float range = lightComponent.coronaFadeFar - lightComponent.coronaFadeNear;
							float fade  = clamp((lightComponent.coronaFadeFar - dist) / (range > 0.001f ? range : 0.001f), 0.0f, 1.0f);
							auto u8c = [&](float f) -> u32 { return static_cast<u32>(clamp(f * fade * 255.0f, 0.0f, 255.0f)); };
							lightComponent.coronaNode->setColor(SColor(255,
								u8c(lightComponent.color_diffuse.r * lightComponent.intensity),
								u8c(lightComponent.color_diffuse.g * lightComponent.intensity),
								u8c(lightComponent.color_diffuse.b * lightComponent.intensity)));
						}
					}
				}

				if (lightComponent.update_component_data) {
					lightComponent.update_component_data = false;
					setLightData(lightComponent);
				}
			}

			if (entity.hasComponent<DebugSpriteComponent>()) {
				auto color = lightComponent.color_diffuse;
				entity.getComponent<DebugSpriteComponent>().node->setColor(SColor(255, static_cast<irr::u32>(color.r * 255.0f), static_cast<irr::u32>(color.g * 255.0f), static_cast<irr::u32>(color.b * 255.0f)));
			}
        }

        if (entity.hasComponent<BillboardSpriteComponent>()) {
            entity.getComponent<BillboardSpriteComponent>().node->setID(entity.getComponent<DescriptorComponent>().id);
            entity.getComponent<BillboardSpriteComponent>().selectorNode->setID(entity.getComponent<DescriptorComponent>().id);
            entity.getComponent<BillboardSpriteComponent>().selectorNode->setPosition(entity.getComponent<BillboardSpriteComponent>().node->getAbsolutePosition());
        }

        if (entity.hasComponent<DebugSpriteComponent>()) {
            entity.getComponent<DebugSpriteComponent>().node->setID(entity.getComponent<DescriptorComponent>().id);
            entity.getComponent<DebugSpriteComponent>().selectorNode->setID(entity.getComponent<DescriptorComponent>().id);
            entity.getComponent<DebugSpriteComponent>().selectorNode->setPosition(entity.getComponent<DebugSpriteComponent>().node->getAbsolutePosition());
        }

        if (entity.hasComponent<DebugMeshComponent>()) {
            auto& node = entity.getComponent<DebugMeshComponent>().node;

            node->setID(entity.getComponent<DescriptorComponent>().id);

			if (g_sceneInteractor.getConfiguration().drawPointLightBounds)
			{
				if (entity.hasComponent<LightComponent>())
				{
					auto lscale = entity.getComponent<LightComponent>().radius * DEBUG_MESH_LIGHT_SPHERE_SCALE;

					node->setScale(irr::core::vector3df(lscale, lscale, lscale));

					node->setVisible(false);
				}
			}
        }
    }

	if (m_applyDebugSpriteVisSetting) {
		for (auto& entity : entities) {
			if (entity.hasComponent<DebugSpriteComponent>()) {
				entity.getComponent<DebugSpriteComponent>().node->setVisible(m_drawDebugSprites);
				entity.getComponent<DebugSpriteComponent>().selectorNode->setVisible(m_drawDebugSprites);
			}
			if (entity.hasComponent<DebugMeshComponent>()) {
				auto& dmc = entity.getComponent<DebugMeshComponent>();
				if (entity.hasComponent<LightComponent>() && dmc.mesh == "_primitive_sphere")
				{
					dmc.node->setVisible(false);
				}
				else
				{
					dmc.node->setVisible(m_drawDebugSprites);
				}
			}
		}
		m_applyDebugSpriteVisSetting = false;
	}
}

void RenderSystem::remove(std::string name)
{
    auto& entities = getEntities();

    for (auto& entity : entities) {

        if (entity.getComponent<DescriptorComponent>().name == name) {

            entity.getComponent<MeshComponent>().node->remove();
            return;
        }
    }
}

void RenderSystem::setVisible(std::string name, bool visible)
{
    auto& entities = getEntities();

    for (auto& entity : entities) {

        if (entity.getComponent<DescriptorComponent>().name == name) {
			if (entity.hasComponent<MeshComponent>()) {
				entity.getComponent<MeshComponent>().node->setVisible(visible);
			}
            return;
        }
    }
}

void RenderSystem::setFrame(entityid id, irr::s32 frame)
{
	auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);

	if (entity.hasComponent<MeshComponent>()) {

		auto& render = entity.getComponent<MeshComponent>();

		if (render.isAnimated) {
		    render.node->setCurrentFrame(static_cast<irr::f32>(frame));
		}

	    if (render.isAnimated && render.trimesh->getFrameCount() < 2) {
			spdlog::warn("RenderSystem::setFrame failed to play animation, no animation frames exist in node");
	    }

	}
}

void RenderSystem::setFrameLoop(entityid id, irr::s32 begin, irr::s32 end)
{
	auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);

	if (entity.hasComponent<MeshComponent>()) {

		auto& render = entity.getComponent<MeshComponent>();

		if (render.isAnimated) { render.node->setFrameLoop(begin, end); }

	}
}

void RenderSystem::setFrame(std::string name, irr::s32 frame)
{
    auto& entity = WorldManager::Get()->managerSystem()->getEntityByName(name);

    if (entity.hasComponent<MeshComponent>()) {

        auto& render = entity.getComponent<MeshComponent>();
		
		if (render.isAnimated) { render.node->setCurrentFrame(static_cast<irr::f32>(frame)); }
    }
}

void RenderSystem::setFrameLoop(std::string name, irr::s32 begin, irr::s32 end)
{
    auto& entity = WorldManager::Get()->managerSystem()->getEntityByName(name);

    if (entity.hasComponent<MeshComponent>()) {

        auto& render = entity.getComponent<MeshComponent>();

        if (render.isAnimated) { render.node->setFrameLoop(begin, end); }

    }
}

void RenderSystem::playAnimation(entityid id, std::string animation)
{
	auto& entities = getEntities();

	for (auto& entity : entities) {
		if (entity.hasComponent<MeshComponent>()) {
			if (entity.getComponent<DescriptorComponent>().id == id) { // Don't 'for loop' for an ID its stupid and slow

				auto start = 0U, end = 0U;
				auto& render = entity.getComponent<MeshComponent>();

				if (const sAnimationData* s = render.findAnimation(animation)) {
					start = s->frames.X;
					end = s->frames.Y;

                    render.lastPlayedAnimation = *s;
				}

                render.node->setLoopMode(false);
				render.node->setFrameLoop(start, end);

				return;
			}
		}
	}
}

void RenderSystem::loopAnimation(entityid id, std::string animation)
{
    auto& entities = getEntities();

    for (auto& entity : entities) {
        if (entity.hasComponent<MeshComponent>()) {
            if (entity.getComponent<DescriptorComponent>().id == id) { // Don't 'for loop' for an ID its stupid and slow

                auto start = 0U, end = 0U;
                auto& render = entity.getComponent<MeshComponent>();

                if (const sAnimationData* s = render.findAnimation(animation)) {
                    start = s->frames.X;
                    end = s->frames.Y;
                }

                render.node->setLoopMode(true);
                render.node->setFrameLoop(start, end);

                return;
            }
        }
    }
}

void RenderSystem::playAnimation(const anax::Entity& entity, std::string animation)
{
	if (entity.hasComponent<MeshComponent>()) {
		auto start = 0U, end = 0U;
		auto& render = entity.getComponent<MeshComponent>();

		if (const sAnimationData* s = render.findAnimation(animation)) {
			start = s->frames.X;
			end = s->frames.Y;
		}

		render.node->setFrameLoop(start, end);
	}
}

bool RenderSystem::getEntityAABBIntersection(entityid e1, entityid e2)
{
	auto& entity1 = WorldManager::Get()->managerSystem()->getEntityByID(e1);
	auto& entity2 = WorldManager::Get()->managerSystem()->getEntityByID(e2);

	if (entity1.isValid() && entity2.isValid()) {
		if (entity1.hasComponent<MeshComponent>() && entity2.hasComponent<MeshComponent>()) {
			return RenderManager::getAABBIntersection(entity1.getComponent<MeshComponent>().node, entity2.getComponent<MeshComponent>().node);
		}
	}

	spdlog::warn("Entity invalid/missing required component in RenderSystem::getEntityAABBIntersection");

	return false;
}

bool RenderSystem::swapMesh(entityid id, std::string file)
{
	auto& entities = getEntities();

	for (auto& entity : entities) {
		if (entity.hasComponent<MeshComponent>()) {
			if (entity.getComponent<DescriptorComponent>().id == id) {
				if (entity.getComponent<MeshComponent>().trimesh && entity.getComponent<MeshComponent>().node) {
					auto mesh = RenderManager::Get()->sceneManager()->getMesh(file.c_str());
				    
					if (mesh) {
						entity.getComponent<MeshComponent>().trimesh = mesh;
						entity.getComponent<MeshComponent>().node->setMesh(entity.getComponent<MeshComponent>().trimesh);
						return true;
					}
				}
            }
		}
	}

	spdlog::warn("No ID match in RenderSystem::swapMesh");

	return false;
}

// CRITICAL BUG: If 'texture_id' is greater than '... textures().size()' fatal program termination will occur
void RenderSystem::swapTexture(entityid id, unsigned int texture_id)
{
    auto& entities = getEntities();

    for (auto& entity : entities) {
        if (entity.hasComponent<MeshComponent>()) {
            if (entity.getComponent<DescriptorComponent>().id == id) {
                if (entity.getComponent<MeshComponent>().node) {
                    if (texture_id > entity.getComponent<MeshComponent>().node->getMaterialCount()) {
                        return;
                    }

                    entity.getComponent<MeshComponent>().node->setMaterialTexture(0, 
						RenderManager::Get()->driver()->getTexture(
							entity.getComponent<MeshComponent>().textures.at(texture_id).c_str()));
                    return;
                }
            }
        }
    }

    spdlog::warn("No ID match in RenderSystem::swapTexture");
}

void RenderSystem::setNodeMaterialType(entityid id, irr::video::E_MATERIAL_TYPE material_type)
{
    auto& entities = getEntities();

    for (auto& entity : entities) {
        if (entity.hasComponent<MeshComponent>()) {
            if (entity.getComponent<DescriptorComponent>().id == id) {
                if (entity.getComponent<MeshComponent>().node) {
                    entity.getComponent<MeshComponent>().node->setMaterialType(material_type);
                    //RenderManager::Get()->renderer()->getMaterialSwapper()->swapMaterials(entity.getComponent<MeshComponent>().node);
                    return;
                }
            }
        }
    }

    spdlog::warn("No ID match in RenderSystem::swapTexture");
}
