#include "Engine/World/Systems/ParticleSystem.h"

#include <algorithm>
#include <cctype>
#include <random>

#include <spdlog/spdlog.h>

#include "SPK.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Engine/World/Components/ParticleComponent.h"

bool ParticleSystem::s_editorPreview = true;

namespace
{
    // How long the editor waits before replaying a finished one-shot, so the
    // effect stays visible while it is being placed. The game never does this.
    constexpr float k_editorOneShotReplayMs = 1000.0f;

    float randomDelayMs(float minS, float maxS)
    {
        static std::mt19937 rng{ std::random_device{}() };
        if (minS < 0.0f) minS = 0.0f;
        if (maxS < minS) maxS = minS;
        std::uniform_real_distribution<float> dist(minS, maxS);
        return dist(rng) * 1000.0f;
    }

    void worldTransform(const TransformComponent& tc,
                        irr::core::vector3df& pos, irr::core::vector3df& rot)
    {
        if (tc.node)
        {
            const irr::core::matrix4& m = tc.node->getAbsoluteTransformation();
            pos = m.getTranslation();
            rot = m.getRotationDegrees();
        }
        else
        {
            pos = tc.position;
            rot = tc.rotation;
        }
    }

    // The entity's own size, as one number. A .psys only scales uniformly --
    // one factor drives sprite size, emitter zones and launch speed -- while a
    // transform scale is a vector, so collapse it to its mean: identical to the
    // slider for a uniform scale, and a sane middle for a stretched one. Read
    // from the node when there is one so a parented entity inherits its
    // parent's scale too.
    float entityScale(const TransformComponent& tc)
    {
        irr::core::vector3df s = tc.node
            ? tc.node->getAbsoluteTransformation().getScale()
            : tc.scale;

        const float mean = (s.X + s.Y + s.Z) / 3.0f;
        return mean > 0.0001f ? mean : 1.0f;
    }
}

std::string ParticleSystem::effectKey(const ParticleComponent& pc)
{
    if (!pc.effectName.empty())
        return pc.effectName;

    std::string key = pc.effectPath;
    for (auto& c : key)
    {
        if (c == '\\') c = '/';
        else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return key;
}

void ParticleSystem::stopInstance(ParticleComponent& pc, bool graceful)
{
    if (pc.handle != 0)
    {
        if (auto* pm = ParticleManager::Get())
        {
            if (graceful) pm->stopEmitting(pc.handle);
            else          pm->destroy(pc.handle);
        }
    }

    pc.handle       = 0;
    pc.spawnedKey.clear();
    pc.spawnedMode  = -1;
    pc.appliedScale = 1.0f;
}

void ParticleSystem::onEntityAdded(anax::Entity& entity)
{
    // Spawning happens in update()'s reconcile pass, which also knows whether
    // this is the editor or the game. Only reset the runtime state here: an
    // entity built by copying another must not inherit its handle.
    auto& pc = entity.getComponent<ParticleComponent>();
    pc.handle        = 0;
    pc.spawnedKey.clear();
    pc.spawnedMode   = -1;
    pc.appliedScale  = 1.0f;
    pc.spent         = false;
    pc.repeatTimerMs = 0.0f;
    pc.fireRequested = false;
    pc.failedKey.clear();
}

void ParticleSystem::onEntityRemoved(anax::Entity& entity)
{
    stopInstance(entity.getComponent<ParticleComponent>(), false);
}

void ParticleSystem::onLogicSignal(anax::Entity& entity)
{
    if (!entity.isValid() || !entity.hasComponent<ParticleComponent>())
        return;

    auto& pc = entity.getComponent<ParticleComponent>();
    switch (pc.onSignal)
    {
    case PS_TOGGLE: pc.active = !pc.active; break;
    case PS_FIRE:   fire(entity);           break;
    case PS_START:  pc.active = true;       break;
    case PS_STOP:   pc.active = false;      break;
    default: break;
    }
}

void ParticleSystem::setActive(anax::Entity& entity, bool active)
{
    if (entity.isValid() && entity.hasComponent<ParticleComponent>())
        entity.getComponent<ParticleComponent>().active = active;
}

void ParticleSystem::fire(anax::Entity& entity)
{
    if (!entity.isValid() || !entity.hasComponent<ParticleComponent>())
        return;

    auto& pc = entity.getComponent<ParticleComponent>();
    pc.active        = true;
    pc.fireRequested = true;
    pc.failedKey.clear(); // an explicit fire retries a file that failed to load
}

void ParticleSystem::update(irr::f32 dt, bool gameMode)
{
    auto* pm = ParticleManager::Get();
    if (!pm) return;

    for (auto& entity : getEntities())
    {
        auto& pc = entity.getComponent<ParticleComponent>();
        auto& tc = entity.getComponent<TransformComponent>();

        if (!gameMode)
        {
            if (!s_editorPreview)
            {
                stopInstance(pc, false);
                continue;
            }
            // The editor shows the AUTHORED state. This also keeps a scene
            // saved from the editor with active == startActive.
            pc.active = pc.startActive;
        }

        const std::string key = effectKey(pc);

        // Path, name or mode changed under a live instance: start over. A mode
        // change matters because an endless instance is spawned looping.
        if (pc.handle != 0 && (key != pc.spawnedKey || pc.mode != pc.spawnedMode))
        {
            stopInstance(pc, false);
            pc.spent         = false;
            pc.repeatTimerMs = 0.0f;
        }

        if (pc.effectPath.empty())
        {
            stopInstance(pc, false);
            continue;
        }

        if (!pc.active)
        {
            // Douse: nothing new is born, what is in the air finishes its life.
            stopInstance(pc, true);
            pc.spent         = false;
            pc.repeatTimerMs = 0.0f;
            pc.fireRequested = false;
            continue;
        }

        bool spawnNow = false;

        if (pc.fireRequested)
        {
            pc.fireRequested = false;
            if (pm->isAlive(pc.handle))
            {
                if (pc.mode == PM_ENDLESS)
                    stopInstance(pc, true); // a looping instance would never end on its own
                else
                    pc.handle = 0;          // let the running shot finish alongside the new one
            }
            pc.spent = false;
            spawnNow = true;
        }
        else if (!pm->isAlive(pc.handle))
        {
            if (pc.handle != 0)
            {
                // Finished since last frame -- or killed by ParticleManager::clear().
                pc.handle = 0;
                if (pc.mode == PM_ONESHOT && gameMode)
                    pc.spent = true;
                else if (pc.mode == PM_ONESHOT)
                    pc.repeatTimerMs = k_editorOneShotReplayMs;
                else if (pc.mode == PM_REPEATING)
                    pc.repeatTimerMs = randomDelayMs(pc.repeatDelayMin, pc.repeatDelayMax);
            }

            switch (pc.mode)
            {
            case PM_ENDLESS:
                spawnNow = true;
                break;
            case PM_ONESHOT:
                if (gameMode)
                {
                    spawnNow = !pc.spent;
                    break;
                }
                // editor: replay like a repeating effect
                // fallthrough
            case PM_REPEATING:
                pc.repeatTimerMs -= dt;
                spawnNow = pc.repeatTimerMs <= 0.0f;
                break;
            default:
                break;
            }
        }

        irr::core::vector3df pos, rot;
        worldTransform(tc, pos, rot);

        if (spawnNow && key != pc.failedKey)
        {
            if (!pm->precache(key, pc.effectPath))
            {
                spdlog::warn("[ParticleSystem] cannot load '{}'", pc.effectPath);
                pc.failedKey = key;
            }
            else
            {
                pc.handle = pm->spawn(key, SPK::Vector3D(pos.X, pos.Y, pos.Z), pc.mode == PM_ENDLESS);
                if (pc.handle == 0)
                {
                    spdlog::warn("[ParticleSystem] spawn failed for '{}'", key);
                    pc.failedKey = key;
                }
                else
                {
                    pc.spawnedKey    = key;
                    pc.spawnedMode   = pc.mode;
                    pc.appliedScale  = 1.0f;
                    pc.repeatTimerMs = 0.0f;
                    pc.failedKey.clear();
                }
            }
        }

        if (pc.handle == 0)
            continue;

        // Follow the entity. Runs before ParticleManager::update() in the same
        // frame, so a fresh spawn's first particles already see the rotation
        // and scale.
        pm->setPosition(pc.handle, pos);
        pm->setRotation(pc.handle, rot);

        // Authored size * the size the entity was placed at.
        const float wantScale = (pc.scale > 0.0f ? pc.scale : 1.0f) * entityScale(tc);
        if (wantScale != pc.appliedScale)
        {
            pm->setScale(pc.handle, wantScale);
            pc.appliedScale = wantScale;
        }
    }
}
