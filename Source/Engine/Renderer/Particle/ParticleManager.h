#pragma once

#include <string>
#include <unordered_map>
#include <cstdint>
#include <functional>

#include <irrlicht.h>

#include "SPK.h"

#include "Engine/Renderer/Spark/include/RenderingAPIs/Irrlicht/SPK_IRR_DEF.h"

struct ParticleSystemDef;

class ParticleManager
{
public:
    static ParticleManager* Get() { return s_Instance; }

    ParticleManager();
    ~ParticleManager();

	static void destroy() {
		delete s_Instance;
		s_Instance = nullptr;
	}

    // Load and cache a named effect from a .psys file.
    // Safe to call multiple times with the same name — second call is a no-op.
    // Returns false if the file cannot be loaded.
    bool precache(const std::string& name, const std::string& path);

    // Runtime toggle between the GLSL soft-particle material and the original
    // fixed-function EMT_ONETEXTURE_BLEND on every cached template and live
    // instance. Renderers are shared between templates and their SPK_Copy
    // clones, so the flip is immediate and idempotent.
    void setSoftParticleShader(bool enabled);

    // Register an in-memory def directly, bypassing file I/O.
    // Always overwrites any existing entry under 'name' (intended for "_preview").
    void precacheFromDef(const std::string& name, const ParticleSystemDef& def);

    // Spawn a live clone of a precached effect at world position pos.
    // loop = true: when the system sleeps it is re-initialized instead of destroyed.
    // Returns a non-zero handle usable with destroy(); 0 = failure.
    uint32_t spawn(const std::string& name, const SPK::Vector3D& pos, bool loop = false);

    // Spawn an instance that is NEVER reaped for being idle. For effects that
    // are fed by hand through emitAlongLine() rather than by their own emitters:
    // such a system reads as asleep (SPARK counts a flow-0 emitter as sleeping)
    // whenever it has no live particles, and the loop path would destroy and
    // re-copy it every idle frame. Only destroy() and clear() remove it.
    //
    // Spawn at the origin and never move it: the system is world-transformed,
    // and positions handed to emitAlongLine() are taken as world coordinates.
    uint32_t spawnPersistent(const std::string& name, const SPK::Vector3D& pos);

    // True while 'handle' names a live instance. clear() (every editor<->game
    // switch) kills every handle, so a caller that keeps one must re-check.
    bool isAlive(uint32_t handle) const;

    // Add particles to a live instance along the world-space segment
    // [start,end], one every 'step' units starting 'offset' units in. Velocity
    // comes from the group's first emitter (its force and direction); the
    // emitter's own flow/tank play no part. Particles are born on the next
    // update(). Anything beyond the group's capacity is dropped by SPARK.
    // Returns false if the handle is dead or the group does not exist.
    bool emitAlongLine(uint32_t handle, const irr::core::vector3df& start,
                       const irr::core::vector3df& end, float step,
                       float offset = 0.0f, size_t groupIndex = 0);

    // Kill every live particle of 'handle', in every group, whose position
    // 'shouldKill' accepts. Positions are handed over as WORLD coordinates,
    // which only holds for a system spawned at the origin and never moved --
    // spawnPersistent()'s contract. Killed particles leave on the next update().
    // Returns how many were killed.
    size_t killParticlesWhere(uint32_t handle,
                              const std::function<bool(const irr::core::vector3df&)>& shouldKill);

    // Hardware depth test on/off for every group's renderer in an instance.
    // EFFECT-WIDE, like setScale(): the renderer is shared with the template
    // and every clone. Off is only safe while usesSoftParticleShader() holds,
    // because the soft fade against the prepass is then what occludes.
    void setDepthTest(uint32_t handle, bool enabled);

    // True when every group of 'handle' renders with the soft-particle shader.
    bool usesSoftParticleShader(uint32_t handle) const;

    // Force-destroy a specific active instance before it naturally finishes.
    void destroy(uint32_t handle);

    // Tick all active instances. Called from WorldManager::update() each game frame.
    void update(float dt);

    // Destroy all active instances AND all cached base systems.
    // Call on scene unload / game shutdown.
    void clear();

    // Reposition an active looping effect. No-op if handle is 0 or not found. O(1) lookup.
    void setPosition(uint32_t handle, const irr::core::vector3df& pos);

    // Override the emission direction on all spheric/straight emitters in an active instance.
    // No-op if handle is 0 or not found. Call immediately after spawn() for directional effects.
    void setEmitterDirection(uint32_t handle, const irr::core::vector3df& dir);

    // Scale zone dimensions, renderer quad sizes, and emitter forces for an effect.
    // Point-renderer effects are unaffected (no runtime size getter in SPARK).
    //
    // IMPORTANT — this is EFFECT-WIDE, not per-instance. SPARK's Group copy
    // constructor copies the renderer, model and emitter POINTERS, so every
    // SPK_Copy clone shares them with the base template and with each other.
    // There is no such thing as scaling one live clone: the newest call wins for
    // every instance of that effect, and the scale persists on the template.
    //
    // 'scale' is therefore ABSOLUTE and measured against the effect as authored
    // in its .psys — 1.0 restores the file's values, 2.0 is twice them. Passing
    // the same scale twice is a no-op.
    //
    // (This used to multiply from current values, which — because the renderer is
    // shared — compounded on every single spawn. A wound spraying at 0.5 shrank
    // the shared blood template to 0.5^n and the effect vanished after a handful
    // of shots. Explosions scaled by TurretBehavior decayed the same way.)
    void setScale(uint32_t handle, float scale);

private:
    struct BaseEffect
    {
        SPK::SPK_ID baseID    = SPK::NO_ID;
        float       updateRate = 1.0f;

        // Scale currently baked into this effect's shared renderer/zones/emitters,
        // relative to the authored .psys. Lets setScale() convert an absolute
        // request into the delta it has to multiply by, so repeated calls cannot
        // compound. Reset to 1.0 whenever the effect is re-loaded from file.
        float appliedScale = 1.0f;
    };

    struct ActiveInstance
    {
        SPK::System* system     = nullptr;
        float        updateRate = 1.0f;
        uint32_t     handle     = 0;
        bool         loop       = false;
        bool         persistent = false; // survives going idle; see spawnPersistent()
        std::string  effectName;
    };

    std::unordered_map<std::string, BaseEffect>  m_effects;
    std::unordered_map<uint32_t, ActiveInstance> m_instances;
    uint32_t                                     m_nextHandle = 1;

    static ParticleManager* s_Instance;
};
