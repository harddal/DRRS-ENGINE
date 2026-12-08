#include "ImpactScript.h"

#include <unordered_map>

#include "Engine/Physics/ImpactEvents.h"
#include "Engine/Script/ScriptManager.h"
#include "Engine/World/Components/ScriptComponent.h"
#include "Engine/World/WorldManager.h"
#include "Game/Physics/ImpactSounds.h"
#include "Game/Physics/PhysicsSurfaces.h"

namespace
{
	int      s_token = 0;
	uint64_t s_calls = 0;

	// The event being delivered and which side the called entity is.
	const ImpactEvent* s_event = nullptr;
	int                s_side  = 0;

	// Does entity id have a script with onImpact? Per tick (a linear scan).
	std::unordered_map<int, bool> s_hasHook;
	float s_hookClock = -1.0f;

	bool hasHook(int id)
	{
		if (s_hookClock != ImpactEvents::clockMs())
		{
			s_hasHook.clear();
			s_hookClock = ImpactEvents::clockMs();
		}
		auto it = s_hasHook.find(id);
		if (it != s_hasHook.end())
			return it->second;

		bool has = false;
		if (const anax::Entity* e = PhysicsSurfaces::findEntity(id))
			has = e->hasComponent<ScriptComponent>() && e->getComponent<ScriptComponent>().has(ScriptHook::Impact);
		s_hasHook[id] = has;
		return has;
	}

	const ImpactBody& self()  { return s_side == 0 ? s_event->a : s_event->b; }
	const ImpactBody& other_() { return s_side == 0 ? s_event->b : s_event->a; }
}

namespace ImpactScript
{
	void init()
	{
		if (s_token != 0)
			return;
		s_token = ImpactEvents::subscribe(&ImpactScript::onImpact);
	}

	void onImpact(const ImpactEvent& e)
	{
		if (ImpactEvents::warmTicks() < ImpactSounds::kWarmupTicks)
			return;
		if (e.a.kind == BodyKind::CHARACTER && e.b.kind == BodyKind::CHARACTER)
			return;
		if (!ScriptManager::Get())
			return;

		for (int side = 0; side < 2; ++side)
		{
			const ImpactBody& body = side == 0 ? e.a : e.b;
			if (body.entityId < 0 || (body.kind != BodyKind::ENTITY && body.kind != BodyKind::CHARACTER))
				continue;
			if (!hasHook(body.entityId))
				continue;

			// Looked up again: an earlier hook (or listener) may have killed it.
			const anax::Entity* ent = PhysicsSurfaces::findEntity(body.entityId);
			if (!ent || !ent->hasComponent<ScriptComponent>())
				continue;

			s_event = &e;
			s_side  = side;
			ScriptManager::Get()->dispatch(ent->getComponent<ScriptComponent>(), ScriptHook::Impact, body.entityId);
			s_event = nullptr;
			++s_calls;
		}
	}

	bool  active() { return s_event != nullptr; }
	float speed()  { return s_event ? s_event->closingSpeed : 0.0f; }
	int   other()  { return s_event ? other_().entityId : -1; }

	irr::core::vector3df point() { return s_event ? s_event->point : irr::core::vector3df(); }

	irr::core::vector3df normal()
	{
		// e.normal points from b towards a: out of b. Out of a is its negation.
		if (!s_event)
			return irr::core::vector3df();
		return s_side == 1 ? s_event->normal : -s_event->normal;
	}

	int   surface()      { return s_event ? self().surface : 0; }
	int   otherSurface() { return s_event ? other_().surface : 0; }
	float mass()         { return s_event ? other_().mass : 0.0f; }

	uint64_t calls() { return s_calls; }
}
