#include "ConstraintManager.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "Engine/Engine.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Utility/Utility.h"
#include "RopeVisual.h"

#undef min
#undef max

using namespace irr;
using namespace physx;

// --- Names ------------------------------------------------------------------------

const char* constraintTypeName(int type)
{
	switch (type)
	{
	case CT_WELD:        return "Weld";
	case CT_AXIS:        return "Axis";
	case CT_BALLSOCKET:  return "Ballsocket";
	case CT_SLIDER:      return "Slider";
	case CT_ROPE:        return "Rope";
	case CT_ELASTIC:     return "Elastic";
	case CT_WINCH:       return "Winch";
	case CT_HYDRAULIC:   return "Hydraulic";
	case CT_MUSCLE:      return "Muscle";
	case CT_MOTOR:       return "Motor";
	case CT_NOCOLLIDE:   return "No Collide";
	case CT_KEEPUPRIGHT: return "Keep Upright";
	case CT_DECOWIRE:    return "Wire (decor)";
	default:             return "?";
	}
}

const char* ropeStyleName(int style)
{
	switch (style)
	{
	case RS_ROPE:  return "Rope";
	case RS_WIRE:  return "Power wire";
	case RS_CABLE: return "Steel cable";
	default:       return "?";
	}
}

bool constraintIsLengthType(int type)
{
	return type == CT_ROPE || type == CT_ELASTIC || type == CT_WINCH
		|| type == CT_HYDRAULIC || type == CT_MUSCLE || type == CT_DECOWIRE;
}

bool constraintIsDecorative(int type)
{
	return type == CT_DECOWIRE;
}

bool constraintIsPivotType(int type)
{
	return type == CT_WELD || type == CT_AXIS || type == CT_MOTOR
		|| type == CT_BALLSOCKET || type == CT_SLIDER || type == CT_NOCOLLIDE;
}

ConstraintDesc constraintDefaults(int type, bool withKeys)
{
	ConstraintDesc d;
	d.type = type;

	switch (type)
	{
	case CT_ROPE:
		d.collide = true;
		d.width   = 0.03f;
		break;

	case CT_ELASTIC:
		d.collide   = true;
		d.width     = 0.03f;
		d.stiffness = 400.0f;
		d.damping   = 20.0f;
		break;

	case CT_WINCH:
		d.collide = true;
		d.width   = 0.03f;
		d.speed   = 3.0f;
		if (withKeys)
		{
			d.keyFwd  = KEYBOARD_KEY::KEY_NUMPAD7; // reel in
			d.keyBack = KEYBOARD_KEY::KEY_NUMPAD4; // pay out
		}
		break;

	case CT_HYDRAULIC:
		d.collide = true;
		d.width   = 0.05f;
		d.length2 = 1.0f;
		d.speed   = 2.0f;
		if (withKeys)
			d.keyFwd = KEYBOARD_KEY::KEY_NUMPAD5;
		break;

	case CT_MUSCLE:
		d.collide = true;
		d.width   = 0.05f;
		d.length2 = 1.0f;
		d.speed   = 1.0f; // seconds per cycle
		if (withKeys)
			d.keyFwd = KEYBOARD_KEY::KEY_NUMPAD6;
		break;

	case CT_MOTOR:
		d.speed  = 360.0f;
		d.torque = 2000.0f;
		if (withKeys)
		{
			d.keyFwd  = KEYBOARD_KEY::KEY_NUMPAD8;
			d.keyBack = KEYBOARD_KEY::KEY_NUMPAD2;
		}
		break;

	case CT_SLIDER:
		d.width   = 0.02f;
		d.limitLo = -1.0f; // units, once Limited is ticked
		d.limitHi =  1.0f;
		break;

	case CT_KEEPUPRIGHT:
		d.stiffness = 2000.0f;
		d.damping   = 200.0f;
		break;

	case CT_DECOWIRE:
		// Slack, not taut: a hanging wire with nothing to hold it up wants a
		// visible sag out of the box. Thin and dark by default.
		d.width   = 0.02f;
		d.length  = 0.5f;
		d.style   = RS_WIRE;
		d.collide = false; // means nothing here; kept off so the UI reads right
		break;

	default:
		break;
	}

	return d;
}

// --- Tunables ---------------------------------------------------------------------

bool  ConstraintManager::debugDraw      = false;
int   ConstraintManager::solverPosIters = 8;
int   ConstraintManager::solverVelIters = 2;
float ConstraintManager::maxMassRatio   = 10.0f;
float ConstraintManager::linearDamping  = 0.15f; // a swing halves in ~5 s
float ConstraintManager::angularDamping = 0.3f;

namespace
{
	// Velocity-drive gain for motors. The drive force is gain * (target - actual)
	// clamped to the torque setting, so a big gain makes the torque setting the
	// only thing that decides how hard a motor pushes. PhysX solves drives
	// implicitly, so a large value is stable.
	constexpr float kMotorGain = 1.0e6f;

	// Servo damping as a fraction of its stiffness: settles in roughly this many
	// seconds. NOT kMotorGain — that much damping against a spring of ~2e4 lets
	// a servo crawl to its target at a few hundredths of a radian a second.
	constexpr float kServoDampingRatio = 0.25f;

	// slot.applied while a servo's drive is in place (velocities never get near).
	constexpr float kServoApplied = 1.0e30f;
	constexpr float kNotApplied   = -1.0e30f;

	constexpr float kMinLength = kConstraintMinLength;

	// Distance-joint dead band, units: PhysX's own default (0.025 x the
	// tolerance scale's length, which is 1 here). See buildJoint().
	constexpr float kRopeTolerance = 0.025f;

	// Projection tolerances for the rigid D6 types: past these the solver
	// snaps the lighter body back instead of letting a long chain sag apart.
	constexpr float kProjectLinear  = 0.05f;
	constexpr float kProjectAngular = PxPi / 30.0f; // 6 degrees

	// Undrained events are only ever a backlog from a mode nothing drains in;
	// the oldest are dropped past this.
	constexpr size_t kMaxEvents = 256;

	PxVec3 toPx(const core::vector3df& v) { return PxVec3(v.X, v.Y, v.Z); }
	core::vector3df toIrr(const PxVec3& v) { return core::vector3df(v.x, v.y, v.z); }

	PxTransform frameToPx(const std::array<float, 7>& f)
	{
		PxQuat q(f[3], f[4], f[5], f[6]);
		if (q.magnitudeSquared() < 1e-12f)
			q = PxQuat(PxIdentity);
		return PxTransform(PxVec3(f[0], f[1], f[2]), q.getNormalized());
	}

	std::array<float, 7> pxToFrame(const PxTransform& t)
	{
		std::array<float, 7> f = { { t.p.x, t.p.y, t.p.z, t.q.x, t.q.y, t.q.z, t.q.w } };
		return f;
	}

	PxRigidDynamic* dynamicOf(PxRigidActor* actor)
	{
		return actor ? actor->is<PxRigidDynamic>() : nullptr;
	}

	bool isKinematic(PxRigidDynamic* body)
	{
		return body && (body->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC);
	}

	void wake(PxRigidActor* actor)
	{
		PxRigidDynamic* body = dynamicOf(actor);
		if (body && body->getScene() && !isKinematic(body)
			&& !(body->getActorFlags() & PxActorFlag::eDISABLE_SIMULATION))
			body->wakeUp();
	}

	std::string entityName(entityid id)
	{
		if (id >= _entity_null_value)
			return "world";

		anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);
		if (entity.isValid() && entity.hasComponent<DescriptorComponent>())
			return entity.getComponent<DescriptorComponent>().name + "#" + std::to_string(id);

		return "#" + std::to_string(id);
	}

	bool isD6Type(int type)
	{
		return !constraintIsLengthType(type);
	}
}

// --- Singleton --------------------------------------------------------------------

ConstraintManager& ConstraintManager::get()
{
	static ConstraintManager instance;
	return instance;
}

ConstraintManager::~ConstraintManager()
{
	// Normally empty by now (Engine::closeScene ran). If the process is exiting
	// straight out of game mode it may not be, and by this point the scene
	// manager and the PhysX scene are already destroyed: removing a rope node or
	// releasing a joint here would touch freed memory. Let them go untouched.
	for (Slot& slot : m_slots)
	{
		slot.rope.release();
		slot.joint = nullptr;
	}
}

// --- Handles ----------------------------------------------------------------------

ConstraintHandle ConstraintManager::handleOf(size_t index) const
{
	return (static_cast<ConstraintHandle>(m_slots[index].generation) << 16)
		| static_cast<ConstraintHandle>(index + 1);
}

ConstraintManager::Slot* ConstraintManager::slotFor(ConstraintHandle handle)
{
	const size_t index = static_cast<size_t>(handle & 0xFFFFu);
	if (index == 0 || index > m_slots.size())
		return nullptr;

	Slot& slot = m_slots[index - 1];
	if (!slot.used || slot.generation != static_cast<std::uint16_t>(handle >> 16))
		return nullptr;

	return &slot;
}

const ConstraintManager::Slot* ConstraintManager::slotFor(ConstraintHandle handle) const
{
	return const_cast<ConstraintManager*>(this)->slotFor(handle);
}

bool ConstraintManager::isValid(ConstraintHandle handle) const
{
	return slotFor(handle) != nullptr;
}

int ConstraintManager::type(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	return slot ? slot->desc.type : -1;
}

int ConstraintManager::count() const
{
	int n = 0;
	for (const Slot& slot : m_slots)
		if (slot.used)
			++n;
	return n;
}

ConstraintHandle ConstraintManager::findByOwner(entityid owner) const
{
	if (owner >= _entity_null_value)
		return kNoConstraint;

	for (size_t i = 0; i < m_slots.size(); ++i)
		if (m_slots[i].used && m_slots[i].owner == owner)
			return handleOf(i);

	return kNoConstraint;
}

void ConstraintManager::findOn(entityid body, std::vector<ConstraintHandle>& out) const
{
	if (body >= _entity_null_value)
		return;

	for (size_t i = 0; i < m_slots.size(); ++i)
	{
		const Slot& slot = m_slots[i];
		if (slot.used && ((slot.a.actor && slot.a.id == body) || (slot.b.actor && slot.b.id == body)))
			out.push_back(handleOf(i));
	}
}

// --- Endpoints --------------------------------------------------------------------

bool ConstraintManager::resolve(entityid id, Endpoint& out, std::string* error) const
{
	out = Endpoint();

	if (id >= _entity_null_value)
		return true; // the world

	anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);
	if (!entity.isValid() || !entity.hasComponent<PhysicsComponent>())
	{
		if (error) *error = "not a physics prop";
		return false;
	}

	// PhysicsComponent::actor is typed PxRigidDynamic*, but PCT_CONVEX stores a
	// PxRigidStatic there through a reinterpret_cast. Read it back as the base
	// class and ask PhysX what it really is.
	PxRigidActor* actor = reinterpret_cast<PxRigidActor*>(entity.getComponent<PhysicsComponent>().actor);
	if (!actor || !actor->getScene())
	{
		if (error) *error = "prop has no physics body";
		return false;
	}

	if (!actor->is<PxRigidDynamic>())
		return true; // static: behaves exactly like the world

	if (actor->getActorFlags() & PxActorFlag::eDISABLE_SIMULATION)
	{
		if (error) *error = "prop is inactive";
		return false;
	}

	out.id    = id;
	out.actor = actor;
	return true;
}

bool ConstraintManager::endpointValid(const Endpoint& e) const
{
	if (!e.actor)
		return true;

	// Compared as a pointer BEFORE anything dereferences it: if the entity went,
	// the actor went with it, and PhysX reuses actor addresses.
	anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByID(e.id);
	if (!entity.isValid() || !entity.hasComponent<PhysicsComponent>())
		return false;

	if (reinterpret_cast<PxRigidActor*>(entity.getComponent<PhysicsComponent>().actor) != e.actor)
		return false;

	return e.actor->getScene() != nullptr;
}

// --- Creation ---------------------------------------------------------------------

ConstraintHandle ConstraintManager::create(const ConstraintDesc& settings, const Attach& a, const Attach& b,
                                           std::string* error, bool persistent)
{
	if (settings.type < 0 || settings.type >= CT_COUNT)
	{
		if (error) *error = "unknown constraint type";
		return kNoConstraint;
	}

	// Keep Upright pivots on A's body origin, which the rules cannot look up.
	PxVec3 bodyPosA = toPx(a.point);
	{
		Endpoint ea;
		if (resolve(a.id, ea, nullptr) && ea.actor)
			bodyPosA = ea.actor->getGlobalPose().p;
	}

	const ConstraintFrames frames = deriveFromClicks(settings, a, b, bodyPosA);

	CreateOptions options;
	options.drive      = frames.drive;
	options.persistent = persistent;

	return createWorld(frames.desc, a.id, b.id, frames.worldA, frames.worldB, options, error);
}

ConstraintHandle ConstraintManager::createWorld(const ConstraintDesc& settings, entityid idA, entityid idB,
                                                const PxTransform& worldA, const PxTransform& worldB,
                                                const CreateOptions& options, std::string* error)
{
	const int type = settings.type;
	if (type < 0 || type >= CT_COUNT)
	{
		if (error) *error = "unknown constraint type";
		return kNoConstraint;
	}

	// A decorative wire builds no joint, so it needs no PhysX scene at all —
	// that is what lets the editor show one while nothing is simulating.
	const bool deco = constraintIsDecorative(type);

	if (!deco && (!PhysicsManager::Get() || !PhysicsManager::Get()->scene()))
	{
		if (error) *error = "no physics scene";
		return kNoConstraint;
	}

	Endpoint ea, eb;

	if (deco)
	{
		// Never fails: an end that is not a live physics body (a brush, a static
		// prop, the world, or anything at all in the editor) simply becomes a
		// world end, and its frame is already the world point the caller wants.
		// A decoration must always appear.
		if (!resolve(idA, ea, nullptr)) ea = Endpoint();
		if (!resolve(idB, eb, nullptr)) eb = Endpoint();
	}
	else
	{
		if (!resolve(idA, ea, error))
			return kNoConstraint;

		// Keep upright is a one-body constraint: it holds a body against the world.
		if (type == CT_KEEPUPRIGHT)
			eb = Endpoint();
		else if (!resolve(idB, eb, error))
			return kNoConstraint;

		if (!ea.actor && !eb.actor)
		{
			if (error) *error = "needs at least one physics prop";
			return kNoConstraint;
		}

		// A decoration may loop back onto the same prop; a joint may not.
		if (ea.actor && ea.actor == eb.actor)
		{
			if (error) *error = "both ends are on the same prop";
			return kNoConstraint;
		}
	}

	const PxTransform poseA = ea.actor ? ea.actor->getGlobalPose() : PxTransform(PxIdentity);
	const PxTransform poseB = eb.actor ? eb.actor->getGlobalPose() : PxTransform(PxIdentity);

	ConstraintDesc desc = settings;
	desc.frameA = pxToFrame(poseA.getInverse() * worldA);
	desc.frameB = pxToFrame(poseB.getInverse() * worldB);

	const float curLength = constraintIsLengthType(type) ? desc.length : 0.0f;

	return install(desc, ea, eb, curLength, 0.0f, options, error);
}

void ConstraintManager::applyLimits(PxD6Joint* d6, const ConstraintDesc& desc)
{
	switch (desc.type)
	{
	case CT_AXIS:
	case CT_MOTOR:
		if (desc.limited)
		{
			float lo = core::clamp(std::min(desc.limitLo, desc.limitHi), -359.9f, 359.9f);
			float hi = core::clamp(std::max(desc.limitLo, desc.limitHi), -359.9f, 359.9f);
			if (hi - lo < 0.1f)
				hi = lo + 0.1f;

			d6->setMotion(PxD6Axis::eTWIST, PxD6Motion::eLIMITED);
			d6->setTwistLimit(PxJointAngularLimitPair(lo * core::DEGTORAD, hi * core::DEGTORAD));
		}
		else
		{
			d6->setMotion(PxD6Axis::eTWIST, PxD6Motion::eFREE);
		}
		break;

	case CT_SLIDER:
		if (desc.limited)
		{
			const float lo = std::min(desc.limitLo, desc.limitHi);
			const float hi = std::max(desc.limitLo, desc.limitHi);

			d6->setMotion(PxD6Axis::eX, PxD6Motion::eLIMITED);
			d6->setLinearLimit(PxD6Axis::eX, PxJointLinearLimitPair(
				PhysicsManager::Get()->physics()->getTolerancesScale(), lo, std::max(hi, lo + 0.001f)));
		}
		else
		{
			d6->setMotion(PxD6Axis::eX, PxD6Motion::eFREE);
		}
		break;

	case CT_BALLSOCKET:
		if (desc.limited)
		{
			d6->setMotion(PxD6Axis::eSWING1, PxD6Motion::eLIMITED);
			d6->setMotion(PxD6Axis::eSWING2, PxD6Motion::eLIMITED);
			d6->setSwingLimit(PxJointLimitCone(core::clamp(desc.coneY, 0.1f, 179.9f) * core::DEGTORAD,
			                                   core::clamp(desc.coneZ, 0.1f, 179.9f) * core::DEGTORAD));
		}
		else
		{
			d6->setMotion(PxD6Axis::eSWING1, PxD6Motion::eFREE);
			d6->setMotion(PxD6Axis::eSWING2, PxD6Motion::eFREE);
		}
		break;

	default:
		break;
	}
}

PxJoint* ConstraintManager::buildJoint(const ConstraintDesc& desc, PxRigidActor* a, PxRigidActor* b)
{
	PxPhysics& physics = *PhysicsManager::Get()->physics();

	const PxTransform fa = frameToPx(desc.frameA);
	const PxTransform fb = frameToPx(desc.frameB);

	PxJoint* joint = nullptr;

	if (constraintIsLengthType(desc.type))
	{
		PxDistanceJoint* dj = PxDistanceJointCreate(physics, a, fa, b, fb);
		if (!dj)
			return nullptr;

		// NOT zero. Past max length the solver corrects only the error beyond
		// max + tolerance (ExtDistanceJoint.cpp, DistanceJointSolverPrep), and
		// below max it adds no row at all. At 0 a resting prop sagged past max
		// under gravity, was pushed back to exactly max, lost the row, sagged
		// again: an on/off cycle every step, and the hanging prop vibrated. The
		// band must exceed one step's sag (g*dt^2 = 0.011 at this project's 4x
		// gravity); a rope at rest then sits inside it with one steady row.
		dj->setTolerance(kRopeTolerance);
		joint = dj;
	}
	else
	{
		PxD6Joint* d6 = PxD6JointCreate(physics, a, fa, b, fb);
		if (!d6)
			return nullptr;

		// D6 starts with every axis LOCKED — a weld as it stands.
		switch (desc.type)
		{
		case CT_AXIS:
		case CT_MOTOR:
			d6->setMotion(PxD6Axis::eTWIST, PxD6Motion::eFREE);
			if (desc.type == CT_AXIS && desc.friction > 0.0f)
				d6->setDrive(PxD6Drive::eTWIST, PxD6JointDrive(0.0f, desc.friction, PX_MAX_F32));
			break;

		case CT_BALLSOCKET:
			d6->setMotion(PxD6Axis::eTWIST,  PxD6Motion::eFREE);
			d6->setMotion(PxD6Axis::eSWING1, PxD6Motion::eFREE);
			d6->setMotion(PxD6Axis::eSWING2, PxD6Motion::eFREE);
			break;

		case CT_SLIDER:
			d6->setMotion(PxD6Axis::eX, PxD6Motion::eFREE);
			break;

		case CT_NOCOLLIDE:
		case CT_KEEPUPRIGHT:
			d6->setMotion(PxD6Axis::eX,      PxD6Motion::eFREE);
			d6->setMotion(PxD6Axis::eY,      PxD6Motion::eFREE);
			d6->setMotion(PxD6Axis::eZ,      PxD6Motion::eFREE);
			d6->setMotion(PxD6Axis::eTWIST,  PxD6Motion::eFREE);
			d6->setMotion(PxD6Axis::eSWING1, PxD6Motion::eFREE);
			d6->setMotion(PxD6Axis::eSWING2, PxD6Motion::eFREE);
			if (desc.type == CT_KEEPUPRIGHT)
			{
				d6->setDrive(PxD6Drive::eSWING,
				             PxD6JointDrive(desc.stiffness, desc.damping,
				                            desc.torque > 0.0f ? desc.torque : PX_MAX_F32));
				d6->setDrivePosition(PxTransform(PxIdentity));
			}
			break;

		default:
			break;
		}

		// Optional limits replace the FREE motions set above.
		applyLimits(d6, desc);

		if (desc.type == CT_WELD || desc.type == CT_AXIS || desc.type == CT_MOTOR
			|| desc.type == CT_BALLSOCKET || desc.type == CT_SLIDER)
		{
			d6->setConstraintFlag(PxConstraintFlag::ePROJECTION, true);
			d6->setProjectionLinearTolerance(kProjectLinear);
			d6->setProjectionAngularTolerance(kProjectAngular);
		}

		joint = d6;
	}

	joint->setConstraintFlag(PxConstraintFlag::eCOLLISION_ENABLED, desc.collide);

	// A light body hung off a heavy one (a can under a crate) is the classic
	// way to make the solver jitter. Scaling the heavy side's inverse mass FOR
	// THIS JOINT ONLY caps the ratio it sees; the bodies' real masses are
	// untouched for everything else.
	PxRigidDynamic* da = dynamicOf(a);
	PxRigidDynamic* db = dynamicOf(b);
	if (maxMassRatio > 0.0f && da && db && !isKinematic(da) && !isKinematic(db))
	{
		const float ma = da->getMass();
		const float mb = db->getMass();

		if (ma > 0.0f && mb > 0.0f)
		{
			if (ma > mb * maxMassRatio)
			{
				const float s = ma / (mb * maxMassRatio);
				joint->setInvMassScale0(s);
				joint->setInvInertiaScale0(s);
			}
			else if (mb > ma * maxMassRatio)
			{
				const float s = mb / (ma * maxMassRatio);
				joint->setInvMassScale1(s);
				joint->setInvInertiaScale1(s);
			}
		}
	}

	return joint;
}

void ConstraintManager::applyBreakForce(Slot& slot)
{
	if (!slot.joint)
		return;

	if (slot.desc.breakMult <= 0.0f)
	{
		slot.joint->setBreakForce(PX_MAX_F32, PX_MAX_F32);
		return;
	}

	// Break threshold: a multiple of the heavier body's weight, and the same
	// force at the body's own radius for torque. Recomputed on every enable, so
	// a body whose mass changed while the constraint was off is weighed again.
	float mass = 0.0f, radius = 0.5f;
	for (PxRigidActor* actor : { slot.a.actor, slot.b.actor })
	{
		if (PxRigidDynamic* body = dynamicOf(actor))
		{
			if (body->getMass() > mass)
			{
				mass   = body->getMass();
				radius = std::max(0.1f, body->getWorldBounds().getExtents().magnitude());
			}
		}
	}

	const float g     = PhysicsManager::Get()->scene()->getGravity().magnitude();
	const float force = std::max(1.0f, slot.desc.breakMult * mass * g);
	slot.joint->setBreakForce(force, force * radius);
}

bool ConstraintManager::activate(Slot& slot, std::string* error)
{
	if (slot.joint)
		return true;

	// A decorative wire IS its rope visual and nothing else: no PxJoint, no
	// solver boost, no damping floor, no break force. Whatever it hangs from is
	// left exactly as it was found — that is the whole point of the type.
	if (constraintIsDecorative(slot.desc.type))
	{
		slot.enabled = true;

		if (slot.desc.width > 0.0f && !slot.rope)
			slot.rope.reset(new RopeVisual(slot.desc.width, slot.desc.style));

		return true;
	}

	PxJoint* joint = buildJoint(slot.desc, slot.a.actor, slot.b.actor);
	if (!joint)
	{
		if (error) *error = "PhysX refused the joint";
		return false;
	}

	slot.joint   = joint;
	slot.enabled = true;
	slot.applied = kNotApplied;
	slot.fwdWas  = false;
	slot.backWas = false;

	applyBreakForce(slot);

	retainBody(slot.a.actor);
	retainBody(slot.b.actor);

	if (constraintIsLengthType(slot.desc.type))
		applyDistance(slot);

	// Push the starting drive state (motors with no keys run immediately).
	applyDrives(slot, 0.0f);

	if (slot.desc.width > 0.0f && (constraintIsLengthType(slot.desc.type) || slot.desc.type == CT_SLIDER))
		slot.rope.reset(new RopeVisual(slot.desc.width, slot.desc.style));

	wake(slot.a.actor);
	wake(slot.b.actor);
	return true;
}

void ConstraintManager::deactivate(Slot& slot)
{
	slot.enabled = false;
	slot.rope.reset();

	if (!slot.joint)
		return;

	// Releasing a joint whose actors are already gone is fine — the PxJoint
	// object outlives them (that is the leak forgetActor exists to close).
	slot.joint->release();
	slot.joint = nullptr;

	// Only touch a body that is still alive; a dead one just leaves the table.
	if (endpointValid(slot.a)) releaseBody(slot.a.actor); else m_bodies.erase(slot.a.actor);
	if (endpointValid(slot.b)) releaseBody(slot.b.actor); else m_bodies.erase(slot.b.actor);

	// Freed bodies settle under gravity rather than hanging mid-air asleep.
	if (endpointValid(slot.a)) wake(slot.a.actor);
	if (endpointValid(slot.b)) wake(slot.b.actor);
}

ConstraintHandle ConstraintManager::install(const ConstraintDesc& desc, const Endpoint& a, const Endpoint& b,
                                            float curLength, float phase, const CreateOptions& options,
                                            std::string* error)
{
	size_t index = m_slots.size();
	for (size_t i = 0; i < m_slots.size(); ++i)
	{
		if (!m_slots[i].used)
		{
			index = i;
			break;
		}
	}

	if (index >= 0xFFFFu)
	{
		if (error) *error = "too many constraints";
		return kNoConstraint;
	}

	if (index == m_slots.size())
		m_slots.emplace_back();

	Slot& slot = m_slots[index];
	slot.used       = true;
	slot.desc       = desc;
	slot.a          = a;
	slot.b          = b;
	slot.joint      = nullptr;
	slot.owner      = options.owner;
	slot.enabled    = false;
	slot.persistent = options.persistent;
	slot.curLength  = curLength > 0.0f ? curLength : desc.length;
	slot.drive      = options.drive > 0 ? 1 : (options.drive < 0 ? -1 : 0);
	slot.phase      = phase;
	slot.applied    = kNotApplied;
	slot.fwdWas     = false;
	slot.backWas    = false;
	slot.rope.reset();

	// Hydraulics and muscles are on (1) or off (0), never reversed.
	if ((desc.type == CT_HYDRAULIC || desc.type == CT_MUSCLE) && slot.drive < 0)
		slot.drive = 1;

	if (options.enabled && !activate(slot, error))
	{
		slot.used  = false;
		slot.owner = _entity_null_value;
		slot.a     = Endpoint();
		slot.b     = Endpoint();
		return kNoConstraint;
	}

	return handleOf(index);
}

// --- Removal ----------------------------------------------------------------------

void ConstraintManager::pushEvent(const Slot& slot, int reason)
{
	if (m_events.size() >= kMaxEvents)
		m_events.erase(m_events.begin());

	Event e;
	e.handle = handleOf(static_cast<size_t>(&slot - m_slots.data()));
	e.owner  = slot.owner;
	e.reason = reason;
	m_events.push_back(e);
}

void ConstraintManager::drainEvents(std::vector<Event>& out)
{
	out.clear();
	out.swap(m_events);
}

void ConstraintManager::releaseSlot(Slot& slot, bool broken)
{
	if (!slot.used)
		return;

	if (broken)
	{
		// Where the joint was: A's frame, on A if A is still there.
		PxTransform pose(PxIdentity);
		if (slot.a.actor && endpointValid(slot.a))
			pose = slot.a.actor->getGlobalPose();
		const core::vector3df at = toIrr(pose.transform(frameToPx(slot.desc.frameA).p));

		if (auto* pm = ParticleManager::Get())
		{
			// Not left to whoever happened to load it first (weapons,
			// GameplaySystem::ensureEffects): a scene with neither logged
			// "unknown effect 'spark'". precache() skips an effect already loaded.
			pm->precache("spark", _asset_psys("spark"));

			const uint32_t handle = pm->spawn("spark", SPK::IRR::irr2spk(at));
			if (handle)
				pm->setEmitterDirection(handle, core::vector3df(0.0f, 1.0f, 0.0f));
		}

		// constraint_break1.wav (crossbow twang, for ropes) and
		// constraint_break2.wav (metal clank, for welds) are placeholder copies;
		// one is picked at random.
		if (SoundManager::Get() && SoundManager::Get()->sound())
			SoundManager::Get()->sound()->playRandomized3D("content/sound/physics/constraint_break",
				at, 0.08f, 4, 0.9f, "constraint_break");
	}

	// Before the generation moves on, so the event names the handle its owner
	// knows.
	pushEvent(slot, broken ? CE_BROKEN : CE_REMOVED);

	deactivate(slot);

	slot.used  = false;
	slot.owner = _entity_null_value;
	slot.a     = Endpoint();
	slot.b     = Endpoint();

	if (++slot.generation == 0)
		slot.generation = 1;
}

bool ConstraintManager::remove(ConstraintHandle handle)
{
	Slot* slot = slotFor(handle);
	if (!slot)
		return false;

	releaseSlot(*slot, false);
	return true;
}

bool ConstraintManager::breakNow(ConstraintHandle handle)
{
	Slot* slot = slotFor(handle);
	if (!slot)
		return false;

	releaseSlot(*slot, true);
	return true;
}

int ConstraintManager::removeAllOn(entityid id, int type)
{
	if (id >= _entity_null_value)
		return 0;

	int removed = 0;
	for (Slot& slot : m_slots)
	{
		if (!slot.used)
			continue;
		if (type >= 0 && slot.desc.type != type)
			continue;
		if ((slot.a.actor && slot.a.id == id) || (slot.b.actor && slot.b.id == id))
		{
			releaseSlot(slot, false);
			++removed;
		}
	}
	return removed;
}

int ConstraintManager::removeAll()
{
	int removed = 0;
	for (Slot& slot : m_slots)
	{
		if (slot.used)
		{
			releaseSlot(slot, false);
			++removed;
		}
	}
	return removed;
}

void ConstraintManager::forgetActor(PxRigidActor* actor)
{
	if (!actor)
		return;

	// Before releasing anything: the body is on its way out, so its solver
	// counts must not be "restored" on a dying actor.
	m_bodies.erase(actor);

	for (Slot& slot : m_slots)
	{
		if (slot.used && (slot.a.actor == actor || slot.b.actor == actor))
			releaseSlot(slot, false);
	}

	// Entity ids are reused; a dead prop's id must not leave the NEXT entity to
	// get it looking player-frozen (and so grabbable by the gravity gun).
	if (actor->is<PxRigidDynamic>())
	{
		const entityid id = static_cast<entityid>(reinterpret_cast<std::uintptr_t>(actor->userData));
		m_frozen.erase(std::remove(m_frozen.begin(), m_frozen.end(), id), m_frozen.end());
	}
}

void ConstraintManager::clear()
{
	// Runs from Engine::closeScene, before the entities are killed and the
	// PhysX scene released, so every joint can still be released properly.
	const bool haveScene = PhysicsManager::Get() && PhysicsManager::Get()->scene();

	for (Slot& slot : m_slots)
	{
		if (slot.used && slot.joint && haveScene)
			slot.joint->release();
		slot.joint = nullptr;
		slot.rope.reset();
	}

	m_slots.clear();
	m_bodies.clear();
	m_frozen.clear();
	m_events.clear();

	m_hasStaged        = false;
	m_authoredResolved = false;
	m_staged = ConstraintSave();
	m_stagedOrder.clear();
}

// --- Solver iterations ------------------------------------------------------------

void ConstraintManager::retainBody(PxRigidActor* actor)
{
	PxRigidDynamic* body = dynamicOf(actor);
	if (!body)
		return;

	auto it = m_bodies.find(actor);
	if (it != m_bodies.end())
	{
		++it->second.count;
		return;
	}

	BodyRef ref;
	ref.count = 1;
	body->getSolverIterationCounts(ref.pos, ref.vel);
	ref.linDamp = body->getLinearDamping();
	ref.angDamp = body->getAngularDamping();
	m_bodies[actor] = ref;

	body->setSolverIterationCounts(std::max<PxU32>(ref.pos, static_cast<PxU32>(std::max(1, solverPosIters))),
	                               std::max<PxU32>(ref.vel, static_cast<PxU32>(std::max(1, solverVelIters))));

	// Without this a rope pendulum is lossless: nothing else in the scene takes
	// energy out of a body swinging through air.
	body->setLinearDamping(std::max(ref.linDamp, linearDamping));
	body->setAngularDamping(std::max(ref.angDamp, angularDamping));
}

void ConstraintManager::releaseBody(PxRigidActor* actor)
{
	auto it = m_bodies.find(actor);
	if (it == m_bodies.end())
		return;

	if (--it->second.count > 0)
		return;

	if (PxRigidDynamic* body = dynamicOf(actor))
	{
		body->setSolverIterationCounts(it->second.pos, it->second.vel);
		body->setLinearDamping(it->second.linDamp);
		body->setAngularDamping(it->second.angDamp);
	}

	m_bodies.erase(it);
}

// --- Per-step ---------------------------------------------------------------------

void ConstraintManager::step(float dtMs)
{
	if (!PhysicsManager::Get() || !PhysicsManager::Get()->scene())
		return;

	const float dt = std::max(0.0f, dtMs * 0.001f);

	for (Slot& slot : m_slots)
	{
		if (!slot.used)
			continue;

		// Validity FIRST — a removed end's actor pointer may already dangle.
		// Disabled slots are checked too: they still hold their ends.
		if (!endpointValid(slot.a) || !endpointValid(slot.b))
		{
			releaseSlot(slot, false);
			continue;
		}

		if (!slot.joint)
		{
			if (debugDraw)
				drawDebug(slot);
			continue;
		}

		// Broken by the previous simulate(). PhysX keeps a broken joint around
		// (inert) until it is released.
		if (slot.joint->getConstraintFlags() & PxConstraintFlag::eBROKEN)
		{
			releaseSlot(slot, true);
			continue;
		}

		applyDrives(slot, dt);

		if (debugDraw)
			drawDebug(slot);
	}
}

void ConstraintManager::applyDistance(Slot& slot)
{
	if (!slot.joint)
		return;

	PxDistanceJoint* dj = static_cast<PxDistanceJoint*>(slot.joint);
	const ConstraintDesc& d = slot.desc;
	const float L = std::max(kMinLength, slot.curLength);

	// Min is cleared before max moves so the pair is never min > max, which
	// PhysX rejects.
	dj->setMinDistance(0.0f);
	dj->setMaxDistance(L);

	PxDistanceJointFlags flags = PxDistanceJointFlag::eMAX_DISTANCE_ENABLED;

	switch (d.type)
	{
	case CT_ROPE:
		if (d.rigid)
		{
			dj->setMinDistance(L);
			flags |= PxDistanceJointFlag::eMIN_DISTANCE_ENABLED;
		}
		break;

	case CT_ELASTIC:
		flags |= PxDistanceJointFlag::eSPRING_ENABLED;
		dj->setStiffness(std::max(0.0f, d.stiffness));
		dj->setDamping(std::max(0.0f, d.damping));
		break;

	case CT_HYDRAULIC:
	case CT_MUSCLE:
		dj->setMinDistance(L);
		flags |= PxDistanceJointFlag::eMIN_DISTANCE_ENABLED;
		if (d.stiffness > 0.0f)
		{
			flags |= PxDistanceJointFlag::eSPRING_ENABLED;
			dj->setStiffness(d.stiffness);
			dj->setDamping(std::max(0.0f, d.damping));
		}
		break;

	default:
		break;
	}

	dj->setDistanceJointFlags(flags);
}

void ConstraintManager::applyDrives(Slot& slot, float dt)
{
	// A disabled constraint keeps its drive state; it is pushed when the joint
	// comes back (activate()).
	if (!slot.joint)
		return;

	const ConstraintDesc& d = slot.desc;

	// Read here, in one place, so the keys could later arrive as a per-tick
	// input command instead (see the multiplayer note in the plan). Respects
	// the input lock: no driving from behind the console or a menu.
	InputManager* input = InputManager::Get();
	const bool fwd  = d.keyFwd  >= 0 && input && input->isKeyPressed(d.keyFwd);
	const bool back = d.keyBack >= 0 && input && input->isKeyPressed(d.keyBack);
	const bool fwdPressed  = fwd  && !slot.fwdWas;
	const bool backPressed = back && !slot.backWas;
	slot.fwdWas  = fwd;
	slot.backWas = back;

	const bool hasKeys = d.keyFwd >= 0 || d.keyBack >= 0;

	switch (d.type)
	{
	case CT_MOTOR:
	{
		PxD6Joint* d6 = static_cast<PxD6Joint*>(slot.joint);

		// Servo: a twist spring towards a fixed angle. Pushed once; setServo()
		// and activate() reset 'applied' to push it again.
		if (d.servo)
		{
			if (slot.applied != kServoApplied)
			{
				const float stiffness = std::max(0.0f, d.servoStiffness);
				const float limit     = d.torque > 0.0f ? d.torque : PX_MAX_F32;

				d6->setDrive(PxD6Drive::eTWIST, PxD6JointDrive(stiffness, stiffness * kServoDampingRatio, limit));
				d6->setDriveVelocity(PxVec3(0.0f), PxVec3(0.0f));
				d6->setDrivePosition(PxTransform(PxQuat(d.servoTarget * core::DEGTORAD, PxVec3(1.0f, 0.0f, 0.0f))));

				slot.applied = kServoApplied;
				wake(slot.a.actor);
				wake(slot.b.actor);
			}
			break;
		}

		if (hasKeys)
		{
			if (d.toggle)
			{
				if (fwdPressed)  slot.drive = (slot.drive ==  1) ? 0 :  1;
				if (backPressed) slot.drive = (slot.drive == -1) ? 0 : -1;
			}
			else
			{
				slot.drive = fwd ? 1 : (back ? -1 : 0);
			}
		}

		const float velocity = static_cast<float>(slot.drive) * d.speed * core::DEGTORAD;
		if (velocity != slot.applied)
		{
			// Idle, the drive holds velocity 0 with only the friction torque, so
			// a motor with no friction coasts.
			const float limit = slot.drive != 0 ? std::max(0.0f, d.torque) : std::max(0.0f, d.friction);

			d6->setDrive(PxD6Drive::eTWIST, PxD6JointDrive(0.0f, kMotorGain, limit));
			d6->setDriveVelocity(PxVec3(0.0f), PxVec3(velocity, 0.0f, 0.0f));

			slot.applied = velocity;
			wake(slot.a.actor);
			wake(slot.b.actor);
		}
		break;
	}

	case CT_WINCH:
	{
		// Forward reels IN. With no keys, a non-zero drive reels the same way
		// (set by a script or a logic signal).
		int dir = fwd ? -1 : (back ? 1 : 0);
		if (!hasKeys)
			dir = -slot.drive;

		if (dir != 0 && dt > 0.0f)
		{
			slot.curLength = core::clamp(slot.curLength + dir * d.speed * dt, kMinLength, 10000.0f);
			applyDistance(slot);
			wake(slot.a.actor);
			wake(slot.b.actor);
		}
		break;
	}

	case CT_HYDRAULIC:
	{
		if (fwdPressed)
			slot.drive = slot.drive ? 0 : 1;

		const float target = slot.drive ? d.length2 : d.length;
		if (slot.curLength != target && dt > 0.0f)
		{
			const float stepLen = std::max(0.0f, d.speed) * dt;
			const float delta   = target - slot.curLength;
			slot.curLength = (std::fabs(delta) <= stepLen) ? target
				: slot.curLength + (delta > 0.0f ? stepLen : -stepLen);

			applyDistance(slot);
			wake(slot.a.actor);
			wake(slot.b.actor);
		}
		break;
	}

	case CT_MUSCLE:
	{
		if (fwdPressed)
			slot.drive = slot.drive ? 0 : 1;

		if (slot.drive && dt > 0.0f)
		{
			slot.phase += dt / std::max(0.05f, d.speed);
			slot.phase -= std::floor(slot.phase);

			const float s = 0.5f - 0.5f * std::cos(slot.phase * core::PI * 2.0f);
			slot.curLength = d.length + (d.length2 - d.length) * s;

			applyDistance(slot);
			wake(slot.a.actor);
			wake(slot.b.actor);
		}
		break;
	}

	default:
		break;
	}
}

// --- Script / console controls ----------------------------------------------------

bool ConstraintManager::setEnabled(ConstraintHandle handle, bool enabled)
{
	Slot* slot = slotFor(handle);
	if (!slot)
		return false;

	if (!enabled)
	{
		deactivate(*slot);
		return true;
	}

	// The frames are the ones fixed at creation: the bodies snap back into that
	// relationship wherever they have wandered since (decided — Source does it).
	if (!endpointValid(slot->a) || !endpointValid(slot->b))
		return false;

	std::string error;
	if (!activate(*slot, &error))
	{
		spdlog::warn("ConstraintManager: could not enable {} #{}: {}",
			constraintTypeName(slot->desc.type), handle, error);
		return false;
	}
	return true;
}

bool ConstraintManager::isEnabled(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	// Not "has a joint": a decorative wire never has one.
	return slot && slot->enabled;
}

void ConstraintManager::setPersistent(ConstraintHandle handle, bool persistent)
{
	if (Slot* slot = slotFor(handle))
		slot->persistent = persistent;
}

bool ConstraintManager::isPersistent(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	return slot && slot->persistent;
}

void ConstraintManager::setMotor(ConstraintHandle handle, float degreesPerSecond, float torque)
{
	Slot* slot = slotFor(handle);
	if (!slot || slot->desc.type != CT_MOTOR)
		return;

	slot->desc.speed  = std::fabs(degreesPerSecond);
	slot->desc.torque = std::max(0.0f, torque);
	slot->desc.servo  = false;
	slot->drive       = degreesPerSecond > 0.0f ? 1 : (degreesPerSecond < 0.0f ? -1 : 0);
	slot->desc.keyFwd = slot->desc.keyBack = -1; // the script owns it now
	slot->applied     = kNotApplied;
	applyDrives(*slot, 0.0f);
}

void ConstraintManager::setServo(ConstraintHandle handle, float targetDegrees, float stiffness, float maxTorque)
{
	Slot* slot = slotFor(handle);
	if (!slot || slot->desc.type != CT_MOTOR)
		return;

	slot->desc.servo          = true;
	slot->desc.servoTarget    = targetDegrees;
	slot->desc.servoStiffness = std::max(0.0f, stiffness);
	slot->desc.torque         = std::max(0.0f, maxTorque);
	slot->desc.keyFwd = slot->desc.keyBack = -1; // the script owns it now
	slot->applied             = kNotApplied;
	applyDrives(*slot, 0.0f);
}

void ConstraintManager::setLength(ConstraintHandle handle, float length)
{
	Slot* slot = slotFor(handle);
	if (!slot || !constraintIsLengthType(slot->desc.type))
		return;

	slot->curLength   = std::max(kMinLength, length);
	slot->desc.length = slot->curLength;
	applyDistance(*slot);
	wake(slot->a.actor);
	wake(slot->b.actor);
}

void ConstraintManager::setDrive(ConstraintHandle handle, int direction)
{
	Slot* slot = slotFor(handle);
	if (!slot)
		return;

	slot->drive = direction > 0 ? 1 : (direction < 0 ? -1 : 0);
	if (slot->desc.type == CT_HYDRAULIC || slot->desc.type == CT_MUSCLE)
		slot->drive = direction != 0 ? 1 : 0;

	// A drive request is a velocity request: it ends a servo hold.
	if (slot->desc.type == CT_MOTOR)
		slot->desc.servo = false;

	slot->applied = kNotApplied;
	applyDrives(*slot, 0.0f);
}

void ConstraintManager::setLimits(ConstraintHandle handle, float lo, float hi)
{
	Slot* slot = slotFor(handle);
	if (!slot)
		return;

	ConstraintDesc& d = slot->desc;
	if (d.type == CT_BALLSOCKET)
	{
		d.coneY = lo;
		d.coneZ = hi;
	}
	else if (d.type == CT_AXIS || d.type == CT_MOTOR || d.type == CT_SLIDER)
	{
		d.limitLo = std::min(lo, hi);
		d.limitHi = std::max(lo, hi);
	}
	else
	{
		return;
	}
	d.limited = true;

	if (slot->joint && isD6Type(d.type))
	{
		applyLimits(static_cast<PxD6Joint*>(slot->joint), d);
		wake(slot->a.actor);
		wake(slot->b.actor);
	}
}

void ConstraintManager::clearLimits(ConstraintHandle handle)
{
	Slot* slot = slotFor(handle);
	if (!slot)
		return;

	slot->desc.limited = false;
	if (slot->joint && isD6Type(slot->desc.type))
	{
		applyLimits(static_cast<PxD6Joint*>(slot->joint), slot->desc);
		wake(slot->a.actor);
		wake(slot->b.actor);
	}
}

bool ConstraintManager::setDecorAnchors(ConstraintHandle handle, const core::vector3df& a,
                                        const core::vector3df& b, float length)
{
	Slot* slot = slotFor(handle);
	if (!slot || !constraintIsDecorative(slot->desc.type))
		return false;

	// A world end's frame IS a world point (see visualAnchor); an end on a body
	// holds a local offset into that body and must not be overwritten.
	if (!slot->a.actor)
	{
		slot->desc.frameA[0] = a.X;
		slot->desc.frameA[1] = a.Y;
		slot->desc.frameA[2] = a.Z;
	}

	if (!slot->b.actor)
	{
		slot->desc.frameB[0] = b.X;
		slot->desc.frameB[1] = b.Y;
		slot->desc.frameB[2] = b.Z;
	}

	slot->desc.length = length;
	slot->curLength   = std::max(kMinLength, length);
	return true;
}

void ConstraintManager::setBreakMult(ConstraintHandle handle, float mult)
{
	Slot* slot = slotFor(handle);
	if (!slot)
		return;

	slot->desc.breakMult = std::max(0.0f, mult);
	applyBreakForce(*slot);
}

// --- Readback ---------------------------------------------------------------------

float ConstraintManager::length(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	return slot && constraintIsLengthType(slot->desc.type) ? slot->curLength : 0.0f;
}

int ConstraintManager::drive(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	return slot ? slot->drive : 0;
}

float ConstraintManager::angle(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	if (!slot || !slot->joint || (slot->desc.type != CT_AXIS && slot->desc.type != CT_MOTOR))
		return 0.0f;

	return static_cast<const PxD6Joint*>(slot->joint)->getTwistAngle() * core::RADTODEG;
}

float ConstraintManager::slide(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	if (!slot || !slot->joint || slot->desc.type != CT_SLIDER)
		return 0.0f;

	return slot->joint->getRelativeTransform().p.x;
}

float ConstraintManager::load(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	if (!slot || !slot->joint)
		return 0.0f;

	PxVec3 linear, angular;
	slot->joint->getConstraint()->getForce(linear, angular);

	PxReal breakForce = PX_MAX_F32, breakTorque = PX_MAX_F32;
	slot->joint->getBreakForce(breakForce, breakTorque);

	if (breakForce < PX_MAX_F32 && breakForce > 0.0f)
		return core::clamp(linear.magnitude() / breakForce, 0.0f, 1.0f);

	return linear.magnitude();
}

entityid ConstraintManager::endA(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	return slot && slot->a.actor ? slot->a.id : _entity_null_value;
}

entityid ConstraintManager::endB(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	return slot && slot->b.actor ? slot->b.id : _entity_null_value;
}

entityid ConstraintManager::owner(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	return slot ? slot->owner : _entity_null_value;
}

const ConstraintDesc* ConstraintManager::desc(ConstraintHandle handle) const
{
	const Slot* slot = slotFor(handle);
	return slot ? &slot->desc : nullptr;
}

// --- Visuals ----------------------------------------------------------------------

bool ConstraintManager::visualAnchor(const Endpoint& e, const std::array<float, 7>& frame,
                                     core::vector3df& out) const
{
	const PxVec3 local(frame[0], frame[1], frame[2]);

	if (!e.actor)
	{
		out = toIrr(local); // a world end's frame is already in world space
		return true;
	}

	anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByID(e.id);
	if (!entity.isValid())
		return false;

	// Read the pose the prop is DRAWN at, not the actor's: TransformSystem syncs
	// the node from the transform before PhysicsSystem copies the new pose in,
	// so it trails the actor by a step, and a rope tied to the actor visibly
	// leads the prop it hangs from.
	//
	// The TRANSFORM's node, not MeshComponent::node: RenderSystem parents the
	// mesh node UNDER the transform node, so the mesh node's own position and
	// rotation are a local offset (zero) — reading them put every rope's prop
	// end at the world origin. Only a root-level transform node is read
	// relative; a parented one falls through to the actor pose below.
	if (entity.hasComponent<TransformComponent>())
	{
		scene::ISceneNode* node = entity.getComponent<TransformComponent>().node;
		scene::ISceneNode* root = RenderManager::Get() ? RenderManager::Get()->sceneManager()->getRootSceneNode() : nullptr;

		if (node && (!node->getParent() || node->getParent() == root))
		{
			const PxQuat q = Math::EulerToQuaternion(node->getRotation());
			out = toIrr(toPx(node->getPosition()) + q.rotate(local));
			return true;
		}
	}

	if (!endpointValid(e))
		return false;

	out = toIrr(e.actor->getGlobalPose().transform(local));
	return true;
}

void ConstraintManager::updateVisuals(float dtMs)
{
	const float dt = dtMs * 0.001f;

	for (Slot& slot : m_slots)
	{
		if (!slot.used || !slot.rope)
			continue;

		core::vector3df a, b;
		if (!visualAnchor(slot.a, slot.desc.frameA, a) || !visualAnchor(slot.b, slot.desc.frameB, b))
		{
			slot.rope->setVisible(false);
			continue;
		}

		const bool slack = slot.desc.type == CT_ROPE || slot.desc.type == CT_WINCH
			|| slot.desc.type == CT_DECOWIRE;
		const bool rod   = !slack || (slot.desc.type == CT_ROPE && slot.desc.rigid);

		slot.rope->update(a, b, std::max(kMinLength, slot.curLength), rod, dt);
	}
}

void ConstraintManager::drawDebug(const Slot& slot) const
{
	auto* rm = RenderManager::Get();
	if (!rm)
		return;

	const PxTransform poseA = slot.a.actor ? slot.a.actor->getGlobalPose() : PxTransform(PxIdentity);
	const PxTransform poseB = slot.b.actor ? slot.b.actor->getGlobalPose() : PxTransform(PxIdentity);
	const PxTransform worldA = poseA * frameToPx(slot.desc.frameA);
	const PxTransform worldB = poseB * frameToPx(slot.desc.frameB);

	// Load as a fraction of the break force: green relaxed, red about to go.
	// Grey while disabled.
	video::SColor color(255, 130, 130, 130);
	if (slot.joint)
	{
		float load = 0.0f;

		PxVec3 linear, angular;
		slot.joint->getConstraint()->getForce(linear, angular);

		PxReal breakForce = PX_MAX_F32, breakTorque = PX_MAX_F32;
		slot.joint->getBreakForce(breakForce, breakTorque);

		if (breakForce < PX_MAX_F32 && breakForce > 0.0f)
			load = core::clamp(linear.magnitude() / breakForce, 0.0f, 1.0f);

		color = video::SColor(255, static_cast<u32>(80 + 175 * load), static_cast<u32>(220 * (1.0f - load)), 60);
	}

	rm->renderLine3D(Line3D(core::line3df(toIrr(worldA.p), toIrr(worldB.p)), color));

	// Axis-carrying types: the frame's X through the anchor.
	const int t = slot.desc.type;
	if (t == CT_AXIS || t == CT_MOTOR || t == CT_SLIDER || t == CT_KEEPUPRIGHT)
	{
		const PxVec3 axis = worldA.q.rotate(PxVec3(1.0f, 0.0f, 0.0f)) * 0.4f;
		rm->renderLine3D(Line3D(core::line3df(toIrr(worldA.p - axis), toIrr(worldA.p + axis)),
		                        slot.joint ? video::SColor(255, 255, 220, 40) : color));
	}

	// A small cross at each anchor.
	for (const PxVec3& p : { worldA.p, worldB.p })
	{
		const float s = 0.05f;
		rm->renderLine3D(Line3D(core::line3df(toIrr(p - PxVec3(s, 0, 0)), toIrr(p + PxVec3(s, 0, 0))), color));
		rm->renderLine3D(Line3D(core::line3df(toIrr(p - PxVec3(0, s, 0)), toIrr(p + PxVec3(0, s, 0))), color));
		rm->renderLine3D(Line3D(core::line3df(toIrr(p - PxVec3(0, 0, s)), toIrr(p + PxVec3(0, 0, s))), color));
	}
}

void ConstraintManager::describe(std::vector<std::string>& lines) const
{
	for (size_t i = 0; i < m_slots.size(); ++i)
	{
		const Slot& slot = m_slots[i];
		if (!slot.used)
			continue;

		std::string line = "#" + std::to_string(handleOf(i)) + "  " + constraintTypeName(slot.desc.type)
			+ "  " + entityName(slot.a.actor ? slot.a.id : _entity_null_value)
			+ " <-> " + entityName(slot.b.actor ? slot.b.id : _entity_null_value);

		if (slot.owner < _entity_null_value)
			line += "  by " + entityName(slot.owner);
		if (!slot.persistent)
			line += "  [unsaved]";

		if (constraintIsLengthType(slot.desc.type))
			line += "  len " + std::to_string(slot.curLength);

		if (!slot.enabled)
		{
			line += "  [off]";
		}
		else if (slot.joint)
		{
			PxVec3 linear, angular;
			slot.joint->getConstraint()->getForce(linear, angular);
			line += "  force " + std::to_string(static_cast<int>(linear.magnitude()));

			PxReal bf = PX_MAX_F32, bt = PX_MAX_F32;
			slot.joint->getBreakForce(bf, bt);
			if (bf < PX_MAX_F32)
				line += "/" + std::to_string(static_cast<int>(bf));
		}

		lines.push_back(line);
	}
}

// --- Player-frozen registry -------------------------------------------------------

void ConstraintManager::setPlayerFrozen(entityid id, bool frozen)
{
	auto it = std::find(m_frozen.begin(), m_frozen.end(), id);

	if (frozen && it == m_frozen.end())
		m_frozen.push_back(id);
	else if (!frozen && it != m_frozen.end())
		m_frozen.erase(it);
}

bool ConstraintManager::isPlayerFrozen(entityid id) const
{
	return std::find(m_frozen.begin(), m_frozen.end(), id) != m_frozen.end();
}

// --- Persistence ------------------------------------------------------------------

void ConstraintManager::capture(ConstraintSave& out, const std::function<int(entityid)>& ordinalOf) const
{
	out = ConstraintSave();

	// Only game-mode saves capture, and by then every authored recipe has been
	// resolved: whatever is not in the list below broke or was removed.
	out.authoredResolved = true;

	for (const Slot& slot : m_slots)
	{
		if (!slot.used || !slot.persistent || !endpointValid(slot.a) || !endpointValid(slot.b))
			continue;

		SavedConstraint saved;
		saved.desc         = slot.desc;
		saved.ordinalA     = slot.a.actor ? ordinalOf(slot.a.id) : -1;
		saved.ordinalB     = slot.b.actor ? ordinalOf(slot.b.id) : -1;
		saved.curLength    = slot.curLength;
		saved.drive        = slot.drive;
		saved.phase        = slot.phase;
		saved.ordinalOwner = slot.owner < _entity_null_value ? ordinalOf(slot.owner) : -1;
		saved.enabled      = slot.enabled;

		// An end on an entity that is not being written cannot be reattached.
		if ((slot.a.actor && saved.ordinalA < 0) || (slot.b.actor && saved.ordinalB < 0))
			continue;

		out.constraints.push_back(saved);
	}

	for (entityid id : m_frozen)
	{
		const int ordinal = ordinalOf(id);
		if (ordinal >= 0)
			out.frozen.push_back(ordinal);
	}
}

void ConstraintManager::stage(const ConstraintSave& save, const std::vector<entityid>& importOrder)
{
	if (save.version > ConstraintSave::kVersion)
	{
		spdlog::warn("ConstraintManager: constraints.sav is version {} (this build reads {}) — ignored",
			save.version, ConstraintSave::kVersion);
		return;
	}

	m_staged      = save;
	m_stagedOrder = importOrder;
	m_hasStaged   = true;
}

bool ConstraintManager::consumeAuthoredResolved()
{
	const bool resolved = m_authoredResolved;
	m_authoredResolved = false;
	return resolved;
}

void ConstraintManager::resolveStaged()
{
	if (!m_hasStaged || !PhysicsManager::Get() || !PhysicsManager::Get()->scene())
		return;

	m_hasStaged        = false;
	m_authoredResolved = m_staged.authoredResolved;

	auto idOf = [this](int ordinal, entityid& out) -> bool
	{
		if (ordinal < 0)
		{
			out = _entity_null_value;
			return true;
		}
		if (ordinal >= static_cast<int>(m_stagedOrder.size()) || m_stagedOrder[ordinal] >= _entity_null_value)
			return false;

		out = m_stagedOrder[ordinal];
		return true;
	};

	int restored = 0, skipped = 0;

	for (const SavedConstraint& saved : m_staged.constraints)
	{
		entityid idA, idB;
		Endpoint ea, eb;

		if (saved.desc.type < 0 || saved.desc.type >= CT_COUNT
			|| !idOf(saved.ordinalA, idA) || !idOf(saved.ordinalB, idB))
		{
			++skipped;
			continue;
		}

		// A decorative wire has no joint, so neither end has to be a body (and
		// an end that no longer is one just becomes a world end again).
		if (constraintIsDecorative(saved.desc.type))
		{
			if (!resolve(idA, ea, nullptr)) ea = Endpoint();
			if (!resolve(idB, eb, nullptr)) eb = Endpoint();
		}
		else if (!resolve(idA, ea, nullptr) || !resolve(idB, eb, nullptr)
			|| (!ea.actor && !eb.actor))
		{
			++skipped;
			continue;
		}

		CreateOptions options;
		options.enabled    = saved.enabled;
		options.drive      = saved.drive;
		options.persistent = true; // it was saved, so it was persistent
		if (!idOf(saved.ordinalOwner, options.owner))
			options.owner = _entity_null_value;

		if (install(saved.desc, ea, eb, saved.curLength, saved.phase, options, nullptr) != kNoConstraint)
			++restored;
		else
			++skipped;
	}

	for (int ordinal : m_staged.frozen)
	{
		entityid id;
		if (idOf(ordinal, id) && id < _entity_null_value)
			setPlayerFrozen(id, true);
	}

	spdlog::info("ConstraintManager: restored {} constraint(s), {} skipped, {} frozen prop(s)",
		restored, skipped, m_staged.frozen.size());

	m_staged = ConstraintSave();
	m_stagedOrder.clear();
}
