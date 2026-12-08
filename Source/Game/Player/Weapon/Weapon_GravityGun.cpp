#include "Weapon_GravityGun.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

// Windows.h defines min/max as macros and this project does not use NOMINMAX.
#undef min
#undef max

#include "Engine/Engine.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Engine/World/WorldManager.h"
#include "Engine/Resource/FilePaths.h"

// windows.h's MB_RIGHT is a MessageBox flag and silently shadows the mouse
// button enum — see the note in WeaponController.cpp.
#undef MB_RIGHT

#include "../CameraFX.h"

#undef MB_RIGHT

using namespace irr;
using namespace physx;

namespace
{
	// --- Tunables (physgun_* console commands) -------------------------------
	float s_range       = 100.0f; // units; GMod's reach is effectively "across the map"
	float s_stiffness   = 20.0f;  // 1/s — closes ~28% of the gap per 60 Hz step
	float s_maxSpeed    = 60.0f;  // units/s — also the fastest possible throw
	float s_rotateSpeed = 0.2f;   // degrees per mouse count

	// The entity in the beam right now, for ImpactDamage (held props deal and
	// take no impact damage). Static: there is one player and one gun.
	int s_heldEntity = -1;

	// Rotation closes a little faster than position: a lagging orientation reads
	// as the prop being loose in the beam, a lagging position as it being heavy.
	constexpr float kAngularStiffness = 25.0f; // 1/s
	constexpr float kMaxAngularSpeed  = 30.0f; // rad/s

	constexpr float kMinHoldDistance = 1.0f;   // units from the eye
	constexpr float kWheelStep       = 0.12f;  // fraction of the distance per notch
	constexpr float kSnapDegrees     = 45.0f;

	// The claw ring's centre, in MESH space. Measured on the baked world model
	// at glTF (0, -0.02, 0.32); GltfImport mirrors Z on the way in.
	const core::vector3df kMuzzleLocal(0.0f, -0.02f, -0.32f);

	// Placeholders seeded from content/sound/effect — drop real ones over them.
	const char* const kSndHum      = "content/sound/weapon/gravity_gun/hold_loop.wav";
	const char* const kSndGrab     = "content/sound/weapon/gravity_gun/grab.wav";
	const char* const kSndRelease  = "content/sound/weapon/gravity_gun/release.wav";
	const char* const kSndFreeze   = "content/sound/weapon/gravity_gun/freeze.wav";
	const char* const kSndUnfreeze = "content/sound/weapon/gravity_gun/unfreeze.wav";

	// --- Beam look -----------------------------------------------------------
	const char* const kBeamTexture = "content/texture/particle/lightning.bmp"; // line along U, soft falloff across V
	const char* const kGlowTexture = "content/texture/particle/star_02.png";

	constexpr int   kBeamSegments  = 24;
	constexpr float kBeamCoreWidth = 0.035f;
	constexpr float kBeamGlowWidth = 0.15f;
	constexpr float kBeamTiles     = 4.0f;

	// GMod's default physgun blue. sRGB, and used as sRGB: the beam and flash are
	// LDR effect nodes, composited onto the tonemapped backbuffer (see
	// createEffects()), so they must NOT be linearised like HDR-pass effects.
	const video::SColor kColorCore (255, 140, 210, 255);
	const video::SColor kColorGlow (255,  40, 130, 255);
	const video::SColor kColorFlash(255, 190, 235, 255);

	constexpr float kFlashTime = 0.3f; // seconds

	// Seconds of holding, per session, before the control hint stops showing.
	float s_hintSecondsLeft = 8.0f;

	video::SColor scaled(video::SColor srgb, float scale)
	{
		auto ch = [scale](u32 v) -> u32
		{
			const float c = (v / 255.0f) * scale;
			return static_cast<u32>(core::clamp(c, 0.0f, 1.0f) * 255.0f);
		};
		return video::SColor(255, ch(srgb.getRed()), ch(srgb.getGreen()), ch(srgb.getBlue()));
	}

	PxVec3 toPx(const core::vector3df& v)          { return PxVec3(v.X, v.Y, v.Z); }
	core::vector3df toIrr(const PxVec3& v)         { return core::vector3df(v.x, v.y, v.z); }

	// Nearest orientation whose yaw, pitch and roll are all whole multiples of
	// stepDeg. Decomposes as R = Ry(yaw) * Rx(pitch) * Rz(roll), whose middle row
	// is (cp*sr, cp*cr, -sp) and third column (sy*cp, -sp, cy*cp).
	PxQuat snapOrientation(const PxQuat& q, float stepDeg)
	{
		const PxMat33 m(q);

		const float pitch = asinf(core::clamp(-m.column2.y, -1.0f, 1.0f));
		const float yaw   = atan2f(m.column2.x, m.column2.z);
		const float roll  = atan2f(m.column0.y, m.column1.y);

		const float step = stepDeg * core::DEGTORAD;
		auto snap = [step](float r) { return floorf(r / step + 0.5f) * step; };

		return (PxQuat(snap(yaw),   PxVec3(0.0f, 1.0f, 0.0f))
		      * PxQuat(snap(pitch), PxVec3(1.0f, 0.0f, 0.0f))
		      * PxQuat(snap(roll),  PxVec3(0.0f, 0.0f, 1.0f))).getNormalized();
	}

	// Camera-facing strip along the sampled curve. Only positions move per
	// frame; the UVs and indices were written once in createEffects().
	//
	// Vertices are written relative to 'origin', the node's position — see
	// updateBeam() for why the node cannot simply stay at the world origin.
	void fillRibbon(scene::SMeshBuffer* buf, const core::vector3df* points, const core::vector3df* tangents,
	                int count, const core::vector3df& eye, const core::vector3df& origin,
	                float halfWidth, float clock)
	{
		for (int i = 0; i < count; ++i)
		{
			core::vector3df side = tangents[i].crossProduct(eye - points[i]);
			if (side.getLengthSQ() < 1e-10f)
				side = tangents[i].crossProduct(core::vector3df(0.0f, 1.0f, 0.0f));
			if (side.getLengthSQ() < 1e-10f)
				side = core::vector3df(1.0f, 0.0f, 0.0f);
			side.normalize();

			// Grows out of the claws over the first sixth, and ripples along its
			// length so the beam never looks like a static stripe.
			const float t      = static_cast<float>(i) / static_cast<float>(count - 1);
			const float taper  = core::clamp(t * 6.0f, 0.35f, 1.0f);
			const float ripple = 1.0f + 0.18f * sinf(clock * 31.0f - t * 22.0f);

			side *= halfWidth * taper * ripple;

			buf->Vertices[i * 2 + 0].Pos = points[i] - side - origin;
			buf->Vertices[i * 2 + 1].Pos = points[i] + side - origin;
		}

		buf->recalculateBoundingBox();
		buf->setDirty(scene::EBT_VERTEX);
	}

	// A new mesh buffer holding one quad (4 vertices, 2 triangles), UVs 0..1.
	scene::SMeshBuffer* makeQuadBuffer()
	{
		scene::SMeshBuffer* buf = new scene::SMeshBuffer();

		const core::vector2df uv[4] = { core::vector2df(0.0f, 0.0f), core::vector2df(1.0f, 0.0f),
		                                core::vector2df(1.0f, 1.0f), core::vector2df(0.0f, 1.0f) };
		buf->Vertices.set_used(4);
		for (int i = 0; i < 4; ++i)
			buf->Vertices[i] = video::S3DVertex(core::vector3df(0.0f), core::vector3df(0.0f, 1.0f, 0.0f),
			                                    video::SColor(255, 255, 255, 255), uv[i]);

		const u16 idx[6] = { 0, 1, 2, 0, 2, 3 };
		buf->Indices.set_used(6);
		for (int i = 0; i < 6; ++i)
			buf->Indices[i] = idx[i];

		buf->recalculateBoundingBox();
		return buf;
	}

	// Rewrites a makeQuadBuffer() quad to face the eye: a billboard that lives
	// in a mesh node, so drawTransparentPass() sorts it. Relative to 'origin'.
	void fillQuad(scene::SMeshBuffer* buf, const core::vector3df& center, const core::vector3df& eye,
	              const core::vector3df& origin, float size)
	{
		core::vector3df view = center - eye;
		if (view.getLengthSQ() < 1e-10f)
			view = core::vector3df(0.0f, 0.0f, 1.0f);
		view.normalize();

		core::vector3df right = core::vector3df(0.0f, 1.0f, 0.0f).crossProduct(view);
		if (right.getLengthSQ() < 1e-8f)
			right = core::vector3df(1.0f, 0.0f, 0.0f);
		right.normalize();

		const core::vector3df up = view.crossProduct(right).normalize();

		const float h = size * 0.5f;
		const core::vector3df c = center - origin;

		buf->Vertices[0].Pos = c - right * h + up * h;
		buf->Vertices[1].Pos = c + right * h + up * h;
		buf->Vertices[2].Pos = c + right * h - up * h;
		buf->Vertices[3].Pos = c - right * h - up * h;

		buf->recalculateBoundingBox();
		buf->setDirty(scene::EBT_VERTEX);
	}

	void setupAdditive(video::SMaterial& mat, video::E_MATERIAL_TYPE type, video::ITexture* tex)
	{
		mat.MaterialType = type;
		mat.setTexture(0, tex);
		mat.Lighting        = false;
		mat.ZWriteEnable    = false;
		mat.BackfaceCulling = false;
		mat.FogEnable       = false;
	}
}

// --- Tunables -------------------------------------------------------------------

float Weapon_GravityGun::range()                   { return s_range; }
void  Weapon_GravityGun::setRange(float units)     { s_range = std::max(2.0f, units); }
float Weapon_GravityGun::stiffness()               { return s_stiffness; }
void  Weapon_GravityGun::setStiffness(float rate)  { s_stiffness = std::max(0.5f, rate); }
float Weapon_GravityGun::maxSpeed()                { return s_maxSpeed; }
void  Weapon_GravityGun::setMaxSpeed(float speed)  { s_maxSpeed = std::max(1.0f, speed); }
int   Weapon_GravityGun::heldEntity()              { return s_heldEntity; }
float Weapon_GravityGun::rotateSpeed()             { return s_rotateSpeed; }
void  Weapon_GravityGun::setRotateSpeed(float deg) { s_rotateSpeed = std::max(0.0f, deg); }

// --- PlayerWeapon ---------------------------------------------------------------

void Weapon_GravityGun::precache()
{
	auto* sound = SoundManager::Get()->sound();
	sound->addSoundSourceFromFile(kSndHum, true);
	sound->addSoundSourceFromFile(kSndGrab, true);
	sound->addSoundSourceFromFile(kSndRelease, true);
	sound->addSoundSourceFromFile(kSndFreeze, true);
	sound->addSoundSourceFromFile(kSndUnfreeze, true);
}

void Weapon_GravityGun::init()
{
	m_descriptor.name = "Player_Weapon_GravityGun";
	m_descriptor.id = _entity_null_value;

	m_weapon_type = WEAP_GRAVITYGUN;

	// Held low and right, claws toward the crosshair, like HL2's. The mesh is the
	// 1.0-unit world model, so 0.8 makes it a little shorter than the shotgun
	// viewmodel (1.16) while its bulk still fills the corner. Tune with F2.
	m_viewPositionOffset = irr::core::vector3df(0.2000f, -0.2200f, 0.4000f);
	m_viewRotationOffset = irr::core::vector3df(0.0f, 180.0f, 0.0f);
	m_viewScaleOffset    = irr::core::vector3df(0.8f, 0.8f, 0.8f);

	m_mesh.mesh = _asset_glb("player/weapon/world_model/gravity_gun");

	m_mesh.trimesh = RenderManager::Get()->loadMesh(m_mesh.mesh);

	// Swap in the stand-in BEFORE the node is created — creating a node in the
	// failure branch and again below orphans the first one.
	const bool usingStandIn = (m_mesh.trimesh == nullptr);
	if (usingStandIn)
	{
		spdlog::warn("Weapon_GravityGun::init(): failed to load mesh \"{}\", stand-in mesh loaded", m_mesh.mesh);
		m_mesh.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/double_tetrahedron.obj");
	}

	m_mesh.node = RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(m_mesh.trimesh, nullptr, m_descriptor.id);

	if (usingStandIn)
		m_mesh.node->setMaterialTexture(0, RenderManager::Get()->driver()->getTexture("content/texture/color/magenta.png"));

	m_mesh.node->setMaterialFlag(irr::video::EMF_BILINEAR_FILTER, true);
	m_mesh.node->setMaterialFlag(irr::video::EMF_TRILINEAR_FILTER, true);
	m_mesh.node->setMaterialFlag(irr::video::EMF_ANISOTROPIC_FILTER, true);
	m_mesh.node->setMaterialFlag(irr::video::EMF_ANTI_ALIASING, true);
	m_mesh.node->setMaterialFlag(irr::video::EMF_USE_MIP_MAPS, true);

	// No clips in this asset at all. All of the hold-steady motion comes from
	// here; a bit more than a braced rifle, since it is a heavy thing held out.
	enableIdleBreathing(1.2f);

	m_mesh.node->setScale(m_viewScaleOffset);

	// Same material setup as the rest of the glTF pack
	auto perpixelMat = ShaderMaterialManager::get("phong_perpixel");
	if (perpixelMat != irr::video::EMT_SOLID)
		m_mesh.node->setMaterialType(perpixelMat);

	for (auto i = 0U; i < m_mesh.node->getMaterialCount(); i++)
	{
		m_mesh.node->getMaterial(i).Shininess = 0.f;
		m_mesh.node->getMaterial(i).SpecularColor.setAlpha(0);
	}

	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

	if (!player.isValid())
	{
		spdlog::error("In function Weapon_GravityGun::init() -> getEntityByName(\"player\") : Entity 'player' does not exist");

		return;
	}

	if (player.hasComponent<CameraComponent>())
	{
		m_mesh.node->setParent(player.getComponent<CameraComponent>().camera);

		m_mesh.node->setPosition(m_viewPositionOffset);
		m_mesh.node->setRotation(m_viewRotationOffset);
	}
	else
	{
		spdlog::error("In function Weapon_GravityGun::init() -> player.getComponent<CameraComponent>() : Entity 'player' does not have specified component");
	}

	RenderManager::Get()->registerViewmodelNode(m_mesh.node);
	m_mesh.node->setVisible(false);

	createEffects();
}

void Weapon_GravityGun::destroy()
{
	stopHum();

	// Not released through the actor: this runs on the way out of game mode, and
	// the scene the props live in is about to be cleared anyway.
	m_heldActor = nullptr;
	m_heldId    = _entity_null_value;
	s_heldEntity = -1;

	// The frozen list lives in ConstraintManager (it is saved with the
	// constraints) and is cleared with the scene, not with the weapon.

	destroyEffects();

	RenderManager::Get()->unregisterViewmodelNode(m_mesh.node);
	m_mesh.node->remove();

	WorldManager::Get()->freeEntityID(m_descriptor.id);
}

void Weapon_GravityGun::update()
{
	if (!m_mesh.node || !m_mesh.node->isVisible())
		return;

	// Engine delta is the (time-scaled) fixed step in milliseconds
	const float dt = core::clamp(Engine::Get()->getDeltaTime() * 0.001f, 0.0001f, 0.1f);

	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	if (!player.isValid() || !player.hasComponent<CameraComponent>())
		return;

	auto* camera = player.getComponent<CameraComponent>().camera;

	const core::vector3df eye     = camera->getAbsolutePosition();
	const core::vector3df forward = (camera->getTarget() - eye).normalize();

	auto* input = InputManager::Get();

	const bool attackDown = input->isMouseButtonPressed(MOUSE_BUTTON::MB_LEFT);
	if (!attackDown)
		m_waitForAttackRelease = false;

	// The prop may have been removed out from under the beam (fractured,
	// deleted by a script) — its actor pointer is then already dangling.
	if (m_heldActor && !heldStillValid())
		release(false);

	if (m_heldActor && !attackDown)
		release(true);

	// Alt-fire: freeze what is held. Edge-triggered by hand rather than through
	// getMousePressOnce(), so the edge is consumed even when nothing is held and
	// a click made before grabbing cannot freeze the prop the moment it is caught.
	const bool altDown = input->isMouseButtonPressed(MOUSE_BUTTON::MB_RIGHT);
	const bool altPressed = altDown && !m_altWasDown;
	m_altWasDown = altDown;

	if (m_heldActor && altPressed)
		freezeHeld();

	// WeaponController calls reload() every frame the action is held; the edge
	// is taken here instead.
	const bool reloadDown = input->isActionPressed("reload");
	if (reloadDown && !m_reloadWasDown && !m_heldActor)
		reloadPressed(eye, forward);
	m_reloadWasDown = reloadDown;

	// Wheel: push and pull, geometrically, so one notch is as useful at 2 units
	// as at 60. WeaponController leaves the wheel alone while capturesMouseWheel().
	if (m_heldActor)
	{
		const float wheel = input->getMouseWheelDelta();
		if (wheel != 0.0f)
		{
			m_heldDistance = core::clamp(m_heldDistance * powf(1.0f + kWheelStep, wheel),
			                             kMinHoldDistance, s_range);
		}
	}

	bool            beamOn = false;
	core::vector3df beamEnd;

	if (attackDown && !m_waitForAttackRelease)
	{
		beamOn = true;

		// Keeps trying for as long as attack is held, so sweeping the beam across
		// a prop catches it — it does not have to be under the crosshair on the
		// frame the button went down.
		if (!m_heldActor)
		{
			const RaycastData ray = PhysicsManager::Get()->raycast(eye, forward, s_range, RHG_ANY_HIT, RHG_CHARACTER);

			if (ray.hit && ray.data.hasBlock)
			{
				beamEnd = toIrr(ray.data.block.position);

				entityid id = _entity_null_value;
				if (PxRigidDynamic* body = grabbable(ray.data.block.actor, id))
					grab(body, id, beamEnd, eye, forward);
			}
			else
			{
				beamEnd = eye + forward * s_range;
			}
		}

		if (m_heldActor)
		{
			drive(eye, forward, dt);
			beamEnd = toIrr(m_heldActor->getGlobalPose().transform(m_heldLocalGrab));
		}
	}

	if (beamOn)
	{
		updateBeam(eye, forward, beamEnd, dt);
		if (!m_hum)
			startHum();
	}
	else
	{
		hideBeam();
		if (m_hum)
			stopHum();
	}

	updateFlash(eye, dt);

	// The shared precise crosshair, in the beam's blue over anything the gun
	// can take hold of (and while it holds something), white over anything it
	// cannot, faded when nothing is in range — so a grab is known before the
	// trigger is pulled. One extra ray a tick while nothing is held.
	{
		video::SColor ink(140, 245, 245, 245);

		if (m_heldActor)
		{
			ink = kColorCore;
		}
		else
		{
			const RaycastData ray = PhysicsManager::Get()->raycast(eye, forward, s_range, RHG_ANY_HIT, RHG_CHARACTER);
			if (ray.hit && ray.data.hasBlock)
			{
				entityid id = _entity_null_value;
				ink = grabbable(ray.data.block.actor, id) ? kColorCore : video::SColor(255, 245, 245, 245);
			}
		}

		drawPreciseCrosshair(ink);
	}

	// Controls hint, for the first few seconds of holding in a session. The
	// gun's best tricks (freeze, rotate) are invisible otherwise.
	if (m_heldActor && s_hintSecondsLeft > 0.0f)
	{
		s_hintSecondsLeft -= dt;

		const auto& cfg = RenderManager::Get()->getConfiguration();
		const int y    = static_cast<int>(cfg.height) / 2 + static_cast<int>(cfg.height * 0.05f);
		const int line = static_cast<int>(cfg.height * 0.028f);
		const u32 a    = static_cast<u32>(170.0f * core::clamp(s_hintSecondsLeft, 0.0f, 1.0f));

		RenderManager::Get()->renderText2D(
			L"ALT-FIRE freeze     WHEEL push / pull     USE + MOUSE rotate (SHIFT snaps)",
			TEXT_DEFAULT_FONT::SMALL,
			core::rect<s32>(0, y, static_cast<s32>(cfg.width), y + line),
			video::SColor(a, 190, 215, 240), true, true);
	}
}

void Weapon_GravityGun::equip()
{
	m_mesh.node->setVisible(true);

	resetViewKick();
	playEquipSound();

	// Whatever the buttons are doing on the frame the gun arrives is not a
	// request to it — least of all the click that picked it from the bar.
	auto* input = InputManager::Get();
	m_waitForAttackRelease = input->isMouseButtonPressed(MOUSE_BUTTON::MB_LEFT);
	m_altWasDown           = input->isMouseButtonPressed(MOUSE_BUTTON::MB_RIGHT);
	m_reloadWasDown        = input->isActionPressed("reload");

	// No draw clip in this asset; a kick on the shared spring gives it a settle
	// on the way in instead of a pop.
	addViewKick(
		irr::core::vector3df(0.0f, -0.10f, -0.06f),
		irr::core::vector3df(-12.0f, 0.0f, 6.0f));
}

void Weapon_GravityGun::unequip()
{
	release(false);
	stopHum();
	hideBeam();

	m_flashAge = kFlashTime;
	if (m_flashNode)
		m_flashNode->setVisible(false);

	m_mesh.node->setVisible(false);
}

void Weapon_GravityGun::ownerDied()
{
	release(false);
	stopHum();
	hideBeam();
}

void Weapon_GravityGun::idle()
{

}

void Weapon_GravityGun::move()
{

}

// Driven from update(): attack is a hold, not a shot.
void Weapon_GravityGun::fire()
{

}

// Edge-detected in update() — WeaponController calls this every frame the
// action is held, which would unfreeze and refreeze on a loop.
void Weapon_GravityGun::reload()
{

}

// --- Input claims ---------------------------------------------------------------

bool Weapon_GravityGun::capturesMouseWheel() const
{
	return m_heldActor != nullptr && m_mesh.node && m_mesh.node->isVisible();
}

bool Weapon_GravityGun::capturesMouseLook() const
{
	return m_heldActor != nullptr && m_mesh.node && m_mesh.node->isVisible()
		&& InputManager::Get()->isActionPressed("use");
}

void Weapon_GravityGun::feedMouseLook(const irr::core::vector2df& delta)
{
	m_pendingLook += delta;
}

// --- Holding --------------------------------------------------------------------

PxRigidDynamic* Weapon_GravityGun::grabbable(PxRigidActor* actor, entityid& outId) const
{
	if (!actor)
		return nullptr;

	PxRigidDynamic* body = actor->is<PxRigidDynamic>();
	if (!body || !body->getScene())
		return nullptr;

	// PhysicsComponent::active == false parks a prop this way
	if (body->getActorFlags() & PxActorFlag::eDISABLE_SIMULATION)
		return nullptr;

	// PhysicsSystem stores the DescriptorComponent id in userData
	const entityid id = static_cast<entityid>(reinterpret_cast<std::uintptr_t>(body->userData));
	if (id >= _entity_null_value)
		return nullptr;

	anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);
	if (!entity.isValid() || !entity.hasComponent<PhysicsComponent>())
		return nullptr;

	const auto& pc = entity.getComponent<PhysicsComponent>();
	if (pc.actor != body)
		return nullptr;

	// The simulated primitives only. PCT_TRIANGLE bodies are trimeshes PhysX
	// cannot simulate (always kinematic); PCT_CONVEX is a static in disguise.
	if (pc.type != PCT_BOX && pc.type != PCT_SPHERE && pc.type != PCT_CAPSULE)
		return nullptr;

	// Kinematic and NOT frozen by this gun = a level-authored mover
	if ((body->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC) && !isFrozenByGun(id))
		return nullptr;

	outId = id;
	return body;
}

bool Weapon_GravityGun::heldStillValid() const
{
	if (!m_heldActor || m_heldId >= _entity_null_value)
		return false;

	anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByID(m_heldId);
	if (!entity.isValid() || !entity.hasComponent<PhysicsComponent>())
		return false;

	// Compared as a pointer BEFORE anything dereferences it — if the entity went,
	// m_heldActor went with it.
	if (entity.getComponent<PhysicsComponent>().actor != m_heldActor)
		return false;

	if (!m_heldActor->getScene())
		return false;

	if (m_heldActor->getActorFlags() & PxActorFlag::eDISABLE_SIMULATION)
		return false;

	// Frozen by something else while held (a script, the console)
	return !(m_heldActor->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC);
}

void Weapon_GravityGun::grab(PxRigidDynamic* body, entityid id, const core::vector3df& hitPoint,
                             const core::vector3df& eye, const core::vector3df& forward)
{
	// Grabbing a frozen prop unfreezes it, as in GMod. Freeze it again with
	// alt-fire before letting go to leave it somewhere new.
	if (isFrozenByGun(id))
		setFrozen(id, body, false);

	const PxTransform pose = body->getGlobalPose();

	m_heldActor       = body;
	m_heldId          = id;
	s_heldEntity      = static_cast<int>(id);
	m_heldLocalGrab   = pose.transformInv(toPx(hitPoint));
	m_heldRelRotation = (yawFrame(forward).getConjugate() * pose.q).getNormalized();
	m_heldDistance    = core::clamp(hitPoint.getDistanceFrom(eye), kMinHoldDistance, s_range);
	m_pendingLook     = core::vector2df(0.0f, 0.0f);
	m_snapping        = false;

	body->wakeUp();

	//SoundManager::Get()->sound()->play2D(kSndGrab, false, 0, 0.7f);

	flash(hitPoint, 0.35f);

	addViewKick(
		irr::core::vector3df(0.0f, 0.0f, -0.015f),
		irr::core::vector3df(-1.5f, 0.0f, 0.0f));
}

void Weapon_GravityGun::drive(const core::vector3df& eye, const core::vector3df& forward, float dt)
{
	const PxQuat frame = yawFrame(forward);

	// --- Rotation input (USE held) -------------------------------------------
	// Applied in WORLD terms — mouse sideways turns the prop about world up,
	// mouse up and down tips it about the view's horizontal right — then stored
	// back relative to the yaw frame.
	if (m_pendingLook.X != 0.0f || m_pendingLook.Y != 0.0f)
	{
		core::vector3df right = core::vector3df(0.0f, 1.0f, 0.0f).crossProduct(forward);
		right.Y = 0.0f;
		if (right.getLengthSQ() < 1e-8f)
			right = core::vector3df(1.0f, 0.0f, 0.0f);
		right.normalize();

		// getMouseDelta() runs opposite to screen motion (PlayerController
		// subtracts it), so mouse right = -X and mouse up = +Y.
		const float yawRad   = -m_pendingLook.X * s_rotateSpeed * core::DEGTORAD;
		const float pitchRad =  m_pendingLook.Y * s_rotateSpeed * core::DEGTORAD;

		const PxQuat world  = frame * m_heldRelRotation;
		const PxQuat turned = PxQuat(yawRad, PxVec3(0.0f, 1.0f, 0.0f))
		                    * PxQuat(pitchRad, toPx(right))
		                    * world;

		m_heldRelRotation = (frame.getConjugate() * turned).getNormalized();
		m_pendingLook     = core::vector2df(0.0f, 0.0f);
	}

	PxQuat target = (frame * m_heldRelRotation).getNormalized();

	// --- SHIFT snapping --------------------------------------------------------
	const bool snapNow = capturesMouseLook()
		&& InputManager::Get()->isKeyPressed(KEYBOARD_KEY::KEY_LSHIFT);

	if (snapNow)
	{
		m_lastSnapped = snapOrientation(target, kSnapDegrees);
		target        = m_lastSnapped;
		m_snapping    = true;
	}
	else if (m_snapping)
	{
		// Bake the snapped pose in, or letting go of SHIFT would spring the prop
		// back to wherever the free rotation had wandered.
		m_heldRelRotation = (frame.getConjugate() * m_lastSnapped).getNormalized();
		target            = m_lastSnapped;
		m_snapping        = false;
	}

	// --- Linear drive ----------------------------------------------------------
	// Driven at the centre of mass so the angular drive below spins the prop in
	// place; the target COM is placed so the GRABBED POINT lands on the aim ray.
	const PxTransform pose     = m_heldActor->getGlobalPose();
	const PxVec3      comLocal = m_heldActor->getCMassLocalPose().p;

	const PxVec3 grabTarget = toPx(eye + forward * m_heldDistance);
	const PxVec3 comTarget  = grabTarget + target.rotate(comLocal - m_heldLocalGrab);
	const PxVec3 comNow     = pose.transform(comLocal);

	// Exponential approach, per second rather than per step, so it holds its
	// feel under timescale (which shrinks dt, not the step rate).
	const float gain = (1.0f - expf(-s_stiffness * dt)) / dt;

	PxVec3 velocity = (comTarget - comNow) * gain;

	const float speed = velocity.magnitude();
	if (speed > s_maxSpeed)
		velocity *= s_maxSpeed / speed;

	// Cancel the gravity this step's integration is about to add, rather than
	// flagging it off and owing a restore. PhysX applies gravity to the velocity
	// before the position update, so this nets out exactly.
	if (!(m_heldActor->getActorFlags() & PxActorFlag::eDISABLE_GRAVITY))
	{
		if (PxScene* scene = m_heldActor->getScene())
			velocity -= scene->getGravity() * dt;
	}

	m_heldActor->setLinearVelocity(velocity);

	// --- Angular drive ---------------------------------------------------------
	PxQuat error = (target * pose.q.getConjugate()).getNormalized();
	if (error.w < 0.0f)
		error = -error; // the short way round

	PxReal angle = 0.0f;
	PxVec3 axis(0.0f, 1.0f, 0.0f);
	error.toRadiansAndUnitAxis(angle, axis);

	const float angularGain = (1.0f - expf(-kAngularStiffness * dt)) / dt;

	PxVec3 spin = axis * (angle * angularGain);

	const float spinRate = spin.magnitude();
	if (spinRate > kMaxAngularSpeed)
		spin *= kMaxAngularSpeed / spinRate;

	m_heldActor->setAngularVelocity(spin);
}

void Weapon_GravityGun::release(bool playSound)
{
	// Deliberately touches nothing on the actor: the body keeps the velocity the
	// drive last gave it (that is the throw), and there is no flag to restore.
	//if (playSound && m_heldActor)
		//SoundManager::Get()->sound()->play2D(kSndRelease, false, 0, 0.6f);

	m_heldActor   = nullptr;
	m_heldId      = _entity_null_value;
	s_heldEntity  = -1;
	m_pendingLook = core::vector2df(0.0f, 0.0f);
	m_snapping    = false;
}

void Weapon_GravityGun::freezeHeld()
{
	PxRigidDynamic* body = m_heldActor;
	const entityid  id   = m_heldId;

	release(false);

	// Velocities first: setting them on a kinematic body is a PhysX error
	body->setLinearVelocity(PxVec3(0.0f));
	body->setAngularVelocity(PxVec3(0.0f));

	setFrozen(id, body, true);

	const PxBounds3 bounds = body->getWorldBounds();
	flash(toIrr(bounds.getCenter()), std::max(0.6f, bounds.getDimensions().magnitude() * 1.2f));

	SoundManager::Get()->sound()->play2D(kSndFreeze, false, 0, 0.8f);

	// Attack is still down; wait for it to come up before trying to grab again,
	// or the next step would catch the frozen prop and thaw it.
	m_waitForAttackRelease = true;

	addViewKick(
		irr::core::vector3df(0.0f, 0.0f, -0.03f),
		irr::core::vector3df(-3.0f, 0.0f, 0.0f));
}

void Weapon_GravityGun::reloadPressed(const core::vector3df& eye, const core::vector3df& forward)
{
	// The frozen prop under the crosshair first...
	const RaycastData ray = PhysicsManager::Get()->raycast(eye, forward, s_range, RHG_ANY_HIT, RHG_CHARACTER);

	if (ray.hit && ray.data.hasBlock && ray.data.block.actor)
	{
		PxRigidDynamic* body = ray.data.block.actor->is<PxRigidDynamic>();
		const entityid  id   = body
			? static_cast<entityid>(reinterpret_cast<std::uintptr_t>(body->userData))
			: _entity_null_value;

		entityid checked = _entity_null_value;
		if (body && isFrozenByGun(id) && grabbable(body, checked) == body)
		{
			setFrozen(id, body, false);

			const PxBounds3 bounds = body->getWorldBounds();
			flash(toIrr(bounds.getCenter()), std::max(0.6f, bounds.getDimensions().magnitude() * 1.2f));

			SoundManager::Get()->sound()->play2D(kSndUnfreeze, false, 0, 0.8f);
			return;
		}
	}

	// ...otherwise everything this gun has frozen.
	// A copy: setFrozen() below edits the registry.
	const std::vector<entityid> frozen = ConstraintManager::get().playerFrozen();
	int thawed = 0;

	for (const entityid id : frozen)
	{
		anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);
		if (!entity.isValid() || !entity.hasComponent<PhysicsComponent>())
			continue;

		PxRigidDynamic* body = entity.getComponent<PhysicsComponent>().actor;
		if (!body || !body->getScene())
			continue;

		setFrozen(id, body, false);
		++thawed;
	}

	ConstraintManager::get().clearPlayerFrozen();

	if (thawed > 0)
		SoundManager::Get()->sound()->play2D(kSndUnfreeze, false, 0, 0.8f);
}

void Weapon_GravityGun::setFrozen(entityid id, PxRigidDynamic* body, bool frozen)
{
	anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);
	if (entity.isValid() && entity.hasComponent<PhysicsComponent>())
		entity.getComponent<PhysicsComponent>().kinematic = frozen;

	body->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, frozen);

	if (!frozen)
		body->wakeUp();

	ConstraintManager::get().setPlayerFrozen(id, frozen);
}

bool Weapon_GravityGun::isFrozenByGun(entityid id) const
{
	return ConstraintManager::get().isPlayerFrozen(id);
}

PxQuat Weapon_GravityGun::yawFrame(const core::vector3df& forward)
{
	// Ry(a) carries +Z to (sin a, 0, cos a)
	if (forward.X * forward.X + forward.Z * forward.Z > 1e-6f)
		m_lastYaw = atan2f(forward.X, forward.Z);

	return PxQuat(m_lastYaw, PxVec3(0.0f, 1.0f, 0.0f));
}

void Weapon_GravityGun::startHum()
{
	m_hum = SoundManager::Get()->sound()->play2D(kSndHum, true, 1, 0.35f);
}

void Weapon_GravityGun::stopHum()
{
	if (m_hum)
	{
		m_hum->stop();
		m_hum = nullptr;
	}
}

// --- Visuals --------------------------------------------------------------------

void Weapon_GravityGun::createEffects()
{
	auto* smgr   = RenderManager::Get()->sceneManager();
	auto* driver = RenderManager::Get()->driver();

	video::E_MATERIAL_TYPE additive = ShaderMaterialManager::get("additive_color");
	if (additive == video::EMT_SOLID)
		additive = video::EMT_TRANSPARENT_ADD_COLOR;

	video::ITexture* beamTex = driver->getTexture(kBeamTexture);
	video::ITexture* glowTex = driver->getTexture(kGlowTexture);

	// Beam: one mesh — a wide dim glow ribbon under a narrow bright core, plus
	// the two end glows. Geometry is rewritten every frame, so the buffers stay
	// in client memory (SMeshBuffer's default EHM_NEVER mapping).
	scene::SMesh* mesh = new scene::SMesh();

	for (int b = 0; b < 2; ++b)
	{
		scene::SMeshBuffer* buf = new scene::SMeshBuffer();

		buf->Vertices.set_used(kBeamSegments * 2);
		for (int i = 0; i < kBeamSegments; ++i)
		{
			const float u = kBeamTiles * static_cast<float>(i) / static_cast<float>(kBeamSegments - 1);

			buf->Vertices[i * 2 + 0] = video::S3DVertex(core::vector3df(0.0f), core::vector3df(0.0f, 1.0f, 0.0f),
			                                            video::SColor(255, 255, 255, 255), core::vector2df(u, 0.0f));
			buf->Vertices[i * 2 + 1] = video::S3DVertex(core::vector3df(0.0f), core::vector3df(0.0f, 1.0f, 0.0f),
			                                            video::SColor(255, 255, 255, 255), core::vector2df(u, 1.0f));
		}

		buf->Indices.set_used((kBeamSegments - 1) * 6);
		for (int i = 0; i < kBeamSegments - 1; ++i)
		{
			const u16 v = static_cast<u16>(i * 2);
			buf->Indices[i * 6 + 0] = v;
			buf->Indices[i * 6 + 1] = static_cast<u16>(v + 1);
			buf->Indices[i * 6 + 2] = static_cast<u16>(v + 2);
			buf->Indices[i * 6 + 3] = static_cast<u16>(v + 1);
			buf->Indices[i * 6 + 4] = static_cast<u16>(v + 3);
			buf->Indices[i * 6 + 5] = static_cast<u16>(v + 2);
		}

		buf->recalculateBoundingBox();
		mesh->addMeshBuffer(buf);
		buf->drop();
	}

	// Muzzle glow and end glow
	for (int g = 0; g < 2; ++g)
	{
		scene::SMeshBuffer* buf = makeQuadBuffer();
		mesh->addMeshBuffer(buf);
		buf->drop();
	}

	mesh->recalculateBoundingBox();

	m_beamNode = smgr->addMeshSceneNode(mesh);
	mesh->drop();

	if (m_beamNode)
	{
		// The ribbons move every frame; a stale box would cull them
		m_beamNode->setAutomaticCulling(scene::EAC_OFF);

		setupAdditive(m_beamNode->getMaterial(0), additive, beamTex);
		setupAdditive(m_beamNode->getMaterial(1), additive, beamTex);
		setupAdditive(m_beamNode->getMaterial(2), additive, glowTex);
		setupAdditive(m_beamNode->getMaterial(3), additive, glowTex);

		m_beamNode->setVisible(false);

		// Drawn after post-processing, depth-tested against the opaque world and
		// the viewmodel only. In the HDR transparent pass the water surface
		// (the one depth writer there) hid any stretch of beam below it, and the
		// refraction it shows is captured before the beam draws — so a muzzle
		// just under the surface lost the beam until it broke water. Costs bloom
		// and the underwater fog; acceptable for a debug tool.
		RenderManager::Get()->registerLDREffectNode(m_beamNode);
	}

	// Grab/freeze flash: its own node, since it outlives the beam (a freeze
	// turns the beam off on the same frame it fires).
	scene::SMesh* flashMesh = new scene::SMesh();
	{
		scene::SMeshBuffer* buf = makeQuadBuffer();
		flashMesh->addMeshBuffer(buf);
		buf->drop();
	}
	flashMesh->recalculateBoundingBox();

	m_flashNode = smgr->addMeshSceneNode(flashMesh);
	flashMesh->drop();

	if (m_flashNode)
	{
		m_flashNode->setAutomaticCulling(scene::EAC_OFF);
		setupAdditive(m_flashNode->getMaterial(0), additive, glowTex);
		m_flashNode->setVisible(false);
		RenderManager::Get()->registerLDREffectNode(m_flashNode);
	}

	m_flashAge = kFlashTime;
}

void Weapon_GravityGun::destroyEffects()
{
	if (m_beamNode)
	{
		RenderManager::Get()->unregisterLDREffectNode(m_beamNode);
		m_beamNode->remove();
		m_beamNode = nullptr;
	}
	if (m_flashNode)
	{
		RenderManager::Get()->unregisterLDREffectNode(m_flashNode);
		m_flashNode->remove();
		m_flashNode = nullptr;
	}
}

core::vector3df Weapon_GravityGun::muzzleWorld()
{
	// update() runs before the camera and the viewmodel have had their absolute
	// transforms rebuilt for this frame; refresh the chain so the beam leaves
	// the claws rather than where they were last frame.
	if (scene::ISceneNode* parent = m_mesh.node->getParent())
		parent->updateAbsolutePosition();
	m_mesh.node->updateAbsolutePosition();

	core::vector3df p = kMuzzleLocal;
	m_mesh.node->getAbsoluteTransformation().transformVect(p);
	return p;
}

void Weapon_GravityGun::updateBeam(const core::vector3df& eye, const core::vector3df& forward,
                                   const core::vector3df& end, float dt)
{
	m_beamClock += dt;

	if (!m_beamNode)
		return;

	const core::vector3df start = muzzleWorld();

	// Quadratic Bezier with its control point on the AIM RAY, halfway to the end:
	// straight while the prop keeps up, bowing as it lags behind the crosshair —
	// the physgun's bending beam.
	const float along = std::max(0.5f, (end - eye).dotProduct(forward));
	const core::vector3df control = eye + forward * (along * 0.5f);

	core::vector3df points[kBeamSegments];
	core::vector3df tangents[kBeamSegments];

	for (int i = 0; i < kBeamSegments; ++i)
	{
		const float t  = static_cast<float>(i) / static_cast<float>(kBeamSegments - 1);
		const float mt = 1.0f - t;

		points[i]   = start * (mt * mt) + control * (2.0f * mt * t) + end * (t * t);
		tangents[i] = (control - start) * (2.0f * mt) + (end - control) * (2.0f * t);

		if (tangents[i].getLengthSQ() < 1e-10f)
			tangents[i] = forward;
	}

	// Brightness shimmer, shared by every piece so they pulse together
	const float shimmer = 0.85f + 0.15f * sinf(m_beamClock * 47.0f) * sinf(m_beamClock * 13.0f);

	// The node sits at the muzzle and the ribbon vertices are written relative to
	// it. (Originally a sorting fix for the HDR transparent pass; the beam is now
	// an LDR effect node, see createEffects(), but the anchoring is harmless.)
	m_beamNode->setPosition(start);
	m_beamNode->updateAbsolutePosition();

	scene::IMesh* mesh = m_beamNode->getMesh();

	fillRibbon(static_cast<scene::SMeshBuffer*>(mesh->getMeshBuffer(0)), points, tangents,
	           kBeamSegments, eye, start, kBeamGlowWidth * 0.5f, m_beamClock);
	fillRibbon(static_cast<scene::SMeshBuffer*>(mesh->getMeshBuffer(1)), points, tangents,
	           kBeamSegments, eye, start, kBeamCoreWidth * 0.5f, m_beamClock + 0.37f);

	// End glows. Bigger on a held prop, so a catch reads at a glance.
	const float endSize = (m_heldActor ? 0.35f : 0.15f) * shimmer;

	fillQuad(static_cast<scene::SMeshBuffer*>(mesh->getMeshBuffer(2)), start, eye, start, 0.12f);
	fillQuad(static_cast<scene::SMeshBuffer*>(mesh->getMeshBuffer(3)), end,   eye, start, endSize);

	m_beamNode->getMaterial(0).DiffuseColor = scaled(kColorGlow, 0.9f * shimmer);
	m_beamNode->getMaterial(1).DiffuseColor = scaled(kColorCore, 1.0f * shimmer);
	m_beamNode->getMaterial(2).DiffuseColor = scaled(kColorCore, shimmer);
	m_beamNode->getMaterial(3).DiffuseColor = scaled(kColorCore, shimmer);

	m_beamNode->setVisible(true);
}

void Weapon_GravityGun::hideBeam()
{
	if (m_beamNode)
		m_beamNode->setVisible(false);
}

void Weapon_GravityGun::flash(const core::vector3df& at, float size)
{
	// Drawn from the next update(), which knows where the eye is
	m_flashAt   = at;
	m_flashAge  = 0.0f;
	m_flashSize = size;
}

void Weapon_GravityGun::updateFlash(const core::vector3df& eye, float dt)
{
	if (!m_flashNode)
		return;

	if (m_flashAge >= kFlashTime)
	{
		m_flashNode->setVisible(false);
		return;
	}

	// Swells a little while it fades, fast at first — a pop, not a pulse
	const float t    = m_flashAge / kFlashTime;
	const float fade = (1.0f - t) * (1.0f - t);
	const float size = m_flashSize * (1.0f + 0.5f * t);

	// Anchored AT the flash, for the same sorting reason as the beam
	m_flashNode->setPosition(m_flashAt);
	m_flashNode->updateAbsolutePosition();

	fillQuad(static_cast<scene::SMeshBuffer*>(m_flashNode->getMesh()->getMeshBuffer(0)),
	         m_flashAt, eye, m_flashAt, size);

	m_flashNode->getMaterial(0).DiffuseColor = scaled(kColorFlash, fade);
	m_flashNode->setVisible(true);

	m_flashAge += dt;
}
