#pragma once

// ---------------------------------------------------------------------------
// Physics surfaces (To Do Lists/physics_contact_events_plan.md, phase 2)
//
// One row per MaterialBuilder material: a surface id IS an E_MANAGED_MATERIAL
// value, so footsteps, bullet impacts and physics impacts share one
// vocabulary. Row 0 ("invalid") is the DEFAULT surface: unclassified
// textures, untagged bodies, and the fallback for every missing sound.
//
// Tuning lives in content/physics/surfaces.xml (cereal XML, written with
// defaults when missing; missing rows are added with defaults on load).
//
// Sounds are found by NAME, not listed in the XML, so authoring a set is just
// dropping files in content/sound/physics/:
//     <surface>_impact_light_<n>.wav   n = 1, 2, ... (stops at the first gap)
//     <surface>_impact_heavy_<n>.wav
// with <surface> = the material name, or "default" for row 0. A surface with
// no light (or no heavy) files uses the default light (or heavy) set.
//
// Phase 3 (version 2) adds impact damage tuning (ImpactDamage) and an
// optional particle per surface on hard impacts (ImpactSounds). A version 1
// file is upgraded on load: the new fields get the built-in defaults and the
// file is rewritten.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <vector>

#include <cereal/cereal.hpp>
#include <cereal/types/string.hpp>
#include <cereal/types/vector.hpp>

struct ImpactBody;
namespace anax { class Entity; }

struct SurfaceDef
{
	std::string name;           // E_MANAGED_MATERIAL name: invalid, earth, ... flesh
	float hardSpeed = 7.0f;     // u/s: light sounds below, heavy at or above (~0.6 m drop)
	float volume    = 1.0f;     // per-surface loudness multiplier

	// Version 2.
	// Impact damage dealt BY this surface: landing on carpet or being hit by a
	// limb hurts less than concrete or a steel crate. Multiplies the energy.
	float damageScale = 1.0f;
	// Particle (content/particle/<fx>.psys) at a hard impact on this surface,
	// emitted out of it. Empty = none.
	std::string fx;

	template <class Archive>
	void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(name), CEREAL_NVP(hardSpeed), CEREAL_NVP(volume));
		try { ar(CEREAL_NVP(damageScale)); } catch (cereal::Exception&) {}
		try { ar(CEREAL_NVP(fx));          } catch (cereal::Exception&) {}
	}
};

struct SurfacesConfig
{
	static const int kVersion = 2;
	int version = kVersion;

	// Impact sounds. Speeds are closing speed along the contact normal, u/s
	// (4x gravity: a 1 m drop lands at ~8.5).
	float soundMinSpeed  = 3.0f;    // quieter than this is silent (~11 cm drop)
	float soundFullSpeed = 14.0f;   // full volume from here (~2.5 m drop)
	float cooldownMs     = 80.0f;   // per moving entity, between impact sounds
	int   maxVoices      = 12;      // all impact sounds together; oldest is cut
	float maxDistance    = 60.0f;   // not played beyond this from the camera
	float pitchJitter    = 0.06f;   // +- random pitch

	// Impact damage (version 2). Energy E = 0.5 * m * v^2 * damageScale of the
	// surface doing the hitting, with m the pair's reduced mass (an immovable
	// side counts as the other's mass) and v how fast the OTHER body came in.
	// For scale: an 8 kg cube landing from 1 u is ~290, from 4 u ~1250; thrown
	// by the gravity gun (60 u/s) ~14400.
	float damageMinEnergy       = 300.0f;  // below this: no damage (NPCs, props)
	float damagePlayerMinEnergy = 1000.0f; // the player's (higher) threshold
	float damagePerEnergy       = 0.05f;   // damage per unit of energy above the threshold
	float damageMaxPerHit       = 200.0f;  // one impact never deals more
	float damageCooldownMs      = 200.0f;  // per receiver: one tumble is one hit

	// Hard-impact particles (SurfaceDef::fx).
	float fxMinMass = 1.0f;                // lighter bodies never throw particles

	std::vector<SurfaceDef> surfaces;

	template <class Archive>
	void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(version),
		   CEREAL_NVP(soundMinSpeed), CEREAL_NVP(soundFullSpeed), CEREAL_NVP(cooldownMs),
		   CEREAL_NVP(maxVoices), CEREAL_NVP(maxDistance), CEREAL_NVP(pitchJitter));
		try { ar(CEREAL_NVP(damageMinEnergy));       } catch (cereal::Exception&) {}
		try { ar(CEREAL_NVP(damagePlayerMinEnergy)); } catch (cereal::Exception&) {}
		try { ar(CEREAL_NVP(damagePerEnergy));       } catch (cereal::Exception&) {}
		try { ar(CEREAL_NVP(damageMaxPerHit));       } catch (cereal::Exception&) {}
		try { ar(CEREAL_NVP(damageCooldownMs));      } catch (cereal::Exception&) {}
		try { ar(CEREAL_NVP(fxMinMass));             } catch (cereal::Exception&) {}
		ar(CEREAL_NVP(surfaces));
	}
};

class PhysicsSurfaces
{
public:
	static const char* kConfigPath; // content/physics/surfaces.xml
	static const char* kSoundDir;   // content/sound/physics/

	// Reads the XML (writing defaults if it is missing), discovers sounds,
	// preloads them, and installs the ImpactEvents body resolver. Safe to call
	// again: that is how phys_surfaces_reload works.
	static void load();

	static const SurfacesConfig& config();
	// Live tuning from the console (phys_dmg_*); not written back to the file.
	static SurfacesConfig& mutableConfig();
	static size_t count();

	// Row for a surface id; out-of-range ids read as row 0 (default).
	static const SurfaceDef& surface(uint16_t id);
	static const char* name(uint16_t id);

	// Sound files for a surface, with the default set substituted when the
	// surface has none of its own. May be empty if even default has none.
	static const std::vector<std::string>& sounds(uint16_t id, bool heavy);
	static bool hasOwnSounds(uint16_t id, bool heavy);

	// ImpactEvents body resolver: an entity's surface from its
	// DamageReceiverComponent override, then its behaviour's blood type, then
	// its mesh texture; ragdoll limbs default to flesh.
	static void resolveBody(ImpactBody& body);

	// The entity with this id, or nullptr -- without getEntityByID's warning
	// for a dead id (impact events can name an entity a listener just killed).
	// A linear scan: callers cache per tick.
	static const anax::Entity* findEntity(int id);

	// One line per surface: tuning + sound counts (phys_surfaces).
	static std::vector<std::string> describe();
};
