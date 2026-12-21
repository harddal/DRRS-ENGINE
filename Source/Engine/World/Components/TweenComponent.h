#pragma once

#include <anax/anax.hpp>
#include <irrlicht.h>

#include "cereal/cereal.hpp"

struct TweenComponent : anax::Component
{
    // Serialized — configure in .ent file
    int  movingBufferIndex = 1;            // which mesh buffer is the moving part
    irr::core::vector3df startPosition;    // local position when inactive (default: origin)
    irr::core::vector3df startRotation;    // local rotation when inactive (default: none)
    irr::core::vector3df targetPosition;   // local position when active (e.g. button push-in)
    irr::core::vector3df targetRotation;   // local rotation when active (e.g. switch flip)

    // Local point the moving part turns about, in the model's own space.
    //
    // A scene node turns about its own origin, and a glTF buffer comes in with
    // its node transform baked into the vertices — so that origin is the whole
    // model's origin, never the part's hinge. Rotating a lever handle without
    // this swings it around the mounting plate's centre instead of the pin it
    // is bolted to. Zero (the default) keeps the old behaviour and costs
    // nothing: a pure translation tween never needs it.
    irr::core::vector3df pivot;

    float speed = 5.0f;                    // lerp speed (higher = snappier)

    // Runtime — not serialized
    irr::scene::ISceneNode* movingNode = nullptr;
    float t      = 0.0f;
    bool  active = false;

    template <class Archive>
    void serialize(Archive& archive)
    {
        archive(CEREAL_NVP(movingBufferIndex));

        // Each group is optional on load so a level authored before the field
        // existed still opens — same pattern as MeshComponent. Saving always
        // writes them all.
        try { archive(CEREAL_NVP(startPosition.X),  CEREAL_NVP(startPosition.Y),  CEREAL_NVP(startPosition.Z));  } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(startRotation.X),  CEREAL_NVP(startRotation.Y),  CEREAL_NVP(startRotation.Z));  } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(targetPosition.X), CEREAL_NVP(targetPosition.Y), CEREAL_NVP(targetPosition.Z)); } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(targetRotation.X), CEREAL_NVP(targetRotation.Y), CEREAL_NVP(targetRotation.Z)); } catch (cereal::Exception&) {}
        try { archive(CEREAL_NVP(pivot.X),          CEREAL_NVP(pivot.Y),          CEREAL_NVP(pivot.Z));          } catch (cereal::Exception&) {}

        archive(CEREAL_NVP(speed));
    }
};
