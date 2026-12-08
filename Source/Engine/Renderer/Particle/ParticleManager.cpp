#include "Engine/Renderer/Particle/ParticleManager.h"

#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/Particle/ParticleSystemLoader.h"
#include "Engine/Renderer/Particle/ParticleSystemDef.h"

#include <spdlog/spdlog.h>

#include "SPK.h"
#include "SPK_IRR.h"

using namespace SPK;
using namespace SPK::IRR;

ParticleManager* ParticleManager::s_Instance = nullptr;

ParticleManager::ParticleManager()
{
    if (s_Instance) { spdlog::error("[ParticleManager] Duplicate instance created"); }
    s_Instance = this;
}

ParticleManager::~ParticleManager()
{
    clear();
    s_Instance = nullptr;
}

void ParticleManager::precacheFromDef(const std::string& name, const ParticleSystemDef& def)
{
    auto it = m_effects.find(name);
    if (it != m_effects.end())
    {
        if (it->second.baseID != NO_ID)
            SPK_Destroy(it->second.baseID);
        m_effects.erase(it);
    }

    ParticleLoadResult result = ParticleSystemLoader::buildFromDef(def);
    if (result.baseID == NO_ID)
    {
        spdlog::error("[ParticleManager] precacheFromDef failed for '{}'", name);
        return;
    }
    m_effects[name] = { result.baseID, result.updateRate };
    spdlog::info("[ParticleManager] precacheFromDef registered '{}'", name);
}

bool ParticleManager::precache(const std::string& name, const std::string& path)
{
    if (m_effects.count(name))
        return true;

    ParticleLoadResult result = ParticleSystemLoader::load(path);
    if (result.baseID == NO_ID)
    {
        spdlog::error("[ParticleManager] precache failed for effect '{}' (path: {})", name, path);
        return false;
    }

    m_effects[name] = { result.baseID, result.updateRate };
    spdlog::info("[ParticleManager] Precached effect '{}'", name);
    return true;
}

uint32_t ParticleManager::spawn(const std::string& name, const Vector3D& pos, bool loop)
{
    auto it = m_effects.find(name);
    if (it == m_effects.end())
    {
        spdlog::error("[ParticleManager] spawn: unknown effect '{}'", name);
        return 0;
    }

    const BaseEffect& effect = it->second;

    System* system = SPK_Copy(System, effect.baseID);
    if (!system)
    {
        spdlog::error("[ParticleManager] spawn: SPK_Copy failed for effect '{}'", name);
        return 0;
    }

    IRRSystem* irrSystem = static_cast<IRRSystem*>(system);
    if (irrSystem)
    {
        irrSystem->setVisible(true);
        irrSystem->setPosition(spk2irr(pos));
        irrSystem->updateAbsolutePosition();
    }
    else
    {
        system->setTransformPosition(pos);
        system->updateTransform();
    }

    uint32_t handle = m_nextHandle++;
    ActiveInstance inst;
    inst.system     = system;
    inst.updateRate = effect.updateRate;
    inst.handle     = handle;
    inst.loop       = loop;
    inst.effectName = name;
    m_instances[handle] = inst;
    return handle;
}

uint32_t ParticleManager::spawnPersistent(const std::string& name, const Vector3D& pos)
{
    const uint32_t handle = spawn(name, pos, false);
    if (handle)
        m_instances[handle].persistent = true;
    return handle;
}

bool ParticleManager::isAlive(uint32_t handle) const
{
    return handle != 0 && m_instances.count(handle) != 0;
}

bool ParticleManager::emitAlongLine(uint32_t handle, const irr::core::vector3df& start,
                                    const irr::core::vector3df& end, float step,
                                    float offset, size_t groupIndex)
{
    if (handle == 0 || step <= 0.0f) return false;
    auto it = m_instances.find(handle);
    if (it == m_instances.end()) return false;

    // Looked up through the handle every call, never cached by the caller: a
    // looping instance swaps its System* when it is re-copied.
    SPK::System* sys = it->second.system;
    if (!sys || groupIndex >= sys->getNbGroups()) return false;

    SPK::Group* group = sys->getGroup(groupIndex);
    if (!group) return false;

    SPK::Emitter* emitter = group->getNbEmitters() > 0 ? group->getEmitter(0) : nullptr;

    if (emitter)
        group->addParticles(irr2spk(start), irr2spk(end), emitter, step, offset > 0.0f ? offset : 0.0f);
    else
        group->addParticles(irr2spk(start), irr2spk(end), Vector3D(), step, offset > 0.0f ? offset : 0.0f);

    return true;
}

size_t ParticleManager::killParticlesWhere(uint32_t handle,
                                           const std::function<bool(const irr::core::vector3df&)>& shouldKill)
{
    if (handle == 0) return 0;
    auto it = m_instances.find(handle);
    if (it == m_instances.end() || !it->second.system) return 0;

    size_t killed = 0;
    for (auto* group : it->second.system->getGroups())
    {
        if (!group) continue;
        for (size_t i = 0; i < group->getNbParticles(); ++i)
        {
            Particle& particle = group->getParticle(i);
            if (shouldKill(spk2irr(particle.position())))
            {
                particle.kill();
                ++killed;
            }
        }
    }

    return killed;
}

void ParticleManager::setDepthTest(uint32_t handle, bool enabled)
{
    if (handle == 0) return;
    auto it = m_instances.find(handle);
    if (it == m_instances.end() || !it->second.system) return;

    for (auto* group : it->second.system->getGroups())
    {
        if (!group) continue;
        if (auto* renderer = dynamic_cast<SPK::IRR::IRRRenderer*>(group->getRenderer()))
            renderer->enableRenderingHint(SPK::DEPTH_TEST, enabled);
    }
}

bool ParticleManager::usesSoftParticleShader(uint32_t handle) const
{
    const auto softType = ShaderMaterialManager::get("soft_particle");
    if (softType == irr::video::EMT_SOLID || handle == 0)
        return false;

    auto it = m_instances.find(handle);
    if (it == m_instances.end() || !it->second.system) return false;

    for (auto* group : it->second.system->getGroups())
    {
        auto* renderer = group ? dynamic_cast<SPK::IRR::IRRRenderer*>(group->getRenderer()) : nullptr;
        if (!renderer || renderer->getMaterial().MaterialType != softType)
            return false;
    }

    return true;
}

void ParticleManager::destroy(uint32_t handle)
{
    auto it = m_instances.find(handle);
    if (it != m_instances.end())
    {
        SPK_Destroy(it->second.system);
        m_instances.erase(it);
    }
}

void ParticleManager::setSoftParticleShader(bool enabled)
{
    const auto softType = ShaderMaterialManager::get("soft_particle");
    if (softType == irr::video::EMT_SOLID)
        return; // shader failed to compile at startup — nothing to toggle

    auto flip = [&](SPK::System* system)
    {
        if (!system) return;
        for (auto* group : system->getGroups())
        {
            auto* renderer = dynamic_cast<SPK::IRR::IRRRenderer*>(group->getRenderer());
            if (!renderer) continue;
            auto& mat = renderer->getMaterialRW();
            if (mat.MaterialTypeParam2 == ParticleSystemLoader::kHardEdgeMark)
                continue; // .psys opted this group out (ground decals)
            if (enabled && mat.MaterialType == irr::video::EMT_ONETEXTURE_BLEND)
                mat.MaterialType = softType;
            else if (!enabled && mat.MaterialType == softType)
                mat.MaterialType = irr::video::EMT_ONETEXTURE_BLEND;
        }
    };

    // Templates are stored as SPARK factory IDs — resolve to systems.
    for (auto& kv : m_effects)
        flip(dynamic_cast<SPK::System*>(
            SPK::SPKFactory::getInstance().get(kv.second.baseID)));
    for (auto& kv : m_instances)
        flip(kv.second.system);
}

void ParticleManager::update(float dt)
{
    // Feed SPARK the camera position — required by Group::enableSorting so
    // alpha-blended groups can sort particles back-to-front.
    if (auto* cam = RenderManager::Get()->sceneManager()->getActiveCamera())
        SPK::System::setCameraPosition(SPK::IRR::irr2spk(cam->getAbsolutePosition()));

    const float dtS = dt * 0.001f;  // dt is in ms; SPARK lifetimes are in seconds
    for (auto it = m_instances.begin(); it != m_instances.end(); )
    {
        auto& inst = it->second;
        if (!inst.system->update(dtS * inst.updateRate))
        {
            if (inst.persistent)
            {
                // Idle, not finished: a hand-fed system is "asleep" whenever it
                // has no live particles. Keep it for the next emitAlongLine().
                ++it;
            }
            else if (inst.loop)
            {
                // SPARK has no reset API — destroy and re-copy from the base template
                std::string effName = inst.effectName;

                irr::core::vector3df pos(0.0f, 0.0f, 0.0f);
                IRRSystem* dying = static_cast<IRRSystem*>(inst.system);
                if (dying) pos = dying->getAbsolutePosition();

                SPK_Destroy(inst.system);
                inst.system = nullptr;

                auto effIt = m_effects.find(effName);
                if (effIt == m_effects.end())
                {
                    it = m_instances.erase(it);
                    continue;
                }

                System* fresh = SPK_Copy(System, effIt->second.baseID);
                if (!fresh)
                {
                    it = m_instances.erase(it);
                    continue;
                }

                IRRSystem* irrFresh = static_cast<IRRSystem*>(fresh);
                if (irrFresh)
                {
                    irrFresh->setVisible(true);
                    irrFresh->setPosition(pos);
                    irrFresh->setRotation(inst.rotation);
                    irrFresh->updateAbsolutePosition();
                }
                else
                {
                    fresh->setTransformPosition(Vector3D(pos.X, pos.Y, pos.Z));
                    fresh->updateTransform();
                }

                // The copy came from the untouched template: put this
                // instance's overrides back on it.
                if (inst.hasDirection)
                    directSystem(fresh, inst.direction);
                if (inst.appliedScale != 1.0f)
                    scaleSystem(fresh, inst.appliedScale);

                inst.system = fresh;
                ++it;
            }
            else
            {
                SPK_Destroy(inst.system);
                it = m_instances.erase(it);
            }
        }
        else
        {
            ++it;
        }
    }
}

void ParticleManager::clear()
{
    for (auto& pair : m_instances)
        SPK_Destroy(pair.second.system);
    m_instances.clear();

    for (auto& pair : m_effects)
    {
        if (pair.second.baseID != NO_ID)
        {
            SPK_Destroy(pair.second.baseID);
            pair.second.baseID = NO_ID;
        }
    }
    m_effects.clear();
}

void ParticleManager::directSystem(SPK::System* sys, const irr::core::vector3df& dir)
{
    if (!sys) return;

    SPK::Vector3D spkDir(dir.X, dir.Y, dir.Z);

    for (size_t g = 0; g < sys->getNbGroups(); ++g)
    {
        SPK::Group* group = sys->getGroup(g);
        if (!group) continue;
        for (size_t e = 0; e < group->getNbEmitters(); ++e)
        {
            SPK::Emitter* emitter = group->getEmitter(e);
            if (!emitter) continue;
            if (auto* spheric = dynamic_cast<SPK::SphericEmitter*>(emitter))
                spheric->setDirection(spkDir);
            else if (auto* straight = dynamic_cast<SPK::StraightEmitter*>(emitter))
                straight->setDirection(spkDir);
        }
    }
}

void ParticleManager::setEmitterDirection(uint32_t handle, const irr::core::vector3df& dir)
{
    if (handle == 0) return;
    auto it = m_instances.find(handle);
    if (it == m_instances.end() || !it->second.system) return;

    it->second.hasDirection = true;
    it->second.direction    = dir;
    directSystem(it->second.system, dir);
}

void ParticleManager::scaleSystem(SPK::System* sys, float delta)
{
    if (!sys) return;

    for (size_t g = 0; g < sys->getNbGroups(); ++g)
    {
        SPK::Group* group = sys->getGroup(g);
        if (!group) continue;

        if (auto* quad = dynamic_cast<SPK::QuadRendererInterface*>(group->getRenderer()))
            quad->setScale(quad->getScaleX() * delta, quad->getScaleY() * delta);

        for (size_t e = 0; e < group->getNbEmitters(); ++e)
        {
            SPK::Emitter* emitter = group->getEmitter(e);
            if (!emitter) continue;

            if (SPK::Zone* zone = emitter->getZone())
            {
                if (auto* s = dynamic_cast<SPK::Sphere*>(zone))
                    s->setRadius(s->getRadius() * delta);
                else if (auto* b = dynamic_cast<SPK::AABox*>(zone))
                    b->setDimension(b->getDimension() * delta);
                else if (auto* r = dynamic_cast<SPK::Ring*>(zone))
                    r->setRadius(r->getMinRadius() * delta, r->getMaxRadius() * delta);
                else if (auto* c = dynamic_cast<SPK::Cylinder*>(zone))
                {
                    c->setRadius(c->getRadius() * delta);
                    c->setLength(c->getLength() * delta);
                }
            }

            emitter->setForce(emitter->getForceMin() * delta, emitter->getForceMax() * delta);
        }
    }
}

void ParticleManager::setScale(uint32_t handle, float scale)
{
    if (handle == 0 || scale <= 0.0f) return;
    auto it = m_instances.find(handle);
    if (it == m_instances.end() || !it->second.system) return;

    // Everything scaleSystem() touches belongs to this instance alone: the
    // renderer is non-shared (copied per SPK_Copy) and emitters/zones are
    // deep-cloned. The clone starts at the authored values, so track what has
    // been applied to it and multiply by the difference.
    float& applied = it->second.appliedScale;
    if (applied <= 0.0f) applied = 1.0f;

    const float delta = scale / applied;

    // Already there -- nothing to do. Also stops float drift from thousands of
    // no-op calls on a rapid-fire weapon.
    if (delta > 0.9999f && delta < 1.0001f)
        return;

    applied = scale;
    scaleSystem(it->second.system, delta);
}

void ParticleManager::setRotation(uint32_t handle, const irr::core::vector3df& eulerDeg)
{
    if (handle == 0) return;
    auto it = m_instances.find(handle);
    if (it == m_instances.end() || !it->second.system) return;

    auto& inst = it->second;
    inst.rotation = eulerDeg;

    if (IRRSystem* irrSystem = dynamic_cast<IRRSystem*>(inst.system))
    {
        irrSystem->setRotation(eulerDeg);
        irrSystem->updateAbsolutePosition();
    }
}

void ParticleManager::stopEmitting(uint32_t handle)
{
    if (handle == 0) return;
    auto it = m_instances.find(handle);
    if (it == m_instances.end() || !it->second.system) return;

    auto& inst = it->second;
    inst.loop       = false; // let update() reap it instead of re-copying
    inst.persistent = false;

    // Emitters are deep-cloned per instance, so emptying these tanks touches
    // nothing but this instance. An emitter with an empty tank counts as
    // asleep; once the last live particle dies System::update() returns false.
    for (auto* group : inst.system->getGroups())
    {
        if (!group) continue;
        for (size_t e = 0; e < group->getNbEmitters(); ++e)
            if (SPK::Emitter* emitter = group->getEmitter(e))
                emitter->setTank(0);
    }
}

void ParticleManager::setPosition(uint32_t handle, const irr::core::vector3df& pos)
{
    if (handle == 0) return;
    auto it = m_instances.find(handle);
    if (it == m_instances.end()) return;

    auto& inst = it->second;
    IRRSystem* irrSystem = static_cast<IRRSystem*>(inst.system);
    if (irrSystem)
    {
        irrSystem->setPosition(pos);
        irrSystem->updateAbsolutePosition();
    }
    else
    {
        inst.system->setTransformPosition(Vector3D(pos.X, pos.Y, pos.Z));
        inst.system->updateTransform();
    }
}
