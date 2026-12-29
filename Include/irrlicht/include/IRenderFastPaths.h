// ENGINE FORK #12 / #13 - application node culling and the GLSL uniform cache.
// Free functions rather than virtuals, so no interface vtable changes and a
// stale engine object cannot mis-dispatch (same approach as patches #8 and #9).

#ifndef __I_RENDER_FAST_PATHS_H_INCLUDED__
#define __I_RENDER_FAST_PATHS_H_INCLUDED__

#include "irrTypes.h"

namespace irr
{
namespace scene
{
	class ISceneNode;

	//! Extra test run by ISceneManager::isCulled() on nodes that pass their own
	//! automatic culling. Return true to skip the node. Applies to EVERY scene
	//! manager, so install it only around the drawAll() it is meant for. 0 = none.
	typedef bool (*FNodeCullHook)(const ISceneNode* node, void* user);
	void setNodeCullHook(FNodeCullHook hook, void* user);

} // end namespace scene

namespace video
{
	//! GLSL uniforms (default on): locations are looked up once, at link time, and
	//! a value the program already holds is not sent again. Off = upstream
	//! behaviour: glGetUniformLocation + glUniform on every call of every draw.
	void setUniformCache(bool on);
	bool getUniformCache();

} // end namespace video
} // end namespace irr

#endif
