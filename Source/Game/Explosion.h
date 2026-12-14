#pragma once
#include "Engine/Types.h"
#include <irrlicht.h>

// One explosive blast in the world: sound, fireball, cloth, a scorch mark on
// the ground under it, falloff splash damage with blast context, a physics
// shove, and camera shake if the player is close.
//
// Shared by everything that goes off as a charge rather than a weapon round --
// the suicide cultist and the player's thrown dynamite -- so a stick of
// dynamite hits exactly as hard, and reads exactly the same, whoever lit it.
//
// The damage carries DamageContext::fromBlast, which is what sets
// DamageReceiverComponent::receivedExplosive: a bomber caught in it cooks off
// instead of just dying.
namespace Explosion
{
    struct Params
    {
        irr::core::vector3df epicentre;
        float    radius   = 4.0f;    // damage, force and cloth all stop here
        int      damage   = 75;      // at the centre, linear falloff to the edge
        float    force    = 900.0f;  // impulse at the centre, same falloff
        entityid ignoreId = _entity_null_value;   // spared entirely (the bomber himself)
    };

    void blast(const Params& p);
}
