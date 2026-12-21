#pragma once

#include <string>

#include "anax/Component.hpp"

#include "cereal/cereal.hpp"
#include "cereal/types/string.hpp"

struct InteractionComponent : anax::Component
{
	// Set by the player's use ray, consumed by GameplaySystem as onInteraction.
	bool interact = false;

	// What the crosshair offers to do, in place of the stock "Interact". A door
	// says Open, Close or Locked depending on its state, which is the only
	// feedback a locked door has: there is no message system to say it in, and
	// without this the prompt invites a use that does nothing.
	//
	// Scripts write it through interaction::prompt(). Empty means "Interact",
	// so nothing that does not set it changes.
	std::string prompt;

	template <class Archive>
	void serialize(Archive& archive)
	{
		// The component used to serialize nothing at all, so every .ent written
		// before this holds an empty <value0/>: the lookup throws and the
		// default stands.
		try { archive(CEREAL_NVP(prompt)); } catch (cereal::Exception&) {}
	}
};
