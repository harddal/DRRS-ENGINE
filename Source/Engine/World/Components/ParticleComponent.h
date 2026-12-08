#pragma once

#include <cstdint>
#include <string>

#include <anax/Component.hpp>
#include <cereal/cereal.hpp>
#include <cereal/types/string.hpp>

// How a particle entity plays its effect while active.
enum PARTICLE_MODE : int
{
    PM_ENDLESS   = 0, // keep it running: re-copied whenever SPARK reports it asleep
    PM_ONESHOT   = 1, // play once when activated (and again on each Fire signal)
    PM_REPEATING = 2, // play, wait repeatDelayMin..Max seconds after it finishes, play again
    PM_COUNT
};

// What a logic signal arriving at the entity does.
enum PARTICLE_SIGNAL : int
{
    PS_TOGGLE = 0, // active = !active
    PS_FIRE   = 1, // activate and (re)start the effect now
    PS_START  = 2, // active = true
    PS_STOP   = 3, // active = false (emitters stop, live particles fade out)
    PS_COUNT
};

struct ParticleComponent : anax::Component
{
    // ---- Serialized ----------------------------------------------------------
    std::string effectPath;     // e.g. "content/particle/fire.psys"
    std::string effectName;     // optional cache key; the normalised path is used if empty

    int   mode           = PM_ENDLESS;
    bool  startActive    = true;   // authored state; what the editor previews
    bool  active         = true;   // runtime state, saved so a game save keeps a doused fire doused
    float repeatDelayMin = 1.0f;   // seconds, PM_REPEATING only
    float repeatDelayMax = 1.0f;
    int   onSignal       = PS_TOGGLE;
    float scale          = 1.0f;   // relative to the .psys as authored (zones, quads, forces)

    // ---- Runtime (not serialized; owned by ParticleSystem) ------------------
    uint32_t    handle        = 0;     // live ParticleManager instance, 0 = none
    std::string spawnedKey;            // cache key 'handle' was spawned from
    int         spawnedMode   = -1;    // mode 'handle' was spawned with
    float       appliedScale  = 1.0f;  // scale last pushed to 'handle'
    bool        spent         = false; // PM_ONESHOT finished; stays quiet until re-fired
    float       repeatTimerMs = 0.0f;  // PM_REPEATING countdown to the next shot
    bool        fireRequested = false; // PS_FIRE / script fire(): restart on the next update
    std::string failedKey;             // key whose precache/spawn failed; not retried every frame

    template <class Archive>
    void serialize(Archive& archive)
    {
        archive(CEREAL_NVP(effectPath));
        try { archive(CEREAL_NVP(effectName)); } catch (...) {}

        // v1 files carry only 'loop'. loop=true was the endless case; loop=false
        // spawned once and never again, which is what PM_ONESHOT does.
        bool hasMode = true;
        try { archive(CEREAL_NVP(mode)); } catch (...) { hasMode = false; }
        if (!hasMode)
        {
            bool loop = false;
            try { archive(CEREAL_NVP(loop)); } catch (...) {}
            mode = loop ? PM_ENDLESS : PM_ONESHOT;
        }
        if (mode < 0 || mode >= PM_COUNT) mode = PM_ENDLESS;

        try { archive(CEREAL_NVP(startActive)); } catch (...) {}

        // Missing 'active' (v1 files, freshly authored entities) = the authored state.
        bool hasActive = true;
        try { archive(CEREAL_NVP(active)); } catch (...) { hasActive = false; }
        if (!hasActive) active = startActive;

        try { archive(CEREAL_NVP(repeatDelayMin)); } catch (...) {}
        try { archive(CEREAL_NVP(repeatDelayMax)); } catch (...) {}
        try { archive(CEREAL_NVP(onSignal));       } catch (...) {}
        if (onSignal < 0 || onSignal >= PS_COUNT) onSignal = PS_TOGGLE;
        try { archive(CEREAL_NVP(scale));          } catch (...) {}
    }
};
