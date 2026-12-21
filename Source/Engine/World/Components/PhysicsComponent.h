#pragma once

#include <string>

#include <anax/Component.hpp>
#include <PxPhysicsAPI.h>
#include <cereal/cereal.hpp>

enum PHYSICS_COLLIDER_TYPE
{
    PCT_PLANE,
    PCT_BOX,
    PCT_SPHERE,
    PCT_CAPSULE,
    PCT_CONVEX,
    PCT_TRIANGLE
};

struct PhysXActorUserData
{
    int id = 0;
};

struct PhysicsComponent : anax::Component
{
    bool active, kinematic;

    PHYSICS_COLLIDER_TYPE type;

    physx::PxReal density;
    physx::PxTransform* transform;
    physx::PxVec3* dimensions;
    physx::PxRigidDynamic* actor;

	// DEPRECATED
    std::string collisionMesh;

    physx::PxTriangleMesh* triMesh;
    physx::PxShape* triMeshShape;

    // Where the collider sits relative to the entity's origin, in ENTITY-LOCAL
    // space (the shape's local pose). Zero centres it on the origin, which is
    // right whenever the mesh is centred there too -- so every existing entity
    // is unaffected.
    //
    // It exists for the meshes that are NOT centred on their origin, and a door
    // leaf is the reason: it has to be modelled with its origin AT THE HINGE so
    // it can swing about it, which leaves the leaf occupying [0 .. width] on one
    // side. A box centred on the hinge would block half the open doorway and
    // leave half the shut door walk-through-able; offsetting it half a leaf
    // along local X puts it back over the geometry.
    //
    // BOX, SPHERE and CAPSULE only. PCT_CONVEX/PCT_TRIANGLE cook the real mesh,
    // so they are already where the geometry is.
    physx::PxVec3 colliderOffset;

    template <class Archive>
    void serialize(Archive& archive)
    {
        archive(CEREAL_NVP(type), CEREAL_NVP(active), CEREAL_NVP(kinematic), CEREAL_NVP(collisionMesh), CEREAL_NVP(density));

        // Added with swinging doors; a file written before it simply lacks the
        // keys and keeps the constructor's zero. Saved as three scalars rather
        // than a PxVec3 so cereal needs no external serializer for a PhysX type.
        try
        {
            archive(cereal::make_nvp("colliderOffset.X", colliderOffset.x),
                    cereal::make_nvp("colliderOffset.Y", colliderOffset.y),
                    cereal::make_nvp("colliderOffset.Z", colliderOffset.z));
        }
        catch (cereal::Exception&) {}
    }

    PhysicsComponent() : active(true), kinematic(false), type(PCT_BOX), density(1.0f), transform(nullptr), dimensions(nullptr), actor(nullptr), triMesh(nullptr), triMeshShape(nullptr),
                         colliderOffset(0.0f, 0.0f, 0.0f) {}

    ~PhysicsComponent()
    {
        delete transform;
        delete dimensions;

        transform = nullptr;
        dimensions = nullptr;
    }
};
