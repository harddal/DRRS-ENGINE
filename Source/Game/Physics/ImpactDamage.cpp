#include "ImpactDamage.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <unordered_map>

#include <spdlog/spdlog.h>

#include "Engine/Physics/ImpactEvents.h"
#include "Engine/World/WorldManager.h"
#include "Game/Components.h"
#include "Game/GameplaySystem.h"
#include "Game/Physics/ImpactSounds.h"
#include "Game/Physics/PhysicsSurfaces.h"
#include "Game/Player/Weapon/Weapon_GravityGun.h"

#undef min
#undef max

namespace
{
	bool s_enabled = true;
	int  s_debug   = 0;
	int  s_token   = 0;

	struct Stats
	{
		uint64_t events = 0, warmup = 0, candidates = 0, notDamageable = 0, belowEnergy = 0,
		         held = 0, cooldown = 0, applied = 0, kills = 0;
		double   damage = 0.0;
	} s_stats;

	// Receiver facts per entity, per tick (the lookup is a linear scan).
	std::unordered_map<int, ImpactReceiver> s_receivers;
	float s_receiverClock = -1.0f;

	// Last damage per receiver, on the ImpactEvents clock.
	std::unordered_map<int, float> s_lastHit;

	ImpactReceiver receiverFor(int id)
	{
		if (s_receiverClock != ImpactEvents::clockMs())
		{
			s_receivers.clear();
			s_receiverClock = ImpactEvents::clockMs();
		}
		auto it = s_receivers.find(id);
		if (it != s_receivers.end())
			return it->second;

		ImpactReceiver r;
		if (const anax::Entity* e = PhysicsSurfaces::findEntity(id))
		{
			if (e->hasComponent<DamageReceiverComponent>())
			{
				r.damageable = true;
				r.selfDamage = e->getComponent<DamageReceiverComponent>().impactSelfDamage;
			}
			r.player = e->getComponent<DescriptorComponent>().type == ET_PLAYER;
		}
		s_receivers[id] = r;
		return r;
	}

	bool canReceive(BodyKind k) { return k == BodyKind::ENTITY || k == BodyKind::CHARACTER; }
}

namespace ImpactDamage
{
	void init()
	{
		if (s_token != 0)
			return;
		s_token = ImpactEvents::subscribe(&ImpactDamage::onImpact);
	}

	bool enabled()            { return s_enabled; }
	void setEnabled(bool on)  { s_enabled = on; }
	int  debug()              { return s_debug; }
	void setDebug(int level)  { s_debug = level; }

	unsigned int evaluate(const ImpactEvent& e, int side, const ImpactReceiver& receiver,
	                      int heldEntity, ImpactHit& out)
	{
		out = ImpactHit();

		const ImpactBody& x = side == 0 ? e.a : e.b; // receiver
		const ImpactBody& o = side == 0 ? e.b : e.a; // striker

		if (x.entityId < 0 || !canReceive(x.kind) || !receiver.damageable)
			return 0;
		// A capsule's motion is walking: running into a crate must not break it,
		// and two characters bumping is not an impact. Melee is the behaviours' job.
		if (o.kind == BodyKind::CHARACTER)
			return 0;
		if (heldEntity >= 0 && (x.entityId == heldEntity || o.entityId == heldEntity))
			return 0;
		// Characters are hurt only by something that moves: a wall or the floor
		// never, landings are fall damage.
		if (x.kind == BodyKind::CHARACTER && o.mass <= 0.0f)
			return 0;

		// e.normal points from b towards a, so "into x" is +n for a, -n for b.
		const irr::core::vector3df intoX = side == 0 ? e.normal : -e.normal;

		float speed = o.velocity.dotProduct(intoX);              // the striker coming in
		if (receiver.selfDamage && x.kind != BodyKind::CHARACTER)
			speed += x.velocity.dotProduct(-intoX);              // plus x's own run-up
		if (speed <= 0.0f)
			return 0;

		float mass;
		if (x.mass > 0.0f && o.mass > 0.0f) mass = x.mass * o.mass / (x.mass + o.mass);
		else if (o.mass > 0.0f)             mass = o.mass;
		else if (x.mass > 0.0f)             mass = x.mass;
		else                                return 0;

		const SurfacesConfig& cfg = PhysicsSurfaces::config();
		const float energy   = 0.5f * mass * speed * speed * PhysicsSurfaces::surface(o.surface).damageScale;
		const float minEnergy = receiver.player ? cfg.damagePlayerMinEnergy : cfg.damageMinEnergy;

		out.entityId  = x.entityId;
		out.speed     = speed;
		out.mass      = mass;
		out.energy    = energy;
		out.point     = e.point;
		out.normal    = -intoX;
		out.direction = intoX;

		if (energy <= minEnergy)
			return 0;

		const float raw = std::min((energy - minEnergy) * cfg.damagePerEnergy, cfg.damageMaxPerHit);
		out.damage = raw >= 1.0f ? static_cast<unsigned int>(raw) : 0u;
		return out.damage;
	}

	void onImpact(const ImpactEvent& e)
	{
		++s_stats.events;
		if (!s_enabled)
			return;

		// The same settle-in grace as the sounds: props spawned overlapping
		// at level start must not hurt anything on the way apart.
		if (ImpactEvents::warmTicks() < ImpactSounds::kWarmupTicks)
		{
			++s_stats.warmup;
			return;
		}

		const SurfacesConfig& cfg = PhysicsSurfaces::config();
		const int   held = Weapon_GravityGun::heldEntity();
		const float now  = ImpactEvents::clockMs();

		for (int side = 0; side < 2; ++side)
		{
			const ImpactBody& x = side == 0 ? e.a : e.b;
			if (x.entityId < 0 || !canReceive(x.kind))
				continue;

			// Cheap bound first: the most any receiver could take from this
			// side. Almost every event stops here, before any entity lookup.
			ImpactHit hit;
			const ImpactReceiver optimistic{ true, true, false };
			if (evaluate(e, side, optimistic, -1, hit) == 0)
				continue;
			++s_stats.candidates;

			const ImpactBody& o = side == 0 ? e.b : e.a;
			if (held >= 0 && (x.entityId == held || o.entityId == held))
			{
				++s_stats.held;
				continue;
			}

			const ImpactReceiver r = receiverFor(x.entityId);
			if (!r.damageable)
			{
				++s_stats.notDamageable;
				continue;
			}
			if (evaluate(e, side, r, held, hit) == 0)
			{
				++s_stats.belowEnergy;
				continue;
			}

			auto last = s_lastHit.find(x.entityId);
			if (last != s_lastHit.end() && now - last->second < cfg.damageCooldownMs)
			{
				++s_stats.cooldown;
				continue;
			}
			s_lastHit[x.entityId] = now;

			GameplaySystem* gs = WorldManager::Get() ? WorldManager::Get()->gameplaySystem() : nullptr;
			if (!gs)
				return;

			const HIT_RESULT result = gs->damageEntity(static_cast<entityid>(x.entityId), hit.damage,
				DAMAGE_TYPE::CRUSH, DamageContext::fromImpact(hit.point, hit.normal, hit.direction));

			if (result != HIT_RESULT::NONE)
			{
				++s_stats.applied;
				s_stats.damage += hit.damage;
				if (result == HIT_RESULT::KILL)
					++s_stats.kills;
			}

			if (s_debug >= 1)
				spdlog::info("[impact_dmg] #{}{} <- #{} ({}) v={:.2f} m={:.2f} E={:.0f} -> {} dmg{}",
				             x.entityId, r.player ? " (player)" : "", o.entityId, PhysicsSurfaces::name(o.surface),
				             hit.speed, hit.mass, hit.energy, hit.damage,
				             result == HIT_RESULT::KILL ? " KILL" : result == HIT_RESULT::NONE ? " (refused)" : "");
		}

		if (s_lastHit.size() > 512) // forget long-quiet receivers
			for (auto it = s_lastHit.begin(); it != s_lastHit.end();)
				it = (now - it->second > 5000.0f) ? s_lastHit.erase(it) : std::next(it);
	}

	std::string describeStats()
	{
		char buf[320];
		snprintf(buf, sizeof(buf),
		         "events %llu, candidates %llu, applied %llu (%.0f dmg, %llu kills), below energy %llu, "
		         "not damageable %llu, held %llu, cooldown %llu, warm-up %llu%s",
		         (unsigned long long)s_stats.events, (unsigned long long)s_stats.candidates,
		         (unsigned long long)s_stats.applied, s_stats.damage, (unsigned long long)s_stats.kills,
		         (unsigned long long)s_stats.belowEnergy, (unsigned long long)s_stats.notDamageable,
		         (unsigned long long)s_stats.held, (unsigned long long)s_stats.cooldown,
		         (unsigned long long)s_stats.warmup, s_enabled ? "" : " [DISABLED]");
		return buf;
	}

	void resetStats() { s_stats = Stats(); }
}
