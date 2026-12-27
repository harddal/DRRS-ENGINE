#include "Weapon_Sword.h"

#include <algorithm>
#include <cmath>
#include <string>

#include "Engine/Engine.h"
#include "Engine/Physics/Cloth/ClothManager.h"

#include "Game/IPlayerController.h"

#include "../CameraFX.h"

// Windows.h defines these as macros, and this project does not use NOMINMAX
#undef min
#undef max
#undef MB_RIGHT
#undef MB_MIDDLE

using namespace SPK;
using namespace SPK::IRR;

namespace
{
	// NOT named fire*: the knife and pitchfork play "sword/fire", which would pick
	// numbered variants up.
	const char* const k_swings[] =
	{
		"content/sound/weapon/sword/swing_1.wav",
		"content/sound/weapon/sword/swing_2.wav",
		"content/sound/weapon/sword/swing_3.wav",
		"content/sound/weapon/sword/swing_4.wav",
	};
	constexpr int k_swingCount = sizeof(k_swings) / sizeof(k_swings[0]);

	const char* const k_draw     = "content/sound/weapon/sword/draw.wav";
	const char* const k_cutFlesh = "content/sound/weapon/sword/cut_flesh.wav";

	// Variant base name: files 1-3 follow the underscore
	const char* const k_clang = "content/sound/weapon/sword/clang_";

	// The swing sound starts this many frames before contact, so that it peaks as
	// the blade crosses the view. Later than a double click, so a slash called off
	// for a stab never sounds.
	constexpr int k_swingLead = 4;

	// Two clicks closer together than this are a stab. Shorter than a slash's
	// wind-up (11 frames, 367 ms), so the slash can always still be called off.
	constexpr float k_doubleClickMs = 150.0f;

	// ...but only when the first of them came after a pause this long. Spamming the
	// button can be as fast as a double click, and spam has to keep slashing.
	constexpr float k_clickPauseMs = 400.0f;

	constexpr float k_fadeMs = 100.0f;

	// The guard: how much of a hit still gets through, and how far to either side
	// of the view it covers (cosine of the half angle: 60 degrees)
	constexpr float k_blockLeak = 0.2f;
	constexpr float k_blockCos  = 0.5f;

	// Frames from Tools/sword_viewmodel.py: clip start + the key the script gives
	// the contact and the held follow-through.
	//                                     clip      hit  chain dmg reach rays arc   roll   pitch  type
	constexpr Weapon_Sword::Attack kThrust { "thrust", 104, 0,   50, 3.0f, 1,  0.0f,   0.0f, 1.10f, DAMAGE_TYPE::PIERCE };
	constexpr Weapon_Sword::Attack kSlash2 { "slash2",  65, 70,  38, 2.6f, 5, 70.0f,  -8.0f, 0.98f, DAMAGE_TYPE::SLASH };
	constexpr Weapon_Sword::Attack kSlash1 { "slash1",  29, 33,  35, 2.6f, 5, 70.0f,  30.0f, 0.90f, DAMAGE_TYPE::SLASH };
	constexpr Weapon_Sword::Attack kHeavy  { "heavy",  142, 0,   80, 2.7f, 5, 50.0f,  80.0f, 0.80f, DAMAGE_TYPE::SLASH };
}

void Weapon_Sword::precache()
{
	ParticleManager::Get()->precache("spark", _asset_psys("spark"));

	auto* sound = SoundManager::Get()->sound();

	for (const char* swing : k_swings)
		sound->addSoundSourceFromFile(swing, true);

	for (int i = 1; i <= 3; ++i)
		sound->addSoundSourceFromFile((k_clang + std::to_string(i) + ".wav").c_str(), true);

	sound->addSoundSourceFromFile(k_draw, true);
	sound->addSoundSourceFromFile(k_cutFlesh, true);
}

void Weapon_Sword::init()
{
	m_descriptor.name = "Player_Weapon_Sword";
	m_descriptor.id = _entity_null_value;

	m_weapon_type = WEAP_SWORD;

	// The knife's offset, because it is the knife's rig. EYE in the script is this
	// same point, so changing it here shifts every authored pose.
	m_viewPositionOffset = irr::core::vector3df(0.1200f, -0.0650f, 0.3100f);
	m_viewRotationOffset = irr::core::vector3df(0.0f, 180.0f, 0.0f);
	m_viewScaleOffset    = irr::core::vector3df(0.01f, 0.01f, 0.01f);

	m_mesh.mesh = _asset_glb("player/weapon/sword_animated");

	m_mesh.trimesh = RenderManager::Get()->loadMesh(m_mesh.mesh);

	// Swap in the stand-in BEFORE the node is created — creating a node in the
	// failure branch and again below orphans the first one.
	const bool usingStandIn = (m_mesh.trimesh == nullptr);
	if (usingStandIn)
	{
		spdlog::warn("Weapon_Sword::init(): failed to load mesh \"{}\", stand-in mesh loaded", m_mesh.mesh);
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

	// The FRAMES lines Tools/sword_viewmodel.py prints
	m_mesh.animationList.emplace_back(sAnimationData("idle",    1,   1,   true));
	m_mesh.animationList.emplace_back(sAnimationData("equip",   3,   16,  false));
	m_mesh.animationList.emplace_back(sAnimationData("slash1",  18,  53,  false));
	m_mesh.animationList.emplace_back(sAnimationData("slash2",  55,  90,  false));
	m_mesh.animationList.emplace_back(sAnimationData("thrust",  92,  123, false));
	m_mesh.animationList.emplace_back(sAnimationData("heavy",   125, 167, false));
	m_mesh.animationList.emplace_back(sAnimationData("unequip", 169, 178, false));
	m_mesh.animationList.emplace_back(sAnimationData("block",   180, 186, false));
	m_mesh.animationList.emplace_back(sAnimationData("unblock", 188, 196, false));

	// Both glTF backends normalise keyframe times to 30 fps Irrlicht frames
	m_mesh.fps = 30;
	m_mesh.node->setAnimationSpeed(static_cast<irr::f32>(m_mesh.fps));

	m_mesh.node->setJointMode(irr::scene::EJUOR_READ);

	m_mesh.animation_call_back = std::make_shared<AnimationCallback>();
	m_mesh.node->setAnimationEndCallback(m_mesh.animation_call_back.get());

	play("idle"); // safe default until equip() runs

	// The idle is a single frame; the hold-steady motion is procedural
	enableIdleBreathing(1.0f);

	m_mesh.node->setScale(m_viewScaleOffset);

	auto perpixelMat = ShaderMaterialManager::get("phong_perpixel");
	if (perpixelMat != irr::video::EMT_SOLID)
		m_mesh.node->setMaterialType(perpixelMat);

	for (auto i = 0; i < m_mesh.node->getMaterialCount(); i++)
	{
		m_mesh.node->getMaterial(i).Shininess = 0.f;
		m_mesh.node->getMaterial(i).SpecularColor.setAlpha(0);
	}

	m_hitThisSwing.reserve(8);

	if (!usingStandIn && m_mesh.trimesh->getMeshType() == irr::scene::EAMT_SKINNED)
		m_sampler.bind(static_cast<irr::scene::ISkinnedMesh*>(m_mesh.trimesh));

	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

	if (!player.isValid())
	{
		spdlog::error("In function Weapon_Sword::init() -> getEntityByName(\"player\") : Entity 'player' does not exist");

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
		spdlog::error("In function Weapon_Sword::init() -> player.getComponent<CameraComponent>() : Entity 'player' does not have specified component");
	}

	RenderManager::Get()->registerViewmodelNode(m_mesh.node);
	m_mesh.node->setVisible(false);
}

void Weapon_Sword::destroy()
{
	if (!m_mesh.node)
		return;

	RenderManager::Get()->unregisterViewmodelNode(m_mesh.node);
	m_mesh.node->remove();
	m_mesh.node = nullptr;

	WorldManager::Get()->freeEntityID(m_descriptor.id);
}

void Weapon_Sword::update()
{
	if (!m_mesh.node || !m_mesh.node->isVisible())
		return;

	const bool animEnded = m_mesh.animation_call_back->hasAnimationEnded();

	// Read every tick, not only at rest: a press during a swing queues the next
	static bool ml = false, mr = false;
	const bool light = InputManager::Get()->getMousePressOnce(MOUSE_BUTTON::MB_LEFT, &ml);
	const bool heavy = InputManager::Get()->getMousePressOnce(MOUSE_BUTTON::MB_RIGHT, &mr);

	m_sinceClick += Engine::Get()->getDeltaTime();
	updateFade();

	// isUnequipping() going false is what lets WeaponController draw the next weapon
	if (m_isUnequipping)
	{
		if (animEnded)
			unequip();

		return;
	}

	if (m_isEquipping)
	{
		if (animEnded)
		{
			m_isEquipping = false;
			idle();
		}

		return;
	}

	if (m_block != Block::NONE)
	{
		updateBlock(animEnded, light);
		return;
	}

	if (m_attack)
	{
		const irr::f32 frame = m_mesh.node->getFrameNr();

		if (light)
		{
			const Attack& wanted = pickLightAttack();

			if (&wanted == &kThrust && !m_next && !m_damageDone && m_attack != &kThrust && m_attack != &kHeavy)
			{
				// Second click of a pair: the slash the first one began turns into a
				// stab. Part of its draw-back is skipped, the wind-up stood in for it.
				startSwing(kThrust, k_fadeMs, 4);
				return;
			}

			m_next = &wanted;
		}

		if (!m_swingHeard && frame >= static_cast<irr::f32>(m_attack->contactFrame - k_swingLead))
		{
			m_swingHeard = true;

			SoundManager::Get()->sound()->play2D(k_swings[Engine::Get()->rng()->getInt(0, k_swingCount - 1)],
				false, 0, -1.0f, nullptr, false,
				m_attack->whooshPitch + Engine::Get()->rng()->getFloat(-0.04f, 0.04f));
		}

		// The strike lands when the blade visually reaches the target
		if (!m_damageDone && (animEnded || frame >= static_cast<irr::f32>(m_attack->contactFrame)))
		{
			m_damageDone = true;
			performStrike();
		}

		if (animEnded)
		{
			const Attack* next = m_next;

			m_attack = nullptr;
			m_next   = nullptr;
			idle();

			if (next)
				startSwing(*next);
		}
		else if (m_next && m_attack->chainFrom > 0
			&& frame >= static_cast<irr::f32>(m_attack->chainFrom))
		{
			startSwing(*m_next, k_fadeMs);
		}

		return;
	}

	if (animEnded)
		idle();

	if (light)
		startSwing(pickLightAttack());
	else if (heavy)
		startSwing(kHeavy);
	else if (InputManager::Get()->isMouseButtonPressed(MOUSE_BUTTON::MB_MIDDLE))
		startBlock();
}

void Weapon_Sword::setBlock(Block block)
{
	m_block = block;

	// For the script-side player::isBlocking()
	if (g_PlayerController)
		g_PlayerController->setIsBlocking(block == Block::RAISED);
}

bool Weapon_Sword::blockHit(const DamageContext& ctx, unsigned int& damage)
{
	if (m_block != Block::RAISED || !ctx.melee)
		return false;

	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	if (!player.isValid() || !player.hasComponent<CameraComponent>())
		return false;

	auto* camera = player.getComponent<CameraComponent>().camera;

	irr::core::vector3df eye     = camera->getAbsolutePosition();
	irr::core::vector3df forward = camera->getTarget() - eye;
	irr::core::vector3df toward  = ctx.attackerPos - eye;

	// Compass bearing only: looking down at a crawler still guards against it
	forward.Y = toward.Y = 0.0f;

	if (forward.getLength() > 0.01f && toward.getLength() > 0.01f
		&& forward.normalize().dotProduct(toward.normalize()) < k_blockCos)
		return false;

	const bool         heavy    = damage >= 10;
	const unsigned int incoming = damage;

	damage = static_cast<unsigned int>(static_cast<float>(damage) * k_blockLeak);

	spdlog::debug("Weapon_Sword: blocked a hit of {}, {} got through", incoming, damage);

	SoundManager::Get()->sound()->playRandomized2D(k_clang, 0.06f, 3);

	// The blade is knocked back towards the player
	addViewKick(
		irr::core::vector3df(0.0f, -0.01f, heavy ? -0.05f : -0.03f),
		irr::core::vector3df(heavy ? -4.0f : -2.5f, 0.0f, Engine::Get()->rng()->getFloat(-2.0f, 2.0f)));

	g_CameraFX.addShake(heavy ? 1.0f : 0.6f, 120.0f);

	return true;
}

void Weapon_Sword::startBlock()
{
	m_mesh.animation_call_back->hasAnimationEnded(); // consume stale flag

	if (!play("block"))
		return;

	setBlock(Block::RAISED);
	m_next   = nullptr;
}

void Weapon_Sword::updateBlock(bool animEnded, bool light)
{
	if (m_block == Block::RAISED)
	{
		// A tap still finishes the raise: "unblock" starts from the full guard
		const sAnimationData* clip = m_mesh.findAnimation("block");
		const bool up = animEnded || !clip || m_mesh.node->getFrameNr() >= static_cast<irr::f32>(clip->frames.Y);

		if (!up || InputManager::Get()->isMouseButtonPressed(MOUSE_BUTTON::MB_MIDDLE))
			return;

		if (play("unblock"))
		{
			setBlock(Block::LOWERING);
			return;
		}

		setBlock(Block::NONE);
		idle();
		return;
	}

	// A slash pressed while the guard comes down waits for the idle it starts from
	if (light)
		m_next = &pickLightAttack();

	if (!animEnded)
		return;

	const Attack* next = m_next;

	setBlock(Block::NONE);
	m_next   = nullptr;
	idle();

	if (next)
		startSwing(*next);
}

void Weapon_Sword::equip()
{
	m_mesh.node->setVisible(true);

	m_mesh.animation_call_back->hasAnimationEnded(); // consume stale flag

	m_attack        = nullptr;
	setBlock(Block::NONE);
	m_next          = nullptr;
	m_isUnequipping = false;
	m_isEquipping   = true;

	SoundManager::Get()->sound()->play2D(k_draw);

	if (!play("equip"))
	{
		m_isEquipping = false;
		idle();
	}
}

void Weapon_Sword::startUnequip()
{
	// Already hidden, or mid-holster: don't restart the clip
	if (!m_mesh.node || !m_mesh.node->isVisible() || m_isUnequipping)
		return;

	m_mesh.animation_call_back->hasAnimationEnded(); // consume stale flag

	m_attack      = nullptr;
	setBlock(Block::NONE);
	m_next        = nullptr;
	m_isEquipping = false;

	playUnequipSound();

	if (play("unequip"))
		m_isUnequipping = true; // update() calls unequip() when the clip ends
	else
		unequip();
}

void Weapon_Sword::unequip()
{
	m_attack        = nullptr;
	setBlock(Block::NONE);
	m_next          = nullptr;
	m_isUnequipping = false;
	m_isEquipping   = false;

	m_mesh.node->setVisible(false);
}

void Weapon_Sword::idle()
{
	play("idle");
}

void Weapon_Sword::move()
{

}

// Attacks are edge-triggered and driven from update()
void Weapon_Sword::fire()
{

}

void Weapon_Sword::reload()
{

}

const Weapon_Sword::Attack& Weapon_Sword::pickLightAttack()
{
	const bool paired = m_canPair && m_sinceClick <= k_doubleClickMs;

	m_canPair    = m_sinceClick >= k_clickPauseMs;
	m_sinceClick = 0.0f;

	if (paired)
		return kThrust;

	return Engine::Get()->rng()->getInt(0, 1) == 0 ? kSlash1 : kSlash2;
}

bool Weapon_Sword::play(const char* clip)
{
	endFade();

	return playAnimation(clip);
}

void Weapon_Sword::captureFadePose()
{
	if (!m_sampler.isBound())
		return;

	// Mid-fade, what is on screen is the blend and not the clip
	if (m_fadeMs > 0.0f)
	{
		m_fadeFrom = m_fadePose;
		return;
	}

	const sAnimationData& clip = m_mesh.lastPlayedAnimation;

	m_sampler.sample(m_mesh.node->getFrameNr(),
		static_cast<float>(clip.frames.X), static_cast<float>(clip.frames.Y), false, m_fadeFrom);
}

void Weapon_Sword::updateFade()
{
	if (m_fadeMs <= 0.0f)
		return;

	m_fadeTime += Engine::Get()->getDeltaTime();

	if (m_fadeTime >= m_fadeMs)
	{
		endFade();
		return;
	}

	const sAnimationData& clip = m_mesh.lastPlayedAnimation;
	AnimPose to;

	m_sampler.sample(m_mesh.node->getFrameNr(),
		static_cast<float>(clip.frames.X), static_cast<float>(clip.frames.Y), false, to);

	m_fadePose = m_fadeFrom;
	blendPoseInto(m_fadePose, to, animEase(m_fadeTime / m_fadeMs));

	m_mesh.node->setExternalPose(m_fadePose.joints);
}

void Weapon_Sword::endFade()
{
	if (m_fadeMs <= 0.0f)
		return;

	m_fadeMs = 0.0f;
	m_mesh.node->clearExternalPose(); // back to plain clip playback
}

void Weapon_Sword::startSwing(const Attack& attack, float fadeMs, int skipFrames)
{
	// A contact frame outside its clip fails silently — no damage, or damage on
	// frame one — and this table is copied by hand from the script's output.
	if (const sAnimationData* clip = m_mesh.findAnimation(attack.anim))
	{
		if (attack.contactFrame < clip->frames.X || attack.contactFrame > clip->frames.Y)
			spdlog::error("Weapon_Sword::startSwing(): contact frame {} is outside clip '{}' ({}-{})",
				attack.contactFrame, attack.anim, clip->frames.X, clip->frames.Y);
	}

	m_mesh.animation_call_back->hasAnimationEnded(); // consume stale flag

	if (fadeMs > 0.0f)
		captureFadePose();

	if (!play(attack.anim))
		return;

	if (skipFrames > 0)
		m_mesh.node->setCurrentFrame(static_cast<irr::f32>(m_mesh.lastPlayedAnimation.frames.X + skipFrames));

	if (fadeMs > 0.0f && !m_fadeFrom.empty())
	{
		m_fadeMs   = fadeMs;
		m_fadeTime = 0.0f;
		m_fadePose = m_fadeFrom;
		m_mesh.node->setExternalPose(m_fadePose.joints);
	}

	spdlog::debug("Weapon_Sword: {}", attack.anim);

	m_attack     = &attack;
	m_damageDone = false;
	m_swingHeard = false;
	m_next       = nullptr;

	m_hitThisSwing.clear();

	// The view leans with the cut
	const float lean = attack.rays > 1 ? std::cos(attack.rollDegrees * irr::core::DEGTORAD) : 0.0f;

	g_CameraFX.addRecoil(0.8f, (&attack == &kSlash2 ? 0.4f : -0.4f) * lean);

	addViewKick(
		irr::core::vector3df(0.0f, -0.01f, 0.03f),
		irr::core::vector3df(-1.5f, 0.0f, Engine::Get()->rng()->getFloat(-1.0f, 1.0f)));
}

void Weapon_Sword::performStrike()
{
	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	if (!player.isValid() || !player.hasComponent<CameraComponent>())
		return;

	const Attack& attack = *m_attack;

	auto& camera = player.getComponent<CameraComponent>();

	const irr::core::vector3df cameraPos = camera.camera->getAbsolutePosition();
	const irr::core::vector3df forward   = (camera.camera->getTarget() - cameraPos).normalize();

	// The camera's own up, so the fan still has a sideways when looking straight down
	irr::core::vector3df camUp(0.0f, 1.0f, 0.0f);
	camera.camera->getAbsoluteTransformation().rotateVect(camUp);

	irr::core::vector3df right = camUp.crossProduct(forward);
	right.normalize();
	irr::core::vector3df up = forward.crossProduct(right);
	up.normalize();

	// The line the blade draws across the view: level, tilted, or straight down
	const float roll = attack.rollDegrees * irr::core::DEGTORAD;
	const irr::core::vector3df side = right * std::cos(roll) + up * std::sin(roll);
	const float half = attack.arcDegrees * 0.5f * irr::core::DEGTORAD;

	// Cloth is not in the world raycast: a cut slices it, a thrust punches through
	if (attack.rays > 1)
	{
		ClothManager::get().slashArc(cameraPos,
			forward * std::cos(half) - side * std::sin(half),
			forward * std::cos(half) + side * std::sin(half), attack.reach);
	}
	else
	{
		ClothManager::get().shoot(cameraPos, cameraPos + forward * attack.reach, 0.05f);
	}

	bool connected = false;
	bool sparked   = false;
	bool cutFlesh  = false;
	HIT_RESULT best = HIT_RESULT::NONE;

	for (int i = 0; i < attack.rays; ++i)
	{
		const float t     = attack.rays > 1 ? static_cast<float>(i) / static_cast<float>(attack.rays - 1) * 2.0f - 1.0f : 0.0f;
		const float angle = t * half;

		const irr::core::vector3df direction = forward * std::cos(angle) + side * std::sin(angle);

		RaycastResultData ray = RenderManager::Get()->raycastWorldPosition(
			cameraPos, cameraPos + direction * attack.reach, true);

		if (!ray.hit || !ray.node)
			continue;

		auto& hitEntity = WorldManager::Get()->managerSystem()->getEntityByID(ray.node->getID());

		if (hitEntity.isValid() && hitEntity.hasComponent<DescriptorComponent>())
		{
			auto& hitDescriptor = hitEntity.getComponent<DescriptorComponent>();

			if (hitDescriptor.type != ET_STATIC && hitDescriptor.type != ET_DYNAMIC)
				continue;

			if (std::find(m_hitThisSwing.begin(), m_hitThisSwing.end(), hitDescriptor.id) != m_hitThisSwing.end())
				continue;

			m_hitThisSwing.push_back(hitDescriptor.id);

			// Asked before the damage call, which may take the body apart
			if (hitEntity.hasComponent<BehaviorComponent>())
			{
				const auto& behavior = hitEntity.getComponent<BehaviorComponent>().behavior;

				if (behavior && behavior->bloodType() == IMPACT_FLESH)
					cutFlesh = true;
			}

			// Damage through the gameplay chokepoint; drives hitmarker/kill feedback
			const HIT_RESULT result = WorldManager::Get()->gameplaySystem()->damageEntity(hitDescriptor.id, attack.damage, attack.type);

			ParticleManager::Get()->spawn("spark", SPK::IRR::irr2spk(ray.point));

			if (result != HIT_RESULT::NONE)
			{
				connected = true;

				if (static_cast<int>(result) > static_cast<int>(best))
					best = result;
			}
		}
		else if (!sparked && RenderManager::isWorldGeometryNode(ray.node))
		{
			// One spark per swing on brushwork, not one per ray
			sparked = true;
			ParticleManager::Get()->spawn("spark", SPK::IRR::irr2spk(ray.point));
		}
	}

	// One feedback event for the whole swing, however many targets it caught
	registerHitFeedback(best);

	// One sound for the swing too: the cut wins over anything hard it also met
	if (cutFlesh)
		SoundManager::Get()->sound()->playRandomized2D("content/sound/weapon/sword/cut_flesh", 0.06f);
	else if (connected || sparked)
		SoundManager::Get()->sound()->playRandomized2D(k_clang, 0.08f, 3, 0.6f);

	if (connected)
	{
		const bool big = &attack == &kHeavy;

		g_CameraFX.addShake(big ? 1.4f : 0.9f, big ? 150.0f : 110.0f);
		g_CameraFX.addRecoil(0.6f, 0.0f);

		Engine::Get()->requestHitStop(best == HIT_RESULT::KILL ? 80.0f : (big ? 60.0f : 40.0f));
	}
}
