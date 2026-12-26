#include "Weapon_Bow.h"
#include "WaterBallistics.h"

#include <algorithm>
#include <cmath>

#include "Engine/Brush/BrushManager.h"
#include "Engine/Engine.h"
#include "Engine/Renderer/DecalManager.h"
#include "Utility/Utility.h"

#include "../CameraFX.h"
#include "Game/Explosion.h"
#include "Game/Player/HangingRope.h"
#include "Game/Player/PlayerController.h"

#undef MB_RIGHT

using namespace SPK;
using namespace SPK::IRR;

#define _arrow_mesh(name) "content/mesh/player/weapon/projectile/" name ".glb"
#define _arrow_crosshair(n) "content/texture/ui/crosshair/crosshair" n ".png"

const Weapon_Bow::ArrowKind Weapon_Bow::s_kinds[ARROW_COUNT] =
{
	{ "Arrow",           AMMO_ARROW,        _arrow_mesh("arrow"),        "arrow_plain",  _arrow_crosshair("038") },
	{ "Rope arrow",      AMMO_ARROW,        _arrow_mesh("arrow_rope"),   "arrow_rope",   _arrow_crosshair("175") },
	{ "Light arrow",     AMMO_ARROW_LIGHT,  _arrow_mesh("arrow_light"),  "arrow_light",  _arrow_crosshair("174") },
	{ "Tether arrow",    AMMO_ARROW_TETHER, _arrow_mesh("arrow_tether"), "arrow_tether", _arrow_crosshair("187") },
	{ "Explosive arrow", AMMO_ARROW_BLAST,  _arrow_mesh("arrow_blast"),  "arrow_blast",  _arrow_crosshair("173") },
};

Weapon_Bow* Weapon_Bow::s_live = nullptr;

static const char* const s_fuseSound = "content/sound/effect/dynamite_fuse.wav";
static const char* const s_fuseFx    = "laser_impact";   // as on the thrown dynamite

// Nearest whole frame within [first, last].
static int clampFrame(float frame, int first, int last)
{
	return std::max(first, std::min(last, static_cast<int>(frame + 0.5f)));
}

void Weapon_Bow::precache()
{
	ParticleManager::Get()->precache("spark", _asset_psys("spark"));

	// The first shot would otherwise load its arrow from disk mid-fight.
	for (const ArrowKind& kind : s_kinds)
		RenderManager::Get()->loadMesh(kind.mesh);

	ParticleManager::Get()->precache("explosion", _asset_psys("explosion"));
	ParticleManager::Get()->precache(s_fuseFx, _asset_psys("laser_impact"));
	SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/effect/explosion1.wav", true);
	SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/effect/explosion2.wav", true);
	SoundManager::Get()->sound()->addSoundSourceFromFile(s_fuseSound, true);

	// The crossbow's sounds, standing in until the bow has its own.
	SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/crossbow_stretch.wav", true);
	SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/crossbow_fire_1.wav",  true);
	SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/crossbow_fire_2.wav",  true);
	SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/dryfire.wav", true);
}

void Weapon_Bow::init()
{
	m_descriptor.name = "Player_Weapon_Bow";
	m_descriptor.id = _entity_null_value;

	m_weapon_type = WEAP_BOW;

	// The rig's origin is the player's eye, so the authored framing needs no
	// offset. Tune with the viewmodel debug UI (F2).
	m_viewPositionOffset = irr::core::vector3df(0.0000f, -0.0150f, -0.2800f);
	m_viewRotationOffset = irr::core::vector3df(3.00f, 177.50f, 0.00f);
	m_viewScaleOffset    = irr::core::vector3df(0.01f, 0.01f, 0.01f);

	m_mesh.mesh = _asset_glb("player/weapon/bow_animated");

	m_mesh.trimesh = RenderManager::Get()->loadMesh(m_mesh.mesh);

	// Swap in the stand-in BEFORE the node is created — creating a node in the
	// failure branch and again below orphans the first one.
	const bool usingStandIn = (m_mesh.trimesh == nullptr);
	if (usingStandIn)
	{
		spdlog::warn("PlayerWeapon::init(): failed to load mesh \"{}\", stand-in mesh loaded", m_mesh.mesh);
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

	// Frames from Tools/bow_viewmodel.py. "draw", "lower" and the fire clips are
	// started through playRange(), since they begin part-way or are picked by the
	// draw frame. The equip clip's first ten frames are the hand reaching behind the
	// back with nothing on screen, so it starts after them.
	m_mesh.animationList.emplace_back(sAnimationData("idle",    m_drawStart, m_drawStart, true));
	m_mesh.animationList.emplace_back(sAnimationData("hold",    m_drawEnd,   m_drawEnd,   true));
	m_mesh.animationList.emplace_back(sAnimationData("equip",   11, 28,  false));
	m_mesh.animationList.emplace_back(sAnimationData("unequip", 96, 111, false));

	// Both glTF backends normalise keyframe times to 30 fps Irrlicht frames, so
	// the viewmodel must play at 30 to run at its authored speed.
	m_mesh.fps = 30;
	m_mesh.node->setAnimationSpeed(static_cast<irr::f32>(m_mesh.fps));

	playAnimation("idle"); // safe default until equip() runs

	// Idle and full draw are single frames; the hold-steady motion is procedural.
	enableIdleBreathing(1.0f);

	m_mesh.node->setJointMode(irr::scene::EJUOR_READ);

	m_mesh.animation_call_back = std::make_shared<AnimationCallback>();
	m_mesh.node->setAnimationEndCallback(m_mesh.animation_call_back.get());

	m_mesh.node->setScale(m_viewScaleOffset);

	auto perpixelMat = ShaderMaterialManager::get("phong_perpixel");
	if (perpixelMat != irr::video::EMT_SOLID)
		m_mesh.node->setMaterialType(perpixelMat);

	for (auto i = 0; i < m_mesh.node->getMaterialCount(); i++)
	{
		m_mesh.node->getMaterial(i).Shininess = 0.f;
		m_mesh.node->getMaterial(i).SpecularColor.setAlpha(0);
	}

	// AFTER the material assignment above: this caches the real material type.
	for (int i = 0; i < ARROW_COUNT; i++)
	{
		resolveMeshPart(s_kinds[i].part, m_arrowParts[i]);
		setMeshPartVisible(m_arrowParts[i], false);
	}

	s_live = this;

	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

	if (!player.isValid())
	{
		spdlog::error("In function PlayerWeapon::init() -> WorldManager::Get()->managerSystem()->getEntityByName(\"player\") : Entity \'player\' does not exist");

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
		spdlog::error("In function PlayerWeapon::init() -> player.getComponent<CameraComponent>() : Entity \'player\' does not have specified component");
	}

	RenderManager::Get()->registerViewmodelNode(m_mesh.node);
	m_mesh.node->setVisible(false);

	for (int i = 0; i < ARROW_COUNT; i++)
		m_crosshairs[i] = RenderManager::Get()->driver()->getTexture(s_kinds[i].crosshair);

	// No muzzle flash and no brass: a bow has neither. The effects module is
	// composed purely for its impact handling, so muzzleJointName is nulled (that
	// is what disables the flash and its light) and both pools are left at zero.
	WeaponEffectsDesc fx;
	fx.muzzleJointName = nullptr;
	fx.tracerPoolSize  = 0;
	fx.shellPoolSize   = 0;
	fx.shellMesh       = nullptr;
	fx.impactParticle  = "spark";
	fx.impactDecalSize = 0.12f;
	m_effects.init(m_mesh.node, fx);
}

void Weapon_Bow::destroy()
{
	// Any arrow still in flight owns an ECS entity; dropping the weapon without
	// killing them would strand them in the world.
	for (auto& proj : m_projectiles)
		retire(proj);
	m_projectiles.clear();

	if (s_live == this)
		s_live = nullptr;

	m_effects.destroy();

	RenderManager::Get()->unregisterViewmodelNode(m_mesh.node);
	m_mesh.node->remove();

	WorldManager::Get()->freeEntityID(m_descriptor.id);
}

// A frame range that is not a named clip: one that starts part-way in, or is
// chosen by number.
void Weapon_Bow::playRange(int first, int last, float speed)
{
	setClipSpeed(speed);
	m_mesh.node->setLoopMode(false);
	m_mesh.node->setFrameLoop(first, last);
}

void Weapon_Bow::enterState(State next)
{
	m_state = next;
	m_mesh.animation_call_back->hasAnimationEnded(); // consume stale flag

	switch (next)
	{
	case State::Equipping:   setClipSpeed(1.0f); playAnimation("equip");   break;
	case State::Unequipping: setClipSpeed(1.5f); playAnimation("unequip"); break;
	case State::Holding:     setClipSpeed(1.0f); playAnimation("hold");    break;
	case State::Idle:        setClipSpeed(1.0f); playAnimation("idle");    break;

	// These set their own range before the state changes hands.
	case State::Drawing:
	case State::Loosing:
	case State::Lowering:
	default:
		break;
	}

	updateArrow(m_mesh.node->getFrameNr());
}

void Weapon_Bow::beginDraw()
{
	m_releaseQueued   = false;
	m_drawSoundPlayed = false;
	playRange(m_drawStart, m_drawEnd, m_drawSpeed);
	enterState(State::Drawing);
}

// Back the way it came, from wherever the draw had got to. "lower" is the draw
// clip mirrored frame for frame, so there is no jump.
void Weapon_Bow::beginLower()
{
	const int drawn = clampFrame(m_mesh.node->getFrameNr(), m_drawStart, m_drawEnd);

	playRange(m_lowerStart + (m_drawEnd - drawn), m_lowerEnd, m_lowerSpeed);
	enterState(State::Lowering);
}

void Weapon_Bow::update()
{
	if (!m_mesh.node)
		return;

	const bool  animEnded = m_mesh.animation_call_back->hasAnimationEnded();
	const float frame     = m_mesh.node->getFrameNr();

	updateArrow(frame);
	updateArrowToggle();
	drawCrosshair();

	// Letting go looses the arrow, so a release has to be a real one. The mouse
	// also reads as up when a panel or the console takes it, with the button still
	// physically down; that lowers the bow instead.
	const bool lmb      = InputManager::Get()->isMouseButtonPressed(MB_LEFT);
	const bool lmbTaken = !lmb && InputManager::Get()->isMouseButtonPressed(MB_LEFT, true);
	if (!lmb)
		m_firedThisPress = false;

	switch (m_state)
	{
	// isUnequipping() going false releases WeaponController's pending switch.
	case State::Unequipping:
		if (animEnded)
			unequip();
		return;

	case State::Equipping:
		if (animEnded)
			enterState(State::Idle);
		return;

	case State::Drawing:
		if (!m_drawSoundPlayed && frame >= static_cast<float>(m_nockFrame))
		{
			m_drawSoundPlayed = true;
			SoundManager::Get()->sound()->playRandomized2D(
				"content/sound/weapon/crossbow_stretch", 0.05f, 1, -1.0f, "bow_draw");
		}

		if (lmbTaken && !m_releaseQueued)
		{
			beginLower();
			return;
		}

		// A tap still shoots: the draw carries on to the least it can be loosed at.
		if (!lmb)
			m_releaseQueued = true;

		if (m_releaseQueued && frame >= static_cast<float>(m_looseFrame))
			loose(frame);
		else if (animEnded)
			enterState(State::Holding);
		return;

	case State::Holding:
		if (lmbTaken)
			beginLower();
		else if (!lmb)
			loose(static_cast<float>(m_drawEnd));
		return;

	case State::Loosing:
	case State::Lowering:
		if (!animEnded)
			return;

		if (m_holsterPending)
		{
			m_holsterPending = false;
			playUnequipSound();
			enterState(State::Unequipping);
		}
		else
			enterState(State::Idle);
		return;

	case State::Idle:
	default:
		break;
	}

	// The last of a special arrow is gone: back to the ordinary ones.
	if (arrowsLeft(m_arrow) <= 0 && arrowsLeft(ARROW_PLAIN) > 0)
		selectArrow(ARROW_PLAIN);

	if (lmb && !m_firedThisPress)
	{
		m_firedThisPress = true;

		if (arrowsLeft(m_arrow) > 0)
			beginDraw();
		else
			playEmptyReserveSound();
	}
}

void Weapon_Bow::drawCrosshair()
{
	RenderManager::Get()->renderImage2D(m_crosshairs[m_arrow], _weapon_crosshair_center_position);

	if (m_noticeMs <= 0.0f)
		return;

	// Below the "Take rope" prompt, which can be up at the same time.
	const auto& config = RenderManager::Get()->getConfiguration();
	const irr::s32 y = static_cast<irr::s32>(config.height / 2 + config.height * 60 / 1080);
	RenderManager::Get()->renderText2D(irr::core::stringw(m_notice), TEXT_DEFAULT_FONT::SMALL,
		irr::core::rect<irr::s32>(0, y, static_cast<irr::s32>(config.width), y + 20),
		irr::video::SColor(255, 255, 255, 255), true, false);
}

void Weapon_Bow::notice(const char* text)
{
	m_notice   = text;
	m_noticeMs = 1600.0f;
}

int Weapon_Bow::arrowsLeft(ArrowType type)
{
	auto* weapons = g_PlayerController ? g_PlayerController->weaponController() : nullptr;
	return weapons ? static_cast<int>(weapons->reserveAmmo(s_kinds[type].ammo)) : 0;
}

void Weapon_Bow::selectArrow(ArrowType type)
{
	m_arrow = type;
	notice(s_kinds[type].label);
}

// Live in every state but the holster: the arrow on the string changes too.
void Weapon_Bow::updateArrowToggle()
{
	const bool alt = InputManager::Get()->isMouseButtonPressed(MB_RIGHT);

	if (alt && !m_altWasPressed && !isUnequipping())
	{
		// The next type the player has any of.
		for (int step = 1; step < ARROW_COUNT; step++)
		{
			const ArrowType next = static_cast<ArrowType>((m_arrow + step) % ARROW_COUNT);
			if (arrowsLeft(next) <= 0)
				continue;

			selectArrow(next);
			SoundManager::Get()->sound()->playRandomized2D(
				"content/sound/weapon/dryfire", 0.05f, 1, -1.0f, "bow_arrow_type");
			break;
		}
	}

	m_altWasPressed = alt;
}

// The hand holds an arrow from the quiver until it is loosed or put back.
void Weapon_Bow::updateArrow(float frame)
{
	bool inHand = false;

	switch (m_state)
	{
	case State::Drawing:  inHand = frame >= static_cast<float>(m_grabFrame); break;
	case State::Holding:  inHand = true; break;
	case State::Lowering: inHand = frame <= static_cast<float>(m_lowerEnd - (m_grabFrame - m_drawStart)); break;
	default: break;
	}

	for (int i = 0; i < ARROW_COUNT; i++)
		setMeshPartVisible(m_arrowParts[i], inHand && i == m_arrow);
}

void Weapon_Bow::persist()
{
	const float dt = Engine::Get()->getDeltaTime();

	m_effects.update(dt);
	m_noticeMs -= dt;

	// Arrows keep flying while the bow is holstered.
	updateProjectiles(dt);
}

// How far back the string is at a draw frame, 0..1 of full draw: the PULL row
// Tools/bow_viewmodel.py prints, over its last value.
float Weapon_Bow::pullAt(int drawFrame) // from m_looseFrame to m_drawEnd
{
	static const float pull[m_fireClips] = { 0.47f, 0.60f, 0.71f, 0.81f, 0.88f, 0.94f, 0.99f, 1.0f };
	return pull[drawFrame - m_looseFrame];
}

void Weapon_Bow::loose(float frame)
{
	const int drawn = clampFrame(frame, m_looseFrame, m_drawEnd);
	const float power = pullAt(drawn);

	// Before the clip changes: the arrow is launched from where it is on screen.
	launchArrow(power);
	if (g_PlayerController && g_PlayerController->weaponController())
		g_PlayerController->weaponController()->takeAmmo(s_kinds[m_arrow].ammo, 1);

	addViewKick(
		irr::core::vector3df(0.0f, 0.004f, -0.015f * power),
		irr::core::vector3df(1.2f * power, 0.0f, Engine::Get()->rng()->getFloat(-0.5f, 0.5f)));
	g_CameraFX.addRecoil(-0.35f * power, Engine::Get()->rng()->getFloat(-0.08f, 0.08f));

	SoundManager::Get()->sound()->playRandomized2D(
		"content/sound/weapon/crossbow_fire_", 0.08f, 2, -1.0f, "bow_loose");

	const int first = m_fireStart + (drawn - m_looseFrame) * m_fireStride;
	playRange(first, first + m_fireLength, m_fireSpeed);
	enterState(State::Loosing);
}

// Aimed along an arc that lands on the crosshair at full power.
void Weapon_Bow::launchArrow(float power)
{
	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	if (!player.isValid() || !player.hasComponent<CameraComponent>() || !m_mesh.node)
		return;

	auto& camera = player.getComponent<CameraComponent>();

	// Force the hierarchy current before reading the arrow — the viewmodel is
	// hidden during drawAll(), so OnAnimate() skipped its joints.
	camera.camera->updateAbsolutePosition();
	m_mesh.node->updateAbsolutePosition();
	m_mesh.node->animateJoints();

	irr::core::matrix4 arrowWorld;
	irr::core::vector3df spawnPos;
	if (meshPartWorldTransform(m_arrowParts[m_arrow], arrowWorld))
	{
		spawnPos = m_arrowTipOffset;
		arrowWorld.transformVect(spawnPos);
	}
	else
	{
		spawnPos = m_mesh.node->getAbsolutePosition();
	}

	const irr::core::vector3df aimTarget = getCrosshairAimPoint(m_maxAimRange);

	// Low-arc launch velocity that passes through aimTarget
	irr::core::vector3df launchVelocity;
	{
		irr::core::vector3df toTarget(aimTarget.X - spawnPos.X, 0.0f, aimTarget.Z - spawnPos.Z);
		const float d = toTarget.getLength();
		const float h = aimTarget.Y - spawnPos.Y;

		bool solved = false;
		if (d > 0.01f)
		{
			const float v2   = m_projectileSpeed * m_projectileSpeed;
			const float disc = v2 * v2 - m_gravity * (m_gravity * d * d + 2.0f * h * v2);
			if (disc >= 0.0f)
			{
				// Minus root: the flat solution
				const float tanTheta = (v2 - std::sqrt(disc)) / (m_gravity * d);
				const float theta    = std::atan(tanTheta);

				irr::core::vector3df horizDir = toTarget;
				horizDir.normalize();
				launchVelocity    = horizDir * (m_projectileSpeed * std::cos(theta));
				launchVelocity.Y += m_projectileSpeed * std::sin(theta);
				solved = true;
			}
		}

		if (!solved)
		{
			// Out of range, or so close the horizontal distance is noise
			irr::core::vector3df straight = aimTarget - spawnPos;
			straight.normalize();
			launchVelocity = straight * m_projectileSpeed;
		}
	}

	// The tip is over a metre out from the eye, so up close it can already be
	// through the wall or past the target. The camera is where the player is, and
	// the first sweep starts there; aim from there too, or the arrow would turn back.
	const irr::core::vector3df eye = camera.camera->getAbsolutePosition();
	if ((aimTarget - eye).getLength() <= (spawnPos - eye).getLength() + 0.25f)
	{
		irr::core::vector3df look = aimTarget - eye;
		look.normalize();
		launchVelocity = look * m_projectileSpeed;
	}

	launchVelocity *= power;

	irr::core::vector3df launchDir = launchVelocity;
	launchDir.normalize();

	anax::Entity projectileEntity = WorldManager::Get()->managerSystem()->getWorld().createEntity();

	projectileEntity.addComponent<DescriptorComponent>();
	auto& descriptor          = projectileEntity.getComponent<DescriptorComponent>();
	descriptor.id             = WorldManager::Get()->getNewID();
	descriptor.name           = "bow_arrow_" + std::to_string(descriptor.id);
	descriptor.type           = ET_DYNAMIC;
	descriptor.isSerializable = false;

	projectileEntity.addComponent<TransformComponent>();
	auto& transform           = projectileEntity.getComponent<TransformComponent>();
	transform.position        = spawnPos;
	transform.initialPosition = spawnPos;
	transform.scale           = m_projectileScale;

	const irr::core::vector3df initialRotation = launchDir.getHorizontalAngle();
	transform.rotation        = initialRotation;
	transform.initialRotation = initialRotation;

	projectileEntity.addComponent<RenderComponent>();
	projectileEntity.getComponent<RenderComponent>().isVisible = true;

	projectileEntity.addComponent<MeshComponent>();
	auto& mesh          = projectileEntity.getComponent<MeshComponent>();
	mesh.mesh           = s_kinds[m_arrow].mesh;
	mesh.isPrimitive    = false;
	mesh.isAnimated     = false;
	mesh.isVisible      = true;
	mesh.castShadows    = false;
	mesh.receiveShadows = false;

	if (m_arrow == ARROW_LIGHT)
	{
		projectileEntity.addComponent<LightComponent>();
		auto& light         = projectileEntity.getComponent<LightComponent>();
		light.type          = LT_POINT;
		light.radius        = m_lightRadius;
		light.intensity     = m_lightIntensity;
		light.color_diffuse = irr::video::SColorf(1.0f, 0.74f, 0.40f);
		light.showCorona    = true;
		light.coronaSize    = 0.5f;
	}

	projectileEntity.activate();

	Arrow proj;
	proj.type             = m_arrow;
	proj.entity           = projectileEntity;
	proj.speed            = m_projectileSpeed * power;
	proj.velocity         = launchVelocity;
	proj.previousPosition = eye;
	proj.useTracking      = false;
	proj.isTrackingActive = false;
	proj.targetId         = _entity_null_value;
	proj.distanceTraveled = 0.0f;
	proj.trailParticles   = nullptr;
	proj.isBouncing       = false;
	proj.maxLifetime      = 6000.0f;
	proj.isRope           = m_arrow == ARROW_ROPE;

	m_projectiles.emplace_back(proj);
}

// Surfaces soft or fibrous enough to hold a broadhead. Everything else —
// stone, metal, glass, water, and anything the texture scan could not classify
// — shatters the arrow, which is the safe default: an unrecognised texture gets
// the old behaviour rather than silently littering the level with stuck arrows.
static bool materialHoldsBolt(E_MANAGED_MATERIAL material)
{
	switch (material)
	{
	case MAT_EARTH:
	case MAT_GRAVEL:
	case MAT_CARPET:
	case MAT_WOOD:
		return true;
	default:
		return false;
	}
}

// What the arrow just hit, as a managed material.
//
// Uses the triangle the sweep already returned rather than casting a second ray —
// RaycastResultData carries both the node and the tri, so the material can be
// resolved directly.
static E_MANAGED_MATERIAL surfaceMaterialAt(const RaycastResultData& hit)
{
	if (!hit.node)
		return MAT_INVALID;

	E_MANAGED_MATERIAL material = MAT_INVALID;
	RenderManager::Get()->getNodeTriangleMaterial(hit.node, hit.tri, material);
	return material;
}

// Ropes hold in wooden world BRUSHES and nothing else. A level says where the
// player can climb by where it puts wood, and a brush never moves or goes away
// under the rope. Props and entities are ignored even when they look wooden.
static bool surfaceHoldsRope(const RaycastResultData& hit)
{
	return BrushManager::Get() && BrushManager::Get()->getChunkFromNode(hit.node)
		&& surfaceMaterialAt(hit) == MAT_WOOD;
}

// Swept-raycast flight: an arrow buries itself in a soft surface, shatters on a
// hard one, or expires. The crossbow's, with arrows that weigh something.
void Weapon_Bow::updateProjectiles(float dt)
{
	if (m_projectiles.empty())
		return;

	const float dtSeconds = dt / 1000.0f;

	// Set off after the walk: a blast can kill the player, and whatever else is
	// near, which must not happen while the list is being gone through.
	std::vector<irr::core::vector3df> blasts;

	for (auto it = m_projectiles.begin(); it != m_projectiles.end(); )
	{
		if (!it->entity.isValid() || !it->entity.hasComponent<TransformComponent>())
		{
			it = m_projectiles.erase(it);
			continue;
		}

		auto& transformComp = it->entity.getComponent<TransformComponent>();

		// The node does not exist until the next world refresh, and getPosition()
		// is the ORIGIN until it does. Sweeping before then would kill the arrow
		// against whatever lies between here and there.
		if (!transformComp.node)
		{
			it->lifetime += dt;
			++it;
			continue;
		}

		// Take the arrow out of the raycast world. The sweep ends at its own tip, and
		// on a slow frame its shaft covers the whole step: hitting itself first
		// would hide the wall behind.
		if (!it->orientationApplied)
		{
			transformComp.node->setTriangleSelector(nullptr);
			it->orientationApplied = true;

			// Both are made at the tip, which ends up inside the wall. The glow goes on
			// the crystal and the light further back, to fall on the wall as well.
			if (it->type == ARROW_LIGHT)
			{
				auto& light = it->entity.getComponent<LightComponent>();
				if (light.node)
					light.node->setPosition(irr::core::vector3df(0.0f, 0.0f, -0.45f));
				if (light.coronaNode)
					light.coronaNode->setPosition(irr::core::vector3df(0.0f, 0.0f, -0.10f));
			}
		}

		// Already buried: nothing to sweep, integrate or re-orient. Just run the
		// clock down and clean up. This is what keeps a two-minute lifetime cheap.
		if (it->isStuck)
		{
			if (updateStuck(*it, dt, blasts))
			{
				++it;
				continue;
			}

			retire(*it);
			it = m_projectiles.erase(it);
			continue;
		}

		const irr::core::vector3df currentPos = transformComp.getPosition();

		// Sweep from where it was to where it is, padded either end so a contact
		// exactly on a frame boundary is not missed
		const float arrowRadius = 0.08f;
		irr::core::vector3df rayStart = it->previousPosition;
		irr::core::vector3df rayEnd   = currentPos;

		irr::core::vector3df rayDirection = rayEnd - rayStart;
		const float rayLength = rayDirection.getLength();
		if (rayLength > 0.001f)
		{
			rayDirection.normalize();
			rayStart -= rayDirection * arrowRadius;
			rayEnd   += rayDirection * arrowRadius;
		}

		RaycastResultData hit = RenderManager::Get()->raycastWorldPosition(rayStart, rayEnd, true);

		bool struck = false;
		irr::core::vector3df hitPoint  = currentPos;
		irr::core::vector3df hitNormal(0.0f, 1.0f, 0.0f);
		entityid hitID = _entity_null_value;
		bool     hitIsFlesh = false;
		bool     hitIsCreature = false;   // takes damage and is no physics prop
		anax::Entity hitHost;

		if (hit.hit && hit.node)
		{
			auto& hitEntity = WorldManager::Get()->managerSystem()->getEntityByID(hit.node->getID());

			if (hitEntity.isValid() && hitEntity.hasComponent<DescriptorComponent>())
			{
				auto& hitDescriptor = hitEntity.getComponent<DescriptorComponent>();

				const bool isSelf = it->entity.hasComponent<DescriptorComponent>() &&
					hitDescriptor.id == it->entity.getComponent<DescriptorComponent>().id;

				if (!isSelf && (hitDescriptor.type == ET_STATIC || hitDescriptor.type == ET_DYNAMIC))
				{
					struck    = true;
					hitPoint  = hit.point;
					hitNormal = hit.normal;
					hitID     = hitDescriptor.id;

					// Captured here because hitEntity goes out of scope before the
					// impact-effect decision below.
					hitIsFlesh    = hitEntity.hasComponent<DamageReceiverComponent>();
					hitIsCreature = hitIsFlesh && !hitEntity.hasComponent<PhysicsComponent>();
					hitHost       = hitEntity;
				}
			}
			else if (RenderManager::isWorldGeometryNode(hit.node))
			{
				// Brush chunks / props carry no ECS id — solid surface
				struck    = true;
				hitPoint  = hit.point;
				hitNormal = hit.normal;
			}
		}

		if (struck)
		{
			// Damage lands either way — burying the head in something soft is no
			// reason for it not to have hurt.
			const bool special = it->type >= ARROW_LIGHT;

			if (hitID != _entity_null_value && (!special || hitIsCreature))
			{
				// The arrow's own flight vector is the shot direction here — there is
				// no camera ray, the projectile has been travelling on its own.
				registerHitFeedback(WorldManager::Get()->gameplaySystem()->damageEntity(
					hitID, static_cast<unsigned int>((special ? m_creatureDamage : m_damage) * (it->speed / m_projectileSpeed) * WaterBallistics::projectileScale(*it)),
					DAMAGE_TYPE::DEFAULT,
					DamageContext::fromImpact(hitPoint, hitNormal, it->velocity)));
			}

			const bool soft = materialHoldsBolt(surfaceMaterialAt(hit));

			if (it->type == ARROW_BLAST && hitIsCreature)
			{
				irr::core::vector3df flightDir = it->velocity;
				flightDir.normalize();
				blasts.push_back(hitPoint - flightDir * 0.3f);
			}
			else if (soft || (special && !hitIsCreature))
			{
				irr::core::vector3df flightDir = it->velocity;
				flightDir.normalize();

				stick(*it, hitPoint, soft ? m_stickEmbed : m_shallowEmbed,
					hitID != _entity_null_value ? &hitHost : nullptr, hitID);

				if (!soft)
					m_effects.impact(hitPoint, hitNormal);

				if (it->type == ARROW_TETHER)
					joinTether(static_cast<size_t>(it - m_projectiles.begin()));

				if (it->isRope && surfaceHoldsRope(hit))
				{
					// Tied behind the head, clear of the wall rather than at the
					// nock. No room for a rope leaves an ordinary stuck arrow.
					it->ropeId = HangingRopes::hang(hitPoint - flightDir * 0.28f, AMMO_ARROW);

					if (it->ropeId != 0)
						SoundManager::Get()->sound()->playRandomized2D(
							"content/sound/weapon/crossbow_stretch", 0.03f, 1, -1.0f, "bow_rope");
				}

				// The arrow standing in the surface is the impact feedback.
				++it;
				continue;
			}

			// Hard surface: shatter. Flesh gets no shatter
			// sparks: GoreManager has already put blood at the wound.
			if (!hitIsFlesh)
				m_effects.impact(hitPoint, hitNormal);

			retire(*it);
			it = m_projectiles.erase(it);
			continue;
		}

		// Gravity first, so the orientation below reflects the arc it is now on
		it->velocity.Y -= m_gravity * dtSeconds;

		const irr::core::vector3df nextPos = currentPos + it->velocity * dtSeconds;

		transformComp.position = nextPos;

		irr::core::vector3df dir = it->velocity;
		dir.normalize();
		transformComp.rotation = dir.getHorizontalAngle();

		if (transformComp.node)
		{
			transformComp.node->setPosition(nextPos);
			transformComp.node->setRotation(transformComp.rotation);
			transformComp.node->updateAbsolutePosition();
		}

		WaterBallistics::stepProjectile(*it, it->previousPosition, currentPos);

		it->previousPosition = currentPos;
		it->lifetime += dt;

		if (it->lifetime >= it->maxLifetime)
		{
			retire(*it);
			it = m_projectiles.erase(it);
			continue;
		}

		++it;
	}

	for (const irr::core::vector3df& at : blasts)
	{
		Explosion::Params p;
		p.epicentre = at;
		p.radius    = m_blastRadius;
		p.damage    = m_blastDamage;
		p.force     = m_blastForce;
		Explosion::blast(p);
	}
}

// Everything an arrow owns besides its place in the list.
void Weapon_Bow::retire(Arrow& arrow)
{
	if (arrow.fuseFx && ParticleManager::Get())
		ParticleManager::Get()->destroy(arrow.fuseFx);
	arrow.fuseFx = 0;

	if (arrow.flyingSound)
	{
		arrow.flyingSound.stop();
		arrow.flyingSound = nullptr;
	}

	if (arrow.entity.isValid() && arrow.entity.hasComponent<DescriptorComponent>())
		WorldManager::Get()->killEntityByID(arrow.entity.getComponent<DescriptorComponent>().id);
}

// Clear of the surface it is stuck in, or a wall would hide the blast.
irr::core::vector3df Weapon_Bow::blastPoint(const Arrow& arrow) const
{
	return arrow.previousPosition - arrow.flightDir * 0.35f;
}

void Weapon_Bow::stick(Arrow& arrow, const irr::core::vector3df& hitPoint, float depth, anax::Entity* host, entityid hostID)
{
	arrow.flightDir = arrow.velocity;
	arrow.flightDir.normalize();

	// The origin is the tip, so it goes PAST the contact point by the depth.
	const irr::core::vector3df restPos = hitPoint + arrow.flightDir * depth;

	auto& transform = arrow.entity.getComponent<TransformComponent>();
	transform.position = restPos;
	transform.node->setPosition(restPos);
	transform.node->updateAbsolutePosition();

	arrow.velocity         = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	arrow.previousPosition = restPos;
	arrow.isStuck          = true;
	arrow.lifetime         = 0.0f;
	arrow.maxLifetime      = m_stuckLifetime;

	if (host && host->hasComponent<TransformComponent>())
	{
		irr::scene::ISceneNode* node = host->getComponent<TransformComponent>().node;
		irr::core::matrix4 toHost;
		if (node)
			node->updateAbsolutePosition();
		if (node && node->getAbsoluteTransformation().getInverse(toHost))
		{
			arrow.attached = true;
			arrow.host     = *host;
			arrow.hostID   = hostID;
			arrow.hostTip  = restPos;
			arrow.hostTail = restPos - arrow.flightDir * 0.5f;
			toHost.transformVect(arrow.hostTip);
			toHost.transformVect(arrow.hostTail);
		}
	}

	if (arrow.type == ARROW_BLAST)
	{
		arrow.fuseMs      = m_blastFuse;
		arrow.flyingSound = SoundManager::Get()->sound()->play3D(s_fuseSound, blastPoint(arrow), true);
	}
}

void Weapon_Bow::followHost(Arrow& arrow)
{
	irr::scene::ISceneNode* node = arrow.host.getComponent<TransformComponent>().node;
	if (!node)
		return;

	node->updateAbsolutePosition();
	irr::core::vector3df tip = arrow.hostTip, tail = arrow.hostTail;
	node->getAbsoluteTransformation().transformVect(tip);
	node->getAbsoluteTransformation().transformVect(tail);

	arrow.flightDir = tip - tail;
	arrow.flightDir.normalize();
	arrow.previousPosition = tip;

	auto& transform = arrow.entity.getComponent<TransformComponent>();
	transform.position = tip;
	transform.rotation = arrow.flightDir.getHorizontalAngle();
	transform.node->setPosition(tip);
	transform.node->setRotation(transform.rotation);
	transform.node->updateAbsolutePosition();
}

bool Weapon_Bow::updateStuck(Arrow& arrow, float dt, std::vector<irr::core::vector3df>& blasts)
{
	const bool hostGone = arrow.attached
		&& (!arrow.host.isValid() || !arrow.host.hasComponent<TransformComponent>());

	if (arrow.attached && !hostGone)
		followHost(arrow);

	if (arrow.type == ARROW_BLAST)
	{
		const irr::core::vector3df fuse = arrow.previousPosition - arrow.flightDir * 0.18f;

		if (arrow.fuseFx)
			ParticleManager::Get()->setPosition(arrow.fuseFx, fuse);
		else if ((arrow.fuseFx = ParticleManager::Get()->spawn(s_fuseFx, SPK::IRR::irr2spk(fuse), true)) != 0)
			ParticleManager::Get()->setScale(arrow.fuseFx, 0.3f);

		if (arrow.flyingSound)
			arrow.flyingSound.setPosition(fuse);

		arrow.fuseMs -= dt;
		if (arrow.fuseMs > 0.0f && !hostGone)
			return true;

		blasts.push_back(blastPoint(arrow));
		return false;
	}

	if (hostGone)
		return false;

	// One holding up a rope stays until the rope is taken down, and goes with
	// it: the player has it back in the quiver.
	if (arrow.ropeId != 0)
		return HangingRopes::exists(arrow.ropeId);

	// A tether stays while it holds. Cut some other way, its arrows are litter.
	if (arrow.tether != kNoConstraint)
	{
		if (ConstraintManager::get().isValid(arrow.tether))
			return true;
		arrow.tether = kNoConstraint;
	}

	arrow.lifetime += dt;

	const float left = arrow.maxLifetime - arrow.lifetime;
	if (arrow.type == ARROW_LIGHT && left < m_lightFade)
	{
		auto& light = arrow.entity.getComponent<LightComponent>();
		light.intensity = m_lightIntensity * std::max(0.0f, left / m_lightFade);
		light.update();
	}

	return left > 0.0f;
}

// The arrow at 'index' has just stuck. Ties it to the one waiting, or leaves it
// waiting for the next.
void Weapon_Bow::joinTether(size_t index)
{
	Arrow& arrow = m_projectiles[index];

	Arrow* first = nullptr;
	for (Arrow& other : m_projectiles)
		if (other.waiting)
			first = &other;

	const char* problem = nullptr;

	if (first)
	{
		const auto end = [this](const Arrow& a)
		{
			ConstraintManager::Attach at;
			// Anything without a body of its own is as good as the world.
			if (a.attached && a.host.isValid() && a.host.hasComponent<PhysicsComponent>())
				at.id = a.hostID;
			at.point  = a.previousPosition - a.flightDir * m_tetherRing;
			at.normal = -a.flightDir;
			return at;
		};

		const ConstraintManager::Attach a = end(*first), b = end(arrow);

		if (a.point.getDistanceFrom(b.point) > m_tetherRange)
			problem = "Too far apart";
		else
		{
			std::string error;
			const ConstraintHandle handle =
				ConstraintManager::get().create(constraintDefaults(CT_ROPE, false), a, b, &error);

			if (handle != kNoConstraint)
			{
				first->waiting = false;
				first->tether  = arrow.tether = handle;
				notice("Tethered");
				SoundManager::Get()->sound()->playRandomized2D(
					"content/sound/weapon/crossbow_stretch", 0.03f, 1, -1.0f, "bow_tether");
				return;
			}

			spdlog::info("Weapon_Bow: tether refused: {}", error);
			problem = a.id != _entity_null_value && a.id == b.id
				? "Both ends are on the same thing"
				: "One end has to be on something that moves";
		}

		// Give the first one back and start again from this one.
		if (auto* weapons = g_PlayerController ? g_PlayerController->weaponController() : nullptr)
			weapons->addAmmo(AMMO_ARROW_TETHER, 1);
		first->waiting  = false;
		first->lifetime = first->maxLifetime;
	}

	arrow.waiting = true;
	notice(problem ? problem : "Tether: shoot the other end");
}

// --- Taking them back ------------------------------------------------------------

int Weapon_Bow::aimedArrow(const irr::core::vector3df& eye, const irr::core::vector3df& look, float reach) const
{
	int   best = -1;
	float bestDistance = 0.16f;

	for (size_t i = 0; i < m_projectiles.size(); i++)
	{
		const Arrow& arrow = m_projectiles[i];
		if (!arrow.isStuck || arrow.lifetime >= arrow.maxLifetime
			|| (arrow.type != ARROW_LIGHT && arrow.type != ARROW_TETHER))
			continue;

		// The two lines at their closest, along the shaft that shows.
		for (float back = 0.1f; back <= 0.8f; back += 0.1f)
		{
			const irr::core::vector3df point = arrow.previousPosition - arrow.flightDir * back;
			const float along = (point - eye).dotProduct(look);
			if (along < 0.0f || along > reach)
				continue;

			const float distance = (eye + look * along).getDistanceFrom(point);
			if (distance < bestDistance)
			{
				bestDistance = distance;
				best = static_cast<int>(i);
			}
		}
	}

	return best;
}

const char* Weapon_Bow::takePrompt(const irr::core::vector3df& eye, const irr::core::vector3df& look, float reach)
{
	const int index = s_live ? s_live->aimedArrow(eye, look, reach) : -1;
	if (index < 0)
		return nullptr;

	return s_live->m_projectiles[index].tether != kNoConstraint ? "Take tether" : "Take arrow";
}

void Weapon_Bow::takeAimed(const irr::core::vector3df& eye, const irr::core::vector3df& look, float reach)
{
	const int index = s_live ? s_live->aimedArrow(eye, look, reach) : -1;
	if (index < 0)
		return;

	const ConstraintHandle tether = s_live->m_projectiles[index].tether;

	// Both ends of a tether come back together. updateProjectiles() clears them
	// away: an expired arrow is a finished one.
	for (size_t i = 0; i < s_live->m_projectiles.size(); i++)
	{
		Arrow& arrow = s_live->m_projectiles[i];
		if (static_cast<int>(i) != index && (tether == kNoConstraint || arrow.tether != tether))
			continue;

		if (g_PlayerController && g_PlayerController->weaponController())
			g_PlayerController->weaponController()->addAmmo(s_kinds[arrow.type].ammo, 1);
		arrow.tether   = kNoConstraint;
		arrow.waiting  = false;
		arrow.lifetime = arrow.maxLifetime;
	}

	if (tether != kNoConstraint)
		ConstraintManager::get().remove(tether);

	SoundManager::Get()->sound()->playRandomized2D(
		"content/sound/weapon/insert_shell_shotgun", 0.06f, 1, -1.0f, "arrow_taken");
}

void Weapon_Bow::equip()
{
	m_firedThisPress = true;    // a button already held must not start a draw
	m_holsterPending = false;
	resetViewKick();

	playEquipSound();

	m_mesh.node->setVisible(true);
	m_mesh.node->setPosition(m_viewPositionOffset);
	m_mesh.node->setRotation(m_viewRotationOffset);

	enterState(State::Equipping);
}

void Weapon_Bow::unequip()
{
	m_holsterPending = false;
	enterState(State::Idle);
	m_mesh.node->setVisible(false);
}

void Weapon_Bow::startUnequip()
{
	if (!m_mesh.node || !m_mesh.node->isVisible() || isUnequipping())
		return;

	m_firedThisPress = true;

	switch (m_state)
	{
	// Ease the string down first; update() goes on to the holster.
	case State::Drawing:
	case State::Holding:
		m_holsterPending = true;
		beginLower();
		return;

	case State::Loosing:
	case State::Lowering:
		m_holsterPending = true;
		setClipSpeed(m_lowerSpeed);
		return;

	default:
		playUnequipSound();
		enterState(State::Unequipping);
		return;
	}
}

// Weapons stop ticking when the player dies, so a drawn bow would hang in view
// at full draw through the respawn.
void Weapon_Bow::ownerDied()
{
	m_holsterPending = false;
	m_releaseQueued  = false;
	if (m_mesh.node && m_state != State::Unequipping)
		enterState(State::Idle);
}

void Weapon_Bow::idle()
{
}

void Weapon_Bow::move()
{
}

void Weapon_Bow::fire()
{
}

// Nothing to reload, so R is how to change your mind about a drawn arrow. Holding
// LMB through it does not start another draw.
void Weapon_Bow::reload()
{
	if ((m_state == State::Drawing && !m_releaseQueued) || m_state == State::Holding)
	{
		m_firedThisPress = true;
		beginLower();
	}
}
