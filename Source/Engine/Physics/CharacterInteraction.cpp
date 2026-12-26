#include "CharacterInteraction.h"

#include <algorithm>
#include <cmath>

#undef max
#undef min

using namespace physx;

namespace
{
	float s_playerDensity = 2.0f;
	float s_pushStrength  = 1.0f;
	float s_pushSpin      = 0.0f;
	float s_weightScale   = 1.0f;
	float s_debrisSize    = 0.4f;
	float s_debrisMass    = 0.3f;

	// Contacts whose normal is steeper than this (|normal.y| below it) are
	// SIDES and push; flatter ones are floors or ceilings and do not. ~45 deg.
	constexpr float kSideContactMaxNormalY = 0.7f;

	// How squarely the player must be walking into a face to shove it: the
	// cosine between the walk direction and the face's inward normal. ~72 deg,
	// so brushing past a crate along its side leaves it alone.
	constexpr float kMinPushAlign = 0.3f;

	// Slower than this (units/sec, horizontal) is standing, not pushing.
	constexpr float kMinPushSpeed = 0.05f;

	// Friction assumed when a prop's shape has no material to read.
	constexpr float kDefaultStaticFriction = 0.5f;

	// Debris kick. The overlap reaches this far past the capsule's skin, so a
	// can lying under the rounded bottom is caught. Kicked debris leaves at the
	// walk speed x kKickSpeedScale, never slower than kKickMinSpeed (which is
	// also how fast debris the player stands still on is nudged out), with
	// kKickLift of that speed as an upward pop so it skitters rather than
	// grinding along the floor.
	constexpr float kKickReach      = 0.1f;
	constexpr float kKickSpeedScale = 1.1f;
	constexpr float kKickMinSpeed   = 1.0f;
	constexpr float kKickLift       = 0.2f;

	// A ground probe hit needs at least this much up in its normal to count as
	// standing on the body -- brushing a crate's side edge is not standing on it.
	constexpr float kGroundMinNormalY = 0.5f;

	// How far below the capsule the ground probe reaches, past the CCT's own
	// contactOffset hover. Enough to keep contact while a float sinks under the
	// player between steps, short enough not to grab a body a step below.
	constexpr float kGroundProbeReach = 0.15f;

	// A ride delta longer than this in one step is not riding, it is a teleport
	// (setPosition on the player, a body warped by script) or a released body's
	// address reused by a new one. Dropped rather than applied.
	constexpr float kMaxRideStep = 0.5f;

	// A dynamic body the character can act on: simulated and not kinematic.
	// Kinematic movers (elevators, doors) are infinitely heavy and already
	// ridden by the controllers; other CCTs' capsules are kinematic too.
	PxRigidDynamic* actable(PxRigidActor* actor)
	{
		if (!actor)
			return nullptr;

		PxRigidDynamic* dynamic = actor->is<PxRigidDynamic>();
		if (!dynamic)
			return nullptr;

		if (dynamic->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC)
			return nullptr;

		// Forces on a simulation-disabled actor are an error (PhysicsComponent
		// ::active false parks props this way).
		if (dynamic->getActorFlags() & PxActorFlag::eDISABLE_SIMULATION)
			return nullptr;

		return dynamic->getScene() ? dynamic : nullptr;
	}

	// Small AND light: the character walks through it and kicks it aside rather
	// than being stopped, stepping onto it or standing on it. Both, so a heavy
	// iron ball still blocks and a big light cardboard box is still pushed.
	bool isDebris(const PxRigidDynamic& body)
	{
		if (s_debrisSize <= 0.0f)
			return false;

		const PxVec3 size = body.getWorldBounds().getDimensions();
		if (std::max(size.x, std::max(size.y, size.z)) > s_debrisSize)
			return false;

		return body.getMass() <= s_debrisMass;
	}

	// toVec3(PxExtendedVec3) below is PhysX's own, from PxExtended.h.

	float gravityMagnitude(PxController& controller)
	{
		PxScene* scene = controller.getScene();
		return scene ? scene->getGravity().magnitude() : 0.0f;
	}

	PxVec3 gravityDirection(PxController& controller)
	{
		PxScene* scene = controller.getScene();
		const PxVec3 g = scene ? scene->getGravity() : PxVec3(0.0f);
		const float  m = g.magnitude();
		return (m > 1.0e-4f) ? g / m : -controller.getUpDirection();
	}

	float capsuleVolume(const PxController& controller)
	{
		if (controller.getType() != PxControllerShapeType::eCAPSULE)
			return 0.0f;

		const auto& capsule = static_cast<const PxCapsuleController&>(controller);
		const float r = capsule.getRadius();
		const float h = capsule.getHeight();
		return PxPi * r * r * h + (4.0f / 3.0f) * PxPi * r * r * r;
	}

	// ---------------------------------------------------------------------------

	// Actable bodies that are NOT debris -- the ground probe and the shove test.
	// Or, with wantDebris, ONLY debris -- the kick.
	class ActableFilter : public PxQueryFilterCallback
	{
	public:
		explicit ActableFilter(bool wantDebris = false) : m_wantDebris(wantDebris) {}

		PxQueryHitType::Enum preFilter(const PxFilterData&, const PxShape*,
		                               const PxRigidActor* actor, PxHitFlags&) override
		{
			const PxRigidDynamic* body = actable(const_cast<PxRigidActor*>(actor));
			return (body && isDebris(*body) == m_wantDebris) ? PxQueryHitType::eBLOCK
			                                                 : PxQueryHitType::eNONE;
		}

		PxQueryHitType::Enum postFilter(const PxFilterData&, const PxQueryHit&) override
		{
			return PxQueryHitType::eBLOCK;
		}

	private:
		bool m_wantDebris;
	};

	// Movers the player's controllers pass through -- see CharacterInteraction.h.
	// One entry per door actually swinging, so a linear search beats any map and
	// the usual case (empty) costs a single compare per move.
	struct Passable
	{
		PxRigidActor* actor;
		bool          wantsSolid;   // disarmed: drop it once the capsule is clear
	};

	std::vector<Passable> s_passable;

	bool passableActor(const PxRigidActor* actor)
	{
		for (const auto& p : s_passable)
			if (p.actor == actor)
				return true;

		return false;
	}

	// For the controllers' own move(): debris drops out of the sweep entirely.
	// Runs AFTER PhysX's filter-data equation (word0 groups, player clip), so it
	// only ever removes shapes, never adds them. Everything it keeps is eBLOCK,
	// which is what the no-callback path gives the CCT.
	class MoveFilter : public PxQueryFilterCallback
	{
	public:
		PxQueryHitType::Enum preFilter(const PxFilterData&, const PxShape*,
		                               const PxRigidActor* actor, PxHitFlags&) override
		{
			// A door mid-swing is swept THROUGH rather than collided with, so it
			// cannot shove the capsule or close around it.
			if (!s_passable.empty() && passableActor(actor))
				return PxQueryHitType::eNONE;

			const PxRigidDynamic* body = actable(const_cast<PxRigidActor*>(actor));
			return (body && isDebris(*body)) ? PxQueryHitType::eNONE : PxQueryHitType::eBLOCK;
		}

		PxQueryHitType::Enum postFilter(const PxFilterData&, const PxQueryHit&) override
		{
			return PxQueryHitType::eBLOCK;
		}
	};

	// The actable body the controller is standing on, and where. A sphere just
	// inside the capsule's bottom hemisphere, swept down past the contactOffset
	// hover -- a single ray down the middle misses a crate stood on at its edge.
	PxRigidDynamic* probeGround(PxController& controller, PxVec3& point)
	{
		PxScene* scene = controller.getScene();
		if (!scene || controller.getType() != PxControllerShapeType::eCAPSULE)
			return nullptr;

		const auto&  capsule = static_cast<const PxCapsuleController&>(controller);
		const float  r       = capsule.getRadius();
		const PxVec3 up      = controller.getUpDirection();
		const PxVec3 foot    = toVec3(controller.getFootPosition());

		// getFootPosition() is the GROUND contact -- it already sits contactOffset
		// below the capsule's geometric bottom -- so the bottom sphere's centre is
		// contactOffset + r above it, and the probe's lowest point starts
		// (r - probeRadius) + contactOffset above the ground.
		const float  contact     = controller.getContactOffset();
		const float  probeRadius = r * 0.9f;
		const PxVec3 origin      = foot + up * (contact + r);
		const float  reach       = (r - probeRadius) + contact + kGroundProbeReach;

		ActableFilter filter;
		PxSweepBuffer hit;
		const PxQueryFilterData filterData(PxQueryFlag::eDYNAMIC | PxQueryFlag::ePREFILTER);

		if (!scene->sweep(PxSphereGeometry(probeRadius), PxTransform(origin), -up, reach,
		                  hit, PxHitFlag::eDEFAULT, filterData, &filter) || !hit.hasBlock)
			return nullptr;

		// An initial overlap reports distance 0 with no usable position; its
		// normal is -dir, i.e. up, so it passes as ground at the foot.
		const bool overlapping = hit.block.distance <= 0.0f;
		if (!overlapping && hit.block.normal.dot(up) < kGroundMinNormalY)
			return nullptr;

		point = overlapping ? foot : hit.block.position;
		return hit.block.actor->is<PxRigidDynamic>();
	}

	// ---------------------------------------------------------------------------

	class HitReport : public PxUserControllerHitReport
	{
	public:
		void onShapeHit(const PxControllerShapeHit& hit) override
		{
			auto* body = static_cast<CharacterInteraction::Body*>(hit.controller->getUserData());
			if (!body || !body->moving)
				return;

			if (std::fabs(hit.worldNormal.y) > kSideContactMaxNormalY)
				return;

			PxRigidDynamic* actor = actable(hit.actor);
			if (!actor)
				return;

			// move() sweeps several times per call and reports a contact on each.
			// One push per body per move, from the first contact.
			for (const auto& push : body->pushes)
				if (push.actor == actor)
					return;

			body->pushes.push_back({ actor, toVec3(hit.worldPos), hit.worldNormal });
		}

		void onControllerHit(const PxControllersHit&) override {}
		void onObstacleHit(const PxControllerObstacleHit&) override {}
	};

	class Behavior : public PxControllerBehaviorCallback
	{
	public:
		PxControllerBehaviorFlags getBehaviorFlags(const PxShape&, const PxActor& actor) override
		{
			// Our ride replaces PhysX's for exactly the bodies we ride; every
			// other flag keeps the no-callback default of 0.
			const PxRigidDynamic* dynamic = actor.is<PxRigidDynamic>();
			if (dynamic && !(dynamic->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC))
				return PxControllerBehaviorFlag::eCCT_USER_DEFINED_RIDE;

			return PxControllerBehaviorFlags();
		}

		PxControllerBehaviorFlags getBehaviorFlags(const PxController&) override
		{
			return PxControllerBehaviorFlags();
		}

		PxControllerBehaviorFlags getBehaviorFlags(const PxObstacle&) override
		{
			// PhysX's own default for obstacles in the ride path.
			return PxControllerBehaviorFlag::eCCT_CAN_RIDE_ON_OBJECT;
		}
	};

	HitReport  s_hitReport;
	Behavior   s_behavior;
	MoveFilter s_moveFilter;

	// ---------------------------------------------------------------------------

	// The player's own horizontal (across-up) walk velocity, split into a unit
	// direction and a speed. False when they are not walking anywhere.
	bool walkDirection(const CharacterInteraction::Body& body, const PxVec3& up, PxVec3& dir, float& speed)
	{
		const PxVec3 side = body.wishVelocity - up * body.wishVelocity.dot(up);
		speed = side.magnitude();
		if (speed < kMinPushSpeed)
			return false;

		dir = side / speed;
		return true;
	}

	float staticFriction(const PxShape& shape)
	{
		PxMaterial* material = nullptr;
		if (shape.getNbMaterials() > 0 && shape.getMaterials(&material, 1) == 1 && material)
			return material->getStaticFriction();

		return kDefaultStaticFriction;
	}

	// Is the player walking into the side of a prop they can actually shove? The
	// controller's own capsule, swept along the walk for this step's distance.
	//
	// Used to switch auto-step OFF for the move. A capsule with a step offset
	// climbs anything under stepOffset PLUS what its rounded bottom rides up
	// (the PhysX guide says as much), so with 0.5 of step the player walked up
	// the face of every crate they leaned on instead of pushing it. Props too
	// heavy to budge (friction beats the push) keep auto-step, so a heavy crate
	// still works as a step.
	bool shovingMovable(const CharacterInteraction::Body& body, PxController& controller, float playerMass)
	{
		if (s_pushStrength <= 0.0f || playerMass <= 0.0f)
			return false;

		PxScene* scene = controller.getScene();
		if (!scene || controller.getType() != PxControllerShapeType::eCAPSULE)
			return false;

		const PxVec3 up = controller.getUpDirection();
		PxVec3 dir;
		float  speed;
		if (!walkDirection(body, up, dir, speed))
			return false;

		const auto& capsule = static_cast<const PxCapsuleController&>(controller);
		const PxCapsuleGeometry geometry(capsule.getRadius(), capsule.getHeight() * 0.5f);

		// PhysX capsules lie along local X; stand this one along up.
		const PxTransform pose(toVec3(controller.getPosition()), PxShortestRotation(PxVec3(1.0f, 0.0f, 0.0f), up));
		const float reach = speed * body.stepSeconds + controller.getContactOffset() + 0.05f;

		ActableFilter filter;
		PxSweepBuffer hit;
		const PxQueryFilterData filterData(PxQueryFlag::eDYNAMIC | PxQueryFlag::ePREFILTER);

		if (!scene->sweep(geometry, pose, dir, reach, hit, PxHitFlag::eDEFAULT, filterData, &filter) || !hit.hasBlock)
			return false;

		// A face, not a floor or a lid. An initial overlap (distance 0, normal
		// -dir) is a prop already pressed against us: that counts.
		if (hit.block.distance > 0.0f && std::fabs(hit.block.normal.dot(up)) > kSideContactMaxNormalY)
			return false;

		PxRigidDynamic* prop = hit.block.actor->is<PxRigidDynamic>();
		if (!prop || prop == body.ground)
			return false;

		// Movable when the push cap beats the prop's own static friction on the
		// ground -- mass x mu against pushStrength x the player's mass (g cancels).
		const float mu = hit.block.shape ? staticFriction(*hit.block.shape) : kDefaultStaticFriction;
		return prop->getMass() * mu < s_pushStrength * playerMass;
	}

	void applyPushes(CharacterInteraction::Body& body, PxController& controller, float mass, float g)
	{
		if (s_pushStrength <= 0.0f || mass <= 0.0f)
			return;

		// ALONG THE WALK, THROUGH THE CENTRE OF MASS. Pushing along the contact
		// normal at the contact point was physically honest and felt wrong: a
		// capsule never meets a crate face dead centre, so every shove twisted
		// the crate, and a corner contact sent it off sideways. The PhysX guide
		// calls this out by name. s_pushSpin blends a little of the honest lever
		// arm back in for anyone who wants the turn.
		const PxVec3 up = controller.getUpDirection();
		PxVec3 dir;
		float  playerSpeed;
		if (!walkDirection(body, up, dir, playerSpeed))
			return;

		const float maxImpulse = s_pushStrength * mass * g * body.stepSeconds;

		for (const auto& push : body.pushes)
		{
			// Standing on it: shoving the floor you stand on would be walking on
			// a treadmill that you are also driving.
			if (push.actor == body.ground)
				continue;

			// Walking INTO the face, not grazing along it.
			PxVec3 into = -(push.normal - up * push.normal.dot(up));
			const float len = into.magnitude();
			if (len < 1.0e-3f || dir.dot(into / len) < kMinPushAlign)
				continue;

			const float propSpeed = push.actor->getLinearVelocity().dot(dir);
			const float gap = playerSpeed - propSpeed;
			if (gap <= 0.0f)
				continue;

			const float propMass = push.actor->getMass();
			if (propMass <= 0.0f)
				continue;

			const PxVec3 impulse = dir * std::min(propMass * gap, maxImpulse);

			if (s_pushSpin <= 0.0f)
			{
				push.actor->addForce(impulse, PxForceMode::eIMPULSE, true);
				continue;
			}

			// The contact's sideways offset from the centre of mass, scaled. The
			// along-push and vertical parts are dropped: they would only tip it.
			const PxVec3 com = push.actor->getGlobalPose().transform(push.actor->getCMassLocalPose().p);
			PxVec3 lever = push.point - com;
			lever -= dir * lever.dot(dir);
			lever -= up * lever.dot(up);

			PxRigidBodyExt::addForceAtPos(*push.actor, impulse, com + lever * s_pushSpin,
			                              PxForceMode::eIMPULSE, true);
		}
	}

	// Debris the capsule now overlaps, sent out of the way. The move's sweep
	// ignored it, so without this the player would stand inside a bottle.
	// Velocity change, not impulse: debris is light by definition and should
	// scatter the same whatever it weighs.
	void kickDebris(const CharacterInteraction::Body& body, PxController& controller)
	{
		if (s_debrisSize <= 0.0f)
			return;

		PxScene* scene = controller.getScene();
		if (!scene || controller.getType() != PxControllerShapeType::eCAPSULE)
			return;

		const auto&  capsule = static_cast<const PxCapsuleController&>(controller);
		const float  r       = capsule.getRadius();
		const float  half    = capsule.getHeight() * 0.5f;
		const PxVec3 up      = controller.getUpDirection();
		const PxVec3 centre  = toVec3(controller.getPosition());

		const PxCapsuleGeometry geometry(r + controller.getContactOffset() + kKickReach, half);
		const PxTransform pose(centre, PxShortestRotation(PxVec3(1.0f, 0.0f, 0.0f), up));

		ActableFilter filter(true);
		PxOverlapHit hits[16];
		PxOverlapBuffer overlap(hits, 16);
		const PxQueryFilterData filterData(PxQueryFlag::eDYNAMIC | PxQueryFlag::ePREFILTER | PxQueryFlag::eNO_BLOCK);

		if (!scene->overlap(geometry, pose, overlap, filterData, &filter))
			return;

		PxVec3 walkDir;
		float  walkSpeed;
		const bool walking = walkDirection(body, up, walkDir, walkSpeed);

		PxRigidDynamic* kicked[16];
		PxU32 nbKicked = 0;

		for (PxU32 i = 0; i < overlap.getNbTouches(); i++)
		{
			PxRigidDynamic* debris = overlap.getTouch(i).actor->is<PxRigidDynamic>();
			if (!debris)
				continue;

			// A multi-shape prop reports once per shape.
			bool seen = false;
			for (PxU32 k = 0; k < nbKicked; k++)
				seen = seen || kicked[k] == debris;
			if (seen)
				continue;
			kicked[nbKicked++] = debris;

			// Out from the capsule's axis, across up.
			const PxVec3 com = debris->getGlobalPose().transform(debris->getCMassLocalPose().p);
			PxVec3 out = com - centre;
			out -= up * out.dot(up);
			const float outLen = out.magnitude();
			out = (outLen > 1.0e-3f) ? out / outLen : (walking ? walkDir : PxVec3(0.0f));

			// Walking: mostly ahead, bent toward whichever side it lay on, so a
			// can dead ahead is punted forward and one at the hip goes sideways.
			PxVec3 dir = walking ? walkDir + out * 0.5f : out;
			const float dirLen = dir.magnitude();
			if (dirLen < 1.0e-3f)
				continue;
			dir /= dirLen;

			const float target = std::max(walking ? walkSpeed * kKickSpeedScale : 0.0f, kKickMinSpeed);
			const float have   = debris->getLinearVelocity().dot(dir);
			if (have >= target)
				continue;

			const PxVec3 lift = up * (walking ? target * kKickLift : 0.0f);
			debris->addForce(dir * (target - have) + lift, PxForceMode::eVELOCITY_CHANGE, true);
		}
	}

	void applyWeight(CharacterInteraction::Body& body, PxController& controller,
	                 float mass, float g, bool swimming)
	{
		if (!body.ground || swimming || s_weightScale <= 0.0f || mass <= 0.0f || g <= 0.0f)
			return;

		const PxVec3 down = gravityDirection(controller);

		// Leaving it upward (a jump) presses on nothing this step.
		if (body.wishVelocity.dot(down) < 0.0f)
			return;

		PxVec3 impulse = down * (mass * g * s_weightScale * body.stepSeconds);

		// Landing: the fall speed the previous step carried, closed against the
		// body's own motion under the contact, shared as a perfectly inelastic
		// hit -- m_eff = m1 m2 / (m1 + m2). A light float takes most of the
		// player's speed and dunks; a heavy barge barely registers it.
		if (body.ground != body.anchorActor)
		{
			const float fall = body.lastWishVelocity.dot(down)
			                 - PxRigidBodyExt::getVelocityAtPos(*body.ground, body.groundPoint).dot(down);
			const float propMass = body.ground->getMass();
			if (fall > 0.0f && propMass > 0.0f)
			{
				const float effective = mass * propMass / (mass + propMass);
				impulse += down * (effective * fall * s_weightScale);
			}
		}

		PxRigidBodyExt::addForceAtPos(*body.ground, impulse, body.groundPoint, PxForceMode::eIMPULSE, true);
	}
}

namespace CharacterInteraction
{
	PxUserControllerHitReport*    hitReport()        { return &s_hitReport; }
	PxQueryFilterCallback*        moveFilter()       { return &s_moveFilter; }
	PxControllerBehaviorCallback* behaviorCallback() { return &s_behavior; }

	PxVec3 beforeMove(Body& body, PxController& controller, const PxVec3& displacement, float seconds)
	{
		if (body.volume <= 0.0f)
			body.volume = capsuleVolume(controller);

		body.pushes.clear();
		body.stepSeconds  = seconds;
		body.wishVelocity = (seconds > 0.0f) ? displacement / seconds : PxVec3(0.0f);
		body.moving       = seconds > 0.0f;

		// The hit report finds the Body through this for the length of move().
		// Cleared again in afterMove, so a controller moved by anything else
		// never reaches a Body that has since been destroyed.
		controller.setUserData(body.moving ? &body : nullptr);

		body.ground = body.moving ? probeGround(controller, body.groundPoint) : nullptr;

		// No auto-step into a prop being shoved, for this move only; afterMove
		// puts the controller's own step offset back.
		body.savedStepOffset = -1.0f;
		if (body.moving && shovingMovable(body, controller, playerMass(body)))
		{
			body.savedStepOffset = controller.getStepOffset();
			controller.setStepOffset(0.0f);
		}

		// Ride: the foot's anchor on this body, carried to where the body has
		// taken it since the last step. Same body only -- the anchor's actor is
		// compared, never dereferenced; body.ground is the live pointer.
		PxVec3 ride(0.0f);
		if (body.ground && body.ground == body.anchorActor)
		{
			ride = body.ground->getGlobalPose().transform(body.anchorLocal) - body.anchorWorld;
			if (ride.magnitudeSquared() > kMaxRideStep * kMaxRideStep)
				ride = PxVec3(0.0f);
		}
		return ride;
	}

	void afterMove(Body& body, PxController& controller, bool swimming)
	{
		controller.setUserData(nullptr);

		// Before the early-out below: a mover waiting to go solid again has to
		// be let go on every step, not only the ones the player was moving on.
		resolvePassable(controller);

		if (body.savedStepOffset >= 0.0f)
		{
			controller.setStepOffset(body.savedStepOffset);
			body.savedStepOffset = -1.0f;
		}

		if (!body.moving)
		{
			reset(body);
			return;
		}
		body.moving = false;

		const float mass = playerMass(body);
		const float g    = gravityMagnitude(controller);

		applyPushes(body, controller, mass, g);
		kickDebris(body, controller);
		applyWeight(body, controller, mass, g, swimming);

		// Re-anchor on where the foot ENDED this move, in the body's space.
		// Swimming clear of it or stepping off drops the anchor with the ground.
		if (body.ground && !swimming)
		{
			const PxVec3 foot = toVec3(controller.getFootPosition());
			body.anchorActor = body.ground;
			body.anchorWorld = foot;
			body.anchorLocal = body.ground->getGlobalPose().transformInv(foot);
		}
		else
		{
			body.anchorActor = nullptr;
		}

		body.lastWishVelocity = body.wishVelocity;
		body.ground = nullptr;
		body.pushes.clear();
	}

	void setPassable(PxRigidActor* actor, bool passable)
	{
		if (!actor)
			return;

		for (auto& p : s_passable)
		{
			if (p.actor != actor)
				continue;

			// Arming again cancels a pending disarm (a door caught mid-swing and
			// sent back); disarming only ASKS -- resolvePassable says when.
			p.wantsSolid = !passable;
			return;
		}

		if (passable)
			s_passable.push_back({ actor, false });
	}

	bool isPassable(const PxRigidActor* actor) { return passableActor(actor); }

	void forgetPassable(const PxRigidActor* actor)
	{
		for (size_t i = s_passable.size(); i-- > 0; )
			if (s_passable[i].actor == actor)
				s_passable.erase(s_passable.begin() + i);
	}

	void clearPassable() { s_passable.clear(); }

	void resolvePassable(PxController& controller)
	{
		if (s_passable.empty())
			return;

		PxRigidActor* capsule = controller.getActor();
		if (!capsule)
			return;

		// Bounds, not an exact overlap: the question is only "is the player
		// still inside the thing", and a leaf at rest -- which is the only state
		// this is ever asked about -- has bounds that are the leaf. Inflated 5%
		// past the capsule because the controller hovers contactOffset off every
		// surface, so a leaf resting against its skin still counts as touching.
		const PxBounds3 player = capsule->getWorldBounds(1.05f);

		for (size_t i = s_passable.size(); i-- > 0; )
		{
			const Passable& p = s_passable[i];

			if (!p.wantsSolid)
				continue;

			// Still standing in the leaf: hold the pass open, or it would turn
			// solid around them.
			if (p.actor->getWorldBounds().intersects(player))
				continue;

			s_passable.erase(s_passable.begin() + i);
		}
	}

	void reset(Body& body)
	{
		body.moving           = false;
		body.ground           = nullptr;
		body.anchorActor      = nullptr;
		body.lastWishVelocity = PxVec3(0.0f);
		body.pushes.clear();
	}

	float playerMass(const Body& body) { return s_playerDensity * body.volume; }

	float debrisSize()                  { return s_debrisSize; }
	void  setDebrisSize(float s)        { s_debrisSize = std::max(0.0f, s); }
	float debrisMass()                  { return s_debrisMass; }
	void  setDebrisMass(float m)        { s_debrisMass = std::max(0.0f, m); }
	float pushSpin()                    { return s_pushSpin; }
	void  setPushSpin(float s)          { s_pushSpin = std::min(1.0f, std::max(0.0f, s)); }
	float playerDensity()               { return s_playerDensity; }
	void  setPlayerDensity(float d)     { s_playerDensity = std::max(0.0f, d); }
	float pushStrength()                { return s_pushStrength; }
	void  setPushStrength(float s)      { s_pushStrength = std::max(0.0f, s); }
	float weightScale()                 { return s_weightScale; }
	void  setWeightScale(float s)       { s_weightScale = std::max(0.0f, s); }
}
