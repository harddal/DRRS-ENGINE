#include "Game/Explosion.h"

#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Physics/Cloth/ClothManager.h"
#include "Engine/Renderer/DecalManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Sound/SoundManager.h"
#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/PhysicsComponent.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Game/Components/DamageReceiverComponent.h"
#include "Game/Player/CameraFX.h"

#include <algorithm>

#undef max
#undef min

#include "Game/Player/Weapon/WaterBallistics.h"

using namespace irr::core;

namespace
{
    // Below this depth the blast does not break the surface at all; above it
    // the plume grows the shallower the charge.
    const float kPlumeMaxDepth   = 4.0f;    // metres
    const float kPlumeScaleDeep  = 1.0f;    // water_splash_body as authored
    const float kPlumeScaleShallow = 2.2f;  // right under the surface

    // The blast inside a water volume. The burst itself stays under the
    // surface (WaterBallistics pops whatever leaves the water); the surface
    // gets its own plume, the body splash scaled up -- forces scale with it,
    // so a shallower charge throws the spray higher as well as wider.
    void underwaterTheatre(const vector3df& epicentre, float surfaceY)
    {
        ParticleManager* pm = ParticleManager::Get();
        if (!pm) return;

        // Both registered by GameplaySystem::ensureEffects(), with the other
        // water effects.
        const uint32_t burst = pm->spawn("explosion_underwater", SPK::IRR::irr2spk(epicentre));
        WaterBallistics::trackUnderwaterEffect(burst);

        const float depth = surfaceY - epicentre.Y;
        if (depth > kPlumeMaxDepth)
            return;

        const float shallow = 1.0f - std::max(0.0f, depth) / kPlumeMaxDepth;   // 1 at the surface
        const float scale   = kPlumeScaleDeep + (kPlumeScaleShallow - kPlumeScaleDeep) * shallow;

        // Lifted clear of the surface plane: the ripple is a horizontal quad and
        // would z-fight the water (same lift as PhysicsSystem's body splash).
        const vector3df at(epicentre.X, surfaceY + 0.03f, epicentre.Z);
        const uint32_t plume = pm->spawn("water_splash_body", SPK::IRR::irr2spk(at));
        if (plume)
        {
            pm->setEmitterDirection(plume, vector3df(0.0f, 1.0f, 0.0f));
            pm->setScale(plume, scale);
        }

        SoundManager::Get()->sound()->playRandomized3D("content/sound/effect/water_body_splash",
            at, 0.08f, 2, 0.5f + 0.5f * shallow, "water_body_splash");
    }
}

namespace Explosion
{
    void blast(const Params& p)
    {
        const vector3df& epicentre = p.epicentre;

        // --- Theatre -----------------------------------------------------------
        SoundManager::Get()->sound()->playRandomized3D("content/sound/effect/explosion", epicentre, 0.06f);
        ClothManager::get().explode(epicentre, p.radius);

        float surfaceY = 0.0f;
        const bool underwater = WaterBallistics::surfaceAbove(epicentre, surfaceY);

        if (underwater)
            underwaterTheatre(epicentre, surfaceY);
        else
            ParticleManager::Get()->spawn("explosion", SPK::IRR::irr2spk(epicentre));

        // No scorch on a pool floor: nothing burns down there.
        if (!underwater)
        {
            RaycastResultData ground = RenderManager::Get()->raycastWorldPosition(
                epicentre + vector3df(0.0f, 0.5f, 0.0f),
                epicentre - vector3df(0.0f, 2.5f, 0.0f),
                true);
            if (ground.hit)
                RenderManager::Get()->decals()->spawn(ground.point, ground.normal, 2.8f,
                    "content/texture/decal/scorch/Burn Mark 4.png", 60.0f, DECAL_GENERIC, ground.node);
        }

        // --- Splash ------------------------------------------------------------
        if (p.radius > 0.0f)
        {
            auto& entities = WorldManager::Get()->managerSystem()->getEntities();
            for (auto& other : entities)
            {
                if (!other.isValid()) continue;
                if (!other.hasComponent<DescriptorComponent>()) continue;
                if (!other.hasComponent<TransformComponent>()) continue;

                auto& desc = other.getComponent<DescriptorComponent>();
                if (desc.id == p.ignoreId) continue;
                if (!desc.isAlive) continue;

                const vector3df otherPos = other.getComponent<TransformComponent>().getPosition();
                const float d = (otherPos - epicentre).getLength();
                if (d >= p.radius) continue;

                const float falloff = 1.0f - (d / p.radius);
                const float damage  = p.damage * falloff;

                if (damage >= 1.0f)
                {
                    WorldManager::Get()->gameplaySystem()->damageEntity(
                        desc.id, static_cast<unsigned int>(damage), DAMAGE_TYPE::EXPLOSIVE,
                        DamageContext::fromBlast(epicentre, otherPos));
                }

                if (p.force > 0.0f && other.hasComponent<PhysicsComponent>())
                {
                    auto& phys = other.getComponent<PhysicsComponent>();
                    if (phys.actor && !phys.kinematic)
                    {
                        vector3df dir = otherPos - epicentre;
                        const float len = dir.getLength();
                        if (len > 0.001f) dir /= len;
                        else              dir = vector3df(0.0f, 1.0f, 0.0f);

                        phys.actor->addForce(
                            physx::PxVec3(dir.X, dir.Y, dir.Z) * (p.force * falloff),
                            physx::PxForceMode::eIMPULSE);
                    }
                }
            }
        }

        // --- Camera feedback ---------------------------------------------------
        {
            auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
            if (player.isValid() && player.hasComponent<TransformComponent>() && p.radius > 0.0f)
            {
                const float d = (epicentre - player.getComponent<TransformComponent>().getPosition()).getLength();
                const float proximity = std::max(0.0f, 1.0f - d / (p.radius * 2.0f));
                if (proximity > 0.05f)
                {
                    g_CameraFX.addShake(proximity * 4.0f, 350.0f);
                    g_CameraFX.addFovKick(-3.0f * proximity);
                }
            }
        }
    }
}
