#include "Engine/World/Systems/ClothSystem.h"

#include "Engine/Physics/Cloth/ClothManager.h"
#include "Engine/World/Components/RenderComponent.h"

irr::core::matrix4 ClothSystem::entityFrame(const TransformComponent& tc)
{
	// The COMPONENT is the truth (TransformSystem copies it to the node), and
	// for an unparented entity it is already world space. The node's absolute
	// transform lags it: a freshly spawned entity's node still sits at the
	// origin until TransformSystem runs and Irrlicht recomputes absolutes, and
	// a cloth built from that, then pinned to the real position a frame later,
	// gets yanked across the level. (Caught by engine/top_edge_on_entity.)
	irr::core::vector3df pos = tc.position;
	irr::core::vector3df rot = tc.rotation;

	// A child's component values are relative to its parent: only the node
	// knows the world frame. Refresh it first rather than trust last frame's.
	if (tc.isChild && tc.node)
	{
		tc.node->updateAbsolutePosition();
		const irr::core::matrix4& m = tc.node->getAbsoluteTransformation();
		pos = m.getTranslation();
		rot = m.getRotationDegrees();
	}

	irr::core::matrix4 frame;
	frame.setRotationDegrees(rot);
	frame.setTranslation(pos);
	return frame;
}

void ClothSystem::onEntityAdded(anax::Entity& entity)
{
	// An entity built by copying another must not inherit its instance.
	auto& cc = entity.getComponent<ClothComponent>();
	cc.instanceId      = 0;
	cc.builtSimulating = false;
}

void ClothSystem::onEntityRemoved(anax::Entity& entity)
{
	auto& cc = entity.getComponent<ClothComponent>();
	if (cc.instanceId != 0)
		ClothManager::get().remove(cc.instanceId);
	cc.instanceId = 0;
}

void ClothSystem::reconcile(bool simulating)
{
	ClothManager& cm = ClothManager::get();

	for (auto& entity : getEntities())
	{
		auto& cc = entity.getComponent<ClothComponent>();
		auto& tc = entity.getComponent<TransformComponent>();

		cc.def.sanitize();
		const irr::core::matrix4 frame = entityFrame(tc);

		ClothInstance* inst = cc.instanceId ? cm.find(cc.instanceId) : nullptr;

		bool rebuild = (inst == nullptr) || !cc.def.sameTopology(cc.appliedDef);

		// Not simulating (editor, preview off): show the authored REST shape,
		// wherever the entity is now. A cloth left in whatever shape the
		// preview last stepped it to would misrepresent what the level starts
		// with.
		if (!simulating && inst && (cc.builtSimulating || !frame.equals(cc.builtFrame, 1.0e-5f) ||
		                            cm.anchorsMoved(cc.instanceId)))
			rebuild = true;

		if (rebuild)
		{
			if (cc.instanceId != 0)
				cm.remove(cc.instanceId);

			cc.instanceId      = cm.spawn(cc.def, frame, /*console*/ false);
			cc.appliedDef      = cc.def;
			cc.builtFrame      = frame;
			cc.builtSimulating = false;
			inst = cc.instanceId ? cm.find(cc.instanceId) : nullptr;
			if (!inst)
				continue;
		}
		else if (cc.def != cc.appliedDef)
		{
			cm.applyDef(cc.instanceId, cc.def);
			cc.appliedDef = cc.def;
		}

		// Pins ride the entity: built-frame -> current-frame.
		irr::core::matrix4 inverseBuilt;
		if (cc.builtFrame.getInverse(inverseBuilt))
			inst->setPinTransform(frame * inverseBuilt);

		if (simulating)
			cc.builtSimulating = true;

		bool visible = true;
		if (entity.hasComponent<RenderComponent>())
			visible = entity.getComponent<RenderComponent>().isVisible;
		cm.setVisible(cc.instanceId, visible);
	}
}
