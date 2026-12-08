#include "PhysicsSurfaces.h"

#include <cstdio>
#include <fstream>
#include <unordered_map>

#include <boost/filesystem.hpp>
#include <cereal/archives/xml.hpp>
#include <spdlog/spdlog.h>

#include "Engine/Engine.h"
#include "Engine/Physics/ImpactEvents.h"
#include "Engine/Resource/MaterialBuilder.h"
#include "Engine/Sound/SoundManager.h"
#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Game/Components.h"
#include "Utility/Utility.h"

#undef min
#undef max

const char* PhysicsSurfaces::kConfigPath = "content/physics/surfaces.xml";
const char* PhysicsSurfaces::kSoundDir   = "content/sound/physics/";

namespace
{
	const size_t kSurfaceCount = std::tuple_size<decltype(g_managedMaterialName)>::value;

	SurfacesConfig s_config;

	// Discovered files per surface id: [id][0] = light, [id][1] = heavy.
	std::vector<std::vector<std::string>> s_light, s_heavy;

	const std::vector<std::string> s_empty;

	bool fileExists(const std::string& path)
	{
		FILE* f = fopen(path.c_str(), "rb");
		if (!f)
			return false;
		fclose(f);
		return true;
	}

	std::string soundPrefix(size_t id)
	{
		return id == 0 ? std::string("default") : g_managedMaterialName[id];
	}

	std::vector<std::string> discover(size_t id, const char* weight)
	{
		std::vector<std::string> files;
		for (int n = 1; n <= 32; ++n)
		{
			const std::string path = std::string(PhysicsSurfaces::kSoundDir) + soundPrefix(id)
			                       + "_impact_" + weight + "_" + std::to_string(n) + ".wav";
			if (!fileExists(path))
				break;
			files.push_back(path);
		}
		return files;
	}

	// Built-in row for a material: what a missing row, or a version 1 row's new
	// fields, start as. Soft things hurt less; only metal throws particles until
	// per-surface effects are authored.
	SurfaceDef defaultRow(size_t id)
	{
		SurfaceDef d;
		d.name = g_managedMaterialName[id];
		switch (id)
		{
		case MAT_EARTH:  d.damageScale = 0.8f; break;
		case MAT_GRAVEL: d.damageScale = 0.9f; break;
		case MAT_WATER:  d.damageScale = 0.3f; break;
		case MAT_CARPET: d.damageScale = 0.6f; break;
		case MAT_FLESH:  d.damageScale = 0.6f; break;
		case MAT_METAL:  d.fx = "spark";       break;
		default: break;
		}
		return d;
	}

	// Rows in E_MANAGED_MATERIAL order, one per material: known rows keep the
	// file's values, missing rows get defaults. A version 1 file's rows get the
	// version 2 fields' defaults. Returns true if anything was added (the file
	// is then rewritten so the new rows/fields are there to edit).
	bool normalise(SurfacesConfig& cfg)
	{
		const bool upgrade = cfg.version < SurfacesConfig::kVersion;

		std::vector<SurfaceDef> rows(kSurfaceCount);
		std::vector<bool> found(kSurfaceCount, false);

		for (const SurfaceDef& in : cfg.surfaces)
		{
			size_t id = kSurfaceCount;
			for (size_t i = 0; i < kSurfaceCount; ++i)
				if (g_managedMaterialName[i] == in.name || (i == 0 && in.name == "default"))
					id = i;
			if (id == kSurfaceCount)
			{
				spdlog::warn("PhysicsSurfaces: '{}' in {} is not a MaterialBuilder material; ignored",
				             in.name, PhysicsSurfaces::kConfigPath);
				continue;
			}
			rows[id]  = in;
			found[id] = true;
			if (upgrade)
			{
				const SurfaceDef d = defaultRow(id);
				rows[id].damageScale = d.damageScale;
				rows[id].fx          = d.fx;
			}
		}

		bool added = upgrade;
		for (size_t i = 0; i < kSurfaceCount; ++i)
		{
			if (!found[i])
			{
				rows[i] = defaultRow(i);
				added = true;
			}
			rows[i].name = g_managedMaterialName[i];
		}

		if (upgrade)
		{
			spdlog::info("PhysicsSurfaces: {} upgraded from version {} to {}", PhysicsSurfaces::kConfigPath,
			             cfg.version, SurfacesConfig::kVersion);
			cfg.version = SurfacesConfig::kVersion;
		}

		cfg.surfaces = rows;
		return added;
	}

	void save(const SurfacesConfig& cfg)
	{
		boost::system::error_code ec;
		boost::filesystem::create_directories(boost::filesystem::path(PhysicsSurfaces::kConfigPath).parent_path(), ec);

		std::ofstream ofs(PhysicsSurfaces::kConfigPath);
		if (!ofs)
		{
			spdlog::warn("PhysicsSurfaces: cannot write {}", PhysicsSurfaces::kConfigPath);
			return;
		}
		cereal::XMLOutputArchive ar(ofs);
		ar(cereal::make_nvp("physics_surfaces", cfg));
	}

	// IMPACT_SURFACE (bullet-impact vocabulary) -> surface id. 0 = no opinion.
	uint16_t fromImpactSurface(int s)
	{
		switch (s)
		{
		case IMPACT_FLESH: return MAT_FLESH;
		case IMPACT_WOOD:  return MAT_WOOD;
		case IMPACT_METAL: return MAT_METAL;
		case IMPACT_STONE: return MAT_STONE;
		case IMPACT_GLASS: return MAT_GLASS;
		case IMPACT_DIRT:  return MAT_EARTH;
		default:           return 0;
		}
	}

	// Per-tick cache: the lookup is a linear scan and a ragdoll landing names
	// one entity many times.
	std::unordered_map<int, uint16_t> s_cache;
	float s_cacheClock = -1.0f;
}

const anax::Entity* PhysicsSurfaces::findEntity(int id)
{
	WorldManager* wm = WorldManager::Get();
	if (!wm || id < 0 || !wm->managerSystem())
		return nullptr;
	for (const anax::Entity& e : wm->managerSystem()->getEntities())
		if (e.isValid() && e.getComponent<DescriptorComponent>().id == static_cast<entityid>(id))
			return &e;
	return nullptr;
}

void PhysicsSurfaces::load()
{
	SurfacesConfig cfg;
	bool write = false;

	if (fileExists(kConfigPath))
	{
		try
		{
			std::ifstream ifs(kConfigPath);
			cereal::XMLInputArchive ar(ifs);
			ar(cereal::make_nvp("physics_surfaces", cfg));
		}
		catch (std::exception& ex)
		{
			spdlog::error("PhysicsSurfaces: {} is unreadable ({}); using defaults, file left as is",
			              kConfigPath, ex.what());
			cfg = SurfacesConfig();
		}
	}
	else
	{
		write = true;
	}

	if (normalise(cfg))
		write = true;

	s_config = cfg;
	if (write)
	{
		save(s_config);
		spdlog::info("PhysicsSurfaces: wrote {}", kConfigPath);
	}

	// Sounds by naming convention, preloaded so the first impact doesn't hitch.
	s_light.assign(kSurfaceCount, {});
	s_heavy.assign(kSurfaceCount, {});
	size_t files = 0;
	for (size_t i = 0; i < kSurfaceCount; ++i)
	{
		s_light[i] = discover(i, "light");
		s_heavy[i] = discover(i, "heavy");
		files += s_light[i].size() + s_heavy[i].size();
	}

	if (SoundManager::Get() && SoundManager::Get()->sound())
		for (size_t i = 0; i < kSurfaceCount; ++i)
		{
			for (const std::string& f : s_light[i]) SoundManager::Get()->sound()->addSoundSourceFromFile(f.c_str(), true);
			for (const std::string& f : s_heavy[i]) SoundManager::Get()->sound()->addSoundSourceFromFile(f.c_str(), true);
		}

	if (s_light[0].empty() || s_heavy[0].empty())
		spdlog::warn("PhysicsSurfaces: no default impact sounds ({}default_impact_light_1.wav / _heavy_1.wav)", kSoundDir);

	s_cache.clear();
	ImpactEvents::setBodyResolver(&PhysicsSurfaces::resolveBody);

	spdlog::info("PhysicsSurfaces: {} surfaces, {} impact sound file(s)", kSurfaceCount, files);
}

const SurfacesConfig& PhysicsSurfaces::config()
{
	return s_config;
}

SurfacesConfig& PhysicsSurfaces::mutableConfig()
{
	return s_config;
}

size_t PhysicsSurfaces::count()
{
	return kSurfaceCount;
}

const SurfaceDef& PhysicsSurfaces::surface(uint16_t id)
{
	static const SurfaceDef fallback;
	if (s_config.surfaces.empty())
		return fallback;
	return id < s_config.surfaces.size() ? s_config.surfaces[id] : s_config.surfaces[0];
}

const char* PhysicsSurfaces::name(uint16_t id)
{
	return id < kSurfaceCount ? g_managedMaterialName[id].c_str() : g_managedMaterialName[0].c_str();
}

bool PhysicsSurfaces::hasOwnSounds(uint16_t id, bool heavy)
{
	const auto& table = heavy ? s_heavy : s_light;
	return id < table.size() && !table[id].empty();
}

const std::vector<std::string>& PhysicsSurfaces::sounds(uint16_t id, bool heavy)
{
	const auto& table = heavy ? s_heavy : s_light;
	if (table.empty())
		return s_empty;
	if (id < table.size() && !table[id].empty())
		return table[id];
	return table[0]; // default set until the surface's own are authored
}

void PhysicsSurfaces::resolveBody(ImpactBody& body)
{
	if (body.entityId < 0)
		return;
	if (body.kind != BodyKind::ENTITY && body.kind != BodyKind::RAGDOLL && body.kind != BodyKind::CHARACTER)
		return;

	if (s_cacheClock != ImpactEvents::clockMs())
	{
		s_cache.clear();
		s_cacheClock = ImpactEvents::clockMs();
	}

	const int key = body.entityId * 4 + static_cast<int>(body.kind == BodyKind::ENTITY ? 0 : body.kind == BodyKind::RAGDOLL ? 1 : 2);
	auto cached = s_cache.find(key);
	if (cached != s_cache.end())
	{
		if (cached->second != 0)
			body.surface = cached->second;
		return;
	}

	uint16_t resolved = 0;

	if (const anax::Entity* e = findEntity(body.entityId))
	{
		// 1. The component's explicit override.
		if (e->hasComponent<DamageReceiverComponent>())
		{
			resolved = fromImpactSurface(e->getComponent<DamageReceiverComponent>().impactSurface);
		}

		// 2. The behaviour's say (a creature is flesh, a turret metal).
		if (!resolved && e->hasComponent<BehaviorComponent>())
		{
			const auto& bc = e->getComponent<BehaviorComponent>();
			if (bc.behavior)
			{
				resolved = fromImpactSurface(bc.behavior->bloodType());
			}
		}

		// 3. The mesh's first texture -- only for a body whose geometry did not
		// already say (a trimesh mover's triangle knows better).
		if (!resolved && body.surface == 0 && e->hasComponent<MeshComponent>() && Engine::Get())
		{
			const auto& mc = e->getComponent<MeshComponent>();
			if (!mc.textures.empty() && !mc.textures[0].empty())
				resolved = static_cast<uint16_t>(Engine::Get()->getMaterialBuilder()
					.getMaterialFromTexture(Utility::FilenameFromPath(mc.textures[0])));
		}
	}

	// Limbs and capsules are bodies unless something above said otherwise.
	if (!resolved && body.surface == 0 && (body.kind == BodyKind::RAGDOLL || body.kind == BodyKind::CHARACTER))
		resolved = MAT_FLESH;

	// Steps 1-2 are explicit and beat the geometry's answer; the texture guess
	// (step 3) only ever fills a body that had none.
	s_cache[key] = resolved;
	if (resolved != 0)
		body.surface = resolved;
}

std::vector<std::string> PhysicsSurfaces::describe()
{
	std::vector<std::string> lines;
	char buf[256];
	snprintf(buf, sizeof(buf), "sound: min %.1f, full %.1f u/s, cooldown %.0f ms, %d voices, %.0f u, pitch +-%.2f",
	         s_config.soundMinSpeed, s_config.soundFullSpeed, s_config.cooldownMs, s_config.maxVoices,
	         s_config.maxDistance, s_config.pitchJitter);
	lines.push_back(buf);
	snprintf(buf, sizeof(buf), "damage: min energy %.0f (player %.0f), %.3f per energy, max %.0f/hit, cooldown %.0f ms; fx min mass %.1f",
	         s_config.damageMinEnergy, s_config.damagePlayerMinEnergy, s_config.damagePerEnergy,
	         s_config.damageMaxPerHit, s_config.damageCooldownMs, s_config.fxMinMass);
	lines.push_back(buf);

	for (size_t i = 0; i < kSurfaceCount; ++i)
	{
		const SurfaceDef& d = surface(static_cast<uint16_t>(i));
		const size_t nl = i < s_light.size() ? s_light[i].size() : 0;
		const size_t nh = i < s_heavy.size() ? s_heavy[i].size() : 0;
		const std::string light = nl ? std::to_string(nl) + " own" : std::string("default");
		const std::string heavy = nh ? std::to_string(nh) + " own" : std::string("default");
		snprintf(buf, sizeof(buf), "%2zu %-8s hard %.1f u/s, vol %.2f, light %s, heavy %s, dmg x%.2f%s%s",
		         i, d.name.c_str(), d.hardSpeed, d.volume, light.c_str(), heavy.c_str(), d.damageScale,
		         d.fx.empty() ? "" : ", fx ", d.fx.c_str());
		lines.push_back(buf);
	}
	return lines;
}
