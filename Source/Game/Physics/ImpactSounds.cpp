#include "ImpactSounds.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <unordered_map>

#include "Engine/Physics/ImpactEvents.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Sound/SoundEngine.h"
#include "Engine/Sound/SoundManager.h"
#include "Game/Physics/PhysicsSurfaces.h"

#undef min
#undef max

namespace
{
	bool s_enabled    = true;
	int  s_token      = 0;

	struct Stats
	{
		uint64_t events = 0, played = 0, quiet = 0, warmup = 0, cooldown = 0, distance = 0, noFiles = 0, fx = 0;
	} s_stats;

	// Last impact sound per moving entity, on the ImpactEvents clock.
	std::unordered_map<int, float> s_lastPlayed;

	float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

	float smoothstep(float e0, float e1, float x)
	{
		if (e1 <= e0)
			return x >= e1 ? 1.0f : 0.0f;
		const float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	float rand01() { return static_cast<float>(rand()) / static_cast<float>(RAND_MAX); }

	float dot(const irr::core::vector3df& a, const irr::core::vector3df& b) { return a.dotProduct(b); }

	// The speed an event is judged by. A character capsule's own motion is
	// walking, not an impact: a pair with one is judged by how fast the OTHER
	// body itself was moving into the contact.
	float judgedSpeed(const ImpactEvent& e)
	{
		const bool aChar = e.a.kind == BodyKind::CHARACTER;
		const bool bChar = e.b.kind == BodyKind::CHARACTER;
		if (aChar && bChar)
			return 0.0f;
		if (aChar || bChar)
			return std::fabs(dot((aChar ? e.b : e.a).velocity, e.normal));
		return e.closingSpeed;
	}
}

namespace ImpactSounds
{
	void init()
	{
		if (s_token != 0)
			return;
		s_token = ImpactEvents::subscribe(&ImpactSounds::onImpact);
	}

	bool enabled()           { return s_enabled; }
	void setEnabled(bool on) { s_enabled = on; }

	void choose(const ImpactEvent& e, std::vector<ImpactSoundPlay>& out, bool randomise)
	{
		const SurfacesConfig& cfg = PhysicsSurfaces::config();

		const float speed = judgedSpeed(e);
		if (speed < cfg.soundMinSpeed)
			return;

		// Loudness/pitch follow the body that is actually ringing: the lighter
		// of two moving bodies, or the only finite one.
		float mass = 1.0f;
		if (e.a.mass > 0.0f && e.b.mass > 0.0f) mass = std::min(e.a.mass, e.b.mass);
		else if (e.a.mass > 0.0f)               mass = e.a.mass;
		else if (e.b.mass > 0.0f)               mass = e.b.mass;

		const float massLog   = std::log2(mass + 1.0f);
		const float massGain  = clampf(massLog / 4.0f, 0.3f, 1.0f);
		const float speedGain = 0.15f + 0.85f * smoothstep(cfg.soundMinSpeed, cfg.soundFullSpeed, speed);
		const float pitchBase = clampf(1.1f - 0.05f * massLog, 0.85f, 1.1f);

		const ImpactBody* sides[2] = { &e.a, &e.b };
		const std::vector<std::string>* used[2] = { nullptr, nullptr };
		const size_t first = out.size();

		for (int s = 0; s < 2; ++s)
		{
			const ImpactBody& body = *sides[s];
			if (body.kind == BodyKind::CHARACTER)
				continue;

			const SurfaceDef& def = PhysicsSurfaces::surface(body.surface);
			const bool heavy = speed >= def.hardSpeed;
			const std::vector<std::string>& files = PhysicsSurfaces::sounds(body.surface, heavy);
			if (files.empty())
				continue;
			if (used[0] == &files) // same set as the other side: once is enough
				continue;
			used[s] = &files;

			ImpactSoundPlay p;
			p.file     = files[randomise ? static_cast<size_t>(rand()) % files.size() : 0];
			p.position = e.point;
			p.volume   = speedGain * massGain * def.volume;
			p.pitch    = pitchBase * (randomise ? 1.0f + cfg.pitchJitter * (2.0f * rand01() - 1.0f) : 1.0f);
			p.surface  = body.surface;
			p.heavy    = heavy;
			out.push_back(p);
		}

		// Two different sets layered: each a little quieter so the pair isn't
		// twice as loud as one.
		if (out.size() - first == 2)
			for (size_t i = first; i < out.size(); ++i)
				out[i].volume *= 0.75f;

		for (size_t i = first; i < out.size(); ++i)
			out[i].volume = clampf(out[i].volume, 0.0f, 1.0f);
	}

	void chooseFx(const ImpactEvent& e, std::vector<ImpactFxPlay>& out)
	{
		const SurfacesConfig& cfg = PhysicsSurfaces::config();
		const float speed = judgedSpeed(e);
		if (speed <= 0.0f)
			return;

		// Sparks need something heavy behind them: the heavier finite side.
		const float mass = std::max(e.a.mass, e.b.mass);
		if (mass < cfg.fxMinMass)
			return;

		for (int s = 0; s < 2; ++s)
		{
			const ImpactBody& body = s == 0 ? e.a : e.b;
			if (body.kind == BodyKind::CHARACTER)
				continue;
			const SurfaceDef& def = PhysicsSurfaces::surface(body.surface);
			if (def.fx.empty() || speed < def.hardSpeed)
				continue;
			// The same effect from both sides (metal on metal) is spawned once.
			bool dup = false;
			for (const ImpactFxPlay& p : out)
				dup = dup || p.effect == def.fx;
			if (dup)
				continue;

			ImpactFxPlay p;
			p.effect    = def.fx;
			p.position  = e.point;
			// e.normal points from b towards a: out of b's surface.
			p.direction = s == 1 ? e.normal : -e.normal;
			p.scale     = 0.7f + 0.6f * smoothstep(def.hardSpeed, cfg.soundFullSpeed, speed);
			p.surface   = body.surface;
			out.push_back(p);
		}
	}

	void onImpact(const ImpactEvent& e)
	{
		++s_stats.events;
		if (!s_enabled)
			return;

		if (ImpactEvents::warmTicks() < kWarmupTicks)
		{
			++s_stats.warmup;
			return;
		}

		const SurfacesConfig& cfg = PhysicsSurfaces::config();
		const float now = ImpactEvents::clockMs();

		// One impact sound per moving entity per cooldown: a tumbling crate or a
		// ragdoll's sixteen limbs landing together read as one hit.
		const int key = e.a.entityId >= 0 ? e.a.entityId : e.b.entityId;
		if (key >= 0)
		{
			auto it = s_lastPlayed.find(key);
			if (it != s_lastPlayed.end() && now - it->second < cfg.cooldownMs)
			{
				++s_stats.cooldown;
				return;
			}
		}

		if (RenderManager::Get() && RenderManager::Get()->sceneManager())
		{
			if (irr::scene::ICameraSceneNode* cam = RenderManager::Get()->sceneManager()->getActiveCamera())
			{
				if (cam->getAbsolutePosition().getDistanceFrom(e.point) > cfg.maxDistance)
				{
					++s_stats.distance;
					return;
				}
			}
		}

		std::vector<ImpactSoundPlay> plays;
		choose(e, plays, true);
		std::vector<ImpactFxPlay> fx;
		chooseFx(e, fx);
		if (plays.empty() && fx.empty())
		{
			++s_stats.quiet;
			return;
		}

		SoundEngine* sound = SoundManager::Get() ? SoundManager::Get()->sound() : nullptr;
		if (!sound && !plays.empty())
			++s_stats.noFiles;

		if (sound)
			for (const ImpactSoundPlay& p : plays)
			{
				sound->play3D(p.file.c_str(), p.position, false, false, true,
				              cfg.maxVoices, p.volume, "physics_impact", p.pitch);
				++s_stats.played;
			}

		if (ParticleManager* pm = ParticleManager::Get())
			for (const ImpactFxPlay& p : fx)
			{
				// No-op once cached; the cache is per scene.
				if (!pm->precache(p.effect, _asset_psys(p.effect)))
					continue;
				const uint32_t handle = pm->spawn(p.effect, SPK::Vector3D(p.position.X, p.position.Y, p.position.Z));
				if (!handle)
					continue;
				pm->setEmitterDirection(handle, p.direction);
				if (p.scale != 1.0f)
					pm->setScale(handle, p.scale);
				++s_stats.fx;
			}

		if (key >= 0)
		{
			s_lastPlayed[key] = now;
			if (s_lastPlayed.size() > 512) // forget long-quiet bodies
				for (auto it = s_lastPlayed.begin(); it != s_lastPlayed.end();)
					it = (now - it->second > 5000.0f) ? s_lastPlayed.erase(it) : std::next(it);
		}
	}

	std::string describeStats()
	{
		return "events " + std::to_string(s_stats.events)
		     + ", played " + std::to_string(s_stats.played)
		     + ", fx " + std::to_string(s_stats.fx)
		     + ", too quiet " + std::to_string(s_stats.quiet)
		     + ", warm-up " + std::to_string(s_stats.warmup)
		     + ", cooldown " + std::to_string(s_stats.cooldown)
		     + ", too far " + std::to_string(s_stats.distance)
		     + (s_stats.noFiles ? ", no sound engine " + std::to_string(s_stats.noFiles) : std::string())
		     + (s_enabled ? "" : " [DISABLED]");
	}

	void resetStats() { s_stats = Stats(); }
}
