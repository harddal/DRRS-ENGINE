#include "WeaponEffects.h"

#include "Engine/Engine.h"
#include "Engine/Physics/Cloth/ClothManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/DecalManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/World/WorldManager.h"

#include "../CameraFX.h"
#include "WaterBallistics.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

// Windows.h defines min/max macros; project does not use NOMINMAX
#undef min
#undef max

static const float _shell_gravity = 9.81f;            // units/second^2
static const float _shell_lifetime = 10000.0f;         // ms
static const float _shell_bounce_sound_interval = 150.0f; // ms
static const float _shell_restitution = 0.45f;         // dry bounce energy kept

// Underwater casing tunables. Starting values only -- all live on the console
// (shell_water_*). 0.3 x 9.81 against drag 2.0 is a ~1.5 u/s sink, which reaches
// the floor of swimming_pool.pak's 12-unit pool in ~8 s, inside the 20 s
// underwater lifetime. A gentler sink needs a longer lifetime to match.
static float s_shellWaterGravityScale = 0.3f;
static float s_shellWaterDrag         = 2.0f;     // 1/s
static float s_shellWaterAngularDrag  = 1.5f;     // 1/s
static float s_shellWaterRestitution  = 0.2f;
static float s_shellWaterLifetime     = 20000.0f; // ms

// Fraction of speed a casing KEEPS when it drops into water from outside. Drag
// alone takes ~0.35 s to halve a falling casing's speed, so one arriving at
// 5-8 u/s covered 2-3 units at air speed and read as never slowing at all. The
// surface impact is what really kills the speed, so take it off in one go.
// Not applied to casings ejected underwater -- that would eat the eject kick.
static float s_shellWaterEntryDamp    = 0.3f;

float WeaponEffects::shellWaterGravityScale()                 { return s_shellWaterGravityScale; }
void  WeaponEffects::setShellWaterGravityScale(float scale)   { s_shellWaterGravityScale = std::max(0.0f, scale); }
float WeaponEffects::shellWaterDrag()                         { return s_shellWaterDrag; }
void  WeaponEffects::setShellWaterDrag(float perSecond)       { s_shellWaterDrag = std::max(0.0f, perSecond); }
float WeaponEffects::shellWaterAngularDrag()                  { return s_shellWaterAngularDrag; }
void  WeaponEffects::setShellWaterAngularDrag(float perSecond){ s_shellWaterAngularDrag = std::max(0.0f, perSecond); }
float WeaponEffects::shellWaterRestitution()                  { return s_shellWaterRestitution; }
void  WeaponEffects::setShellWaterRestitution(float r)        { s_shellWaterRestitution = std::max(0.0f, std::min(1.0f, r)); }
float WeaponEffects::shellWaterEntryDamp()                    { return s_shellWaterEntryDamp; }
void  WeaponEffects::setShellWaterEntryDamp(float keep)       { s_shellWaterEntryDamp = std::max(0.0f, std::min(1.0f, keep)); }
float WeaponEffects::shellWaterLifetime()                     { return s_shellWaterLifetime; }
void  WeaponEffects::setShellWaterLifetime(float ms)          { s_shellWaterLifetime = std::max(0.0f, ms); }

void WeaponEffects::init(irr::scene::IAnimatedMeshSceneNode* weaponNode, const WeaponEffectsDesc& desc)
{
	destroy(); // idempotent re-init (editor↔game mode switches)

	m_desc = desc;
	m_weaponNode = weaponNode;

	if (!m_weaponNode)
		return;

	// Resolve the muzzle attachment point once.
	//
	// An EMPTY name ("") asks for the weapon node itself, on purpose and without
	// a warning: a static model with no skeleton (an NPC's rifle) has no joint to
	// name, and spawning twenty of them should not log twenty warnings. The
	// offset used is then muzzleFallbackOffset. nullptr still means "no flash".
	if (m_desc.muzzleJointName)
	{
		m_muzzleNode = (*m_desc.muzzleJointName)
			? m_weaponNode->getJointNode(m_desc.muzzleJointName)
			: nullptr;
		if (!m_muzzleNode)
		{
			if (*m_desc.muzzleJointName)
				spdlog::warn("WeaponEffects: muzzle joint '{}' not found — flash parented to weapon node + offset",
					m_desc.muzzleJointName);
			m_muzzleNode = m_weaponNode;
		}
		createFlashNodes();
		createFlashMeshNodes();
	}

	// Pre-build tracer pool (unit-length planes, Z-scaled per frame)
	if (m_desc.tracerPoolSize > 0)
	{
		auto* geo = RenderManager::Get()->sceneManager()->getGeometryCreator();
		auto* tracerTex = RenderManager::Get()->driver()->getTexture(m_desc.tracerTexture);

		m_tracers.resize(m_desc.tracerPoolSize);
		for (auto& tracer : m_tracers)
		{
			irr::scene::IMesh* planeMesh = geo->createPlaneMesh(
				irr::core::dimension2df(m_desc.tracerWidth, 1.0f), irr::core::dimension2du(1, 1));
			tracer.node = RenderManager::Get()->sceneManager()->addMeshSceneNode(planeMesh);
			planeMesh->drop();
			if (!tracer.node)
				continue;
			tracer.node->grab();   // see destroy()

			tracer.node->setMaterialTexture(0, tracerTex);
			tracer.node->setMaterialFlag(irr::video::EMF_LIGHTING, false);
			tracer.node->setMaterialFlag(irr::video::EMF_ZWRITE_ENABLE, false);
			tracer.node->setMaterialFlag(irr::video::EMF_BACK_FACE_CULLING, false);
			tracer.node->setMaterialFlag(irr::video::EMF_BLEND_OPERATION, true);
			tracer.node->setMaterialType(irr::video::EMT_TRANSPARENT_ADD_COLOR);

			// Vertex color drives additive tint (material colors are ignored)
			irr::scene::IMesh* mesh = tracer.node->getMesh();
			for (irr::u32 b = 0; b < mesh->getMeshBufferCount(); b++)
			{
				irr::scene::IMeshBuffer* buf = mesh->getMeshBuffer(b);
				for (irr::u32 v = 0; v < buf->getVertexCount(); v++)
					static_cast<irr::video::S3DVertex*>(buf->getVertices())[v].Color = m_desc.tracerColor;
				buf->setDirty(irr::scene::EBT_VERTEX);
			}

			tracer.node->setVisible(false);
		}
	}

	// Pre-build shell pool
	if (m_desc.shellPoolSize > 0 && m_desc.shellMesh)
	{
		auto* shellMesh = RenderManager::Get()->sceneManager()->getMesh(m_desc.shellMesh);
		auto* shellTex  = RenderManager::Get()->driver()->getTexture(m_desc.shellTexture);
		auto perpixelMat = ShaderMaterialManager::get("phong_perpixel");

		// Cached so callers can scale a casing to match geometry it stands in for
		if (shellMesh)
			m_shellMeshExtent = shellMesh->getBoundingBox().getExtent();

		m_shells.resize(m_desc.shellPoolSize);
		for (auto& shell : m_shells)
		{
			shell.node = RenderManager::Get()->sceneManager()->addMeshSceneNode(shellMesh);
			if (!shell.node)
				continue;
			shell.node->grab();    // see destroy()

			shell.node->setMaterialTexture(0, shellTex);
			shell.node->setMaterialFlag(irr::video::EMF_BILINEAR_FILTER, true);
			shell.node->setMaterialFlag(irr::video::EMF_TRILINEAR_FILTER, true);
			shell.node->setScale(irr::core::vector3df(m_desc.shellScale, m_desc.shellScale, m_desc.shellScale));
			if (perpixelMat != irr::video::EMT_SOLID)
				shell.node->setMaterialType(perpixelMat);
			shell.node->setVisible(false);
		}
	}
}

void WeaponEffects::createFlashNodes()
{
	if (m_flashNode || !m_muzzleNode)
		return;

	// Local to whichever node the flash is parented to. Note the billboard's SIZE
	// is world space regardless — CBillboardSceneNode builds its quad from
	// getAbsolutePosition() and Size against the camera basis, never the parent
	// scale — so only the position here inherits the viewmodel's scale.
	const irr::core::vector3df offset = activeMuzzleOffset();

	m_flashNode = RenderManager::Get()->sceneManager()->addBillboardSceneNode(
		m_muzzleNode,
		irr::core::dimension2df(m_desc.flashSize, m_desc.flashSize),
		offset);

	if (m_flashNode)
	{
		m_flashNode->grab();   // see destroy()
		m_flashNode->setMaterialFlag(irr::video::EMF_LIGHTING, false);
		m_flashNode->setMaterialFlag(irr::video::EMF_ZWRITE_ENABLE, false);
		m_flashNode->setMaterialFlag(irr::video::EMF_BLEND_OPERATION, true);
		m_flashNode->setMaterialType(m_desc.flashMaterial);

		auto* starTex = RenderManager::Get()->driver()->getTexture(m_desc.flashTexture);
		m_flashNode->setMaterialTexture(0, starTex);
		m_flashNode->setColor(m_desc.flashColor);
		m_flashNode->setVisible(false);

		// Composite onto the tonemapped LDR backbuffer so additive blending is
		// not crushed by the tonemap S-curve (previously only the pistol did this).
		RenderManager::Get()->registerLDREffectNode(m_flashNode);
	}

	if (m_desc.flashLight)
	{
		m_flashLight = RenderManager::Get()->sceneManager()->addLightSceneNode(
			m_muzzleNode, offset, m_desc.lightColor, m_desc.lightRadius);
		if (m_flashLight)
		{
			m_flashLight->grab();   // see destroy()
			m_flashLight->setVisible(false);
		}
	}
}

// One mesh flash node per desc.flashMeshes entry. The source geometry is
// copied, flattened into a single S3DVertex buffer and NORMALISED so the
// descriptor's numbers mean the same thing for any flash asset:
//   apex at the origin, opening along -Z, exactly 1 unit across the mouth,
//   length kept in the asset's own proportion.
// The bore axis is found rather than assumed. A flash fans out from an apex
// at (or near) its origin, so its bounding box is centred ON the origin
// across the bore and pushed OFF it along the bore; the axis with the largest
// centre-offset-to-extent ratio is the bore, and the sign of that offset is
// the direction it opens in.
//
// Additive (ADD_COLOR, GL_ONE / GL_ONE_MINUS_SRC_COLOR) because the flash
// textures have black backgrounds: black adds nothing, so there is no alpha
// sorting against the gun or other effects to get wrong. That blend ignores
// alpha and material colours, so brightness lives in the vertex colours —
// hence a private mesh per node, and EHM_NEVER so the per-frame write costs
// nothing to upload.
void WeaponEffects::createFlashMeshNodes()
{
	if (!m_muzzleNode || m_desc.flashMeshCount <= 0 || !m_flashMeshNodes.empty())
		return;

	auto* smgr   = RenderManager::Get()->sceneManager();
	auto* driver = RenderManager::Get()->driver();
	const int count = std::min(m_desc.flashMeshCount, (int)WeaponEffectsDesc::kMaxFlashMeshes);

	for (int i = 0; i < count; ++i)
	{
		const char* path = m_desc.flashMeshes[i];
		if (!path || !*path)
			continue;

		// loadMesh, not smgr->getMesh(): the scene manager has no glTF loader
		// registered — .glb goes through RenderManager's GltfImport/Assimp pair.
		irr::scene::IAnimatedMesh* src = RenderManager::Get()->loadMesh(path);
		irr::scene::IMesh* srcMesh = src ? src->getMesh(0) : nullptr;
		if (!srcMesh || srcMesh->getMeshBufferCount() == 0)
		{
			spdlog::warn("WeaponEffects: flash mesh '{}' failed to load", path);
			continue;
		}
		const bool skinned = src->getMeshType() == irr::scene::EAMT_SKINNED;

		// --- Flatten ----------------------------------------------------------
		std::vector<irr::core::vector3df> pos;
		std::vector<irr::core::vector2df> uv;
		std::vector<irr::u32> idx;
		for (irr::u32 b = 0; b < srcMesh->getMeshBufferCount(); ++b)
		{
			irr::scene::IMeshBuffer* mb = srcMesh->getMeshBuffer(b);
			const irr::u32 base = (irr::u32)pos.size();
			for (irr::u32 v = 0; v < mb->getVertexCount(); ++v)
			{
				irr::core::vector3df p = mb->getPosition(v);
				// GltfImport bakes static node transforms into the vertices, so
				// this is identity for a static flash — applied anyway so a
				// rigidly-animated source cannot land at its bind pose.
				if (skinned)
					static_cast<irr::scene::SSkinMeshBuffer*>(mb)->Transformation.transformVect(p);
				pos.push_back(p);
				uv.push_back(mb->getTCoords(v));
			}
			if (mb->getIndexType() == irr::video::EIT_32BIT)
			{
				const irr::u32* ind = reinterpret_cast<const irr::u32*>(mb->getIndices());
				for (irr::u32 k = 0; k < mb->getIndexCount(); ++k) idx.push_back(base + ind[k]);
			}
			else
			{
				const irr::u16* ind = mb->getIndices();
				for (irr::u32 k = 0; k < mb->getIndexCount(); ++k) idx.push_back(base + ind[k]);
			}
		}
		if (pos.empty() || pos.size() > 65535)
		{
			spdlog::warn("WeaponEffects: flash mesh '{}' has {} vertices — skipped", path, pos.size());
			continue;
		}

		// --- Normalise --------------------------------------------------------
		irr::core::aabbox3df box(pos[0]);
		for (const auto& p : pos) box.addInternalPoint(p);
		const irr::core::vector3df c = box.getCenter();
		const irr::core::vector3df e = box.getExtent();
		const float cv[3] = { c.X, c.Y, c.Z };
		const float ev[3] = { e.X, e.Y, e.Z };

		int bore = 2;
		float best = -1.0f;
		for (int k = 0; k < 3; ++k)
		{
			const float r = std::fabs(cv[k]) / std::max(ev[k], 1.0e-6f);
			if (r > best) { best = r; bore = k; }
		}
		const float dir = (cv[bore] < 0.0f) ? -1.0f : 1.0f;
		const int a = (bore + 1) % 3, b = (bore + 2) % 3;
		const float width = std::max(std::max(ev[a], ev[b]), 1.0e-6f);

		float nearEnd = 1.0e30f;
		for (const auto& p : pos)
		{
			const float pv[3] = { p.X, p.Y, p.Z };
			nearEnd = std::min(nearEnd, pv[bore] * dir);
		}

		auto* buf = new irr::scene::SMeshBuffer();
		buf->Vertices.reallocate((irr::u32)pos.size());
		for (size_t v = 0; v < pos.size(); ++v)
		{
			const float pv[3] = { pos[v].X, pos[v].Y, pos[v].Z };
			const irr::core::vector3df np(
				(pv[a] - cv[a]) / width,
				(pv[b] - cv[b]) / width,
				-(pv[bore] * dir - nearEnd) / width);
			buf->Vertices.push_back(irr::video::S3DVertex(
				np, irr::core::vector3df(0.0f, 0.0f, -1.0f), m_desc.flashMeshColor, uv[v]));
		}
		buf->Indices.reallocate((irr::u32)idx.size());
		for (irr::u32 k : idx)
			buf->Indices.push_back((irr::u16)k);
		buf->recalculateBoundingBox();
		buf->setHardwareMappingHint(irr::scene::EHM_NEVER);

		auto* mesh = new irr::scene::SMesh();
		mesh->addMeshBuffer(buf);
		buf->drop();
		mesh->recalculateBoundingBox();

		irr::scene::IMeshSceneNode* node =
			smgr->addMeshSceneNode(mesh, m_muzzleNode, -1, activeMuzzleOffset());
		mesh->drop();
		if (!node)
			continue;

		node->grab();   // see destroy()
		node->setAutomaticCulling(irr::scene::EAC_OFF);
		node->setMaterialFlag(irr::video::EMF_LIGHTING, false);
		node->setMaterialFlag(irr::video::EMF_ZWRITE_ENABLE, false);
		node->setMaterialFlag(irr::video::EMF_BACK_FACE_CULLING, false); // seen from inside AND out
		node->setMaterialFlag(irr::video::EMF_FOG_ENABLE, false);
		node->setMaterialFlag(irr::video::EMF_BLEND_OPERATION, true);
		node->setMaterialType(irr::video::EMT_TRANSPARENT_ADD_COLOR);

		const char* texPath = m_desc.flashMeshTextures[i];
		irr::video::ITexture* tex = (texPath && *texPath) ? driver->getTexture(texPath) : nullptr;
		if (!tex)
			spdlog::warn("WeaponEffects: flash mesh texture '{}' not found", texPath ? texPath : "(null)");
		node->setMaterialTexture(0, tex);
		node->setVisible(false);

		// Same reason as the billboard: drawn onto the tonemapped LDR backbuffer,
		// so the sRGB flash texture is not double-encoded and additive blending
		// is not crushed by the tonemap curve.
		RenderManager::Get()->registerLDREffectNode(node);
		m_flashMeshNodes.push_back(node);
	}
}

void WeaponEffects::setFlashMeshBrightness(irr::scene::IMeshSceneNode* node, float brightness)
{
	if (!node || !node->getMesh())
		return;
	brightness = std::max(0.0f, std::min(1.0f, brightness));
	const irr::video::SColor& tint = m_desc.flashMeshColor;
	const irr::video::SColor c(255,
		(irr::u32)(tint.getRed()   * brightness),
		(irr::u32)(tint.getGreen() * brightness),
		(irr::u32)(tint.getBlue()  * brightness));

	irr::scene::IMeshBuffer* mb = node->getMesh()->getMeshBuffer(0);
	auto* v = static_cast<irr::video::S3DVertex*>(mb->getVertices());
	for (irr::u32 i = 0; i < mb->getVertexCount(); ++i)
		v[i].Color = c;
	mb->setDirty(irr::scene::EBT_VERTEX);
}

void WeaponEffects::destroy()
{
	m_shellMeshExtent = irr::core::vector3df(0.0f, 0.0f, 0.0f);

	for (auto* node : m_flashMeshNodes)
	{
		RenderManager::Get()->unregisterLDREffectNode(node);
		node->remove();
		node->drop();
	}
	m_flashMeshNodes.clear();
	m_flashMeshLit       = -1;
	m_flashMeshTime      = 1.0e9f;
	m_flashMeshCountdown = 1;

	// EVERY NODE HERE IS GRABBED AT CREATION, so remove() + drop() is safe in
	// any teardown order. A plain remove() is not: the flash hangs off the
	// weapon node (and, for an NPC, the weapon hangs off the character), and on
	// a scene clear the scene graph can free those parents -- and every root-
	// level tracer and casing -- before the owner gets round to calling this.
	// remove() on a node someone else already freed is a use-after-free that
	// only crashes when the block has been reused (the turret's open AV has the
	// same shape). With our own reference the node outlives its parent: the dying
	// parent merely unlinks it, remove() is then a no-op, and drop() frees it.
	if (m_flashNode)
	{
		RenderManager::Get()->unregisterLDREffectNode(m_flashNode);
		m_flashNode->remove();
		m_flashNode->drop();
		m_flashNode = nullptr;
	}
	if (m_flashLight)
	{
		m_flashLight->remove();
		m_flashLight->drop();
		m_flashLight = nullptr;
	}

	for (auto& tracer : m_tracers)
		if (tracer.node) { tracer.node->remove(); tracer.node->drop(); tracer.node = nullptr; }
	m_tracers.clear();

	for (auto& shell : m_shells)
		if (shell.node) { shell.node->remove(); shell.node->drop(); shell.node = nullptr; }
	m_shells.clear();

	for (auto& light : m_explosionLights)
		if (light.node) { light.node->remove(); light.node->drop(); light.node = nullptr; }
	m_explosionLights.clear();

	m_weaponNode = nullptr;
	m_muzzleNode = nullptr;
	m_flashTime = 1.0e9f;
	m_shotCounter = 0;
}

void WeaponEffects::update(float dt)
{
	updateFlash(dt);
	updateFlashMesh(dt);
	updateTracers(dt);
	updateShells(dt);
	updateExplosionLights(dt);
}

// --- Muzzle flash -----------------------------------------------------------

void WeaponEffects::muzzleFlash()
{
	if (!m_flashNode || !m_weaponNode)
		return;

	// Sync hierarchy so the flash appears at this frame's muzzle position
	m_weaponNode->updateAbsolutePosition();
	m_muzzleNode->updateAbsolutePosition();

	// Per-shot variation: size ±variance, texture rolled to a random angle
	float size = m_desc.flashSize *
		(1.0f + Engine::Get()->rng()->getFloat(-m_desc.flashSizeVariance, m_desc.flashSizeVariance));
	m_flashNode->setSize(irr::core::dimension2df(size, size));

	float roll = Engine::Get()->rng()->getFloat(0.0f, 2.0f * 3.14159265f);
	m_flashNode->getMaterial(0).getTextureMatrix(0).setTextureRotationCenter(roll);

	m_flashNode->setColor(m_desc.flashColor);
	m_flashNode->setVisible(true);
	m_flashNode->updateAbsolutePosition();

	if (m_flashLight)
	{
		m_flashLight->setVisible(true);
		m_flashLight->updateAbsolutePosition();
	}

	m_flashTime = 0.0f;

	// Mesh flash on top, every flashMeshGapMin..Max shots.
	if (!m_flashMeshNodes.empty() && --m_flashMeshCountdown <= 0)
	{
		auto* rng = Engine::Get()->rng();
		const int gapMin = std::max(1, m_desc.flashMeshGapMin);
		m_flashMeshCountdown = rng->getInt(gapMin, std::max(gapMin, m_desc.flashMeshGapMax));

		if (m_flashMeshLit >= 0)
			m_flashMeshNodes[m_flashMeshLit]->setVisible(false);
		m_flashMeshLit = rng->getInt(0, (int)m_flashMeshNodes.size() - 1);
		irr::scene::IMeshSceneNode* node = m_flashMeshNodes[m_flashMeshLit];

		// Roll about the bore first, then any per-weapon re-aim. matrix4's
		// operator* applies the RIGHT operand first.
		irr::core::matrix4 orient, roll;
		orient.setRotationDegrees(m_desc.flashMeshRotation);
		roll.setRotationDegrees(irr::core::vector3df(0.0f, 0.0f, rng->getFloat(0.0f, 360.0f)));
		node->setRotation((orient * roll).getRotationDegrees());

		// flashMeshSize is in WORLD units, but the node inherits the muzzle
		// joint's scale (the viewmodel's model-units-to-world factor), so divide
		// that back out. Uniform scale assumed — true of every viewmodel here.
		const irr::core::matrix4& pa = m_muzzleNode->getAbsoluteTransformation();
		float parentScale = irr::core::vector3df(pa[0], pa[1], pa[2]).getLength();
		if (parentScale < 1.0e-6f)
			parentScale = 1.0f;
		const float s = m_desc.flashMeshSize / parentScale *
			(1.0f + rng->getFloat(-m_desc.flashMeshSizeVariance, m_desc.flashMeshSizeVariance));
		node->setScale(irr::core::vector3df(s, s, s * m_desc.flashMeshStretch));

		setFlashMeshBrightness(node, 1.0f);
		node->setVisible(true);
		node->updateAbsolutePosition();
		m_flashMeshTime = 0.0f;
	}
}

void WeaponEffects::updateFlashMesh(float dt)
{
	if (m_flashMeshLit < 0 || m_flashMeshLit >= (int)m_flashMeshNodes.size())
		return;

	irr::scene::IMeshSceneNode* node = m_flashMeshNodes[m_flashMeshLit];
	m_flashMeshTime += dt;
	if (m_flashMeshTime >= m_desc.flashMeshDuration)
	{
		node->setVisible(false);
		m_flashMeshLit = -1;
		return;
	}

	// Same curve as the billboard: full-bright for the first 30%, then a
	// quadratic falloff. Written into the vertex colours — see createFlashMeshNodes().
	const float t = m_flashMeshTime / m_desc.flashMeshDuration;
	float brightness = (t < 0.3f) ? 1.0f : 1.0f - ((t - 0.3f) / 0.7f);
	brightness *= brightness;
	setFlashMeshBrightness(node, brightness);
}

void WeaponEffects::updateFlash(float dt)
{
	if (!m_flashNode || m_flashTime >= m_desc.flashDuration)
		return;

	m_flashTime += dt;

	if (m_flashTime >= m_desc.flashDuration)
	{
		m_flashNode->setVisible(false);
		if (m_flashLight)
			m_flashLight->setVisible(false);
		return;
	}

	// Two-stage fade: hot and full-bright for the first 30%, quadratic falloff after
	float t = m_flashTime / m_desc.flashDuration;
	float brightness = (t < 0.3f) ? 1.0f : 1.0f - ((t - 0.3f) / 0.7f);
	brightness *= brightness;

	irr::video::SColor c = m_desc.flashColor;
	c.setAlpha((irr::u32)(brightness * 255.0f));
	m_flashNode->setColor(c);
}

// --- Tracers ------------------------------------------------------------------

void WeaponEffects::spawnTracer(const irr::core::vector3df& start, const irr::core::vector3df& end)
{
	if (m_tracers.empty())
		return;

	m_shotCounter++;
	if (m_desc.tracerFrequency > 1 && (m_shotCounter % m_desc.tracerFrequency) != 0)
		return;

	irr::core::vector3df dir = end - start;
	float distance = dir.getLength();
	if (distance < 0.1f)
		return;
	dir /= distance;

	// Find a free pool slot
	Tracer* tracer = nullptr;
	for (auto& t : m_tracers)
		if (!t.active && t.node) { tracer = &t; break; }
	if (!tracer)
		return; // pool exhausted, skip

	tracer->start    = start;
	tracer->dir      = dir;
	tracer->distance = distance;
	tracer->traveled = 0.0f;
	tracer->active   = true;

	// Align the plane's Z axis with the flight direction
	irr::core::vector3df rotation;
	rotation.Y = atan2f(dir.X, dir.Z) * (180.0f / 3.14159265f);
	rotation.X = -asinf(irr::core::clamp(dir.Y, -1.0f, 1.0f)) * (180.0f / 3.14159265f);
	rotation.Z = 0.0f;
	tracer->node->setRotation(rotation);

	// Position/scale set in updateTracers this frame
	tracer->node->setVisible(true);
}

void WeaponEffects::updateTracers(float dt)
{
	float dt_s = dt * 0.001f;

	for (auto& tracer : m_tracers)
	{
		if (!tracer.active || !tracer.node)
			continue;

		tracer.traveled += m_desc.tracerSpeed * dt_s;

		if (tracer.traveled >= tracer.distance)
		{
			tracer.active = false;
			tracer.node->setVisible(false);
			continue;
		}

		// Clip the visible segment so it never pokes past the impact point
		float visibleLen = std::min(m_desc.tracerSegmentLength, tracer.distance - tracer.traveled);
		tracer.node->setScale(irr::core::vector3df(1.0f, 1.0f, visibleLen));
		tracer.node->setPosition(tracer.start + tracer.dir * (tracer.traveled + visibleLen * 0.5f));
	}
}

// --- Shell casings ------------------------------------------------------------

irr::core::vector3df& WeaponEffects::activeMuzzleOffset()
{
	return (m_muzzleNode && m_muzzleNode == m_weaponNode)
		? m_desc.muzzleFallbackOffset
		: m_desc.muzzleJointOffset;
}

irr::core::vector3df WeaponEffects::muzzleWorldPosition()
{
	if (!m_muzzleNode)
		return irr::core::vector3df(0.0f, 0.0f, 0.0f);

	m_muzzleNode->updateAbsolutePosition();

	irr::core::vector3df world = activeMuzzleOffset();
	m_muzzleNode->getAbsoluteTransformation().transformVect(world);

	return world;
}

void WeaponEffects::applyMuzzleOffset()
{
	const irr::core::vector3df& offset = activeMuzzleOffset();

	if (m_flashNode)
		m_flashNode->setPosition(offset);
	if (m_flashLight)
		m_flashLight->setPosition(offset);
	for (auto* node : m_flashMeshNodes)
		node->setPosition(offset);
}

const irr::core::vector3df& WeaponEffects::shellMeshExtent() const
{
	return m_shellMeshExtent;
}

WeaponEffects::Shell* WeaponEffects::acquireShell()
{
	for (auto& s : m_shells)
		if (!s.active && s.node)
			return &s;

	return nullptr; // pool exhausted
}

bool WeaponEffects::spawnShellAt(const irr::core::vector3df& position,
                                 const irr::core::vector3df& rotation,
                                 const irr::core::vector3df& velocity,
                                 const irr::core::vector3df& scale)
{
	Shell* shell = acquireShell();
	if (!shell)
		return false;

	shell->node->setScale(scale);
	shell->node->setPosition(position);
	shell->rotation = rotation;
	shell->node->setRotation(rotation);
	shell->velocity = velocity;
	shell->angularVelocity = irr::core::vector3df(
		Engine::Get()->rng()->getFloat(-300.0f, 300.0f),
		Engine::Get()->rng()->getFloat(-300.0f, 300.0f),
		Engine::Get()->rng()->getFloat(-300.0f, 300.0f));
	shell->spawnTime     = static_cast<float>(Engine::Get()->getCurrentTime());
	shell->active        = true;
	shell->physicsActive = true;
	shell->enteredWater  = false;
	shell->inWater       = WaterBallistics::isSubmerged(position); // born underwater: no entry damp
	shell->bounceCount   = 0;
	shell->node->setVisible(true);

	return true;
}

void WeaponEffects::ejectShell()
{
	if (m_shells.empty() || !m_weaponNode)
		return;

	// Find a free pool slot
	Shell* shell = acquireShell();
	if (!shell)
		return; // pool exhausted, skip

	// Camera basis for eject direction + shell orientation
	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	if (!player.isValid() || !player.hasComponent<CameraComponent>())
		return;

	auto& camera = player.getComponent<CameraComponent>();
	camera.camera->updateAbsolutePosition();
	m_weaponNode->updateAbsolutePosition();
	m_weaponNode->animateJoints();

	irr::core::vector3df target  = camera.camera->getTarget();
	irr::core::vector3df camPos  = camera.camera->getAbsolutePosition();
	irr::core::vector3df forward = (target - camPos).normalize();

	irr::core::vector3df worldUp(0, 1, 0);
	irr::core::vector3df right   = forward.crossProduct(worldUp).normalize();
	irr::core::vector3df localUp = right.crossProduct(forward).normalize();

	// Eject position: named joint, or an offset port relative to the weapon.
	// Note: forward.cross(worldUp) points LEFT in Irrlicht's left-handed system,
	// so -right is the actual rightward direction.
	irr::core::vector3df ejectPosition;
	if (m_desc.shellEjectJoint)
	{
		irr::scene::IBoneSceneNode* ejectBone = m_weaponNode->getJointNode(m_desc.shellEjectJoint);
		if (!ejectBone)
		{
			spdlog::warn("WeaponEffects: eject joint '{}' not found — cannot eject shell", m_desc.shellEjectJoint);
			return;
		}
		ejectBone->updateAbsolutePosition();
		ejectPosition = ejectBone->getAbsolutePosition()
			+ irr::core::vector3df(0.0f, Engine::Get()->rng()->getFloat(-0.1f, 0.1f), 0.0f);
	}
	else
	{
		ejectPosition = m_weaponNode->getAbsolutePosition()
			+ (-right)  * m_desc.shellEjectOffset.X
			+ localUp   * m_desc.shellEjectOffset.Y
			+ forward   * m_desc.shellEjectOffset.Z;
	}

	irr::core::vector3df randomOffset(
		Engine::Get()->rng()->getFloat(-0.3f, 0.3f),
		Engine::Get()->rng()->getFloat(-0.3f, 0.3f),
		Engine::Get()->rng()->getFloat(-0.3f, 0.3f));
	irr::core::vector3df ejectionDir = (-right + localUp + randomOffset).normalize();
	float randomSpeed = m_desc.shellSpeed * Engine::Get()->rng()->getFloat(0.75f, 1.25f);

	// Orient shell to match camera yaw/pitch
	float yaw   = atan2f(forward.X, forward.Z) * (180.0f / 3.14159265f);
	float pitch = asinf(irr::core::clamp(forward.Y, -1.0f, 1.0f)) * (180.0f / 3.14159265f);

	shell->node->setPosition(ejectPosition);
	shell->rotation = irr::core::vector3df(-pitch, yaw, 0.0f);
	shell->node->setRotation(shell->rotation);
	shell->velocity = ejectionDir * randomSpeed;
	shell->angularVelocity = irr::core::vector3df(
		Engine::Get()->rng()->getFloat(-300.0f, 300.0f),
		Engine::Get()->rng()->getFloat(-300.0f, 300.0f),
		Engine::Get()->rng()->getFloat(-300.0f, 300.0f));
	shell->spawnTime     = static_cast<float>(Engine::Get()->getCurrentTime());
	shell->active        = true;
	shell->physicsActive = true;
	shell->enteredWater  = false;
	shell->inWater       = WaterBallistics::isSubmerged(ejectPosition); // born underwater: no entry damp
	shell->bounceCount   = 0;
	shell->node->setVisible(true);
}

void WeaponEffects::updateShells(float dt)
{
	if (m_shells.empty())
		return;

	const float dt_s = dt * 0.001f;
	const float currentTime = static_cast<float>(Engine::Get()->getCurrentTime());

	for (auto& shell : m_shells)
	{
		if (!shell.active || !shell.node)
			continue;

		// Lifetime expiry — return slot to pool. A casing that has been in water
		// sinks slowly, so it gets the longer underwater lifetime or it would
		// vanish partway down a deep pool.
		const float lifetime = shell.enteredWater ? s_shellWaterLifetime : _shell_lifetime;
		if (currentTime - shell.spawnTime >= lifetime)
		{
			shell.active = false;
			shell.node->setVisible(false);
			continue;
		}

		if (!shell.physicsActive)
			continue;

		irr::core::vector3df pos = shell.node->getPosition();

		const bool submerged = WaterBallistics::isSubmerged(pos);
		if (submerged)
			shell.enteredWater = true;

		// Dropped in from outside this step: the surface impact takes most of the
		// speed off at once. Fires again on re-entry if a casing pops back out.
		if (submerged && !shell.inWater)
		{
			shell.velocity        *= s_shellWaterEntryDamp;
			shell.angularVelocity *= s_shellWaterEntryDamp;
		}
		shell.inWater = submerged;

		// Gravity
		shell.velocity.Y -= (submerged ? _shell_gravity * s_shellWaterGravityScale : _shell_gravity) * dt_s;

		// Water drag. exp() rather than (1 - k*dt) so it cannot overshoot and
		// reverse the shell on a long step.
		if (submerged)
		{
			shell.velocity        *= std::exp(-s_shellWaterDrag * dt_s);
			shell.angularVelocity *= std::exp(-s_shellWaterAngularDrag * dt_s);
		}

		irr::core::vector3df newPos = pos + shell.velocity * dt_s;

		// Cast ray along direction of travel — detects floors, walls, ceilings, ramps
		float speed = shell.velocity.getLength();
		if (speed > 0.001f)
		{
			irr::core::vector3df travelDir = shell.velocity / speed;
			irr::core::vector3df rayEnd    = newPos + travelDir * 0.1f;
			RaycastResultData hit = RenderManager::Get()->raycastWorldPosition(pos, rayEnd, true);

			// The water entity carries a triangle selector, so its faces show up
			// here like any wall. Bouncing off them left casings floating on the
			// surface. Re-cast from just past each water face instead of simply
			// ignoring it: the volume is a closed box, and its floor face usually
			// sits flush with the real pool floor, so dropping the hit outright
			// would tunnel the casing straight through that floor.
			for (int skip = 0; skip < 4 && hit.hit && WaterBallistics::isWaterNode(hit.node); ++skip)
			{
				const irr::core::vector3df from = hit.point + travelDir * 0.01f;
				if ((rayEnd - from).dotProduct(travelDir) <= 0.0f)
				{
					hit.hit = false; // the face was the last thing on the segment
					break;
				}
				hit = RenderManager::Get()->raycastWorldPosition(from, rayEnd, true);
			}
			if (hit.hit && WaterBallistics::isWaterNode(hit.node))
				hit.hit = false;

			if (hit.hit)
			{
				// Reflect velocity off surface normal: v' = v - 2(v·n)n
				irr::core::vector3df n = hit.normal;
				float dot = shell.velocity.dotProduct(n);
				const float restitution = submerged ? s_shellWaterRestitution : _shell_restitution;
				shell.velocity = (shell.velocity - n * (2.0f * dot)) * restitution;
				shell.angularVelocity *= 0.5f;

				// Place shell just off the surface so it doesn't tunnel next frame
				newPos = hit.point + n * 0.05f;

				// Bounce sound — throttled so rapid shell cascades don't stack up
				if (shell.bounceCount < 2 && (currentTime - m_lastShellBounceSound) >= _shell_bounce_sound_interval)
				{
					SoundManager::Get()->sound()->playRandomized3D(
						m_desc.shellBounceSoundBase, shell.node->getPosition(), 0.08f, 0, 0.5f);
					m_lastShellBounceSound = currentTime;
				}

				shell.bounceCount++;

				// After 3 bounces the shell has settled — stop simulating
				if (shell.bounceCount >= 3)
				{
					shell.physicsActive = false;
					shell.velocity = irr::core::vector3df(0, 0, 0);
				}
			}
		}

		shell.node->setPosition(newPos);

		// Spin
		shell.rotation += shell.angularVelocity * dt_s;
		shell.node->setRotation(shell.rotation);
	}
}

// --- Explosions ------------------------------------------------------------------

void WeaponEffects::explosionAt(const irr::core::vector3df& pos,
	irr::video::SColorf lightColor, float lightRadius,
	float shakePeak, float shakeMaxDist, float shakeDurMs,
	const irr::core::vector3df& surfaceNormal)
{
	// --- Cloth: thrown about and torn ----------------------------------------
	// Every weapon's detonation comes through here, so this is the one place
	// blasts reach cloth. Splash radii run about half the light radius
	// (rocket 5 / 9, grenade 4 / 9, launcher 4 / ~5-9).
	{
		float clothRadius = lightRadius * 0.5f;
		if (clothRadius < 1.5f) clothRadius = 1.5f;
		if (clothRadius > 6.0f) clothRadius = 6.0f;
		ClothManager::get().explode(pos, clothRadius);
	}

	// --- Light flash: lazily grown pool (explosions can overlap) -------------
	ExplosionLight* slot = nullptr;
	for (auto& l : m_explosionLights)
		if (!l.active) { slot = &l; break; }
	if (!slot && m_explosionLights.size() < 4)
	{
		m_explosionLights.emplace_back();
		slot = &m_explosionLights.back();
	}
	if (slot)
	{
		if (!slot->node)
		{
			slot->node = RenderManager::Get()->sceneManager()->addLightSceneNode(
				nullptr, pos, lightColor, lightRadius);
			if (slot->node)
				slot->node->grab();   // see destroy()
		}
		if (slot->node)
		{
			// Lift slightly so a ground burst lights the floor around the crater
			slot->node->setPosition(pos + irr::core::vector3df(0.0f, 0.5f, 0.0f));
			slot->node->setRadius(lightRadius);
			slot->node->getLightData().DiffuseColor = lightColor;
			slot->node->setVisible(true);
			slot->color    = lightColor;
			slot->time     = 0.0f;
			slot->duration = 150.0f;
			slot->active   = true;
		}
	}

	// --- Scorch decal ---------------------------------------------------------
	{
		const char* scorchTexture = "content/texture/decal/scorch/Burn Mark 4.png";
		const float scorchSize = 2.8f;

		if (surfaceNormal.getLengthSQ() > 0.5f)
		{
			// Contact detonation: 'pos' is on the impact surface — project the
			// scorch along its normal (works on walls and ceilings too)
			RenderManager::Get()->decals()->spawn(pos, surfaceNormal, scorchSize, scorchTexture);
		}
		else
		{
			// Timer/airburst detonation: probe for a floor below (may find nothing)
			RaycastResultData ground = RenderManager::Get()->raycastWorldPosition(
				pos + irr::core::vector3df(0.0f, 0.5f, 0.0f),
				pos - irr::core::vector3df(0.0f, 2.5f, 0.0f),
				true);
			if (ground.hit)
				RenderManager::Get()->decals()->spawn(ground.point, ground.normal, scorchSize, scorchTexture,
					60.0f, DECAL_GENERIC, ground.node);
		}
	}

	// --- Lingering smoke (asset-gated: drop in explosion_smoke.psys to enable) ---
	{
		// 0 means the .psys is genuinely absent — latch that and stop asking.
		// Anything else re-precaches on every explosion: Engine::clearScene()
		// wipes ParticleManager's effect table on every editor<->game switch, and
		// precache() is a no-op on a name it already holds. Latching SUCCESS (the
		// old `s_smokeAvailable < 0` test) left the smoke registered for the first
		// game session only, then silently gone for the rest of the process.
		static int s_smokeAvailable = -1; // -1 unknown, 0 missing, 1 ok
		if (s_smokeAvailable != 0)
			s_smokeAvailable = ParticleManager::Get()->precache("explosion_smoke", _asset_psys("explosion_smoke")) ? 1 : 0;
		if (s_smokeAvailable == 1)
			ParticleManager::Get()->spawn("explosion_smoke", SPK::IRR::irr2spk(pos));
	}

	// --- Proximity camera feedback: shake + directional shove + FOV crunch ----
	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	if (!player.isValid() || !player.hasComponent<TransformComponent>() || !player.hasComponent<CameraComponent>())
		return;

	irr::core::vector3df playerPos = player.getComponent<TransformComponent>().getPosition();
	float dist = (pos - playerPos).getLength();
	float proximity = std::max(0.0f, 1.0f - dist / shakeMaxDist);
	if (proximity <= 0.05f)
		return;

	g_CameraFX.addShake(proximity * shakePeak, shakeDurMs);
	g_CameraFX.addFovKick(-3.0f * proximity); // crunch-in

	// Directional shove — head snaps away from the blast
	auto& camera = player.getComponent<CameraComponent>();
	irr::core::vector3df camPos  = camera.camera->getAbsolutePosition();
	irr::core::vector3df forward = (camera.camera->getTarget() - camPos).normalize();
	irr::core::vector3df toBlast = pos - camPos;
	if (toBlast.getLength() > 0.001f)
	{
		toBlast.normalize();
		// forward × worldUp points LEFT in Irrlicht's left-handed system
		irr::core::vector3df left = forward.crossProduct(irr::core::vector3df(0, 1, 0)).normalize();
		float lateralRight = -toBlast.dotProduct(left);          // + = blast to the right
		float yawShove = -lateralRight * 1.5f * proximity;       // yaw away from it
		g_CameraFX.addRecoil(-2.0f * proximity, yawShove);       // pitch shoved up
	}
}

void WeaponEffects::updateExplosionLights(float dt)
{
	for (auto& light : m_explosionLights)
	{
		if (!light.active || !light.node)
			continue;

		light.time += dt;

		if (light.time >= light.duration)
		{
			light.node->setVisible(false);
			light.active = false;
			continue;
		}

		// Quadratic burn-down: hot flash that dies fast
		float fade = 1.0f - (light.time / light.duration);
		fade *= fade;
		light.node->getLightData().DiffuseColor = irr::video::SColorf(
			light.color.r * fade, light.color.g * fade, light.color.b * fade);
	}
}

// --- Impacts -------------------------------------------------------------------

void WeaponEffects::impact(const irr::core::vector3df& point, const irr::core::vector3df& normal)
{
	if (m_desc.impactParticle)
	{
		uint32_t handle = ParticleManager::Get()->spawn(m_desc.impactParticle, SPK::IRR::irr2spk(point));
		if (handle)
			ParticleManager::Get()->setEmitterDirection(handle, normal);
	}

	if (m_desc.impactDecal)
	{
		RenderManager::Get()->decals()->spawn(point, normal, m_desc.impactDecalSize, m_desc.impactDecal);
	}
}
