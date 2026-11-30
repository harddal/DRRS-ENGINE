#pragma once

#include "Engine/Physics/Ragdoll/RagdollInstance.h"
#include "Engine/World/Systems/RagdollSystem.h"
#include "Game/Components/DamageReceiverComponent.h"

// The game's damage, in the ragdoll's terms. The engine never sees a
// DamageContext; this is the one place the two meet.
//
// Impulse is proportional to the damage, scaled by the 'ragdoll_impulse' and
// 'ragdoll_blast_impulse' console knobs. An invalid context (a script kill, a
// console 'damage') produces an invalid hit, and the body simply falls.
inline RagdollHit ragdollHitFromDamage(const DamageContext& ctx, float damage)
{
    RagdollHit hit;
    if (!ctx.valid || damage <= 0.0f)
        return hit;

    hit.valid     = true;
    hit.point     = ctx.point;
    hit.direction = ctx.direction;
    hit.explosive = ctx.explosive;
    hit.impulse   = damage * (ctx.explosive ? RagdollSystem::blastImpulseScale
                                            : RagdollSystem::hitImpulseScale);
    return hit;
}
