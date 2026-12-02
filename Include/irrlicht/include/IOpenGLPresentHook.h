// PATCH #8 (engine fork, 2026-11): let the application own presentation of the
// OpenGL driver's window image. See PATCHES.md.
//
// Free functions rather than IVideoDriver virtuals so the interface vtable is
// unchanged. Both return false (and do nothing) for a non-OpenGL driver.
#ifndef __I_OPENGL_PRESENT_HOOK_H_INCLUDED__
#define __I_OPENGL_PRESENT_HOOK_H_INCLUDED__

#include "IrrCompileConfig.h"
#include "irrTypes.h"

namespace irr
{
namespace video
{
	class IVideoDriver;

	//! Called by endScene() after glFlush() INSTEAD of SwapBuffers. Returns endScene()'s result.
	typedef bool (*OpenGLPresentFn)(void* user);

	//! Make an application FBO stand in for the window: every internal bind of
	//! framebuffer 0 (setRenderTarget(0), RTT unbind) binds `fbo` instead, and the
	//! window draw/read buffer becomes GL_COLOR_ATTACHMENT0. Pass 0 to restore.
	IRRLICHT_API bool setOpenGLWindowFramebuffer(IVideoDriver* driver, u32 fbo);

	//! Install (or clear, with fn = 0) the endScene() present callback.
	IRRLICHT_API bool setOpenGLPresentHook(IVideoDriver* driver, OpenGLPresentFn fn, void* user);

} // end namespace video
} // end namespace irr

#endif
