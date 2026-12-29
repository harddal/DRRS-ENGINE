# Engine-specific patches to vendored Irrlicht 1.8.5

Divergences from upstream Irrlicht 1.8.5, kept deliberately small and marked
with `ENGINE FORK` comments at each site.

---

## READ FIRST — rebuilding Irrlicht after editing anything here

**`Game Engine.vcxproj` compiles ZERO Irrlicht sources.** It statically links
(`_IRR_STATIC_LIB_`) a prebuilt `Irrlicht.lib` produced by a **separate solution**
that is not part of `GameEngine.sln` and has no `ProjectReference` pointing at it.

**Editing a file in this directory and rebuilding the engine changes nothing.**
The patch must be compiled into the archive first:

```
MSBuild "Include\irrlicht\source\Irrlicht\Irrlicht9.0.sln" -t:Build -p:Configuration=Release -p:Platform=x64
MSBuild "Include\irrlicht\source\Irrlicht\Irrlicht9.0.sln" -t:Build -p:Configuration=Debug   -p:Platform=x64
```

Then rebuild the engine normally — MSBuild tracks the `.lib` as a link input and
relinks even though no symbol changed.

Config mapping (also declared as `$(IrrConfig)` in `Game Engine.vcxproj`):

| Engine configuration | Irrlicht configuration | Links |
|---|---|---|
| `RelWithDebInfo\|x64` | `Release\|x64` | `x64\Release\Irrlicht.lib` |
| `Release\|x64` | `Release\|x64` | `x64\Release\Irrlicht.lib` |
| `Debug\|x64` | `Debug\|x64` | `x64\Debug\Irrlicht.lib` |

**Pass `-p:Platform=x64` explicitly — it is not optional.** `ObjectFileName` is
hard-coded to `..\obj\IrrRelease/` and `..\obj\IrrDebug/` instead of `$(IntDir)`,
so Win32 and x64 share one object directory. Building any Win32 configuration
poisons it and the next x64 link fails with
`LNK1112: module machine type 'x86' conflicts with target machine type 'x64'`.
Also: build **`Release|x64`**, never `Static lib - Release|x64` — that upstream
configuration writes elsewhere and would leave the engine linking the old lib.

Close Visual Studio first (`source/Irrlicht/.vs/` can hold locks), and do **not**
open `Irrlicht9.0.sln` in VS2022 — it will offer to retarget the v141 toolset and
rewrite the project.

### Verifying a patch actually made it into the binary

Timestamps are not proof. Use the import table — pick a Win32 API the patch newly
calls and check the exe imports it. For patch #5 (`TranslateMessage`):

```
dumpbin -imports Binaries\Engine.exe | findstr /I TranslateMessage
```

A hit means the patched code linked. (From Git Bash use `-imports`, not
`/imports`, which MSYS mangles into a path.)

`Game Engine.vcxproj` also carries a `VerifyIrrlichtLibIsCurrent` target that
fails the engine build if anything here is newer than the `.lib` being linked.
It exists because this exact mistake has already been made twice — see #5.

---

## 1. Skip built-in transparent pass for mesh nodes (2026-07)

**Files:** `source/Irrlicht/CSceneManager.h`, `source/Irrlicht/CSceneManager.cpp`

The engine renders transparent mesh buffers itself in a back-to-front sorted
per-buffer pass (`RenderManager::drawTransparentPass`). Vanilla `drawAll()` was
*also* rendering them via `ESNRP_TRANSPARENT`, so every transparent mesh surface
was blended twice.

When a scene manager's parameter `"Engine_SkipMeshTransparent"` is `true`
(cached into `SkipMeshTransparentRegistration` at the top of `drawAll()`),
`registerNodeForRendering(..., ESNRP_TRANSPARENT)` skips nodes of type
`ESNT_MESH`, `ESNT_OCTREE`, and `ESNT_ANIMATED_MESH`. Non-mesh transparents
(billboards, particle systems, custom effect scene nodes) are unaffected.

The attribute is set only on the main scene manager (`RenderManager` ctor);
preview/off-screen scene managers keep vanilla behavior because nothing else
renders their transparents.

## 2. PerFrame uniform block binding (2026-07)

**File:** `source/Irrlicht/COpenGLSLMaterialRenderer.cpp` (`linkProgram`, GL2 path)

After a successful link, if the program declares a uniform block named
`"PerFrame"`, it is bound to uniform binding point 0. The engine keeps a
std140 UBO permanently attached there (`RenderManager::updatePerFrameUBO`)
holding all per-frame shader constants (time, camera basis, fog, ambient,
shadow params, cluster params). `glGetUniformBlockIndex` /
`glUniformBlockBinding` are resolved locally via `wglGetProcAddress` because
this Irrlicht version predates UBO support. Programs without the block are
unaffected (GL_INVALID_INDEX check).

## 3. ITexture::getNativeHandle (2026-07)

**Files:** `include/ITexture.h`, `source/Irrlicht/COpenGLTexture.h`

New virtual `u32 ITexture::getNativeHandle() const` (default 0) returning the
GL texture name in `COpenGLTexture`. The engine uses it to bind frame-constant
textures (shadow map RTT → unit 11, env map → unit 12) to raw texture units
above Irrlicht's 8 material slots, replacing the old pattern of smuggling them
in through material texture layers via `setMaterial()` inside shader callbacks.

## 4. Re-apply base material on MaterialTypeParam change (2026-07)

**File:** `source/Irrlicht/COpenGLSLMaterialRenderer.cpp` (`OnSetMaterial`)

`COpenGLSLMaterialRenderer::OnSetMaterial` only invoked the base material's
state setup when the material *type* changed. Shader materials built over
`EMT_ONETEXTURE_BLEND` carry their blend factors packed in `MaterialTypeParam`
(the engine's soft-particle material: SPARK packs additive vs alpha per group),
so consecutive draws sharing the shader type but differing in params silently
kept the previous draw's blend state. The condition now also compares
`MaterialTypeParam` — mirroring why vanilla `ONETEXTURE_BLEND`'s own change
check is commented out upstream.

**Ordering amendment (2026-07):** the vanilla function tail ran
`setBasicRenderStates(material, lastMaterial, …)` *after* the base material's
`OnSetMaterial`. Its `BlendOperation` branch (`COpenGLDriver.cpp` ~3005) issues
`glDisable(GL_BLEND)` when transitioning `EBO_x → EBO_NONE` — so a draw whose
material sets `EMF_BLEND_OPERATION` (e.g. a muzzle-flash billboard) followed by
a GLSL-over-blend-base draw (SPARK soft particles, `BlendOperation` default
`EBO_NONE`) had its blending disabled *after* the base material enabled it:
particles rendered opaque for as long as a flash was visible. The function now
applies textures + `setBasicRenderStates` **first** and the base material's
blend state **last**, mirroring the builtin renderers' ordering.

## 5. TranslateMessage for non-Irrlicht windows (2026-08)

**File:** `source/Irrlicht/CIrrDeviceWin32.cpp` (`handleSystemMessages`)

Vanilla skips `TranslateMessage` entirely, with the comment "we don't use WM_CHAR
and it would conflict with our deadkey handling" — `WndProc` decodes characters
itself into `SEvent::SKeyInput::Char`. Correct for Irrlicht, but it means **no
`WM_CHAR` is ever generated anywhere in the process**.

That became a problem once Dear ImGui multi-viewport was enabled: torn-off editor
panels are real OS windows with their own window class, and `imgui_impl_win32`'s
text path is driven by `WM_CHAR`. Without translation, typing into a floating
Script Editor did nothing.

The pump now translates only messages **not** addressed to Irrlicht's own `HWnd`:

```cpp
if (msg.hwnd && msg.hwnd != HWnd)
    TranslateMessage(&msg);
```

Irrlicht's main window keeps its original untranslated path, so the deadkey
handling the comment was protecting is untouched. ImGui receives characters for the
main window from `IrrImGuiEventReceiver` (forwarding `KeyInput.Char`) and for
torn-off windows from the backend — the hwnd split is what keeps those from
double-feeding.

### This patch spent a week doing nothing — read the section at the top of this file

Written, committed and documented on 2026-08-25, it had **no effect whatsoever** until
2026-08-25 17:32, because `Irrlicht.lib` was never rebuilt. The linked archive dated
from 2026-07-08, seven weeks before the patch. `dumpbin -imports Binaries\Engine.exe`
showed `DispatchMessageA` and `PeekMessageA` but no `TranslateMessage` — a one-bit proof,
since `CIrrDeviceWin32.cpp` holds the only compiled call site in this link.

An earlier revision of this section claimed the patch was "necessary but not sufficient"
and blamed `TextEditor::handleKeyboardInputs()`'s `ImGui::IsWindowFocused()` gate. **That
was wrong** — it reasoned about a binary the patch had never been compiled into, and it
could not explain plain `ImGui::InputText`/`InputFloat` failing too (those have no focus
gate). The lesson is to verify what was *built*, not what was *written*.

The same omission left `x64\Debug\Irrlicht.lib` (2026-05-09) older than the
`virtual u32 getNativeHandle()` added to `include/ITexture.h` by patch #3 on 2026-07-05,
while `RenderManager.cpp` calls it at 7 sites — a vtable-layout mismatch, i.e. undefined
behaviour in every Debug build for months. Both libs were rebuilt together.

### Two things that remain true regardless

**Never translate messages for Irrlicht's own `HWnd`.** It is the obvious "fix" if
characters ever stop arriving, and it re-breaks the dead-key handling the original
upstream comment protects.

**Dead-key state is shared.** `CIrrDeviceWin32.cpp:805` uses `ToAsciiEx(...)`, which
shares per-thread/per-HKL dead-key state with `TranslateMessage`. The `hwnd` split means
only one of the two runs per keystroke and the two windows cannot hold focus at once, so
this is safe — but a dead key pressed in a torn-off panel leaves pending state that
carries into the main window. Known and bounded; not worth code to avoid.

## 6. Application-supplied skeletal pose (2026-09)

**Files:** `include/SJointPose.h` (new), `include/ISkinnedMesh.h`,
`include/IAnimatedMeshSceneNode.h`, `source/Irrlicht/CSkinnedMesh.h/.cpp`,
`source/Irrlicht/CAnimatedMeshSceneNode.h/.cpp`

Lets the application compute its own blended/layered skeletal pose and hand it
to a node, instead of the node sampling one clip at `getFrameNr()`.

```cpp
core::array<scene::SJointPose> pose;   // one per ISkinnedMesh::getJointCount()
node->setExternalPose(pose);           // node skins from this until cleared
node->clearExternalPose();             // back to setFrameLoop/getFrameNr playback
```

`SJointPose` is TRS with a real `core::quaternion` — the same representation
`SJoint::Animatedposition/Animatedrotation/Animatedscale` already uses.
`ISkinnedMesh::applyPose()` copies it into those fields, rebuilds the local
animated matrices, updates the bbox, and resets `LastAnimatedFrame = -1` /
`SkinnedLastFrame = false` exactly as `transferJointsToMesh()` does.

### Why not `setTransitionTime` / `EJUOR_CONTROL`

The built-in transition implicitly switches the node to `EJUOR_CONTROL`, where
`recoverJointsFromMesh` / `transferJointsToMesh` round-trip every joint through
`matrix4::getRotationDegrees()` → `IBoneSceneNode::setRotation()` → 
`setRotationDegrees()` — Euler angles, twice per frame. That is ambiguous at
pitch ±90° and assumes no negative scale; Mixamo rigs reach those poses, and it
is why Irrlicht's own transition code carries `//Code is slow, needs to be fixed up`.
It also blends from a *frozen* snapshot (`PretransitingSave`), has one global
duration, and skips scale entirely. We want quaternions end to end.

### Why the hook is on the NODE and not the mesh

`ISceneManager::getMesh(path)` caches: every node loading `paladin.glb` shares
one `CSkinnedMesh`, which is why `getMeshForCurrentFrame()` re-animates the mesh
on every node every frame. So the pose buffer lives **per node**, and
`applyPose()` runs inside `getMeshForCurrentFrame()` immediately before *that
node's* `skinMesh()` — the same slot where the two built-in paths clobber. The
order is external pose → `EJUOR_CONTROL` → frame-driven `animateMesh`; the
`EJUOR_READ` recover below it is untouched, so `getJointNode()`-driven weapon
and bone attachments still work on a posed node.

A pose whose size does not match `getJointCount()` is ignored and the node
falls back to normal playback, so a mesh swap cannot skin garbage.

It is a buffer, not a callback: ~2.6KB per character per frame (65 joints ×
40 bytes), against a dangling-pointer surface that is not worth it.

`SJointPose` got its own header rather than being nested in `ISkinnedMesh` so
that `IAnimatedMeshSceneNode.h` can name it without pulling in
`SSkinMeshBuffer.h`/`S3DVertex.h`.

### Consequences at the call site

* A node on this path no longer rides Irrlicht's virtual timer
  (`reference_irrlicht_virtual_timer`) — `setAnimationSpeed`/`setFrameLoop`/
  `getFrameNr` do nothing for it. Time scaling comes from whatever clock the
  application advances its own cursors on. `ITimer::setSpeed()` still matters
  for everything that has **not** been migrated, so it stays.
* `getMeshForCurrentFrame()` is called from both `render()` and `OnAnimate()`,
  and there is more than one `drawAll()` per frame (shadow pass, main pass,
  preview scene manager), so `applyPose` + `skinMesh` run more than once per
  frame per character. Correct, and cheap next to the per-vertex skinning
  already being paid — but gate on a frame counter if it ever shows in a profile.
* `Source/Engine/Renderer/Extensions/CUnrealMeshFileLoader.h` holds an
  engine-side `ISkinnedMesh` forwarder (`SSkinnedMesh`); the new pure virtual
  needed a one-line forward there too.

---

## 7. Pose a shared skinned mesh for one node (2026-09)

**Files:** `include/IAnimatedMeshSceneNode.h`, `source/Irrlicht/CAnimatedMeshSceneNode.h`
(header-only — the body is a one-line inline forward to the private
`getMeshForCurrentFrame()`, but the new pure virtual changes the vtable, so the
`.lib` **must** still be rebuilt).

```cpp
irr::scene::IMesh* m = node->getPosedMesh();   // skinned for THIS node, time not advanced
```

Every hand-rolled pass in `RenderManager` (prepass, shadow depth, sky, debug,
transparent, viewmodel stamps) draws mesh buffers itself instead of calling
`render()`. They used to fetch the mesh with `getMesh(-1)` — "as the node left
it". But a `CSkinnedMesh` is shared by every node that loaded the same file
(see #6), so after `drawAll()` it holds the pose of whichever node skinned
**last**, and every other node sharing it was stamped in that pose at its own
transform. Found when a ragdolled cultist left a standing, still-animating
silhouette in the prepass (holes in decals/SSAO/soft particles) and the shadow
atlas — the live cultists were animating it.

`getPosedMesh()` runs exactly what `render()` runs before drawing: external pose
→ `EJUOR_CONTROL` → frame-driven `animateMesh`, then `skinMesh()`, then the
`EJUOR_READ` joint recover. Cost is one software skin per skinned node per
manual pass (up to 4 shadow casters + prepass + the rest). If that ever shows in
a profile, the fix is per-node vertex storage or GPU skinning, not skipping the
re-skin.

## 8. Application-owned presentation: window FBO redirect + endScene hook (2026-11)

**Files:** `include/IOpenGLPresentHook.h` (new), `source/Irrlicht/COpenGLExtensionHandler.h`,
`source/Irrlicht/COpenGLDriver.h`, `source/Irrlicht/COpenGLDriver.cpp`.

```cpp
#include "IOpenGLPresentHook.h"
irr::video::setOpenGLWindowFramebuffer(driver, vbbFbo);       // "the window" is now this FBO
irr::video::setOpenGLPresentHook(driver, &presentFn, user);   // endScene() calls it instead of SwapBuffers
```

- `COpenGLExtensionHandler::DefaultFramebuffer` (default 0). `extGlBindFramebuffer(x, 0)`
  binds it instead, which covers `setRenderTarget(0)`, every RTT `unbindRTT()` and the MRT
  reset — every place Irrlicht returns to the window.
- `windowColorBuffer(GL_BACK_LEFT)` → `GL_COLOR_ATTACHMENT0` while redirected, used for the
  `glDrawBuffer` calls in both `setRenderTarget` overloads, for the MRT `ERT_FRAME_BUFFER`
  slot and for the screenshot read buffer. `GL_BACK*` on a bound FBO is `GL_INVALID_OPERATION`.
- `createScreenShot(ERT_FRAME_BUFFER)` reads the redirect FBO, which holds this frame as
  rendered so far, because there is no GL front buffer to read.
- `endScene()`: after `glFlush()`, `return PresentHook(user)` when one is installed.

**Free functions, not `IVideoDriver` virtuals**, so the interface vtable is unchanged and a
stale engine object cannot mis-dispatch (see #3). Both return false for non-OpenGL drivers.

**Why:** under NVIDIA's "OpenGL present method = Prefer layered on DXGI", a GL `SwapBuffers`
can be composited while the frame is still being drawn when the GPU hits a periodic stall,
so the window flashes the engine's start-of-frame clear (black). The engine's
`DxgiPresenter` (Source/Engine/Renderer) presents through a D3D11 flip swap chain instead,
via `WGL_NV_DX_interop2`. Its unlock guarantees GL has finished the frame. Measured in
`Tools/present_probe` on 2026-11-30.

## 9. Per-node skinned copies: skin once per pose, not once per pass (2026-12)

**Files:** `include/ISkinningOptions.h` (new), `source/Irrlicht/CSkinnedMesh.h/.cpp`,
`source/Irrlicht/CAnimatedMeshSceneNode.h/.cpp`. No interface vtable changes (the new
`CSkinnedMesh` methods are non-virtual, the switches are free functions as in #8).

```cpp
#include "ISkinningOptions.h"
irr::scene::setSkinNodeCache(false);               // back to upstream behaviour (r_skincache 0)
irr::scene::SSkinStats s = irr::scene::takeSkinStats();   // r_skinstats
```

Before: every `getMeshForCurrentFrame()` (OnAnimate, `render()`, and `getPosedMesh()` from
every manual pass: prepass, up to 4 shadow casters, sky, transparent, hair) re-posed **and
re-skinned** the shared `CSkinnedMesh::LocalBuffers`, and `setDirty` made each draw re-send
the vertices. 3-7 software skins per character per frame. 56 skeleton NPCs in
`swimming_pool_skeles` dragged the editor too.

Now each `CAnimatedMeshSceneNode` with a skinned mesh owns `SSkinMeshBuffer` copies of the
shared buffers (same order, layout, material, `Transformation`; vertex hint `EHM_STREAM`,
index `EHM_STATIC`), held in an `SMesh` that `getMeshForCurrentFrame()` returns instead of
the shared mesh. The pose is still applied to the shared mesh's joints exactly as before
(external pose / `EJUOR_CONTROL` / `animateMesh`, then the `EJUOR_READ` recover), so
joint-level behaviour, bone attachments and anything reading `GlobalAnimatedMatrix` are
unchanged. Only the vertex work moved:

- `CSkinnedMesh::buildPoseMatrices()` builds the joints' `GlobalAnimatedMatrix`, and the node
  `memcmp`s them against the matrices of its last skin. Equal = **hit**: return the copies as
  they are (no skin, no upload). The key is the skinning input itself, so it covers every pose
  source without knowing which one ran; `AnimateNormals` is part of it.
- Different = `CSkinnedMesh::skinMeshInto(copies)`: points `SkinningBuffers` at the copies,
  forces the skin, restores it, and leaves `SkinnedLastFrame = false` so a later
  `skinMesh()` on the shared buffers (triangle selectors, `getMesh(frame)`) is never skipped.
- Copies are rebuilt on `setMesh()`, on a buffer count / vertex type / vertex or index count /
  `ChangedID_Index` mismatch, and when `setSkinNodeCache()` is called (any value).
  Vertex data is **not** re-copied when the shared buffers' `ChangedID_Vertex` moves: skinning
  rewrites every weighted vertex, and anything skinning the shared mesh would otherwise force a
  copy every frame. Editing the UVs/colours of a skinned mesh at runtime needs `r_skincache 1`
  again to show.
- `releaseSkinCopies()` (destructor, `setMesh`) calls `driver->removeHardwareBuffer()` per copy:
  `SHWBufferLink` grabs the buffer and would keep it alive for ~20000 frames.
- Meshes with no animation or `setHardwareSkinning(true)` skip all of this.

Consequences: the shared mesh's buffers no longer hold any node's pose. Engine code that
draws or reads a skinned node's vertices must use `getPosedMesh()` (already true for every
`RenderManager` pass, `RagdollSystem::bake`, `GoreManager::shatter`; `CShieldManager` switched in
the same change). Memory: one vertex + index copy per skinned node.

Planned next (not done): the SIMD vertex-major skinner from `To Do Lists/skinning_cache_simd_plan.md`
("Option C").

---

## 10. Downscaling an oversized texture scaled nothing -- it cropped (2026-12)

**File:** `source/Irrlicht/COpenGLTexture.cpp`, the usual-textures constructor. One
condition; no interface change.

`getImageValues()` clamps an image larger than `Driver->MaxTextureSize` by shrinking
`ImageSize` (aspect preserved), which is the whole mechanism behind the engine's texture
quality setting (`RenderManager::applyTextureQuality`). The constructor then chose how to
get the source pixels into `Image`:

```cpp
if (ImageSize==TextureSize) { Image = createImage(ColorFormat, ImageSize); origImage->copyTo(Image); }
else                        { Image = createImage(ColorFormat, TextureSize); origImage->copyToScaling(Image); }
```

`TextureSize` is `ImageSize.getOptimalSize(!NPOT)`, so on any card that reports
`GL_ARB_texture_non_power_of_two` -- i.e. all of them -- `TextureSize == ImageSize`
**even after the clamp**, and the first branch ran. `IImage::copyTo()` does not scale: it
blits the overlapping region. A 2048 texture under a 512 cap therefore became its
**top-left 512x512 crop**, and every surface in the scene showed one magnified corner of
its material, at a quarter of the intended tiling. The `else` branch only ever ran for the
power-of-two padding path (NPOT unsupported), which is why upstream never hit this.

The fix compares against the image actually handed in:

```cpp
if (ImageSize==TextureSize && ImageSize==origImage->getDimension())   // copyTo
else                                                                 // copyToScaling
```

Everything that uploads an image goes through here, so this covers `getTexture()` from a
file, `addTexture(name, image)` (baked lightmaps, MaterialLibrary's generated normal+height
and packed ORM) and `addTexture(size, name, format)` alike.

Note what it does **not** cover: code that creates a texture by size and then `lock()`s it
and memcpy's its own pixel buffer in (splat maps, the cloth composite) still writes past the
end when the cap shrinks the texture under it. Those sites create their textures inside a
`RenderManager::ScopedUncappedTextures`, as the UI atlases do.

---

## 11. Color clears ignored after a color-masked material (2026-12)

**File:** `source/Irrlicht/COpenGLDriver.cpp`, `clearBuffers()`. No interface change.

`glClear` obeys the write masks. Upstream re-enables the depth mask before a depth clear but
never the color mask before a color clear, so clearing a render target right after drawing a
material with `ColorMask = ECP_NONE` cleared the depth and left the old colors in place.

The engine hides moving parts that way (`TweenSystem`, `MountedGunBehavior`). When such a
buffer was the last thing `drawAll()` drew, the pre-pass clear in `RenderManager::drawPrePass`
did nothing. Geometry overwrote its own pixels, but sky pixels kept every earlier frame's
normals and depth, and SSAO drew them as a ghost trail of buildings across the sky.

It was sporadic because `drawAll()` sorts solid nodes by texture POINTER: which node comes
last changes from one launch to the next.

The fix sets the color mask to all-true and records it in `LastMaterial`, exactly as the
depth branch already does, so the next material still restores its own mask.

---

## 12. Application node culling (2026-12)

**Files:** `include/IRenderFastPaths.h` (new), `include/ECullingTypes.h`,
`source/Irrlicht/CSceneManager.cpp` (`isCulled()`), `source/Irrlicht/CSceneManager.h`
(`DefaultNodeEntry`). No interface vtable changes.

- `scene::setNodeCullHook(fn, user)`: a last test on nodes that pass their own automatic
  culling. `SceneOcclusion` installs it around the main `drawAll()` only, to drop nodes hidden
  behind brush walls. It applies to every scene manager, so never leave it installed.
- `EAC_APP_HIDDEN` (0x100), a bit OR'ed into `setAutomaticCulling()`: do not draw. `PropManager`
  sets it for the global prop draw distance. `setVisible(false)` would do for drawing, but the
  collision manager skips invisible nodes, so shots would pass through a distant prop.
- Solid nodes with the same texture are now ordered by address. `core::array::sort()` is not
  stable, so culling one node could swap two others, and where two brush faces overlap in the
  same plane the one on top changed.

---

## 13. GLSL uniform cache (2026-12)

**Files:** `include/IRenderFastPaths.h`, `source/Irrlicht/COpenGLSLMaterialRenderer.h/.cpp`.

`setPixelShaderConstant(name, ...)` compared `name` with every active uniform, called
`glGetUniformLocation`, then `glUniform`, every time. The main lit callback sets ~40 constants
per draw, nearly all unchanged since the previous draw (sampler units, flags).

Now each program hashes its uniform names and stores their locations at link time, and keeps
the last value sent (up to 64 bytes). An identical value is not sent again: uniforms belong to
the program and persist. `video::setUniformCache(false)` (`r_uniformcache 0`) restores the
upstream behaviour for comparison.

The one rule this adds: **nothing else may call `glUniform*` on a program Irrlicht created**,
or the cache will not know the value moved. Nothing did when this was written.
