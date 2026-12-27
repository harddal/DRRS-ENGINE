#pragma once

#include "anax/Component.hpp"

#include "irrlicht.h"

#include "cereal/cereal.hpp"
#include "cereal/types/string.hpp"

#include "Game/Components/ImpactSurface.h"

enum class DAMAGE_TYPE
{
	DEFAULT,

	// Suffocation (PlayerBreath). Takes health and nothing else: no gore, no
	// fracture, no surface impact — there is no wound to put blood at.
	DROWN,

	// A physics impact: a moving body hitting this one (ImpactDamage). Gore,
	// fracture and the death ragdoll run as for any hit; the bullet-style
	// surface particle + decal do not (a crate landing is not a bullet hole).
	CRUSH,

	// What did the wounding. Labels only: none of these changes how a hit is
	// resolved, they are there for whatever wants to react to them.
	SLASH,      // blades, claws
	PIERCE,     // stabs, bites, arrows, shrapnel
	BLUNT,      // clubs, fists
	BULLET,
	EXPLOSIVE,
	MAGIC,
	FALL,
	RADIATION
	// Append only. DEFAULT is the untyped rest: scripts, the console, hurt volumes.
};

inline const char* damageTypeName(DAMAGE_TYPE type)
{
	switch (type)
	{
	case DAMAGE_TYPE::DEFAULT:   return "DEFAULT";
	case DAMAGE_TYPE::DROWN:     return "DROWN";
	case DAMAGE_TYPE::CRUSH:     return "CRUSH";
	case DAMAGE_TYPE::SLASH:     return "SLASH";
	case DAMAGE_TYPE::PIERCE:    return "PIERCE";
	case DAMAGE_TYPE::BLUNT:     return "BLUNT";
	case DAMAGE_TYPE::BULLET:    return "BULLET";
	case DAMAGE_TYPE::EXPLOSIVE: return "EXPLOSIVE";
	case DAMAGE_TYPE::MAGIC:     return "MAGIC";
	case DAMAGE_TYPE::FALL:      return "FALL";
	case DAMAGE_TYPE::RADIATION: return "RADIATION";
	}
	return "?";
}

// Where a hit landed and which way it was travelling.
//
// GameplaySystem::damageEntity() takes one of these so GoreManager can put
// blood at the wound and throw it downrange. It is optional and defaulted:
// a default-constructed context (valid == false) means "no idea where", and
// the gore falls back to the entity's bounding-box centre spraying upward —
// which is the right look for a script kill or a console 'hurt'.
//
// Callers that DO know should always pass it. Every hitscan weapon already
// holds raycastResult.point/.normal and its own aim direction one line above
// the damage call; explosions know their blast centre.
struct DamageContext
{
	bool valid = false;

	irr::core::vector3df point;      // world-space wound position
	irr::core::vector3df normal;     // surface normal at the wound (points back at the shooter)
	irr::core::vector3df direction;  // travel direction of whatever hit it

	// Radial damage: 'direction' is centre -> entity rather than a shot vector,
	// and 'normal' is its negation. Gore fans outward instead of downrange.
	bool explosive = false;

	// A hand-to-hand blow and where the attacker stands: what a guard can stop.
	// Independent of 'valid', so a melee hit bleeds exactly as one with no context.
	bool melee = false;
	irr::core::vector3df attackerPos;

	DamageContext() = default;

	static DamageContext fromMelee(const irr::core::vector3df& attackerPos)
	{
		DamageContext c;
		c.melee       = true;
		c.attackerPos = attackerPos;
		return c;
	}

	// Hitscan / projectile contact hit.
	//
	// 'direction' is normalized here rather than at the call site, so a caller
	// can hand over a raw difference — most usefully
	// (raycastResult.ray.End - raycastResult.ray.Start), which every hitscan
	// weapon has without needing to know its own aim variable's name.
	static DamageContext fromImpact(const irr::core::vector3df& point,
	                                const irr::core::vector3df& normal,
	                                const irr::core::vector3df& direction)
	{
		DamageContext c;
		c.valid     = true;
		c.point     = point;
		c.normal    = normal;
		c.direction = direction;

		if (c.direction.getLengthSQ() > 0.0001f)
			c.direction.normalize();
		else
			c.direction.set(0.0f, 1.0f, 0.0f);

		return c;
	}

	// Blast at 'centre' catching an entity whose origin is at 'target'.
	static DamageContext fromBlast(const irr::core::vector3df& centre,
	                               const irr::core::vector3df& target)
	{
		irr::core::vector3df away = target - centre;

		if (away.getLengthSQ() < 0.0001f)
			away.set(0.0f, 1.0f, 0.0f);
		away.normalize();

		DamageContext c;
		c.valid     = true;
		c.point     = target;
		c.normal    = -away;
		c.direction = away;
		c.explosive = true;
		return c;
	}
};

// Result of a GameplaySystem::damageEntity() call — lets attackers drive
// hit-confirmation feedback (hitmarkers, hit/kill sounds).
enum class HIT_RESULT
{
	NONE = 0,   // no damageable entity, or it was already dead
	HIT  = 1,   // damage landed
	KILL = 2    // this damage will kill it (health crosses zero this tick)
};

struct DamageReceiverComponent : anax::Component
{
	bool invulnerable, buddha;
    
	int
		damageReceived,
		// 100 by default
		threshold;
        
    int health;

    bool receivedDamage = false;

	DAMAGE_TYPE lastReceivedType;

	// --- Gore bookkeeping (runtime only, never serialized) ------------------
	// Set once GoreManager has taken this entity apart, so a corpse that keeps
	// absorbing fire is only gibbed on the frame it crosses the threshold.
	bool gibbed = false;

	// --- Fracture on death --------------------------------------------------
	// Props flagged here come apart into shards instead of playing the gore
	// theatre. Shards are raw pooled scene nodes with fake physics (no PhysX
	// actor, no ECS entity), so they cannot be shot or block the player — see
	// FractureManager for why that trade is worth it.
	bool fractureOnDeath = false;
	int  fractureCells   = 12;   // target shard count
	int  fractureProfile = 0;    // FRACTURE_PROFILE; int so cereal needs no mapping

	// Set for props modelled as a THIN SHELL with no wall thickness — barrels,
	// pipes, most hollow props. Such a mesh has no interior to expose, so the
	// cut faces are not capped (capping a shell stretches a membrane across the
	// fragment and reads as a stray flat plate) and the fragments render
	// double-sided (a shell viewed from inside is otherwise invisible).
	//
	// Leave OFF for anything modelled solid, which caps properly and gets the
	// interior material.
	bool fractureHollow = false;

	// --- Damage gate ---------------------------------------------------------
	// A hit whose raw damage is BELOW this is refused outright: nothing is
	// recorded, the entity cannot die from it, and the attacker gets no
	// hitmarker. Lets a prop demand a real weapon — an armoured door that
	// shrugs off pistol rounds but yields to the launcher — without giving it
	// a huge health pool that a pistol could still chip away at.
	//
	// Compared against the damage of the single hit as passed to
	// GameplaySystem::damageEntity(), which for a hitscan weapon is its per-shot
	// base damage. 0 (the default) lets everything through.
	int minimumDamageRequired = 0;

	// IMPACT_SURFACE; stored as int so cereal needs no enum mapping, matching
	// fractureProfile above. Only consulted when the entity does NOT come apart
	// into shards on this hit.
	int impactSurface = IMPACT_AUTO;

	// Runtime only, never serialized. Mirrors 'gibbed': stops a prop that eats a
	// second round in the same frame from shattering twice.
	bool fractured = false;

	// True once health has crossed zero and the death tier has been resolved.
	// Distinct from DescriptorComponent::isAlive, which GameplaySystem::update()
	// flips a frame later.
	bool deathResolved = false;

    bool didReceiveDamage() { bool temp = receivedDamage; receivedDamage = false; return temp; }

	// --- Explosive hit latch (runtime only, never serialized) ----------------
	// Set whenever damage arrives with a radial DamageContext (ctx.explosive),
	// i.e. from a blast rather than a shot. Latches until read so a bullet
	// landing on the same entity later in the same frame cannot clear it before
	// the behaviour layer gets to look.
	//
	// This is what lets a carried charge cook off: a suicide bomber caught in
	// any blast — another bomber's, or a launcher round — sets its own fuse.
	// An explosive barrel would use exactly the same flag.
	bool receivedExplosive = false;

	bool didReceiveExplosive() { bool temp = receivedExplosive; receivedExplosive = false; return temp; }

	// --- Last hit (runtime only, never serialized) ----------------------------
	// Where the most recent hit landed and how hard, written by
	// GameplaySystem::damageEntity(). PLAIN STATE, NOT A CONSUMING READ - any
	// number of readers may look (the didReceive* trap above does not apply).
	//
	// It is what the death ragdoll is thrown by: CharacterBehavior::handleDeath
	// runs a step or two after the killing blow, by which time the DamageContext
	// itself is long gone. Hits that land on a body that has died but not yet
	// gone limp ADD to lastHitAmount, so a point-blank shotgun blast counts
	// every pellet and not just the last one.
	DamageContext lastHit;
	float         lastHitAmount = 0.0f;

	// --- Gib gate --------------------------------------------------------------
	// Gibbing is decided by how hard ONE hit was, never by the running total:
	// summing every hit let a pistol emptied into a corpse gib it, so any low-DPS
	// weapon could gib everything given time.
	//
	// "One hit" is one damageEntity() call, EXCEPT inside a DamageVolley (see
	// GameplaySystem.h), where every call shares one burst - that is how a
	// shotgun's pellets count as a single blast. Explosions need no volley: a
	// blast reaches each entity with exactly one call.
	//
	// The gib threshold, when minimumGibDamage is 0, is threshold x
	// GoreManager::gibRatio (or gibExplosiveRatio when the burst included a
	// blast). minimumGibDamage > 0 overrides it with an absolute figure for this
	// entity - a brute that only a launcher should burst.
	int minimumGibDamage = 0;

	// Runtime only, never serialized. burstId identifies the hit (or volley) the
	// damage in burstDamage belongs to; a hit with a different id starts over.
	float        burstDamage    = 0.0f;
	unsigned int burstId        = 0;
	bool         burstExplosive = false;

	// The current burst as a fraction of this entity's health pool. 1.0 = this
	// hit alone was worth a full health bar. Dimensionless on purpose, so a 400
	// HP miniboss needs proportionally bigger hits than a 100 HP zombie with no
	// per-NPC tuning.
	float burstRatio() const
	{
		if (threshold <= 0)
			return 0.0f;

		return burstDamage / static_cast<float>(threshold);
	}

	// --- Physics impact damage (ImpactDamage) ---------------------------------
	// By default an entity takes CRUSH damage only when ANOTHER moving body hits
	// it: a thrown crate hurts the crate it lands on, not itself. Opting in also
	// counts this entity's OWN speed, so a crate dropped or thrown onto the
	// floor can break itself. Off by default; characters ignore it (their own
	// landings are fall damage).
	bool impactSelfDamage = false;

    template <class Archive>
    void serialize(Archive& archive)
    {
        archive(CEREAL_NVP(threshold));

        // Per-field try/catch so every .ent written before fracture existed
        // still loads — the same pattern MeshComponent uses for its later
        // additions. A missing tag throws, is swallowed, and the member keeps
        // its default.
        try { archive(CEREAL_NVP(fractureOnDeath)); } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(fractureCells));   } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(fractureProfile)); } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(fractureHollow));  } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(impactSurface));   } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(minimumDamageRequired)); } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(minimumGibDamage));      } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(impactSelfDamage));      } catch (cereal::Exception&) {}
    }

	DamageReceiverComponent() : 
		invulnerable(false), buddha(false), damageReceived(0), threshold(100), health(threshold), lastReceivedType(DAMAGE_TYPE::DEFAULT) {}
};
