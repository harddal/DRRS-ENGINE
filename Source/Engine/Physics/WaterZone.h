#pragma once

#include <vector3d.h>

// One body of water as gameplay sees it: an upright world-space box, and the
// current flowing through it (WaterComponent::currentVelocity()). GameplaySystem
// rebuilds the list every game tick; swimming, buoyancy and ballistics read it.
struct WaterZone
{
	irr::core::vector3df first;    // min corner
	irr::core::vector3df second;   // max corner; second.Y is the still surface
	irr::core::vector3df flow;     // units/sec, horizontal; zero in still water
};
