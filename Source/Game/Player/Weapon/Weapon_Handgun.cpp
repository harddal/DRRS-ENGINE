#include "Weapon_Handgun.h"
#include "WaterBallistics.h"

#include <algorithm>
#include <string>

// Windows.h defines min/max as macros and this project does not use NOMINMAX.
#undef min
#undef max

#include "Engine/Engine.h"

#undef MB_RIGHT

#include "../CameraFX.h"

#undef MB_RIGHT

using namespace irr;
using namespace SPK;
using namespace SPK::IRR;

namespace
{
	// The gun's root joint. Every moving part hangs off it, so the flash, the
	// brass port and the reload stabilisation all ride the recoil and the reload
	// swings for free. glTF node names are carried through to the joint verbatim,
	// Sketchfab's numeric suffix included.
	const char* const kWeaponJoint = "weapon_039";

	// Ejection port on the right of the slide (Berghmann HC, refit onto this rig
	// by Tools/berghmann_viewmodel.py), in the 'weapon' joint's space, in
	// METRES (this rig's model unit). Measured off the bind pose; Z negated for
	// GltfImport's handedness conversion. -X is the port side: with the
	// viewmodel's 180 degree yaw it reads as screen-right.
	const irr::core::vector3df kPortOffset(-0.015f, 0.141f, -0.055f);

	// Longest axis of a casing, in model units. The gun is ~0.39 long in the
	// same units, which puts a 9 mm case at about this.
	const float kCaseLength = 0.03f;

	// Our own recordings, without extension (playRandomized2D adds it, and would
	// pick up numbered takes). Two are trimmed copies of the take beside them:
	//   pistoldryfire_trim     starts on the hammer fall; the take has 0.27 s of
	//                          trigger pull before it, which would read as lag
	//   pistolmagremove_tight  0.33 s of pause cut from between the catch and the
	//                          magazine coming out, to fit the reload clip
	const char* const kSndDryFire   = "content/sound/weapon/pistrolweaponsounds/pistoldryfire_trim";
	const char* const kSndMagRemove = "content/sound/weapon/pistrolweaponsounds/pistolmagremove_tight";
	const char* const kSndMagInsert = "content/sound/weapon/pistrolweaponsounds/pistolmaginsert";
	const char* const kSndRack      = "content/sound/weapon/pistrolweaponsounds/pistolracksound";

	// The takes are all normalised to full scale, so these set them level with
	// the rest of the pack's handling sounds and under the gunshot.
	const float kVolDryFire   = 0.5f;
	const float kVolMagRemove = 0.6f;
	const float kVolMagInsert = 0.8f;
	const float kVolRack      = 0.2f;
}

void Weapon_Handgun::precache()
{
	ParticleManager::Get()->precache("spark", _asset_psys("spark"));

	for (const char* path : { kSndDryFire, kSndMagRemove, kSndMagInsert, kSndRack })
		SoundManager::Get()->sound()->addSoundSourceFromFile((std::string(path) + ".wav").c_str(), true);

	SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/pistol/fire1.wav", true);
}

void Weapon_Handgun::init()
{
	m_descriptor.name = "Player_Weapon_Handgun";
	m_descriptor.id   = _entity_null_value;

	m_weapon_type     = WEAP_HANDGUN;

	// Placed so the gun lands where the revolver's does on screen: in its idle
	// pose this rig carries the gun ~0.2 further forward and ~0.09 higher than the
	// revolver's rig does, and the scale is 1.0 because the rig is in metres.
	// A starting point derived from the .glb — tune with the F2 window.
	m_viewPositionOffset = irr::core::vector3df(0.1400f, -0.2580f, 0.1950f);
	m_viewRotationOffset = irr::core::vector3df(0.0f, 180.0f, 0.0f);
	m_viewScaleOffset    = irr::core::vector3df(1.0f, 1.0f, 1.0f);

	m_mesh.mesh = _asset_glb("player/weapon/berghmann_animated");

	m_mesh.trimesh = RenderManager::Get()->loadMesh(m_mesh.mesh);

	// Swap in the stand-in BEFORE the node is created — creating a node in the
	// failure branch and again below orphans the first one.
	const bool usingStandIn = (m_mesh.trimesh == nullptr);
	if (usingStandIn)
	{
		spdlog::warn("Weapon_Handgun::init(): failed to load mesh \"{}\", stand-in mesh loaded", m_mesh.mesh);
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

	// Clip table. The .glb has eleven named animations, which GltfImport places
	// end to end in FILE order at 30 fps (seconds * 30, no gaps). The slide
	// behaviour is authored into the asset by Tools/author_pistol_clips.py, which
	// rewrites three of the marketplace clips and appends the last four:
	//
	//   EmptyClipReload  0.0  - 48.5   slide LOCKED until dropped at f41; mag
	//                                  out f7, seated f21
	//   Fire             48.5 - 61.0   hammer falls f49, slide fully back f51,
	//                                  home by f57
	//   Hide             61.0 - 71.0   rest -> away (holster)
	//   Idle             71.0 - 111.0  gentle sway loop (unused: pinned below)
	//   ReloadClip       111.0 - 145.0 slide stays forward; mag out f117,
	//                                  seated f131
	//   Unhide           145.0 - 153.5 away -> rest (unused)
	//   Weild            153.5 - 184.5 away -> rest, off hand works the slide
	//                                  (unused)
	//   FireLast         184.5 - 197.0 Fire, but the slide stays LOCKED at f187
	//   IdleEmpty        197.0 - 237.0 Idle, slide locked (pinned below)
	//   HideEmpty        237.0 - 247.0 Hide, slide locked
	//   UnhideEmpty      247.0 - 255.5 Unhide, slide locked (unused)
	//   Draw             255.5 - 265.5 Hide played BACKWARDS: the draw is the
	//                                  holster reversed, so no hand goes near
	//                                  the slide
	//   DrawEmpty        265.5 - 275.5 HideEmpty backwards, slide locked
	//
	// Where two clips meet they share a key frame, and at Hide/Idle, ReloadClip/
	// Unhide and Unhide/Weild the two keys hold DIFFERENT poses (away vs rest), so
	// every range is pulled in to the whole frame strictly inside its own clip.
	//
	// In every *Empty clip the magazine's top round is collapsed: the open port
	// would otherwise show a round in an empty gun.
	m_mesh.animationList.emplace_back(sAnimationData("reload_empty", 0,   48,  false));
	m_mesh.animationList.emplace_back(sAnimationData("fire",         49,  60,  false));
	m_mesh.animationList.emplace_back(sAnimationData("unequip",      61,  70,  false));
	// Idle is PINNED to one rest frame and all hold-steady motion comes from
	// enableIdleBreathing(), as on the rest of the pack. 110 rather than 71/111:
	// those are boundary frames shared with Hide/ReloadClip keys; 110 is one frame
	// from the end of the authored Idle loop and within 0.2 degrees of rest.
	m_mesh.animationList.emplace_back(sAnimationData("idle",         110, 110, true));
	m_mesh.animationList.emplace_back(sAnimationData("reload",       111, 144, false));
	m_mesh.animationList.emplace_back(sAnimationData("fire_last",    185, 196, false));
	// 236 is 110's twin in the locked-back copy of the Idle loop.
	m_mesh.animationList.emplace_back(sAnimationData("idle_empty",   236, 236, true));
	m_mesh.animationList.emplace_back(sAnimationData("unequip_empty",238, 246, false));
	m_mesh.animationList.emplace_back(sAnimationData("equip",        256, 265, false));
	m_mesh.animationList.emplace_back(sAnimationData("equip_empty",  266, 275, false));

	// Both glTF backends normalise keyframe times to 30 fps Irrlicht frames, so
	// the viewmodel must play at 30 to run at its authored speed.
	m_mesh.fps = 30;
	m_mesh.node->setAnimationSpeed(static_cast<irr::f32>(m_mesh.fps));

	m_mesh.node->setJointMode(irr::scene::EJUOR_READ);

	m_mesh.animation_call_back = std::make_shared<AnimationCallback>();
	m_mesh.node->setAnimationEndCallback(m_mesh.animation_call_back.get());

	playAnimation("idle");

	// The idle clip is pinned to a single frame, so all the hold-steady motion
	// comes from here. Held one-handed, like the revolver.
	enableIdleBreathing(1.15f);

	m_mesh.node->setScale(m_viewScaleOffset);

	auto perpixelMat = ShaderMaterialManager::get("phong_perpixel");
	if (perpixelMat != irr::video::EMT_SOLID)
		m_mesh.node->setMaterialType(perpixelMat);

	for (auto i = 0; i < m_mesh.node->getMaterialCount(); i++)
	{
		m_mesh.node->getMaterial(i).Shininess = 0.f;
		m_mesh.node->getMaterial(i).SpecularColor.setAlpha(0);
	}

	// The reloads tip the gun up to 41 degrees; pin a point partway down the
	// barrel so it tilts in place instead of wandering off screen.
	enableClipStabilization(kWeaponJoint, irr::core::vector3df(0.0f, 0.181f, -0.14f));
	setStabilizationTuneAmount(0.5f);

	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

	if (!player.isValid())
	{
		spdlog::error("In function Weapon_Handgun::init() -> getEntityByName(\"player\") : Entity 'player' does not exist");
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
		spdlog::error("In function Weapon_Handgun::init() -> player.getComponent<CameraComponent>() : Entity 'player' does not have specified component");
	}

	RenderManager::Get()->registerViewmodelNode(m_mesh.node);
	m_mesh.node->setVisible(false);

	m_rounds       = m_magSize;
	m_chamberEmpty = false;

	m_crosshair = RenderManager::Get()->driver()->getTexture("content/texture/ui/crosshair/crosshair038.png");

	// No FIRESPOT empty in this .glb. The offset is the centre of the Berghmann
	// compensator's front face (bind pose), in the weapon joint's space, metres,
	// Z negated for the handedness conversion.
	WeaponEffectsDesc fx;
	fx.muzzleJointName   = kWeaponJoint;
	fx.muzzleJointOffset = irr::core::vector3df(0.0f, 0.177f, -0.271f);
	fx.flashColor        = irr::video::SColor(255, 255, 214, 150);
	fx.flashSize         = 0.45f;
	fx.flashDuration     = 40.0f;
	fx.lightColor        = irr::video::SColorf(1.0f, 0.8f, 0.35f);
	fx.lightRadius       = 3.0f;
	fx.tracerFrequency   = 4;
	fx.tracerPoolSize    = 8;
	// Brass is placed by ejectSpentCase() at the port, so no eject joint.
	fx.shellMesh         = "content/mesh/prop/shells/shellsmall.obj";
	fx.shellEjectJoint   = nullptr;
	fx.shellSpeed        = 5.0f;
	// Casings live 10 s; a fast clicker manages ~5 rounds a second.
	fx.shellPoolSize     = 56;
	fx.impactParticle    = "spark";
	m_effects.init(m_mesh.node, fx);
}

void Weapon_Handgun::destroy()
{
	m_effects.destroy();

	RenderManager::Get()->unregisterViewmodelNode(m_mesh.node);
	m_mesh.node->remove();

	WorldManager::Get()->freeEntityID(m_descriptor.id);
}

// --- State -------------------------------------------------------------------

void Weapon_Handgun::enterState(State next)
{
	m_state = next;
	m_mesh.animation_call_back->hasAnimationEnded(); // consume stale flag

	setClipSpeed(next == State::Firing ? m_fireSpeed : 1.0f); // reload / first draw set their own

	setStabilizationAmount(next == State::Reloading ? stabilizationTuneAmount() : 0.0f);

	switch (next)
	{
	case State::Firing:
		// The shot that empties the magazine leaves the slide on the slide stop.
		playEmptyVariant("fire", "fire_last");
		break;

	case State::Reloading:
		// The clip and its speed are chosen by reload(), which knows whether the
		// chamber is empty; this only resets the bookkeeping.
		m_ammoCredited = false;
		m_magOutPlayed = false;
		m_magInPlayed  = false;
		m_slidePlayed  = false;
		break;

	case State::Equipping:
		// The holster in reverse, so the gun comes out as it went away: chambered
		// or locked back, and no hand goes near the slide.
		playEmptyVariant("equip", "equip_empty");
		break;

	case State::Unequipping:
		playEmptyVariant("unequip", "unequip_empty");
		break;

	case State::Idle:
	default:
		playEmptyVariant("idle", "idle_empty");
		break;
	}
}

// The slide-locked twin of a clip while the gun is empty, if the .glb has it.
void Weapon_Handgun::playEmptyVariant(const char* clip, const char* emptyClip)
{
	playAnimation((m_chamberEmpty && m_mesh.findAnimation(emptyClip)) ? emptyClip : clip);
}

// --- Magazine ----------------------------------------------------------------

void Weapon_Handgun::creditMagazine()
{
	if (m_ammoCredited)
		return;

	m_ammoCredited = true;
	m_rounds += drawFromReserve(m_magSize - m_rounds);
}

void Weapon_Handgun::playDryFire()
{
	SoundManager::Get()->sound()->playRandomized2D(
		kSndDryFire, 0.05f, 1, kVolDryFire, "handgun_dryfire");
}

// Frame-driven, because the skinned magazine has no geometry of its own to
// measure (see the header). Each reload clip passes its own frames; a negative
// slideFrame means the clip never moves the slide, so there is no cue.
void Weapon_Handgun::updateReloadEvents(float frame, int magOut, int magIn, int slideFrame)
{
	const int f = static_cast<int>(frame);

	if (!m_magOutPlayed && f >= magOut - soundLeadFrames(m_removeMagLeadSec))
	{
		m_magOutPlayed = true;
		SoundManager::Get()->sound()->playRandomized2D(
			kSndMagRemove, 0.05f, 1, kVolMagRemove, "handgun_mag");
	}

	if (!m_magInPlayed && f >= magIn - soundLeadFrames(m_insertMagLeadSec))
	{
		m_magInPlayed = true;
		SoundManager::Get()->sound()->playRandomized2D(
			kSndMagInsert, 0.05f, 1, kVolMagInsert, "handgun_mag");
	}

	if (f >= magIn)
		creditMagazine();

	if (!m_slidePlayed && slideFrame >= 0 && f >= slideFrame - soundLeadFrames(m_slideLeadSec))
	{
		m_slidePlayed = true;
		SoundManager::Get()->sound()->playRandomized2D(
			kSndRack, 0.04f, 1, kVolRack, "handgun_slide");
	}
}

// Brass from the port on the frame the slide reaches the back of its travel.
void Weapon_Handgun::ejectSpentCase()
{
	if (!m_mesh.node)
		return;

	irr::scene::IBoneSceneNode* bone = m_mesh.node->getJointNode(kWeaponJoint);
	if (!bone)
		return;

	m_mesh.node->updateAbsolutePosition();
	m_mesh.node->animateJoints();
	bone->updateAbsolutePosition();

	const irr::core::matrix4& world = bone->getAbsoluteTransformation();

	irr::core::vector3df port = kPortOffset;
	world.transformVect(port);

	// Away from the port and up, from the GUN's basis rather than the camera's,
	// so brass leaves correctly whichever way the player faces.
	irr::core::vector3df axisRight(-1.0f, 0.0f, 0.0f);
	irr::core::vector3df axisUp(0.0f, 1.0f, 0.0f);
	world.rotateVect(axisRight);
	world.rotateVect(axisUp);
	axisRight.normalize();
	axisUp.normalize();

	// World units per second. NOT scaled by the joint like the SMG's: that rig is
	// in centimetres under a 0.01 node, so its joint scale carries the 0.01 this
	// figure already includes; this rig's joint scale is 1.
	const float speed = 2.4f;

	const irr::core::vector3df velocity =
		axisRight * speed * Engine::Get()->rng()->getFloat(0.8f, 1.2f) +
		axisUp    * speed * Engine::Get()->rng()->getFloat(0.4f, 0.7f);

	// The casing mesh's long axis is Z, which in this joint's space already lies
	// along the barrel; the 180 degree turn puts its mouth FORWARD, the way a case
	// leaves the chamber. A LOCAL turn, since the right operand applies first
	// under Irrlicht's operator* — same as the SMG's.
	irr::core::matrix4 flip;
	flip.setRotationDegrees(irr::core::vector3df(0.0f, 180.0f, 0.0f));
	const irr::core::matrix4 oriented = world * flip;

	const irr::core::vector3df& extent = m_effects.shellMeshExtent();
	const float longest = std::max(extent.X, std::max(extent.Y, extent.Z));
	const float s = (longest > 0.0f) ? (kCaseLength * world.getScale().X) / longest : 1.0f;

	m_effects.spawnShellAt(port, oriented.getRotationDegrees(), velocity,
	                       irr::core::vector3df(s, s, s));
}

// --- Frame loop --------------------------------------------------------------

void Weapon_Handgun::update()
{
	if (!m_mesh.node || !m_mesh.node->isVisible())
		return;

	const float currentTime = Engine::Get()->getCurrentTime();
	const float dt          = Engine::Get()->getDeltaTime() / 1000.0f;

	const bool animEnded = m_mesh.animation_call_back->hasAnimationEnded();
	const irr::f32 frame = m_mesh.node->getFrameNr();

	const bool lmb     = InputManager::Get()->isMouseButtonPressed(MB_LEFT);
	const bool pressed = lmb && !m_triggerHeld;
	m_triggerHeld = lmb;

	m_bloom -= m_bloomDecay * dt;
	if (m_bloom < 0.0f)
		m_bloom = 0.0f;

	switch (m_state)
	{
	case State::Unequipping:
		if (animEnded)
			unequip();
		return;

	case State::Equipping:
		if (animEnded)
			enterState(State::Idle);

		RenderManager::Get()->renderImage2D(m_crosshair, _weapon_crosshair_center_position);
		return;

	case State::Reloading:
		if (m_chamberEmpty)
			updateReloadEvents(frame, m_magOutFrameEmpty, m_magInFrameEmpty, m_slideFrameEmpty);
		else
			updateReloadEvents(frame, m_magOutFrame, m_magInFrame, -1); // round still chambered

		if (animEnded)
		{
			// Seated by the end whatever the frame rate did on the way.
			creditMagazine();

			// Either way there is a round chambered now: the empty clip ends by
			// dropping the slide, the tactical one never opened it.
			m_chamberEmpty = false;

			enterState(State::Idle);
		}
		break;

	case State::Firing:
	case State::Idle:
	default:
		if (m_ejectPending && frame >= static_cast<irr::f32>(m_ejectAtFrame))
		{
			m_ejectPending = false;
			ejectSpentCase();
		}

		if (m_state == State::Firing && animEnded)
			enterState(State::Idle);

		if (!stabilizationRestValid() && m_state == State::Idle)
		{
			m_mesh.node->updateAbsolutePosition();
			m_mesh.node->animateJoints();
			captureStabilizationRest();
		}

		if (pressed && (currentTime - m_lastFireTime) >= m_fireInterval)
		{
			if (m_rounds > 0)
			{
				m_lastFireTime = currentTime;
				fire();
			}
			else
			{
				playDryFire();
			}
		}
		break;
	}

	RenderManager::Get()->renderImage2D(m_crosshair, _weapon_crosshair_center_position);
}

void Weapon_Handgun::persist()
{
	m_effects.update(Engine::Get()->getDeltaTime());
}

void Weapon_Handgun::equip()
{
	m_mesh.node->setVisible(true);
	m_mesh.animation_call_back->hasAnimationEnded();

	m_bloom        = 0.0f;
	m_triggerHeld  = true; // a button held through the switch is not a new press
	m_ejectPending = false;
	resetViewKick();

	playEquipSound();

	enterState(State::Equipping);

	if (!m_mesh.findAnimation("equip"))
		enterState(State::Idle);
}

void Weapon_Handgun::unequip()
{
	m_state = State::Idle;

	setClipSpeed(1.0f);
	setStabilizationAmount(0.0f);

	m_ejectPending = false;

	m_mesh.node->setVisible(false);
}

void Weapon_Handgun::startUnequip()
{
	if (!m_mesh.node || !m_mesh.node->isVisible() || m_state == State::Unequipping)
		return;

	// A switch away mid-reload leaves the magazine as it was: the credit only
	// lands once the new one is seated, as with every other weapon in the pack.
	setClipSpeed(1.0f);
	setStabilizationAmount(0.0f);

	m_ejectPending = false;

	playUnequipSound();

	if (m_mesh.findAnimation("unequip"))
		enterState(State::Unequipping);
	else
		unequip();
}

void Weapon_Handgun::idle() {}
void Weapon_Handgun::move() {}

// --- Firing ------------------------------------------------------------------

void Weapon_Handgun::fire()
{
	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	if (!player.isValid() || !player.hasComponent<CameraComponent>() || !m_mesh.node)
		return;

	// A shot fired before the previous case left still owes that case.
	if (m_ejectPending)
		ejectSpentCase();

	m_rounds--;

	if (m_rounds <= 0)
		m_chamberEmpty = true;

	// Set before enterState(): it picks "fire_last" off m_chamberEmpty, and the
	// slide reaches the back of its travel on that clip's own frame.
	m_ejectAtFrame = m_chamberEmpty ? m_ejectFrameLast : m_ejectFrame;

	enterState(State::Firing);
	m_ejectPending = true;

	addViewKick(
		irr::core::vector3df(0.0f, 0.010f, -0.028f),
		irr::core::vector3df(2.6f, 0.0f, Engine::Get()->rng()->getFloat(-0.8f, 0.8f)));

	auto& camera = player.getComponent<CameraComponent>();

	camera.camera->updateAbsolutePosition();
	m_mesh.node->updateAbsolutePosition();
	m_mesh.node->animateJoints();

	// The same point the flash is drawn at, by construction
	const irr::core::vector3df muzzlePos = m_effects.muzzleWorldPosition();

	irr::core::vector3df target    = camera.camera->getTarget();
	irr::core::vector3df cameraPos = camera.camera->getAbsolutePosition();
	irr::core::vector3df forward   = (target - cameraPos).normalize();

	irr::core::vector3df up(0, 1, 0);
	irr::core::vector3df right = forward.crossProduct(up).normalize();
	irr::core::vector3df down  = right.crossProduct(forward).normalize();

	irr::core::vector3df direction = getAimDirection(muzzlePos);

	const float spread = m_spreadMin + m_bloom;
	const float capped = (spread > m_spreadMax) ? m_spreadMax : spread;

	const float spreadRight = Engine::Get()->rng()->getFloat(-capped, capped);
	const float spreadDown  = Engine::Get()->rng()->getFloat(-capped, capped);
	direction = (direction + right * spreadRight + down * spreadDown).normalize();

	m_bloom += m_bloomPerShot;

	const irr::core::vector3df rayEnd = muzzlePos + direction * 1000.0f;

	// Water does not stop the shot; pierce() walks the ray through any water on
	// the way and returns a MISS once the round runs out of penetration.
	const WaterBallistics::Shot shot = WaterBallistics::pierce(muzzlePos, rayEnd);
	const RaycastResultData& raycastResult = shot.hit;

	if (raycastResult.hit && raycastResult.node)
	{
		auto& hitEntity = WorldManager::Get()->managerSystem()->getEntityByID(raycastResult.node->getID());

		if (hitEntity.isValid() && hitEntity.hasComponent<DescriptorComponent>())
		{
			auto& hitDescriptor = hitEntity.getComponent<DescriptorComponent>();

			if (hitDescriptor.type == ET_STATIC || hitDescriptor.type == ET_DYNAMIC)
			{
				registerHitFeedback(
					WorldManager::Get()->gameplaySystem()->damageEntity(hitDescriptor.id, shot.scaled(m_damage), DAMAGE_TYPE::BULLET,
						DamageContext::fromImpact(raycastResult.point, raycastResult.normal,
							raycastResult.ray.getVector())));

				// Flesh gets its feedback from GoreManager; sparks are for hard surfaces.
				if (!hitEntity.hasComponent<DamageReceiverComponent>())
					m_effects.impact(raycastResult.point, raycastResult.normal);
			}
		}
		else if (RenderManager::isWorldGeometryNode(raycastResult.node))
		{
			m_effects.impact(raycastResult.point, raycastResult.normal);
		}
	}

	m_effects.spawnTracer(muzzlePos, shot.endPoint);

	m_effects.muzzleFlash();

	g_CameraFX.addRecoil(-0.9f, Engine::Get()->rng()->getFloat(-0.3f, 0.3f));

	SoundManager::Get()->sound()->playRandomized2D(
		"content/sound/weapon/pistol/fire", 0.06f, 6, 0.65f, "handgun_fire");
}

void Weapon_Handgun::reload()
{
	if (m_state != State::Idle && m_state != State::Firing)
		return;

	if (m_rounds >= m_magSize)
		return; // nothing to top up

	if (reserveRemaining() <= 0)
	{
		playDryFire(); // this gun's own click rather than the shared one
		return;
	}

	if (!m_mesh.node)
		return;

	// A case still owed from the last shot leaves before the hands get busy.
	if (m_ejectPending)
	{
		m_ejectPending = false;
		ejectSpentCase();
	}

	enterState(State::Reloading);

	if (m_chamberEmpty)
	{
		setClipSpeed(m_emptySpeed);
		playAnimation("reload_empty");
	}
	else
	{
		setClipSpeed(m_reloadSpeed);
		playAnimation("reload");
	}
}
