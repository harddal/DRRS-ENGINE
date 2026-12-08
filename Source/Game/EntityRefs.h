#pragma once

#include <functional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <anax/Entity.hpp>

#include "Engine/Types.h"

struct Brush;

// The ONE list of every field that names another entity.
//
// Entities link to each other by DescriptorComponent::name, and those links live
// in half a dozen components plus brushes. Before this existed, three places each
// kept their own copy of "which fields are links" -- the rename prompt, the paste
// remap and the F8 link arrows -- and they disagreed (paste only followed
// constraint ends, so a pasted button stayed wired to the ORIGINAL door).
//
// Anything that needs to find, rename or remap links goes through here. A new
// by-name field is registered in forEachRef() and every consumer picks it up.
// See "To Do Lists/prefab_system_plan.md" section 1.1 for the field table.
namespace EntityRefs
{
	enum class Category
	{
		LOGIC_RECEIVER,      // LogicComponent::receiver                 (list)
		ZONE_DETECT,         // TriggerZoneComponent::entity             (single, "null" = empty)
		ZONE_TRIGGERED,      // TriggerZoneComponent::triggered_entity   (list,   "null" = empty)
		CONSTRAINT_ATTACH,   // ConstraintComponent::attachA / attachB   (single)
		CONSTRAINT_RECEIVER, // ConstraintComponent::receiver, OnBreak   (list)
		CLOTH_ANCHOR,        // ClothComponent::def.anchorA / anchorB    (single)
		BEHAVIOR,            // behaviour props typed ENTITY / ENTITY_LIST
		BRUSH_RECEIVER,      // Brush::receiver                          (list)
		BRUSH_OWNER          // Brush::owner -- READ-ONLY, see below
	};

	// One by-name reference field.
	//
	// Reached through get/set rather than a std::string*, because a behaviour's
	// properties have no addressable string in the editor: BehaviorSystem only
	// builds the behaviour object in game mode, so there the value lives inside
	// BehaviorComponent's "key=val|key=val" blob.
	//
	// Valid only for the duration of the forEachRef callback -- the accessors
	// capture references into the component.
	struct Ref
	{
		Category    category;
		bool        isList;     // comma-separated list vs a single name
		bool        trimTokens; // list tokens are trimmed at resolve time (behaviour lists)
		bool        readOnly;   // listed for display, never rewritten
		std::string label;
		std::function<std::string()>            get;
		std::function<void(const std::string&)> set;
	};

	using RefVisitor = std::function<void(Ref&)>;
	using NameMap    = std::unordered_map<std::string, std::string>;

	// Every reference field on an entity, in a fixed order.
	void forEachRef(anax::Entity& entity, const RefVisitor& fn);

	// Brush::owner is listed READ-ONLY: the mover's mesh is cached under
	// moverMeshName(owner), so renaming it is a mesh re-register, not a string
	// edit. Renaming a mover entity breaks its brushes (pre-existing).
	void forEachBrushRef(Brush& brush, const RefVisitor& fn);

	// Target names, with empty tokens and the "null" sentinel dropped. Trimmed
	// where the runtime trims (behaviour lists); untrimmed elsewhere, matching
	// LogicLinks::splitNameList.
	std::vector<std::string> targets(const Ref& ref);

	// Rewrites each token found in 'renames'. Returns how many tokens matched
	// (counted whether or not 'apply' is set). Read-only refs return 0.
	int rewrite(Ref& ref, const NameMap& renames, bool apply);

	// Every reference to 'from' on every entity and brush. Counts, or rewrites.
	int renameEverywhere(const std::string& from, const std::string& to, bool apply);

	// Names of entities in 'group' that some reference in 'group' points at.
	std::set<std::string> referencedWithin(const std::vector<entityid>& group);

	// Renames the members of 'group' whose name is a key in 'renames', and
	// rewrites the references held BY the group's members. References held by
	// entities outside the group are left alone. Returns the reference count rewritten.
	int applyGroupRenames(const std::vector<entityid>& group, const NameMap& renames);

	// 'base' if no entity has it and it is not reserved, else stem_N.
	// "crate_3" has stem "crate", so the next free one is crate_4, not crate_3_2.
	// 'reserved' covers names chosen earlier in the same batch but not yet applied.
	std::string uniqueEntityName(const std::string& base, const std::set<std::string>& reserved = {});
}
