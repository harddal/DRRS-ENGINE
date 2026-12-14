#include "GoreManager.h"

#include <cmath>
#include <fstream>
#include <sstream>
#include <unordered_map>

#include <spdlog/spdlog.h>

#include "Engine/Engine.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/DecalManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Sound/SoundManager.h"
#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Engine/World/Components/RenderComponent.h"
#include "Engine/World/Components/DescriptorComponent.h"

#include "Game/Components/DamageReceiverComponent.h"
#include "Game/Player/Weapon/WaterBallistics.h"
#include "Engine/Physics/PhysicsManager.h"

#include <SSkinMeshBuffer.h>

GoreManager* GoreManager::s_Instance = nullptr;

namespace
{
	// Blood sprites already in the tree. They are RGBA dark-red blobs, which is
	// exactly the format decal.frag wants — it mixes toward white where alpha is
	// 0 — so the same files serve as both particle sprites and decals.
	constexpr int   _blood_texture_count = 7;
	constexpr float _splatter_ray_length = 8.0f;

	// One place both the random pick and the warm-up build the path, so a
	// warmed set can never drift out of step with the set actually spawned.
	std::string bloodTexturePath(int n)
	{
		return g_texture_path + "particle/blood" + std::to_string(n) + ".png";
	}

	// How far past the wound to start the through-ray. A body is roughly half a
	// unit deep; starting inside it would just hit the target's own back faces.
	constexpr float _splatter_ray_offset = 0.6f;

	constexpr float _pool_ray_length = 3.0f;

	// A pool is several overlapping decals scattered around the drop point
	// rather than one disc — a single decal reads as a sticker, a cluster
	// reads as something that spread.
	constexpr int   _pool_decal_count  = 7;
	constexpr float _pool_spread       = 0.55f;   // world units around the centre

	// Radial fan: how far out from the body a ray starts. Must clear the
	// target's own collision volume — skinned meshes get BOUNDING-BOX
	// selectors here, so a ray launched from the centre would splatter the
	// decal onto the NPC's own box in mid-air instead of the wall behind it.
	constexpr float _radial_ray_offset = 0.7f;

	// Wound spray size relative to damage. A pistol tap should still read; a
	// shotgun slug should not blot out the screen.
	constexpr float _spray_damage_divisor = 30.0f;
	constexpr float _spray_scale_min      = 0.45f;
	constexpr float _spray_scale_max      = 2.5f;

	// Master multiplier on the PARTICLE effects only — the airborne spray, not
	// the decals it leaves. Applied last, inside spray(). Becomes the
	// 'gore_spray_scale' cvar in phase 3; decal coverage is tuned separately
	// by the splatter counts below.
	constexpr float _spray_scale_master = 1.0f;

	constexpr float _decal_lifetime = 180.0f;   // seconds; blood outlives bullet holes

	// --- Gib pool ----------------------------------------------------------
	constexpr size_t _gib_pool_size = 1024;
	constexpr float  _gib_lifetime  = 25000.0f;  // ms before a settled gib is recycled

	// Meat, not brass. WeaponEffects bounces casings at 0.45 and lets them ring;
	// a gib should slap down and stay, so it keeps far less of its speed and
	// stops tumbling faster.
	constexpr float _gib_restitution   = 0.25f;
	constexpr float _gib_spin_damp     = 0.35f;
	constexpr float _gib_gravity       = 13.0f;
	constexpr int   _gib_max_bounces   = 3;
	constexpr float _gib_surface_clear = 0.04f;

	// Underwater. Meat is close to neutrally buoyant (muscle ~1.06, fat floats),
	// so a gib sinks SLOWER than a brass casing: 13 x 0.15 against drag 2.2 is a
	// ~0.9 u/s terminal sink, ~13 s to the floor of a 12-unit pool -- inside
	// _gib_lifetime with room to sit on the bottom. A gentler sink needs a longer
	// lifetime to match, or gibs vanish mid-water.
	constexpr float _gib_water_gravity_scale = 0.15f;
	constexpr float _gib_water_drag          = 2.2f;   // 1/s
	constexpr float _gib_water_angular_drag  = 1.2f;   // 1/s; keeps a slow tumble going down
	constexpr float _gib_water_restitution   = 0.1f;

	// Fraction of speed KEPT on dropping in from the air. Drag alone takes too
	// long to bite — see the same note on shell_water_entry_damp in WeaponEffects.
	constexpr float _gib_water_entry_damp    = 0.35f;

	// Minimum ms between bounce decals from one gib, so a fast tumbler cannot
	// eat the whole blood decal budget on its own.
	constexpr float _gib_decal_interval = 70.0f;

	const irr::video::SColor _gib_tint(255, 96, 12, 12);

	// Low-poly meat chunks from Tools/generate_gib_meshes.py — convex hulls,
	// flat-shaded, authored at unit extent so the scale range above still holds.
	// Eight silhouettes because a gib burst throws ten at once and repeats in a
	// single burst are what make a pool read as a pool.
	const char* _gib_meshes[] = {
		"content/mesh/gib/gib_chunk1.obj",
		"content/mesh/gib/gib_chunk2.obj",
		"content/mesh/gib/gib_chunk3.obj",
		"content/mesh/gib/gib_lump.obj",
		"content/mesh/gib/gib_sliver1.obj",
		"content/mesh/gib/gib_sliver2.obj",
		"content/mesh/gib/gib_slab.obj",
		"content/mesh/gib/gib_shard.obj"
	};

	// The gore material. ORM is generated from the ao/roughness pair by the same
	// script; see applyGibMaterial() for why it binds to two slots.
	const char* _gib_tex_colour = "content/texture/gib/others_0001_color_1k.jpg";
	const char* _gib_tex_normal = "content/texture/gib/others_0001_normal_opengl_1k.png";
	const char* _gib_tex_orm    = "content/texture/gib/others_0001_orm_1k.png";

	// --- Sound -------------------------------------------------------------
	// Extensionless bases for playRandomized3D's contiguous scan: gib_1..gib_2
	// is the body coming apart, impact_1..impact_3 is a chunk landing.
	const char* _snd_gib    = "content/sound/effect/gore/gib_";
	const char* _snd_impact = "content/sound/effect/gore/impact_";

	// A burst throws up to eighteen chunks that all land within a second or so.
	// Every one of them playing is a wall of noise and clips SoLoud's additive
	// mixer, so impacts share one pool: at most three at a time, cut in volume,
	// and only the first bounce of any given gib is heard.
	constexpr int   _snd_impact_max_voices = 3;
	constexpr float _snd_impact_volume     = 0.5f;
	const char*     _snd_impact_pool       = "gore_impact";

	// Below this the gib is settling rather than hitting, and a slap would read
	// as a glitch. World units/second.
	constexpr float _snd_impact_min_speed = 2.2f;

	// Radius of full volume before inverse-distance rolloff begins.
	//
	// loadOrGetSource() defaults every source to 30, which at this world scale
	// is most of a level — gore would play flat-out loud at any combat range,
	// panned but with no distance cue at all. The placed ambients in content
	// sit at 1.5; gunfire keeps the 30 default. Gore belongs in between: a body
	// coming apart should carry across a room, a single chunk landing should
	// not.
	constexpr float _snd_gib_min_dist    = 10.0f;
	constexpr float _snd_impact_min_dist = 4.0f;

	// shatter(): dry bone instead of wet meat. No bone samples exist yet, and
	// the physics wood set is the closest thing -- heavy for the body breaking,
	// light for a piece landing. Counts are the files on disk (1..6 each).
	const char*     _snd_bone_break       = "content/sound/physics/wood_impact_heavy_";
	const char*     _snd_bone_land        = "content/sound/physics/wood_impact_light_";
	constexpr int   _snd_bone_variants    = 6;
	const char*     _snd_bone_pool        = "gore_bone";
	constexpr float _snd_bone_land_volume = 0.6f;

	// Body parts are full size, so they get a gentler throw and a slower spin
	// than fist-sized chunks: a ribcage spinning at 720 deg/s reads as a toy.
	constexpr float _part_speed_min    = 1.8f;
	constexpr float _part_speed_max    = 4.2f;
	constexpr float _part_spin         = 380.0f;
	constexpr float _part_min_clear    = 0.02f;

	// One mesh buffer of a posed body -- or one triangle range of it, see
	// PartTable -- baked with its per-buffer transform (rigid-bound and skinned
	// buffers both, see SSkinMeshBuffer::Transformation) and moved so its
	// bounding-box centre is the origin. Same job as RagdollSystem's
	// copyPosedBuffer, plus the recentre. 16-bit indices only, which is all a
	// skinned mesh ever has.
	inline void bakeTangents(irr::video::S3DVertex&, const irr::core::matrix4&) {}
	inline void bakeTangents(irr::video::S3DVertexTangents& v, const irr::core::matrix4& xf)
	{
		xf.rotateVect(v.Tangent);
		xf.rotateVect(v.Binormal);
		v.Tangent.normalize();
		v.Binormal.normalize();
	}

	template <class TBuffer, class TVertex>
	irr::scene::IMeshBuffer* bakePartBuffer(const irr::scene::IMeshBuffer* src,
	                                        const irr::core::matrix4& xf,
	                                        irr::u32 firstIndex, irr::u32 indexCount,
	                                        irr::core::vector3df& centreOut)
	{
		const bool identity = xf.isIdentity();
		irr::core::matrix4 normalXf;
		if (!identity)
		{
			xf.getInverse(normalXf);
			normalXf = normalXf.getTransposed();
		}

		const TVertex*  vertices = static_cast<const TVertex*>(src->getVertices());
		const irr::u32  vcount   = src->getVertexCount();
		const irr::u16* indices  = static_cast<const irr::u16*>(src->getIndices());
		const irr::u32  icount   = src->getIndexCount();

		// indexCount 0 = the whole buffer, every vertex in order. Otherwise only
		// the vertices that range references, renumbered.
		const bool     whole = indexCount == 0;
		const irr::u32 i0    = whole ? 0 : firstIndex;
		const irr::u32 i1    = whole ? icount : (std::min)(icount, firstIndex + indexCount);
		if (i0 >= i1)
			return nullptr;

		TBuffer* dst = new TBuffer();
		dst->Vertices.reallocate(whole ? vcount : (i1 - i0));

		irr::core::aabbox3df box;
		auto addVertex = [&](irr::u32 i)
		{
			TVertex v = vertices[i];
			if (!identity)
			{
				xf.transformVect(v.Pos);
				normalXf.rotateVect(v.Normal);
				v.Normal.normalize();
				bakeTangents(v, xf);
			}
			if (dst->Vertices.empty()) box.reset(v.Pos); else box.addInternalPoint(v.Pos);
			dst->Vertices.push_back(v);
		};

		std::vector<irr::s32> remap;
		if (whole)
		{
			for (irr::u32 i = 0; i < vcount; ++i)
				addVertex(i);
		}
		else
		{
			remap.assign(vcount, -1);
			for (irr::u32 k = i0; k < i1; ++k)
			{
				const irr::u16 vi = indices[k];
				if (vi < vcount && remap[vi] < 0)
				{
					remap[vi] = static_cast<irr::s32>(dst->Vertices.size());
					addVertex(vi);
				}
			}
		}

		centreOut = box.getCenter();
		for (irr::u32 i = 0; i < dst->Vertices.size(); ++i)
			dst->Vertices[i].Pos -= centreOut;

		dst->Indices.reallocate(i1 - i0);
		for (irr::u32 k = i0; k < i1; ++k)
		{
			if (whole)
				dst->Indices.push_back(indices[k]);
			else if (indices[k] < vcount)
				dst->Indices.push_back(static_cast<irr::u16>(remap[indices[k]]));
			else
				dst->Indices.push_back(0);
		}

		dst->recalculateBoundingBox();

		// Lives for one gib's flight, then is freed when the pooled node takes
		// another mesh: never give the driver a VBO keyed on a pointer that is
		// about to be reused.
		dst->setHardwareMappingHint(irr::scene::EHM_NEVER);
		return dst;
	}

	// What a gib bounces off: the STATIC world only -- brushes, terrain, static
	// props. A PhysX query rather than the scene-node raycast, which hits every
	// node with a triangle selector: live NPCs (bones caught on the next
	// skeleton and hung in the air), the player, physics props, and the body
	// the gibs just came out of.
	//
	// Masked to RHG_STATIC|RHG_DYNAMIC by raycast() itself, with DYNAMIC then
	// excluded: NPC and player capsules and props are DYNAMIC, ragdoll limbs
	// carry neither bit, clip brushes are already masked out. Water brushes are
	// not in the collision mesh, so gibs still pass into water and sink.
	struct GibHit
	{
		bool                 hit = false;
		irr::core::vector3df point;
		irr::core::vector3df normal;
	};

	GibHit castStaticWorld(const irr::core::vector3df& from, const irr::core::vector3df& to)
	{
		GibHit out;

		PhysicsManager* pm = PhysicsManager::Get();
		if (!pm)
			return out;

		irr::core::vector3df dir = to - from;
		const float len = dir.getLength();
		if (len <= 1.0e-5f)
			return out;
		dir /= len;

		RaycastData r = pm->raycast(from, dir, len, RHG_ANY_HIT, RHG_DYNAMIC);
		if (!r.hit || !r.data.hasBlock)
			return out;

		const physx::PxRaycastHit& h = r.data.block;
		out.hit    = true;
		out.point  = irr::core::vector3df(h.position.x, h.position.y, h.position.z);
		out.normal = irr::core::vector3df(h.normal.x, h.normal.y, h.normal.z);

		// Face the normal back at the gib whatever winding the mesh was cooked with.
		if (out.normal.getLengthSQ() < 1.0e-8f)
			out.normal = -dir;
		else if (out.normal.dotProduct(dir) > 0.0f)
			out.normal = -out.normal;
		out.normal.normalize();
		return out;
	}

	irr::scene::IMeshBuffer* bakePartBuffer(const irr::scene::IMeshBuffer* src,
	                                        const irr::core::matrix4& xf,
	                                        irr::u32 firstIndex, irr::u32 indexCount,
	                                        irr::core::vector3df& centreOut)
	{
		if (!src || src->getIndexType() != irr::video::EIT_16BIT || src->getVertexCount() == 0)
			return nullptr;

		switch (src->getVertexType())
		{
		case irr::video::EVT_STANDARD:
			return bakePartBuffer<irr::scene::SMeshBuffer, irr::video::S3DVertex>(src, xf, firstIndex, indexCount, centreOut);
		case irr::video::EVT_TANGENTS:
			return bakePartBuffer<irr::scene::SMeshBufferTangents, irr::video::S3DVertexTangents>(src, xf, firstIndex, indexCount, centreOut);
		default:
			return nullptr;
		}
	}

	// <mesh>.parts, written by Tools/merge_glb_parts.py: a model whose body
	// parts were merged into ONE primitive (one draw call per pass instead of
	// one per part) still shatters into those parts. Each line after the
	// comments is "name firstIndex indexCount" into the merged index buffer;
	// "total N" is the merged index count, checked against the loaded buffer
	// so a stale sidecar (model re-imported, not re-merged) is ignored.
	// Read once per mesh path; a mesh without one gets an empty table.
	struct PartRange
	{
		irr::u32 first = 0;
		irr::u32 count = 0;
	};
	struct PartTable
	{
		std::vector<PartRange> parts;
		irr::u32               total = 0;
	};

	const PartTable& partTable(const std::string& meshPath)
	{
		static std::unordered_map<std::string, PartTable> cache;
		auto it = cache.find(meshPath);
		if (it != cache.end())
			return it->second;

		PartTable& table = cache[meshPath];
		const size_t dot = meshPath.find_last_of('.');
		const size_t slash = meshPath.find_last_of("/\\");
		if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
			return table;

		std::ifstream in(meshPath.substr(0, dot) + ".parts");
		if (!in)
			return table;

		std::string line;
		while (std::getline(in, line))
		{
			if (line.empty() || line[0] == '#')
				continue;
			std::istringstream ss(line);
			std::string name;
			ss >> name;
			if (name == "total")
			{
				ss >> table.total;
				continue;
			}
			PartRange r;
			if (ss >> r.first >> r.count && r.count >= 3)
				table.parts.push_back(r);
		}
		spdlog::info("GoreManager: '{}' shatters into {} part(s) from its .parts table", meshPath, table.parts.size());
		return table;
	}
}

// ---------------------------------------------------------------------------

// Register the blood effects with ParticleManager, re-registering them whenever
// they have gone away.
//
// This deliberately sits OUTSIDE the m_precached guard, and is retried from
// update(). Engine::clearScene() calls ParticleManager::clear(), which erases
// the entire effect table, and it runs on every editor<->game transition —
// while precache() is only ever reached once, from GameplaySystem::init() in
// the WorldManager constructor. A one-shot flag around these two calls meant
// the blood effects survived exactly one game session: every session after the
// first logged "spawn: unknown effect 'blood_spray'" and silently produced no
// blood until the process was restarted.
//
// ParticleManager::precache() returns early on a name it already holds, so the
// steady-state cost of calling this every frame is two hash lookups.
void GoreManager::ensureEffects()
{
	// A load failure means the .psys is genuinely absent — latch off rather than
	// re-reading a missing file (and re-logging it) once per frame forever.
	if (m_effectsUnavailable)
		return;

	auto* pm = ParticleManager::Get();
	if (!pm)
		return;

	// A missing effect is survivable — spray() checks the spawn handle — so log
	// and carry on rather than refusing to arm the whole system.
	bool ok = true;

	if (!pm->precache("blood_spray", _asset_psys("blood_spray")))
	{
		spdlog::warn("GoreManager: blood_spray.psys failed to load; wounds will be decal-only");
		ok = false;
	}

	if (!pm->precache("blood_mist", _asset_psys("blood_mist")))
	{
		spdlog::warn("GoreManager: blood_mist.psys failed to load; gib bursts lose their cloud");
		ok = false;
	}

	m_effectsUnavailable = !ok;
}

void GoreManager::precache()
{
	// Ahead of the guard below: these have their own flags, so a precache() on a
	// later scene load still gets a chance to warm textures that could not be
	// fetched the first time round, and to re-register the particle effects that
	// the last clearScene() destroyed.
	warmBloodTextures();
	ensureEffects();

	if (m_precached)
		return;

	// Warm the gore samples and set their 3D falloff. playRandomized3D would
	// load them lazily, but the first gib burst is exactly the frame that can
	// least afford a decode — and it is the frame that plays all five at once.
	//
	// The min-distance pass has to happen here rather than at the call site:
	// it is a property of the SOURCE, not the voice, and playRandomized3D
	// exposes no way to reach the source it picked. Doing it once on the
	// preloaded pointers covers every later variant roll, since the variant
	// scan resolves through the same m_sources cache.
	if (auto* sm = SoundManager::Get())
	{
		if (auto* snd = sm->sound())
		{
			for (int i = 1; i <= 2; ++i)
			{
				const std::string file = std::string(_snd_gib) + std::to_string(i) + ".wav";

				if (SoundSource* src = snd->getSoundSource(file.c_str(), true))
					src->setDefaultMinDistance(_snd_gib_min_dist);
				else
					spdlog::warn("GoreManager: missing gore sample '{}'", file);
			}

			for (int i = 1; i <= _snd_bone_variants; ++i)
			{
				const std::string brk  = std::string(_snd_bone_break) + std::to_string(i) + ".wav";
				const std::string land = std::string(_snd_bone_land)  + std::to_string(i) + ".wav";

				if (SoundSource* src = snd->getSoundSource(brk.c_str(), true))
					src->setDefaultMinDistance(_snd_gib_min_dist);
				if (SoundSource* src = snd->getSoundSource(land.c_str(), true))
					src->setDefaultMinDistance(_snd_impact_min_dist);
			}

			for (int i = 1; i <= 3; ++i)
			{
				const std::string file = std::string(_snd_impact) + std::to_string(i) + ".wav";

				if (SoundSource* src = snd->getSoundSource(file.c_str(), true))
					src->setDefaultMinDistance(_snd_impact_min_dist);
				else
					spdlog::warn("GoreManager: missing gore sample '{}'", file);
			}
		}
	}

	m_precached = true;
}

bool GoreManager::ensurePool()
{
	if (m_poolReady)
		return true;

	auto* rm = RenderManager::Get();
	if (!rm || !rm->sceneManager())
		return false;

	auto* smgr = rm->sceneManager();
	auto* manip = smgr->getMeshManipulator();

	// --- Meat material ------------------------------------------------------
	// A missing map is survivable — applyGibMaterial() binds only what loaded,
	// and the shader's uHas* gates fall back to the scalar uniforms — so a
	// warning is enough. Losing the colour map is what actually hurts, since
	// phong_perpixel takes albedo from tDiffuse alone and never reads vertex
	// colour; without it a gib renders in the flat material colour.
	if (rm->driver())
	{
		if (!m_gibTexture)
			m_gibTexture = rm->driver()->getTexture(_gib_tex_colour);

		if (!m_gibNormal)
			m_gibNormal = rm->driver()->getTexture(_gib_tex_normal);

		if (!m_gibORM)
			m_gibORM = rm->driver()->getTexture(_gib_tex_orm);

		if (!m_gibTexture)
			spdlog::warn("GoreManager: gib colour map '{}' missing", _gib_tex_colour);
	}

	// Private copies of the chunk meshes. Vertex colours are set too, so the
	// gibs still read as meat if anything ever falls back to fixed-function.
	for (const char* path : _gib_meshes)
	{
		auto* src = smgr->getMesh(path);
		if (!src)
		{
			spdlog::warn("GoreManager: gib mesh '{}' missing", path);
			continue;
		}

		irr::scene::SMesh* copy = manip->createMeshCopy(src->getMesh(0));
		if (!copy)
			continue;

		manip->setVertexColors(copy, _gib_tint);

		m_gibMeshes.push_back(copy);
	}

	if (m_gibMeshes.empty())
	{
		spdlog::error("GoreManager: no gib meshes loaded; gibs disabled");
		m_poolReady = true;   // do not retry every kill
		return false;
	}

	m_gibs.resize(_gib_pool_size);

	for (auto& gib : m_gibs)
	{
		gib.node = smgr->addMeshSceneNode(m_gibMeshes[0]);
		if (!gib.node)
			continue;

		applyGibMaterial(gib.node);

		gib.node->setVisible(false);
	}

	m_poolReady = true;
	return true;
}

void GoreManager::applyGibMaterial(irr::scene::IMeshSceneNode* node) const
{
	if (!node)
		return;

	const auto perpixel = ShaderMaterialManager::get("phong_perpixel");

	if (perpixel != irr::video::EMT_SOLID)
		node->setMaterialType(perpixel);

	if (m_gibTexture)
		node->setMaterialTexture(SLOT_DIFFUSE, m_gibTexture);

	if (m_gibNormal)
		node->setMaterialTexture(SLOT_NORMAL, m_gibNormal);

	// ORM goes into BOTH slots on purpose. RenderManager decides whether the R
	// channel is real ambient occlusion by testing whether the roughness and
	// metallic slots hold the SAME texture pointer — a standalone greyscale
	// roughness map has R == G, so reading AO from one unconditionally would
	// darken every rough surface in the game. Binding one texture twice is the
	// signal, and it is what GltfImport does for every imported material.
	if (m_gibORM)
	{
		node->setMaterialTexture(SLOT_ROUGHNESS, m_gibORM);
		node->setMaterialTexture(SLOT_METALLIC,  m_gibORM);
	}

	node->setMaterialFlag(irr::video::EMF_LIGHTING, true);
	node->setMaterialFlag(irr::video::EMF_BACK_FACE_CULLING, true);

	// Meat is a DIELECTRIC. phong_perpixel reads metallic from SpecularColor's
	// ALPHA, and the .obj primitives arrive with it at 255 (COBJMeshFileLoader's
	// readColor sets alpha 255 unconditionally) - i.e. full metal. The shader's
	// diffuseFactor is (1 - metallic), so the albedo term is multiplied by zero
	// and all that survives is a specular reflection tinted by F0 = albedo. With
	// the dark red meat texture that is near-black, which is exactly how gibs
	// were rendering.
	//
	// Shell casings hit the identical default and look CORRECT, because brass
	// really is metal and a bright albedo makes the same maths read as shiny
	// brass. Same bug, opposite verdict - do not 'fix' WeaponEffects to match.
	//
	// RenderSystem does this for every entity mesh; raw pooled nodes never pass
	// through it, so it has to be done by hand here.
	//
	// These are the FALLBACK values now: with the ORM map bound the shader takes
	// roughness and metallic per-texel and ignores both fields. They still have
	// to be right, because a missing texture file drops straight back to them.
	for (irr::u32 i = 0; i < node->getMaterialCount(); ++i)
	{
		auto& mat = node->getMaterial(i);

		mat.Shininess = 0.0f;                // roughness 1.0 - meat is matte
		mat.SpecularColor.setAlpha(0);       // metallic 0 - dielectric
		mat.DiffuseColor.setAlpha(255);      // uAlpha - fully opaque
	}
}

GoreManager::Gib* GoreManager::acquireGib()
{
	Gib* oldest = nullptr;

	for (auto& gib : m_gibs)
	{
		if (!gib.node)
			continue;

		if (!gib.active)
			return &gib;

		if (!oldest || gib.spawnTime < oldest->spawnTime)
			oldest = &gib;
	}

	// Pool exhausted — steal the oldest rather than dropping the chunk.
	return oldest;
}

void GoreManager::throwGibs(const irr::core::vector3df& pos,
                            const irr::core::vector3df& dir,
                            int count, float power)
{
	if (goreLevel < 2 || count <= 0)
		return;

	if (!ensurePool() || m_gibMeshes.empty())
		return;

	auto* rng  = Engine::Get()->rng();
	const float now = static_cast<float>(Engine::Get()->getCurrentTime());

	irr::core::vector3df forward = dir;
	if (forward.getLengthSQ() < 0.0001f)
		forward.set(0.0f, 1.0f, 0.0f);
	forward.normalize();

	for (int i = 0; i < count; ++i)
	{
		Gib* gib = acquireGib();
		if (!gib || !gib->node)
			break;

		// Random direction biased downrange, with a strong upward component so
		// the burst reads as a pop rather than a spill across the floor.
		irr::core::vector3df v(
			rng->getFloat(-1.0f, 1.0f),
			rng->getFloat( 0.2f, 1.0f),
			rng->getFloat(-1.0f, 1.0f));

		if (v.getLengthSQ() < 0.0001f)
			v.set(0.0f, 1.0f, 0.0f);
		v.normalize();

		v = (v + forward * 0.85f);
		v.normalize();

		gib->velocity = v * (rng->getFloat(2.5f, 6.0f) * power);

		gib->angularVelocity.set(
			rng->getFloat(-720.0f, 720.0f),
			rng->getFloat(-720.0f, 720.0f),
			rng->getFloat(-720.0f, 720.0f));

		gib->rotation.set(
			rng->getFloat(0.0f, 360.0f),
			rng->getFloat(0.0f, 360.0f),
			rng->getFloat(0.0f, 360.0f));

		gib->spawnTime      = now;
		gib->lastTrailDecal = now;
		gib->bounceCount    = 0;
		gib->active         = true;
		gib->physicsActive  = true;
		gib->inWater        = WaterBallistics::isSubmerged(pos); // born underwater: no entry splash/damp
		gib->part           = false;
		gib->clearance      = _gib_surface_clear;

		// Per-axis independent scale: uniform lumps read as dice when they
		// tumble, irregular ones read as meat.
		gib->node->setMesh(m_gibMeshes[rng->getInt(0, static_cast<int>(m_gibMeshes.size()) - 1)]);

		// setMesh() just wiped the node's materials — rebind before it draws.
		applyGibMaterial(gib->node);

		gib->node->setScale(irr::core::vector3df(
			rng->getFloat(0.06f, 0.19f),
			rng->getFloat(0.06f, 0.19f),
			rng->getFloat(0.06f, 0.19f)));

		gib->node->setPosition(pos);
		gib->node->setRotation(gib->rotation);
		gib->node->setVisible(true);
	}
}

void GoreManager::updateGibs(float dt)
{
	if (m_gibs.empty())
		return;

	auto* rm = RenderManager::Get();

	const float dt_s = dt * 0.001f;
	const float now  = static_cast<float>(Engine::Get()->getCurrentTime());

	for (auto& gib : m_gibs)
	{
		if (!gib.active || !gib.node)
			continue;

		if (now - gib.spawnTime >= _gib_lifetime)
		{
			gib.active = false;
			gib.node->setVisible(false);
			continue;
		}

		if (!gib.physicsActive)
			continue;

		const bool submerged = gib.inWater;

		gib.velocity.Y -= (submerged ? _gib_gravity * _gib_water_gravity_scale : _gib_gravity) * dt_s;

		// exp() rather than (1 - k*dt) so a long step cannot reverse the gib.
		if (submerged)
		{
			gib.velocity        *= std::exp(-_gib_water_drag * dt_s);
			gib.angularVelocity *= std::exp(-_gib_water_angular_drag * dt_s);
		}

		const irr::core::vector3df pos = gib.node->getPosition();
		irr::core::vector3df newPos    = pos + gib.velocity * dt_s;

		const float speed = gib.velocity.getLength();

		if (speed > 0.001f && rm)
		{
			// Cast along travel, not straight down — catches walls, ramps and
			// ceilings the same way the shell casings do. Static world only
			// (see castStaticWorld): gibs never land on NPCs, the player, props
			// or each other.
			const irr::core::vector3df travel = gib.velocity / speed;

			const GibHit hit = castStaticWorld(pos, newPos + travel * 0.1f);

			if (hit.hit)
			{
				irr::core::vector3df n = hit.normal;

				const float dot = gib.velocity.dotProduct(n);
				gib.velocity = (gib.velocity - n * (2.0f * dot))
				             * (submerged ? _gib_water_restitution : _gib_restitution);
				gib.angularVelocity *= _gib_spin_damp;

				newPos = hit.point + n * (gib.part ? gib.clearance : _gib_surface_clear);

				// Slap on the FIRST bounce only, and only if it arrived with
				// some speed behind it. Later bounces are the chunk settling;
				// eighteen of those overlapping is mush, not impact.
				if (gib.bounceCount == 0 && speed >= _snd_impact_min_speed)
				{
					if (auto* sm = SoundManager::Get())
					{
						if (auto* snd = sm->sound())
						{
							if (gib.part)
								snd->playRandomized3D(_snd_bone_land, hit.point, 0.15f,
									_snd_impact_max_voices, _snd_bone_land_volume, _snd_bone_pool);
							else
								snd->playRandomized3D(_snd_impact, hit.point, 0.12f,
									_snd_impact_max_voices, _snd_impact_volume, _snd_impact_pool);
						}
					}
				}

				// Leave blood where it struck, throttled per gib.
				if (!gib.part && now - gib.lastTrailDecal >= _gib_decal_interval && rm->decals())
				{
					// No node from a PhysX hit; spawn() re-probes for the surface.
					rm->decals()->spawn(hit.point, n, 0.5f, randomBloodTexture(),
						_decal_lifetime, DECAL_BLOOD, nullptr);

					gib.lastTrailDecal = now;
				}

				if (++gib.bounceCount >= _gib_max_bounces)
				{
					gib.physicsActive = false;
					gib.velocity.set(0.0f, 0.0f, 0.0f);
					gib.angularVelocity.set(0.0f, 0.0f, 0.0f);
				}
			}
		}

		gib.node->setPosition(newPos);

		// Dropped in from the air this step: plop, and let the surface take most
		// of the speed off at once. Fires again if a gib bounces back out.
		const bool nowSubmerged = WaterBallistics::isSubmerged(newPos);
		if (nowSubmerged && !gib.inWater)
		{
			WaterBallistics::splashAlong(pos, newPos);
			gib.velocity        *= _gib_water_entry_damp;
			gib.angularVelocity *= _gib_water_entry_damp;
		}
		gib.inWater = nowSubmerged;

		gib.rotation += gib.angularVelocity * dt_s;
		gib.node->setRotation(gib.rotation);
	}
}

void GoreManager::update(float dt)
{
	// Build everything on the first frame the renderer is up rather than on the
	// first gib. ensurePool() alone loads eight meshes and three maps and builds
	// 128 scene nodes; paying that mid-fight is a visible hitch, and the first
	// gib is the worst possible frame to pay it in.
	//
	// All three calls are self-guarding, so this costs a couple of bool tests and
	// two hash lookups per frame afterwards. The texture warm and the pool build
	// are not per-scene in practice either: the pool nodes are raw nodes owned by
	// no entity, so Engine::clearScene() retires them (GoreManager::clearScene())
	// instead of destroying them, and m_poolReady only resets in clear() at
	// shutdown. ensureEffects() IS per-scene — clearScene() destroys the particle
	// effects outright — which is exactly why it is retried here.
	warmBloodTextures();
	ensureEffects();
	ensurePool();

	updateGibs(dt);
	updatePools(dt);
}

void GoreManager::updatePools(float dtMs)
{
	// Long enough for the behaviour's handleDeath to have run (it is a step or
	// two behind the killing blow); short enough that an animated death still
	// bleeds as it falls.
	const float k_graceMs   = 300.0f;

	// A body kept moving (shot repeatedly, bobbing in water) still gets its pool
	// eventually - under wherever it is by then.
	const float k_maxWaitMs = 12000.0f;

	RagdollSystem* ragdolls = WorldManager::Get() ? WorldManager::Get()->ragdollSystem() : nullptr;

	for (size_t i = 0; i < m_pendingPools.size(); )
	{
		PendingPool& p = m_pendingPools[i];
		p.ageMs += dtMs;

		// Gone (gibbed later - which pools for itself - or despawned).
		if (!p.entity.isValid())
		{
			m_pendingPools.erase(m_pendingPools.begin() + i);
			continue;
		}

		irr::core::vector3df at;
		bool ready = false;

		if (ragdolls && ragdolls->isRagdoll(p.id))
		{
			// Limp: wait for it to settle (freeze), then pool under the pelvis.
			ready = !ragdolls->isActive(p.id) || p.ageMs >= k_maxWaitMs;
			if (ready)
				ragdolls->rootPosition(p.id, at);
		}
		else if (p.ageMs >= k_graceMs)
		{
			ready = true;
			at = bodyCentre(p.entity);
		}

		if (ready)
		{
			poolUnder(at, p.size);
			m_pendingPools.erase(m_pendingPools.begin() + i);
			continue;
		}

		++i;
	}
}

void GoreManager::clearScene()
{
	m_pendingPools.clear();

	for (auto& gib : m_gibs)
	{
		gib.active        = false;
		gib.physicsActive = false;
		gib.bounceCount   = 0;
		gib.velocity.set(0.0f, 0.0f, 0.0f);
		gib.angularVelocity.set(0.0f, 0.0f, 0.0f);

		if (gib.node)
			gib.node->setVisible(false);
	}
}

void GoreManager::clear()
{
	for (auto& gib : m_gibs)
	{
		if (gib.node)
			gib.node->remove();
	}
	m_gibs.clear();

	// Nodes are removed first, so their grab on each mesh is released before the
	// drop that matches createMeshCopy's initial reference.
	for (auto* mesh : m_gibMeshes)
	{
		if (mesh)
			mesh->drop();
	}
	m_gibMeshes.clear();

	// The maps are file textures out of the driver's cache, not something this
	// manager created, so they are shared and must NOT be removed here — the
	// driver frees the cache at shutdown. Dropping the pointers is the whole job;
	// ensurePool() re-fetches them and the cache hands back the same objects.
	m_gibTexture = nullptr;
	m_gibNormal  = nullptr;
	m_gibORM     = nullptr;
	m_poolReady  = false;
}

// ---------------------------------------------------------------------------

float GoreManager::gibDamageFor(const DamageReceiverComponent& dcomp) const
{
	if (dcomp.minimumGibDamage > 0)
		return static_cast<float>(dcomp.minimumGibDamage);

	const float ratio = dcomp.burstExplosive ? gibExplosiveRatio : gibRatio;
	return static_cast<float>(dcomp.threshold) * ratio;
}

GORE_TIER GoreManager::tierFor(const DamageReceiverComponent& dcomp) const
{
	// One burst, never the running total - see GoreManager.h.
	if (dcomp.burstDamage >= gibDamageFor(dcomp))
		return TIER_GIB;

	const float messy = dcomp.burstExplosive ? messyExplosiveRatio : messyRatio;

	if (dcomp.burstRatio() >= messy)
		return TIER_MESSY;

	return TIER_DEATH;
}

irr::core::vector3df GoreManager::bodyCentre(const anax::Entity& entity)
{
	// A ragdoll's pelvis, not its bounding box. The node is dragged along by the
	// root body's displacement, so for a body lying flat its origin sits roughly
	// a pelvis-height BELOW the floor; and a woken or still-simulating body draws
	// the shared skinned mesh, whose box does not follow the ragdoll pose. The box
	// centre lands at or under the floor - gibs spawned there fell out of the
	// world, and a corpse hit by a blast just vanished.
	if (entity.hasComponent<DescriptorComponent>())
	{
		RagdollSystem* ragdolls = WorldManager::Get() ? WorldManager::Get()->ragdollSystem() : nullptr;
		irr::core::vector3df root;

		if (ragdolls && ragdolls->rootPosition(entity.getComponent<DescriptorComponent>().id, root))
			return root;
	}

	if (entity.hasComponent<MeshComponent>())
	{
		auto& mesh = entity.getComponent<MeshComponent>();

		if (mesh.node)
		{
			return mesh.node->getTransformedBoundingBox().getCenter();
		}
	}

	if (entity.hasComponent<TransformComponent>())
		return entity.getComponent<TransformComponent>().position;

	return irr::core::vector3df(0.0f, 0.0f, 0.0f);
}

std::string GoreManager::randomBloodTexture() const
{
	return bloodTexturePath(Engine::Get()->rng()->getInt(1, _blood_texture_count));
}

void GoreManager::warmBloodTextures()
{
	if (m_bloodWarmed)
		return;

	auto* rm = RenderManager::Get();

	// Not an error — the renderer may simply not be up yet. update() calls back
	// every frame until it is, which is still long before any gore can happen.
	if (!rm || !rm->driver())
		return;

	// DecalManager::spawn() resolves its texture from the PATH on every call and
	// the driver caches by name, so one getTexture() per file is the whole job:
	// every later spawn hits that cache. Without it the first gib burst pays for
	// up to seven PNG decodes in the one frame it can least afford them.
	for (int n = 1; n <= _blood_texture_count; ++n)
	{
		const std::string path = bloodTexturePath(n);

		if (!rm->driver()->getTexture(path.c_str()))
			spdlog::warn("GoreManager: blood decal texture '{}' missing", path);
	}

	m_bloodWarmed = true;
}

// ---------------------------------------------------------------------------

void GoreManager::spray(const std::string& effect,
                        const irr::core::vector3df& pos,
                        const irr::core::vector3df& dir,
                        float scale)
{
	auto* pm = ParticleManager::Get();
	if (!pm)
		return;

	const uint32_t handle = pm->spawn(effect, SPK::Vector3D(pos.X, pos.Y, pos.Z));
	if (!handle)
		return;

	// Direction has to be pushed immediately after spawn — the manager overrides
	// the emitters on the live clone, and a burst effect starts emitting on its
	// first update.
	pm->setEmitterDirection(handle, dir);

	const float finalScale = scale * _spray_scale_master;

	if (finalScale > 0.0f && finalScale != 1.0f)
		pm->setScale(handle, finalScale);
}

void GoreManager::splatterBehind(const irr::core::vector3df& origin,
                                 const irr::core::vector3df& dir,
                                 float size, int count, float spread)
{
	auto* rm = RenderManager::Get();
	if (!rm || !rm->decals())
		return;

	auto* rng = Engine::Get()->rng();

	// Build a basis around the shot so the cone can be spread in two axes.
	irr::core::vector3df forward = dir;
	if (forward.getLengthSQ() < 0.0001f)
		return;
	forward.normalize();

	irr::core::vector3df up = (fabsf(forward.Y) < 0.95f) ? irr::core::vector3df(0, 1, 0)
	                                                     : irr::core::vector3df(1, 0, 0);
	irr::core::vector3df right = forward.crossProduct(up).normalize();
	up = right.crossProduct(forward).normalize();

	// Start past the target so the ray does not immediately hit its own back
	// faces. raycastWorldPosition has no node-exclusion parameter, so clearing
	// the body by offset is the available option.
	const irr::core::vector3df start = origin + forward * _splatter_ray_offset;

	for (int i = 0; i < count; ++i)
	{
		irr::core::vector3df d = forward
			+ right * rng->getFloat(-spread, spread)
			+ up    * rng->getFloat(-spread, spread);
		d.normalize();

		RaycastResultData hit = rm->raycastWorldPosition(start, start + d * _splatter_ray_length, true);

		if (!hit.hit)
			continue;

		const float s = size * rng->getFloat(0.7f, 1.35f);

		rm->decals()->spawn(hit.point, hit.normal, s, randomBloodTexture(), _decal_lifetime, DECAL_BLOOD, hit.node);
	}
}

void GoreManager::splatterAround(const irr::core::vector3df& centre,
                                 int count, float size, float upBias)
{
	auto* rm = RenderManager::Get();
	if (!rm || !rm->decals() || count <= 0)
		return;

	auto* rng = Engine::Get()->rng();

	for (int i = 0; i < count; ++i)
	{
		// Y is biased downward: blood mostly goes on the floor and the lower
		// half of nearby walls, and an even sphere would waste most rays on
		// ceilings that are usually out of reach.
		irr::core::vector3df d(
			rng->getFloat(-1.0f, 1.0f),
			rng->getFloat(-1.0f, upBias),
			rng->getFloat(-1.0f, 1.0f));

		if (d.getLengthSQ() < 0.0001f)
			continue;
		d.normalize();

		// Start clear of the body's own collision volume, or the decal lands on
		// the NPC's bounding box in mid-air instead of the surface behind it.
		const irr::core::vector3df start = centre + d * _radial_ray_offset;

		RaycastResultData hit = rm->raycastWorldPosition(start, start + d * _splatter_ray_length, true);

		if (!hit.hit)
			continue;

		rm->decals()->spawn(hit.point, hit.normal, size * rng->getFloat(0.65f, 1.4f),
			randomBloodTexture(), _decal_lifetime, DECAL_BLOOD, hit.node);
	}
}

void GoreManager::poolUnder(const irr::core::vector3df& pos, float size)
{
	auto* rm = RenderManager::Get();
	if (!rm || !rm->decals())
		return;

	auto* rng = Engine::Get()->rng();

	const irr::core::vector3df down(0.0f, -1.0f, 0.0f);

	// Several offset drops rather than one disc, so the pool has a ragged edge
	// and follows whatever the floor is actually doing underneath.
	for (int i = 0; i < _pool_decal_count; ++i)
	{
		const irr::core::vector3df offset(
			rng->getFloat(-_pool_spread, _pool_spread),
			0.0f,
			rng->getFloat(-_pool_spread, _pool_spread));

		const irr::core::vector3df start = pos + offset;

		RaycastResultData hit = rm->raycastWorldPosition(start, start + down * _pool_ray_length, true);

		if (!hit.hit)
			continue;

		rm->decals()->spawn(hit.point, hit.normal, size * rng->getFloat(0.6f, 1.25f),
			randomBloodTexture(), _decal_lifetime, DECAL_BLOOD, hit.node);
	}
}

// ---------------------------------------------------------------------------

void GoreManager::wound(const anax::Entity& entity, const DamageContext& ctx, unsigned int damage)
{
	if (goreLevel <= 0)
		return;

	precache();

	const irr::core::vector3df point = ctx.valid ? ctx.point : bodyCentre(entity);

	// Blood leaves the wound back along the incoming shot, which is what the
	// surface normal already describes for a contact hit. Without a context we
	// have no shot to work from, so it goes up.
	irr::core::vector3df out = ctx.valid ? ctx.normal : irr::core::vector3df(0.0f, 1.0f, 0.0f);
	if (out.getLengthSQ() < 0.0001f)
		out.set(0.0f, 1.0f, 0.0f);
	out.normalize();

	const float scale = irr::core::clamp(
		damage / _spray_damage_divisor, _spray_scale_min, _spray_scale_max);

	spray("blood_spray", point, out, scale);

	// Splatter needs a through-direction; an entity-centre fallback has none.
	if (ctx.valid && !ctx.explosive)
	{
		splatterBehind(point, ctx.direction, 0.55f * scale, 3, 0.35f);
	}
}

GORE_TIER GoreManager::kill(const anax::Entity& entity, const DamageContext& ctx,
                            GORE_TIER tier, float severity)
{
	// A burst ratio, which unlike the old overkill figure runs well past 1 for
	// a point-blank shotgun (2.4) or a launcher direct hit (2.0). Capped so the
	// unclamped sizes below (splatter, pool) stay in the range they were tuned at.
	severity = irr::core::clamp(severity, 0.0f, 2.0f);

	if (goreLevel <= 0)
		return tier;

	precache();

	const irr::core::vector3df point = ctx.valid ? ctx.point : bodyCentre(entity);

	irr::core::vector3df out = ctx.valid ? ctx.normal : irr::core::vector3df(0.0f, 1.0f, 0.0f);
	if (out.getLengthSQ() < 0.0001f)
		out.set(0.0f, 1.0f, 0.0f);
	out.normalize();

	// Death spray is bigger than a wound and grows with how hard the kill was.
	const float scale = irr::core::clamp(1.2f + severity, 1.2f, 3.5f);

	spray("blood_spray", point, out, scale);

	if (ctx.valid && !ctx.explosive)
	{
		const int count = (tier >= TIER_MESSY) ? 8 : 5;

		splatterBehind(point, ctx.direction, 0.8f * scale, count, 0.45f);
	}

	// Radial fan on every death, not just gibs — this is what puts blood on the
	// floor around the body and up the nearby walls. Kept floorward (upBias
	// -0.1) for an ordinary death; TIER_GIB re-fans wider below.
	splatterAround(bodyCentre(entity), (tier >= TIER_MESSY) ? 10 : 6,
		0.7f + severity * 0.25f, -0.1f);

	// Pool under the body. Cast from the body rather than the wound so a
	// headshot does not pool halfway up a wall - and DEFERRED, so it goes where
	// the body ends up rather than where it stood (see updatePools). A gibbed
	// body has nowhere to end up, so it pools now.
	if (tier == TIER_GIB || !entity.hasComponent<DescriptorComponent>())
	{
		poolUnder(bodyCentre(entity), 0.9f + severity * 0.5f);
	}
	else
	{
		PendingPool pool;
		pool.entity = entity;
		pool.id     = entity.getComponent<DescriptorComponent>().id;
		pool.size   = 0.9f + severity * 0.5f;
		m_pendingPools.push_back(pool);
	}

	const irr::core::vector3df downrange = ctx.valid
		? ctx.direction : irr::core::vector3df(0.0f, 1.0f, 0.0f);

	if (tier == TIER_GIB)
	{
		// The body is gone this frame — hidden immediately, entity queued for
		// removal. Doing it in this order matters: killEntityByID is deferred to
		// end of frame, so without the visibility change there is a tick where
		// the corpse and its own gibs are both on screen.
		removeBody(entity);

		const irr::core::vector3df centre = bodyCentre(entity);

		// The wet pop. burst() plays its own, and this path does not route
		// through burst(), so there is no double-up.
		if (auto* sm = SoundManager::Get())
		{
			if (auto* snd = sm->sound())
				snd->playRandomized3D(_snd_gib, centre, 0.08f);
		}

		spray("blood_mist", centre, irr::core::vector3df(0.0f, 1.0f, 0.0f),
			irr::core::clamp(1.0f + severity, 1.0f, 3.0f));

		const int count = irr::core::clamp(
			static_cast<int>(gibCount * (0.8f + severity * 0.5f)), 6, 18);

		throwGibs(centre, downrange, count, irr::core::clamp(0.9f + severity * 0.4f, 0.9f, 2.2f));

		// Radial splatter — the body was standing here and now it is not. Full
		// sphere (upBias 1.0) so a gib burst reaches the ceiling too.
		splatterAround(centre, 18, 0.95f, 1.0f);
	}
	else if (tier == TIER_MESSY)
	{
		// The body survives and plays its death animation, but it visibly lost
		// something — a heavy hit just short of the gib threshold, or a blast's
		// outer ring.
		throwGibs(point, downrange, Engine::Get()->rng()->getInt(2, 4), 1.0f);
	}

	return tier;
}

void GoreManager::gib(const anax::Entity& entity, const DamageContext& ctx, float severity)
{
	if (goreLevel <= 0)
		return;

	precache();

	// Centre, not the wound: a corpse burst by a rocket or the tail of a shotgun
	// volley should come apart around the body, not out of one hole.
	const irr::core::vector3df centre = bodyCentre(entity);
	const irr::core::vector3df dir    = ctx.valid ? ctx.direction : irr::core::vector3df(0.0f, 1.0f, 0.0f);

	removeBody(entity);

	burst(centre, dir, irr::core::clamp(1.0f + severity * 0.4f, 1.0f, 2.2f));
}

bool GoreManager::shatter(const anax::Entity& entity, const DamageContext& ctx, float severity)
{
	if (goreLevel < 2)
		return false;

	if (!entity.hasComponent<MeshComponent>())
		return false;

	irr::scene::IAnimatedMeshSceneNode* node = entity.getComponent<MeshComponent>().node;
	if (!node || !node->getMesh())
		return false;

	if (!ensurePool())
		return false;

	precache();

	severity = irr::core::clamp(severity, 0.0f, 2.0f);

	// THIS node's pose. getMesh(-1) would be whichever skeleton skinned the
	// shared CSkinnedMesh last, and a ragdoll's pose is not a frame number at
	// all; getPosedMesh() runs the node's own pose + skin path. A frozen ragdoll
	// has been baked to a static mesh, whose buffers are already posed.
	const bool skinned = node->getMesh()->getMeshType() == irr::scene::EAMT_SKINNED;

	irr::scene::IMesh* posed = node->getPosedMesh();
	if (!posed || posed->getMeshBufferCount() == 0)
		return false;

	node->updateAbsolutePosition();
	const irr::core::matrix4  world = node->getAbsoluteTransformation();
	const irr::core::vector3df scale = world.getScale();
	const irr::core::vector3df rot   = world.getRotationDegrees();

	struct Piece
	{
		irr::scene::SMesh*   mesh = nullptr;
		irr::core::vector3df pos;
		float                clearance = 0.0f;
	};
	// What becomes a gib: each mesh buffer, or -- for a merged model with a
	// .parts table -- each listed triangle range of its single buffer.
	struct Cut
	{
		irr::u32 buffer = 0;
		irr::u32 first  = 0;
		irr::u32 count  = 0;   // 0 = the whole buffer
	};
	std::vector<Cut> cuts;
	{
		const PartTable& table = partTable(entity.getComponent<MeshComponent>().mesh);
		if (!table.parts.empty() && posed->getMeshBufferCount() == 1 &&
		    posed->getMeshBuffer(0)->getIndexCount() == table.total)
		{
			for (const PartRange& r : table.parts)
				cuts.push_back({ 0, r.first, r.count });
		}
		else
		{
			if (!table.parts.empty())
				spdlog::warn("GoreManager: .parts table for '{}' does not match the loaded mesh ({} buffers, {} indices vs {}); one gib per buffer",
				             entity.getComponent<MeshComponent>().mesh, posed->getMeshBufferCount(),
				             posed->getMeshBufferCount() ? posed->getMeshBuffer(0)->getIndexCount() : 0, table.total);
			for (irr::u32 b = 0; b < posed->getMeshBufferCount(); ++b)
				cuts.push_back({ b, 0, 0 });
		}
	}

	std::vector<Piece> pieces;
	pieces.reserve(cuts.size());

	for (const Cut& cut : cuts)
	{
		const irr::u32 b = cut.buffer;
		const irr::scene::IMeshBuffer* src = posed->getMeshBuffer(b);

		irr::core::matrix4 xf;
		if (skinned)
			xf = static_cast<const irr::scene::SSkinMeshBuffer*>(src)->Transformation;

		irr::core::vector3df centre;
		irr::scene::IMeshBuffer* baked = bakePartBuffer(src, xf, cut.first, cut.count, centre);
		if (!baked)
			continue;

		// The NODE's material: the engine sets shader, textures and the
		// metallic fix per node, not on the shared mesh. setMesh() copies it
		// from the buffer onto the gib node.
		baked->getMaterial() = (b < node->getMaterialCount()) ? node->getMaterial(b) : src->getMaterial();

		irr::scene::SMesh* mesh = new irr::scene::SMesh();
		mesh->addMeshBuffer(baked);
		mesh->recalculateBoundingBox();

		// Rests on its thinnest half-extent: a long bone lies flat on the floor
		// instead of sinking to its centre line.
		const irr::core::vector3df ext = baked->getBoundingBox().getExtent() * scale;
		baked->drop();

		Piece piece;
		piece.mesh      = mesh;
		piece.pos       = centre;
		world.transformVect(piece.pos);
		piece.clearance = std::max(_part_min_clear, 0.5f * std::min(ext.X, std::min(ext.Y, ext.Z)));
		pieces.push_back(piece);
	}

	if (pieces.empty())
		return false;

	// The pieces' own average is where the body really is in this pose -- for a
	// crawler that is on the floor, not a metre up at the bounding-box centre.
	irr::core::vector3df centre(0.0f, 0.0f, 0.0f);
	for (const Piece& piece : pieces)
		centre += piece.pos;
	centre /= static_cast<float>(pieces.size());

	irr::core::vector3df downrange = ctx.valid ? ctx.direction : irr::core::vector3df(0.0f, 0.0f, 0.0f);
	if (downrange.getLengthSQ() > 0.0001f)
		downrange.normalize();

	const float power = irr::core::clamp(0.8f + severity * 0.4f, 0.8f, 1.8f);

	auto* rng = Engine::Get()->rng();
	const float now = static_cast<float>(Engine::Get()->getCurrentTime());

	for (Piece& piece : pieces)
	{
		Gib* gib = acquireGib();
		if (!gib || !gib->node)
		{
			piece.mesh->drop();
			continue;
		}

		// Out from the middle of the body, up, and on along the shot.
		irr::core::vector3df out = piece.pos - centre;
		out.Y *= 0.5f;
		if (out.getLengthSQ() < 0.0001f)
			out.set(rng->getFloat(-1.0f, 1.0f), 0.0f, rng->getFloat(-1.0f, 1.0f));
		if (out.getLengthSQ() > 0.0001f)
			out.normalize();

		irr::core::vector3df v = out
			+ irr::core::vector3df(0.0f, rng->getFloat(0.5f, 1.1f), 0.0f)
			+ downrange * 0.8f
			+ irr::core::vector3df(rng->getFloat(-0.35f, 0.35f),
			                       rng->getFloat(-0.15f, 0.25f),
			                       rng->getFloat(-0.35f, 0.35f));
		if (v.getLengthSQ() < 0.0001f)
			v.set(0.0f, 1.0f, 0.0f);
		v.normalize();

		gib->velocity = v * (rng->getFloat(_part_speed_min, _part_speed_max) * power);

		gib->angularVelocity.set(
			rng->getFloat(-_part_spin, _part_spin),
			rng->getFloat(-_part_spin, _part_spin),
			rng->getFloat(-_part_spin, _part_spin));

		gib->rotation       = rot;
		gib->spawnTime      = now;
		gib->lastTrailDecal = now;
		gib->bounceCount    = 0;
		gib->active         = true;
		gib->physicsActive  = true;
		gib->inWater        = WaterBallistics::isSubmerged(piece.pos);
		gib->part           = true;
		gib->clearance      = piece.clearance;

		// The node takes its own reference; ours goes now, so the baked mesh is
		// freed the moment the pooled node is handed a different one.
		gib->node->setMesh(piece.mesh);
		piece.mesh->drop();

		gib->node->setScale(scale);
		gib->node->setPosition(piece.pos);
		gib->node->setRotation(rot);
		gib->node->setVisible(true);
	}

	// Dust and splinters instead of blood: one burst from the middle, a couple
	// off random pieces so it does not read as a single puff.
	if (auto* pm = ParticleManager::Get())
	{
		pm->precache("bone_chips", _asset_psys("bone_chips"));

		for (int k = 0; k < 3; ++k)
		{
			const irr::core::vector3df at = (k == 0)
				? centre
				: pieces[rng->getInt(0, static_cast<int>(pieces.size()) - 1)].pos;

			const uint32_t h = pm->spawn("bone_chips", SPK::Vector3D(at.X, at.Y, at.Z));
			if (h)
			{
				irr::core::vector3df d(rng->getFloat(-0.4f, 0.4f), 1.0f, rng->getFloat(-0.4f, 0.4f));
				pm->setEmitterDirection(h, d.normalize());
			}
		}
	}

	if (auto* sm = SoundManager::Get())
	{
		if (auto* snd = sm->sound())
			snd->playRandomized3D(_snd_bone_break, centre, 0.1f);
	}

	removeBody(entity);
	return true;
}

void GoreManager::removeBody(const anax::Entity& entity)
{
	// Visibility must go through the component. RenderSystem re-applies
	// node->setVisible(render.isVisible) every frame, so hiding the node alone
	// is undone before the frame is ever presented.
	if (entity.hasComponent<RenderComponent>())
		entity.getComponent<RenderComponent>().isVisible = false;

	if (entity.hasComponent<MeshComponent>())
	{
		auto& mesh = entity.getComponent<MeshComponent>();

		mesh.isVisible = false;

		if (mesh.node)
			mesh.node->setVisible(false);
	}

	if (entity.hasComponent<DescriptorComponent>())
	{
		auto& desc = entity.getComponent<DescriptorComponent>();

		desc.isAlive = false;

		WorldManager::Get()->killEntityByID(desc.id);
	}
}

void GoreManager::burst(const irr::core::vector3df& pos,
                        const irr::core::vector3df& dir,
                        float power)
{
	if (goreLevel <= 0)
		return;

	precache();

	irr::core::vector3df d = dir;
	if (d.getLengthSQ() < 0.0001f)
		d.set(0.0f, 1.0f, 0.0f);
	d.normalize();

	if (auto* sm = SoundManager::Get())
	{
		if (auto* snd = sm->sound())
			snd->playRandomized3D(_snd_gib, pos, 0.08f);
	}

	spray("blood_spray", pos, -d, irr::core::clamp(power * 1.5f, 1.0f, 4.0f));
	spray("blood_mist", pos, irr::core::vector3df(0.0f, 1.0f, 0.0f), irr::core::clamp(power, 1.0f, 3.0f));

	poolUnder(pos, 1.0f + power * 0.4f);

	throwGibs(pos, d, irr::core::clamp(static_cast<int>(gibCount * power * 0.8f), 5, 16), power);

	// Radial splatter so floor, walls and ceiling all catch something.
	splatterAround(pos, 16, 0.85f * power, 1.0f);
}
