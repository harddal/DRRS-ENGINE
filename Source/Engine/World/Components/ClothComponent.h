#pragma once

#include <cstdint>

#include <anax/Component.hpp>
#include <cereal/cereal.hpp>
#include <irrlicht.h>

#include "Engine/Physics/Cloth/ClothDef.h"

// A simulated cloth placed in the level (To Do Lists/cloth_solver_plan.md).
// The component only DESCRIBES the cloth; ClothManager owns the live instance
// and its mesh, and ClothSystem reconciles the two every rendered frame (spawn,
// rebuild after an edit, follow the transform, heal after a scene clear).
//
// The cloth hangs from the entity: the top edge is centred on the entity's
// position and runs along its local X axis (see ClothDef). Moving the entity
// moves the pins; the rest of the sheet follows physically.
struct ClothComponent : anax::Component
{
	// ---- Serialized -----------------------------------------------------------
	ClothDef def;

	// ---- Runtime (not serialized; owned by ClothSystem) ------------------------
	uint32_t instanceId = 0;     // ClothManager id, 0 = none
	ClothDef appliedDef;         // def the live instance was built / last updated from
	irr::core::matrix4 builtFrame;      // entity frame (rotation + translation) at build
	bool     builtSimulating = false;   // instance has been stepped since it was built

	template <class Archive>
	void serialize(Archive& archive)
	{
		def.serializeFields(archive);
	}
};
