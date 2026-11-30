#include "WeaponData.h"

#include <ISkinnedMesh.h>

#include <cmath>
#include <string>

#include "Engine/World/WorldManager.h"

#include "Game/Player/PlayerController.h"
#include "Game/Player/Weapon/WaterBallistics.h"
#include "Game/Skill/SkillSystem.h"

#include <climits>

// Define the static member for ImpactBurnShaderCallback
float ImpactBurnShaderCallback::currentSpawnTime = 0.0f;

// ---------------------------------------------------------------------------
// Ammunition tables
//
// Magazine sizes are deliberately absent: those already live in each weapon's
// own header, where they are tuned alongside the animation frames that seat
// them. Duplicating them here would be two sources of truth for the same
// number, and the copy in the table is the one that would rot.
// ---------------------------------------------------------------------------

WEAPON_CATEGORY weaponCategory(PLAYER_WEAPON weapon)
{
	switch (weapon)
	{
	// Bucket 1 — anything swung rather than fired.
	case WEAP_MELEE:      return WEAPCAT_MELEE;
	case WEAP_PITCHFORK:  return WEAPCAT_MELEE;

	// Bucket 2 — one-handed. Thin today, but it is the slot muscle memory expects
	// a sidearm in, so it stays its own bucket rather than being folded elsewhere.
	case WEAP_REVOLVER:   return WEAPCAT_SIDEARM;

	case WEAP_SHOTGUN:    return WEAPCAT_SHOTGUN;
	case WEAP_SAWNOFFS:   return WEAPCAT_SHOTGUN;

	// Bucket 4 — the automatics and self-loaders. The largest bucket, which is
	// fine: it is the one a player cycles deliberately.
	case WEAP_SMG:        return WEAPCAT_AUTOMATIC;
	case WEAP_RIFLE:      return WEAPCAT_AUTOMATIC;
	case WEAP_HEAVYRIFLE: return WEAPCAT_AUTOMATIC;
	case WEAP_DUALSMG:    return WEAPCAT_AUTOMATIC;

	// Bucket 5 — the two that are slow to bring up and heavy to carry.
	case WEAP_LMG:        return WEAPCAT_HEAVY;
	case WEAP_SNIPER:     return WEAPCAT_HEAVY;

	case WEAP_LAUNCHER:   return WEAPCAT_EXPLOSIVE;

	// Bucket 7 — neither gun nor melee.
	case WEAP_CROSSBOW:   return WEAPCAT_EXOTIC;
	case WEAP_SKULLSTAFF: return WEAPCAT_EXOTIC;
	case WEAP_GRAVITYGUN: return WEAPCAT_EXOTIC;
	case WEAP_TOOLGUN:    return WEAPCAT_EXOTIC;

	// WEAP_NONE is reached with 0, not with a bucket.
	case WEAP_NONE:
	default:              return WEAPCAT_NONE;
	}
}

SKILL_TREE weaponSkillTree(PLAYER_WEAPON weapon)
{
	switch (weapon)
	{
	// The launcher is the tree that is actually implemented today. Everything
	// else below is assigned so the shape is settled and a tree can be filled in
	// without moving weapons around later — but until a weapon's call sites are
	// converted to read through stati()/statf(), rows added to its tree resolve
	// correctly and are then read by nobody. `skill_validate` reports exactly
	// that, so an unconverted weapon fails loudly rather than silently.
	case WEAP_LAUNCHER:   return STREE_LAUNCHER;

	// Shared trees. Two weapons that want the same handling skills, with any
	// exception written as a row targeted at one of them rather than as a split.
	case WEAP_SMG:
	case WEAP_DUALSMG:    return STREE_SMG;

	case WEAP_RIFLE:
	case WEAP_HEAVYRIFLE: return STREE_RIFLE;

	case WEAP_SHOTGUN:
	case WEAP_SAWNOFFS:   return STREE_SHOTGUN;

	// Weapons whose mechanics are unlike anything else in the pack, so sharing
	// buys nothing: the belt and bloom, the scope and bolt, the spellbook.
	case WEAP_LMG:        return STREE_LMG;
	case WEAP_SNIPER:     return STREE_SNIPER;
	case WEAP_CROSSBOW:   return STREE_CROSSBOW;
	case WEAP_SKULLSTAFF: return STREE_STAFF;

	case WEAP_REVOLVER:   return STREE_SIDEARM;

	case WEAP_MELEE:
	case WEAP_PITCHFORK:  return STREE_MELEE;

	// Empty hands are not upgradeable, and STREE_NONE is a perfectly good answer
	// for any weapon that is never meant to be.
	case WEAP_NONE:
	default:              return STREE_NONE;
	}
}

const char* weaponDisplayName(PLAYER_WEAPON weapon)
{
	switch (weapon)
	{
	case WEAP_MELEE:      return "Knife";
	case WEAP_PITCHFORK:  return "Pitchfork";
	case WEAP_REVOLVER:   return "Revolver";
	case WEAP_SHOTGUN:    return "Shotgun";
	case WEAP_SAWNOFFS:   return "Sawn-offs";
	case WEAP_SMG:        return "SMG";
	case WEAP_RIFLE:      return "Rifle";
	case WEAP_HEAVYRIFLE: return "Heavy Rifle";
	case WEAP_DUALSMG:    return "Dual SMGs";
	case WEAP_LMG:        return "LMG";
	case WEAP_SNIPER:     return "Sniper";
	case WEAP_LAUNCHER:   return "Grenade Launcher";
	case WEAP_CROSSBOW:   return "Crossbow";
	case WEAP_SKULLSTAFF: return "Skull Staff";
	case WEAP_GRAVITYGUN: return "Gravity Gun";
	case WEAP_TOOLGUN:    return "Tool Gun";
	case WEAP_NONE:
	default:              return "";
	}
}

const char* weaponIconPath(PLAYER_WEAPON weapon)
{
	// Baked from the pickup world models by Tools/render_weapon_icon.py. The names
	// follow the world_model/ .glb they were rendered from, not the weapon enum, so
	// re-running the tool over that directory keeps this set in step.
	switch (weapon)
	{
	case WEAP_MELEE:      return "content/texture/ui/weapon/knife.png";
	case WEAP_PITCHFORK:  return "content/texture/ui/weapon/pitchfork.png";
	case WEAP_REVOLVER:   return "content/texture/ui/weapon/revolver.png";
	case WEAP_SHOTGUN:    return "content/texture/ui/weapon/shotgun.png";
	case WEAP_SAWNOFFS:   return "content/texture/ui/weapon/sawnoffs.png";
	case WEAP_SMG:        return "content/texture/ui/weapon/smg.png";
	case WEAP_RIFLE:      return "content/texture/ui/weapon/rifle.png";
	case WEAP_HEAVYRIFLE: return "content/texture/ui/weapon/heavyrifle.png";
	case WEAP_DUALSMG:    return "content/texture/ui/weapon/dual_smgs.png";
	case WEAP_LMG:        return "content/texture/ui/weapon/lmg.png";
	case WEAP_SNIPER:     return "content/texture/ui/weapon/sniper.png";
	case WEAP_LAUNCHER:   return "content/texture/ui/weapon/grenadelauncher.png";
	case WEAP_CROSSBOW:   return "content/texture/ui/weapon/crossbow.png";
	case WEAP_SKULLSTAFF: return "content/texture/ui/weapon/skullstaff.png";
	case WEAP_GRAVITYGUN: return "content/texture/ui/weapon/gravity_gun.png";
	case WEAP_TOOLGUN:    return "content/texture/ui/weapon/tool_gun.png";
	case WEAP_NONE:
	default:              return nullptr;
	}
}

AMMO_TYPE weaponAmmoType(PLAYER_WEAPON weapon)
{
	switch (weapon)
	{
	case WEAP_DUALSMG:    return AMMO_LIGHT;
	case WEAP_SMG:        return AMMO_LIGHT;

	// The LMG shares the rifle's pool on purpose. It is the weapon's cost: a
	// hundred-round belt drains the supply the heavy rifle also needs, and it
	// keeps a level from having to place a pickup type that exists for one gun.
	case WEAP_HEAVYRIFLE: return AMMO_HEAVY;
	case WEAP_LMG:        return AMMO_HEAVY;
	case WEAP_RIFLE:      return AMMO_HEAVY;

	case WEAP_REVOLVER:   return AMMO_MAGNUM;
	case WEAP_SHOTGUN:    return AMMO_SHELL;
	case WEAP_SAWNOFFS:   return AMMO_SHELL;
	case WEAP_SNIPER:     return AMMO_MATCH;
	case WEAP_CROSSBOW:   return AMMO_BOLT;
	case WEAP_LAUNCHER:   return AMMO_GRENADE;

	// Melee, the pitchfork, the staff and the gravity gun. The knife, the
	// pitchfork and the gravity gun have no ammunition at all; the staff runs on
	// mana, which regenerates at 14/sec and so is a cooldown wearing a resource's
	// clothes — it is persisted through WeaponMagState::charge but it has no pool
	// and nothing drops it.
	case WEAP_MELEE:
	case WEAP_PITCHFORK:
	case WEAP_SKULLSTAFF:
	case WEAP_GRAVITYGUN:
	case WEAP_TOOLGUN:
	default:              return AMMO_NONE;
	}
}

int weaponPickupAmmo(PLAYER_WEAPON weapon)
{
	// Roughly two to three magazines' worth per weapon pickup, less for the
	// things that hurt. Placeholders in the sense that they are a balance call,
	// but they are all in one place, so retuning after a playthrough is cheap.
	switch (weapon)
	{
	case WEAP_DUALSMG:    return 64;
	case WEAP_SMG:        return 64;
	case WEAP_HEAVYRIFLE: return 90;
	case WEAP_LMG:        return 100;
	case WEAP_RIFLE:      return 60;
	case WEAP_REVOLVER:   return 18;
	case WEAP_SHOTGUN:    return 16;
	case WEAP_SAWNOFFS:   return 12;
	case WEAP_SNIPER:     return 10;
	case WEAP_CROSSBOW:   return 8;
	case WEAP_LAUNCHER:   return 6;
	default:              return 0;
	}
}

// The base cap, before any skill. Split out so the skill multiplier is applied
// in exactly one place below rather than at each of the nine returns.
static int ammoReserveMaxBase(AMMO_TYPE type)
{
	switch (type)
	{
	case AMMO_LIGHT:   return 300;
	case AMMO_HEAVY:   return 400;
	case AMMO_MAGNUM:  return 60;
	case AMMO_SHELL:   return 60;
	case AMMO_MATCH:   return 40;
	case AMMO_BOLT:    return 30;
	case AMMO_GRENADE: return 20;
	case AMMO_ENERGY:  return 200;
	case AMMO_ROCKET:  return 20;

	// Not a cap of zero — see reserveRemaining(), which reads AMMO_NONE as an
	// inexhaustible pool. A weapon on this type never touches the reserve array.
	case AMMO_NONE:
	default:           return 0;
	}
}

int ammoReserveMax(AMMO_TYPE type)
{
	// WSTAT_RESERVE_MAX is the one stat that is NOT keyed by weapon: the cap
	// belongs to the pool, and several weapons can share a pool. So it resolves
	// through its own path rather than through the per-weapon cache.
	//
	// AMMO_NONE keeps returning 0, which reserveRemaining() reads as an
	// inexhaustible pool rather than an empty one — scaling it would be
	// meaningless and the guard inside reserveMulti() keeps it at 1.0 anyway.
	const int base = ammoReserveMaxBase(type);

	if (base <= 0)
		return base;

	return static_cast<int>(base * SkillSystem::Get()->reserveMulti(type));
}

// ---------------------------------------------------------------------------
// Reading a stat with its skill modifiers applied
//
// See the long note on these in WeaponData.h. The short version: the weapon's
// member is the BASE and is never written to, so nothing here has to be undone,
// re-applied, or kept in step with anything else.
// ---------------------------------------------------------------------------

float PlayerWeapon::statf(WEAPON_STAT stat, float base) const
{
	const SkillSystem* skills = SkillSystem::Get();

	return base * skills->statMul(m_weapon_type, stat)
	            + skills->statAdd(m_weapon_type, stat);
}

int PlayerWeapon::stati(WEAPON_STAT stat, int base) const
{
	const float value = statf(stat, static_cast<float>(base));

	// Rounded, not truncated: a +8% on 20 rounds should read as 22, and
	// truncation would quietly eat the last fraction of every multiplier.
	return static_cast<int>(value + 0.5f);
}

float PlayerWeapon::statInv(WEAPON_STAT stat, float base) const
{
	const SkillSystem* skills = SkillSystem::Get();

	// The inverted form. The add is taken off first so that an ADD row on an
	// inverted stat still reads in the player's favour — "+2 accuracy" should
	// tighten the spread, not widen it — and the divide then applies the
	// multiplier in the same direction.
	//
	// statMul() floors its return well above zero, so this cannot divide by
	// zero however hostile a row's value is.
	const float value = (base - skills->statAdd(m_weapon_type, stat))
	                  / skills->statMul(m_weapon_type, stat);

	// A spread or an interval driven negative would invert the behaviour it
	// controls — a negative cone half-angle, or a fire interval that is always
	// satisfied. Clamp at zero, which for both of those means "perfect".
	return value < 0.0f ? 0.0f : value;
}

bool PlayerWeapon::hasUnlock(int bit) const
{
	return SkillSystem::Get()->hasUnlock(m_weapon_type, bit);
}

int PlayerWeapon::reserveRemaining() const
{
	const AMMO_TYPE type = weaponAmmoType(m_weapon_type);

	if (type == AMMO_NONE)
		return INT_MAX;

	if (!g_PlayerController)
		return 0;

	auto* weapons = g_PlayerController->weaponController();
	if (!weapons)
		return 0;

	return static_cast<int>(weapons->reserveAmmo(type));
}

int PlayerWeapon::drawFromReserve(int want)
{
	if (want <= 0)
		return 0;

	const AMMO_TYPE type = weaponAmmoType(m_weapon_type);

	// Melee and anything else without a pool reloads for free.
	if (type == AMMO_NONE)
		return want;

	if (!g_PlayerController)
		return 0;

	auto* weapons = g_PlayerController->weaponController();
	if (!weapons)
		return 0;

	return static_cast<int>(weapons->takeAmmo(type, static_cast<unsigned int>(want)));
}

void PlayerWeapon::updateWeaponSway(float dt)
{
	if (!m_mesh.node)
		return;

	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

	if (!player.isValid() || !player.hasComponent<CameraComponent>())
		return;

	float dt_s = dt / 1000.0f;

	auto& camera = player.getComponent<CameraComponent>();
	irr::core::vector3df currentRotation = camera.camera->getRotation();

	// Calculate rotation delta (how much camera moved this frame)
	irr::core::vector3df rotationDelta = currentRotation - m_lastCameraRotation;

	// Sway target based on rotation delta.
	// Negative values create lag effect (weapon moves opposite to camera initially)
	float swayX = -rotationDelta.Y * m_swayAmount; // Horizontal camera movement
	float swayY = rotationDelta.X * m_swayAmount;  // Vertical camera movement

	// Clamp sway to prevent extreme offsets during fast camera movement
	const float maxSwayOffset = 0.15f; // Maximum offset in any direction
	swayX = std::max(-maxSwayOffset, std::min(swayX, maxSwayOffset));
	swayY = std::max(-maxSwayOffset, std::min(swayY, maxSwayOffset));

	// Smooth the sway offset itself (not the node position) so the lag effect is
	// preserved while the kick spring below stays instant and undiluted.
	float smoothingFactor = m_swaySmoothing * dt_s * 60.0f; // Normalize to 60 FPS baseline
	smoothingFactor = std::min(smoothingFactor, 1.0f);      // Clamp to prevent overshoot
	irr::core::vector3df swayTarget(swayX, swayY, 0.0f);
	m_swayOffset += (swayTarget - m_swayOffset) * smoothingFactor;

	// Exponential spring recovery for the view kick
	float posFactor = std::min(m_kickPosRecovery * dt_s, 1.0f);
	float rotFactor = std::min(m_kickRotRecovery * dt_s, 1.0f);
	m_kickPos -= m_kickPos * posFactor;
	m_kickRot -= m_kickRot * rotFactor;

	// Procedural idle breathing, for weapons that opted in because their idle clip
	// is a single frame. Advanced here rather than in the weapon's update() so it
	// keeps time even while a fire or reload clip is playing — a real hold does
	// not stop breathing to work the action.
	irr::core::vector3df breathPos(0.0f, 0.0f, 0.0f);
	irr::core::vector3df breathRot(0.0f, 0.0f, 0.0f);

	if (m_idleBreath.enabled)
	{
		m_idleBreathTime += dt_s;

		// Wrap to keep sinf's argument small enough to stay precise. The component
		// frequencies are deliberately incommensurate so there is no period that
		// would make this seamless; at three hours between wraps the sub-millimetre
		// discontinuity is not something a player can catch.
		if (m_idleBreathTime > 10000.0f)
			m_idleBreathTime -= 10000.0f;

		idleBreathOffsets(breathPos, breathRot);
	}

	// Counter-translation for clips that swing the weapon too far. Computed here
	// so it composes with the rest rather than being a second write, and BEFORE
	// setPosition so it uses this frame's joint pose.
	updateClipStabilization();

	// Single authoritative transform write: rest pose + sway + kick + breathing,
	// less whatever the running clip is being stabilised against
	m_mesh.node->setPosition(m_viewPositionOffset + m_swayOffset + m_kickPos + breathPos + m_stabOffset);
	m_mesh.node->setRotation(m_viewRotationOffset + m_kickRot + breathRot);

	// Store current rotation for next frame
	m_lastCameraRotation = currentRotation;
}

void PlayerWeapon::enableClipStabilization(const char* jointName,
                                           const irr::core::vector3df& localOffset)
{
	m_stabLocalOffset = localOffset;
	m_stabRestValid   = false;
	m_stabAmount      = 0.0f;
	m_stabOffset      = irr::core::vector3df(0.0f, 0.0f, 0.0f);

	if (!m_mesh.node || !jointName)
		return;

	m_stabBone = m_mesh.node->getJointNode(jointName);
	if (!m_stabBone)
		spdlog::warn("PlayerWeapon::enableClipStabilization(): joint '{}' not found — clip stabilisation disabled",
			jointName);
}

// The reference point in viewmodel-node-local space. The node's own transform
// cancels out of this, so it does not depend on the position being written this
// frame — which is what stops the counter-offset feeding back into itself.
static bool referencePointNodeLocal(irr::scene::IAnimatedMeshSceneNode* node,
                                    irr::scene::IBoneSceneNode* bone,
                                    const irr::core::vector3df& localOffset,
                                    irr::core::vector3df& out)
{
	if (!node || !bone)
		return false;

	bone->updateAbsolutePosition();

	out = localOffset;
	bone->getAbsoluteTransformation().transformVect(out); // bone-local -> world

	irr::core::matrix4 toNodeLocal = node->getAbsoluteTransformation();
	toNodeLocal.makeInverse();
	toNodeLocal.transformVect(out);                        // world -> node-local

	return true;
}

void PlayerWeapon::captureStabilizationRest()
{
	if (referencePointNodeLocal(m_mesh.node, m_stabBone, m_stabLocalOffset, m_stabRest))
		m_stabRestValid = true;
}

void PlayerWeapon::updateClipStabilization()
{
	m_stabOffset = irr::core::vector3df(0.0f, 0.0f, 0.0f);

	if (!m_stabBone || !m_stabRestValid || m_stabAmount <= 0.0f)
		return;

	irr::core::vector3df current;
	if (!referencePointNodeLocal(m_mesh.node, m_stabBone, m_stabLocalOffset, current))
		return;

	irr::core::vector3df delta = current - m_stabRest; // node-local, model units

	// Into the node's PARENT space, where m_viewPositionOffset lives. Taking
	// rotation and scale from the node's own relative transform applies exactly
	// what Irrlicht will, without assuming anything about the yaw or the scale.
	irr::core::matrix4 rotScale = m_mesh.node->getRelativeTransformation();
	rotScale.setTranslation(irr::core::vector3df(0.0f, 0.0f, 0.0f));
	rotScale.transformVect(delta);

	m_stabOffset = -delta * m_stabAmount;
}

void PlayerWeapon::setClipSpeed(float multiplier)
{
	if (!m_mesh.node)
		return;

	m_mesh.node->setAnimationSpeed(static_cast<irr::f32>(m_mesh.fps) * multiplier);
}

int PlayerWeapon::soundLeadFrames(float transientSeconds) const
{
	if (!m_mesh.node)
		return 0;

	// getAnimationSpeed() is frames per second and already carries whatever
	// multiplier setClipSpeed() last applied.
	const float fps = m_mesh.node->getAnimationSpeed();
	if (fps <= 0.0f)
		return 0;

	return static_cast<int>(transientSeconds * fps + 0.5f);
}

bool PlayerWeapon::resolveMeshPart(const char* jointNamePrefix, MeshPart& outPart)
{
	outPart.buffers.clear();
	outPart.bone     = nullptr;
	outPart.animBone = nullptr;
	outPart.visible  = true;

	if (!m_mesh.node || !jointNamePrefix)
		return false;

	irr::scene::IAnimatedMesh* animated = m_mesh.node->getMesh();
	if (!animated || animated->getMeshType() != irr::scene::EAMT_SKINNED)
	{
		spdlog::warn("PlayerWeapon::resolveMeshPart('{}'): viewmodel mesh is not skinned", jointNamePrefix);
		return false;
	}

	auto* skinned = static_cast<irr::scene::ISkinnedMesh*>(animated);
	const irr::u32 bufferCount = static_cast<irr::u32>(m_mesh.node->getMaterialCount());
	const std::string prefix   = jointNamePrefix;

	const irr::core::array<irr::scene::ISkinnedMesh::SJoint*>& joints = skinned->getAllJoints();
	for (irr::u32 j = 0; j < joints.size(); ++j)
	{
		const irr::scene::ISkinnedMesh::SJoint* joint = joints[j];
		if (!joint || joint->AttachedMeshes.empty())
			continue;

		const std::string name = joint->Name.c_str();
		if (name.compare(0, prefix.size(), prefix) != 0)
			continue;

		for (irr::u32 a = 0; a < joint->AttachedMeshes.size(); ++a)
		{
			const irr::u32 buffer = joint->AttachedMeshes[a];
			if (buffer < bufferCount)
				outPart.buffers.push_back(buffer);
		}

		outPart.bone = m_mesh.node->getJointNode(joint->Name.c_str());

		// The parent is the joint that is actually keyed — see the note on
		// MeshPart::animBone. Falling back to the geometry joint keeps this
		// safe for an asset that ever puts geometry straight on an animated node.
		outPart.animBone = (outPart.bone && outPart.bone->getParent())
			? outPart.bone->getParent()
			: static_cast<irr::scene::ISceneNode*>(outPart.bone);

		break;
	}

	if (outPart.buffers.empty())
	{
		spdlog::warn("PlayerWeapon::resolveMeshPart('{}'): no joint with geometry matched — the part cannot be hidden",
			jointNamePrefix);
		return false;
	}

	outPart.material = m_mesh.node->getMaterial(outPart.buffers.front()).MaterialType;
	return true;
}

void PlayerWeapon::setMeshPartVisible(MeshPart& part, bool visible)
{
	if (!m_mesh.node || part.buffers.empty() || part.visible == visible)
		return;

	// Irrlicht has no per-mesh-buffer visibility flag, so this flips the material
	// type instead. CAnimatedMeshSceneNode::render() draws a buffer only when its
	// material's transparency matches the current pass, and viewmodels are drawn
	// by a bare render() after drawAll() has finished — where the pass is
	// ESNRP_NONE, so transparent buffers are skipped outright. That makes the swap
	// an exact hide, and it reverses for free.
	for (size_t b = 0; b < part.buffers.size(); ++b)
	{
		m_mesh.node->getMaterial(part.buffers[b]).MaterialType =
			visible ? part.material : irr::video::EMT_TRANSPARENT_ALPHA_CHANNEL;
	}

	part.visible = visible;
}

bool PlayerWeapon::meshPartWorldTransform(MeshPart& part, irr::core::matrix4& outWorld)
{
	if (!part.bone)
		return false;

	part.bone->updateAbsolutePosition();
	outWorld = part.bone->getAbsoluteTransformation();
	return true;
}

irr::core::vector3df PlayerWeapon::matchPartScale(const MeshPart& part,
                                                  const irr::core::vector3df& targetExtent) const
{
	// A stand-in casing at its NATURAL size, not at the viewmodel scale.
	//
	// This used to fall back to m_viewScaleOffset, which is 0.01 across the whole
	// pack — and every shell mesh is already authored in world units, a few
	// centimetres long. Multiplying by 0.01 rendered the casing at a fifth of a
	// millimetre: spawned, tracked, updated, and completely invisible. A silent
	// failure that looks exactly like "shell ejection is not implemented".
	//
	// 1.0 is wrong too when it happens, but it is VISIBLY wrong, and the warnings
	// below say why.
	const irr::core::vector3df fallback(1.0f, 1.0f, 1.0f);

	if (!m_mesh.node || !part.bone || part.buffers.empty())
	{
		spdlog::warn("PlayerWeapon::matchPartScale(): part has no resolved geometry — "
			"the stand-in will be spawned at its natural size");
		return fallback;
	}

	irr::scene::IMesh* mesh = m_mesh.node->getMesh();
	if (!mesh || part.buffers.front() >= mesh->getMeshBufferCount())
		return fallback;

	const irr::core::vector3df partExtent =
		mesh->getMeshBuffer(part.buffers.front())->getBoundingBox().getExtent();
	const irr::core::vector3df worldScale =
		part.bone->getAbsoluteTransformation().getScale();

	// Part size in world units, and the stand-in's own size, as sortable axes
	float partAxes[3] = {
		partExtent.X * worldScale.X,
		partExtent.Y * worldScale.Y,
		partExtent.Z * worldScale.Z };
	float targetAxes[3] = { targetExtent.X, targetExtent.Y, targetExtent.Z };

	// Rank of each target axis (0 = shortest), so the ratio can be written back
	// to the right component after sorting.
	int rank[3] = { 0, 1, 2 };
	for (int a = 0; a < 3; ++a)
		for (int b = a + 1; b < 3; ++b)
			if (targetAxes[rank[b]] < targetAxes[rank[a]])
				std::swap(rank[a], rank[b]);

	std::sort(partAxes, partAxes + 3);

	irr::core::vector3df scale = fallback;
	float* out[3] = { &scale.X, &scale.Y, &scale.Z };

	for (int r = 0; r < 3; ++r)
	{
		const float targetAxis = targetAxes[rank[r]];
		if (targetAxis <= 0.0f || partAxes[r] <= 0.0f)
			return fallback;

		*out[rank[r]] = partAxes[r] / targetAxis;
	}

	return scale;
}

void PlayerWeapon::enableIdleBreathing(float scale)
{
	m_idleBreath.enabled = true;
	m_idleBreath.scale   = scale;

	// Stagger the starting phase per weapon so two weapons enabled with the same
	// settings are not breathing in lockstep after a switch.
	m_idleBreathTime = Engine::Get()->rng()->getFloat(0.0f, 100.0f);
}

// Sum of sines at incommensurate frequencies.
//
// The point of the irrational multipliers (root 2, 3, 5) is that no two
// components share a period, so the composite path never closes and the motion
// never visibly loops — which is the whole reason to do this procedurally
// instead of playing a short cyclic clip. A single sine per axis, or ratios like
// 2:1, would read as a mechanical wobble within a couple of seconds.
//
// The split of duties matters as much as the curve: breathing owns the vertical
// and the pitch (chest rise tips the muzzle), while the slower postural drift
// owns lateral position, yaw and roll. Driving everything from one oscillator is
// what makes procedural idles look like a bobbing prop rather than a held object.
void PlayerWeapon::idleBreathOffsets(irr::core::vector3df& outPosition,
                                     irr::core::vector3df& outRotation) const
{
	const float t   = m_idleBreathTime;
	const float tau = 6.2831853f;
	const float s   = m_idleBreath.scale;

	// Breathing, plus a weak second harmonic so the inhale is a little sharper
	// than the exhale instead of a symmetrical sine.
	const float w = tau * m_idleBreath.breathRate;
	const float breath = sinf(w * t) * 0.85f
	                   + sinf(w * 2.0f * t + 1.1f) * 0.15f;

	// Postural drift components
	const float d = tau * m_idleBreath.driftRate;
	const float d1 = sinf(d * 1.000f * t);
	const float d2 = sinf(d * 1.414f * t + 2.4f); // root 2
	const float d3 = sinf(d * 1.732f * t + 4.1f); // root 3
	const float d4 = sinf(d * 2.236f * t + 0.7f); // root 5

	outPosition.X = (d1 * 0.60f + d3 * 0.40f) * m_idleBreath.driftPosX * s;
	outPosition.Y = (breath * m_idleBreath.breathPosY
	                 + d2 * m_idleBreath.driftPosX * 0.25f) * s;
	outPosition.Z = (d4 * 0.70f + d2 * 0.30f) * m_idleBreath.driftPosZ * s;

	outRotation.X = (breath * m_idleBreath.breathPitch
	                 + d2 * m_idleBreath.driftYaw * 0.15f) * s;
	outRotation.Y = (d1 * 0.55f + d4 * 0.45f) * m_idleBreath.driftYaw * s;
	outRotation.Z = (d3 * 0.60f + d2 * 0.40f) * m_idleBreath.driftRoll * s;
}

void PlayerWeapon::addViewKick(const irr::core::vector3df& posKick, const irr::core::vector3df& rotKick)
{
	m_kickPos += posKick;
	m_kickRot += rotKick;
}

void PlayerWeapon::resetViewKick()
{
	m_kickPos = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	m_kickRot = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	m_swayOffset = irr::core::vector3df(0.0f, 0.0f, 0.0f);
}

bool PlayerWeapon::playAnimation(const std::string& name)
{
	if (!m_mesh.node)
		return false;

	const sAnimationData* clip = m_mesh.findAnimation(name);

	if (!clip)
	{
		spdlog::warn("In function PlayerWeapon::playAnimation() : '{}' has no animation '{}'", m_descriptor.name, name);

		return false;
	}

	m_mesh.lastPlayedAnimation = *clip;

	m_mesh.node->setLoopMode(clip->loop);
	m_mesh.node->setFrameLoop(clip->frames.X, clip->frames.Y);

	return true;
}

// --- Hit-confirmation feedback (shared static state — one player, one crosshair) ---

// Points a confirmed kill is worth. One place, so the whole economy is retuned
// by one number. The tier thresholds in SkillSystem.cpp are the other half of
// that pacing decision — move them together.
static const int _skill_points_per_kill = 1;

static float s_hitFlashTime  = -1.0e9f;  // last confirmed hit (ms)
static float s_killFlashTime = -1.0e9f;  // last confirmed kill (ms)
static float s_lastHitTick   = -1.0e9f;  // hit-tick sound rate limiter (ms)

void PlayerWeapon::registerHitFeedback(HIT_RESULT result)
{
	if (result == HIT_RESULT::NONE)
		return;

	float now = Engine::Get()->getCurrentTime();

	if (result == HIT_RESULT::KILL)
	{
		s_killFlashTime = now;

		// Skill points. This is the one place every weapon in the pack already
		// funnels its kills through, so awarding here needs no per-weapon work
		// and cannot be forgotten when a weapon is added.
		//
		// m_weapon_type is in scope now that this is a member, so a per-weapon or
		// per-tree rule can be written here later without touching a call site.
		SkillSystem::Get()->awardPoints(_skill_points_per_kill);

		// Kill confirm: low, weighty ping — always plays
		// SoundManager::Get()->sound()->play2D("content/sound/effect/ping.wav",
		// 	false, 0, 0.6f, nullptr, false, 0.65f);
	}
	else
	{
		s_hitFlashTime = now;
		// Hit tick: short high ping — rate-limited so beam/auto weapons don't spam
		const float tickInterval = 90.0f; // ms
		if (now - s_lastHitTick >= tickInterval)
		{
			s_lastHitTick = now;
			// SoundManager::Get()->sound()->play2D("content/sound/effect/ping.wav",
			// 	false, 0, 0.3f, nullptr, false, 1.45f);
		}
	}
}

void PlayerWeapon::precacheSharedSounds()
{
	SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/equip.wav",   true);
	SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/unequip.wav", true);
	SoundManager::Get()->sound()->addSoundSourceFromFile("content/sound/weapon/dryfire.wav", true);
}

// Cue for a reload the player asked for and cannot have. Silence here reads as
// a dropped input — the player presses reload again rather than going looking
// for ammunition, which is the opposite of what the empty pool should tell them.
void PlayerWeapon::playEmptyReserveSound()
{
	SoundManager::Get()->sound()->playRandomized2D(
	    "content/sound/weapon/dryfire", 0.05f, 1, -1.0f, "weapon_empty_reserve");
}

// Both transition sounds share one pool group so cycling the mouse wheel through
// the whole weapon list stacks a couple of voices rather than a dozen.
void PlayerWeapon::playEquipSound()
{
	SoundManager::Get()->sound()->playRandomized2D(
		"content/sound/weapon/equip", 0.04f, 2, -1.0f, "weapon_transition");
}

void PlayerWeapon::playUnequipSound()
{
	SoundManager::Get()->sound()->playRandomized2D(
		"content/sound/weapon/unequip", 0.04f, 2, -1.0f, "weapon_transition");
}

void PlayerWeapon::drawPreciseCrosshair(irr::video::SColor ink)
{
	auto* rm = RenderManager::Get();
	if (!rm)
		return;

	const auto& cfg = rm->getConfiguration();

	const irr::s32 cx = static_cast<irr::s32>(cfg.width)  / 2;
	const irr::s32 cy = static_cast<irr::s32>(cfg.height) / 2;

	const float    k   = (cfg.height > 1080) ? static_cast<float>(cfg.height) / 1080.0f : 1.0f;
	const irr::s32 gap = static_cast<irr::s32>(4.0f * k + 0.5f);
	const irr::s32 arm = gap + static_cast<irr::s32>(7.0f * k + 0.5f);

	const irr::video::SColor outline(ink.getAlpha() * 3 / 4, 0, 0, 0);

	// [x0, x1) x [y0, y1), with a one-pixel dark border drawn underneath so it
	// reads on bright walls and dark ones alike.
	auto bar = [&](irr::s32 x0, irr::s32 y0, irr::s32 x1, irr::s32 y1)
	{
		rm->renderRectangle2D(irr::core::rect<irr::s32>(x0 - 1, y0 - 1, x1 + 1, y1 + 1), outline);
		rm->renderRectangle2D(irr::core::rect<irr::s32>(x0, y0, x1, y1), ink);
	};

	bar(cx - arm, cy,       cx - gap + 1, cy + 1);       // left
	bar(cx + gap, cy,       cx + arm + 1, cy + 1);       // right
	bar(cx,       cy - arm, cx + 1,       cy - gap + 1); // top
	bar(cx,       cy + gap, cx + 1,       cy + arm + 1); // bottom
	bar(cx,       cy,       cx + 1,       cy + 1);       // the aim point
}

void PlayerWeapon::drawHitFeedback()
{
	static irr::video::ITexture* markerTex = nullptr;
	if (!markerTex)
	{
		markerTex = RenderManager::Get()->driver()->getTexture("content/texture/ui/cross-hit.png");
		if (!markerTex)
			return;
	}

	float now = Engine::Get()->getCurrentTime();

	const float killDuration = 320.0f;
	const float hitDuration  = 150.0f;

	bool showKill = (now - s_killFlashTime) < killDuration;
	bool showHit  = (now - s_hitFlashTime)  < hitDuration;
	if (!showKill && !showHit)
		return;

	// Kill display takes priority over a plain hit
	float progress = showKill
		? (now - s_killFlashTime) / killDuration
		: (now - s_hitFlashTime)  / hitDuration;

	irr::u32 alpha = (irr::u32)((1.0f - progress) * 255.0f);
	irr::video::SColor color = showKill
		? irr::video::SColor(alpha, 255, 60, 60)     // red — you dropped it
		: irr::video::SColor(alpha, 255, 255, 255);  // white — you tagged it

	// Marker expands slightly as it fades; kill marker is larger
	int half = (showKill ? 22 : 16) + (int)(progress * 5.0f);
	int cx = RenderManager::Get()->getConfiguration().width / 2;
	int cy = RenderManager::Get()->getConfiguration().height / 2;

	RenderManager::Get()->renderImage2DScaled(markerTex,
		irr::core::rect<irr::s32>(cx - half, cy - half, cx + half, cy + half), color);
}

irr::core::vector3df PlayerWeapon::getCrosshairAimPoint(float maxRange)
{
	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	if (!player.isValid() || !player.hasComponent<CameraComponent>())
		return irr::core::vector3df(0.0f, 0.0f, 0.0f);

	auto& camera = player.getComponent<CameraComponent>();
	irr::core::vector3df camPos  = camera.camera->getAbsolutePosition();
	irr::core::vector3df forward = (camera.camera->getTarget() - camPos).normalize();
	irr::core::vector3df rayEnd  = camPos + forward * maxRange;

	// Through water, not onto it: converging the muzzle on the surface point
	// makes every shot fired down into a pool land past the crosshair. See
	// WaterBallistics::castThroughWater.
	RaycastResultData hit = WaterBallistics::castThroughWater(camPos, rayEnd, true);
	return hit.hit ? hit.point : rayEnd;
}

irr::core::vector3df PlayerWeapon::getAimDirection(const irr::core::vector3df& origin, float maxRange)
{
	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	if (!player.isValid() || !player.hasComponent<CameraComponent>())
		return irr::core::vector3df(0.0f, 0.0f, 1.0f);

	auto& camera = player.getComponent<CameraComponent>();
	irr::core::vector3df camPos  = camera.camera->getAbsolutePosition();
	irr::core::vector3df forward = (camera.camera->getTarget() - camPos).normalize();

	irr::core::vector3df toAim = getCrosshairAimPoint(maxRange) - origin;

	// Degenerate cases: aim point behind/at the muzzle (wall hugging) — a converging
	// direction would swing wildly or point backwards, so fall back to camera forward.
	if (toAim.getLength() < 0.5f || toAim.dotProduct(forward) <= 0.0f)
		return forward;

	return toAim.normalize();
}

void PlayerWeapon::emitUnderwaterBubbles(const irr::core::vector3df& start,
                                         const irr::core::vector3df& end,
                                         float densityScale) const
{
	WaterBallistics::bubbleTrail(start, end, underwaterBubbleDensity() * densityScale);
}
