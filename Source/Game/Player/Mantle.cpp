#include "Mantle.h"

#include <algorithm>
#include <cmath>

#include "Engine/Physics/CharacterInteraction.h"
#include "Engine/Physics/ImpactEvents.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/World/WorldManager.h"
#include "Game/Components/NPCComponent.h"

using namespace physx;
using irr::core::vector3df;

bool  Mantle::g_enabled  = true;
float Mantle::g_reach    = 1.3f;   // a full jump lifts the feet ~1.76, so ~3 from the ground
float Mantle::g_testMs   = 0.0f;
bool  Mantle::g_testJump = false;

namespace
{
	const float kMinHeight    = 0.5f;    // the controller's stepOffset walks up anything lower
	const float kNearest      = 0.35f;   // probe distances ahead of the feet
	const float kFarthest     = 0.85f;
	const float kProbeStep    = 0.1f;
	const float kFlat         = 0.75f;   // lowest normal.y that counts as a top to stand on
	const float kFacing       = 0.6f;    // cos of the widest angle to the wall
	const float kInset        = 0.35f;   // how far past the edge the feet end up
	const float kLift         = 0.06f;   // clearance over the edge on the way across
	const float kCrouchHeight = 0.6f;    // crouched capsule (0.5), plus the tail of its shrink
	const float kAcrossTime   = 0.2f;    // seconds
	const float kCrouchUpTime = 0.4f;    // the capsule needs this long to shrink
	const float kBlockedError = 0.25f;   // this far behind the path = something is in the way
	const int   kRetryMs      = 400;

	vector3df feetOf(PxController& controller)
	{
		const PxExtendedVec3 f = controller.getFootPosition();
		return vector3df(static_cast<float>(f.x), static_cast<float>(f.y), static_cast<float>(f.z));
	}

	PxVec3 toPx(const vector3df& v) { return PxVec3(v.X, v.Y, v.Z); }

	RaycastData probe(const vector3df& from, const vector3df& dir, float length)
	{
		return PhysicsManager::Get()->raycast(from, dir, length, RHG_ANY_HIT, RHG_CHARACTER);
	}

	// What the controller's own move() collides with, minus the player's capsule.
	class BodyFilter : public PxQueryFilterCallback
	{
	public:
		PxQueryHitType::Enum preFilter(const PxFilterData& query, const PxShape* shape,
		                               const PxRigidActor* actor, PxHitFlags& flags) override
		{
			if (shape && (shape->getQueryFilterData().word0 & RHG_CHARACTER))
				return PxQueryHitType::eNONE;
			return CharacterInteraction::moveFilter()->preFilter(query, shape, actor, flags);
		}

		PxQueryHitType::Enum postFilter(const PxFilterData&, const PxQueryHit&) override
		{
			return PxQueryHitType::eBLOCK;
		}
	};

	// An upright capsule of this height with its feet here. The foot position of a
	// controller sits a contact offset below the capsule itself.
	PxTransform poseAt(PxController& controller, const vector3df& feet, float height)
	{
		const float centre = controller.getContactOffset()
			+ static_cast<PxCapsuleController&>(controller).getRadius() + height * 0.5f;
		return PxTransform(PxVec3(feet.X, feet.Y + centre, feet.Z), PxQuat(PxHalfPi, PxVec3(0.0f, 0.0f, 1.0f)));
	}

	PxQueryFilterData bodyQuery()
	{
		PxQueryFilterData filterData(PxQueryFlag::eSTATIC | PxQueryFlag::eDYNAMIC |
		                             PxQueryFlag::ePREFILTER | PxQueryFlag::eANY_HIT);
		filterData.data.word0 = RHG_STATIC | RHG_DYNAMIC | RHG_CLIP_PLAYER;
		return filterData;
	}

	bool fits(PxController& controller, const vector3df& feet, float height)
	{
		PxScene* scene = controller.getScene();
		if (!scene || controller.getType() != PxControllerShapeType::eCAPSULE)
			return false;

		const float             radius     = static_cast<PxCapsuleController&>(controller).getRadius();
		const PxTransform       pose       = poseAt(controller, feet, height);
		const PxQueryFilterData filterData = bodyQuery();

		BodyFilter      filter;
		PxOverlapBuffer hit;
		return !scene->overlap(PxCapsuleGeometry(radius, height * 0.5f), pose, hit, filterData, &filter);
	}

	// Room at both ends and all the way between. The ends alone are not enough:
	// brush and mesh collision is hollow, so a capsule wholly inside a clip brush
	// overlaps nothing. Going in, it has to cross the surface.
	bool fitsAcross(PxController& controller, const vector3df& from, const vector3df& to, float height)
	{
		if (!fits(controller, from, height) || !fits(controller, to, height))
			return false;

		PxVec3      dir    = toPx(to - from);
		const float length = dir.normalize();
		if (length < 0.001f)
			return true;

		// A little slimmer, so sliding along a wall beside the ledge is not a hit.
		const float             radius     = static_cast<PxCapsuleController&>(controller).getRadius() - 0.02f;
		const PxQueryFilterData filterData = bodyQuery();

		BodyFilter    filter;
		PxSweepBuffer hit;
		return !controller.getScene()->sweep(PxCapsuleGeometry(radius, height * 0.5f), poseAt(controller, from, height),
			dir, length, hit, PxHitFlag::eDEFAULT, filterData, &filter);
	}

	bool isNPC(const PxShape* shape)
	{
		if (!shape)
			return false;

		// See ImpactEvents::tagActor for the layout.
		const PxFilterData tag = shape->getSimulationFilterData();
		if (tag.word1 != static_cast<PxU32>(BodyKind::ENTITY) || tag.word2 == 0)
			return false;

		auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(static_cast<int>(tag.word2) - 1);
		return entity.isValid() && entity.hasComponent<NPCComponent>();
	}

	// World, or a mover such as a lift. Not loose props, which would roll away
	// underfoot, and not somebody's head.
	bool climbable(const PxRaycastHit& hit)
	{
		if (!hit.actor)
			return false;
		if (hit.actor->is<PxRigidStatic>())
			return true;

		const PxRigidDynamic* body = hit.actor->is<PxRigidDynamic>();
		return body && (body->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC)
			&& !CharacterInteraction::isPassable(body) && !isNPC(hit.shape);
	}
}

bool Mantle::hasRoom(PxController& controller, float height)
{
	return fits(controller, feetOf(controller) + vector3df(0.0f, kLift, 0.0f), height);
}

bool Mantle::findLedge(PxController& controller, const vector3df& forward, float jumpRise, Ledge& out) const
{
	if (controller.getType() != PxControllerShapeType::eCAPSULE)
		return false;

	const vector3df up(0.0f, 1.0f, 0.0f);
	const vector3df feet    = feetOf(controller);
	const float     current = static_cast<PxCapsuleController&>(controller).getHeight();
	const float     top     = g_reach + 0.1f;

	for (float ahead = kNearest; ahead <= kFarthest + 0.001f; ahead += kProbeStep)
	{
		const RaycastData down = probe(feet + forward * ahead + up * top, -up, top);
		if (!down.hit || !down.data.hasBlock)
			continue;

		const PxRaycastHit& hit = down.data.block;

		// Started inside something solid: a wall higher than the arms reach.
		if (hit.distance <= 0.0f)
			return false;

		const float height = hit.position.y - feet.Y;
		if (hit.normal.y < kFlat || height < 0.05f)
			continue;

		// Something lower to step onto comes first: stairs, a kerb, a ramp.
		if (height < kMinHeight)
			return false;

		if (height > g_reach || height < jumpRise || !climbable(hit))
			continue;

		// The face under the edge gives the way over it. No face (a rounded or
		// bevelled edge) falls back to the way the player looks.
		vector3df across = forward;
		vector3df stand(hit.position.x, hit.position.y, hit.position.z);

		const RaycastData face = probe(vector3df(feet.X, stand.Y - 0.1f, feet.Z), forward, ahead + 0.1f);
		if (face.hit && face.data.hasBlock && face.data.block.distance > 0.0f)
		{
			vector3df inward(-face.data.block.normal.x, 0.0f, -face.data.block.normal.z);
			if (inward.getLengthSQ() > 0.25f)
			{
				inward.normalize();
				if (inward.dotProduct(forward) < kFacing)
					continue;
				across  = inward;
				stand.X = face.data.block.position.x;
				stand.Z = face.data.block.position.z;
			}
		}
		stand += across * kInset;

		// Room from the top of the climb onto the ledge, standing or else crouched.
		// A slope reaches up under the edge of the capsule, so it is raised to suit.
		const float radius = static_cast<PxCapsuleController&>(controller).getRadius();
		const float lift   = kLift + radius * (1.0f / hit.normal.y - 1.0f);
		const vector3df above(feet.X, stand.Y + lift, feet.Z);
		const vector3df onTop(stand.X, stand.Y + lift, stand.Z);

		bool crouch = false;
		if (!fitsAcross(controller, above, onTop, current))
		{
			if (current <= kCrouchHeight || !fitsAcross(controller, above, onTop, kCrouchHeight))
				continue;
			crouch = true;
		}

		out.stand  = onTop;
		out.height = height;
		out.crouch = crouch;
		out.mover  = hit.actor->is<PxRigidDynamic>() ? hit.actor : nullptr;
		return true;
	}

	return false;
}

bool Mantle::tryStart(PxController& controller, const vector3df& forward, float velocityY, float gravity, int currentTime)
{
	if (!g_enabled || m_active || currentTime < m_retryAt)
		return false;

	const float rise = velocityY > 0.0f ? velocityY * velocityY / (2.0f * gravity) - 0.05f : 0.0f;

	Ledge ledge;
	if (!findLedge(controller, forward, rise, ledge))
		return false;

	m_active      = true;
	m_needsCrouch = ledge.crouch;
	m_time        = 0.0f;
	m_upTime      = 0.16f + 0.2f * ledge.height;
	if (m_needsCrouch)
		m_upTime = std::max(m_upTime, kCrouchUpTime);

	m_start  = feetOf(controller);
	m_end    = ledge.stand;
	m_target = m_start;

	m_mover = ledge.mover;
	if (m_mover)
		m_moverLocal = ledge.mover->getGlobalPose().transformInv(toPx(m_end));

	return true;
}

bool Mantle::followMover()
{
	if (!m_mover)
		return true;

	const RaycastData down = probe(m_end + vector3df(0.0f, 0.4f, 0.0f), vector3df(0.0f, -1.0f, 0.0f), 1.0f);
	if (!down.hit || !down.data.hasBlock || down.data.block.actor != m_mover)
		return false;

	const PxVec3    now = down.data.block.actor->getGlobalPose().transform(m_moverLocal);
	const vector3df moved(now.x - m_end.X, now.y - m_end.Y, now.z - m_end.Z);
	m_start += moved;
	m_end   += moved;
	return true;
}

PxVec3 Mantle::step(PxController& controller, float seconds)
{
	if (!m_active)
		return PxVec3(0.0f);

	const vector3df feet = feetOf(controller);

	if (!followMover())
	{
		m_active = false;
		return PxVec3(0.0f);
	}

	m_time += seconds;

	// Up, slowing toward the top so it carries on from the jump, then across.
	const float u = 1.0f - std::min(m_time / m_upTime, 1.0f);
	const float a = std::min(std::max((m_time - m_upTime) / kAcrossTime, 0.0f), 1.0f);
	const float s = a * a * (3.0f - 2.0f * a);

	m_target.X = m_start.X + (m_end.X - m_start.X) * s;
	m_target.Y = m_start.Y + (m_end.Y - m_start.Y) * (1.0f - u * u);
	m_target.Z = m_start.Z + (m_end.Z - m_start.Z) * s;

	return toPx(m_target - feet);
}

Mantle::Result Mantle::settle(PxController& controller, int currentTime)
{
	const bool blocked = !m_active || (m_target - feetOf(controller)).getLength() > kBlockedError;

	if (blocked)
	{
		m_active  = false;
		m_retryAt = currentTime + kRetryMs;
		return MR_BLOCKED;
	}

	if (m_time < m_upTime + kAcrossTime)
		return MR_CLIMBING;

	m_active = false;
	return MR_DONE;
}
