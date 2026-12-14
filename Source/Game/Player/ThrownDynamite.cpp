#include "Game/Player/ThrownDynamite.h"

#include "Engine/Engine.h"
#include "Engine/Physics/Buoyancy.h"
#include "Engine/Physics/ImpactEvents.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Resource/MaterialBuilder.h"
#include "Engine/Sound/SoundManager.h"
#include "Game/Behavior/HeldProp.h"
#include "Game/Explosion.h"
#include "Utility/Utility.h"

#include <PxPhysicsAPI.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <vector>

#undef max
#undef min

#include "Engine/World/WorldManager.h"
#include "Game/GameplaySystem.h"
#include "Game/Player/Weapon/WaterBallistics.h"

using irr::core::vector3df;
using irr::core::aabbox3df;

namespace ThrownDynamite
{
    // PhysX gravity here is -39.24 (4x real; see PHYSX_DEFAULT_GRAVITY), so a
    // throw needs about twice a real arm's speed for a real arm's range: at
    // 45 degrees, range = v^2 / g = 22^2 / 39.24 ~ 12 m, plus the lift.
    float g_throwSpeed  = 22.0f;
    float g_throwLift   = 5.0f;
    float g_fuseMs      = 2500.0f;

    // A little more than the cultist's own charge (4 m / 75): his is tuned to
    // hurt a player, this one to clear a group. Force matches the launcher's
    // scale (1.6), not the cultist's 900, which flings props absurdly far.
    float g_blastRadius = 4.5f;
    int   g_blastDamage = 120;
    float g_blastForce  = 2.0f;

    // Short on purpose: with no clip there is nothing to watch, and the
    // weapon's own holster and draw already add a beat either side.
    float g_windupMs    = 150.0f;
    float g_recoverMs   = 250.0f;

    // Water. Buoyancy (Engine/Physics/Buoyancy) already drags a wet body at
    // 1/s, and 9/s vertically -- plenty to sink slowly, far too little to stop
    // a 22 m/s throw, which would glide twenty metres along the pool. So the
    // surface takes a bite out of the throw and the stick gets its own drag
    // on top:
    //  - 0.8 buoyancy is net 0.2 g down; against 9 + 3 /s of vertical drag
    //    that is a terminal sink of about 0.65 m/s.
    //  - entering at ~22 m/s, keeping 45%, then 4 /s of total drag: about
    //    2.5 m of travel under water.
    float g_waterBuoyancy  = 0.8f;
    float g_waterDrag      = 3.0f;
    float g_waterEntryKeep = 0.45f;
}

namespace
{
    // The cultist's stick and the numbers that fit it -- see
    // SuicideBomberBehavior.h. Centimetres, fuse up +Y.
    const char* const k_mesh       = "content/mesh/item/dynamite_stick.glb";
    const float       k_meshScale  = 0.01f;
    const vector3df   k_fusePoint  { 0.95f, 18.3f, -1.03f };   // mesh units
    const char* const k_fuseFx     = "laser_impact";
    const float       k_fuseFxScale = 0.3f;
    const char* const k_fuseSound  = "content/sound/effect/dynamite_fuse.wav";

    const float k_massKg       = 0.4f;
    const float k_chainFuseMs  = 180.0f;   // a stick caught in another's blast
    const float k_chainJitter  = 0.4f;     // +/- fraction, so a pile ripples

    struct Stick
    {
        irr::scene::IAnimatedMeshSceneNode* node  = nullptr;   // GRABBED
        physx::PxRigidDynamic*              actor = nullptr;
        physx::PxScene*                     scene = nullptr;   // the one it was added to
        float       fuseMs = 0.0f;
        uint32_t    fx     = 0;      // looping ParticleManager handle
        bool        fxFailed = false;
        SoundHandle hiss;
        float       density = 0.0f;  // mass / collider volume, for Buoyancy
        bool        wet     = false; // in the water last tick
        // Thrown from under water: it never crossed a surface, so its first
        // wet tick is no splash. Cleared once it is ever out of the water.
        bool        noSplash = false;
    };

    std::vector<Stick> s_sticks;
    physx::PxMaterial* s_material = nullptr;   // owned by PxPhysics, never released
    bool               s_precached = false;

    float jitter(float lo, float hi)
    {
        return Engine::Get()->rng()->getFloat(lo, hi);
    }

    // The body is still in the scene it was added to. A scene switch can free
    // the scene under a stick (clearAll() is meant to run first, but a stale
    // pointer must never be released against a new scene at the same address).
    bool sceneAlive(const Stick& s)
    {
        PhysicsManager* pm = PhysicsManager::Get();
        return s.actor && pm && s.scene && pm->scene() == s.scene && s.actor->getScene() == s.scene;
    }

    vector3df fuseTip(const Stick& s)
    {
        vector3df tip = k_fusePoint;
        s.node->getAbsoluteTransformation().transformVect(tip);
        return tip;
    }

    // The middle of the stick, world -- its mesh bounds' centre.
    vector3df centreOf(const Stick& s)
    {
        vector3df c = s.node->getMesh() ? s.node->getMesh()->getBoundingBox().getCenter() : vector3df();
        s.node->getAbsoluteTransformation().transformVect(c);
        return c;
    }

    void retire(Stick& s)
    {
        ParticleManager* pm = ParticleManager::Get();
        if (s.fx && pm) pm->destroy(s.fx);
        s.fx = 0;

        if (s.hiss) { s.hiss.stop(); s.hiss = nullptr; }

        // Probes are cached by actor address; a later actor at the same
        // address must not inherit this one's.
        if (s.actor)
            Buoyancy::forget(s.actor);

        if (sceneAlive(s))
        {
            s.scene->removeActor(*s.actor);
            s.actor->release();
        }
        s.actor = nullptr;
        s.scene = nullptr;

        if (s.node)
        {
            s.node->remove();
            s.node->drop();
            s.node = nullptr;
        }
    }

    // A small splash where the stick broke the surface: the bullet splash and
    // its sound, the same small-body path PhysicsSystem takes for a prop.
    void splash(const Buoyancy::Result& water)
    {
        const vector3df at = water.splashPoint + vector3df(0.0f, 0.03f, 0.0f);

        if (ParticleManager* pm = ParticleManager::Get())
        {
            const uint32_t h = pm->spawn("water_splash", SPK::IRR::irr2spk(at));
            if (h) pm->setEmitterDirection(h, vector3df(0.0f, 1.0f, 0.0f));
        }

        SoundManager::Get()->sound()->playRandomized3D("content/sound/effect/water_impact",
            at, 0.08f, 4, 0.8f, "water_impact");
    }

    // Archimedes and the water's drag from Buoyancy, with the stick's own
    // density scaled so it sinks slowly instead of like a stone; then the
    // extra the stick needs to stop a throw (see g_waterDrag).
    void updateWater(Stick& s, const std::vector<Buoyancy::WaterZone>& zones)
    {
        using namespace physx;
        using namespace ThrownDynamite;

        const bool sleeping = s.actor->isSleeping();
        const Buoyancy::Result water = Buoyancy::applyBody(*s.actor, sleeping, zones,
            s.density * std::max(0.0f, g_waterBuoyancy));

        if (water.entered && !s.noSplash)
            splash(water);
        if (!water.wet && !sleeping)
            s.noSplash = false;

        if (water.wet && !sleeping)
        {
            // Through the surface: the water takes most of the throw at once,
            // rather than all of it over the next twenty metres.
            if (!s.wet)
            {
                const float keep = std::min(1.0f, std::max(0.0f, g_waterEntryKeep));
                s.actor->setLinearVelocity(s.actor->getLinearVelocity() * keep);
                s.actor->setAngularVelocity(s.actor->getAngularVelocity() * keep);
            }

            s.actor->addForce(-s.actor->getLinearVelocity() * g_waterDrag, PxForceMode::eACCELERATION);
        }

        // Not while asleep: a sleeping body gets no water reading at all, and a
        // stick lying on the pool floor must not count as entering again when
        // a blast wakes it.
        if (!sleeping)
            s.wet = water.wet;
    }
}

namespace ThrownDynamite
{
    void precache()
    {
        // Every call: ParticleManager::clear() drops every registered effect on
        // an editor<->game switch, and a repeat precache is a map lookup.
        ParticleManager::Get()->precache("explosion", _asset_psys("explosion"));
        ParticleManager::Get()->precache(k_fuseFx, _asset_psys(k_fuseFx));

        if (s_precached) return;
        s_precached = true;

        SoundEngine* snd = SoundManager::Get()->sound();
        snd->addSoundSourceFromFile("content/sound/effect/explosion1.wav", true);
        snd->addSoundSourceFromFile("content/sound/effect/explosion2.wav", true);
        snd->addSoundSourceFromFile(k_fuseSound, true);

        if (irr::scene::IAnimatedMesh* mesh = RenderManager::Get()->loadMesh(k_mesh))
            mesh->setHardwareMappingHint(irr::scene::EHM_STATIC);
    }

    bool spawn(const Throw& t)
    {
        using namespace physx;

        PhysicsManager* pm = PhysicsManager::Get();
        if (!pm || !pm->physics() || !pm->scene())
            return false;

        precache();

        irr::scene::IAnimatedMeshSceneNode* node = HeldProp::createPropNode(
            k_mesh, RenderManager::Get()->sceneManager()->getRootSceneNode(), "ThrownDynamite");
        if (!node)
            return false;

        // Lying along the throw, fuse leading, tipped up a little: it is
        // spinning end over end from the first frame anyway.
        vector3df dir = t.velocity;
        if (dir.getLengthSQ() < 1.0e-6f) dir = vector3df(0.0f, 0.0f, 1.0f);
        dir.normalize();
        vector3df rot = dir.getHorizontalAngle();   // +Z onto dir
        rot.X += 90.0f;                              // the mesh's +Y onto dir

        node->setScale(vector3df(k_meshScale));
        node->setPosition(t.origin);
        node->setRotation(rot);
        node->updateAbsolutePosition();

        // Box round the mesh bounds, offset to their centre (the origin is not
        // the middle of the stick). Floored so a thin stick still collides.
        const aabbox3df bb      = node->getMesh()->getBoundingBox();
        const vector3df centre  = bb.getCenter() * k_meshScale;
        vector3df       halfExt = bb.getExtent() * k_meshScale * 0.5f;
        halfExt.X = std::max(halfExt.X, 0.02f);
        halfExt.Y = std::max(halfExt.Y, 0.02f);
        halfExt.Z = std::max(halfExt.Z, 0.02f);

        if (!s_material)
            s_material = pm->physics()->createMaterial(0.8f, 0.6f, 0.25f);

        PxRigidDynamic* actor = pm->physics()->createRigidDynamic(
            PxTransform(PxVec3(t.origin.X, t.origin.Y, t.origin.Z), Math::EulerToQuaternion(rot)));
        if (!actor)
        {
            node->remove();
            node->drop();
            return false;
        }

        PxShape* shape = PxRigidActorExt::createExclusiveShape(
            *actor, PxBoxGeometry(halfExt.X, halfExt.Y, halfExt.Z),
            s_material ? *s_material : *pm->getDefaultMaterial());
        if (!shape)
        {
            actor->release();
            node->remove();
            node->drop();
            return false;
        }
        shape->setLocalPose(PxTransform(PxVec3(centre.X, centre.Y, centre.Z)));

        // The corpse/prop query word: the player's capsule sweep, every AI
        // probe and every weapon trace ignore it, so the stick is never a step,
        // a wall or a bullet sponge. It still collides with everything.
        shape->setQueryFilterData(PxFilterData(RHG_RAGDOLL, 0, 0, 0));

        PxRigidBodyExt::setMassAndUpdateInertia(*actor, k_massKg);

        // Small and fast: speculative CCD stops it passing through a thin
        // triangle-mesh wall. Needs no scene flag, unlike sweep CCD.
        actor->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_SPECULATIVE_CCD, true);
        actor->setAngularDamping(1.5f);   // tumbles, then lies still
        actor->setLinearDamping(0.05f);
        actor->setMaxDepenetrationVelocity(2.0f);

        actor->setLinearVelocity(PxVec3(t.velocity.X, t.velocity.Y, t.velocity.Z));
        actor->setAngularVelocity(PxVec3(t.angularVelocity.X, t.angularVelocity.Y, t.angularVelocity.Z));

        // Clatters through the contact-event layer like any prop.
        ImpactEvents::tagActor(actor, BodyKind::UNKNOWN, -1, IMPACT_REPORT, MAT_WOOD);

        pm->scene()->addActor(*actor);

        Stick s;
        s.node   = node;   // createPropNode grabbed it for us
        s.actor  = actor;
        s.scene  = pm->scene();
        s.fuseMs = t.fuseMs;
        s.hiss   = SoundManager::Get()->sound()->play3D(k_fuseSound, fuseTip(s), true);

        const float volume = Buoyancy::colliderVolume(*actor);
        s.density = (volume > 0.0f) ? actor->getMass() / volume : 0.0f;

        // s.wet stays false even so: the first wet tick's bite out of the
        // velocity is what makes a throw from under water a weak one.
        s.noSplash = WaterBallistics::isSubmerged(t.origin);
        s_sticks.push_back(s);
        return true;
    }

    void update(float dtMs)
    {
        if (s_sticks.empty()) return;

        ParticleManager* parts = ParticleManager::Get();
        std::vector<vector3df> blasts;

        static const std::vector<Buoyancy::WaterZone> kNoWater;
        const std::vector<Buoyancy::WaterZone>& zones = WorldManager::Get()->gameplaySystem()
            ? WorldManager::Get()->gameplaySystem()->waterZones() : kNoWater;

        for (Stick& s : s_sticks)
        {
            if (!s.node) continue;

            // Gone with its scene: nothing left to follow.
            if (!sceneAlive(s))
            {
                s.actor = nullptr;
                retire(s);
                continue;
            }

            const physx::PxTransform pose = s.actor->getGlobalPose();
            s.node->setPosition(vector3df(pose.p.x, pose.p.y, pose.p.z));
            s.node->setRotation(Math::QuaternionToEuler(pose.q));
            s.node->updateAbsolutePosition();

            // Fell out of the world.
            if (pose.p.y < -1000.0f)
            {
                retire(s);
                continue;
            }

            // --- Water ------------------------------------------------------
            if (!zones.empty() && s.density > 0.0f)
                updateWater(s, zones);

            // --- The fuse ---------------------------------------------------
            const vector3df tip = fuseTip(s);

            if (parts && !s.fxFailed)
            {
                if (s.fx && !parts->isAlive(s.fx))
                    s.fx = 0;
                if (!s.fx)
                {
                    s.fx = parts->spawn(k_fuseFx, SPK::IRR::irr2spk(tip), true);
                    if (s.fx) parts->setScale(s.fx, k_fuseFxScale);
                    else
                    {
                        spdlog::warn("ThrownDynamite: fuse effect '{}' would not spawn", k_fuseFx);
                        s.fxFailed = true;
                    }
                }
                else
                {
                    parts->setPosition(s.fx, tip);
                }
            }
            if (s.hiss) s.hiss.setPosition(tip);

            s.fuseMs -= dtMs;
            if (s.fuseMs <= 0.0f)
            {
                blasts.push_back(centreOf(s));
                retire(s);
            }
        }

        s_sticks.erase(std::remove_if(s_sticks.begin(), s_sticks.end(),
                                      [](const Stick& s) { return s.node == nullptr; }),
                       s_sticks.end());

        // After the sweep: a blast can damage the player, set off bombers, and
        // shorten the fuse of every stick near it -- none of which may happen
        // while the list above is being walked.
        for (const vector3df& at : blasts)
        {
            // Lifted off the floor it is lying on: entity origins sit at the
            // feet or the capsule centre, and the scorch probe starts 0.5 m up.
            Explosion::Params p;
            p.epicentre = at + vector3df(0.0f, 0.3f, 0.0f);
            p.radius    = g_blastRadius;
            p.damage    = g_blastDamage;
            p.force     = g_blastForce;
            Explosion::blast(p);

            // Sympathetic detonation, as a ripple rather than one bang.
            for (Stick& other : s_sticks)
            {
                if (!other.node) continue;
                if ((centreOf(other) - at).getLength() >= g_blastRadius) continue;
                const float chain = k_chainFuseMs * jitter(1.0f - k_chainJitter, 1.0f + k_chainJitter);
                other.fuseMs = std::min(other.fuseMs, chain);
            }
        }
    }

    void clearAll()
    {
        if (!s_sticks.empty())
            spdlog::info("ThrownDynamite: removing {} live stick(s)", s_sticks.size());
        for (Stick& s : s_sticks)
            retire(s);
        s_sticks.clear();
    }

    int liveCount()
    {
        return static_cast<int>(s_sticks.size());
    }
}
