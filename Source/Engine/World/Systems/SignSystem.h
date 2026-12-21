#pragma once

#include <anax/anax.hpp>
#include <irrlicht.h>

#include "Engine/World/Components.h"

// Keeps each sign entity's generated text node in step with its SignComponent.
//
// A reconcile pass rather than event-driven: the mesh node a sign hangs its
// text off is created by RenderSystem, which may run after this system's
// onEntityAdded, and the entity's scale can be changed by the editor, a script
// or a load with no notification of any kind. Polling a handful of floats per
// sign per frame is cheaper than the bookkeeping that would avoid it.
//
// Runs in the EDITOR as well as in game: a sign whose text only appears on Play
// is useless to author with.
class SignSystem
	: public anax::System<anax::Requires<DescriptorComponent, TransformComponent, MeshComponent, SignComponent>>
{
public:
	void onEntityAdded(anax::Entity& entity) override;
	void onEntityRemoved(anax::Entity& entity) override;

	void update();
};
