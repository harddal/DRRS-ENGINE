// ENGINE FORK #9 - switches and counters for software skinning.
// Free functions rather than virtuals, so no interface vtable changes and a
// stale engine object cannot mis-dispatch (same approach as patch #8).

#ifndef __I_SKINNING_OPTIONS_H_INCLUDED__
#define __I_SKINNING_OPTIONS_H_INCLUDED__

#include "irrTypes.h"

namespace irr
{
namespace scene
{
	//! Per-node skinned vertex copies (default on). A node skins into its own
	//! buffers and re-skins only when its joint matrices change, so every pass
	//! after the first in a frame (OnAnimate, render, prepass, shadows) reuses
	//! the result and its vertex VBO. Off = upstream behaviour: every call
	//! re-skins the shared mesh.
	void setSkinNodeCache(bool on);
	bool getSkinNodeCache();

	struct SSkinStats
	{
		u32 calls;      //!< getMeshForCurrentFrame() calls on skinned meshes
		u32 skins;      //!< of those, how many skinned vertices
		u32 hits;       //!< of those, how many reused the node's last skin
		u32 vertices;   //!< vertices written by those skins
		u32 rebuilds;   //!< node copies created or recreated
	};

	//! Counters since the last call; resets them.
	SSkinStats takeSkinStats();

} // end namespace scene
} // end namespace irr

#endif
