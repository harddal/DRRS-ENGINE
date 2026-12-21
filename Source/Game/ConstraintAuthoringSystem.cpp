#include "ConstraintAuthoringSystem.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

#include "Engine/Engine.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Game/LogicLinks.h"
#include "Utility/Utility.h"

#undef min
#undef max

using namespace irr;
using namespace physx;

namespace
{
	// A named body that is not there yet (a late spawner) is waited for this
	// many game ticks before the constraint gives up.
	constexpr int kMaxRetries = 30;

	PxVec3 toPx(const core::vector3df& v) { return PxVec3(v.X, v.Y, v.Z); }
	core::vector3df toIrr(const PxVec3& v) { return core::vector3df(v.x, v.y, v.z); }

	std::string nameOf(anax::Entity& entity)
	{
		return entity.hasComponent<DescriptorComponent>() ? entity.getComponent<DescriptorComponent>().name : std::string("?");
	}

	entityid idOf(anax::Entity& entity)
	{
		return entity.hasComponent<DescriptorComponent>() ? entity.getComponent<DescriptorComponent>().id : _entity_null_value;
	}

	// --- Gizmo drawing ------------------------------------------------------------

	const video::SColor kColLink   (255, 255, 150,  40); // marker -> body
	const video::SColor kColGizmo  (255, 255, 210,  60); // axle, rail, cone
	const video::SColor kColLimit  (255,  90, 220, 255); // limit arcs, stops
	const video::SColor kColRope   (255, 220, 190, 140);
	const video::SColor kColExtend (255, 120, 255, 140); // hydraulic extended length
	const video::SColor kColError  (255, 255,  50,  50);
	const video::SColor kColOff    (255, 150, 150, 150); // starts disabled

	void line(const core::vector3df& a, const core::vector3df& b, const video::SColor& c)
	{
		RenderManager::Get()->renderLine3DOverlay(Line3D(core::line3df(a, b), c));
	}

	void dashed(const core::vector3df& a, const core::vector3df& b, const video::SColor& c)
	{
		const int segments = 12;
		for (int i = 0; i < segments; i += 2)
		{
			const float t0 = static_cast<float>(i) / segments;
			const float t1 = static_cast<float>(i + 1) / segments;
			line(a + (b - a) * t0, a + (b - a) * t1, c);
		}
	}

	void cross(const core::vector3df& p, float s, const video::SColor& c)
	{
		line(p - core::vector3df(s, 0, 0), p + core::vector3df(s, 0, 0), c);
		line(p - core::vector3df(0, s, 0), p + core::vector3df(0, s, 0), c);
		line(p - core::vector3df(0, 0, s), p + core::vector3df(0, 0, s), c);
	}

	void arrow(const core::vector3df& from, const core::vector3df& to, const video::SColor& c)
	{
		line(from, to, c);

		core::vector3df dir = to - from;
		const float len = dir.getLength();
		if (len < 1e-4f)
			return;
		dir /= len;

		core::vector3df side = dir.crossProduct(core::vector3df(0, 1, 0));
		if (side.getLengthSQ() < 1e-4f)
			side = dir.crossProduct(core::vector3df(1, 0, 0));
		side.normalize();

		const float head = std::min(0.12f, len * 0.3f);
		line(to, to - dir * head + side * head * 0.5f, c);
		line(to, to - dir * head - side * head * 0.5f, c);
	}

	// An arc about 'axis' through 'ref' (both unit, perpendicular), from angle
	// lo to hi in degrees.
	void arc(const core::vector3df& centre, const PxVec3& axis, const PxVec3& ref, float radius,
	         float loDeg, float hiDeg, const video::SColor& c, bool ticks)
	{
		const int segments = std::max(4, std::min(48, static_cast<int>(std::fabs(hiDeg - loDeg) / 7.5f)));
		core::vector3df prev;
		for (int i = 0; i <= segments; ++i)
		{
			const float a = (loDeg + (hiDeg - loDeg) * static_cast<float>(i) / segments) * core::DEGTORAD;
			const core::vector3df p = centre + toIrr(PxQuat(a, axis).rotate(ref) * radius);
			if (i > 0)
				line(prev, p, c);
			prev = p;
		}

		if (ticks)
		{
			for (float a : { loDeg, hiDeg })
				line(centre, centre + toIrr(PxQuat(a * core::DEGTORAD, axis).rotate(ref) * radius * 1.2f), c);
		}
	}

	// A rope hanging between two points: a parabola whose length is roughly
	// 'length' (shallow-sag approximation, c + 8d^2 / 3c). The in-game verlet
	// does the real thing; this only has to read as "slack".
	void sagCurve(const core::vector3df& a, const core::vector3df& b, float length, const video::SColor& c)
	{
		const float chord = a.getDistanceFrom(b);
		float sag = 0.0f;
		if (chord > 1e-3f && length > chord)
			sag = std::min(std::sqrt(3.0f * chord * (length - chord) / 8.0f), length * 0.5f);

		const int segments = 16; // capped: plan section 10
		core::vector3df prev = a;
		for (int i = 1; i <= segments; ++i)
		{
			const float t = static_cast<float>(i) / segments;
			const core::vector3df p = a + (b - a) * t - core::vector3df(0.0f, 4.0f * sag * t * (1.0f - t), 0.0f);
			line(prev, p, c);
			prev = p;
		}
	}

	void zigzag(const core::vector3df& a, const core::vector3df& b, const video::SColor& c)
	{
		core::vector3df dir = b - a;
		const float len = dir.getLength();
		if (len < 1e-3f)
			return;
		dir /= len;

		core::vector3df side = dir.crossProduct(core::vector3df(0, 1, 0));
		if (side.getLengthSQ() < 1e-4f)
			side = dir.crossProduct(core::vector3df(1, 0, 0));
		side.normalize();

		const int   zigs  = 10;
		const float width = std::min(0.08f, len * 0.1f);
		core::vector3df prev = a;
		for (int i = 1; i <= zigs; ++i)
		{
			const float t = static_cast<float>(i) / zigs;
			core::vector3df p = a + dir * (len * t);
			if (i < zigs)
				p += side * ((i & 1) ? width : -width);
			line(prev, p, c);
			prev = p;
		}
	}
}

// --- Shared helpers -------------------------------------------------------------------

bool ConstraintAuthoringSystem::entityPose(anax::Entity& entity, PxTransform& pose, core::vector3df& scale)
{
	if (!entity.isValid() || !entity.hasComponent<TransformComponent>())
		return false;

	auto& tc = entity.getComponent<TransformComponent>();
	pose  = PxTransform(toPx(tc.getPosition()), Math::EulerToQuaternion(tc.getRotation()));
	scale = tc.getScale();
	return true;
}

PxTransform ConstraintAuthoringSystem::markerFrame(anax::Entity& marker)
{
	PxTransform     pose(PxIdentity);
	core::vector3df scale;
	entityPose(marker, pose, scale);
	return pose;
}

void ConstraintAuthoringSystem::setMarkerFrame(anax::Entity& marker, const PxTransform& frame)
{
	if (!marker.isValid() || !marker.hasComponent<TransformComponent>())
		return;

	auto& tc = marker.getComponent<TransformComponent>();
	const core::vector3df euler = Math::QuaternionToEuler(frame.q);

	tc.setPosition(toIrr(frame.p));
	tc.setRotation(euler);

#ifndef NDEBUG
	// The two conversions must be exact inverses, or a hinge authored at 45
	// degrees of yaw would resolve somewhere else.
	const PxQuat back = Math::EulerToQuaternion(euler);
	const float  dot  = std::fabs(back.dot(frame.q.getNormalized()));
	if (dot < 0.9999f)
		spdlog::warn("ConstraintAuthoringSystem: Euler round trip is off (dot {})", dot);
#endif
}

anax::Entity* ConstraintAuthoringSystem::findNamed(const std::string& name, size_t* count)
{
	if (count)
		*count = 0;
	if (name.empty())
		return nullptr;

	auto matches = WorldManager::Get()->managerSystem()->getEntitiesByName(name);
	if (count)
		*count = matches.size();
	return matches.empty() ? nullptr : matches.front();
}

bool ConstraintAuthoringSystem::isPhysicsBody(anax::Entity& entity)
{
	return entity.isValid() && entity.hasComponent<PhysicsComponent>();
}

bool ConstraintAuthoringSystem::anchorToWorld(const std::string& bodyName, const std::array<float, 3>& anchor,
                                              core::vector3df& out)
{
	const core::vector3df local(anchor[0], anchor[1], anchor[2]);

	if (bodyName.empty())
	{
		out = local; // a world end stores a world point
		return true;
	}

	anax::Entity* body = findNamed(bodyName);
	PxTransform     pose(PxIdentity);
	core::vector3df scale;
	if (!body || !entityPose(*body, pose, scale))
		return false;

	// Scaled-local: the anchor follows a resize (decided, plan 2.2). PhysX
	// poses carry no scale, so it is applied here and nowhere else.
	out = toIrr(pose.transform(PxVec3(local.X * scale.X, local.Y * scale.Y, local.Z * scale.Z)));
	return true;
}

std::array<float, 3> ConstraintAuthoringSystem::worldToAnchor(anax::Entity* body, const core::vector3df& world)
{
	PxTransform     pose(PxIdentity);
	core::vector3df scale;
	if (!body || !entityPose(*body, pose, scale))
	{
		std::array<float, 3> w = { { world.X, world.Y, world.Z } };
		return w;
	}

	const PxVec3 p = pose.transformInv(toPx(world));
	auto safeDiv = [](float v, float s) { return std::fabs(s) > 1e-6f ? v / s : v; };

	std::array<float, 3> a = { { safeDiv(p.x, scale.X), safeDiv(p.y, scale.Y), safeDiv(p.z, scale.Z) } };
	return a;
}

// --- anax -----------------------------------------------------------------------------

void ConstraintAuthoringSystem::onEntityAdded(anax::Entity& entity)
{
	// A pasted or spawned entity must never inherit live state; none is
	// serialised, but a component added by hand in the editor starts clean too.
	auto& cc = entity.getComponent<ConstraintComponent>();
	cc.handle  = 0;
	cc.state   = CS_PENDING;
	cc.retries = 0;

	// A pasted wire must build its own preview rather than believe the one the
	// entity it was copied from had.
	cc.previewWidth = -1.0f;
	cc.previewStyle = -1;
}

void ConstraintAuthoringSystem::onEntityRemoved(anax::Entity& entity)
{
	// Killing a phys_constraint frees its bodies, as in Source. During
	// clearScene ConstraintManager::clear() has already run, so the handle is
	// stale and this is a no-op. Pushes a REMOVED event — never OnBreak.
	if (!entity.hasComponent<ConstraintComponent>())
		return;

	auto& cc = entity.getComponent<ConstraintComponent>();
	if (cc.handle && ConstraintManager::get().owner(cc.handle) == idOf(entity))
		ConstraintManager::get().remove(cc.handle);

	cc.handle = 0;
	cc.state  = CS_GONE;
}

// --- Resolve --------------------------------------------------------------------------

void ConstraintAuthoringSystem::resolvePending()
{
	if (!Engine::Get()->isGameMode() || !PhysicsManager::Get() || !PhysicsManager::Get()->scene())
		return;

	// True only on the first pass after a game save written by this build was
	// restored: that save already holds every authored constraint still alive.
	const bool fromSave = ConstraintManager::get().consumeAuthoredResolved();

	int bound = 0, gone = 0;

	for (auto entity : getEntities())
	{
		auto& cc = entity.getComponent<ConstraintComponent>();
		if (cc.state != CS_PENDING)
			continue;

		if (fromSave)
		{
			// Never rebuilt from the recipe: one that broke before the save
			// must stay broken.
			const ConstraintHandle h = ConstraintManager::get().findByOwner(idOf(entity));
			if (h != kNoConstraint)
			{
				cc.handle = h;
				cc.state  = ConstraintManager::get().isEnabled(h) ? CS_LIVE : CS_DISABLED;
				++bound;
			}
			else
			{
				cc.state = CS_GONE;
				++gone;
			}
			continue;
		}

		if (!build(entity, cc))
		{
			if (cc.retries == 1)
				spdlog::info("Constraint '{}': waiting for its bodies to spawn", nameOf(entity));
			continue;
		}
	}

	if (fromSave)
		spdlog::info("ConstraintAuthoringSystem: {} authored constraint(s) bound to the save, {} gone before it",
			bound, gone);
}

// --- Decorative wires (edit mode) -----------------------------------------------------
//
// A CT_DECOWIRE has no joint, so there is nothing for the editor to be careful
// about: it can be built, moved and dropped at will. That is what lets a wire
// be strung between two points and SEEN while it is being strung, instead of
// only once play starts.
//
// Anchors are pushed into the live visual every frame rather than rebuilt, so
// dragging either end (or the prop it hangs from) costs a few float writes. Only
// a change of look — width or style — makes a new tube.
void ConstraintAuthoringSystem::resolveDecorative()
{
	if (Engine::Get()->isGameMode())
		return;

	ConstraintManager& cm = ConstraintManager::get();

	for (auto entity : getEntities())
	{
		auto& cc = entity.getComponent<ConstraintComponent>();
		const entityid self = idOf(entity);

		// Is cc.handle a slot THIS pass made? Checked in full every frame, and
		// never assumed: a handle may be stale, may belong to a real constraint
		// that resolvePending() owns, or may be a live joint from a game run
		// that is still being torn down (GameManager::destroy() clears game mode
		// before Engine::clearScene() drops the scene). A preview must only ever
		// remove its own decorations.
		const bool ours = cc.handle != 0 && cm.isValid(cc.handle)
			&& cm.owner(cc.handle) == self && constraintIsDecorative(cm.type(cc.handle));

		auto drop = [&]()
		{
			if (ours)
			{
				cm.remove(cc.handle);
				cc.handle = 0;
				cc.state  = CS_PENDING;
			}
			cc.previewWidth = -1.0f;
			cc.previewStyle = -1;
		};

		core::vector3df pa, pb;

		const bool wanted = constraintIsDecorative(cc.params.type)
			&& cc.params.width > 0.0f
			&& anchorToWorld(cc.attachA, cc.anchorA, pa)
			&& anchorToWorld(cc.attachB, cc.anchorB, pb);

		if (!wanted)
		{
			// Covers a type changed away from Wire, a width taken to 0 and an
			// attach whose entity went: the preview goes with it.
			drop();
			continue;
		}

		// A new tube only when the look changed (or there is none yet).
		if (!ours || cc.previewWidth != cc.params.width || cc.previewStyle != cc.params.style)
		{
			drop();

			// The same end rule as build(), without its retries: a named
			// physics body with a live actor is a real end (the wire follows
			// it), anything else is a world point. anchorToWorld() above has
			// already placed both anchors either way.
			entityid endIds[2] = { _entity_null_value, _entity_null_value };
			for (int i = 0; i < 2; ++i)
			{
				const std::string& n = i ? cc.attachB : cc.attachA;
				if (n.empty())
					continue;

				anax::Entity* body = findNamed(n);
				if (body && isPhysicsBody(*body) && body->getComponent<PhysicsComponent>().actor)
					endIds[i] = idOf(*body);
			}

			ConstraintAttach a, b;
			a.id = endIds[0]; a.point = pa;
			b.id = endIds[1]; b.point = pb;

			const ConstraintFrames frames = deriveFromClicks(cc.params, a, b, toPx(pa));

			ConstraintManager::CreateOptions options;
			options.owner      = self;
			options.enabled    = true;
			options.persistent = false; // edit mode writes no constraints.sav anyway

			cc.handle = cm.createWorld(frames.desc, a.id, b.id, frames.worldA, frames.worldB,
				options, nullptr);

			if (cc.handle == kNoConstraint)
			{
				cc.state = CS_GONE;
				continue;
			}

			cc.state        = CS_LIVE;
			cc.previewWidth = cc.params.width;
			cc.previewStyle = cc.params.style;
		}

		// Every frame: follow the anchors and the sag.
		cm.setDecorAnchors(cc.handle, pa, pb,
			std::max(kConstraintMinLength, pa.getDistanceFrom(pb) + cc.params.length));
	}
}

bool ConstraintAuthoringSystem::build(anax::Entity& entity, ConstraintComponent& cc)
{
	const std::string name = nameOf(entity);
	const int type = cc.params.type;

	auto fail = [&](const std::string& why)
	{
		spdlog::warn("Constraint '{}' ({}): {} - not created", name, constraintTypeName(type), why);
		cc.state  = CS_GONE;
		cc.handle = 0;
		return true;
	};

	if (type < 0 || type >= CT_COUNT)
		return fail("unknown type " + std::to_string(type));

	// --- Ends. Empty = the world. A named entity with no PhysicsComponent is
	// the world too (a brush entity, a static mesh); its transform still places
	// a two-point anchor.
	struct End { entityid id = _entity_null_value; anax::Entity* entity = nullptr; };
	End ends[2];
	const std::string* names[2] = { &cc.attachA, &cc.attachB };

	for (int i = 0; i < 2; ++i)
	{
		if (i == 1 && type == CT_KEEPUPRIGHT)
			break;

		const std::string& n = *names[i];
		if (n.empty())
			continue;

		size_t count = 0;
		anax::Entity* body = findNamed(n, &count);
		if (!body)
		{
			if (++cc.retries <= kMaxRetries)
				return false;
			return fail("no entity named '" + n + "'");
		}

		if (count > 1 && cc.retries == 0)
			spdlog::warn("Constraint '{}': {} entities are named '{}' - using the first", name, count, n);

		ends[i].entity = body;

		if (isPhysicsBody(*body))
		{
			// The actor arrives in PhysicsSystem::onEntityAdded; a body spawned
			// this tick may not have it yet.
			if (!body->getComponent<PhysicsComponent>().actor)
			{
				if (++cc.retries <= kMaxRetries)
					return false;
				return fail("'" + n + "' never got a physics body");
			}
			ends[i].id = idOf(*body);
		}
	}

	if (cc.retries > 0)
		spdlog::info("Constraint '{}': resolved after {} retr{} - bodies may have moved since the level started",
			name, cc.retries, cc.retries == 1 ? "y" : "ies");

	// --- World frames.
	const PxTransform marker = markerFrame(entity);

	ConstraintDesc  desc = cc.params;
	PxTransform     worldA(PxIdentity), worldB(PxIdentity);
	int             drive = cc.initialDrive;

	if (type == CT_KEEPUPRIGHT)
	{
		PxTransform     pose(PxIdentity);
		core::vector3df scale;
		if (!ends[0].entity || !entityPose(*ends[0].entity, pose, scale))
			return fail("Keep Upright needs a body in Attach A");

		ConstraintAttach a;
		a.id    = ends[0].id;
		a.point = toIrr(pose.p);
		const ConstraintFrames frames = deriveFromClicks(cc.params, a, a, pose.p);
		desc   = frames.desc;
		worldA = frames.worldA;
		worldB = frames.worldB;
	}
	else if (constraintIsLengthType(type))
	{
		core::vector3df pa, pb;
		if (!anchorToWorld(cc.attachA, cc.anchorA, pa) || !anchorToWorld(cc.attachB, cc.anchorB, pb))
			return fail("an anchor's body could not be found");

		ConstraintAttach a, b;
		a.id = ends[0].id; a.point = pa;
		b.id = ends[1].id; b.point = pb;

		// The same length rules as the tool gun: slack on top of the span.
		const ConstraintFrames frames = deriveFromClicks(cc.params, a, b, toPx(pa));
		desc   = frames.desc;
		worldA = frames.worldA;
		worldB = frames.worldB;
	}
	else
	{
		// Pivot types: the marker IS the joint frame. Both frames coincide, so
		// the relationship the bodies have right now is the one held.
		worldA = worldB = marker;
	}

	ConstraintManager::CreateOptions options;
	options.owner      = idOf(entity);
	options.enabled    = cc.startEnabled;
	options.drive      = drive;
	options.persistent = true;

	std::string error;
	const ConstraintHandle h = ConstraintManager::get().createWorld(desc, ends[0].id, ends[1].id,
		worldA, worldB, options, &error);

	if (h == kNoConstraint)
		return fail(error);

	cc.handle = h;
	cc.state  = cc.startEnabled ? CS_LIVE : CS_DISABLED;
	return true;
}

// --- Events ---------------------------------------------------------------------------

void ConstraintAuthoringSystem::update()
{
	if (!Engine::Get()->isGameMode())
		return;

	std::vector<ConstraintManager::Event> events;
	ConstraintManager::get().drainEvents(events);

	auto* ms = WorldManager::Get()->managerSystem();

	for (const auto& e : events)
	{
		if (e.owner >= _entity_null_value)
			continue; // tool gun or script

		anax::Entity& owner = ms->getEntityByID(e.owner);
		if (!owner.isValid() || !owner.hasComponent<ConstraintComponent>())
			continue;

		auto& cc = owner.getComponent<ConstraintComponent>();
		if (cc.handle != e.handle)
			continue;

		cc.handle = 0;
		cc.state  = CS_GONE;

		// OnBreak only for a real break — a removal (owner killed, body killed,
		// script cleanup) must not set off alarms.
		if (e.reason == CE_BROKEN && !cc.receiver.empty())
			WorldManager::Get()->gameplaySystem()->fireReceivers(e.owner, cc.receiver);
	}

	// Keep LIVE / DISABLED in step with whatever scripts did this tick.
	for (auto entity : getEntities())
	{
		auto& cc = entity.getComponent<ConstraintComponent>();
		if (cc.state != CS_LIVE && cc.state != CS_DISABLED)
			continue;

		if (!ConstraintManager::get().isValid(cc.handle))
		{
			cc.handle = 0;
			cc.state  = CS_GONE;
			continue;
		}

		cc.state = ConstraintManager::get().isEnabled(cc.handle) ? CS_LIVE : CS_DISABLED;
	}
}

void ConstraintAuthoringSystem::onSignal(anax::Entity& entity)
{
	if (!entity.hasComponent<ConstraintComponent>())
		return;

	auto& cc = entity.getComponent<ConstraintComponent>();
	ConstraintManager& cm = ConstraintManager::get();
	const ConstraintHandle h = cc.handle;

	if (!cm.isValid(h))
	{
		spdlog::debug("Constraint '{}': signal ignored (state {})", nameOf(entity), cc.state);
		return;
	}

	const int type  = cm.type(h);
	const int drive = cm.drive(h);
	const int dir   = cc.initialDrive != 0 ? cc.initialDrive : 1;

	switch (cc.signalAction)
	{
	case CSA_TOGGLE_ENABLED: cm.setEnabled(h, !cm.isEnabled(h)); break;
	case CSA_ENABLE:         cm.setEnabled(h, true);             break;
	case CSA_DISABLE:        cm.setEnabled(h, false);            break;
	case CSA_BREAK:          cm.breakNow(h);                     break; // OnBreak fires from update()

	case CSA_TOGGLE_DRIVE:
		if (type == CT_HYDRAULIC || type == CT_MUSCLE)
			cm.setDrive(h, drive ? 0 : 1);
		else
			cm.setDrive(h, drive ? 0 : dir);
		break;

	case CSA_REVERSE:
		if (type == CT_HYDRAULIC)
			cm.setDrive(h, drive ? 0 : 1); // flips the target: extended <-> retracted
		else
			cm.setDrive(h, drive ? -drive : -dir);
		break;

	case CSA_FORWARD: cm.setDrive(h,  1); break;
	case CSA_BACK:    cm.setDrive(h, -1); break;
	case CSA_STOP:    cm.setDrive(h,  0); break;

	default:
		break;
	}

	if (cm.isValid(h))
		cc.state = cm.isEnabled(h) ? CS_LIVE : CS_DISABLED;
}

// --- Validation -----------------------------------------------------------------------

void ConstraintAuthoringSystem::validateOne(anax::Entity& entity, std::vector<Issue>& out)
{
	if (!entity.hasComponent<ConstraintComponent>())
		return;

	const auto& cc   = entity.getComponent<ConstraintComponent>();
	const entityid id = idOf(entity);
	const int type   = cc.params.type;

	auto issue = [&](bool error, const std::string& text)
	{
		Issue i;
		i.id    = id;
		i.error = error;
		i.text  = text;
		out.push_back(i);
	};

	if (type < 0 || type >= CT_COUNT)
	{
		issue(true, "unknown constraint type");
		return;
	}

	// A decoration holds nothing up: every rule below about bodies, mass and
	// collision is about a joint it does not have. Only its anchors matter.
	const bool deco = constraintIsDecorative(type);

	const bool oneBody = type == CT_KEEPUPRIGHT;
	const std::string* names[2] = { &cc.attachA, &cc.attachB };
	anax::Entity* bodies[2] = { nullptr, nullptr };
	bool physics[2] = { false, false };

	for (int i = 0; i < (oneBody ? 1 : 2); ++i)
	{
		const std::string& n = *names[i];
		if (n.empty())
			continue;

		size_t count = 0;
		bodies[i] = findNamed(n, &count);
		if (!bodies[i])
		{
			issue(true, std::string("Attach ") + (i ? "B" : "A") + ": nothing is named '" + n + "'");
			continue;
		}
		if (count > 1)
			issue(false, std::string("Attach ") + (i ? "B" : "A") + ": " + std::to_string(count)
				+ " entities are named '" + n + "' (the first is used)");

		physics[i] = isPhysicsBody(*bodies[i]);
		if (!physics[i] && !deco)
			issue(false, std::string("Attach ") + (i ? "B" : "A") + ": '" + n
				+ "' has no Physics component - it will be treated as the world");
	}

	if (deco)
	{
		core::vector3df pa, pb;
		if (!anchorToWorld(cc.attachA, cc.anchorA, pa) || !anchorToWorld(cc.attachB, cc.anchorB, pb))
			return; // a missing name is already an error above

		if (cc.params.width <= 0.0f)
			issue(false, "Width is 0 - the wire is not drawn");
		if (pa.getDistanceFrom(pb) < kConstraintMinLength)
			issue(false, "both anchors are in the same place - nothing to draw");
		return;
	}

	if (oneBody)
	{
		if (!physics[0])
			issue(true, "Keep Upright needs a physics body in Attach A");
		return;
	}

	if (!physics[0] && !physics[1])
	{
		// A missing name is already an error above; this is the "both world" case.
		if ((cc.attachA.empty() || bodies[0]) && (cc.attachB.empty() || bodies[1]))
			issue(true, "both ends are the world");
		return;
	}

	if (bodies[0] && bodies[0] == bodies[1])
	{
		issue(true, "A and B are the same entity");
		return;
	}

	// Kinematic / static ends: nothing for the joint to move.
	auto movable = [](anax::Entity* e) -> bool
	{
		if (!e || !e->hasComponent<PhysicsComponent>())
			return false;
		const auto& pc = e->getComponent<PhysicsComponent>();
		return !pc.kinematic && pc.type != PCT_CONVEX && pc.type != PCT_TRIANGLE;
	};
	if (!movable(bodies[0]) && !movable(bodies[1]))
		issue(false, "both ends are kinematic or static - the constraint has no effect");

	// Mass ratio, from the edit-mode actors when they exist.
	if (ConstraintManager::maxMassRatio > 0.0f && movable(bodies[0]) && movable(bodies[1]))
	{
		auto massOf = [](anax::Entity* e) -> float
		{
			PxRigidActor* actor = reinterpret_cast<PxRigidActor*>(e->getComponent<PhysicsComponent>().actor);
			PxRigidDynamic* body = actor ? actor->is<PxRigidDynamic>() : nullptr;
			return body ? body->getMass() : 0.0f;
		};
		const float ma = massOf(bodies[0]);
		const float mb = massOf(bodies[1]);
		if (ma > 0.0f && mb > 0.0f && std::max(ma, mb) > std::min(ma, mb) * ConstraintManager::maxMassRatio)
			issue(false, "mass ratio " + std::to_string(static_cast<int>(std::max(ma, mb) / std::min(ma, mb)))
				+ ":1 is above constraint_mass_ratio - the joint may feel soft");
	}

	// Colliding bodies that start overlapping explode apart on the first step.
	if (cc.params.collide && bodies[0] && bodies[1]
		&& bodies[0]->hasComponent<MeshComponent>() && bodies[1]->hasComponent<MeshComponent>())
	{
		auto* na = bodies[0]->getComponent<MeshComponent>().node;
		auto* nb = bodies[1]->getComponent<MeshComponent>().node;
		if (na && nb && na->getTransformedBoundingBox().intersectsWithBox(nb->getTransformedBoundingBox()))
			issue(false, "'Collide with each other' is on and the bodies overlap - they will be pushed apart on start");
	}

	// A rope whose negative slack is longer than the span starts stretched.
	if ((type == CT_ROPE || type == CT_WINCH) && cc.params.length < 0.0f)
	{
		core::vector3df pa, pb;
		if (anchorToWorld(cc.attachA, cc.anchorA, pa) && anchorToWorld(cc.attachB, cc.anchorB, pb)
			&& -cc.params.length > pa.getDistanceFrom(pb))
			issue(false, "the rope's negative slack is longer than the span - it starts stretched");
	}
}

void ConstraintAuthoringSystem::validate(std::vector<Issue>& out)
{
	for (auto entity : getEntities())
		validateOne(entity, out);
}

void ConstraintAuthoringSystem::constraintsNaming(const std::string& bodyName, std::vector<entityid>& out)
{
	if (bodyName.empty())
		return;

	for (auto entity : getEntities())
	{
		const auto& cc = entity.getComponent<ConstraintComponent>();
		if (cc.attachA == bodyName || (cc.params.type != CT_KEEPUPRIGHT && cc.attachB == bodyName))
			out.push_back(idOf(entity));
	}
}

// --- Gizmos ---------------------------------------------------------------------------

void ConstraintAuthoringSystem::drawEditorGizmos(const std::vector<entityid>& selected, bool showAll)
{
	if (Engine::Get()->isGameMode() || !RenderManager::Get())
		return;

	// Names of selected entities, so a selected crate shows every rope on it.
	std::unordered_set<std::string> selectedNames;
	auto* ms = WorldManager::Get()->managerSystem();
	for (entityid id : selected)
	{
		anax::Entity& e = ms->getEntityByID(id);
		if (e.isValid() && e.hasComponent<DescriptorComponent>())
			selectedNames.insert(e.getComponent<DescriptorComponent>().name);
	}

	for (auto entity : getEntities())
	{
		const auto& cc = entity.getComponent<ConstraintComponent>();
		const bool isSelected = std::find(selected.begin(), selected.end(), idOf(entity)) != selected.end();
		const bool onSelected = (!cc.attachA.empty() && selectedNames.count(cc.attachA))
			|| (!cc.attachB.empty() && selectedNames.count(cc.attachB));

		if (showAll || isSelected || onSelected)
			drawGizmo(entity, isSelected);
	}
}

void ConstraintAuthoringSystem::drawGizmo(anax::Entity& entity, bool emphasised)
{
	const auto& cc  = entity.getComponent<ConstraintComponent>();
	const int  type = cc.params.type;

	std::vector<Issue> issues;
	validateOne(entity, issues);
	bool hasError = false;
	for (const auto& i : issues)
		hasError |= i.error;

	const PxTransform     frame = markerFrame(entity);
	const core::vector3df m     = toIrr(frame.p);
	const PxVec3          axis  = frame.q.rotate(PxVec3(1.0f, 0.0f, 0.0f));
	const PxVec3          refY  = frame.q.rotate(PxVec3(0.0f, 1.0f, 0.0f));
	const PxVec3          refZ  = frame.q.rotate(PxVec3(0.0f, 0.0f, 1.0f));

	const video::SColor body  = hasError ? kColError : (cc.startEnabled ? kColGizmo : kColOff);
	const video::SColor link  = hasError ? kColError : kColLink;
	const float         size  = emphasised ? 1.0f : 0.8f;

	// Marker -> each attached body's origin.
	for (int i = 0; i < 2; ++i)
	{
		const std::string& n = i ? cc.attachB : cc.attachA;
		if (n.empty() || (i == 1 && type == CT_KEEPUPRIGHT))
			continue;

		anax::Entity* target = findNamed(n);
		if (target && target->hasComponent<TransformComponent>())
			dashed(m, target->getComponent<TransformComponent>().getPosition(), link);
	}

	switch (type)
	{
	case CT_WELD:
	{
		const float s = 0.12f * size;
		core::aabbox3df box(m - core::vector3df(s), m + core::vector3df(s));
		RenderManager::Get()->renderBox3DOverlay(box, body);
		cross(m, s * 1.6f, body);
		break;
	}

	case CT_AXIS:
	case CT_MOTOR:
	{
		const core::vector3df ax = toIrr(axis * 0.6f * size);
		arrow(m - ax, m + ax, body);

		if (cc.params.limited)
			arc(m, axis, refY, 0.35f * size, cc.params.limitLo, cc.params.limitHi, kColLimit, true);

		if (type == CT_MOTOR)
		{
			if (cc.params.servo)
			{
				const core::vector3df tip = m + toIrr(PxQuat(cc.params.servoTarget * core::DEGTORAD, axis).rotate(refY) * 0.45f * size);
				arrow(m, tip, kColExtend);
			}
			else
			{
				// Spin arrow: 270 degrees of arc, head on the end.
				const float r = 0.25f * size;
				arc(m + toIrr(axis * 0.3f * size), axis, refY, r, 0.0f, 270.0f, body, false);
				const core::vector3df end = m + toIrr(axis * 0.3f * size) + toIrr(PxQuat(270.0f * core::DEGTORAD, axis).rotate(refY) * r);
				const core::vector3df tan = toIrr(PxQuat(270.0f * core::DEGTORAD, axis).rotate(refZ) * 0.08f);
				arrow(end - tan, end, body);
			}
		}
		break;
	}

	case CT_BALLSOCKET:
	{
		cross(m, 0.08f * size, body);
		const float len = 0.5f * size;
		const float cy  = cc.params.limited ? cc.params.coneY : 90.0f;
		const float cz  = cc.params.limited ? cc.params.coneZ : 90.0f;
		const video::SColor c = cc.params.limited ? kColLimit : body;

		// Wire cone about +X: swing about Y tilts towards Z, about Z towards Y.
		const int spokes = 12;
		core::vector3df prev;
		for (int i = 0; i <= spokes; ++i)
		{
			const float a  = core::PI * 2.0f * static_cast<float>(i) / spokes;
			const float ty = std::tan(std::min(cy, 89.0f) * core::DEGTORAD) * std::sin(a);
			const float tz = std::tan(std::min(cz, 89.0f) * core::DEGTORAD) * std::cos(a);
			PxVec3 d = axis + refZ * ty + refY * tz;
			d.normalize();
			const core::vector3df p = m + toIrr(d * len);
			if (i > 0)
				line(prev, p, c);
			if (i % 3 == 0)
				line(m, p, c);
			prev = p;
		}
		arrow(m, m + toIrr(axis * len * 1.2f), body);
		break;
	}

	case CT_SLIDER:
	{
		if (cc.params.limited)
		{
			const core::vector3df lo = m + toIrr(axis * cc.params.limitLo);
			const core::vector3df hi = m + toIrr(axis * cc.params.limitHi);
			line(lo, hi, body);
			for (const core::vector3df& stop : { lo, hi })
			{
				line(stop - toIrr(refY * 0.1f), stop + toIrr(refY * 0.1f), kColLimit);
				line(stop - toIrr(refZ * 0.1f), stop + toIrr(refZ * 0.1f), kColLimit);
			}
		}
		else
		{
			dashed(m - toIrr(axis * 1.5f), m + toIrr(axis * 1.5f), body);
		}
		arrow(m, m + toIrr(axis * 0.4f * size), body);
		break;
	}

	case CT_NOCOLLIDE:
	{
		anax::Entity* a = findNamed(cc.attachA);
		anax::Entity* b = findNamed(cc.attachB);
		if (a && b && a->hasComponent<TransformComponent>() && b->hasComponent<TransformComponent>())
			dashed(a->getComponent<TransformComponent>().getPosition(), b->getComponent<TransformComponent>().getPosition(), body);
		cross(m, 0.06f, body);
		break;
	}

	case CT_KEEPUPRIGHT:
	{
		anax::Entity* a = findNamed(cc.attachA);
		const core::vector3df at = a && a->hasComponent<TransformComponent>()
			? a->getComponent<TransformComponent>().getPosition() : m;
		arrow(at, at + core::vector3df(0.0f, 0.8f * size, 0.0f), body);
		break;
	}

	case CT_ROPE:
	case CT_WINCH:
	case CT_ELASTIC:
	case CT_HYDRAULIC:
	case CT_MUSCLE:
	case CT_DECOWIRE:
	{
		core::vector3df pa, pb;
		const bool okA = anchorToWorld(cc.attachA, cc.anchorA, pa);
		const bool okB = anchorToWorld(cc.attachB, cc.anchorB, pb);
		if (!okA || !okB)
		{
			cross(m, 0.1f, kColError);
			break;
		}

		cross(pa, 0.05f, link);
		cross(pb, 0.05f, link);

		const float span = pa.getDistanceFrom(pb);

		if (type == CT_ROPE || type == CT_WINCH || type == CT_DECOWIRE)
		{
			const float length = std::max(kConstraintMinLength, span + cc.params.length);
			if (cc.params.rigid && type == CT_ROPE)
				line(pa, pb, hasError ? kColError : kColRope);
			else
				sagCurve(pa, pb, length, hasError ? kColError : kColRope);
		}
		else if (type == CT_ELASTIC)
		{
			zigzag(pa, pb, hasError ? kColError : kColRope);
		}
		else
		{
			// Two-tone rod: retracted (the authored span) and how far it reaches
			// when extended (span + length2), measured from A.
			line(pa, pb, body);
			if (span > 1e-3f)
			{
				const core::vector3df dir = (pb - pa) / span;
				const float extended = std::max(kConstraintMinLength, span + cc.params.length2);
				const core::vector3df reach = pa + dir * extended;
				if (extended > span)
					line(pb, reach, kColExtend);
				else
					line(reach, pb, kColExtend);
				cross(reach, 0.04f, kColExtend);
			}
		}
		break;
	}

	default:
		break;
	}
}
