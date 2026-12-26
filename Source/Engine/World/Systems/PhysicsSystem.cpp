#include "PhysicsSystem.h"

#include "Engine/Engine.h"
#include "Engine/Physics/Buoyancy.h"
#include "Engine/Physics/CharacterInteraction.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Engine/Physics/ImpactEvents.h"

#undef max

using namespace anax;
using namespace irr;
using namespace core;
using namespace physx;

namespace
{
	// Collider volume below which a body gets the bullet-sized splash. Shell
	// casings and vials sit well under it; the stock 2x2x2 crate is 8.
	constexpr float kBodySplashMinVolume = 0.1f;

	// A body breaking the water surface: spray plus a sound, louder the harder
	// it came down. Silent until content/sound/effect/water_body_splash.wav (or
	// water_body_splash1.wav, 2, ... for variants) exists -- SoundEngine no-ops
	// on a missing file. Small bodies reuse the bullet splash and its sound.
	void splashBody(const Buoyancy::Result& water)
	{
		// Lift clear of the surface plane: the ripple is a horizontal quad and
		// would z-fight the water.
		const vector3df position = water.splashPoint + vector3df(0.0f, 0.03f, 0.0f);
		const bool      big      = water.volume >= kBodySplashMinVolume;

		if (auto* pm = ParticleManager::Get())
		{
			const uint32_t handle = pm->spawn(big ? "water_splash_body" : "water_splash",
			                                  SPK::IRR::irr2spk(position));
			if (handle)
				pm->setEmitterDirection(handle, vector3df(0.0f, 1.0f, 0.0f));
		}

		if (SoundManager::Get() && SoundManager::Get()->sound())
		{
			// 0.35 at the splash threshold, full at 4x it.
			const float minSpeed = std::max(0.01f, Buoyancy::splashSpeed());
			const float t        = std::min(1.0f, std::max(0.0f,
				(water.impactSpeed - minSpeed) / (3.0f * minSpeed)));
			const float volume   = 0.35f + 0.65f * t;

			SoundManager::Get()->sound()->playRandomized3D(
				big ? "content/sound/effect/water_body_splash" : "content/sound/effect/water_impact",
				position, 0.08f, 4, volume, big ? "water_body_splash" : "water_impact");
		}
	}
}

// TODO: Flushs simulation memory, implement a fixed call every ~1000 frames or so?
// gScene->flushSimulation(false);

namespace
{
    // PhysicsComponent::colliderOffset applied to the shape the actor was just
    // built with. Composed with whatever local pose the shape already carries --
    // the capsule's upright quarter turn is one, and dropping it would lay every
    // capsule body on its side.
    //
    // Zero offset is a no-op in all but name, so every entity authored before
    // the field existed builds exactly the shape it used to.
    void applyColliderOffset(physx::PxRigidActor& actor, const physx::PxVec3& offset, const vector3df& scale)
    {
        if (offset.isZero())
            return;

        physx::PxShape* shape = nullptr;
        if (actor.getShapes(&shape, 1) != 1 || !shape)
            return;

        // Scaled like the dimensions beside it: a box sized from the node's
        // TRANSFORMED bounding box already has the entity scale in it, so an
        // offset authored in the same units has to pick it up too.
        const physx::PxVec3 scaled(offset.x * scale.X * IRR_PHYSX_DIM_SCALAR,
                                   offset.y * scale.Y * IRR_PHYSX_DIM_SCALAR,
                                   offset.z * scale.Z * IRR_PHYSX_DIM_SCALAR);

        const physx::PxTransform local = shape->getLocalPose();
        shape->setLocalPose(physx::PxTransform(local.p + scaled, local.q));
    }
}

void PhysicsSystem::onEntityAdded(Entity& entity)
{
    vector3df
          position = entity.getComponent<TransformComponent>().getPosition(),
          rotation = entity.getComponent<TransformComponent>().getRotation(),
          scale    = entity.getComponent<TransformComponent>().getScale();

    switch (entity.getComponent<PhysicsComponent>().type) {
        case PCT_PLANE: {
			spdlog::error(
				"Entity \'" + entity.getComponent<DescriptorComponent>().name + "\' contains unimplemented feature: PCT_PLANE");
        }
            break;
        case PCT_BOX:
        {
            auto& actor = entity.getComponent<PhysicsComponent>().actor;

            entity.getComponent<PhysicsComponent>().transform = new PxTransform(
                PxVec3(
                    position.X * IRR_PHYSX_POS_SCALAR,
                    position.Y * IRR_PHYSX_POS_SCALAR,
                    position.Z * IRR_PHYSX_POS_SCALAR),
                Math::EulerToQuaternion(rotation));

            // Use the meshes AABB half-extent to correctly size the collider
            if (entity.hasComponent<MeshComponent>()) {
                if (entity.getComponent<MeshComponent>().isPrimitive) {
                    entity.getComponent<PhysicsComponent>().dimensions = new
                        PxVec3(
                            scale.X * IRR_PHYSX_DIM_SCALAR,
                            scale.Y * IRR_PHYSX_DIM_SCALAR,
                            scale.Z * IRR_PHYSX_DIM_SCALAR);
                }
                else {
                    // The mesh's OWN bounding box, times the entity scale. Not
                    // getTransformedBoundingBox(): the mesh node is parented to
                    // the transform node, and nothing has refreshed that node's
                    // absolute transformation by the time this runs (TransformSystem
                    // ::onEntityAdded only sets the relative one), so the
                    // "transformed" box comes back UNSCALED -- a door placed at
                    // scale 1.25/1.1/1.3 got a collider the size of the raw mesh
                    // while applyColliderOffset below scaled its offset, leaving the
                    // box smaller than, and off-centre from, what is drawn.
                    // Local-space is also the right frame: PxBoxGeometry's half
                    // extents are the ACTOR's, and the actor already carries the
                    // entity rotation.
                    // getExtent() is the FULL box size; PxBoxGeometry wants half-extents.
                    auto extent = entity.getComponent<MeshComponent>().node->getBoundingBox().getExtent();
                    entity.getComponent<PhysicsComponent>().dimensions = new
                        PxVec3(
                            extent.X * 0.5f * scale.X * IRR_PHYSX_DIM_SCALAR,
                            extent.Y * 0.5f * scale.Y * IRR_PHYSX_DIM_SCALAR,
                            extent.Z * 0.5f * scale.Z * IRR_PHYSX_DIM_SCALAR);
                }
            }
            else {
                entity.getComponent<PhysicsComponent>().dimensions = new
                    PxVec3(
                        scale.X * IRR_PHYSX_DIM_SCALAR,
                        scale.Y * IRR_PHYSX_DIM_SCALAR,
                        scale.Z * IRR_PHYSX_DIM_SCALAR);
           }

            PxBoxGeometry geometry(*entity.getComponent<PhysicsComponent>().dimensions);
            actor = PxCreateDynamic(*PhysicsManager::Get()->physics(), *entity.getComponent<PhysicsComponent>().transform,
                                    geometry, *PhysicsManager::Get()->getDefaultMaterial(), entity.getComponent<PhysicsComponent>().density);

            actor->setName(entity.getComponent<DescriptorComponent>().name.c_str());
			actor->userData = reinterpret_cast<void*>(entity.getComponent<DescriptorComponent>().id);

            actor->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, entity.getComponent<PhysicsComponent>().kinematic);
            if (entity.getComponent<PhysicsComponent>().kinematic)
                actor->setRigidBodyFlag(PxRigidBodyFlag::eUSE_KINEMATIC_TARGET_FOR_SCENE_QUERIES, true);

			// DEBUG: Set the ID to the actors user data
			actor->userData = reinterpret_cast<void*>(entity.getComponent<DescriptorComponent>().id);

            {
                PxShape* s; actor->getShapes(&s, 1);
                PxFilterData fd; fd.word0 = RAYCAST_HIT_GROUP::RHG_DYNAMIC;
                s->setQueryFilterData(fd);
            }

            applyColliderOffset(*actor, entity.getComponent<PhysicsComponent>().colliderOffset, scale);

			PhysicsManager::Get()->scene()->addActor(*actor);
        }
            break;
        case PCT_SPHERE:
        {
            auto& actor = entity.getComponent<PhysicsComponent>().actor;

            entity.getComponent<PhysicsComponent>().transform = new PxTransform(
                PxVec3(
                    position.X * IRR_PHYSX_POS_SCALAR,
                    position.Y * IRR_PHYSX_POS_SCALAR,
                    position.Z * IRR_PHYSX_POS_SCALAR),
				Math::EulerToQuaternion(rotation));

            // Use the meshes AABB half-extent to correctly size the collider
            if (entity.hasComponent<RenderComponent>()) {
                if (entity.getComponent<MeshComponent>().isPrimitive) {
                    entity.getComponent<PhysicsComponent>().dimensions = new
                        PxVec3(
                            scale.X * IRR_PHYSX_DIM_SCALAR,
                            scale.Y * IRR_PHYSX_DIM_SCALAR,
                            scale.Z * IRR_PHYSX_DIM_SCALAR);
                }
                else {
                    // Mesh-local box times the entity scale -- see the note in
                    // PCT_BOX for why the TRANSFORMED box is unscaled here.
                    // getExtent() is the FULL box size; sphere radius wants a half-extent.
                    auto extent = entity.getComponent<MeshComponent>().node->getBoundingBox().getExtent();
                    entity.getComponent<PhysicsComponent>().dimensions = new
                        PxVec3(
                            extent.X * 0.5f * scale.X * IRR_PHYSX_DIM_SCALAR,
                            extent.Y * 0.5f * scale.Y * IRR_PHYSX_DIM_SCALAR,
                            extent.Z * 0.5f * scale.Z * IRR_PHYSX_DIM_SCALAR);
                }
            }
            else {
                entity.getComponent<PhysicsComponent>().dimensions = new
                    PxVec3(
                        scale.X * IRR_PHYSX_DIM_SCALAR,
                        scale.Y * IRR_PHYSX_DIM_SCALAR,
                        scale.Z * IRR_PHYSX_DIM_SCALAR);
            }

            // Only get y dimension, should be fine if it's a sphere
            PxSphereGeometry geometry(entity.getComponent<PhysicsComponent>().dimensions->y);
            actor = PxCreateDynamic(*PhysicsManager::Get()->physics(), *entity.getComponent<PhysicsComponent>().transform,
                                    geometry, *PhysicsManager::Get()->getDefaultMaterial(), entity.getComponent<PhysicsComponent>().density);

            actor->setName(entity.getComponent<DescriptorComponent>().name.c_str());
			actor->userData = reinterpret_cast<void*>(entity.getComponent<DescriptorComponent>().id);

            actor->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, entity.getComponent<PhysicsComponent>().kinematic);
            if (entity.getComponent<PhysicsComponent>().kinematic)
                actor->setRigidBodyFlag(PxRigidBodyFlag::eUSE_KINEMATIC_TARGET_FOR_SCENE_QUERIES, true);

			// DEBUG: Set the ID to the actors user data
			actor->userData = reinterpret_cast<void*>(entity.getComponent<DescriptorComponent>().id);

            {
                PxShape* s; actor->getShapes(&s, 1);
                PxFilterData fd; fd.word0 = RAYCAST_HIT_GROUP::RHG_DYNAMIC;
                s->setQueryFilterData(fd);
            }

            applyColliderOffset(*actor, entity.getComponent<PhysicsComponent>().colliderOffset, scale);

			PhysicsManager::Get()->scene()->addActor(*actor);
        }
            break;
        case PCT_CAPSULE:
        {
            auto& pc    = entity.getComponent<PhysicsComponent>();
            auto& actor = pc.actor;

            pc.transform = new PxTransform(
                PxVec3(
                    position.X * IRR_PHYSX_POS_SCALAR,
                    position.Y * IRR_PHYSX_POS_SCALAR,
                    position.Z * IRR_PHYSX_POS_SCALAR),
                Math::EulerToQuaternion(rotation));

            if (entity.hasComponent<MeshComponent>() && !entity.getComponent<MeshComponent>().isPrimitive) {
                // Mesh-local box times the entity scale -- see the note in
                // PCT_BOX for why the TRANSFORMED box is unscaled here.
                auto extent = entity.getComponent<MeshComponent>().node->getBoundingBox().getExtent();
                pc.dimensions = new PxVec3(
                    extent.X * scale.X * IRR_PHYSX_DIM_SCALAR,
                    extent.Y * scale.Y * IRR_PHYSX_DIM_SCALAR,
                    extent.Z * scale.Z * IRR_PHYSX_DIM_SCALAR);
            }
            else {
                pc.dimensions = new PxVec3(
                    scale.X * IRR_PHYSX_DIM_SCALAR,
                    scale.Y * IRR_PHYSX_DIM_SCALAR,
                    scale.Z * IRR_PHYSX_DIM_SCALAR);
            }

            // Derive capsule from AABB: radius = half the widest horizontal extent,
            // halfHeight = cylindrical shaft half-length (clamped so it can't go negative)
            float radius     = std::max(pc.dimensions->x, pc.dimensions->z) * 0.5f;
            float halfHeight = std::max(0.0f, pc.dimensions->y * 0.5f - radius);

            PxCapsuleGeometry geometry(radius, halfHeight);
            actor = PxCreateDynamic(*PhysicsManager::Get()->physics(), *pc.transform,
                                    geometry, *PhysicsManager::Get()->getDefaultMaterial(), pc.density);

            // PhysX capsule axis is X by default — rotate shape 90° around Z to stand it upright (Y-axis)
            PxShape* shape;
            actor->getShapes(&shape, 1);
            shape->setLocalPose(PxTransform(PxQuat(PxHalfPi, PxVec3(0.0f, 0.0f, 1.0f))));

            actor->setName(entity.getComponent<DescriptorComponent>().name.c_str());
            actor->userData = reinterpret_cast<void*>(entity.getComponent<DescriptorComponent>().id);
            actor->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, pc.kinematic);
            if (pc.kinematic)
                actor->setRigidBodyFlag(PxRigidBodyFlag::eUSE_KINEMATIC_TARGET_FOR_SCENE_QUERIES, true);

            {
                PxShape* s; actor->getShapes(&s, 1);
                PxFilterData fd; fd.word0 = RAYCAST_HIT_GROUP::RHG_DYNAMIC;
                s->setQueryFilterData(fd);
            }

            applyColliderOffset(*actor, pc.colliderOffset, scale);

            PhysicsManager::Get()->scene()->addActor(*actor);
        }
            break;
        case PCT_CONVEX:
        {
			// Cook convex compound mesh (one hull per mesh buffer)
			PxRigidStatic* staticActor = nullptr;
			PhysicsManager::Get()->cookConvexMeshFromMemory(
				entity.getComponent<MeshComponent>().trimesh->getMesh(0),
				staticActor,
				PxVec3(
					position.X * IRR_PHYSX_POS_SCALAR,
					position.Y * IRR_PHYSX_POS_SCALAR,
					position.Z * IRR_PHYSX_POS_SCALAR),
				Math::EulerToQuaternion(rotation),
				PxVec3(
					scale.X * IRR_PHYSX_POS_SCALAR,
					scale.Y * IRR_PHYSX_POS_SCALAR,
					scale.Z * IRR_PHYSX_POS_SCALAR));

			// Store as rigid dynamic pointer (PhysX allows casting)
			entity.getComponent<PhysicsComponent>().actor = reinterpret_cast<PxRigidDynamic*>(staticActor);
			entity.getComponent<PhysicsComponent>().kinematic = true;
        }
            break;
        case PCT_TRIANGLE: // TODO: Implement deletion of trimeshes
        {
			// Should not be needed since fixing trimesh cooking
		/*	if (entity.getComponent<PhysicsComponent>().collisionMesh.length() > 0)
			{
				PhysicsManager::Get()->cookTriangleMeshFromFile(
					entity.getComponent<PhysicsComponent>().collisionMesh,
					entity.getComponent<PhysicsComponent>().actor,
					PxVec3(
						position.X * IRR_PHYSX_POS_SCALAR,
						position.Y * IRR_PHYSX_POS_SCALAR,
						position.Z * IRR_PHYSX_POS_SCALAR),
					Math::EulerToQuaternion(rotation),
					PxVec3(
						scale.X * IRR_PHYSX_POS_SCALAR,
						scale.Y * IRR_PHYSX_POS_SCALAR,
						scale.Z * IRR_PHYSX_POS_SCALAR));
			}
			else
			{*/
				PhysicsManager::Get()->cookTriangleMeshFromMemory(
					entity.getComponent<MeshComponent>().trimesh->getMesh(0),
					entity.getComponent<PhysicsComponent>().actor,
					PxVec3(
						position.X * IRR_PHYSX_POS_SCALAR,
						position.Y * IRR_PHYSX_POS_SCALAR,
						position.Z * IRR_PHYSX_POS_SCALAR),
					Math::EulerToQuaternion(rotation),
					PxVec3(
						scale.X * IRR_PHYSX_POS_SCALAR,
						scale.Y * IRR_PHYSX_POS_SCALAR,
						scale.Z * IRR_PHYSX_POS_SCALAR));
			//}

			entity.getComponent<PhysicsComponent>().kinematic = true;
        }
            break;
        default:
            spdlog::error(
				"Invalid PHYSICS_COLLIDER_TYPE in entity \'" + entity.getComponent<DescriptorComponent>().name + "\' PhysicsSystem::onEntityAdded()");
            return;
    }

    // Contact events: every entity body names its entity; free-moving ones also
    // ask for reports. Kinematic movers and PCT_CONVEX statics don't need to --
    // whatever hits them reports for both. PCT_CONVEX shapes are shared (not
    // writable) and stay untagged; they read as WORLD. Runs before the actor's
    // first simulate(), so no refilter.
    if (auto* body = reinterpret_cast<PxRigidActor*>(entity.getComponent<PhysicsComponent>().actor))
    {
        const bool freeBody = body->is<PxRigidDynamic>() && !entity.getComponent<PhysicsComponent>().kinematic;
        ImpactEvents::tagActor(body, BodyKind::ENTITY,
                               static_cast<int>(entity.getComponent<DescriptorComponent>().id),
                               freeBody ? IMPACT_REPORT : 0u);

        // Thin and small bodies fall THROUGH the floor without this. Brush floors
        // are triangle meshes with no thickness, and at our gravity something
        // dropped from 0.6 m moves 11 cm a step: a key (6 mm) or a medkit (7 cm)
        // is above the floor in one step and under it in the next, and discrete
        // contacts never see it. Speculative CCD needs no scene or filter flag,
        // unlike sweep CCD. Only for small bodies, because it can also catch a
        // fast mover on an edge it would have cleared, which shows on a big one.
        if (freeBody && body->getNbShapes() == 1)
        {
            // At the actor's own orientation this would be a world AABB, wide for
            // a tilted body, so measure the shape unrotated.
            PxShape* shape = nullptr;
            body->getShapes(&shape, 1);
            const PxVec3 half = PxGeometryQuery::getWorldBounds(
                shape->getGeometry().any(), PxTransform(PxIdentity), 1.0f).getExtents();

            if (half.minElement() < 0.15f)
                body->is<PxRigidDynamic>()->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_SPECULATIVE_CCD, true);
        }
    }
}

void PhysicsSystem::onEntityRemoved(anax::Entity& entity)
{
    // Every type, trimesh movers included, and BEFORE the release: PhysX only
    // detaches a released actor's joints, it never frees them. See
    // ConstraintManager.h.
    ConstraintManager::get().forgetActor(
        reinterpret_cast<PxRigidActor*>(entity.getComponent<PhysicsComponent>().actor));

    // No actor for PCT_PLANE: onEntityAdded only logs it as unimplemented.
    if (entity.getComponent<PhysicsComponent>().type != PCT_TRIANGLE &&
        entity.getComponent<PhysicsComponent>().actor) {
        // Before release: a new actor can reuse the address.
        Buoyancy::forget(entity.getComponent<PhysicsComponent>().actor);
        CharacterInteraction::forgetPassable(entity.getComponent<PhysicsComponent>().actor);
        PhysicsManager::Get()->scene()->removeActor(*entity.getComponent<PhysicsComponent>().actor);
		entity.getComponent<PhysicsComponent>().actor->release();
    }
}

void PhysicsSystem::init()
{
	m_defaultMaterial = PhysicsManager::Get()->getDefaultMaterial();
	
    WorldManager::Get()->world()->refresh();
}

void PhysicsSystem::update(float dt)
{
    // Wave clock. dt is MILLISECONDS and already time-scaled.
    Buoyancy::advance(dt * 0.001f);

    const auto& waterZones = WorldManager::Get()->gameplaySystem()->waterZones();

    auto& entities = getEntities();
    for (auto& entity : entities) 
	{
        if (entity.getComponent<PhysicsComponent>().type != PHYSICS_COLLIDER_TYPE::PCT_TRIANGLE &&
            entity.getComponent<PhysicsComponent>().type != PHYSICS_COLLIDER_TYPE::PCT_CONVEX) 
		{
			auto& physics = entity.getComponent<PhysicsComponent>();

        	auto& actor = physics.actor;

			// PCT_PLANE never builds an actor (unimplemented, see onEntityAdded).
			if (!actor)
				continue;

			if (!physics.active)
			{ 
				physics.actor->setActorFlag(PxActorFlag::eDISABLE_SIMULATION, true);
				continue; 
			}
			else
			{
				physics.actor->setActorFlag(PxActorFlag::eDISABLE_SIMULATION, false);
			}

            if (actor->isSleeping())
            {
                // Moving water wakes a body asleep at the surface; Buoyancy
                // leaves every other sleeper alone.
                if (!physics.kinematic)
                    Buoyancy::apply(*actor, waterZones);
                continue;
            }

            PxU32 nShapes = actor->getNbShapes();
            PxShape** shapes = new PxShape *[nShapes];
            actor->getShapes(shapes, nShapes);

            PxFilterData filterData;

            while (nShapes--) 
			{
                // NOTE: Move this possibly for optimization
                filterData.word0 = RAYCAST_HIT_GROUP::RHG_DYNAMIC;
                shapes[nShapes]->setQueryFilterData(filterData);

                PxGeometryType::Enum type = shapes[nShapes]->getGeometryType();

                switch (type) {
                    case PxGeometryType::ePLANE:
                    {
                        //PxTransform pT = PxShapeExt::getGlobalPose(*shapes[nShapes],
                        //                                           *actor);

                        ////PxPlaneGeometry bg; // Is this neccesary?
                        ////shapes[nShapes]->getPlaneGeometry(bg); <-

                        //auto& transform = entity.getComponent<TransformComponent>();
                        //transform.position = vector3df(pT.p.x, pT.p.y, pT.p.z);
                        //transform.rotation = math::quaternionToEuler(pT.q);
                    }
                        break;
                    case PxGeometryType::eBOX:
                    case PxGeometryType::eSPHERE:
                    {
                        // The ACTOR pose, not the shape's. They differ by
                        // PhysicsComponent::colliderOffset, and reading the
                        // shape would plant the entity -- and its mesh -- at the
                        // collider instead of at its own origin, then offset it
                        // again on the next frame. Identical for the centred
                        // colliders that are the default, which is why the shape
                        // pose read correctly for as long as it did.
                        PxTransform pT = actor->getGlobalPose();

                        auto& transform = entity.getComponent<TransformComponent>();
                        transform.setPosition(vector3df(pT.p.x, pT.p.y, pT.p.z));
                        transform.setRotation(Math::QuaternionToEuler(pT.q));
                    }
                        break;
                    case PxGeometryType::eCAPSULE:
                    {
                        // Use actor pose directly — shape has a local rotation offset for upright orientation
                        // and we don't want that baked into the entity's Euler angles
                        PxTransform pT = actor->getGlobalPose();

                        auto& transform = entity.getComponent<TransformComponent>();
                        transform.setPosition(vector3df(pT.p.x, pT.p.y, pT.p.z));
                        transform.setRotation(Math::QuaternionToEuler(pT.q));
                    }
                        break;
                    case PxGeometryType::eCONVEXMESH:
                    {
						//PxTransform pT = PxShapeExt::getGlobalPose(*shapes[nShapes],
						//	*actor);

						////PxBoxGeometry bg; // Is this neccesary?
						////shapes[nShapes]->getBoxGeometry(bg); <-

						//auto& transform = entity.getComponent<TransformComponent>();
                        //transform.setPosition(vector3df(pT.p.x, pT.p.y, pT.p.z));
                        //transform.setRotation(math::quaternionToEuler(pT.q));
                    }
                        break;
                    default:
                        break;
                }
            }

            delete[] shapes;
            shapes = nullptr;

			// Archimedes at sample points -- lift follows the actor's own volume
			// (so density decides float or sink) and acts where the water is, so
			// tilted bodies right themselves. Replaced a flat 80-unit push at the
			// centre plus a permanent setLinearDamping(1.0), which floated only
			// the lightest props and bobbed them forever. See Buoyancy.h.
			if (!physics.kinematic)
			{
				const Buoyancy::Result water = Buoyancy::apply(*actor, waterZones);
				if (water.entered)
					splashBody(water);
			}
        }
    }

    //for (auto& l : m_raycastListeners)
    //{
    //	if (m_raycastData.block.actor && hasRaycasted)
    //	{
    //		if ()
    //		{
    //			l->onRaycastHit(game, &m_raycastData);
    //			hasRaycasted = false;
    //		}
    //	}
    //}
}

void PhysicsSystem::cleanup()
{
    
}

void PhysicsSystem::applyForce(std::string name, PxVec3 force)
{
    auto& entities = getEntities();

    for (auto& entity : entities) {
        auto actor = entity.getComponent<PhysicsComponent>().actor;
		if (actor) {
			const char* actorName = actor->getName();
			if (actorName && std::string(actorName) == name) { actor->addForce(force); }
		}
    }
}

// ---- Kinematic movers ------------------------------------------------------
// A kinematic body is driven entirely from outside the solver: a script (or a
// behaviour) names where it should be and PhysX sweeps it there, pushing
// whatever is in the way. The entity transform then follows the ACTOR, not the
// other way round -- writing tc.position on a physics entity is overwritten by
// the readback in update().
//
// Addressed by entity, not by actor name. Actor names come from
// DescriptorComponent::name and nothing makes those unique: place two
// door_wooden_old entities in a scene and a name lookup moves whichever one the
// system happens to list first. The entity already holds its actor pointer.

namespace
{
    // The pose the entity transform should read after the actor has been told to
    // move. Normally the actor pose itself; see the comment in applyPoseToTransform.
    void applyPoseToTransform(anax::Entity& entity, const PxTransform& pose)
    {
        // The ACTOR pose, never the shape's: with a non-zero colliderOffset the
        // shape sits away from the origin, and writing its pose here would walk
        // the entity (and its mesh) off by the offset on every call. For a
        // centred collider the two are identical, which is why reading the shape
        // ever worked.
        auto& transform = entity.getComponent<TransformComponent>();
        transform.setPosition(vector3df(pose.p.x, pose.p.y, pose.p.z));
        transform.setRotation(Math::QuaternionToEuler(pose.q));
    }
}

vector3df PhysicsSystem::getKinematicActorPosition(anax::Entity& entity)
{
    if (!entity.isValid() || !entity.hasComponent<PhysicsComponent>())
        return vector3df();

    auto* actor = entity.getComponent<PhysicsComponent>().actor;
    if (!actor)
        return vector3df();

    PxTransform t;
    if (actor->getKinematicTarget(t))
        return vector3df(t.p.x, t.p.y, t.p.z);

    // Not kinematic, or kinematic with no target set yet: the current pose is
    // the honest answer, and is what the target would be.
    const PxTransform p = actor->getGlobalPose();
    return vector3df(p.p.x, p.p.y, p.p.z);
}

vector3df PhysicsSystem::getKinematicActorRotation(anax::Entity& entity)
{
    if (!entity.isValid() || !entity.hasComponent<PhysicsComponent>())
        return vector3df();

    auto* actor = entity.getComponent<PhysicsComponent>().actor;
    if (!actor)
        return vector3df();

    PxTransform t;
    if (!actor->getKinematicTarget(t))
        t = actor->getGlobalPose();

    return Math::QuaternionToEuler(t.q);
}

// False when there is nothing to drive: no actor, or a body the solver owns.
// The caller reports that -- the bindings do it through logScriptIdError, which
// a per-frame update() needs and this system has no business knowing about.
bool PhysicsSystem::setKinematicActorPose(anax::Entity& entity, vector3df position, vector3df rotation)
{
    if (!entity.isValid() || !entity.hasComponent<PhysicsComponent>())
        return false;

    auto& pc = entity.getComponent<PhysicsComponent>();
    if (!pc.actor || !pc.kinematic)
        return false;

    const PxTransform target(PxVec3(position.X, position.Y, position.Z),
                             Math::EulerToQuaternion(rotation));

    pc.actor->setKinematicTarget(target);

    // The caller reads the transform back in the same frame -- a door script
    // asks where its leaf is to decide the next step -- so push it now instead
    // of waiting for the next update(). PhysX has not simulated yet, but a
    // kinematic target IS the pose: nothing can refuse it.
    applyPoseToTransform(entity, target);

    return true;
}

bool PhysicsSystem::setKinematicActorPosition(anax::Entity& entity, vector3df position)
{
    return setKinematicActorPose(entity, position, getKinematicActorRotation(entity));
}

void CCTSubsystem::onEntityAdded(anax::Entity& entity)
{
    entity.getComponent<CCTComponent>().controller = PhysicsManager::Get()->createCCT(m_capsuleDesc);

    // Contact events: the capsule names its entity but does not report itself
    // -- a prop that hits it reports for both, and walking into walls is not an
    // impact. Kinematic, so it always reads as infinite mass.
    if (auto* cct = entity.getComponent<CCTComponent>().controller)
        ImpactEvents::tagActor(cct->getActor(), BodyKind::CHARACTER,
                               static_cast<int>(entity.getComponent<DescriptorComponent>().id), 0u);

    auto pos = entity.getComponent<TransformComponent>().getPosition();

    // Position CCT foot at ground level
    // PhysX capsule controller position is at: foot + radius + (height / 2)
    float cctCenterHeight = m_capsuleDesc.radius + (m_capsuleDesc.height / 2.0f);
    entity.getComponent<CCTComponent>().controller->setPosition(PxExtendedVec3(pos.X, pos.Y + cctCenterHeight, pos.Z));

    // Create an invisible hitbox node so Irrlicht raycasts can hit the player.
    // The PhysX CCT capsule is not an Irrlicht node so getSceneNodeAndCollisionPointFromRay
    // would miss it entirely without this. We keep isVisible()==true (required for raycast
    // traversal) but zero out vertex alpha so nothing is drawn to the framebuffer.
    auto* smgr = RenderManager::Get()->sceneManager();
    auto* node = smgr->addCubeSceneNode(1.0f);

    node->setID(entity.getComponent<DescriptorComponent>().id);

    float totalH   = m_capsuleDesc.height + 2.0f * m_capsuleDesc.radius;
    float diameter = 2.0f * m_capsuleDesc.radius;
    node->setScale(vector3df(diameter, totalH, diameter));
    node->setPosition(pos + vector3df(0.0f, cctCenterHeight, 0.0f));

    // Alpha=0 transparent material — node is visible to the scene graph but writes nothing
    for (u32 b = 0; b < node->getMesh()->getMeshBufferCount(); b++)
    {
        auto* buf   = node->getMesh()->getMeshBuffer(b);
        auto* verts = static_cast<video::S3DVertex*>(buf->getVertices());
        for (u32 v = 0; v < buf->getVertexCount(); v++)
            verts[v].Color = video::SColor(0, 0, 0, 0);
        buf->setDirty(scene::EBT_VERTEX);
    }
    node->setMaterialType(video::EMT_TRANSPARENT_VERTEX_ALPHA);
    node->setMaterialFlag(video::EMF_ZWRITE_ENABLE, false);
    node->setMaterialFlag(video::EMF_LIGHTING, false);

    auto* selector = smgr->createTriangleSelectorFromBoundingBox(node);
    node->setTriangleSelector(selector);
    selector->drop();

    entity.getComponent<CCTComponent>().hitboxNode = node;
}

void CCTSubsystem::onEntityRemoved(anax::Entity& entity)
{
    auto& cctc = entity.getComponent<CCTComponent>();
    if (cctc.hitboxNode)
    {
        cctc.hitboxNode->remove();
        cctc.hitboxNode = nullptr;
    }
    cctc.controller->release();
}

void CCTSubsystem::init(PxScene* scene)
{
    m_capsuleDesc.height = 1.75f;
    m_capsuleDesc.radius = 0.3f;
    m_capsuleDesc.scaleCoeff = 0.8f;
    m_capsuleDesc.volumeGrowth = 1.5f;
    m_capsuleDesc.density = 10.0f;
    m_capsuleDesc.slopeLimit = 0.37f;
    m_capsuleDesc.stepOffset = 0.5f;
    m_capsuleDesc.contactOffset = 0.1f;        // Position interpolation now hides jitter
    m_capsuleDesc.invisibleWallHeight = 0.0f;
    m_capsuleDesc.maxJumpHeight = 0.0f;
    m_capsuleDesc.material = PhysicsManager::Get()->getDefaultMaterial();

    // Pushing props and riding floating ones. Both callbacks are shared by every
    // controller built from this desc; see Engine/Physics/CharacterInteraction.h.
    m_capsuleDesc.reportCallback   = CharacterInteraction::hitReport();
    m_capsuleDesc.behaviorCallback = CharacterInteraction::behaviorCallback();
}

void CCTSubsystem::update(float dt)
{
    /*PxControllerFilters filters;

    auto& entities = getEntities();

    for (auto& entity : entities) 
    {
        auto controller = entity.getComponent<CCTComponent>().controller;
		
        auto collisionFlags = controller->move(
                entity.getComponent<CCTComponent>().displacement,
                0.1f,
                dt,
                filters);

        entity.getComponent<TransformComponent>().setPosition(vector3df(
            static_cast<float>(controller->getPosition().x),
			static_cast<float>(controller->getPosition().y),
			static_cast<float>(controller->getPosition().z)));
    }*/
}

void CCTSubsystem::cleanup()
{
   
}
