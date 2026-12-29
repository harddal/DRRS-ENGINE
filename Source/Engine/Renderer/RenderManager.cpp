#include "Engine/Renderer/Lightmapper/ReflectionProbes.h"
#include "Engine/Renderer/RenderManager.h"

#include <chrono>
#include <fstream>
#include <algorithm>
#include <cstring>
#include <unordered_map>

#include <cereal/archives/xml.hpp>
#include <IMGUI/imgui.h>
#include <spdlog/spdlog.h>

#include "Engine/Engine.h"
#include "Utility/Utility.h"

#include "Extensions/CUnrealMeshFileLoader.h"
#include "Extensions/CBloodShader.h"
#include "Engine/Renderer/GLExt.h"
#include "Engine/Debug/FrameProfiler.h"
#include "Engine/Renderer/DxgiPresenter.h"
#include "Engine/Renderer/ClusteredLightManager.h"
#include "Engine/Renderer/DecalManager.h"
#include "Engine/Renderer/SceneOcclusion.h"
#include "Engine/Renderer/FoliagePrep.h"
#include "Engine/Brush/BrushManager.h"
#include "Engine/Prop/PropManager.h"
#include "Engine/Interface/ImTransformControl.h"
#include "Editor/Interface/EditorSkin.h"

#include <SSkinMeshBuffer.h>
#include <irrlicht/source/Irrlicht/COpenGLDriver.h>

#include <IMGUI/backends/imgui_impl_opengl3.h>
#include <IMGUI/backends/imgui_impl_win32.h>


#include <GL/gl.h>

#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

#define QUAD_COLOR_MODE irr::video::ECF_A16B16G16R16F

// Main-window DXGI present (see DxgiPresenter.h). File scope rather than a member
// so RenderManager's class layout is unchanged. Inactive = plain GL SwapBuffers.
static DxgiPresenter s_presenter;

using namespace std;
using namespace irr;
using namespace core;
using namespace scene;
using namespace video;

RenderManager* RenderManager::s_Instance = nullptr;
irr::gui::IGUIFont* g_DefaultTextRenderableFontSm;

// ---------------------------------------------------------------------------
// ImGui assertion handler — wired up via IM_ASSERT in Include/imgui/imconfig.h.
//
// NDEBUG is defined in Release and RelWithDebInfo, so the default assert() was
// compiled out and ImGui's internal guards never fired. Log in every build;
// break only when a debugger is attached so shipping reports rather than dies.
// ---------------------------------------------------------------------------
void GameEngine_ImGuiAssertFailed(const char* expr, const char* file, int line)
{
    spdlog::critical("ImGui assertion failed: {}  [{}:{}]", expr, file, line);

    if (::IsDebuggerPresent())
        ::__debugbreak();
}

// ---------------------------------------------------------------------------
// Window close interception
//
// Irrlicht lets DefWindowProc handle WM_CLOSE, which destroys the window right
// away — by the time device()->run() reports false there is nothing left to
// prompt over. Subclassing the window proc turns the title-bar X and ALT+F4
// into a *request* the app can veto (see Engine::requestQuit), so the editor
// gets a chance to ask about unsaved work first.
//
// Only WM_CLOSE is swallowed; the WM_DESTROY raised by our own closeDevice()
// still tears the window down normally.
// ---------------------------------------------------------------------------
static WNDPROC s_prevWndProc          = nullptr;
static bool    s_windowCloseRequested = false;

// imgui_impl_win32.h declares this inside an `#if 0`, so it has to be forward
// declared by hand. It feeds ImGui the main window's mouse/keyboard/focus messages
// and drives viewport move/resize.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

static LRESULT CALLBACK CloseInterceptWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	// Raw mouse input, handled ahead of ImGui: it is ours alone, and WM_INPUT must
	// still reach DefWindowProc afterwards so the system can retire the buffered
	// packet. See InputManager::onRawMouseInput for why mouse look reads this rather
	// than polling the cursor position.
	if (msg == WM_INPUT)
	{
		if (InputManager* input = InputManager::Get())
			input->onRawMouseInput(reinterpret_cast<void*>(lParam));
	}
	else if (msg == WM_ACTIVATEAPP)
	{
		// Releases the mouse-look cursor clip and re-baselines the absolute-position
		// tracking, so alt-tabbing away frees the cursor and coming back does not
		// snap the camera by however far the pointer moved meanwhile.
		if (InputManager* input = InputManager::Get())
			input->onFocusChanged(wParam != 0);
	}

	// ImGui gets first look. It returns nonzero when it has fully handled a message.
	//
	// WM_SETCURSOR is deliberately excluded from the early-out: ImGui claims it
	// whenever it changes the cursor, which would starve Irrlicht's own handler and
	// lose any custom cursor icon. ImGui has already applied its cursor by then, so
	// letting the message continue down the chain costs nothing.
	const LRESULT imguiHandled = ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
	if (imguiHandled && msg != WM_SETCURSOR)
		return imguiHandled;

	if (msg == WM_CLOSE)
	{
		s_windowCloseRequested = true;
		return 0;
	}

	return CallWindowProc(s_prevWndProc, hWnd, msg, wParam, lParam);
}

bool RenderManager::consumeWindowCloseRequest()
{
	if (!s_windowCloseRequested) { return false; }

	s_windowCloseRequested = false;
	return true;
}

// Max localized fog volumes uploaded per frame; must match the array size in
// the fog fragment shaders (phong_perpixel/foliage/terrain_blend).
static constexpr int MAX_FOG_VOLUMES = 8;

// Spatial feather (world units) applied at fog-volume faces so the boundary
// ramps in/out instead of popping.  Tunable; wire to a scene param later.
static constexpr float kFogVolumeFeather = 32.0f;

// Mirrors the std140 "PerFrame" uniform block declared by the lit shaders.
// std140 rule used here: a vec3 is 16-byte aligned and a float declared right
// after it packs into the remaining 4 bytes of the same 16-byte row.
// Any layout change here must be mirrored in every shader that declares the
// block (phong_perpixel/foliage/terrain_blend/barrel_heat/grass).  The fog
// volume arrays at the end are APPEND-ONLY: existing std140 offsets are
// unchanged, so only the 3 shaders that read them need the trailing members.
struct PerFrameData
{
    float ambientColor[3]; float hasShadow;   // hasShadow = active shadow caster count
    float fogColor[3];     float fogDensity;
    float camRight[3];     float fogStart;
    float camUp[3];        float hasEnvMap;
    float camForward[3];   float shadowBias;
    float clusterParams[4];
    float timeMs; float timeSec; float useClusters; float prepassValid;
    float invView[16];        // main camera view inverse — world-pos reconstruction
    float shadowMat[4][16];   // lightProj*lightView per atlas slot
    float shadowRect[4][4];   // xy = atlas offset, z = scale, w = slot active
    float fogVolParams[4];                    // x = active count, y = feather distance, z = 1 in the sky pass
    float fogVolMin  [MAX_FOG_VOLUMES][4];    // xyz = AABB min, w = density
    float fogVolMax  [MAX_FOG_VOLUMES][4];    // xyz = AABB max, w = start distance
    float fogVolColor[MAX_FOG_VOLUMES][4];    // rgb = color, w = reserved
};
static_assert(sizeof(PerFrameData) == 896, "PerFrameData must match the shaders' std140 PerFrame block");

void Set_IMGUI_Default_Theme()
{
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.898f, 0.850f, 0.858f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0.498f, 0.450f, 0.458f, 1.0f));
	
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.5f, 0.5f, 0.5f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_MenuBarBg, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
	
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.2f, 0.3f, 0.6f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.2f, 0.3f, 0.6f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.2f, 0.3f, 0.6f, 1.0f));
	
    ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(0.5f, 0.5f, 0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_TitleBgCollapsed, ImVec4(0.5f, 0.5f, 0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.2f, 0.3f, 0.6f, 1.0f));
	
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.2f, 0.2f, 0.2f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.13f, 0.4f, 0.8f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.13f, 0.4f, 0.8f, 1.0f));
	
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.13f, 0.4f, 0.8f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.13f, 0.4f, 0.8f, 1.0f));
	
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));

    ImGui::GetStyle().WindowRounding = 0.0f;
    ImGui::GetStyle().ChildRounding = 0.0f;
    ImGui::GetStyle().FrameRounding = 0.0f;
    ImGui::GetStyle().GrabRounding = 0.0f;
    ImGui::GetStyle().ScrollbarRounding = 0.0f;
    ImGui::GetStyle().DockingSeparatorSize = 0.0f;
}

void WaterShaderCallback::OnSetConstants(IMaterialRendererServices* services, s32 userData)
{
    const auto driver = services->getVideoDriver();

    // World matrix — the fragment stage tiles wave detail against WORLD space,
    // so a water brush can be scaled to any size without stretching the ripples.
    //
    // NOT transposed: irr::core::matrix4::pointer() is already OpenGL
    // column-major (translation lives at M[12..14]), which is the same
    // convention uInvView and uDecalInv are uploaded with. The previous version
    // of this callback transposed it, which silently dropped the translation
    // row — harmless back when only the tile phase depended on it.
    auto world = driver->getTransform(ETS_WORLD);
    services->setVertexShaderConstant("mWorld", world.pointer(), 16);

    // Inverse-transpose for the normal. Water brushes are routinely scaled
    // non-uniformly (thin, wide boxes), which mat3(mWorld) would skew.
    irr::core::matrix4 worldIT;
    if (world.getInverse(worldIT))
        worldIT = worldIT.getTransposed();
    else
        worldIT.makeIdentity();   // degenerate (zero-scaled) transform
    services->setVertexShaderConstant("mWorldIT", worldIT.pointer(), 16);

    // Sampler bindings. 0 is an ordinary material slot; 12/14/15 are raw units
    // bound once per frame by bindPerFrameTextures() / captureRefraction(),
    // above the 8 slots Irrlicht's state tracker manages.
    int slotNormal = 0, slotEnv = 12, slotPrepass = 14, slotRefract = 15;
    services->setPixelShaderConstant("tNormalMap", &slotNormal,  1);
    services->setPixelShaderConstant("tEnvMap",    &slotEnv,     1);
    services->setPixelShaderConstant("tPrepass",   &slotPrepass, 1);
    services->setPixelShaderConstant("tRefract",   &slotRefract, 1);

    float hasNormalMap = (m_currentMaterial.TextureLayer[0].Texture != nullptr) ? 1.0f : 0.0f;
    services->setPixelShaderConstant("uHasNormalMap", &hasNormalMap, 1);

    // Only true when captureRefraction() actually copied the opaque frame this
    // draw. Otherwise the shader falls back to plain alpha-blended water.
    float hasRefract = RenderManager::Get()->isRefractionCaptured() ? 1.0f : 0.0f;
    services->setPixelShaderConstant("uHasRefract", &hasRefract, 1);

    // --- Per-entity look, encoded into material slots by RenderSystem ---
    const auto& ambient  = m_currentMaterial.AmbientColor;   // $refracttint
    const auto& diffuse  = m_currentMaterial.DiffuseColor;   // $fogcolor (+alpha)
    const auto& specular = m_currentMaterial.SpecularColor;  // $reflecttint

    float refractTint[3] = { ambient.getRed() / 255.f, ambient.getGreen() / 255.f, ambient.getBlue() / 255.f };
    float fogColor[3]    = { diffuse.getRed() / 255.f, diffuse.getGreen() / 255.f, diffuse.getBlue() / 255.f };
    float reflectTint[3] = { specular.getRed() / 255.f, specular.getGreen() / 255.f, specular.getBlue() / 255.f };
    float alpha          = diffuse.getAlpha() / 255.f;

    services->setPixelShaderConstant("uRefractTint",   refractTint, 3);
    services->setPixelShaderConstant("uWaterFogColor", fogColor,    3);
    services->setPixelShaderConstant("uReflectTint",   reflectTint, 3);
    services->setPixelShaderConstant("uAlpha",         &alpha,      1);

    // Scalars ride MaterialTypeParams[0..7]. RenderSystem's generic param loop
    // runs BEFORE its water block, so the water block's values win.
    const float* p = m_currentMaterial.MaterialTypeParams;
    float fogStart      = p[0];
    float fogEnd        = p[1];
    float refractAmount = p[2];
    float reflectAmount = p[3];
    float normalTiling  = p[4];
    float flowSpeed     = p[5];
    float fresnelPower  = p[6];
    float waveStrength  = p[7];

    services->setPixelShaderConstant("uWaterFogStart", &fogStart,      1);
    services->setPixelShaderConstant("uWaterFogEnd",   &fogEnd,        1);
    services->setPixelShaderConstant("uRefractAmount", &refractAmount, 1);
    services->setPixelShaderConstant("uReflectAmount", &reflectAmount, 1);
    services->setPixelShaderConstant("uNormalTiling",  &normalTiling,  1);
    services->setPixelShaderConstant("uFlowSpeed",     &flowSpeed,     1);
    services->setPixelShaderConstant("uFresnelPower",  &fresnelPower,  1);
    services->setPixelShaderConstant("uWaveStrength",  &waveStrength,  1);

    // How far this body's current has carried the pattern. The entity id rides
    // in EmissiveColor (stamped by RenderSystem::update); every other slot is
    // taken. Only the normal-map layers may be wrapped, see waterCurrentOffset.
    const auto offset = RenderManager::Get()->waterCurrentOffset(
        m_currentMaterial.EmissiveColor.color, hasNormalMap > 0.5f ? normalTiling : 0.0f);
    float currentOffset[2] = { offset.X, offset.Y };
    services->setPixelShaderConstant("uCurrentOffset", currentOffset, 2);
}

void RenderManager::setWaterCurrent(irr::u32 id, const irr::core::vector3df& velocity)
{
    auto it = m_waterCurrents.find(id);
    if (it != m_waterCurrents.end())
        it->second.velocity = velocity;   // stopping keeps the offset, or the surface would jump
    else if (velocity.X != 0.0f || velocity.Z != 0.0f)
        m_waterCurrents[id].velocity = velocity;
}

void RenderManager::advanceWaterCurrents()
{
    // The clock behind uTime. It only moves with the simulation, so the surface
    // pauses and slows down together with whatever is floating in it.
    const irr::u32 now = Engine::Get()->getCurrentTime();
    const double   dt  = now > m_waterCurrentTime ? (now - m_waterCurrentTime) / 1000.0 : 0.0;
    m_waterCurrentTime = now;

    for (auto& entry : m_waterCurrents)
    {
        entry.second.offsetX += entry.second.velocity.X * dt;
        entry.second.offsetZ += entry.second.velocity.Z * dt;
    }
}

irr::core::vector2df RenderManager::waterCurrentOffset(irr::u32 id, float normalTiling) const
{
    const auto it = m_waterCurrents.find(id);
    if (it == m_waterCurrents.end())
        return irr::core::vector2df(0.0f, 0.0f);

    double x = it->second.offsetX;
    double z = it->second.offsetZ;

    // Keep the float the shader gets small, so a river does not start to crawl
    // after hours of play. water.frag tiles its layers at 1.0, 0.43 and 2.13, so
    // 100 tiles is a whole number of repeats of all three and the wrap cannot be
    // seen. The procedural waves have no such common period: never wrap those.
    if (normalTiling > 0.0f)
    {
        const double period = 100.0 / (std::max)(normalTiling, 1e-4f);
        x = std::fmod(x, period);
        z = std::fmod(z, period);
    }
    return irr::core::vector2df(static_cast<float>(x), static_cast<float>(z));
}


void ShaderMaterialManager::add(ShaderMaterial material)
{
    s_ShaderMaterialList.push_back(material);
}

E_MATERIAL_TYPE ShaderMaterialManager::get(std::string name)
{
    for (auto m : s_ShaderMaterialList) {
        if (m.name == name) {
            return static_cast<E_MATERIAL_TYPE>(m.material);
        }
    }

    spdlog::warn("ShaderMaterialManager: Shader material {} invalid", name);

    return EMT_SOLID;
}

vector<ShaderMaterial> ShaderMaterialManager::s_ShaderMaterialList;

bool ShaderMaterialManager::isRefraction(irr::s32 materialType)
{
    for (const auto& m : s_ShaderMaterialList)
        if (m.material == materialType && m.isRefraction)
            return true;
    return false;
}

float ShaderMaterialManager::alphaCutoff(irr::s32 materialType)
{
    for (const auto& m : s_ShaderMaterialList)
        if (m.material == materialType)
            return m.alphaCutoff;
    return 0.0f;
}

float ShaderMaterialManager::cutoutRef(const irr::video::SMaterial& material)
{
    // Built-in alpha-tested materials carry their own reference in
    // MaterialTypeParam; Irrlicht's default when it is left at 0 is 0.5.
    if (material.MaterialType == irr::video::EMT_TRANSPARENT_ALPHA_CHANNEL_REF)
        return (material.MaterialTypeParam > 0.0f) ? material.MaterialTypeParam : 0.5f;

    // Custom GLSL materials discard inside the .frag, which nothing outside can
    // see — the threshold is declared on the ShaderMaterial registration.
    return alphaCutoff(material.MaterialType);
}

// Legacy per-object lighting: gather the 8 closest lights on the CPU and upload
// them as uniform arrays. Used for preview scenes and as the fallback when
// clustered lighting is disabled or below the driver feature floor.
// Prop icon bake rig. gatherClosestLights() uploads VIEW-space positions, so a
// rig expressed in view space is camera-relative by construction: every icon
// gets the same three-quarter key/fill/rim regardless of where the orbit camera
// ended up. Positions are multiples of the camera distance, which PropIconCache
// publishes here because it varies with the mesh's bounding sphere.
static float s_iconRigDistance = 1.0f;


static void uploadIconLightUniforms(IMaterialRendererServices* services)
{
    static constexpr int MAX_LIGHTS = 8;
    const float D = s_iconRigDistance;

    // {view-space position / D, r, g, b}. The subject sits at view-space
    // (0, 0, -D); +Z is behind the camera, so a positive Z puts a light in
    // front of the subject.
    // Intensities are high for a scene light because an icon never reaches the
    // tonemapper: drawScene's post chain owns exposure and the sRGB encode for
    // everything else, and the icon pass writes straight to an 8-bit target.
    // PropIconCache gamma-encodes on readback; the exposure has to come from here.
    static const float rig[3][7] = {
        { -0.90f,  1.05f,  0.35f,  1.75f, 1.70f, 1.61f },  // key, upper left, warm
        {  1.15f, -0.15f,  0.45f,  0.62f, 0.68f, 0.82f },  // fill, lower right, cool
        {  0.30f,  0.75f, -2.10f,  0.78f, 0.78f, 0.84f },  // rim, behind the subject
    };

    float lightPos     [MAX_LIGHTS * 3] = {};
    float lightColor   [MAX_LIGHTS * 4] = {};
    float lightRadius  [MAX_LIGHTS]     = {};
    float lightDir     [MAX_LIGHTS * 3] = {};
    float lightIsSpot  [MAX_LIGHTS]     = {};
    float lightCosOuter[MAX_LIGHTS]     = {};
    float lightCosInner[MAX_LIGHTS]     = {};

    for (int i = 0; i < 3; ++i)
    {
        lightPos[i * 3 + 0] = rig[i][0] * D;
        lightPos[i * 3 + 1] = rig[i][1] * D;
        lightPos[i * 3 + 2] = rig[i][2] * D - D; // subject is at -D, not the origin
        lightColor[i * 4 + 0] = rig[i][3];
        lightColor[i * 4 + 1] = rig[i][4];
        lightColor[i * 4 + 2] = rig[i][5];
        lightColor[i * 4 + 3] = 1.0f;
        lightRadius[i] = D * 8.0f;   // wide enough that falloff never darkens the subject
    }

    services->setPixelShaderConstant("uLightPos[0]",      lightPos,      MAX_LIGHTS * 3);
    services->setPixelShaderConstant("uLightColor[0]",    lightColor,    MAX_LIGHTS * 4);
    services->setPixelShaderConstant("uLightRadius[0]",   lightRadius,   MAX_LIGHTS);
    services->setPixelShaderConstant("uLightDir[0]",      lightDir,      MAX_LIGHTS * 3);
    services->setPixelShaderConstant("uLightIsSpot[0]",   lightIsSpot,   MAX_LIGHTS);
    services->setPixelShaderConstant("uLightCosOuter[0]", lightCosOuter, MAX_LIGHTS);
    services->setPixelShaderConstant("uLightCosInner[0]", lightCosInner, MAX_LIGHTS);
    float fLightCount = 3.0f;
    services->setPixelShaderConstant("uLightCount", &fLightCount, 1);
}

static void uploadClosestLightUniforms(IMaterialRendererServices* services, IVideoDriver* driver)
{
    static constexpr int MAX_LIGHTS = 8;

    // An icon must look the same whatever map is loaded, so it never gathers
    // from the world -- gatherClosestLights() reads the MAIN scene manager, and
    // the icon subject sits at the origin, where it would pick up whatever
    // lights happen to be near the map's centre.
    if (RenderManager::Get()->isRenderingIcon())
    {
        uploadIconLightUniforms(services);
        return;
    }

    // Object world-space position comes from the current WORLD transform origin
    vector3df objectPos = driver->getTransform(ETS_WORLD).getTranslation();

    auto lights = RenderManager::gatherClosestLights(driver, RenderManager::Get()->sceneManager(), objectPos, MAX_LIGHTS);

    // Build flat arrays for GLSL uniform upload
    float lightPos     [MAX_LIGHTS * 3] = {};
    float lightColor   [MAX_LIGHTS * 4] = {};
    float lightRadius  [MAX_LIGHTS]     = {};
    float lightDir     [MAX_LIGHTS * 3] = {};
    float lightIsSpot  [MAX_LIGHTS]     = {};
    float lightCosOuter[MAX_LIGHTS]     = {};
    float lightCosInner[MAX_LIGHTS]     = {};
    int   lightCount = static_cast<int>(lights.size());

    for (int i = 0; i < lightCount; ++i)
    {
        lightPos[i * 3 + 0] = lights[i].pos.X;
        lightPos[i * 3 + 1] = lights[i].pos.Y;
        lightPos[i * 3 + 2] = lights[i].pos.Z;

        lightColor[i * 4 + 0] = lights[i].color.r;
        lightColor[i * 4 + 1] = lights[i].color.g;
        lightColor[i * 4 + 2] = lights[i].color.b;
        lightColor[i * 4 + 3] = 1.0f;

        lightRadius[i] = lights[i].radius;

        lightIsSpot[i]   = lights[i].isSpot ? 1.0f : 0.0f;
        lightDir[i*3+0]  = lights[i].direction.X;
        lightDir[i*3+1]  = lights[i].direction.Y;
        lightDir[i*3+2]  = lights[i].direction.Z;
        lightCosOuter[i] = lights[i].cosOuter;
        lightCosInner[i] = lights[i].cosInner;
    }

    // Irrlicht's OpenGL/GLSL backend requires array uniforms to be addressed
    // with "[0]" in the name; plain "uLightPos" silently fails to bind.
    // Always upload the full MAX_LIGHTS elements so the bind succeeds even
    // when fewer lights are active (unused elements are zero-initialised above).
    services->setPixelShaderConstant("uLightPos[0]",      lightPos,      MAX_LIGHTS * 3);
    services->setPixelShaderConstant("uLightColor[0]",    lightColor,    MAX_LIGHTS * 4);
    services->setPixelShaderConstant("uLightRadius[0]",   lightRadius,   MAX_LIGHTS);
    services->setPixelShaderConstant("uLightDir[0]",      lightDir,      MAX_LIGHTS * 3);
    services->setPixelShaderConstant("uLightIsSpot[0]",   lightIsSpot,   MAX_LIGHTS);
    services->setPixelShaderConstant("uLightCosOuter[0]", lightCosOuter, MAX_LIGHTS);
    services->setPixelShaderConstant("uLightCosInner[0]", lightCosInner, MAX_LIGHTS);
    float fLightCount = static_cast<float>(lightCount);
    services->setPixelShaderConstant("uLightCount", &fLightCount, 1);
}

void ShaderConstantSetCallBack::OnSetConstants(IMaterialRendererServices* services, s32 userData)
{
    const auto driver = services->getVideoDriver();

    // Per-frame values (time, camera basis, fog, ambient, shadow matrices,
    // cluster params) live in the PerFrame UBO, filled by RenderManager::
    // updatePerFrameUBO(). Only per-material values are uploaded here — since
    // the shadow atlas moved the light matrices into the UBO (vertex shaders
    // reconstruct world position via uInvView), nothing per-OBJECT remains.

    int textureLayerID = SLOT_DIFFUSE;
    services->setPixelShaderConstant("tDiffuse", &textureLayerID, 1);

    // Lightmap texture lives in material slot 1 (set by LightmapBaker::flushPendingUploads).
    // Bind sampler and inform the shader whether a baked lightmap is present.
    int  lightmapLayerID = SLOT_LIGHT;
    float hasLightmap = (m_currentMaterial.TextureLayer[SLOT_LIGHT].Texture != nullptr) ? 1.0f : 0.0f;
    services->setPixelShaderConstant("tLightmap",    &lightmapLayerID, 1);
    services->setPixelShaderConstant("uHasLightmap", &hasLightmap,     1);

    // PBR texture maps — slots 4-7 (user-set via node->setMaterialTexture).
    {
        int normalSlot    = SLOT_NORMAL;
        int roughnessSlot = SLOT_ROUGHNESS;
        int metallicSlot  = SLOT_METALLIC;
        int emissionSlot  = SLOT_EMISSION;
        float hasNormal    = (m_currentMaterial.TextureLayer[SLOT_NORMAL].Texture    != nullptr) ? 1.0f : 0.0f;
        float hasRoughness = (m_currentMaterial.TextureLayer[SLOT_ROUGHNESS].Texture != nullptr) ? 1.0f : 0.0f;
        float hasMetallic  = (m_currentMaterial.TextureLayer[SLOT_METALLIC].Texture  != nullptr) ? 1.0f : 0.0f;
        float hasEmission  = (m_currentMaterial.TextureLayer[SLOT_EMISSION].Texture  != nullptr) ? 1.0f : 0.0f;
        services->setPixelShaderConstant("tNormalMap",       &normalSlot,    1);
        services->setPixelShaderConstant("uHasNormalMap",    &hasNormal,     1);
        services->setPixelShaderConstant("tRoughnessMap",    &roughnessSlot, 1);
        services->setPixelShaderConstant("uHasRoughnessMap", &hasRoughness,  1);
        services->setPixelShaderConstant("tMetallicMap",     &metallicSlot,  1);
        services->setPixelShaderConstant("uHasMetallicMap",  &hasMetallic,   1);
        services->setPixelShaderConstant("tEmissionMap",     &emissionSlot,  1);
        services->setPixelShaderConstant("uHasEmissionMap",  &hasEmission,   1);

        // glTF packs occlusion/roughness/metallic into one texture, and
        // GltfImport binds it to both the roughness and metallic slots. Identical
        // pointers in both slots is therefore the signal that the R channel holds
        // real ambient occlusion. A standalone grayscale roughness map has R == G,
        // so reading AO from it unconditionally would darken every rough surface.
        float hasORM = (m_currentMaterial.TextureLayer[SLOT_ROUGHNESS].Texture != nullptr &&
                        m_currentMaterial.TextureLayer[SLOT_ROUGHNESS].Texture ==
                        m_currentMaterial.TextureLayer[SLOT_METALLIC].Texture) ? 1.0f : 0.0f;
        services->setPixelShaderConstant("uHasORM", &hasORM, 1);

        // Normal strength + parallax depth ride the NORMAL slot's texture
        // matrix (MaterialLibrary::writeSlots): [0] = strength, [12] = parallax
        // scale.  Identity — every material that never set it — decodes to
        // strength 1, parallax off.  Read through a const ref: the non-const
        // getter would allocate a matrix on m_currentMaterial every draw.
        // Shaders never read gl_TextureMatrix, so the GL driver loading it is inert.
        const irr::video::SMaterial& cm = m_currentMaterial;
        const irr::core::matrix4& nm = cm.TextureLayer[SLOT_NORMAL].getTextureMatrix();
        float normalStrength = nm[0];
        float parallaxScale  = (hasNormal > 0.5f) ? nm[12] : 0.0f;
        services->setPixelShaderConstant("uNormalStrength", &normalStrength, 1);
        services->setPixelShaderConstant("uParallaxScale",  &parallaxScale,  1);
        services->setPixelShaderConstant("uParallaxSteps",  &parallaxSteps,  1);
    }

    // Shadow map sampler — the RTT is bound once per frame to raw unit 11 by
    // RenderManager::bindPerFrameTextures(); uHasShadow/uShadowBias are in the
    // PerFrame UBO. (This replaces the old setMaterial-inside-callback hack.)
    {
        int shadowSlot = 11;
        services->setPixelShaderConstant("tShadowMap", &shadowSlot, 1);
        services->setPixelShaderConstant("uShadowSoftness", &shadowSoftness, 1);
    }

    // -------------------------------------------------------------------------
    // Lighting: clustered per-frame texture path, or the legacy per-object
    // gather of the 8 closest lights (preview scenes / feature-floor fallback).
    // -------------------------------------------------------------------------
    // uUseClusters and uClusterParams live in the PerFrame UBO (RenderManager
    // keeps them in sync with this same condition, including the preview flip).
    {
        auto* clm = RenderManager::Get()->clusteredLights();
        const bool useClusters = clm && clm->isEnabled() && !RenderManager::Get()->isRenderingPreview();

        if (useClusters)
        {
            int lightDataSlot = 8, gridSlot = 9, indexSlot = 10;
            services->setPixelShaderConstant("tLightData",    &lightDataSlot, 1);
            services->setPixelShaderConstant("tClusterGrid",  &gridSlot,      1);
            services->setPixelShaderConstant("tLightIndices", &indexSlot,     1);
        }
        else
        {
            uploadClosestLightUniforms(services, driver);
        }
    }

    // PBR material params — derived from Irrlicht SMaterial fields so existing
    // mesh setup code needs no changes.  Control per-mesh via:
    //   node->getMaterial(i).Shininess        = 64.f;  // maps to roughness (0=matte → 128+=shiny)
    //   node->getMaterial(i).SpecularColor.setAlpha(200); // maps to metallic (0=dielectric, 255=metal)
    //
    // Roughness: convert Shininess (0..∞) → roughness (1..0)
    //   shininess=0   → roughness=1.0 (fully matte / diffuse-only)
    //   shininess=32  → roughness≈0.50 (semi-gloss)
    //   shininess=128 → roughness≈0.13 (fairly mirror-like)
    const irr::video::SMaterial& mat = m_currentMaterial;
    float roughness = 1.0f - sqrtf(irr::core::clamp(mat.Shininess, 0.0f, 128.0f) / 128.0f);
    float metallic  = static_cast<float>(mat.SpecularColor.getAlpha()) / 255.0f;
    services->setPixelShaderConstant("uRoughness",    &roughness,    1);
    services->setPixelShaderConstant("uMetallic",     &metallic,     1);

    // Env map sampler — bound once per frame to raw unit 12 by RenderManager;
    // uHasEnvMap and the camera basis vectors are in the PerFrame UBO.
    {
        int envMapSlot = 12;
        services->setPixelShaderConstant("tEnvMap", &envMapSlot, 1);
    }

    // Baked reflection probes, bound once per frame by bindPerFrameTextures().
    // A preview scene is somewhere else entirely, so it gets none.
    {
        int probeMapSlot = ReflectionProbes::UNIT_MAP, probeDataSlot = ReflectionProbes::UNIT_DATA;
        float probeCount = RenderManager::Get()->isRenderingPreview() || !reflectionProbes ? 0.0f
                         : static_cast<float>(ReflectionProbes::get().count());
        services->setPixelShaderConstant("tProbeMap",   &probeMapSlot,  1);
        services->setPixelShaderConstant("tProbeData",  &probeDataSlot, 1);
        services->setPixelShaderConstant("uProbeCount", &probeCount,    1);
        services->setPixelShaderConstant("uBakedDirection", &bakedDirection, 1);
    }

    // Fresnel rim + per-material alpha — read from MaterialTypeParams slots [2]/[3]
    // and DiffuseColor.alpha so crystal/glassy props need no separate shader.
    // Non-crystal materials leave these at 0/0/255 so defaults are harmless.
    float fresnelStrength = m_currentMaterial.MaterialTypeParams[2];
    float fresnelPower    = m_currentMaterial.MaterialTypeParams[3] > 0.0f
                          ? m_currentMaterial.MaterialTypeParams[3] : 4.0f;
    float matAlpha        = static_cast<float>(m_currentMaterial.DiffuseColor.getAlpha()) / 255.0f;
    services->setPixelShaderConstant("uFresnelStrength", &fresnelStrength, 1);
    services->setPixelShaderConstant("uFresnelPower",    &fresnelPower,    1);
    services->setPixelShaderConstant("uAlpha",           &matAlpha,        1);

    // UV scroll + warp — driven by MaterialTypeParams[4..7]. (uTime is in the UBO.)
    float uvScroll[2] = { m_currentMaterial.MaterialTypeParams[4],
                          m_currentMaterial.MaterialTypeParams[5] };
    float warpAmp     = m_currentMaterial.MaterialTypeParams[6];
    float warpSpeed   = m_currentMaterial.MaterialTypeParams[7];
    services->setPixelShaderConstant("uTexScroll",    uvScroll,   2);
    services->setPixelShaderConstant("uTexWarpAmp",   &warpAmp,   1);
    services->setPixelShaderConstant("uTexWarpSpeed", &warpSpeed, 1);

    // UV tiling — MaterialTypeParams[0..1]. Passed through raw; the shader treats
    // 0 as 1.0 so materials that never set it (i.e. all pre-existing ones) are
    // unaffected. Do NOT substitute the default here — negative values are valid
    // (they mirror the axis) and only 0 is the "untiled" sentinel.
    float uvTiling[2] = { m_currentMaterial.MaterialTypeParams[0],
                          m_currentMaterial.MaterialTypeParams[1] };
    services->setPixelShaderConstant("uTexTiling",    uvTiling,   2);
}

void TerrainShaderCallback::OnSetConstants(IMaterialRendererServices* services, s32 userData)
{
    // Upload all base PBR + lighting uniforms (tDiffuse=0, tLightmap=1, lights).
    ShaderConstantSetCallBack::OnSetConstants(services, userData);

    // Note: the env map used to be suppressed here because the base callback
    // bound it over the splat map on slot 2. It now lives on raw unit 12, so
    // slot 2 stays the splat map; terrain's roughness=1 zeroes any env term.

    // Tell the shader which texture unit each splat/detail sampler lives on.
    // The textures themselves are pre-bound by PropManager::enablePainting via
    // node->setMaterialTexture(), so Irrlicht binds them before this callback runs.
    int slot2 = 2, slot3 = 3, slot4 = 4, slot5 = 5, slot6 = 6;
    services->setPixelShaderConstant("tSplatMap", &slot2, 1);
    services->setPixelShaderConstant("tDetailA",  &slot3, 1);
    services->setPixelShaderConstant("tDetailB",  &slot4, 1);
    services->setPixelShaderConstant("tDetailC",  &slot5, 1);
    services->setPixelShaderConstant("tDetailD",  &slot6, 1);

    services->setPixelShaderConstant("uDetailTiling", tiling, 4);
}

void BloomBrightCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slot = 0;
    services->setPixelShaderConstant("tScene",     &slot,      1);
    services->setPixelShaderConstant("uThreshold", &threshold, 1);

    // Texel size for the firefly prefilter's half-texel taps.
    auto sz = RenderManager::Get()->renderSize();
    float rcpFrame[2] = {
        1.0f / static_cast<float>(sz.Width),
        1.0f / static_cast<float>(sz.Height)
    };
    services->setPixelShaderConstant("uRcpFrame", rcpFrame, 2);
}

void BloomBlurCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slot = 0;
    services->setPixelShaderConstant("tBloom",     &slot,      1);
    services->setPixelShaderConstant("uDirection", direction,  2);

    auto sz = RenderManager::Get()->renderSize();
    float rcpFrame[2] = {
        1.0f / static_cast<float>(sz.Width),
        1.0f / static_cast<float>(sz.Height)
    };
    services->setPixelShaderConstant("uRcpFrame", rcpFrame, 2);
}

void BloomCompositeCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slotBloom = 0, slotScene = 1;
    services->setPixelShaderConstant("tBloom",         &slotBloom,  1);
    services->setPixelShaderConstant("tScene",         &slotScene,  1);
    services->setPixelShaderConstant("uBloomStrength", &strength,   1);
}

void TonemapCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slot = 0;
    services->setPixelShaderConstant("tScene",      &slot,       1);
    services->setPixelShaderConstant("uExposure",   &exposure,   1);
    services->setPixelShaderConstant("uWhitePoint", &whitePoint, 1);
}

void SharpenCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slot = 0;
    services->setPixelShaderConstant("tScene",    &slot,    1);
    services->setPixelShaderConstant("uStrength", &strength, 1);

    auto sz = RenderManager::Get()->renderSize();
    float rcpFrame[2] = {
        1.0f / static_cast<float>(sz.Width),
        1.0f / static_cast<float>(sz.Height)
    };
    services->setPixelShaderConstant("uRcpFrame", rcpFrame, 2);
}

void PixelateCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slot = 0;
    services->setPixelShaderConstant("tScene",     &slot,     1);
    services->setPixelShaderConstant("uPixelSize", &pixelSize, 1);

    auto sz = RenderManager::Get()->renderSize();
    float rcpFrame[2] = {
        1.0f / static_cast<float>(sz.Width),
        1.0f / static_cast<float>(sz.Height)
    };
    services->setPixelShaderConstant("uRcpFrame", rcpFrame, 2);
}

void ScopeCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slot = 0;
    services->setPixelShaderConstant("tScene", &slot, 1);

    auto sz = RenderManager::Get()->renderSize();
    const float w = static_cast<float>(sz.Width);
    const float h = static_cast<float>(sz.Height);

    float rcpFrame[2] = { 1.0f / w, 1.0f / h };
    services->setPixelShaderConstant("uRcpFrame", rcpFrame, 2);

    float aspect = (h > 0.0f) ? (w / h) : 1.0f;
    services->setPixelShaderConstant("uAspect",     &aspect,     1);
    services->setPixelShaderConstant("uAperture",   &aperture,   1);
    services->setPixelShaderConstant("uSoftness",   &softness,   1);
    services->setPixelShaderConstant("uBlurRadius", &blurRadius, 1);
    services->setPixelShaderConstant("uVignette",   &vignette,   1);
}

void ColorGradeCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slot = 0;
    services->setPixelShaderConstant("tScene",       &slot,      1);
    services->setPixelShaderConstant("uSaturation",  &saturation, 1);
    services->setPixelShaderConstant("uBrightness",  &brightness, 1);
    services->setPixelShaderConstant("uColorTint",   colorTint,  3);
}

void PosterizeCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slot = 0;
    services->setPixelShaderConstant("tScene",    &slot,     1);
    services->setPixelShaderConstant("uLevels",   &levels,   1);
    services->setPixelShaderConstant("uStrength", &strength, 1);
}

void FilmGrainCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slot = 0;
    float t  = static_cast<float>(Engine::Get()->getCurrentTime()) / 1000.0f;
    services->setPixelShaderConstant("tScene",         &slot,     1);
    services->setPixelShaderConstant("uGrainStrength", &strength, 1);
    services->setPixelShaderConstant("uTime",          &t,        1);

    auto sz = RenderManager::Get()->renderSize();
    float res[2] = {
        static_cast<float>(sz.Width),
        static_cast<float>(sz.Height)
    };
    services->setPixelShaderConstant("uResolution", res, 2);
}

void RadiationCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int   slot = 0;
    float t    = static_cast<float>(Engine::Get()->getCurrentTime()) / 1000.0f;
    services->setPixelShaderConstant("tScene",     &slot,      1);
    services->setPixelShaderConstant("uIntensity", &intensity, 1);
    services->setPixelShaderConstant("uTime",      &t,         1);
}

void UnderwaterCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    // 0 is the chain input; 14 is the raw prepass unit bound once per frame by
    // bindPerFrameTextures(), above the slots Irrlicht's state tracker manages.
    int   sceneSlot = 0, prepassSlot = 14;
    float t = static_cast<float>(Engine::Get()->getCurrentTime()) / 1000.0f;
    services->setPixelShaderConstant("tScene",         &sceneSlot,   1);
    services->setPixelShaderConstant("tPrepass",       &prepassSlot, 1);
    services->setPixelShaderConstant("uPrepassValid",  &prepassValid, 1);
    services->setPixelShaderConstant("uInvView",       invView,      16);
    services->setPixelShaderConstant("uProjTan",       projTan,      2);
    services->setPixelShaderConstant("uNear",          &nearZ,       1);
    services->setPixelShaderConstant("uBoxMin",        boxMin,       3);
    services->setPixelShaderConstant("uBoxMax",        boxMax,       3);
    services->setPixelShaderConstant("uShallowColor",  shallowColor, 3);
    services->setPixelShaderConstant("uDeepColor",     deepColor,    3);
    services->setPixelShaderConstant("uFogStart",      &fogStart,    1);
    services->setPixelShaderConstant("uFogEnd",        &fogEnd,      1);
    services->setPixelShaderConstant("uAbsorb",        &absorb,      1);
    services->setPixelShaderConstant("uDistortion",    &distortion,  1);
    services->setPixelShaderConstant("uRipple",        &ripple,      1);
    services->setPixelShaderConstant("uMinWaterDist",  &minDist,     1);
    services->setPixelShaderConstant("uTime",          &t,           1);
}

void SSAOGenCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int slot = 0;
    services->setPixelShaderConstant("tPrepass", &slot, 1);

    // Projection extents for view-space position reconstruction — must match
    // the camera the prepass was rendered with.
    float projTan[2] = { 1.0f, 1.0f };
    if (auto* cam = RenderManager::Get()->sceneManager()->getActiveCamera())
    {
        const float ty = tanf(cam->getFOV() * 0.5f);
        projTan[0] = ty * cam->getAspectRatio();
        projTan[1] = ty;
    }
    services->setPixelShaderConstant("uProjTan",   projTan,    2);
    services->setPixelShaderConstant("uRadius",    &radius,    1);
    services->setPixelShaderConstant("uIntensity", &intensity, 1);
}

void SSAOBlurCallback::OnSetConstants(IMaterialRendererServices* services, s32)
{
    int aoSlot = 0, prepassSlot = 1;
    services->setPixelShaderConstant("tAO",      &aoSlot,      1);
    services->setPixelShaderConstant("tPrepass", &prepassSlot, 1);

    auto sz = services->getVideoDriver()->getCurrentRenderTargetSize();
    float rcpFrame[2] = {
        1.0f / static_cast<float>(sz.Width),
        1.0f / static_cast<float>(sz.Height)
    };
    services->setPixelShaderConstant("uRcpFrame", rcpFrame, 2);
}

void FXAAShaderCallback::OnSetConstants(IMaterialRendererServices* services, s32 userData)
{
    int slot = 0;
    services->setPixelShaderConstant("tScene", &slot, 1);

    auto sz = RenderManager::Get()->renderSize();
    float rcpFrame[2] = {
        1.0f / static_cast<float>(sz.Width),
        1.0f / static_cast<float>(sz.Height)
    };
    services->setPixelShaderConstant("uRcpFrame", rcpFrame, 2);
}

void RenderManager::recreatePostProcessRTTs(irr::u32 w, irr::u32 h)
{
    if (m_sceneRTT)      { m_driver->removeTexture(m_sceneRTT);      m_sceneRTT      = nullptr; }
    if (m_ppRTT[0])      { m_driver->removeTexture(m_ppRTT[0]);      m_ppRTT[0]      = nullptr; }
    if (m_ppRTT[1])      { m_driver->removeTexture(m_ppRTT[1]);      m_ppRTT[1]      = nullptr; }
    if (m_lumRTT)        { m_driver->removeTexture(m_lumRTT);        m_lumRTT        = nullptr; }
    if (m_prepassRTT)    { m_driver->removeTexture(m_prepassRTT);    m_prepassRTT    = nullptr; }
    if (m_ssaoRTT[0])    { m_driver->removeTexture(m_ssaoRTT[0]);    m_ssaoRTT[0]    = nullptr; }
    if (m_ssaoRTT[1])    { m_driver->removeTexture(m_ssaoRTT[1]);    m_ssaoRTT[1]    = nullptr; }
    if (m_viewportRTT)   { m_driver->removeTexture(m_viewportRTT);   m_viewportRTT   = nullptr; }
    if (m_refractRTT)    { m_driver->removeTexture(m_refractRTT);    m_refractRTT    = nullptr; }

    irr::core::dimension2du sz(w, h);
    m_sceneRTT      = m_driver->addRenderTargetTexture(sz, "pp_scene",     QUAD_COLOR_MODE);
    m_ppRTT[0]      = m_driver->addRenderTargetTexture(sz, "pp_buf0",      QUAD_COLOR_MODE);
    m_ppRTT[1]      = m_driver->addRenderTargetTexture(sz, "pp_buf1",      QUAD_COLOR_MODE);
    m_lumRTT        = m_driver->addRenderTargetTexture(irr::core::dimension2du(1, 1), "pp_lum", QUAD_COLOR_MODE);

    // Thin geometry pre-pass (full res) + SSAO working buffers (half res).
    irr::core::dimension2du half(std::max(w / 2, 1u), std::max(h / 2, 1u));
    m_prepassRTT = m_driver->addRenderTargetTexture(sz,   "prepass",  QUAD_COLOR_MODE);
    m_ssaoRTT[0] = m_driver->addRenderTargetTexture(half, "ssao_raw",  irr::video::ECF_R32F);
    m_ssaoRTT[1] = m_driver->addRenderTargetTexture(half, "ssao_blur", irr::video::ECF_R32F);

    // LDR copy target for the editor viewport panel. Colour only — the scene is
    // copied here from the backbuffer after every pass has resolved, so it never
    // needs a depth attachment (which would be shared with m_sceneRTT anyway, since
    // Irrlicht keys its depth renderbuffer cache on size alone).
    m_viewportRTT = m_driver->addRenderTargetTexture(sz, "editor_viewport", irr::video::ECF_A8R8G8B8);

    // Water refraction copy — Source's _rt_WaterRefraction. Same size and format
    // as the scene RTT because captureRefraction() fills it with a straight
    // glCopyTexSubImage2D from the scene FBO, which cannot rescale or convert.
    // It is only ever written on frames where visible water exists.
    m_refractRTT = m_driver->addRenderTargetTexture(sz, "water_refract", QUAD_COLOR_MODE);

    if (!m_sceneRTT || !m_ppRTT[0] || !m_ppRTT[1] || !m_lumRTT || !m_prepassRTT || !m_ssaoRTT[0] || !m_ssaoRTT[1])
        spdlog::error("RenderManager: failed to create post-process RTTs ({}x{})", w, h);
}

void RenderManager::createShadowResources()
{
    // 4096 atlas = four 2048 quadrants — per-light resolution matches the old
    // single 2048 map. Drop to 2048 (1024/light) if VRAM ever matters.
    constexpr irr::u32 SHADOW_RES = 4096;
    if (m_shadowMapRTT)
        m_driver->removeTexture(m_shadowMapRTT);

    m_shadowMapRTT = m_driver->addRenderTargetTexture(
        irr::core::dimension2du(SHADOW_RES, SHADOW_RES),
        "shadow_map",
        irr::video::ECF_R32F);  // 32-bit float single channel — far better precision than RGBA16F

    if (!m_shadowMapRTT)
        spdlog::error("RenderManager: failed to create shadow map RTT ({}x{})", SHADOW_RES, SHADOW_RES);

    // Pre-create a shadow camera node so we don't allocate one every frame.
    // It lives in the scene but is never the active camera during normal rendering.
    if (!m_shadowCamera)
        m_shadowCamera = m_sceneManager->addCameraSceneNode(nullptr,
            irr::core::vector3df(0, 100, 0),
            irr::core::vector3df(0, 0, 0));
}

void RenderManager::updatePerFrameUBO(bool useClusters)
{
    if (!m_perFrameUBO || !GLExt::BufferSubData)
        return;

    PerFrameData d = {};

    auto ambLight = m_sceneManager->getAmbientLight();
    d.ambientColor[0] = ambLight.getRed();
    d.ambientColor[1] = ambLight.getGreen();
    d.ambientColor[2] = ambLight.getBlue();
    d.hasShadow  = m_shadowMapRTT ? static_cast<float>(m_shadowCount) : 0.0f;

    // Icon bake: fixed ambient, no shadows. The main scene manager's ambient is
    // black (the per-pixel shader owns ambient), so without this every icon
    // would be lit by the rig alone and read as near-silhouette in its shadows.
    if (m_renderingIcon)
    {
        d.ambientColor[0] = 0.46f;
        d.ambientColor[1] = 0.47f;
        d.ambientColor[2] = 0.52f;
        d.hasShadow = 0.0f;
    }
    d.shadowBias = m_shadowBias;

    // Per-slot shadow matrices + atlas rects (filled by drawShadowPass; this
    // function is called again right after that pass so the data is current).
    for (int s = 0; s < 4; ++s)
    {
        memcpy(d.shadowMat[s], m_shadowMats[s].pointer(), 16 * sizeof(float));
        memcpy(d.shadowRect[s], m_shadowRects[s], 4 * sizeof(float));
    }

    d.fogColor[0] = m_shaderConstantCallBack->fogColor[0];
    d.fogColor[1] = m_shaderConstantCallBack->fogColor[1];
    d.fogColor[2] = m_shaderConstantCallBack->fogColor[2];
    d.fogDensity  = m_shaderConstantCallBack->fogDensity;
    d.fogStart    = m_shaderConstantCallBack->fogStart;

    // Scene fog in the 3D skybox. The miniature is 1/m_skyScale of life size, so
    // the same fog needs m_skyScale times the density and a start distance that
    // much closer; unscaled it would be invisible there. fogTarget can also limit
    // the scene fog to just the map or just the skybox.
    const bool skyPass = m_skyCamera && m_sceneManager->getActiveCamera() == m_skyCamera;
    if (skyPass)
    {
        d.fogDensity *= m_skyScale;
        d.fogStart   /= m_skyScale;
    }
    if (m_shaderConstantCallBack->fogTarget == (skyPass ? FOG_MAP_ONLY : FOG_SKYBOX_ONLY))
        d.fogDensity = 0.0f;

    // ---- Localized fog volumes ----
    // Gather CONTENT_FOG brushes as world-space AABBs; the shaders integrate fog
    // along each view ray through these boxes, using the global fog above as the
    // scene default outside every volume.  Smallest-first so the innermost win on
    // overflow (same rule as the old camera-zone selection).
    d.fogVolParams[0] = 0.0f;                 // count
    d.fogVolParams[1] = kFogVolumeFeather;    // feather distance (world units)
    d.fogVolParams[2] = skyPass ? 1.0f : 0.0f; // scene fog adds to the volumes in the skybox
    if (BrushManager::Get() && !m_renderingPreview)
    {
        struct FogVol { const Brush* b; float vol; };
        std::vector<FogVol> vols;
        for (const auto& b : BrushManager::Get()->getAllBrushes())
        {
            if (!b.geometryValid || b.isMoverBrush() || !(b.contentFlags & CONTENT_FOG))
                continue;
            const irr::core::vector3df ext = b.bounds.getExtent();
            vols.push_back({ &b, ext.X * ext.Y * ext.Z });
        }
        std::sort(vols.begin(), vols.end(),
                  [](const FogVol& a, const FogVol& c) { return a.vol < c.vol; });

        int n = 0;
        for (const auto& fv : vols)
        {
            if (n >= MAX_FOG_VOLUMES)
                break;
            const Brush* b = fv.b;
            d.fogVolMin[n][0] = b->bounds.MinEdge.X;
            d.fogVolMin[n][1] = b->bounds.MinEdge.Y;
            d.fogVolMin[n][2] = b->bounds.MinEdge.Z;
            d.fogVolMin[n][3] = b->fogDensity;
            d.fogVolMax[n][0] = b->bounds.MaxEdge.X;
            d.fogVolMax[n][1] = b->bounds.MaxEdge.Y;
            d.fogVolMax[n][2] = b->bounds.MaxEdge.Z;
            d.fogVolMax[n][3] = b->fogStart;
            d.fogVolColor[n][0] = b->fogColor.r;
            d.fogVolColor[n][1] = b->fogColor.g;
            d.fogVolColor[n][2] = b->fogColor.b;
            d.fogVolColor[n][3] = 0.0f;
            ++n;
        }
        d.fogVolParams[0] = static_cast<float>(n);
    }

    d.hasEnvMap = (m_shaderConstantCallBack->envMap() != nullptr) ? 1.0f : 0.0f;

    // Camera world-space basis for view→world reflection conversion.
    // Irrlicht world space is LEFT-HANDED: right = worldUp × forward.
    if (auto* cam = m_sceneManager->getActiveCamera())
    {
        irr::core::vector3df forward = (cam->getTarget() - cam->getAbsolutePosition()).normalize();
        irr::core::vector3df right   = cam->getUpVector().crossProduct(forward).normalize();
        irr::core::vector3df up      = forward.crossProduct(right).normalize();
        d.camRight[0]   = right.X;   d.camRight[1]   = right.Y;   d.camRight[2]   = right.Z;
        d.camUp[0]      = up.X;      d.camUp[1]      = up.Y;      d.camUp[2]      = up.Z;
        d.camForward[0] = forward.X; d.camForward[1] = forward.Y; d.camForward[2] = forward.Z;

        // Inverse of the exact view matrix drawAll() will use — cam->render()
        // recomputes it from current transforms (same trick as the cluster
        // build). Shaders reconstruct world position as uInvView * viewPos for
        // shadow projection.
        cam->updateAbsolutePosition();
        cam->render();
        irr::core::matrix4 invView;
        m_driver->getTransform(irr::video::ETS_VIEW).getInverse(invView);
        memcpy(d.invView, invView.pointer(), 16 * sizeof(float));
    }

    if (m_clusteredLights)
    {
        d.clusterParams[0] = m_clusteredLights->tileWidthPx();
        d.clusterParams[1] = m_clusteredLights->tileHeightPx();
        d.clusterParams[2] = m_clusteredLights->sliceScale();
        d.clusterParams[3] = m_clusteredLights->sliceBias();
    }

    d.timeMs      = static_cast<float>(Engine::Get()->getCurrentTime());
    d.timeSec     = d.timeMs / 1000.0f;
    d.useClusters = useClusters ? 1.0f : 0.0f;
    // Prepass depth is only valid for the main scene; preview scenes must not
    // let soft particles / decals sample it.
    d.prepassValid = (m_renderingPreview || !m_prePassEnabled) ? 0.0f : 1.0f;

    GLExt::BindBuffer(GL_UNIFORM_BUFFER, m_perFrameUBO);
    GLExt::BufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(d), &d);
    GLExt::BindBuffer(GL_UNIFORM_BUFFER, 0);
}

void RenderManager::bindPerFrameTextures()
{
    if (!GLExt::ActiveTexture)
        return;

    // Units 11/12 sit above Irrlicht's 8 material slots — its state tracker
    // never rebinds them, so once-per-frame binding is sufficient. This
    // replaces the old driver->setMaterial() hacks inside OnSetConstants that
    // smuggled these textures in through material slots 2 and 3.
    GLExt::ActiveTexture(GL_TEXTURE0 + 11);
    glBindTexture(GL_TEXTURE_2D, m_shadowMapRTT ? m_shadowMapRTT->getNativeHandle() : 0);
    if (m_shadowMapRTT)
    {
        // NEAREST: the atlas holds depths, and the "no caster" clear is
        // kShadowClearDepth (1e6). A linear tap straddling a silhouette blends
        // a real depth with 1e6, reads as "far", and lights up to a texel along
        // every shadow edge. shadowFactorPCF's 3x3 taps do the softening.
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }

    auto* env = m_shaderConstantCallBack->envMap();
    GLExt::ActiveTexture(GL_TEXTURE0 + 12);
    glBindTexture(GL_TEXTURE_2D, env ? env->getNativeHandle() : 0);
    if (env)
    {
        // phong_perpixel samples this with an explicit LOD to fake a prefiltered
        // IBL (rougher surface -> blurrier mip). Irrlicht never touches unit 12,
        // so the mipmap min-filter has to be set here or textureLod() silently
        // returns mip 0 and every glossy surface gets a sharp mirror reflection.
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    }

    // Skin scattering LUT (unit 13). CLAMP is not optional: the table's edges
    // are NdotL = -1 / +1 and curvature 0 / max, and a REPEAT wrap there makes
    // the terminator wrap around to the fully-lit end of the table.
    GLExt::ActiveTexture(GL_TEXTURE0 + 13);
    glBindTexture(GL_TEXTURE_2D, m_skinLUT ? m_skinLUT->getNativeHandle() : 0);
    if (m_skinLUT)
    {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    // Prepass (normal + depth) for soft particles and decals. The texture ID is
    // stable across frames; contents update in place when drawPrePass renders.
    GLExt::ActiveTexture(GL_TEXTURE0 + 14);
    glBindTexture(GL_TEXTURE_2D, m_prepassRTT ? m_prepassRTT->getNativeHandle() : 0);

    // Reflection probe atlas + data (units 16/17). Past the 16 samplers ONE
    // shader may use, but units are counted across the whole context (48+ since
    // GL 3.0), and no lit shader reaches 16 samplers.
    ReflectionProbes::get().bind();

    GLExt::ActiveTexture(GL_TEXTURE0);
}

// Skinned meshes carry a per-buffer rigid transform. CSkinnedMesh promotes any
// buffer weighted 1:1 to a single joint out of vertex skinning and bakes that
// joint's matrix into SSkinMeshBuffer::Transformation instead, so the buffer's
// vertices stay at their bind pose. Irrlicht applies it in
// CAnimatedMeshSceneNode::render() as `AbsoluteTransformation * mb->Transformation`
// (see Include/irrlicht/source/Irrlicht/CAnimatedMeshSceneNode.cpp:339).
//
// Every pass below draws mesh buffers directly rather than through render(), so
// each one has to reproduce that multiply. Omitting it leaves rigidly-bound parts
// — gun bodies, magazines, anything parented to one bone — stamped at their bind
// pose while the software-skinned parts (hands, arms) land correctly.
//
// `animMesh` is the node's IAnimatedMesh (null for non-animated nodes); the cast is
// only valid when it reports EAMT_SKINNED.
// The mesh posed for THIS node.
//
// IAnimatedMesh::getMesh(frame) is not an accessor for a skinned mesh: it runs
// animateMesh(frame) + skinMesh() (CSkinnedMesh.cpp:75), i.e. the raw clip pose
// at that frame. A character driven by AnimationSystem or RagdollSystem is posed
// by the APPLICATION (Irrlicht patch #6, setExternalPose) and not by a frame
// number, so re-animating it produces a pose the body was never in.
//
// Frame -1 (return the mesh untouched) is not right either. getMesh(path)
// caches, so every node that loaded the same file shares ONE CSkinnedMesh, and
// after drawAll() its vertices hold whichever node skinned LAST. Every other
// node drawn from it here was stamped in that pose at its own transform: a
// ragdolled corpse put a standing, still-animating cultist into the prepass
// (cutting a hole in decals, SSAO and soft particles) and into the shadow atlas.
//
// getPosedMesh() (Irrlicht patch #7) runs the node's own pose + skin path,
// without advancing time — the same thing render() does before drawing. Since
// patch #9 the node skins into its OWN buffers and only when its joints moved,
// so after the first call in a frame this is a joint re-pose + compare, not a
// software skin (r_skincache 0 restores the old once-per-pass skin).
static irr::scene::IMesh* posedMeshForNode(irr::scene::IAnimatedMeshSceneNode* node)
{
    if (!node || !node->getMesh())
        return nullptr;
    return node->getPosedMesh();
}

// ---------------------------------------------------------------------------
// GPU stage timing for `perf` (FrameProfiler GPU_* stages). Timestamp queries
// at fixed points of draw(); a ring of query sets is read back kRing frames
// later, so nothing ever waits on the GPU. Idle unless a capture is running.
// ---------------------------------------------------------------------------
namespace GpuStageTimer
{
    enum Mark { SHADOW_BEGIN, SHADOW_END, SCENE_BEGIN, SCENE_END, PREPASS_BEGIN, PREPASS_END, FRAME_END, MARK_COUNT };

    constexpr int kRing = 4;
    static GLuint   s_q[kRing][MARK_COUNT] = {};
    static unsigned s_issued[kRing] = {};   // bit per Mark issued in that slot's frame
    static int      s_slot = 0;
    static bool     s_init = false;
    static bool     s_active = false;       // issuing marks this frame

    static bool usable()
    {
        return GLExt::GenQueries && GLExt::QueryCounter && GLExt::GetQueryObjectiv && GLExt::GetQueryObjectui64v;
    }

    // Start of draw(): harvest the slot about to be reused, then decide
    // whether this frame issues marks.
    static void beginFrame()
    {
        s_active = false;
        if (!usable())
            return;
        if (!s_init)
        {
            if (!FrameProfiler::capturing())
                return;
            GLExt::GenQueries(kRing * MARK_COUNT, &s_q[0][0]);
            s_init = true;
        }

        s_slot = (s_slot + 1) % kRing;
        const unsigned all = (1u << MARK_COUNT) - 1u;
        if (s_issued[s_slot] == all)
        {
            GLint ready = 0;
            GLExt::GetQueryObjectiv(s_q[s_slot][FRAME_END], GL_QUERY_RESULT_AVAILABLE, &ready);
            if (ready)
            {
                unsigned long long t[MARK_COUNT] = {};
                for (int m = 0; m < MARK_COUNT; ++m)
                    GLExt::GetQueryObjectui64v(s_q[s_slot][m], GL_QUERY_RESULT, &t[m]);
                auto ms = [&](int a, int b) { return static_cast<double>(t[b] - t[a]) * 1.0e-6; };
                FrameProfiler::add(FrameProfiler::GPU_SHADOW,  ms(SHADOW_BEGIN,  SHADOW_END));
                FrameProfiler::add(FrameProfiler::GPU_SCENE,   ms(SCENE_BEGIN,   SCENE_END));
                FrameProfiler::add(FrameProfiler::GPU_PREPASS, ms(PREPASS_BEGIN, PREPASS_END));
                FrameProfiler::add(FrameProfiler::GPU_FRAME,   ms(SHADOW_BEGIN,  FRAME_END));
            }
        }
        s_issued[s_slot] = 0;
        s_active = FrameProfiler::capturing();
    }

    static void mark(Mark m)
    {
        if (!s_active)
            return;
        GLExt::QueryCounter(s_q[s_slot][m], GL_TIMESTAMP);
        s_issued[s_slot] |= 1u << m;
    }
}

// True when the node's world-space box lies entirely outside one plane of the
// ACTIVE camera's frustum, so the manual passes below can skip it — and, for a
// skinned node, skip the software skin posedMeshForNode() would otherwise pay.
//
// Not ISceneManager::isCulled(): the default EAC_BOX tests against the
// frustum's own AABB, which for a long perspective frustum spans most of the
// level and culls almost nothing. This is the EAC_FRUSTUM_BOX plane test on
// the world box instead. EAC_OFF is still honoured.
//
// A skinned node's box is trustworthy here even though the mesh is shared:
// OnAnimate() and render() both copy it from the mesh right after the node's
// OWN skinMesh(), which ends with updateBoundingBox().
//
// Mesh nodes ONLY - the only kind these passes draw. Not every node has a box
// to read: the traversal starts at the root, which is the CSceneManager itself,
// and its getBoundingBox() returns a reference through a null pointer.
static bool outsideActiveFrustum(irr::scene::ISceneManager* smgr, const irr::scene::ISceneNode* node)
{
    const irr::scene::ESCENE_NODE_TYPE type = node->getType();
    if (type != irr::scene::ESNT_MESH && type != irr::scene::ESNT_OCTREE &&
        type != irr::scene::ESNT_ANIMATED_MESH)
        return false;

    if (node->getAutomaticCulling() == irr::scene::EAC_OFF)
        return false;
    if (node->getAutomaticCulling() & irr::scene::EAC_APP_HIDDEN)   // past the prop draw distance
        return true;

    const irr::scene::ICameraSceneNode* cam = smgr->getActiveCamera();
    if (!cam)
        return false;

    irr::core::aabbox3df box = node->getBoundingBox();
    node->getAbsoluteTransformation().transformBoxEx(box);

    irr::core::vector3df corners[8];
    box.getEdges(corners);

    // Irrlicht's frustum planes face OUTWARD: in front of any one plane with
    // all eight corners means wholly outside.
    const irr::scene::SViewFrustum* frustum = cam->getViewFrustum();
    for (int p = 0; p < irr::scene::SViewFrustum::VF_PLANE_COUNT; ++p)
    {
        bool allOutside = true;
        for (int c = 0; c < 8 && allOutside; ++c)
            allOutside = frustum->planes[p].classifyPointRelation(corners[c]) == irr::core::ISREL3D_FRONT;
        if (allOutside)
            return true;
    }
    return false;
}

// What the shadow atlas is cleared to: "no caster", in the atlas's units of
// linear light-space depth (world units). Anything past a light's radius gets no
// light anyway, so any value well beyond every radius works.
static constexpr float kShadowClearDepth = 1.0e6f;

static irr::core::matrix4 bufferWorldTransform(const irr::core::matrix4& absolute,
                                               irr::scene::IAnimatedMesh* animMesh,
                                               irr::scene::IMesh* mesh,
                                               irr::u32 bufferIndex)
{
    if (!animMesh || !mesh ||
        animMesh->getMeshType() != irr::scene::EAMT_SKINNED ||
        bufferIndex >= mesh->getMeshBufferCount())
        return absolute;

    auto* smb = static_cast<irr::scene::SSkinMeshBuffer*>(mesh->getMeshBuffer(bufferIndex));
    return absolute * smb->Transformation;
}

// Stamps every opaque mesh buffer in the scene into the currently bound render
// target with the depth-only shader, using whatever view/projection transforms
// the driver is already holding. Same traversal as drawPrePass() — see the note
// there on why skinned meshes need a PER-BUFFER world transform.
//
// This is hand-rolled rather than drawAll()-with-SOverrideMaterial because
// SOverrideMaterial CANNOT override a material type: apply() (IVideoDriver.h)
// switches over E_MATERIAL_FLAGS and there is no EMF_ flag for MaterialType, so
// the assignment is silently dropped. The shadow pass used to do exactly that,
// which meant the atlas received the LIT SCENE rendered from the light's point
// of view and the shader's depth compare was reading a red channel.
void RenderManager::drawSceneDepth()
{
    if (m_shadowDepthMat < 0)
        return;

    std::vector<irr::scene::ISceneNode*> nodeStack;
    nodeStack.push_back(m_sceneManager->getRootSceneNode());

    while (!nodeStack.empty())
    {
        irr::scene::ISceneNode* node = nodeStack.back();
        nodeStack.pop_back();

        if (!node->isVisible())
            continue;

        for (auto* child : node->getChildren())
            nodeStack.push_back(child);

        if (node->isDebugObject())
            continue;

        // Props with "Cast Shadows" unticked (collected once per shadow pass
        // by drawShadowPass from PropManager).
        if (m_nonShadowCasters.count(node))
            continue;

        // The shadow camera is the active one here (drawShadowPass sets it and
        // calls render(), which rebuilds its frustum), so this is a cull
        // against the light's cone.
        if (outsideActiveFrustum(m_sceneManager, node))
            continue;

        irr::scene::IMesh*         mesh     = nullptr;
        irr::scene::IAnimatedMesh* animMesh = nullptr;
        const irr::scene::ESCENE_NODE_TYPE ntype = node->getType();
        if (ntype == irr::scene::ESNT_MESH || ntype == irr::scene::ESNT_OCTREE)
            mesh = static_cast<irr::scene::IMeshSceneNode*>(node)->getMesh();
        else if (ntype == irr::scene::ESNT_ANIMATED_MESH)
        {
            auto* animNode = static_cast<irr::scene::IAnimatedMeshSceneNode*>(node);
            animMesh = animNode->getMesh();
            if (animMesh)
                mesh = posedMeshForNode(animNode);
        }
        if (!mesh)
            continue;

        const irr::core::matrix4& absolute = node->getAbsoluteTransformation();
        for (irr::u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
        {
            const irr::video::SMaterial& src = node->getMaterial(b);
            if (src.Wireframe)   // editor markers / selector meshes
                continue;
            irr::video::IMaterialRenderer* rnd = m_driver->getMaterialRenderer(src.MaterialType);
            if (rnd && rnd->isTransparent())
                continue;

            m_driver->setTransform(irr::video::ETS_WORLD,
                bufferWorldTransform(absolute, animMesh, mesh, b));

            const float alphaRef = ShaderMaterialManager::cutoutRef(src);

            irr::video::SMaterial dm;
            dm.MaterialType = static_cast<irr::video::E_MATERIAL_TYPE>(m_shadowDepthMat);
            dm.Lighting     = false;
            if (alphaRef > 0.0f)
            {
                // Cut-out cards (leaves, grass) are single-sided sheets: with
                // front-face culling only the cards whose back faces the light
                // would cast, so draw both sides. The depth shader discards
                // the transparent texels (uAlphaRef via MaterialTypeParam); copy
                // the whole layer so it samples with the source's wrap state.
                dm.FrontfaceCulling  = false;
                dm.BackfaceCulling   = false;
                dm.MaterialTypeParam = alphaRef;
                dm.TextureLayer[0]   = src.TextureLayer[0];
            }
            else
            {
                // Front-face culling renders only back faces — a surface can
                // never shadow itself, so the bias only has to cover solid
                // thickness.
                dm.FrontfaceCulling = true;
                dm.BackfaceCulling  = false;
            }
            m_driver->setMaterial(dm);
            m_driver->drawMeshBuffer(mesh->getMeshBuffer(b));
        }
    }
}

void RenderManager::drawShadowPass()
{
    m_shadowCount = 0;
    for (int s = 0; s < 4; ++s)
        m_shadowRects[s][3] = 0.0f;

    if (m_shadowDepthMat < 0 || !m_shadowMapRTT || !m_shadowCamera || !m_clusteredLights)
        return;

    // Shadow casters were selected by ClusteredLightManager::update() (the four
    // spotlights nearest the camera); their slot index is already baked into the
    // clustered light data texture, so this pass must render exactly those
    // lights into the matching atlas quadrants.
    const int count = m_clusteredLights->shadowCasterCount();
    if (count == 0)
        return;

    // Bring the graph up to date before walking it by hand. This used to fall
    // out of the drawAll() this pass ran per light; the main drawAll() comes
    // AFTER us, so without this every caster is stamped at last frame's
    // transform and pose. Re-running it later with the same timestamp is a
    // zero-delta no-op, which is what already happened when this pass called
    // drawAll() itself.
    if (m_device)
        m_sceneManager->getRootSceneNode()->OnAnimate(m_device->getTimer()->getTime());

    // Props with "Cast Shadows" unticked. Rebuilt every pass rather than cached,
    // so the editor checkbox takes effect immediately and a removed prop can
    // never leave a dangling node pointer behind.
    m_nonShadowCasters.clear();
    m_nonShadowCasters.insert(m_permanentNonShadowCasters.begin(), m_permanentNonShadowCasters.end());
    if (PropManager::Get())
        PropManager::Get()->collectNonShadowCasters(m_nonShadowCasters);

    // Save active camera so we can restore it after the shadow pass.
    irr::scene::ICameraSceneNode* prevCamera = m_sceneManager->getActiveCamera();

    // Clear the whole atlas to "far" once, then render each caster into its
    // quadrant. The atlas holds LINEAR light-space depth in world units (see
    // shadow_depth.frag), so "far" is kShadowClearDepth, not 1.0 — an SColor
    // clear tops out at 1.0, i.e. one metre, hence the raw glClear. Float
    // attachments are not clamped on clear. The colour mask is forced on
    // because glClear honours it; true is also what Irrlicht expects it to be.
    m_driver->setRenderTarget(m_shadowMapRTT, false, true);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(kShadowClearDepth, kShadowClearDepth, kShadowClearDepth, kShadowClearDepth);
    glClear(GL_COLOR_BUFFER_BIT);
    const irr::s32 atlasSize = static_cast<irr::s32>(m_shadowMapRTT->getSize().Width);
    const irr::s32 quad      = atlasSize / 2;

    for (int s = 0; s < count && s < 4; ++s)
    {
        auto* ln = m_clusteredLights->shadowCaster(s);
        if (!ln)
            continue;

        // Current-frame light transform — same derivation ClusteredLightManager
        // used when it selected this caster.
        ln->updateAbsolutePosition();
        const irr::video::SLight& ld = ln->getLightData();
        irr::core::vector3df lightPos = ln->getAbsolutePosition();
        irr::core::vector3df lightDir(0.f, 0.f, 1.f);
        ln->getAbsoluteTransformation().rotateVect(lightDir);
        lightDir.normalize();

        const irr::core::vector3df up = (fabsf(lightDir.Y) < 0.99f)
            ? irr::core::vector3df(0.f, 1.f, 0.f)
            : irr::core::vector3df(1.f, 0.f, 0.f);

        // Perspective projection matching the spotlight's cone.
        // OuterCone is the half-angle in degrees — full FOV is OuterCone * 2.
        const float fovRad   = ld.OuterCone * 2.0f * irr::core::DEGTORAD;
        const float farPlane = ld.Radius > 0.0f ? ld.Radius : 200.0f;
        irr::core::matrix4 lightProj;
        lightProj.buildProjectionMatrixPerspectiveFovLH(fovRad, 1.0f, 0.1f, farPlane);

        m_shadowCamera->setPosition(lightPos);
        m_shadowCamera->setTarget(lightPos + lightDir);
        m_shadowCamera->setUpVector(up);
        m_shadowCamera->setProjectionMatrix(lightProj, false);  // false = perspective
        m_sceneManager->setActiveCamera(m_shadowCamera);

        // render() rebuilds the view matrix from position/target/up and installs
        // ETS_VIEW + ETS_PROJECTION on the driver. drawAll() used to do this for
        // us; the manual traversal below never touches the camera, so the depth
        // shader's gl_ModelViewProjectionMatrix depends on this call.
        m_shadowCamera->updateAbsolutePosition();
        m_shadowCamera->render();

        // Atlas quadrant, in IRRLICHT viewport coords (origin top-left, y down).
        // COpenGLDriver::setViewPort flips y into GL's bottom-left origin
        // (glViewport y = height - top - h), so qy = 0 lands in the TOP half of
        // the GL texture. The shader samples raw GL texture coords, so the rect
        // below is converted back into GL space (glY) — using qy directly made
        // every receiver sample the quadrant opposite the one that was drawn,
        // which is cleared to far depth, so nothing was ever in shadow.
        const irr::s32 qx  = (s & 1) * quad;
        const irr::s32 qy  = (s >> 1) * quad;
        const irr::s32 glY = atlasSize - qy - quad;
        m_driver->setViewPort(irr::core::rect<irr::s32>(qx, qy, qx + quad, qy + quad));

        drawSceneDepth();

        // Read the matrices back off the driver rather than recomposing them —
        // these are the exact transforms the depth stamps above were built with.
        irr::core::matrix4 projView = m_driver->getTransform(irr::video::ETS_PROJECTION);
        projView *= m_driver->getTransform(irr::video::ETS_VIEW);
        m_shadowMats[s] = projView;

        m_shadowRects[s][0] = static_cast<float>(qx) / atlasSize;
        m_shadowRects[s][1] = static_cast<float>(glY) / atlasSize;
        m_shadowRects[s][2] = static_cast<float>(quad) / atlasSize;
        m_shadowRects[s][3] = 1.0f;
        ++m_shadowCount;
    }

    // Restore state.
    m_sceneManager->setActiveCamera(prevCamera);

    // Return to the scene RTT so the main pass continues normally. Reset the
    // viewport explicitly — setRenderTarget is not guaranteed to undo the
    // quadrant viewport set above.
    if (m_sceneRTT)
    {
        m_driver->setRenderTarget(m_sceneRTT, false, false);
        auto sz = m_sceneRTT->getSize();
        m_driver->setViewPort(irr::core::rect<irr::s32>(0, 0, (irr::s32)sz.Width, (irr::s32)sz.Height));
    }
    else
    {
        m_driver->setRenderTarget(nullptr, false, false);
        auto sz = m_driver->getScreenSize();
        m_driver->setViewPort(irr::core::rect<irr::s32>(0, 0, (irr::s32)sz.Width, (irr::s32)sz.Height));
        applyRenderViewport();
    }
}

void RenderManager::drawSkyboxPass(bool useClusters)
{
    // Assumes the scene RTT is bound with a full-screen viewport (drawShadowPass
    // restores that on exit). Renders the 2D skydome + tagged miniature from the
    // parallax-scaled sky camera, then clears depth so drawAll() draws on top.
    auto* mainCam = m_sceneManager->getActiveCamera();
    if (!mainCam || !m_skyCamera)
        return;

    // Build the sky camera: it shares the main camera's orientation + lens, but
    // its origin tracks the main camera scaled about the anchor by 1/scale, so
    // the miniature parallaxes slowly like a distant, full-size world.
    // (Irrlicht world space is left-handed: view direction is target - position.)
    const irr::core::vector3df mainPos = mainCam->getAbsolutePosition();
    const irr::core::vector3df viewDir = mainCam->getTarget() - mainPos;
    const irr::core::vector3df skyPos  = m_skyAnchor + mainPos / m_skyScale;

    m_skyCamera->setNearValue(mainCam->getNearValue());
    m_skyCamera->setFarValue(mainCam->getFarValue());
    m_skyCamera->setFOV(mainCam->getFOV());
    m_skyCamera->setAspectRatio(mainCam->getAspectRatio());
    m_skyCamera->setUpVector(mainCam->getUpVector());
    m_skyCamera->setPosition(skyPos);
    m_skyCamera->setTarget(skyPos + viewDir);

    m_sceneManager->setActiveCamera(m_skyCamera);
    m_skyCamera->updateAbsolutePosition();
    m_skyCamera->render();            // set driver view/proj to the sky camera
    updatePerFrameUBO(useClusters);   // shaders reflect the sky camera basis

    // 2D background: the skydome re-centers on the active camera in its own
    // render() and writes no depth, so it always stays behind the miniature.
    if (m_defaultSkyDome)
    {
        m_defaultSkyDome->updateAbsolutePosition();
        m_driver->setTransform(irr::video::ETS_WORLD, m_defaultSkyDome->getAbsoluteTransformation());
        m_defaultSkyDome->render();
    }

    // The miniature. Buffers are drawn directly rather than via node->render():
    // render() skips transparent buffers outside drawAll() (getSceneNodeRenderPass()
    // returns a non-transparent pass), which would silently drop alpha-blended sky
    // geometry such as scrolling cloud layers. Same workaround as the debug/LDR passes.
    //
    // Transparent buffers are deferred to a second, back-to-front sorted phase so
    // overlapping cloud layers blend in the correct order.
    struct SkyDrawItem
    {
        irr::scene::ISceneNode*   node;
        irr::scene::IMeshBuffer*  buf;
        irr::video::SMaterial     mat;
        irr::core::matrix4        world;   // absolute * skin-buffer transform
        irr::f32                  dist;
    };
    std::vector<SkyDrawItem> transparentItems;

    auto isTransparentMat = [&](const irr::video::SMaterial& m) -> bool
    {
        auto* r = m_driver->getMaterialRenderer(m.MaterialType);
        return r && r->isTransparent();
    };

    auto drawSkyNode = [&](irr::scene::ISceneNode* n)
    {
        n->updateAbsolutePosition();
        const irr::core::matrix4& absolute = n->getAbsoluteTransformation();
        m_driver->setTransform(irr::video::ETS_WORLD, absolute);

        irr::scene::IMesh*         mesh     = nullptr;
        irr::scene::IAnimatedMesh* animMesh = nullptr;
        const auto ntype = n->getType();
        if (ntype == irr::scene::ESNT_ANIMATED_MESH)
        {
            auto* an = static_cast<irr::scene::IAnimatedMeshSceneNode*>(n);
            animMesh = an->getMesh();
            if (animMesh)
                mesh = posedMeshForNode(an);
        }
        else if (ntype == irr::scene::ESNT_MESH || ntype == irr::scene::ESNT_OCTREE)
        {
            mesh = static_cast<irr::scene::IMeshSceneNode*>(n)->getMesh();
        }

        if (!mesh)
        {
            n->render();   // billboards, particles, and other non-mesh nodes
            return;
        }

        for (irr::u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
        {
            const irr::video::SMaterial& mtl = n->getMaterial(b);
            if (isTransparentMat(mtl))
            {
                SkyDrawItem it;
                it.node  = n;
                it.buf   = mesh->getMeshBuffer(b);
                it.mat   = mtl;
                it.world = bufferWorldTransform(absolute, animMesh, mesh, b);
                it.dist  = (n->getAbsolutePosition() - skyPos).getLengthSQ();
                transparentItems.push_back(it);
            }
            else
            {
                m_driver->setTransform(irr::video::ETS_WORLD,
                    bufferWorldTransform(absolute, animMesh, mesh, b));
                m_driver->setMaterial(mtl);
                m_driver->drawMeshBuffer(mesh->getMeshBuffer(b));
            }
        }
    };

    for (size_t i = 0; i < m_skyboxNodes.size(); ++i)
    {
        auto* n = m_skyboxNodes[i];
        if (!n) continue;

        drawSkyNode(n);

        // render()/direct draws cover only the node itself — walk the subtree.
        std::vector<irr::scene::ISceneNode*> stack;
        for (auto* child : n->getChildren())
            stack.push_back(child);
        while (!stack.empty())
        {
            auto* child = stack.back(); stack.pop_back();
            if (!child->isVisible()) continue;
            drawSkyNode(child);
            for (auto* gc : child->getChildren())
                stack.push_back(gc);
        }
    }

    // Transparent sky geometry (cloud layers) — farthest first.
    std::sort(transparentItems.begin(), transparentItems.end(),
        [](const SkyDrawItem& a, const SkyDrawItem& b) { return a.dist > b.dist; });
    for (auto& it : transparentItems)
    {
        m_driver->setTransform(irr::video::ETS_WORLD, it.world);
        m_driver->setMaterial(it.mat);
        m_driver->drawMeshBuffer(it.buf);
    }

    // Restore the main camera + UBO for drawAll().
    m_sceneManager->setActiveCamera(mainCam);
    mainCam->updateAbsolutePosition();
    mainCam->render();
    updatePerFrameUBO(useClusters);

    // Wipe the miniature's depth so the real world always occludes it, regardless
    // of the miniature's tiny actual distances.
    m_driver->clearZBuffer();
}

// Alpha cut-out reference to render a material with in the prepass, or 0 for a
// material that never discards. A cut-out surface MUST discard here too: the
// prepass has one depth channel and no alpha, so a leaf card that skips the test
// stamps its whole quad as solid geometry. Water measures its fog depth and its
// refraction offset against that channel, so the stamped quad reads as an
// occluder in front of the surface, drives the water depth to zero and makes the
// water render perfectly clear — it vanishes behind every leaf card in front of
// it, showing the sky instead.
static float prepassAlphaRef(const irr::video::SMaterial& src)
{
    return ShaderMaterialManager::cutoutRef(src);
}

void RenderManager::drawPrePass()
{
    if (m_prepassMat < 0 || !m_prepassRTT || !m_prePassEnabled)
        return;

    // Clear to (0,0,0,0): depth channel 0 marks "no geometry" (sky) for SSAO.
    m_driver->setRenderTarget(m_prepassRTT, true, true, irr::video::SColor(0, 0, 0, 0));
    int draws = 0;   // `perf` PREPASS_DRAWS

    // Walk the scene graph and draw every opaque mesh buffer with the prepass
    // material — same traversal as drawTransparentPass with the opposite
    // filter. Runs after drawAll(), so camera transforms and animation poses
    // are current (each skinned node is re-skinned by posedMeshForNode — the
    // mesh itself is shared), and hidden node lists (viewmodel/debug/LDR) are skipped via
    // isVisible(). Sky, billboards, and particles never enter this pass.
    std::vector<irr::scene::ISceneNode*> nodeStack;
    nodeStack.push_back(m_sceneManager->getRootSceneNode());

    while (!nodeStack.empty())
    {
        irr::scene::ISceneNode* node = nodeStack.back();
        nodeStack.pop_back();

        if (!node->isVisible())
            continue;

        for (auto* child : node->getChildren())
            nodeStack.push_back(child);

        if (node->isDebugObject())
            continue;

        // Everything the prepass feeds (decals, SSAO, soft particles) is
        // screen-space, so off-screen geometry contributes nothing - and a
        // skinned node skipped here is a software skin not paid. The same goes
        // for geometry behind a wall.
        if (outsideActiveFrustum(m_sceneManager, node) || m_occlusion->hides(node))
            continue;

        irr::scene::IMesh*         mesh     = nullptr;
        irr::scene::IAnimatedMesh* animMesh = nullptr;
        irr::scene::ESCENE_NODE_TYPE ntype = node->getType();
        if (ntype == irr::scene::ESNT_MESH || ntype == irr::scene::ESNT_OCTREE)
            mesh = static_cast<irr::scene::IMeshSceneNode*>(node)->getMesh();
        else if (ntype == irr::scene::ESNT_ANIMATED_MESH)
        {
            auto* animNode = static_cast<irr::scene::IAnimatedMeshSceneNode*>(node);
            animMesh = animNode->getMesh();
            if (animMesh)
                mesh = posedMeshForNode(animNode);
        }
        if (!mesh)
            continue;

        // Which decals may paint this node (DecalManager.h, SURFACE OWNERSHIP).
        const float receiver = m_decalManager
            ? static_cast<float>(m_decalManager->receiverId(node)) : 0.0f;

        const irr::core::matrix4& absolute = node->getAbsoluteTransformation();
        for (irr::u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
        {
            const irr::video::SMaterial& src = node->getMaterial(b);
            if (src.Wireframe)   // editor markers — must not stamp AO boxes
                continue;
            irr::video::IMaterialRenderer* rnd = m_driver->getMaterialRenderer(src.MaterialType);
            if (rnd && rnd->isTransparent())
                continue;

            // Per buffer, not once per node: skinned meshes give each buffer its own
            // transform, and the prepass feeds the soft-particle depth fade, so a
            // buffer stamped at its bind pose carves a phantom silhouette out of
            // every particle drawn in front of it.
            m_driver->setTransform(irr::video::ETS_WORLD,
                bufferWorldTransform(absolute, animMesh, mesh, b));

            const float alphaRef = prepassAlphaRef(src);

            irr::video::SMaterial pm;
            pm.MaterialType     = static_cast<irr::video::E_MATERIAL_TYPE>(m_prepassMat);
            pm.Lighting         = false;
            pm.BackfaceCulling  = src.BackfaceCulling;
            pm.FrontfaceCulling = src.FrontfaceCulling;
            // MaterialTypeParam is free on this EMT_SOLID-based material and is
            // what PrepassCallback reads for uAlphaRef. Copy the whole texture
            // layer, not just the pointer, so the cut-out samples with the source
            // material's own wrap and filter state.
            pm.MaterialTypeParam = alphaRef;
            pm.MaterialTypeParam2 = receiver;
            if (alphaRef > 0.0f)
                pm.TextureLayer[0] = src.TextureLayer[0];
            m_driver->setMaterial(pm);
            m_driver->drawMeshBuffer(mesh->getMeshBuffer(b));
            ++draws;
        }
    }
    FrameProfiler::add(FrameProfiler::PREPASS_DRAWS, draws);
}

// The pre-pass holds the view depth and normal of every opaque pixel, so drawing
// it once with occlusion culling and once without shows exactly what the culling
// would remove from the picture.
void RenderManager::checkOcclusion()
{
    m_occlusionCheck = false;
    if (m_prepassMat < 0 || !m_prepassRTT || !m_prePassEnabled || !m_occlusion->isEnabled())
    {
        spdlog::warn("[occlusion] check needs r_prepass 1 and r_occlusion 1");
        return;
    }

    const irr::core::dimension2du size = m_prepassRTT->getSize();
    const size_t pixels = static_cast<size_t>(size.Width) * size.Height;
    std::vector<float> culled(pixels * 4), full(pixels * 4);

    // drawPrePass() leaves its target bound.
    glReadPixels(0, 0, size.Width, size.Height, GL_RGBA, GL_FLOAT, culled.data());
    m_occlusion->setEnabled(false);
    drawPrePass();
    m_occlusion->setEnabled(true);
    glReadPixels(0, 0, size.Width, size.Height, GL_RGBA, GL_FLOAT, full.data());

    size_t wrong = 0, covered = 0;
    int minX = size.Width, minY = size.Height, maxX = -1, maxY = -1;
    for (size_t i = 0; i < pixels; ++i)
    {
        const float a = culled[i * 4 + 3], b = full[i * 4 + 3];     // view depth, 0 = sky
        covered += b != 0.0f;
        if (std::fabs(a - b) <= 0.001f * std::fabs(b))
            continue;
        ++wrong;
        const int x = static_cast<int>(i % size.Width), y = static_cast<int>(i / size.Width);
        minX = std::min(minX, x); maxX = std::max(maxX, x);
        minY = std::min(minY, y); maxY = std::max(maxY, y);
    }
    if (wrong)
        spdlog::warn("[occlusion] check: {} of {} pixels differ, within ({}, {})-({}, {}) from the bottom left",
                     wrong, pixels, minX, minY, maxX, maxY);
    else
        spdlog::info("[occlusion] check: identical, {} pixels ({} covered)", pixels, covered);
}

void RenderManager::drawPrePassViewmodels()
{
    if (m_prepassMat < 0 || !m_prepassRTT || m_viewmodelNodes.empty() || !m_prePassEnabled)
        return;

    // Keep the opaque prepass colors; reset only depth so viewmodels stamp on
    // top — mirroring the main pass's clearZBuffer before the viewmodel pass.
    m_driver->setRenderTarget(m_prepassRTT, false, false);
    m_driver->clearZBuffer();

    for (auto* n : m_viewmodelNodes)
    {
        if (!n->isVisible())
            continue;

        irr::scene::IMesh*         mesh     = nullptr;
        irr::scene::IAnimatedMesh* animMesh = nullptr;
        const auto ntype = n->getType();
        if (ntype == irr::scene::ESNT_ANIMATED_MESH)
        {
            auto* a = static_cast<irr::scene::IAnimatedMeshSceneNode*>(n);
            animMesh = a->getMesh();
            if (animMesh)
                mesh = posedMeshForNode(a);
        }
        else if (ntype == irr::scene::ESNT_MESH || ntype == irr::scene::ESNT_OCTREE)
            mesh = static_cast<irr::scene::IMeshSceneNode*>(n)->getMesh();
        if (!mesh)
            continue;

        const irr::core::matrix4& absolute = n->getAbsoluteTransformation();
        for (irr::u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
        {
            const irr::video::SMaterial& src = n->getMaterial(b);
            irr::video::IMaterialRenderer* rnd = m_driver->getMaterialRenderer(src.MaterialType);
            if ((rnd && rnd->isTransparent()) || src.Wireframe)
                continue;
            m_driver->setTransform(irr::video::ETS_WORLD,
                bufferWorldTransform(absolute, animMesh, mesh, b));
            const float alphaRef = prepassAlphaRef(src);

            irr::video::SMaterial pm;
            pm.MaterialType     = static_cast<irr::video::E_MATERIAL_TYPE>(m_prepassMat);
            pm.Lighting         = false;
            pm.BackfaceCulling  = src.BackfaceCulling;
            pm.FrontfaceCulling = src.FrontfaceCulling;
            // MaterialTypeParam is free on this EMT_SOLID-based material and is
            // what PrepassCallback reads for uAlphaRef. Copy the whole texture
            // layer, not just the pointer, so the cut-out samples with the source
            // material's own wrap and filter state.
            pm.MaterialTypeParam = alphaRef;
            // No decal ever belongs to a viewmodel; a world decal behind the
            // gun must not paint it.
            pm.MaterialTypeParam2 = static_cast<float>(DecalManager::RECEIVER_UNOWNED);
            if (alphaRef > 0.0f)
                pm.TextureLayer[0] = src.TextureLayer[0];
            m_driver->setMaterial(pm);
            m_driver->drawMeshBuffer(mesh->getMeshBuffer(b));
        }
    }
}

void RenderManager::drawSSAO()
{
    if (m_ssaoGenMat < 0 || m_ssaoBlurMat < 0 || !m_ssaoRTT[0] || !m_ssaoRTT[1] || !m_prepassRTT)
        return;

    // --- AO generation: prepass → half-res raw AO ---
    m_driver->setRenderTarget(m_ssaoRTT[0], true, false, irr::video::SColor(0));
    {
        irr::video::SMaterial mat;
        mat.MaterialType    = static_cast<irr::video::E_MATERIAL_TYPE>(m_ssaoGenMat);
        mat.setTexture(0, m_prepassRTT);
        mat.ZBuffer         = 0;
        mat.ZWriteEnable    = false;
        mat.Lighting        = false;
        mat.BackfaceCulling = false;
        m_driver->setMaterial(mat);
        drawFullscreenQuad();
    }

    // --- Depth-aware blur: raw AO + prepass depth → blurred AO ---
    m_driver->setRenderTarget(m_ssaoRTT[1], true, false, irr::video::SColor(0));
    {
        irr::video::SMaterial mat;
        mat.MaterialType    = static_cast<irr::video::E_MATERIAL_TYPE>(m_ssaoBlurMat);
        mat.setTexture(0, m_ssaoRTT[0]);
        mat.setTexture(1, m_prepassRTT);
        mat.ZBuffer         = 0;
        mat.ZWriteEnable    = false;
        mat.Lighting        = false;
        mat.BackfaceCulling = false;
        m_driver->setMaterial(mat);
        drawFullscreenQuad();
    }

    // Bind the blurred AO to raw unit 13 for the ssao_apply chain pass
    // (bilinear upsample to full res happens in the sampler).
    if (GLExt::ActiveTexture)
    {
        GLExt::ActiveTexture(GL_TEXTURE0 + 13);
        glBindTexture(GL_TEXTURE_2D, m_ssaoRTT[1]->getNativeHandle());
        GLExt::ActiveTexture(GL_TEXTURE0);
    }
}

void RenderManager::drawFullscreenQuad()
{
    // Vertices in NDC space [-1,1] with identity transforms set before this call.
    // UV Y is pre-flipped here to compensate for OpenGL RTT origin convention.
    irr::video::S3DVertex verts[4] = {
        { {-1.0f, -1.0f, 0.0f}, {0,0,-1}, irr::video::SColor(255,255,255,255), {0.0f, 0.0f} },
        { { 1.0f, -1.0f, 0.0f}, {0,0,-1}, irr::video::SColor(255,255,255,255), {1.0f, 0.0f} },
        { { 1.0f,  1.0f, 0.0f}, {0,0,-1}, irr::video::SColor(255,255,255,255), {1.0f, 1.0f} },
        { {-1.0f,  1.0f, 0.0f}, {0,0,-1}, irr::video::SColor(255,255,255,255), {0.0f, 1.0f} },
    };
    irr::u16 indices[6] = { 0, 1, 2, 0, 2, 3 };
    m_driver->drawVertexPrimitiveList(verts, 4, indices, 2,
        irr::video::EVT_STANDARD, irr::scene::EPT_TRIANGLES, irr::video::EIT_16BIT);
}


// Debug: draw m_prepassRTT straight over the finished frame. Reuses the "blit"
// post-process material so the quad's UV flip (RTTs are stored bottom-up) and
// the sampler binding are the ones the rest of the chain already uses.
// rgb = view-space normal, alpha = linear view depth — geometry silhouettes read
// clearly, so a phantom in this buffer is visible as a phantom on screen.
// Draws every hair buffer a SECOND time, alpha-blended, to recover the soft
// fringe the cut-out throws away.
//
// Why two passes at all: this asset's hair texture is 72% fully transparent,
// 24% partial and only 3% opaque, so three quarters of the authored coverage
// lives in the gradient between strands. An alpha test keeps none of it and the
// silhouette turns into stair-stepped card edges — and with AntiAlias = 0 there
// is no MSAA to fall back on, so alpha-to-coverage is unavailable and hashed
// alpha would just be noise without TAA.
//
// So: the core pass (drawn inside drawAll with the solid geometry) writes depth
// for the dense part, and this pass blends everything above a near-zero
// threshold on top with depth test but NO depth write. The material's depth
// func is ECFN_LESS rather than the default LESSEQUAL, so the core's own texels
// fail the test and are not blended over themselves a second time.
//
// Buffers are not sorted against each other. Hair self-sorting needs per-strand
// ordering to be correct and is not worth a sort per frame here; the visible
// error is confined to overlapping fringes of the same head.
void RenderManager::drawHairBlendPass()
{
    if (m_hairBlendMat < 0 || m_hairCoreMat < 0)
    {
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            spdlog::warn("drawHairBlendPass: no hair materials (core={} blend={}) - "
                         "hair keeps hard cut-out edges", m_hairCoreMat, m_hairBlendMat);
        }
        return;
    }

    irr::u32 drawn = 0;

    std::vector<irr::scene::ISceneNode*> nodeStack;
    nodeStack.push_back(m_sceneManager->getRootSceneNode());

    while (!nodeStack.empty())
    {
        irr::scene::ISceneNode* node = nodeStack.back();
        nodeStack.pop_back();

        if (!node->isVisible())
            continue;

        for (auto* child : node->getChildren())
            nodeStack.push_back(child);

        if (node->isDebugObject())
            continue;

        irr::scene::IMesh*         mesh     = nullptr;
        irr::scene::IAnimatedMesh* animMesh = nullptr;
        const irr::scene::ESCENE_NODE_TYPE ntype = node->getType();
        if (ntype == irr::scene::ESNT_MESH || ntype == irr::scene::ESNT_OCTREE)
            mesh = static_cast<irr::scene::IMeshSceneNode*>(node)->getMesh();
        else if (ntype == irr::scene::ESNT_ANIMATED_MESH)
        {
            auto* animNode = static_cast<irr::scene::IAnimatedMeshSceneNode*>(node);
            animMesh = animNode->getMesh();
            if (animMesh)
                mesh = posedMeshForNode(animNode);
        }
        if (!mesh)
            continue;

        const irr::core::matrix4& absolute = node->getAbsoluteTransformation();

        for (irr::u32 b = 0; b < mesh->getMeshBufferCount() && b < node->getMaterialCount(); ++b)
        {
            const irr::video::SMaterial& src = node->getMaterial(b);
            if (static_cast<irr::s32>(src.MaterialType) != m_hairCoreMat)
                continue;

            // Copy the buffer's own material so the textures, the wrap modes and
            // the MaterialTypeParams tuning all carry over unchanged — this pass
            // must shade identically to the core, only its alpha differs.
            irr::video::SMaterial m = src;
            m.MaterialType    = static_cast<irr::video::E_MATERIAL_TYPE>(m_hairBlendMat);
            m.ZWriteEnable    = false;
            m.ZBuffer         = irr::video::ECFN_LESS;
            m.BackfaceCulling = false;

            // Mode 3 keeps hair.frag but removes the depth test, isolating the
            // one remaining variable: if the hair appears here and not at
            // mode 0, depth is rejecting the fringe; if it stays bald, the
            // fragments are dying inside the shader.
            if (m_hairDebugMode == 3)
            {
                m.ZBuffer = irr::video::ECFN_ALWAYS;
            }
            else if (m_hairDebugMode > 0)
            {
                // Strip the shader out: plain fixed-function, no texture, no
                // lighting. Whatever this draws is the geometry this pass is
                // actually putting on screen, with nothing in hair.frag able to
                // discard it. Mode 1 also ignores depth.
                m = irr::video::SMaterial();
                m.MaterialType    = irr::video::EMT_SOLID;
                m.Lighting        = false;
                m.ZWriteEnable    = false;
                m.ZBuffer         = (m_hairDebugMode == 1) ? irr::video::ECFN_ALWAYS
                                                           : irr::video::ECFN_LESS;
                m.BackfaceCulling = false;
            }

            // MaterialTypeParams[0] is MaterialTypeParam, which this material
            // type hands to glAlphaFunc as the alpha reference. Hair keeps its
            // roughness there, so leaving it alone would alpha-test the fringe
            // away at 0.32 and this whole pass would be invisible. Zero the
            // reference and move roughness to slot 4, where HairShaderCallback
            // reads it when uBlendPass is set.
            m.MaterialTypeParams[4] = src.MaterialTypeParams[0];
            m.MaterialTypeParams[0] = 0.0f;

            // Per buffer, not once per node: a skinned mesh gives each buffer its
            // own transform, and a buffer drawn at its bind pose puts the fringe
            // somewhere the head is not.
            m_driver->setTransform(irr::video::ETS_WORLD,
                bufferWorldTransform(absolute, animMesh, mesh, b));
            m_driver->setMaterial(m);
            m_driver->drawMeshBuffer(mesh->getMeshBuffer(b));
            ++drawn;
        }
    }

    // Report only when the count CHANGES, so it is one line at startup and one
    // more if hair ever stops being drawn, rather than a line every frame.
    static irr::u32 lastDrawn = 0xFFFFFFFFu;
    if (drawn != lastDrawn)
    {
        lastDrawn = drawn;
        spdlog::info("drawHairBlendPass: blending {} hair buffer(s)", drawn);
    }
}

// Blits the shadow atlas into the top-left quarter of the frame.
//
// This exists to answer one question: is the atlas holding DEPTH, or is it
// holding a shaded render of the scene from the light's point of view?
// drawShadowPass() installs the depth shader through SOverrideMaterial, and
// SOverrideMaterial::apply() (IVideoDriver.h) copies only the fields named in
// EnableFlags — there is no case for MaterialType and no EMF_ flag for it. If
// what appears here is recognisable scene colour rather than a smooth grey
// depth ramp, the override is not landing and the depth shader is not running.
//
// Expected when correct: a greyscale gradient, near the light dark and far
// bright, with object silhouettes as flat-ish shapes and no colour at all.
// Reads the shadow atlas back off the GPU, reports what is actually in it, and
// writes a downsampled PNG beside the executable.
//
// The overlay above cannot settle the question on its own: an R32F texture blits
// as (R, 0, 0, 1), so BOTH a depth ramp and a scene render show up as red shapes
// on a red field. The discriminator is high-frequency detail. A depth render is
// smooth — neighbouring texels on one surface differ by a fraction of a percent —
// while a shaded render carries albedo texture detail and is one to two orders of
// magnitude noisier. That number is printed below.
void RenderManager::registerNonShadowCaster(irr::scene::ISceneNode* node)
{
    if (node)
        m_permanentNonShadowCasters.insert(node);
}

void RenderManager::unregisterNonShadowCaster(irr::scene::ISceneNode* node)
{
    m_permanentNonShadowCasters.erase(node);
}

void RenderManager::dumpShadowAtlas()
{
    if (!m_shadowMapRTT || !GLExt::ActiveTexture)
    {
        spdlog::error("dumpShadowAtlas: no shadow atlas (is a shadow-casting spotlight in the scene?)");
        return;
    }

    const irr::core::dimension2du sz = m_shadowMapRTT->getSize();
    const irr::u32 w = sz.Width, h = sz.Height;
    std::vector<float> texels(static_cast<size_t>(w) * h, 0.0f);

    // Unit 15: above everything the renderer binds per frame (8-10 clusters,
    // 11 shadow, 12 env, 13 skin LUT, 14 prepass), so nothing is disturbed.
    GLExt::ActiveTexture(GL_TEXTURE0 + 15);
    glBindTexture(GL_TEXTURE_2D, m_shadowMapRTT->getNativeHandle());
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, GL_FLOAT, texels.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    GLExt::ActiveTexture(GL_TEXTURE0);

    // The atlas holds linear light-space depth in world units; texels no caster
    // reached still hold kShadowClearDepth. Stats are over covered texels only.
    const float clearThreshold = kShadowClearDepth * 0.5f;
    auto covered = [clearThreshold](float v) { return v < clearThreshold; };

    double sum = 0.0;
    float  lo = 1e30f, hi = -1e30f;
    size_t atClear = 0;
    double varSum  = 0.0;        // mean |difference| between horizontal neighbours
    size_t varCount = 0;

    for (irr::u32 y = 0; y < h; ++y)
    {
        for (irr::u32 x = 0; x < w; ++x)
        {
            const float v = texels[static_cast<size_t>(y) * w + x];
            if (!covered(v))
            {
                ++atClear;
                continue;
            }
            sum += v;
            if (v < lo) lo = v;
            if (v > hi) hi = v;

            // Only compare pairs where both texels hold geometry: the step at a
            // silhouette edge is real detail in a depth map too.
            if (x + 1 < w)
            {
                const float v2 = texels[static_cast<size_t>(y) * w + x + 1];
                if (covered(v2))
                {
                    varSum += fabs(v2 - v);
                    ++varCount;
                }
            }
        }
    }

    const size_t total    = static_cast<size_t>(w) * h;
    const size_t nCovered = total - atClear;
    const double mean     = nCovered ? sum / static_cast<double>(nCovered) : 0.0;
    const double neighbourDelta = varCount ? varSum / static_cast<double>(varCount) : 0.0;
    if (!nCovered) { lo = hi = 0.0f; }

    spdlog::info("shadow atlas {}x{}: covered {:.1f}%, linear depth min={:.3f} max={:.3f} mean={:.3f} (world units)",
        w, h, 100.0 * nCovered / total, lo, hi, mean);
    spdlog::info("  mean |neighbour delta| over covered texels = {:.5f} ({} pairs)",
        neighbourDelta, varCount);
    spdlog::info("  covered depths should lie within each light's radius; a [0,1] "
                 "colour-like spread means the depth shader is not landing");

    // Mapping probe: do the shadow matrix + atlas rect the RECEIVERS use land
    // on what the caster pass actually drew? Casts a 9x9 grid of rays across
    // each caster's cone, projects each hit exactly as
    // shadowFactorPCF() does, and checks the atlas there holds a depth at or
    // behind the hit (the caster pass stores back faces) rather than the
    // clear. The opposite half of the atlas is sampled too, which is where the
    // pre-2026-12-01 rect pointed (Irrlicht's viewport y flip was not undone).
    if (m_clusteredLights)
    {
        for (int s = 0; s < m_shadowCount && s < 4; ++s)
        {
            auto* ln = m_clusteredLights->shadowCaster(s);
            if (!ln || m_shadowRects[s][3] < 0.5f)
                continue;

            const irr::video::SLight& ld = ln->getLightData();
            const irr::core::vector3df lp = ln->getAbsolutePosition();
            irr::core::vector3df fwd(0.f, 0.f, 1.f);
            ln->getAbsoluteTransformation().rotateVect(fwd);
            fwd.normalize();
            const irr::core::vector3df upRef = (fabsf(fwd.Y) < 0.99f)
                ? irr::core::vector3df(0.f, 1.f, 0.f) : irr::core::vector3df(1.f, 0.f, 0.f);
            irr::core::vector3df right = upRef.crossProduct(fwd);
            right.normalize();
            const irr::core::vector3df up2 = fwd.crossProduct(right);
            const float range   = ld.Radius > 0.0f ? ld.Radius : 200.0f;
            const float tanHalf = tanf(ld.OuterCone * 0.5f * irr::core::DEGTORAD);

            const float* rect = m_shadowRects[s];
            auto sampleAt = [&](float rectY, float sx, float sy)
            {
                const float u = rect[0] + sx * rect[2];
                const float v = rectY   + sy * rect[2];
                const irr::s32 tx = irr::core::clamp(static_cast<irr::s32>(u * w), 0, static_cast<irr::s32>(w) - 1);
                const irr::s32 ty = irr::core::clamp(static_cast<irr::s32>(v * h), 0, static_cast<irr::s32>(h) - 1);
                return texels[static_cast<size_t>(ty) * w + tx];   // row 0 = GL t = 0
            };

            // The window depth the atlas used to hold, for the old-bias verdict:
            // Irrlicht's LH projection (near 0.1, far = radius) maps view depth d
            // to D3D-style [0,1] NDC, which GL then maps into [0.5, 1].
            const float nearZ = 0.1f, farZ = range;
            auto oldWindowDepth = [&](float d)
            {
                return 0.5f + 0.5f * farZ * (d - nearZ) / ((farZ - nearZ) * d);
            };

            int rays = 0, hits = 0, agreeNow = 0, agreeOpposite = 0;
            int receivers = 0, shadowedNow = 0, shadowedOld = 0;
            float closestGap = 1e30f;
            // A 9x9 grid across the cone (corners outside the circle skipped).
            for (int gy = -4; gy <= 4; ++gy)
            for (int gx = -4; gx <= 4; ++gx)
            {
                const float ox = gx / 4.0f, oy = gy / 4.0f;
                if (ox * ox + oy * oy > 1.0f)
                    continue;
                ++rays;
                irr::core::vector3df dir = fwd + (right * ox + up2 * oy) * tanHalf;
                dir.normalize();
                irr::core::vector3df hit;
                if (!getNodeFromRaycast(lp + dir * 0.3f, lp + dir * range, hit))
                    continue;
                float clip[4];
                m_shadowMats[s].transformVect(clip, hit);
                if (clip[3] <= 0.0f)
                    continue;
                ++hits;
                const float d  = clip[3];   // linear light-space depth of the hit
                const float sx = clip[0] / d * 0.5f + 0.5f;
                const float sy = clip[1] / d * 0.5f + 0.5f;
                const float dNow      = sampleAt(rect[1], sx, sy);
                const float dOpposite = sampleAt(1.0f - rect[1] - rect[2], sx, sy);
                if (covered(dNow) && dNow >= d - 0.05f)           ++agreeNow;
                if (covered(dOpposite) && dOpposite >= d - 0.05f) ++agreeOpposite;

                // A receiver BEHIND the caster: walk on along the same ray (so
                // it projects to the same texel) to the first surface past the
                // stored depth. It must come out shadowed.
                if (!covered(dNow))
                    continue;
                irr::core::vector3df from = hit;
                for (int k = 0; k < 4; ++k)
                {
                    irr::core::vector3df next;
                    if (!getNodeFromRaycast(from + dir * 0.02f, lp + dir * range, next))
                        break;
                    float c2[4];
                    m_shadowMats[s].transformVect(c2, next);
                    if (c2[3] > dNow + 0.001f)
                    {
                        ++receivers;
                        closestGap = (std::min)(closestGap, c2[3] - dNow);
                        if (c2[3] - m_shadowBias > dNow)
                            ++shadowedNow;
                        if (oldWindowDepth(c2[3]) - 0.002f > oldWindowDepth(dNow))
                            ++shadowedOld;
                        break;
                    }
                    from = next;
                }
            }
            spdlog::info("  slot {} (rect y {:.2f}): {} of {} probe rays hit geometry; the atlas holds "
                         "that geometry at the receivers' mapping for {}, at the opposite half for {}",
                         s, rect[1], hits, rays, agreeNow, agreeOpposite);
            if (receivers)
                spdlog::info("    {} receiver(s) behind a caster (closest {:.2f} behind it): shadowed by "
                             "the linear test for {}, by the old NDC bias for {}",
                             receivers, closestGap, shadowedNow, shadowedOld);
        }
    }

    // Downsampled PNG so the file stays reasonable at a 4096 atlas.
    const irr::u32 step = (w > 1024) ? w / 1024 : 1;
    const irr::u32 ow = w / step, oh = h / step;
    irr::video::IImage* img = m_driver->createImage(
        irr::video::ECF_A8R8G8B8, irr::core::dimension2du(ow, oh));
    if (img)
    {
        for (irr::u32 y = 0; y < oh; ++y)
            for (irr::u32 x = 0; x < ow; ++x)
            {
                // Linear depth scaled by the deepest covered texel; uncovered = white.
                const float v = texels[static_cast<size_t>(y * step) * w + x * step];
                const float n = covered(v) && hi > 0.0f ? v / hi : 1.0f;
                const irr::u32 g = static_cast<irr::u32>(
                    irr::core::clamp(n, 0.0f, 1.0f) * 255.0f);
                img->setPixel(x, y, irr::video::SColor(255, g, g, g));
            }
        const char* path = "shadow_atlas_dump.png";
        if (m_driver->writeImageToFile(img, path))
            spdlog::info("  wrote {} ({}x{}, greyscale)", path, ow, oh);
        else
            spdlog::error("  failed to write shadow_atlas_dump.png");
        img->drop();
    }
}

void RenderManager::drawShadowAtlasDebugOverlay()
{
    if (!m_showShadowAtlas || !m_shadowMapRTT)
        return;

    m_driver->setRenderTarget(nullptr, false, false);
    applyRenderViewport();

    const irr::core::dimension2du screen = m_driver->getScreenSize();
    const irr::s32 side = static_cast<irr::s32>(
        (screen.Height < screen.Width ? screen.Height : screen.Width) / 2);

    m_driver->enableMaterial2D();
    m_driver->draw2DImage(m_shadowMapRTT,
        irr::core::rect<irr::s32>(0, 0, side, side),
        irr::core::rect<irr::s32>(0, 0,
            static_cast<irr::s32>(m_shadowMapRTT->getSize().Width),
            static_cast<irr::s32>(m_shadowMapRTT->getSize().Height)));
    m_driver->enableMaterial2D(false);
}

void RenderManager::drawPrePassDebugOverlay()
{
    if (!m_showPrePass || !m_prepassRTT)
        return;

    irr::s32 blitMat = -1;
    for (const auto& pass : m_postProcessPasses)
        if (pass.name == "blit") { blitMat = pass.materialTypeIndex; break; }
    if (blitMat < 0)
        return;

    m_driver->setRenderTarget(nullptr, false, false);
    applyRenderViewport();

    irr::video::SMaterial mat;
    mat.MaterialType    = static_cast<irr::video::E_MATERIAL_TYPE>(blitMat);
    mat.setTexture(0, m_prepassRTT);
    mat.ZBuffer         = 0;
    mat.ZWriteEnable    = false;
    mat.Lighting        = false;
    mat.BackfaceCulling = false;
    m_driver->setMaterial(mat);
    drawFullscreenQuad();
}

// Post-process filter kernels tap outside the frame at the screen border: FXAA
// walks up to ~28 texels along an edge, sharpen and the bloom blurs reach one to
// several. SMaterialLayer defaults TextureWrapU/V to ETC_REPEAT, so those taps
// wrapped around and pulled in pixels from the OPPOSITE edge of the screen --
// visible as a thin band of foreign colour bleeding along all four borders.
// Clamp instead so an out-of-range tap repeats the edge texel.
//
// Bilinear filtering is left on deliberately: FXAA resolves its edge by sampling
// at a fractional texel offset, and point sampling would silently reduce the
// whole pass to a no-op.
static void clampPostProcessSampling(irr::video::SMaterial& mat)
{
    for (irr::u32 i = 0; i < irr::video::MATERIAL_MAX_TEXTURES; ++i)
    {
        mat.TextureLayer[i].TextureWrapU = irr::video::ETC_CLAMP_TO_EDGE;
        mat.TextureLayer[i].TextureWrapV = irr::video::ETC_CLAMP_TO_EDGE;
        mat.TextureLayer[i].BilinearFilter = true;
    }
}

void RenderManager::runPostProcessChain()
{
    if (!m_sceneRTT)
        return;

    // Collect enabled passes
    std::vector<PostProcessPass*> activePasses;
    for (auto& pass : m_postProcessPasses)
        if (pass.enabled)
            activePasses.push_back(&pass);

    if (activePasses.empty())
        return;

    const int N = static_cast<int>(activePasses.size());

    for (int i = 0; i < N; ++i)
    {
        PostProcessPass* pass = activePasses[i];
        const bool isLast = (i == N - 1);

        irr::video::ITexture* src = (i == 0) ? m_sceneRTT : m_ppRTT[(i - 1) % 2];
        irr::video::ITexture* dst = isLast ? nullptr : m_ppRTT[i % 2];

        m_driver->setRenderTarget(dst, isLast ? false : true, false, irr::video::SColor(0));
        if (isLast)
            applyRenderViewport();

        // Vertex shader uses gl_Position = gl_Vertex directly (NDC bypass),
        // so no matrix setup is needed. Depth test and lighting must be off
        // so post-process fragments are never rejected by scene depth values.
        irr::video::SMaterial mat;
        mat.MaterialType    = static_cast<irr::video::E_MATERIAL_TYPE>(pass->materialTypeIndex);
        mat.setTexture(0, src);
        if (pass->needsOriginalScene)
            mat.setTexture(1, m_sceneRTT);
        mat.ZBuffer          = 0;
        mat.ZWriteEnable     = false;
        mat.Lighting         = false;
        mat.BackfaceCulling  = false;
        clampPostProcessSampling(mat);
        m_driver->setMaterial(mat);

        drawFullscreenQuad();
    }
}

void RenderManager::updateUnderwaterPass()
{
    m_underwaterActive = false;

    // Game mode only. GameplaySystem refills m_waterVolumes from inside the
    // game-mode gate and nothing clears it on the switch back, so without this
    // the editor camera would dive into the last session's pools.
    const bool gameMode = Engine::Get() && Engine::Get()->isGameMode();

    auto* cam = m_sceneManager->getActiveCamera();
    irr::core::matrix4 invView;
    if (gameMode && m_underwaterEnabled && m_underwaterCallback && cam && !m_waterVolumes.empty()
        && cam->getViewMatrix().getInverse(invView))
    {
        const float tanY  = tanf(cam->getFOV() * 0.5f);
        const float tanX  = tanY * cam->getAspectRatio();
        const float nearZ = cam->getNearValue();

        // Test the NEAR-PLANE CORNERS, not the eye. With the eye a hair above the
        // waterline the bottom of the screen is already inside the water, and the
        // shader splits the frame per pixel from there — so the pass has to be on
        // whenever any of the near plane is wet. This is also what keeps it from
        // strobing: nothing here is a single point sitting on the surface.
        irr::core::vector3df corners[4];
        const float sx[4] = { -1.0f,  1.0f, -1.0f, 1.0f };
        const float sy[4] = { -1.0f, -1.0f,  1.0f, 1.0f };
        for (int i = 0; i < 4; ++i)
        {
            corners[i].set(sx[i] * tanX * nearZ, sy[i] * tanY * nearZ, nearZ);
            invView.transformVect(corners[i]);
        }

        // The shader ripples the waterline up to 1.6 * ripple * near-plane
        // height above the box top; test against the lifted box so a crest
        // never reaches the screen while the pass is still off.
        const float crest = 1.6f * m_underwaterCallback->ripple * 2.0f * tanY * nearZ;

        const WaterVolume* volume = nullptr;
        for (const auto& v : m_waterVolumes)
        {
            irr::core::aabbox3df lifted = v.bounds;
            lifted.MaxEdge.Y += crest;
            for (const auto& c : corners)
            {
                if (lifted.isPointInside(c))
                {
                    volume = &v;
                    break;
                }
            }
            if (volume)
                break;
        }

        if (volume)
        {
            m_underwaterActive = true;

            UnderwaterCallback& cb = *m_underwaterCallback;
            memcpy(cb.invView, invView.pointer(), 16 * sizeof(float));
            cb.projTan[0]   = tanX;
            cb.projTan[1]   = tanY;
            cb.nearZ        = nearZ;
            cb.prepassValid = m_prePassEnabled ? 1.0f : 0.0f;
            cb.boxMin[0] = volume->bounds.MinEdge.X; cb.boxMin[1] = volume->bounds.MinEdge.Y; cb.boxMin[2] = volume->bounds.MinEdge.Z;
            cb.boxMax[0] = volume->bounds.MaxEdge.X; cb.boxMax[1] = volume->bounds.MaxEdge.Y; cb.boxMax[2] = volume->bounds.MaxEdge.Z;
            memcpy(cb.shallowColor, volume->shallowColor, sizeof(cb.shallowColor));
            memcpy(cb.deepColor,    volume->deepColor,    sizeof(cb.deepColor));
            cb.fogStart = volume->fogStart;
            cb.fogEnd   = volume->fogEnd;
        }
    }

    setPostProcessPassEnabled("underwater", m_underwaterActive);
}

void RenderManager::measureAndAdaptExposure(irr::f32 dt)
{
    // --- Render 8x8 scene sample into the 1x1 luminance RTT ---
    m_driver->setRenderTarget(m_lumRTT, true, false, irr::video::SColor(0));

    irr::video::SMaterial mat;
    mat.MaterialType   = static_cast<irr::video::E_MATERIAL_TYPE>(m_lumMaterial);
    mat.setTexture(0, m_sceneRTT);
    mat.ZBuffer        = 0;
    mat.ZWriteEnable   = false;
    mat.Lighting       = false;
    mat.BackfaceCulling = false;
    m_driver->setMaterial(mat);
    drawFullscreenQuad();

    m_driver->setRenderTarget(nullptr, false, false);

    // --- Read back the single encoded pixel ---
    void* pixels = m_lumRTT->lock(irr::video::ETLM_READ_ONLY);
    if (!pixels)
        return;

    // Stored as RGBA bytes; value is written to all channels so bytes[0] = R is reliable.
    float encoded = static_cast<irr::u8*>(pixels)[0] / 255.0f;
    m_lumRTT->unlock();

    // --- Decode log2-average luminance and compute target exposure ---
    float avgLogLum = encoded * 20.0f - 10.0f;
    float avgLum    = std::pow(2.0f, avgLogLum);

    // key=0.18 maps 18% grey to exposure 1.0
    static constexpr float KEY = 0.18f;
    float target = irr::core::clamp(KEY / std::max(avgLum, 0.0001f), m_minExposure, m_maxExposure);

    // --- Exponential approach — frame-rate independent ---
    float speed = (target > m_adaptedExposure) ? m_adaptSpeedUp : m_adaptSpeedDown;
    m_adaptedExposure += (target - m_adaptedExposure) * (1.0f - std::exp(-speed * dt));

    m_tonemapCallback->exposure = m_adaptedExposure;
}

RenderManager::RenderManager(const std::string& name, const std::string& args) :
	m_drawDebugStatistics(false),
	m_defaultCamera(nullptr),
	m_device(nullptr),
	m_gui(nullptr),
	m_driver(nullptr),
	m_gpu(nullptr),
	m_sceneManager(nullptr),
	m_shaderConstantCallBack(nullptr),
	m_waterCallback(nullptr),
	m_terrainCallback(nullptr),
	m_backgroundColor(255, 37, 37, 37),
	m_assimpLoader(nullptr)
{
    if (s_Instance)
    {
        Utility::Error("Pointer to class \'RenderManager\' is invalid");
    }
    s_Instance = this;

    try
    {
        std::ifstream ifs_render("config/render.xml");
        cereal::XMLInputArchive render_config(ifs_render);

        render_config(m_configuration);

        // A later addition, so it lives OUTSIDE value0 (see the note in
        // RenderConfiguration::serialize). A config written before this setting
        // existed simply has no such node; that throw is expected and must not
        // reach the outer handler, which would discard every other setting.
        try
        {
            render_config(cereal::make_nvp("textureQuality", m_configuration.textureQuality));
        }
        catch (cereal::Exception&)
        {
            m_configuration.textureQuality = RenderConfiguration().textureQuality;
            spdlog::info("render.xml predates textureQuality; defaulting to Full");
        }
        try
        {
            render_config(cereal::make_nvp("propCullDistance", m_configuration.propCullDistance));
        }
        catch (cereal::Exception&)
        {
            m_configuration.propCullDistance = RenderConfiguration().propCullDistance;
        }
    }
    catch (cereal::Exception& ex)
    {
        spdlog::warn("Failed to load render configuration: {}, default values used", ex.what());

        m_configuration = RenderConfiguration();

        std::ofstream ofs_render("config/render.xml");
        cereal::XMLOutputArchive render_config(ofs_render);

        render_config(m_configuration);
        render_config(cereal::make_nvp("textureQuality", m_configuration.textureQuality));
        render_config(cereal::make_nvp("propCullDistance", m_configuration.propCullDistance));
    }

	if (!Utility::GetCmdlOptionExists(args, "editor") || m_configuration.mode >= 0)
	{
		getResolutionFromMode(m_configuration.aspect, m_configuration.mode, m_configuration.width, m_configuration.height);
	}

    m_irrlichtParams.WindowId = nullptr;

	if (!m_configuration.fullscreen &&
		(Utility::GetCmdlOptionExists(args, "editor") || Utility::GetCmdlOptionExists(args, "debug")))
	{
		m_irrlichtParams.WindowSize = dimension2d<u32>(m_configuration.editor_width, m_configuration.editor_height);
	}
	else
	{
		m_irrlichtParams.WindowSize = dimension2d<u32>(m_configuration.width, m_configuration.height);
	}

    m_irrlichtParams.Bits = 32;
    m_irrlichtParams.Fullscreen = m_configuration.fullscreen;
    m_irrlichtParams.Stencilbuffer = false;
    m_irrlichtParams.AntiAlias = 0;
    m_irrlichtParams.Vsync = m_configuration.vSync;
    m_irrlichtParams.EventReceiver = &m_imguiEventReceiver;
    m_irrlichtParams.ZBufferBits = 32;

    // ELL_WARNING (not ELL_NONE): GLSL compile/link failures are ELL_ERROR and
    // were previously swallowed — a broken shader silently fell back to
    // fixed-function rendering with no diagnostic anywhere.
#ifdef DEBUG
	m_irrlichtParams.LoggingLevel = ELL_WARNING;
#else
	m_irrlichtParams.LoggingLevel = ELL_WARNING;
#endif

    m_irrlichtParams.DriverType = EDT_OPENGL;

    spdlog::info("Irrlicht Version {} using API OpenGL", IRRLICHT_SDK_VERSION);
    
    m_device = createDeviceEx(m_irrlichtParams);
    if (!m_device)
    {
        spdlog::error("Failed to create the rendering device");
    }

    m_driver = m_device->getVideoDriver();
    if (!m_driver)
    {
        spdlog::error("Failed to initialize the graphics API");
    }

    // Device creation made the GL context current — resolve modern entry points now.
    GLExt::load();

    // Before any content loads: every texture uploaded from here on is clamped
    // to the configured quality cap.
    applyTextureQuality(m_configuration.textureQuality);

    // A/B isolation switch: restore pre-soft-particle fixed-function materials.
    m_softParticleShaderEnabled = !Utility::GetCmdlOptionExists(args, "nosoftparticles");
    if (!m_softParticleShaderEnabled)
        spdlog::info("RenderManager: soft particle shader disabled via -nosoftparticles");

    m_occlusion = new SceneOcclusion();

    // Clustered forward lighting. GL textures are created lazily on first
    // update(); if the driver is below the GL 3.3 floor it self-disables and
    // shaders keep using the legacy 8-light path.
    m_clusteredLights = new ClusteredLightManager();

    // Per-frame UBO — created once, permanently attached to binding point 0.
    // Programs pick it up via the fork patch in COpenGLSLMaterialRenderer.
    if (GLExt::GenBuffers && GLExt::BindBufferBase)
    {
        GLuint ubo = 0;
        GLExt::GenBuffers(1, &ubo);
        GLExt::BindBuffer(GL_UNIFORM_BUFFER, ubo);
        GLExt::BufferData(GL_UNIFORM_BUFFER, sizeof(PerFrameData), nullptr, GL_DYNAMIC_DRAW);
        GLExt::BindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
        GLExt::BindBuffer(GL_UNIFORM_BUFFER, 0);
        m_perFrameUBO = ubo;
    }
    else
        spdlog::error("RenderManager: UBO entry points unavailable — per-frame shader constants will be stale");

	// After device creation:
	irr::video::SExposedVideoData vd = m_device->getVideoDriver()->getExposedVideoData();
	HWND hwnd = (HWND)vd.OpenGLWin32.HWnd; // or vd.D3D9.HWnd if using D3D9

	// Keep the window/DC/context handles: the multi-viewport hooks make Irrlicht's
	// single HGLRC current on each platform window's DC in turn. Use Irrlicht's own
	// HDc rather than GetDC() — its window class has no CS_OWNDC, so a freshly
	// fetched DC is not guaranteed to stay valid.
	m_mainHwnd  = vd.OpenGLWin32.HWnd;
	m_mainHDC   = vd.OpenGLWin32.HDc;
	m_mainHGLRC = vd.OpenGLWin32.HRc;

    // Present the main window through a DXGI flip swap chain (GL renders into a
    // virtual back buffer, WGL_NV_DX_interop2 hands the finished frame to D3D11).
    // Fixes the black flicker of NVIDIA's "layered on DXGI" GL present, which can
    // show a frame mid-render. Falls back to GL SwapBuffers on any failure.
    // Exclusive fullscreen keeps GL: a windowed flip chain on a mode-switched
    // display is untested territory. -glpresent forces the legacy path.
    if (m_configuration.fullscreen)
        spdlog::info("RenderManager: present path = GL SwapBuffers (exclusive fullscreen)");
    else if (Utility::GetCmdlOptionExists(args, "glpresent"))
        spdlog::info("RenderManager: present path = GL SwapBuffers (-glpresent)");
    else if (s_presenter.init(m_driver, m_mainHwnd, m_driver->getScreenSize().Width,
                              m_driver->getScreenSize().Height, m_configuration.vSync))
    {
        spdlog::info("RenderManager: present path = DXGI interop");
        // -presentdump[=N]: save presented frame N (default 600) to log/present_dump.bmp
        // (checks interop, Y orientation and content without needing to see the screen).
        if (Utility::GetCmdlOptionExists(args, "presentdump"))
        {
            const auto at = args.find("presentdump=");
            const int n = at != std::string::npos ? std::atoi(args.c_str() + at + 12) : 600;
            s_presenter.requestDump("log/present_dump.bmp", n > 0 ? unsigned(n) : 600u);
        }
    }
    else
        spdlog::info("RenderManager: present path = GL SwapBuffers (DXGI interop unavailable)");

	BOOL dark = TRUE;
	DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));

	// See CloseInterceptWndProc — makes the title-bar X vetoable.
	s_prevWndProc = reinterpret_cast<WNDPROC>(
		SetWindowLongPtr(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&CloseInterceptWndProc)));

	//m_driver->setAllowZWriteOnTransparent(true);

    m_sceneManager = m_device->getSceneManager();
    if (!m_sceneManager)
    {
        spdlog::error("Failed to create the scene manager");
    }

    m_gpu = m_driver->getGPUProgrammingServices();
    if (!m_gpu)
    {
        spdlog::error("Failed to register GPU programming services");
    }

    m_shaderConstantCallBack = new ShaderConstantSetCallBack;
    if (!m_shaderConstantCallBack)
    {
        spdlog::error("Failed to create the ShaderConstantSetCallBack interface");
    }

    m_barrelHeatCallback = new BarrelHeatShaderCallback;
    m_terrainCallback    = new TerrainShaderCallback;
    m_skinCallback       = new SkinShaderCallback;
    m_signTextCallback   = new SignTextShaderCallback;
    m_hairCallback       = new HairShaderCallback;
    m_hairBlendCallback  = new HairShaderCallback;
    m_hairBlendCallback->setBlendPass(true);
    m_foliageCallback    = new FoliageShaderCallback(0.5f);
    m_grassCallback      = new FoliageShaderCallback(0.4f);

    m_waterCallback = new WaterShaderCallback;
    if (!m_waterCallback)
    {
        spdlog::error("Failed to create the WaterShaderCallback interface");
    }

    m_gui = m_device->getGUIEnvironment();
    if (!m_gui)
    {
        spdlog::error("Failed to create the GUI renderer");
    }

	if (!m_configuration.fullscreen && 
		Utility::GetCmdlOptionExists(args, "editor"))
	{
		m_device->maximizeWindow();
		m_device->setResizable(true);
	}

    // Multi-viewport gate. Editor only, and windowed only: Irrlicht responds to
    // WM_ACTIVATE/WA_INACTIVE while fullscreen by minimising the app and dropping
    // the display mode (CIrrDeviceWin32.cpp:858-878), which clicking any torn-off
    // panel would trigger. Decided once, before the context exists, because
    // ViewportsEnable must be set before the first NewFrame().
    m_viewportsEnabled =
        Utility::GetCmdlOptionExists(args, "editor") && !m_configuration.fullscreen;

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.IniFilename = "config/imgui.ini";

    float scale          = static_cast<float>(m_configuration.dpi_scale);
    float uiFontSize     = std::round(15.0f * scale);
    float editorFontSize = std::round(16.0f * scale);

    ImFontConfig fontCfg;
    fontCfg.PixelSnapH = true;
    io.Fonts->AddFontFromFileTTF("content/font/roboto/static/Roboto-Regular.ttf", uiFontSize, &fontCfg);
    io.Fonts->AddFontFromFileTTF("content/font/jetbrains_mono/JetBrainsMono-Regular.ttf", editorFontSize, &fontCfg);

    // Platform backend. Must come before the renderer backend, and the ForOpenGL
    // variant is required: it differs only by adding CS_OWNDC to the window class
    // used for secondary viewports, which a GL drawable needs.
    ImGui_ImplWin32_InitForOpenGL(m_mainHwnd);
    ImGui_ImplOpenGL3_Init("#version 130");

    Set_IMGUI_Default_Theme();

    {
        ImGuiStyle& style = ImGui::GetStyle();
        style.WindowRounding    = 6.0f;
        style.FrameRounding     = 4.0f;
        style.GrabRounding      = 4.0f;
        style.ScrollbarRounding = 4.0f;
        style.PopupRounding     = 4.0f;
        style.TabRounding       = 4.0f;
        style.FramePadding      = ImVec2(6.0f, 4.0f);
        style.ItemSpacing       = ImVec2(8.0f, 6.0f);
        style.IndentSpacing     = 16.0f;
        style.ScrollbarSize     = 12.0f;
        style.GrabMinSize       = 10.0f;
        style.WindowBorderSize  = 1.0f;
        style.FrameBorderSize   = 0.0f;
    }

    if (m_configuration.dpi_scale > 1)
        ImGui::GetStyle().ScaleAllSizes(static_cast<float>(m_configuration.dpi_scale));

    // Torn-off panels become borderless OS windows, which have no per-pixel alpha:
    // rounded corners would render as black notches and a translucent WindowBg would
    // show the desktop through. Both must be squared off when viewports are on.
    if (m_viewportsEnabled)
    {
        ImGuiStyle& style = ImGui::GetStyle();
        style.WindowRounding = 0.0f;
        style.Colors[ImGuiCol_WindowBg].w = 1.0f;
    }

    initMultiViewport();

    m_driver->setTextureCreationFlag(ETCF_ALWAYS_32_BIT, true);

    stringw windowName = name.c_str();
    m_device->setWindowCaption(windowName.c_str());

    m_sceneManager->setAmbientLight(SColor(255, 0, 0, 0)); // black: per-pixel shader controls ambient via uAmbientColor

    m_sceneManager->getParameters()->setAttribute(ALLOW_ZWRITE_ON_TRANSPARENT, true);

    // Fork extension (see Include/irrlicht/PATCHES.md): drawAll() must not render
    // mesh-based transparent buffers — drawTransparentPass() owns them. Without
    // this they were drawn twice (once unsorted by drawAll, once sorted by us),
    // making alpha surfaces more opaque and additive surfaces brighter than authored.
    // Only set on the main scene manager; preview scene managers keep vanilla behavior.
    m_sceneManager->getParameters()->setAttribute("Engine_SkipMeshTransparent", true);

    m_driver->getMaterial2D().TextureLayer[0].BilinearFilter = true;
    m_driver->getMaterial2D().TextureLayer[0].TrilinearFilter = true;

    createDefaultShaders();

    // Pre-integrated scattering LUT for skin.frag — x = NdotL remapped to
    // [0,1], y = curvature. Mipmaps off: it is a lookup table, and a minified
    // mip would blend unrelated (NdotL, curvature) cells together.
    // Missing asset is not fatal — skin.frag falls back to plain Lambert.
    {
        m_driver->setTextureCreationFlag(irr::video::ETCF_CREATE_MIP_MAPS, false);
        m_skinLUT = m_driver->getTexture("content/texture/lut/skin_lut.png");
        m_driver->setTextureCreationFlag(irr::video::ETCF_CREATE_MIP_MAPS, true);
        m_skinCallback->setHasLUT(m_skinLUT != nullptr);
        if (!m_skinLUT)
            spdlog::warn("RenderManager: skin_lut.png missing - the skin shader will "
                         "fall back to Lambert diffuse (run Tools/generate_skin_lut.py)");
    }

    g_DefaultTextRenderableFontSm = m_device->getGUIEnvironment()->getFont("content/texture/font/defaultfont_sm.bmp");

	m_manipulator = m_sceneManager->getMeshManipulator();

	m_assimpLoader = new IrrAssimp(m_sceneManager);
	if (!m_assimpLoader)
	{
		spdlog::error("Failed to create the ASSIMP loader");
	}

	m_gltfLoader = new GltfImport(m_sceneManager);

    initDefaultSkyDome();

	// Make a default camera
	m_defaultCamera = m_sceneManager->addCameraSceneNode();

	// Dedicated camera for the 3D skybox pass (never the active gameplay camera).
	m_skyCamera = m_sceneManager->addCameraSceneNode(nullptr,
		irr::core::vector3df(0, 0, 0), irr::core::vector3df(0, 0, 1), -1, false);

	m_device->getCursorControl()->setVisible(false);

	m_AnimatedSpriteLoader.loadAnimatedSprites();

	// Init SPARK particle system
	SPK::randomSeed = m_device->getTimer()->getRealTime();
	// Sets the update step
	SPK::System::setClampStep(true, 0.1f);			// clamp the step to 100 ms
	SPK::System::useAdaptiveStep(0.001f, 0.016f);		// use an adaptive step from 1ms to 10ms (1000fps to 60fps)

	// Blood effect shader
	CBloodShader::instance().createMaterial(m_device);

	// Unreal skeletal mesh loader
	CPSKMeshFileLoader* psk_loader = new CPSKMeshFileLoader(m_sceneManager, m_device->getLogger());
	CPSAMeshFileLoader* psa_loader = new CPSAMeshFileLoader(m_sceneManager, m_device->getLogger());
	m_sceneManager->addExternalMeshLoader(psk_loader);
	m_sceneManager->addExternalMeshLoader(psa_loader);
	psk_loader->drop();
	psa_loader->drop();

    recreatePostProcessRTTs(m_irrlichtParams.WindowSize.Width, m_irrlichtParams.WindowSize.Height);
    createShadowResources();

    // Screen-space decals — needs gpu() + the shader files, both ready by now.
    m_decalManager = new DecalManager();

	if (m_configuration.antialiasingFactor == 1)
	{
		setPostProcessPassEnabled("fxaa", true);
	}
	RenderManager::Get()->setBloomEnabled(true);
	RenderManager::Get()->bloomBrightCallback()->threshold = 1.0f; // lower = more glow
	RenderManager::Get()->bloomCompositeCallback()->strength = 0.0f; // intensity
	RenderManager::Get()->setTonemapEnabled(true);
	RenderManager::Get()->tonemapCallback()->exposure = 10.0f;  // brighter scene
	RenderManager::Get()->tonemapCallback()->whitePoint = 11.2f;
	RenderManager::Get()->setSharpenEnabled(true);
	// CAS sharpness, 0..1 (0 is the gentlest curve, not "off" — disable the pass
	// for none). Not comparable to the old unsharp-mask strength: 0.6 there was a
	// flat gain applied everywhere, which fought the FXAA pass immediately before
	// it. CAS backs itself off on high-contrast neighbourhoods, so a mid value
	// reads sharper than the old 0.6 while leaving antialiased edges intact.
	RenderManager::Get()->sharpenCallback()->strength = 0.5f;
	RenderManager::Get()->setAutoExposure(false);
	RenderManager::Get()->setPixelateEnabled(false);
	RenderManager::Get()->pixelateCallback()->pixelSize = 4.0f;
}
RenderManager::~RenderManager()
{
	SPK::SPKFactory::getInstance().traceAll();
	SPK::SPKFactory::getInstance().destroyAll();

    delete m_decalManager;
    m_decalManager = nullptr;

    delete m_occlusion;         // holds references to chunk meshes
    m_occlusion = nullptr;

    delete m_clusteredLights;
    m_clusteredLights = nullptr;

    delete m_gltfLoader;
    m_gltfLoader = nullptr;

    if (m_sceneRTT)   m_driver->removeTexture(m_sceneRTT);
    if (m_ppRTT[0])   m_driver->removeTexture(m_ppRTT[0]);
    if (m_ppRTT[1])   m_driver->removeTexture(m_ppRTT[1]);
    if (m_lumRTT)     m_driver->removeTexture(m_lumRTT);
    if (m_prepassRTT) m_driver->removeTexture(m_prepassRTT);
    if (m_ssaoRTT[0]) m_driver->removeTexture(m_ssaoRTT[0]);
    if (m_ssaoRTT[1]) m_driver->removeTexture(m_ssaoRTT[1]);
    // Shader callbacks are REFERENCE-COUNTED, never deleted. Each one was born
    // with a count of 1 (ours), and the GLSL material renderer it was handed to
    // grab()bed it (COpenGLSLMaterialRenderer.cpp:61/82) and drop()s it in its
    // own destructor -- which runs inside m_device->drop() at the bottom of this
    // function. Deleting them here freed them under those renderers: the driver
    // then drop()ped freed memory, an intermittent 0xC0000005 at exit (seen
    // 2026-12-02, symbolized to ~COpenGLSLMaterialRenderer). Releasing only our
    // reference is order-independent: whoever lets go last frees it, and a
    // callback whose shader failed to compile (never grabbed) is freed now.
    auto release = [](auto*& callback) {
        if (callback)
        {
            callback->drop();
            callback = nullptr;
        }
    };
    release(m_prepassCallback);
    release(m_ssaoGenCallback);
    release(m_ssaoBlurCallback);
    release(m_ssaoApplyCallback);
    release(m_blitCallback);
    release(m_fxaaCallback);
    release(m_bloomBrightCallback);
    release(m_bloomBlurHCallback);
    release(m_bloomBlurVCallback);
    release(m_bloomCompositeCallback);
    release(m_tonemapCallback);
    release(m_sharpenCallback);
    release(m_radiationCallback);
    release(m_underwaterCallback);
    release(m_lumMeasureCallback);

    // Order matters. ImGui_ImplOpenGL3_Shutdown() destroys the platform windows —
    // calling our WGL destroy hook for each — and only afterwards clears the renderer
    // handlers, so the hooks must still be installed here. It also issues glDelete*
    // calls, so the context has to be current and Irrlicht still alive.
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplWin32_Shutdown();
    shutdownMultiViewport();
    ImGui::DestroyContext();

    // Undo the subclass before the window goes away, so no message can reach a
    // handler whose ImGui context has just been destroyed.
    if (m_mainHwnd && s_prevWndProc)
    {
        SetWindowLongPtr(static_cast<HWND>(m_mainHwnd), GWLP_WNDPROC,
                         reinterpret_cast<LONG_PTR>(s_prevWndProc));
        s_prevWndProc = nullptr;
    }

    // Needs the GL context and Irrlicht alive (deletes FBOs, unhooks endScene).
    s_presenter.shutdown();

    m_device->closeDevice();
	m_device->drop();

    s_Instance = nullptr;
}

// Pick this frame's render resolution and rebuild the RTT chain if it moved.
//
// Game mode renders at window size, exactly as before. Editor mode renders at the
// viewport panel size so the panel gets a pixel-exact, correctly-proportioned image
// instead of a stretched full-window one.
void RenderManager::updateRenderSize()
{
    const irr::core::dimension2du screen = m_driver->getScreenSize();

    const bool panelMode = m_useViewportPanel
        && Engine::Get() && Engine::Get()->isEditorMode()
        && m_requestedRenderSize.Width  > 0
        && m_requestedRenderSize.Height > 0;

    irr::core::dimension2du target = screen;
    if (panelMode)
    {
        // The panel can be dragged larger than the window mid-resize; the backbuffer
        // is the upper bound on what we can render into and copy back out of.
        target.Width  = std::min(m_requestedRenderSize.Width,  screen.Width);
        target.Height = std::min(m_requestedRenderSize.Height, screen.Height);
    }

    target.Width  = std::max(target.Width,  1u);
    target.Height = std::max(target.Height, 1u);

    if (m_renderSize.Width == 0 || m_renderSize.Height == 0)
    {
        // First frame — allocate immediately, no debounce.
        m_renderSize        = target;
        m_pendingRenderSize = target;
        m_pendingSizeFrames = 0;
        recreatePostProcessRTTs(m_renderSize.Width, m_renderSize.Height);
        return;
    }

    if (target == m_renderSize)
    {
        m_pendingRenderSize = target;
        m_pendingSizeFrames = 0;
        return;
    }

    // Never reallocate mid-drag: Manipulate() computes its world delta from the
    // projection matrix, and an aspect change while the gizmo is held would commit
    // a discontinuous jump to the transform, not just flicker.
    if (ImTransformControl::IsUsing())
        return;

    // Debounce. recreatePostProcessRTTs() frees and reallocates seven textures plus
    // the shared depth renderbuffer, so a splitter drag must not trigger it per frame.
    // A large jump (window resize, layout reset) is applied at once; small drifts wait
    // for the size to settle. Until then the old RTT is stretched into the panel.
    const int dw = static_cast<int>(target.Width)  - static_cast<int>(m_renderSize.Width);
    const int dh = static_cast<int>(target.Height) - static_cast<int>(m_renderSize.Height);
    const bool bigJump = (std::abs(dw) > 64 || std::abs(dh) > 64);

    if (target == m_pendingRenderSize)
        ++m_pendingSizeFrames;
    else
    {
        m_pendingRenderSize = target;
        m_pendingSizeFrames = 0;
    }

    if (!bigJump && m_pendingSizeFrames < 6)
        return;

    m_renderSize        = target;
    m_pendingSizeFrames = 0;
    recreatePostProcessRTTs(m_renderSize.Width, m_renderSize.Height);
}

// Constrain backbuffer rendering to the bottom-left renderSize() region.
//
// Two Irrlicht traps are handled here:
//  1. setRenderTarget() calls glViewport() directly WITHOUT updating the driver's
//     ViewPort member, and setViewPort() early-returns when the rect it is handed
//     equals that stale member. A plain call would silently no-op from frame 2 on,
//     so the rect is invalidated first.
//  2. setViewPort(rect) maps to glViewport(x, screenH - y - height, ...), i.e. the
//     rect is TOP-left anchored. The depth blit and the viewport copy both work in
//     GL's bottom-left space, so the rect is placed at the bottom to make all three
//     agree. getViewPort().getWidth()/getHeight() still report renderSize().
void RenderManager::applyRenderViewport()
{
    if (!m_useViewportPanel || !Engine::Get() || !Engine::Get()->isEditorMode())
        return;

    const irr::core::dimension2du screen = m_driver->getScreenSize();
    const irr::core::dimension2du rs     = renderSize();

    // Deliberately no `if (rs == screen) return;` fast path: rendering a platform
    // window swaps the current DC, and the viewport must be re-asserted afterwards
    // even when it happens to equal the full window.

    const irr::s32 top = static_cast<irr::s32>(screen.Height) - static_cast<irr::s32>(rs.Height);
    const irr::core::recti want(0, top, static_cast<irr::s32>(rs.Width), static_cast<irr::s32>(screen.Height));

    if (m_driver->getViewPort() == want)
        m_driver->setViewPort(irr::core::recti(0, 0, 1, 1));   // invalidate the guard

    m_driver->setViewPort(want);
}

// Copy the rendered region out of the backbuffer into m_viewportRTT, then restore a
// full-window viewport and clear the backbuffer so the corner render is not left
// showing through the UI. Called once, after every 3D pass has resolved and before
// ImGui draws.
void RenderManager::copyBackbufferToViewportRTT()
{
    if (!m_viewportRTT)
        return;

    const irr::core::dimension2du rs = renderSize();

    // glCopyTexSubImage2D reads GL_READ_BUFFER (default GL_BACK) at the backbuffer's
    // bottom-left origin, which is where applyRenderViewport() put the render.
    glBindTexture(GL_TEXTURE_2D, m_viewportRTT->getNativeHandle());
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                        static_cast<GLsizei>(rs.Width), static_cast<GLsizei>(rs.Height));

    // Leaving our binding in place would desync Irrlicht's setActiveTexture cache.
    glBindTexture(GL_TEXTURE_2D, 0);

    m_driver->setViewPort(irr::core::recti(0, 0, 1, 1));
    m_driver->setViewPort(irr::core::recti(0, 0,
        static_cast<irr::s32>(m_driver->getScreenSize().Width),
        static_cast<irr::s32>(m_driver->getScreenSize().Height)));

    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
}

unsigned int RenderManager::viewportGLTexture() const
{
    return m_viewportRTT ? static_cast<unsigned int>(m_viewportRTT->getNativeHandle()) : 0u;
}

// ---------------------------------------------------------------------------
// Multi-viewport WGL glue
//
// imgui_impl_win32 creates the OS windows but never touches WGL; imgui_impl_opengl3
// draws but knows nothing about window surfaces. These four hooks are the missing
// half, mirroring Include/imgui/examples/example_win32_opengl3/main.cpp with two
// deliberate deviations (marked inline).
//
// Every platform window is drawn with Irrlicht's ONE context, made current on that
// window's DC. Giving each window its own context would break every shared GL name
// ImGui caches — the font atlas, the editor's RTT previews, the shader and VBO
// handles — since ImGui stores exactly one GLuint per texture.
// ---------------------------------------------------------------------------
namespace
{
    struct ViewportWGLData { HDC hDC = nullptr; };

    // Plain statics because these are C-style callbacks; mirrored from the
    // RenderManager members in initMultiViewport().
    HDC   s_mainHDC   = nullptr;
    HGLRC s_mainHGLRC = nullptr;

    typedef BOOL(WINAPI* PFNWGLSWAPINTERVALEXTPROC)(int);

    void s_viewportCreateWindow(ImGuiViewport* viewport)
    {
        HWND hWnd = static_cast<HWND>(viewport->PlatformHandle);
        if (!hWnd || viewport->RendererUserData)
            return;

        HDC hDC = ::GetDC(hWnd);
        if (!hDC)
        {
            spdlog::error("RenderManager: GetDC failed for platform viewport window");
            return;
        }

        // DEVIATION 1: copy Irrlicht's pixel format BY INDEX rather than re-running
        // ChoosePixelFormat as the example does. PIXELFORMATDESCRIPTOR has no
        // sample-count field, so ChoosePixelFormat silently downgrades an MSAA/sRGB
        // format — and then wglMakeCurrent fails with ERROR_INVALID_PIXEL_FORMAT.
        const int pf = ::GetPixelFormat(s_mainHDC);
        PIXELFORMATDESCRIPTOR pfd = {};
        pfd.nSize = sizeof(pfd);
        ::DescribePixelFormat(hDC, pf, sizeof(pfd), &pfd);

        if (!::SetPixelFormat(hDC, pf, &pfd))
        {
            // Pixel format indices are per-device: on a hybrid-GPU or multi-adapter
            // machine the main window's index need not exist on this DC. Leave the
            // viewport without renderer data (the other hooks no-op on null) rather
            // than taking the process down.
            spdlog::error("RenderManager: pixel format {} rejected for platform viewport (GLE {}) — that window will not render",
                          pf, static_cast<unsigned long>(::GetLastError()));
            ::ReleaseDC(hWnd, hDC);
            return;
        }

        auto* data = new ViewportWGLData();
        data->hDC = hDC;
        viewport->RendererUserData = data;

        // RenderPlatformWindowsDefault() swaps every window in its own pass, and with
        // vsync on each SwapBuffers blocks independently — N torn-off panels would
        // cost framerate / (N+1). Only the main window needs to wait for vblank.
        HDC   prevDC = ::wglGetCurrentDC();
        HGLRC prevRC = ::wglGetCurrentContext();
        if (::wglMakeCurrent(hDC, s_mainHGLRC))
        {
            if (auto setSwapInterval = reinterpret_cast<PFNWGLSWAPINTERVALEXTPROC>(::wglGetProcAddress("wglSwapIntervalEXT")))
                setSwapInterval(0);
        }
        ::wglMakeCurrent(prevDC ? prevDC : s_mainHDC, prevRC ? prevRC : s_mainHGLRC);
    }

    void s_viewportDestroyWindow(ImGuiViewport* viewport)
    {
        // Called for EVERY viewport including the main one during shutdown; the main
        // viewport never gets RendererUserData, so this guard is what protects
        // Irrlicht's own DC from being released.
        auto* data = static_cast<ViewportWGLData*>(viewport->RendererUserData);
        if (!data)
            return;

        // DEVIATION 2: the example does wglMakeCurrent(nullptr, nullptr) here, which
        // is unsafe for us. Viewports are garbage-collected from inside
        // ImGui::NewFrame() (UpdateViewportsNewFrame), so an un-current context would
        // persist through the whole scene render that follows — a black frame at best.
        // Restore the main drawable instead of dropping currency.
        if (::wglGetCurrentDC() == data->hDC)
            ::wglMakeCurrent(s_mainHDC, s_mainHGLRC);

        ::ReleaseDC(static_cast<HWND>(viewport->PlatformHandle), data->hDC);
        delete data;
        viewport->RendererUserData = nullptr;   // ImGui asserts this was cleared
    }

    void s_viewportRenderWindow(ImGuiViewport* viewport, void*)
    {
        // Runs before Renderer_RenderWindow: point the shared context at this window.
        if (auto* data = static_cast<ViewportWGLData*>(viewport->RendererUserData))
            ::wglMakeCurrent(data->hDC, s_mainHGLRC);
    }

    void s_viewportSwapBuffers(ImGuiViewport* viewport, void*)
    {
        // SwapBuffers works on a DC without that context being current, so unlike
        // the render hook this one needs no wglMakeCurrent.
        if (auto* data = static_cast<ViewportWGLData*>(viewport->RendererUserData))
            ::SwapBuffers(data->hDC);
    }
}

void RenderManager::initMultiViewport()
{
    if (!m_viewportsEnabled)
        return;

    s_mainHDC   = static_cast<HDC>(m_mainHDC);
    s_mainHGLRC = static_cast<HGLRC>(m_mainHGLRC);

    if (!s_mainHDC || !s_mainHGLRC)
    {
        spdlog::error("RenderManager: no main HDC/HGLRC — multi-viewport disabled");
        m_viewportsEnabled = false;
        return;
    }

    // Install after both backends have initialised; neither claims these four slots.
    ImGuiPlatformIO& platform_io = ImGui::GetPlatformIO();
    IM_ASSERT(platform_io.Renderer_CreateWindow  == nullptr);
    IM_ASSERT(platform_io.Renderer_DestroyWindow == nullptr);
    IM_ASSERT(platform_io.Renderer_SwapBuffers   == nullptr);
    IM_ASSERT(platform_io.Platform_RenderWindow  == nullptr);

    platform_io.Renderer_CreateWindow  = s_viewportCreateWindow;
    platform_io.Renderer_DestroyWindow = s_viewportDestroyWindow;
    platform_io.Renderer_SwapBuffers   = s_viewportSwapBuffers;
    platform_io.Platform_RenderWindow  = s_viewportRenderWindow;

    // Only now is it safe to advertise the feature. ImGui silently drops this flag
    // during the first NewFrame() if either backend failed to set its viewport
    // capability bit, so a missing tear-off is a backend-flag problem, not a hook one.
    //
    // beginImGui() re-evaluates the flag every frame against the runtime editor mode;
    // this initial set just covers the frames before the first state has resumed.
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
    ImGui::GetIO().ConfigDpiScaleViewports = true;

    spdlog::info("RenderManager: multi-viewport enabled (panels can be torn out of the main window)");
}

void RenderManager::renderPlatformWindows()
{
    if (!m_viewportsEnabled)
        return;

    // Guard: ImGui_ImplOpenGL3_RenderWindow issues a glClear for each platform
    // window. If any FBO were still bound the clear would land there instead.
    if (GLExt::BindFramebuffer)
        GLExt::BindFramebuffer(GL_FRAMEBUFFER, 0u);

    ImGui::UpdatePlatformWindows();
    ImGui::RenderPlatformWindowsDefault();

    // MANDATORY. The hooks above leave whichever window rendered last current, and
    // Irrlicht's endScene() is about to SwapBuffers on the main DC and assumes its
    // own context is current for the whole frame.
    ::wglMakeCurrent(s_mainHDC, s_mainHGLRC);

    // The guard above bound framebuffer 0, which on the main DC is the real window,
    // not the DXGI presenter's virtual back buffer. Put "the window" back.
    if (GLExt::BindFramebuffer && s_presenter.active())
        GLExt::BindFramebuffer(GL_FRAMEBUFFER, s_presenter.windowFbo());
}

void RenderManager::shutdownMultiViewport()
{
    if (!m_viewportsEnabled)
        return;

    // ImGui_ImplOpenGL3_Shutdown() destroys the platform windows (via the hooks
    // above) BEFORE it clears the renderer handlers, so nothing extra is needed
    // here — this exists to make the ordering dependency explicit and to stop the
    // hooks being called again once the context is gone.
    m_viewportsEnabled = false;
}

void RenderManager::beginImGui()
{
    ImGuiIO& io = ImGui::GetIO();
    // Multi-viewport follows the RUNTIME mode, not the launch flag: play-in-editor
    // runs in the same process (still started with -editor) but flips editor mode off,
    // and the game/debug UI submits unpinned fullscreen windows at (0,0) with no
    // SetNextWindowViewport. Left enabled, those spawn their own platform windows —
    // which get cleared to black behind the game window, so the debug overlays either
    // flash a black rectangle or never appear at all.
    //
    // Safe to toggle per frame: WindowSelectViewport moves every window back to the
    // main viewport when the flag is off, and UpdatePlatformWindows keeps its frame
    // bookkeeping current before its own early-out, so re-enabling cannot trip
    // ImGui's "forgot to call UpdatePlatformWindows()" check.
    if (m_viewportsEnabled)
    {
        const bool wantViewports = Engine::Get() && Engine::Get()->isEditorMode();
        if (wantViewports)
            io.ConfigFlags |=  ImGuiConfigFlags_ViewportsEnable;
        else
            io.ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
    }

    // Same rule for the editor's skin: runtime mode, and only between frames.
    EditorSkin::setActive(Engine::Get() && Engine::Get()->isEditorMode(),
                          static_cast<float>(m_configuration.dpi_scale));

    // Feeds mouse/keyboard/focus, refreshes the monitor list, drives the OS cursor,
    // and sets io.DisplaySize + io.DeltaTime itself (the latter from QPC, which is
    // strictly better than the one-frame-stale value the engine used to supply).
    //
    // Also note this garbage-collects dead platform viewports, so the WGL destroy
    // hook can fire from right here — see s_viewportDestroyWindow.
    ImGui_ImplWin32_NewFrame();

    // Re-assert DisplaySize AFTER the backend: renderSize() clamps to getScreenSize()
    // and applyRenderViewport() positions the GL viewport from it, so ImGui and the
    // renderer must agree on one value. The backend's GetClientRect can disagree with
    // Irrlicht's cached screen size for a frame around a resize.
    auto sz = m_driver->getScreenSize();
    io.DisplaySize = ImVec2(static_cast<float>(sz.Width), static_cast<float>(sz.Height));

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();
}

// ---------------------------------------------------------------------------
// Present diagnostics (black-frame flicker investigation, 2026-11-30).
//
// Command-line driven so runs can be automated against Tools/present_probe:
//   -presentdiag     per-frame CSV in log/present_diag.csv: QPC timestamps that
//                    line up with present_probe's abs_ms column, swap duration,
//                    and whether the BACK BUFFER was black just before the swap
//                    (3 full-width rows read back — a GPU sync, so it perturbs
//                    timing a little).
//   -presentnoread   with -presentdiag: timing only, no readback.
//   -presentfinish   glFinish() before SwapBuffers (fix experiment).
// File-static on purpose: no RenderManager layout change for a diagnostic.
// ---------------------------------------------------------------------------
namespace PresentDiag
{
    static int                  s_mode      = -1;   // -1 undecided, 0 off, 1 on
    static bool                 s_readback  = true;
    static bool                 s_finish    = false;
    static bool                 s_skipScene = false;    // -presentskipscene: clear + ImGui only
    static bool                 s_noImGui   = false;    // -presentnoimgui: skip ImGui's GL draw
    static int                  s_loadRects = 0;        // -presentload=N: N translucent full-screen rects (GPU load)
    static bool                 s_noExposure = false;   // -presentnoexposure: skip auto-exposure (1x1 readback)
    static bool                 s_noShadow   = false;   // -presentnoshadow: skip the shadow atlas pass
    static bool                 s_noClusters = false;   // -presentnoclusters: skip the froxel light upload
    static bool                 s_noDrawAll  = false;   // -presentnodrawall: skip the main scene drawAll()
    static bool                 s_noDepthBlit = false;  // -presentnodepthblit: skip scene-FBO -> window depth blit
    static bool                 s_noPanelCopy = false;  // -presentnopanelcopy: skip the editor's GL_BACK -> viewport RTT copy
    static u32                  s_clearARGB   = 0xFF000000; // -presentclear=RRGGBB: start-of-frame window clear colour
    static bool                 s_lateClear   = false;  // -presentlateclear: clear the window just before the composite, not at beginScene
    static FILE*                s_file      = nullptr;
    static double               s_qpcPerMs  = 0.0;
    static double               s_lastPost  = 0.0;
    static double               s_preSwap   = 0.0;
    static float                s_bbBlack   = -1.0f;
    static double               s_readMs    = 0.0;
    static unsigned             s_frame     = 0;
    static std::vector<uint8_t> s_row;

    static double qpcMs()
    {
        LARGE_INTEGER c; QueryPerformanceCounter(&c);
        return double(c.QuadPart) / s_qpcPerMs;
    }

    static void init()
    {
        const std::string args = Engine::Get() ? Engine::Get()->getCmdLineArgs() : std::string();
        s_finish   = Utility::GetCmdlOptionExists(args, "presentfinish");
        s_skipScene = Utility::GetCmdlOptionExists(args, "presentskipscene");
        s_noImGui   = Utility::GetCmdlOptionExists(args, "presentnoimgui");
        s_noExposure = Utility::GetCmdlOptionExists(args, "presentnoexposure");
        s_noShadow   = Utility::GetCmdlOptionExists(args, "presentnoshadow");
        s_noClusters = Utility::GetCmdlOptionExists(args, "presentnoclusters");
        s_noDrawAll  = Utility::GetCmdlOptionExists(args, "presentnodrawall");
        s_noDepthBlit = Utility::GetCmdlOptionExists(args, "presentnodepthblit");
        s_noPanelCopy = Utility::GetCmdlOptionExists(args, "presentnopanelcopy");
        s_lateClear   = Utility::GetCmdlOptionExists(args, "presentlateclear");
        {
            const auto at = args.find("presentclear=");
            if (at != std::string::npos)
                s_clearARGB = 0xFF000000u | (u32)(strtoul(args.c_str() + at + 13, nullptr, 16) & 0xFFFFFFu);
        }
        {
            const auto at = args.find("presentload=");
            if (at != std::string::npos)
                s_loadRects = std::max(0, atoi(args.c_str() + at + 12));
        }
        s_readback = !Utility::GetCmdlOptionExists(args, "presentnoread");
        s_mode     = Utility::GetCmdlOptionExists(args, "presentdiag") ? 1 : 0;
        LARGE_INTEGER f; QueryPerformanceFrequency(&f);
        s_qpcPerMs = double(f.QuadPart) / 1000.0;
        if (s_mode == 1)
        {
            s_file = fopen("log/present_diag.csv", "w");
            if (s_file)
                fprintf(s_file, "frame,abs_ms,interval_ms,swap_ms,readback_ms,bb_black,w,h\n");
            else
                s_mode = 0;
        }
        spdlog::info("PresentDiag: log={} readback={} finish={} skipScene={} noImGui={} loadRects={} noExposure={} noShadow={} noClusters={} noDrawAll={} noDepthBlit={} noPanelCopy={} clear=0x{:08X} lateClear={}",
            s_mode == 1, s_readback, s_finish, s_skipScene, s_noImGui, s_loadRects, s_noExposure, s_noShadow, s_noClusters, s_noDrawAll, s_noDepthBlit, s_noPanelCopy, s_clearARGB, s_lateClear);

        // What surface/context did Irrlicht actually end up with? (Its ARB path asks
        // for 32-bit depth, which may fail over to plain ChoosePixelFormat.)
        if (HDC dc = wglGetCurrentDC())
        {
            const int pf = GetPixelFormat(dc);
            PIXELFORMATDESCRIPTOR d{}; DescribePixelFormat(dc, pf, sizeof(d), &d);
            GLint samples = -1, sampleBuffers = -1, profile = -1, flags = -1;
            glGetIntegerv(0x80A9 /*GL_SAMPLES*/, &samples);
            glGetIntegerv(0x80A8 /*GL_SAMPLE_BUFFERS*/, &sampleBuffers);
            glGetIntegerv(0x9126 /*GL_CONTEXT_PROFILE_MASK*/, &profile);
            glGetIntegerv(0x821E /*GL_CONTEXT_FLAGS*/, &flags);
            while (glGetError() != GL_NO_ERROR) {}
            spdlog::info("PresentDiag: pixelformat={} dwFlags=0x{:X} color={} r{}g{}b{}a{} depth={} stencil={} accum={} samples={} sampleBuffers={}",
                pf, d.dwFlags, d.cColorBits, d.cRedBits, d.cGreenBits, d.cBlueBits, d.cAlphaBits, d.cDepthBits, d.cStencilBits, d.cAccumBits, samples, sampleBuffers);
            spdlog::info("PresentDiag: GL {} | {} | {} | profileMask=0x{:X} flags=0x{:X}",
                (const char*)glGetString(GL_VENDOR), (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION), profile, flags);
        }
    }

    // Called with the main back buffer bound, after ImGui, right before endScene().
    static void beforeSwap(irr::video::IVideoDriver* driver)
    {
        if (s_mode < 0) init();
        s_bbBlack = -1.0f; s_readMs = 0.0;
        if (s_mode == 1 && s_readback)
        {
            const auto sz = driver->getScreenSize();
            const double t = qpcMs();
            s_row.resize(size_t(sz.Width) * 4);
            int black = 0, total = 0;
            for (int k = 1; k <= 3; ++k)
            {
                const GLint y = GLint(sz.Height * k / 4);
                glReadPixels(0, y, GLsizei(sz.Width), 1, 0x80E1 /*GL_BGRA*/, GL_UNSIGNED_BYTE, s_row.data());
                for (u32 x = 0; x < sz.Width; x += 8, ++total)
                {
                    const uint8_t* p = &s_row[size_t(x) * 4];
                    if (p[0] <= 6 && p[1] <= 6 && p[2] <= 6) ++black;
                }
            }
            s_readMs  = qpcMs() - t;
            s_bbBlack = total ? float(black) / float(total) : -1.0f;
        }
        if (s_finish) glFinish();
        s_preSwap = qpcMs();
    }

    static void afterSwap(irr::video::IVideoDriver* driver)
    {
        if (s_mode != 1) return;
        const double post = qpcMs();
        const auto sz = driver->getScreenSize();
        fprintf(s_file, "%u,%.3f,%.3f,%.3f,%.3f,%.4f,%u,%u\n", s_frame++, post,
            s_lastPost > 0.0 ? post - s_lastPost : 0.0, post - s_preSwap, s_readMs, s_bbBlack, sz.Width, sz.Height);
        if ((s_frame & 63) == 0) fflush(s_file);
        s_lastPost = post;
    }
}

void RenderManager::draw(f32 dt)
{
	// Belt against a platform window having been destroyed during NewFrame(): the
	// WGL destroy hook restores the main drawable, but re-asserting here means no
	// future hook change can leave the scene rendering into the wrong window.
	if (m_viewportsEnabled)
		::wglMakeCurrent(static_cast<HDC>(m_mainHDC), static_cast<HGLRC>(m_mainHGLRC));

	// Follow window resizes BEFORE beginScene clears "the window" (the virtual
	// back buffer when presenting through DXGI). No-op on the GL present path.
	s_presenter.beginFrame(m_driver->getScreenSize().Width, m_driver->getScreenSize().Height);

	updateDebugRender();

	// readBuffer is the buffer we're rendering from this frame
	// Buffer swap is managed by Engine::update() and only occurs when logic runs
	int readBuffer = m_renderBufferIndex;

//#ifdef DEBUG
//	static s32 oldFps = 0;
//	if (oldFps != m_driver->getFPS())
//	{
//		core::stringw windowCaption = L"Engine - FPS: ";
//		windowCaption += m_driver->getFPS();
//		m_device->setWindowCaption(windowCaption.c_str());
//		oldFps = m_driver->getFPS();
//	}
//#endif

    // m_configuration keeps tracking the WINDOW regardless of where the scene is
    // rendered — InputManager derives its mouse-centering point from it.
    m_configuration.width  = m_driver->getScreenSize().Width;
    m_configuration.height = m_driver->getScreenSize().Height;

    // Present diagnostics bisect: nothing but a clear and the UI.
    if (PresentDiag::s_mode < 0) PresentDiag::init();
    if (PresentDiag::s_skipScene)
    {
        m_driver->beginScene(true, true, SColor(255, 110, 120, 130));
        m_overlayLineList.clear();
        m_overlayLineListOnTop.clear();
        if (PresentDiag::s_loadRects > 0)
        {
            const auto ss = m_driver->getScreenSize();
            const irr::core::recti full(0, 0, (s32)ss.Width, (s32)ss.Height);
            for (int i = 0; i < PresentDiag::s_loadRects; ++i)
                m_driver->draw2DRectangle(SColor(3, 128, 128, 128), full);
        }
        ImGui::Render();
        if (!PresentDiag::s_noImGui)
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        renderPlatformWindows();
        PresentDiag::beforeSwap(m_driver);
        m_driver->endScene();
        PresentDiag::afterSwap(m_driver);
        return;
    }

    // Decide the render resolution ONCE per frame, before any pass runs, so it
    // cannot change mid-frame and desync the RTT chain from the GL viewport.
    GpuStageTimer::beginFrame();
    updateRenderSize();

    // Keep the active camera matched to the render resolution. Irrlicht seeds a
    // camera's aspect once, in its constructor, from whatever the render target size
    // was then and never updates it — so without this the projection stays wrong for
    // the whole session as soon as the viewport stops being the full window.
    if (auto* cam = m_sceneManager->getActiveCamera())
    {
        const irr::core::dimension2du rs = renderSize();
        if (rs.Height > 0)
        {
            const irr::f32 aspect = static_cast<irr::f32>(rs.Width) / static_cast<irr::f32>(rs.Height);
            if (std::abs(cam->getAspectRatio() - aspect) > 0.0001f)
                cam->setAspectRatio(aspect);
        }
    }

    m_driver->beginScene(!PresentDiag::s_lateClear, !PresentDiag::s_lateClear, SColor(PresentDiag::s_clearARGB)/*m_backgroundColor*/);

    // Build this frame's clustered light data (gather → froxel assignment →
    // texture upload on units 8-10) before any scene pass runs.
    if (m_clusteredLights && !PresentDiag::s_noClusters)
        m_clusteredLights->update(m_driver, m_sceneManager,
            m_sceneRTT ? m_sceneRTT->getSize() : m_driver->getScreenSize());

    advanceWaterCurrents();

    // Fill the PerFrame UBO and bind the frame-constant textures (shadow map
    // on unit 11, env map on unit 12) for all passes this frame.
    const bool clustersOn = m_clusteredLights && m_clusteredLights->isEnabled();
    updatePerFrameUBO(clustersOn);
    bindPerFrameTextures();

    // --- Entity Builder / Particle Designer preview pass ---
    if (m_previewSM && m_previewRTT)
    {
        // Preview draws use the legacy 8-light path (own camera + lights) —
        // flip the UBO's useClusters off for the duration of the pass.
        m_renderingPreview = true;
        updatePerFrameUBO(false);
        m_driver->setRenderTarget(m_previewRTT, true, true, SColor(255, 40, 40, 40));
        m_previewSM->drawAll();
        // Render the particle preview directly while the RTT is bound.
        // SPARK particles bypass drawAll() entirely — they must be drawn manually.
        if (m_previewParticle)
        {
            m_previewParticle->updateAbsolutePosition();
            m_driver->setTransform(ETS_WORLD, m_previewParticle->getAbsoluteTransformation());
            m_previewParticle->render();
        }
        m_driver->setRenderTarget(nullptr, false, false);
        m_renderingPreview = false;
        updatePerFrameUBO(clustersOn);
    }
    // --- End preview pass ---

    // --- Prop icon bake pass ---
    // The same single-node scene drawn twice, over black and over white, so
    // PropIconCache can difference the two into a matte (see setIconScene).
    if (m_iconSM && m_iconRTTBlack && m_iconRTTWhite)
    {
        m_renderingPreview = true;   // same legacy-light/no-prepass concessions
        m_renderingIcon    = true;
        updatePerFrameUBO(false);

        m_driver->setRenderTarget(m_iconRTTBlack, true, true, SColor(255, 0, 0, 0));
        m_iconSM->drawAll();
        m_driver->setRenderTarget(m_iconRTTWhite, true, true, SColor(255, 255, 255, 255));
        m_iconSM->drawAll();

        m_driver->setRenderTarget(nullptr, false, false);
        m_renderingIcon    = false;
        m_renderingPreview = false;
        updatePerFrameUBO(clustersOn);
        ++m_iconRenderCount;
    }
    // --- End prop icon bake pass ---

    // --- Overlay scene pass (see setOverlayScene) ---
    if (m_overlaySM && m_overlayRTT)
    {
        m_renderingPreview = true;
        m_driver->setRenderTarget(m_overlayRTT, true, true, SColor(0, 0, 0, 0));
        m_overlaySM->drawAll();
        m_driver->setRenderTarget(nullptr, false, false);
        m_renderingPreview = false;
    }
    // --- End overlay scene pass ---

    // Redirect 3D scene into the RGBA16F scene RTT for post-processing
    if (m_sceneRTT)
    {
        m_driver->setRenderTarget(m_sceneRTT, true, true, SColor(0x00000000));
        // Capture the FBO ID while the scene RTT is bound — used later to blit
        // its world depth into the backbuffer for LDR effect Z-testing.
        GLint fbo = 0;
        glGetIntegerv(0x8CA6 /*GL_FRAMEBUFFER_BINDING*/, &fbo);
        m_sceneFBOId = (int)fbo;
    }

    // Hide viewmodel nodes so they are excluded from the main scene pass.
    // OnAnimate() still runs for them (visibility doesn't affect animation),
    // so their absolute transforms stay current for the manual pass below.
    std::vector<bool> viewmodelWasVisible(m_viewmodelNodes.size());
    for (size_t i = 0; i < m_viewmodelNodes.size(); ++i)
    {
        viewmodelWasVisible[i] = m_viewmodelNodes[i]->isVisible();
        m_viewmodelNodes[i]->setVisible(false);
    }

    // Hide debug nodes for the same reason — they must not enter the bloom/
    // tonemap pipeline and are drawn after post-processing instead.
    std::vector<bool> debugWasVisible(m_debugNodes.size());
    for (size_t i = 0; i < m_debugNodes.size(); ++i)
    {
        debugWasVisible[i] = m_debugNodes[i]->isVisible();
        m_debugNodes[i]->setVisible(false);
    }

    // Hide LDR effect nodes (muzzle flashes, SPARK particles). They composite
    // onto the tonemapped backbuffer after post-processing to preserve their
    // additive blending as it was in the pre-HDR pipeline.
    std::vector<bool> ldrWasVisible(m_ldrEffectNodes.size());
    for (size_t i = 0; i < m_ldrEffectNodes.size(); ++i)
    {
        ldrWasVisible[i] = m_ldrEffectNodes[i]->isVisible();
        m_ldrEffectNodes[i]->setVisible(false);
    }

    // Hide the 3D-skybox miniature (and, when enabled, the skydome) so they are
    // excluded from the shadow/main/pre passes. They are drawn in drawSkyboxPass()
    // below with the scaled sky camera. When 3D sky is off, the skydome stays
    // visible and renders normally inside drawAll() — no behavior change.
    std::vector<bool> skyboxWasVisible(m_skyboxNodes.size());
    for (size_t i = 0; i < m_skyboxNodes.size(); ++i)
    {
        skyboxWasVisible[i] = m_skyboxNodes[i]->isVisible();
        m_skyboxNodes[i]->setVisible(false);
    }
    bool skydomeWasVisible = m_defaultSkyDome ? m_defaultSkyDome->isVisible() : false;
    if (m_sky3dEnabled && m_defaultSkyDome)
        m_defaultSkyDome->setVisible(false);

    // Shadow depth pre-pass — renders each assigned caster into its atlas quadrant.
    GpuStageTimer::mark(GpuStageTimer::SHADOW_BEGIN);
    if (!PresentDiag::s_noShadow)
    {
        FrameProfiler::Scope prof(FrameProfiler::CPU_SHADOW);
        drawShadowPass();
    }
    GpuStageTimer::mark(GpuStageTimer::SHADOW_END);

    // Refresh the UBO with this frame's shadow matrices/rects (the earlier fill
    // ran before the shadow pass and carried last frame's).
    updatePerFrameUBO(clustersOn);

    // 3D skybox: draw the miniature + skydome from the parallax-scaled camera,
    // then clear depth so the real world composites over it. Restores the main
    // camera + UBO before returning. Skipped entirely when no sky camera exists.
    if (m_sky3dEnabled)
        drawSkyboxPass(clustersOn);

    GpuStageTimer::mark(GpuStageTimer::SCENE_BEGIN);
    m_occlusion->beginFrame(m_sceneManager, m_driver);
    if (!PresentDiag::s_noDrawAll)
    {
        FrameProfiler::Scope prof(FrameProfiler::CPU_SCENE);
        SceneOcclusion::ScopedNodeCull cull(m_occlusion);
        m_sceneManager->drawAll();
    }
    else if (PresentDiag::s_loadRects > 0)
    {
        // Same GPU load as the stripped path, but landing in the scene FBO.
        const auto rs = m_sceneRTT ? m_sceneRTT->getSize() : m_driver->getScreenSize();
        const irr::core::recti full(0, 0, (s32)rs.Width, (s32)rs.Height);
        for (int i = 0; i < PresentDiag::s_loadRects; ++i)
            m_driver->draw2DRectangle(SColor(3, 128, 128, 128), full);
    }

    // Hair fringe — MUST run here, immediately after drawAll() and BEFORE
    // drawPrePass().
    //
    // COpenGLDriver::addDepthTexture reuses any existing depth texture of
    // matching size, and the pre-pass RTT is created at the scene RTT's size, so
    // the two SHARE ONE DEPTH BUFFER. drawPrePass() draws every solid buffer
    // with the pre-pass shader, so it writes depth over the hair cards. It now
    // alpha-tests (see prepassAlphaRef), but at the card's 0.5 cut-out, while
    // the fringe pass keeps everything down to ~0.02 — every texel between the
    // two thresholds would still be tested against depth written by its own
    // triangles and fail. Before the prepass alpha-tested at all this killed the
    // fringe outright: the hair went completely bald even with the core pass
    // disabled, and only showed up with the depth test off.
    //
    // Everything else drawn after the pre-pass (water, particles, decals) uses
    // the default LESSEQUAL and so passes on equal depth, which is why this only
    // ever bit the one pass that deliberately uses LESS.
    GpuStageTimer::mark(GpuStageTimer::SCENE_END);
    drawHairBlendPass();

    // Thin geometry pre-pass (opaque only — viewmodels are stamped in later by
    // drawPrePassViewmodels). Consumed by decals, SSAO, and soft particles.
    GpuStageTimer::mark(GpuStageTimer::PREPASS_BEGIN);
    {
        FrameProfiler::Scope prof(FrameProfiler::CPU_PREPASS);
        drawPrePass();
    }
    if (m_occlusionCheck)
        checkOcclusion();
    GpuStageTimer::mark(GpuStageTimer::PREPASS_END);

    // Screen-space decals — composited into the HDR scene between opaques and
    // transparents, so beams/tracers/water draw over them. Unlike SSAO's gentle
    // factors, decal cores multiply hard (~0.1-0.3) and survive the filmic
    // tonemap shoulder, so pre-tonemap placement stays visible.
    if (m_sceneRTT)
        m_driver->setRenderTarget(m_sceneRTT, false, false);
    if (m_decalManager)
    {
        m_decalManager->update(dt * 0.001f);   // dt is in ms; decal lifetimes are in seconds
        if (m_decalsEnabled)
            m_decalManager->render();
    }

    // Blit world geometry depth from the scene RTT into the backbuffer NOW,
    // before clearZBuffer() wipes it for the viewmodel pass.  The post-process
    // chain runs with depth-test and depth-write disabled, so this depth survives
    // untouched until the debug and LDR effect nodes render after post-processing.
    //
    // It MUST run before drawTransparentPass(): water is the one member of that
    // pass that depth-writes (to resolve its own box faces), and blitting after
    // it made the water surface an opaque occluder for everything composited
    // later — tool/zone brush overlays and SPARK particles on the far side of
    // the surface from the camera vanished. Nothing else in the transparent
    // pass writes depth, so this snapshot is the opaque world only.
    if (GLExt::BindFramebuffer && GLExt::BlitFramebuffer && m_sceneFBOId > 0 && !PresentDiag::s_noDepthBlit)
    {
        auto sz = m_sceneRTT->getSize();
        GLExt::BindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)m_sceneFBOId);
        // "The window" — the DXGI presenter's virtual back buffer when active. Its
        // depth format matches the scene RTT's; an FBO-to-FBO depth blit requires it.
        GLExt::BindFramebuffer(GL_DRAW_FRAMEBUFFER, s_presenter.windowFbo());
        GLExt::BlitFramebuffer(0, 0, (GLint)sz.Width, (GLint)sz.Height,
                               0, 0, (GLint)sz.Width, (GLint)sz.Height,
                               GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        // Restore scene RTT as the active FBO — the transparent pass (including
        // captureRefraction()'s read), clearZBuffer() and the viewmodel pass all use it.
        GLExt::BindFramebuffer(GL_FRAMEBUFFER, (GLuint)m_sceneFBOId);
    }

    // Sorted transparent pass — water, particles, crystal props (now phong_perpixel_transparent).
    if (m_transparentEnabled)
        drawTransparentPass();

    // Clear depth so viewmodels render on top of all world geometry,
    // then draw each visible viewmodel with normal depth test + write
    // so they self-occlude correctly.
    if (!m_viewmodelNodes.empty())
    {
        m_driver->clearZBuffer();
        for (size_t i = 0; i < m_viewmodelNodes.size(); ++i)
        {
            if (!viewmodelWasVisible[i]) continue;
            auto* n = m_viewmodelNodes[i];
            // Node was hidden during drawAll() so OnAnimate skipped updateAbsolutePosition().
            // Force it now so the world transform reflects the current parent (camera) position.
            n->updateAbsolutePosition();
            m_driver->setTransform(ETS_WORLD, n->getAbsoluteTransformation());
            n->render();

            // render() only draws this node's geometry, not child nodes.
            // Walk the subtree so effects parented to bones (e.g. muzzle flash billboards)
            // are also rendered in this pass.
            std::vector<irr::scene::ISceneNode*> stack;
            for (auto* child : n->getChildren())
                stack.push_back(child);
            while (!stack.empty())
            {
                auto* child = stack.back(); stack.pop_back();
                if (!child->isVisible()) continue;
                child->updateAbsolutePosition();
                m_driver->setTransform(ETS_WORLD, child->getAbsoluteTransformation());
                child->render();
                for (auto* gc : child->getChildren())
                    stack.push_back(gc);
            }
        }
    }

    // Restore viewmodel visibility for game logic / next frame
    for (size_t i = 0; i < m_viewmodelNodes.size(); ++i)
        m_viewmodelNodes[i]->setVisible(viewmodelWasVisible[i]);

    // Restore debug node visibility for game logic / next frame
    for (size_t i = 0; i < m_debugNodes.size(); ++i)
        m_debugNodes[i]->setVisible(debugWasVisible[i]);

    // Restore LDR effect node visibility for game logic / next frame
    for (size_t i = 0; i < m_ldrEffectNodes.size(); ++i)
        m_ldrEffectNodes[i]->setVisible(ldrWasVisible[i]);

    // Restore skybox miniature / skydome visibility
    for (size_t i = 0; i < m_skyboxNodes.size(); ++i)
        m_skyboxNodes[i]->setVisible(skyboxWasVisible[i]);
    if (m_defaultSkyDome)
        m_defaultSkyDome->setVisible(skydomeWasVisible);

    // Stamp viewmodels into the prepass at their true depth (their subtree
    // transforms were updated by the viewmodel pass above) — otherwise the gun
    // inherits AO from the world geometry behind it — then run SSAO.
    drawPrePassViewmodels();
    if (m_ssaoEnabled)
        drawSSAO();
    if (m_sceneRTT)
        m_driver->setRenderTarget(m_sceneRTT, false, false);

    // Decide submersion from the camera this frame was actually drawn with.
    updateUnderwaterPass();

    // Return to backbuffer and run the post-process chain (reads m_sceneRTT)
    if (m_sceneRTT)
        m_driver->setRenderTarget(nullptr, false, false);
    applyRenderViewport();
    if (m_autoExposure && m_lumRTT && m_lumMaterial >= 0)
    {
        static bool logged = false;
        if (!logged) { logged = true; spdlog::info("PresentDiag: auto-exposure active (skipped={})", PresentDiag::s_noExposure); }
        if (!PresentDiag::s_noExposure)
            measureAndAdaptExposure(dt);
    }

    // -presentlateclear: the window's colour is first touched here, right before
    // the composite, instead of at beginScene. (Depth was written by the blit.)
    if (PresentDiag::s_lateClear)
        m_driver->setRenderTarget(nullptr, true, false, SColor(PresentDiag::s_clearARGB));

    // When pixelate is the last enabled pass and there are LDR effect nodes, split
    // the chain: run everything except pixelate into a ppRTT, composite LDR effects
    // into that RTT, then apply pixelate over the combined result.
    // Note: ppRTTs have no depth buffer, so LDR effects render without depth occlusion
    // in this path — acceptable given the deliberately low-fi pixelation aesthetic.
    std::vector<PostProcessPass*> activePasses;
    for (auto& pass : m_postProcessPasses)
        if (pass.enabled) activePasses.push_back(&pass);

    const bool pixelateCaptureLDR =
        !activePasses.empty() &&
        activePasses.back()->name == "pixelate" &&
        !m_ldrEffectNodes.empty();

    if (pixelateCaptureLDR)
    {
        const int N = static_cast<int>(activePasses.size());

        // Run all passes except the final pixelate, writing to ppRTT.
        irr::video::ITexture* preSrc = m_sceneRTT;
        for (int i = 0; i < N - 1; ++i)
        {
            PostProcessPass* pass = activePasses[i];
            irr::video::ITexture* src = (i == 0) ? m_sceneRTT : m_ppRTT[(i - 1) % 2];
            irr::video::ITexture* dst = m_ppRTT[i % 2];
            m_driver->setRenderTarget(dst, true, false, irr::video::SColor(0));
            irr::video::SMaterial mat;
            mat.MaterialType    = static_cast<irr::video::E_MATERIAL_TYPE>(pass->materialTypeIndex);
            mat.setTexture(0, src);
            if (pass->needsOriginalScene) mat.setTexture(1, m_sceneRTT);
            mat.ZBuffer         = 0;
            mat.ZWriteEnable    = false;
            mat.Lighting        = false;
            mat.BackfaceCulling = false;
            clampPostProcessSampling(mat);
            m_driver->setMaterial(mat);
            drawFullscreenQuad();
            preSrc = dst;
        }

        // Apply pixelate: preSrc → backbuffer.
        // LDR effect nodes are rendered to the backbuffer unconditionally below,
        // after the depth blit, so they always depth-test against scene geometry.
        m_driver->setRenderTarget(nullptr, false, false);
        applyRenderViewport();
        {
            PostProcessPass* pixPass = activePasses.back();
            irr::video::SMaterial mat;
            mat.MaterialType    = static_cast<irr::video::E_MATERIAL_TYPE>(pixPass->materialTypeIndex);
            mat.setTexture(0, preSrc);
            mat.ZBuffer         = 0;
            mat.ZWriteEnable    = false;
            mat.Lighting        = false;
            mat.BackfaceCulling = false;
            clampPostProcessSampling(mat);
            m_driver->setMaterial(mat);
            drawFullscreenQuad();
        }
    }
    else
    {
        runPostProcessChain();
    }

    // Draw debug nodes directly to the backbuffer after post-processing so
    // they are never affected by bloom or tonemapping.
    // Animated mesh nodes with transparent materials must bypass n->render() for the
    // same reason as LDR effect nodes: render() skips transparent buffers outside drawAll().
    for (size_t i = 0; i < m_debugNodes.size(); ++i)
    {
        if (!debugWasVisible[i]) continue;
        auto* n = m_debugNodes[i];
        n->updateAbsolutePosition();
        const auto& absolute = n->getAbsoluteTransformation();
        m_driver->setTransform(ETS_WORLD, absolute);
        if (n->getType() == irr::scene::ESNT_ANIMATED_MESH)
        {
            auto* an = static_cast<irr::scene::IAnimatedMeshSceneNode*>(n);
            if (an->getMesh())
            {
                auto* animMesh = an->getMesh();
                auto* mesh     = posedMeshForNode(an);
                for (irr::u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
                {
                    m_driver->setTransform(ETS_WORLD,
                        bufferWorldTransform(absolute, animMesh, mesh, b));
                    m_driver->setMaterial(an->getMaterial(b));
                    m_driver->drawMeshBuffer(mesh->getMeshBuffer(b));
                }
            }
        }
        else
        {
            n->render();
        }
    }

    // Depth pre-pass: stamp viewmodel geometry into the backbuffer depth buffer so
    // LDR effects depth-test against the gun, not just world geometry.
    // Runs unconditionally — LDR nodes always render to the backbuffer (which holds the
    // blitted scene depth) so depth testing is consistent in both edit and game mode.
    if (!m_viewmodelNodes.empty())
        {
            irr::video::SMaterial depthMat;
            depthMat.ZWriteEnable = true;
            m_driver->setMaterial(depthMat);           // flush Irrlicht GL state (sets GL_LEQUAL)
            glDepthFunc(0x0207u /*GL_ALWAYS*/);        // override to always-pass so we force-write
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);

            for (size_t i = 0; i < m_viewmodelNodes.size(); ++i)
            {
                if (!viewmodelWasVisible[i]) continue;
                auto* n = m_viewmodelNodes[i];

                irr::scene::IMesh*         mesh     = nullptr;
                irr::scene::IAnimatedMesh* animMesh = nullptr;
                const auto ntype = n->getType();
                if (ntype == irr::scene::ESNT_ANIMATED_MESH)
                {
                    auto* a = static_cast<irr::scene::IAnimatedMeshSceneNode*>(n);
                    animMesh = a->getMesh();
                    if (animMesh) mesh = posedMeshForNode(a);
                }
                else if (ntype == irr::scene::ESNT_MESH || ntype == irr::scene::ESNT_OCTREE)
                    mesh = static_cast<irr::scene::IMeshSceneNode*>(n)->getMesh();

                if (!mesh) continue;
                const auto& absolute = n->getAbsoluteTransformation();
                for (irr::u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
                {
                    m_driver->setTransform(irr::video::ETS_WORLD,
                        bufferWorldTransform(absolute, animMesh, mesh, b));
                    m_driver->drawMeshBuffer(mesh->getMeshBuffer(b));
                }
            }

            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            // The raw glDepthFunc(GL_ALWAYS) above desynchronises Irrlicht's state tracker:
            // Irrlicht still believes depth func = GL_LEQUAL (from the setMaterial call before
            // the override), so it won't re-emit glDepthFunc when LDR nodes render — leaving
            // OpenGL in GL_ALWAYS mode and causing all LDR fragments to pass depth.
            // Explicitly restore here so the tracker and OpenGL agree.
            glDepthFunc(0x0203u /*GL_LEQUAL*/);
    }

    // Draw LDR effect nodes (muzzle flashes, SPARK particles) onto the tonemapped
    // backbuffer. Their additive blending behaves identically to the pre-HDR pipeline
    // because the destination pixels are already in [0,1] LDR after tonemapping.
    // Parent bone transforms remain valid: the viewmodel pass updated the full subtree
    // (including hidden children's params) before post-processing ran.
    for (size_t i = 0; i < m_ldrEffectNodes.size(); ++i)
    {
        if (!ldrWasVisible[i]) continue;
        auto* n = m_ldrEffectNodes[i];
        n->updateAbsolutePosition();
        m_driver->setTransform(ETS_WORLD, n->getAbsoluteTransformation());

        // CMeshSceneNode::render() skips transparent buffers when called outside
        // drawAll() because getSceneNodeRenderPass() returns a non-transparent pass.
        // For mesh nodes, draw all buffers directly to bypass that filter.
        const auto ntype = n->getType();
        if (ntype == irr::scene::ESNT_MESH || ntype == irr::scene::ESNT_OCTREE)
        {
            auto* mn = static_cast<irr::scene::IMeshSceneNode*>(n);
            irr::scene::IMesh* mesh = mn->getMesh();
            if (mesh)
            {
                for (irr::u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
                {
                    m_driver->setMaterial(mn->getMaterial(b));
                    m_driver->drawMeshBuffer(mesh->getMeshBuffer(b));
                }
            }
        }
        else
        {
            n->render();
        }
    }

    for (auto line : m_lineRenderableList[readBuffer])
    {
        SMaterial mtl;
        mtl.Lighting = false;

        m_driver->setMaterial(mtl);
        m_driver->setTransform(ETS_WORLD, IdentityMatrix);

        m_driver->draw3DLine(line.line.start, line.line.end, line.color);
    }

    {
        SMaterial mtl;
        mtl.Lighting = false;
        m_driver->setMaterial(mtl);
        m_driver->setTransform(ETS_WORLD, IdentityMatrix);
        for (auto& line : m_overlayLineList)
            m_driver->draw3DLine(line.line.start, line.line.end, line.color);
        m_overlayLineList.clear();
    }

    // On-top overlay lines: depth test disabled so they draw over geometry.
    {
        SMaterial mtl;
        mtl.Lighting = false;
        mtl.ZBuffer = 0;                        // depth test off (draw on top)
        m_driver->setMaterial(mtl);
        m_driver->setTransform(ETS_WORLD, IdentityMatrix);
        for (auto& line : m_overlayLineListOnTop)
            m_driver->draw3DLine(line.line.start, line.line.end, line.color);
        m_overlayLineListOnTop.clear();
    }

	m_driver->enableMaterial2D();
	{
		for (const auto& image : m_imageRenderableList[readBuffer]) {
			if (!image.image) {
				continue;
			}

			auto src_rect = image.hasSrcRect
				? image.srcRect
				: irr::core::rect<s32>(0, 0, image.image->getSize().Width, image.image->getSize().Height);

			if (image.isScaled) {
				irr::video::SColor corners[4] = { image.color, image.color, image.color, image.color };
				m_driver->draw2DImage(image.image, image.destRect, src_rect, nullptr, corners, image.use_alpha);
			} else {
				m_driver->draw2DImage(image.image, image.position, src_rect, nullptr, image.color, image.use_alpha);
			}
		}
	}
	m_driver->enableMaterial2D(false);

	m_driver->enableMaterial2D();
	{
		for (const auto& rect : m_rectangleRenderableList[readBuffer]) {
			m_driver->draw2DRectangle(rect.color, rect.position);
		}
	}
	m_driver->enableMaterial2D(false);


	for (const auto& text : m_textRenderableList[readBuffer]) {
		text.font->draw(text.text, text.position, text.color, text.hcenter, text.vcenter);
	}

    // Hand the rendered scene to the editor viewport panel and wipe the backbuffer,
    // so what remains under the UI is black rather than a corner-anchored 3D view.
    // Note this runs even when the panel is hidden — the rest of draw() must not be
    // skipped, as the 3D overlay line lists are consumed and cleared inside it.
    drawPrePassDebugOverlay();
    drawShadowAtlasDebugOverlay();

    if (m_useViewportPanel && Engine::Get() && Engine::Get()->isEditorMode() && !PresentDiag::s_noPanelCopy)
        copyBackbufferToViewportRTT();

    ImGui::Render();
    if (!PresentDiag::s_noImGui)
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    // Draw and present the torn-off panels, then restore the main context. Must come
    // after the main viewport's draw and before endScene() swaps the main DC.
    renderPlatformWindows();

	//m_driver->runAllOcclusionQueries(false);
	//m_driver->updateAllOcclusionQueries();

    GpuStageTimer::mark(GpuStageTimer::FRAME_END);
    PresentDiag::beforeSwap(m_driver);
    m_driver->endScene();
    PresentDiag::afterSwap(m_driver);
}

// Live hair tuning shared by the core and fringe callback instances
// (console r_haircutoff / r_hairgain). 0 cutoff means "use the material's own".
float HairShaderCallback::s_coreCutoff = 0.0f;
float HairShaderCallback::s_fringeGain = 1.0f;
float HairShaderCallback::s_coreOff    = 0.0f;

FoliageShaderCallback::Tuning FoliageShaderCallback::s_tuning;
float ShaderConstantSetCallBack::shadowSoftness = 1.5f;
float ShaderConstantSetCallBack::parallaxSteps  = 24.0f;
float ShaderConstantSetCallBack::bakedDirection = 1.0f;
bool  ShaderConstantSetCallBack::reflectionProbes = true;

void FoliageShaderCallback::OnSetConstants(IMaterialRendererServices* services, s32 userData)
{
    ShaderConstantSetCallBack::OnSetConstants(services, userData);

    float isLeaf = FoliagePrep::isLeafTexture(currentMaterial().getTexture(SLOT_DIFFUSE)) ? 1.0f : 0.0f;
    services->setPixelShaderConstant("uIsLeaf",            &isLeaf,              1);
    services->setPixelShaderConstant("uAlphaCutoff",       &m_alphaCutoff,       1);
    services->setPixelShaderConstant("uFoliageWrap",       &s_tuning.wrap,         1);
    services->setPixelShaderConstant("uFoliageTrans",      &s_tuning.transmission, 1);
    services->setPixelShaderConstant("uFoliageTransPower", &s_tuning.transPower,   1);
    services->setPixelShaderConstant("uFoliageAO",         &s_tuning.ao,           1);
    services->setPixelShaderConstant("uFoliageHemi",       &s_tuning.hemi,         1);
    services->setPixelShaderConstant("uFoliageCard",       &s_tuning.card,         1);
    services->setPixelShaderConstant("uFoliageSpec",       &s_tuning.specular,     1);
    services->setPixelShaderConstant("uFoliageNormalMap",  &s_tuning.normalMap,    1);
    services->setPixelShaderConstant("uFoliageDebug",      &s_tuning.debug,        1);
}

void HairShaderCallback::reportBinding(bool isFringe, bool blendOk, bool cutoffOk)
{
    spdlog::info("hair shader callback [{}]: uBlendPass bound={} uCoreCutoff bound={}",
        isFringe ? "FRINGE" : "core", blendOk, cutoffOk);
    if (!blendOk)
        spdlog::error("  uBlendPass did not bind - the fringe pass cannot tell itself "
                      "apart from the core, so it alpha-tests like the core and is "
                      "then rejected by the depth test. This is the bug.");
}

void RenderManager::createShaderMaterial(
    std::string name, std::string fragment, std::string vertex,
    E_MATERIAL_TYPE materialType, E_PIXEL_SHADER_TYPE psVersion, E_VERTEX_SHADER_TYPE vsVersion,
    float alphaCutoff)
{
    ShaderMaterial shader(name);
    shader.alphaCutoff = alphaCutoff;

    shader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
        vertex.c_str(), "main", vsVersion,
        fragment.c_str(), "main", psVersion,
        m_shaderConstantCallBack, materialType, 0, EGSL_DEFAULT);

    // Irrlicht returns -1 when the GLSL fails to compile or link, and says
    // nothing else about it through our logger — the surface then renders with
    // whatever material type -1 resolves to, which looks like a shading bug
    // rather than a build failure. The compiler's own diagnostics go to
    // Irrlicht's logger, not this one, so this line is the tell.
    if (shader.material < 0)
        spdlog::error("RenderManager: shader '{}' FAILED to build ({} + {}) - "
                      "surfaces using it will render wrong", name, vertex, fragment);

    ShaderMaterialManager::add(shader);
}

void RenderManager::createDefaultShaders()
{
    createShaderMaterial("phong_perpixel", "content/shader/phong_perpixel.frag", "content/shader/phong_perpixel.vert");

    // Additive color shader — texture * DiffuseColor uniform, additive blending.
    // Used for laser beams, muzzle flashes, and any effect that needs a tinted additive material.
    {
        m_additiveColorCallback = new AdditiveColorCallback();
        ShaderMaterial s("additive_color");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/additive_color.vert", "main", EVST_VS_2_0,
            "content/shader/additive_color.frag", "main", EPST_PS_2_0,
            m_additiveColorCallback, EMT_TRANSPARENT_ADD_COLOR, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
    }

    // Transparent variant — same shader, alpha-blended base material.
    // Used for crystal/glassy props; Fresnel and opacity driven by MaterialTypeParams[2]/[3]
    // and DiffuseColor.alpha rather than a separate shader + RTT pass.
    {
        ShaderMaterial phongTransp("phong_perpixel_transparent");
        phongTransp.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/phong_perpixel.vert", "main", EVST_VS_2_0,
            "content/shader/phong_perpixel.frag", "main", EPST_PS_2_0,
            m_shaderConstantCallBack, EMT_TRANSPARENT_ALPHA_CHANNEL, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(phongTransp);
    }

    // Alpha-tested variant — the SAME shader source as phong_perpixel, only the
    // base material differs. EMT_TRANSPARENT_ALPHA_CHANNEL_REF enables
    // glAlphaFunc(GL_GREATER, 0.5) against the alpha the fragment shader already
    // writes (texColor.a * uAlpha), and its isTransparent() is false, so masked
    // meshes stay in the SOLID pass with depth writes — no sorting artefacts.
    // Used for glTF alphaMode:MASK (hair cards, eyelashes, foliage cut-outs).
    // Deliberately NOT foliage.frag: that is a stripped fork with no shadows,
    // no spotlights and no env map, which hair does need.
    createShaderMaterial("phong_perpixel_masked",
        "content/shader/phong_perpixel.frag",
        "content/shader/phong_perpixel.vert",
        EMT_TRANSPARENT_ALPHA_CHANNEL_REF,
        EPST_PS_2_0, EVST_VS_2_0,
        0.5f);   // prepass cut-out: matches the fixed-function glAlphaFunc ref

    // Skin shader — pre-integrated subsurface scattering (Penner) driven by a
    // curvature estimate from screen-space derivatives, plus a dual-lobe
    // specular. Solid base: skin is opaque. Assigned per BUFFER through
    // MeshComponent::bufferShaderOverrides, never node-wide — a character's
    // armour must not get it.
    {
        ShaderMaterial skinShader("skin");
        skinShader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/phong_perpixel.vert", "main", EVST_VS_2_0,
            "content/shader/skin.frag",           "main", EPST_PS_2_0,
            m_skinCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        if (skinShader.material < 0)
            spdlog::error("RenderManager: {} FAILED to build - buffers assigned the "
                          "{} shader will render wrong", "skin.frag", "skin");
        ShaderMaterialManager::add(skinShader);
    }

    // Sign text shader — phong_perpixel plus one tint multiply into albedo,
    // for the glyph geometry SignTextMesh generates. Same alpha-tested base as
    // phong_perpixel_masked, so the lettering stays in the SOLID pass with
    // depth writes and never sorts against the board it sits 2 mm in front of.
    {
        ShaderMaterial signText("sign_text");
        signText.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/phong_perpixel.vert", "main", EVST_VS_2_0,
            "content/shader/sign_text.frag",      "main", EPST_PS_2_0,
            m_signTextCallback, EMT_TRANSPARENT_ALPHA_CHANNEL_REF, 0, EGSL_DEFAULT);
        // Prepass cut-out at the same 0.5 the fixed-function alpha test uses,
        // so the depth prepass carves the same glyph shapes the shaded pass draws.
        signText.alphaCutoff = 0.5f;
        if (signText.material < 0)
            spdlog::error("RenderManager: sign_text FAILED to build - sign lettering "
                          "will render wrong");
        ShaderMaterialManager::add(signText);
    }

    // Hair shader — Kajiya-Kay dual anisotropic specular over the same
    // alpha-tested base as phong_perpixel_masked. The fixed-function alpha test
    // stays at its 0.5, but the shader discards on its own (lower) cutoff first
    // and then writes alpha 1.0, so the real threshold is uAlphaCutoff.
    {
        ShaderMaterial hairShader("hair");
        hairShader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/phong_perpixel.vert", "main", EVST_VS_2_0,
            "content/shader/hair.frag",           "main", EPST_PS_2_0,
            m_hairCallback, EMT_TRANSPARENT_ALPHA_CHANNEL_REF, 0, EGSL_DEFAULT);
        // Prepass cut-out. hair.frag's own discard runs at uAlphaCutoff, which is
        // usually LOWER than this; the prepass therefore drops a few wispy pixels
        // the shaded pass keeps. That direction only costs a little AO, where the
        // opposite would stamp the whole hair card into the depth channel.
        hairShader.alphaCutoff = 0.5f;
        if (hairShader.material < 0)
            spdlog::error("RenderManager: {} FAILED to build - buffers assigned the "
                          "{} shader will render wrong", "hair.frag", "hair");
        ShaderMaterialManager::add(hairShader);
        m_hairCoreMat = hairShader.material;
    }

    // Blended fringe pass — the SAME hair.frag over an alpha-blended base, with
    // its own callback instance so uBlendPass is 1. Never assigned to a buffer:
    // drawHairBlendPass() draws the hair buffers a second time with it. It is
    // registered through ShaderMaterialManager anyway so the editor's shader
    // list and any .ent that names it resolve.
    {
        ShaderMaterial hairBlend("hair_blend");
        hairBlend.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/phong_perpixel.vert", "main", EVST_VS_2_0,
            "content/shader/hair.frag",           "main", EPST_PS_2_0,
            m_hairBlendCallback, EMT_TRANSPARENT_ALPHA_CHANNEL, 0, EGSL_DEFAULT);
        if (hairBlend.material < 0)
            spdlog::error("RenderManager: hair_blend FAILED to build - hair will have "
                          "hard cut-out edges only");
        ShaderMaterialManager::add(hairBlend);
        m_hairBlendMat = hairBlend.material;
    }

    // Barrel heat shader — identical PBR base, plus blackbody heat glow driven
    // by uHeatLevel pushed each frame by BarrelHeatShaderCallback.
    {
        ShaderMaterial barrelHeatShader("barrel_heat");
        barrelHeatShader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/barrel_heat.vert", "main", EVST_VS_2_0,
            "content/shader/barrel_heat.frag", "main", EPST_PS_2_0,
            m_barrelHeatCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(barrelHeatShader);
    }

    // Water shader — its own callback carries the per-entity look, which travels
    // inside the SMaterial (colour slots + all eight MaterialTypeParams).
    //
    // The base is EMT_TRANSPARENT_VERTEX_ALPHA, not EMT_TRANSPARENT_ALPHA_CHANNEL.
    // Both set the same SRC_ALPHA / ONE_MINUS_SRC_ALPHA blend, but the latter
    // also issues glAlphaFunc(GL_GREATER, material.MaterialTypeParam) — and
    // MaterialTypeParam aliases MaterialTypeParams[0], which water needs as a
    // data slot. With that base, storing a value >= 1 in slot 0 would raise the
    // alpha-test reference above any alpha the shader can output and the water
    // would silently vanish. The vertex-alpha base runs no alpha test at all.
    ShaderMaterial waterShader("water");
    waterShader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
        "content/shader/water.vert", "main", EVST_VS_2_0,
        "content/shader/water.frag", "main", EPST_PS_2_0,
        m_waterCallback, EMT_TRANSPARENT_VERTEX_ALPHA, 0, EGSL_DEFAULT);
    ShaderMaterialManager::add(waterShader);

    // Foliage + grass — one fragment shader (foliage.frag, GENERATED by
    // Tools/assemble_character_shaders.py: phong_perpixel's shadows / spots /
    // clusters / env map plus canopy-normal leaf lighting), two vertex shaders.
    // Leaf buffers are found and prepared at load by FoliagePrep; the callback
    // only looks the verdict up. Each ShaderMaterial::alphaCutoff (prepass)
    // matches its callback's uAlphaCutoff (shaded pass).
    {
        ShaderMaterial foliageShader("foliage");
        foliageShader.alphaCutoff = 0.5f;
        foliageShader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/foliage.vert", "main", EVST_VS_2_0,
            "content/shader/foliage.frag", "main", EPST_PS_2_0,
            m_foliageCallback, EMT_TRANSPARENT_ALPHA_CHANNEL_REF, 0, EGSL_DEFAULT);
        if (foliageShader.material < 0)
            spdlog::error("RenderManager: shader 'foliage' (foliage.vert, foliage.frag) FAILED "
                          "to build - foliage props will render wrong");
        ShaderMaterialManager::add(foliageShader);
    }

    // Grass — the same fragment shader over a wind-swayed vertex shader.
    // NOTE: grass.vert displaces vertices for wind and the prepass does not, so
    // the prepass silhouette lags the shaded one by the sway amplitude. The
    // cut-out is still what keeps grass from stamping solid quads.
    {
        ShaderMaterial grassShader("grass");
        grassShader.alphaCutoff = 0.4f;
        grassShader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/grass.vert",   "main", EVST_VS_2_0,
            "content/shader/foliage.frag", "main", EPST_PS_2_0,
            m_grassCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        if (grassShader.material < 0)
            spdlog::error("RenderManager: shader 'grass' (grass.vert, foliage.frag) FAILED "
                          "to build - grass props will render wrong");
        ShaderMaterialManager::add(grassShader);
    }

    // Terrain blend shader — splat map blending over original diffuse, reuses phong_perpixel.vert.
    {
        ShaderMaterial terrainShader("terrain_blend");
        terrainShader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/phong_perpixel.vert", "main", EVST_VS_2_0,
            "content/shader/terrain_blend.frag",  "main", EPST_PS_2_0,
            m_terrainCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(terrainShader);
    }

    // Shadow depth shader — used for the light-POV depth pre-pass.
    // SOverrideMaterial forces all solid geometry through it; only writes depth to R channel.
    {
        m_shadowDepthCallback = new ShadowDepthCallback();
        ShaderMaterial shadowShader("shadow_depth");
        shadowShader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/shadow_depth.vert", "main", EVST_VS_2_0,
            "content/shader/shadow_depth.frag", "main", EPST_PS_2_0,
            m_shadowDepthCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(shadowShader);
        m_shadowDepthMat = shadowShader.material;
    }


    // Thin geometry pre-pass — view-space normal + linear depth. Consumed by
    // SSAO, soft particles, decals and the water shader. Its callback pushes the
    // diffuse sampler and the alpha cut-out reference; everything else comes
    // from GL built-in matrices.
    {
        m_prepassCallback = new PrepassCallback();
        ShaderMaterial s("prepass");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/prepass.vert", "main", EVST_VS_2_0,
            "content/shader/prepass.frag", "main", EPST_PS_2_0,
            m_prepassCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        m_prepassMat = s.material;
    }

    // SSAO generation + blur — not chain passes; run explicitly by drawSSAO().
    {
        m_ssaoGenCallback = new SSAOGenCallback();
        ShaderMaterial s("ssao_gen");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",     "main", EVST_VS_2_0,
            "content/shader/ssao_gen.frag", "main", EPST_PS_2_0,
            m_ssaoGenCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        m_ssaoGenMat = s.material;
    }
    {
        m_ssaoBlurCallback = new SSAOBlurCallback();
        ShaderMaterial s("ssao_blur");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",      "main", EVST_VS_2_0,
            "content/shader/ssao_blur.frag", "main", EPST_PS_2_0,
            m_ssaoBlurCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        m_ssaoBlurMat = s.material;
    }

    if (m_prepassMat < 0 || m_ssaoGenMat < 0 || m_ssaoBlurMat < 0)
        spdlog::error("RenderManager: SSAO shader compile failure (prepass={}, gen={}, blur={}) — SSAO inactive",
                      m_prepassMat, m_ssaoGenMat, m_ssaoBlurMat);

    // Soft particle material — SPARK renderers are swapped onto this by
    // ParticleSystemLoader. Base is EMT_ONETEXTURE_BLEND: SPARK's setBlending()
    // packs its blend factors (SRC_ALPHA/ONE for add, SRC_ALPHA/INV_SRC_ALPHA
    // for alpha) into MaterialTypeParam, and the base renderer keeps honoring
    // them — the shader only adds the depth fade. Do NOT base this on
    // EMT_TRANSPARENT_* types: they ignore vertex alpha (breaking SPARK's
    // per-particle fade) or misread the packed param as an alpha-test ref.
    {
        auto* softCb = new SoftParticleCallback();
        m_softParticleCallback = softCb;
        ShaderMaterial s("soft_particle");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/soft_particle.vert", "main", EVST_VS_2_0,
            "content/shader/soft_particle.frag", "main", EPST_PS_2_0,
            softCb, EMT_ONETEXTURE_BLEND, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        if (s.material < 0)
            spdlog::error("RenderManager: soft particle shader compile failure");
    }

    // Post-process passes — blit (passthrough) and FXAA are mutually exclusive at startup.
    // Both shaders are always compiled; only one is enabled based on antialiasingFactor.
    // Use setPostProcessPassEnabled() to switch between them at runtime.
    const bool fxaaEnabled = m_configuration.antialiasingFactor > 0;

    // Bloom passes (disabled by default — call setBloomEnabled(true) to activate).
    // Order matters: bright → blur_h → blur_v → composite, then blit/fxaa on top.
    {
        m_bloomBrightCallback = new BloomBrightCallback();
        ShaderMaterial s("bloom_bright_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",       "main", EVST_VS_2_0,
            "content/shader/bloom_bright.frag","main", EPST_PS_2_0,
            m_bloomBrightCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        registerPostProcessPass(PostProcessPass("bloom_bright", s.material, m_bloomBrightCallback, false));
    }
    {
        m_bloomBlurHCallback = new BloomBlurCallback();
        m_bloomBlurHCallback->direction[0] = 1.0f;
        m_bloomBlurHCallback->direction[1] = 0.0f;
        ShaderMaterial s("bloom_blur_h_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",      "main", EVST_VS_2_0,
            "content/shader/bloom_blur.frag","main", EPST_PS_2_0,
            m_bloomBlurHCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        registerPostProcessPass(PostProcessPass("bloom_blur_h", s.material, m_bloomBlurHCallback, false));
    }
    {
        m_bloomBlurVCallback = new BloomBlurCallback();
        m_bloomBlurVCallback->direction[0] = 0.0f;
        m_bloomBlurVCallback->direction[1] = 1.0f;
        ShaderMaterial s("bloom_blur_v_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",      "main", EVST_VS_2_0,
            "content/shader/bloom_blur.frag","main", EPST_PS_2_0,
            m_bloomBlurVCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        registerPostProcessPass(PostProcessPass("bloom_blur_v", s.material, m_bloomBlurVCallback, false));
    }
    {
        m_bloomCompositeCallback = new BloomCompositeCallback();
        ShaderMaterial s("bloom_composite_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",           "main", EVST_VS_2_0,
            "content/shader/bloom_composite.frag","main", EPST_PS_2_0,
            m_bloomCompositeCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        PostProcessPass compositePass("bloom_composite", s.material, m_bloomCompositeCallback, false);
        compositePass.needsOriginalScene = true;
        registerPostProcessPass(compositePass);
    }

    // Underwater — AFTER bloom_composite, which re-reads the untouched m_sceneRTT
    // (needsOriginalScene) and would throw away anything done before it; BEFORE
    // tonemap, so the fog works in the same linear HDR space as water.frag's.
    // Enabled per frame by updateUnderwaterPass(), never by hand.
    {
        m_underwaterCallback = new UnderwaterCallback();
        ShaderMaterial s("underwater_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",       "main", EVST_VS_2_0,
            "content/shader/underwater.frag", "main", EPST_PS_2_0,
            m_underwaterCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        if (s.material < 0)
            spdlog::error("RenderManager: underwater shader compile failure");
        else
            registerPostProcessPass(PostProcessPass("underwater", s.material, m_underwaterCallback, false));
    }

    // Tonemapping (ACES filmic + gamma) — sits between bloom and FXAA.
    {
        m_tonemapCallback = new TonemapCallback();
        ShaderMaterial s("tonemap_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",    "main", EVST_VS_2_0,
            "content/shader/tonemap.frag", "main", EPST_PS_2_0,
            m_tonemapCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        registerPostProcessPass(PostProcessPass("tonemap", s.material, m_tonemapCallback, true));
    }

    // SSAO apply — directly AFTER tonemap (LDR space). Applied to the HDR scene
    // instead, the filmic curve's shoulder at high exposure would compress the
    // AO darkening into invisibility.
    {
        m_ssaoApplyCallback = new SSAOApplyCallback();
        ShaderMaterial s("ssao_apply_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",       "main", EVST_VS_2_0,
            "content/shader/ssao_apply.frag", "main", EPST_PS_2_0,
            m_ssaoApplyCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        registerPostProcessPass(PostProcessPass("ssao_apply", s.material, m_ssaoApplyCallback, m_ssaoEnabled));
    }

    // Color grading — saturation boost + tint + brightness (disabled by default; enable for Unreal mode).
    {
        m_colorGradeCallback = new ColorGradeCallback();
        irr::s32 cgMat = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert", "main", EVST_VS_2_0,
            "content/shader/colorgrade.frag", "main", EPST_PS_2_0,
            m_colorGradeCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(ShaderMaterial("colorgrade", cgMat));
        registerPostProcessPass(PostProcessPass("colorgrade", cgMat, m_colorGradeCallback, false));
    }

    // Posterize — color banding (disabled by default; enable for Unreal mode).
    {
        m_posterizeCallback = new PosterizeCallback();
        irr::s32 pzMat = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert", "main", EVST_VS_2_0,
            "content/shader/posterize.frag", "main", EPST_PS_2_0,
            m_posterizeCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(ShaderMaterial("posterize", pzMat));
        registerPostProcessPass(PostProcessPass("posterize", pzMat, m_posterizeCallback, false));
    }

    // Film grain — analog noise (disabled by default).
    {
        m_filmGrainCallback = new FilmGrainCallback();
        irr::s32 fgMat = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert", "main", EVST_VS_2_0,
            "content/shader/filmgrain.frag", "main", EPST_PS_2_0,
            m_filmGrainCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(ShaderMaterial("filmgrain", fgMat));
        registerPostProcessPass(PostProcessPass("filmgrain", fgMat, m_filmGrainCallback, false));
    }

    // Radiation exposure — yellow vignette + aberration + flicker (disabled by default).
    {
        m_radiationCallback = new RadiationCallback();
        irr::s32 rMat = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",      "main", EVST_VS_2_0,
            "content/shader/radiation.frag", "main", EPST_PS_2_0,
            m_radiationCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(ShaderMaterial("radiation", rMat));
        registerPostProcessPass(PostProcessPass("radiation", rMat, m_radiationCallback, false));
    }

    {
        m_blitCallback = new FXAAShaderCallback();
        ShaderMaterial blitShader("blit_pp");
        blitShader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert", "main", EVST_VS_2_0,
            "content/shader/blit.frag", "main", EPST_PS_2_0,
            m_blitCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(blitShader);
        m_blitMat = blitShader.material;
        registerPostProcessPass(PostProcessPass("blit", blitShader.material, m_blitCallback, !fxaaEnabled));
    }

    {
        m_fxaaCallback = new FXAAShaderCallback();
        ShaderMaterial fxaaShader("fxaa_pp");
        fxaaShader.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert", "main", EVST_VS_2_0,
            "content/shader/fxaa.frag", "main", EPST_PS_2_0,
            m_fxaaCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(fxaaShader);
        registerPostProcessPass(PostProcessPass("fxaa", fxaaShader.material, m_fxaaCallback, fxaaEnabled));
    }

    // Sharpening — applied last to recover softness introduced by FXAA.
    {
        m_sharpenCallback = new SharpenCallback();
        ShaderMaterial s("sharpen_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",     "main", EVST_VS_2_0,
            "content/shader/sharpen.frag",  "main", EPST_PS_2_0,
            m_sharpenCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        registerPostProcessPass(PostProcessPass("sharpen", s.material, m_sharpenCallback, true));
    }

    // Pixelation — creative blocky-pixel effect, disabled by default.
    {
        m_pixelateCallback = new PixelateCallback();
        ShaderMaterial s("pixelate_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",      "main", EVST_VS_2_0,
            "content/shader/pixelate.frag",  "main", EPST_PS_2_0,
            m_pixelateCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        registerPostProcessPass(PostProcessPass("pixelate", s.material, m_pixelateCallback, false));
    }

    // Telescopic sight — registered LAST so it operates on the finished image.
    // Anything after it (sharpen especially) would work against the blur it just
    // applied. Disabled by default; the sniper turns it on while scoped.
    {
        m_scopeCallback = new ScopeCallback();
        ShaderMaterial s("scope_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",   "main", EVST_VS_2_0,
            "content/shader/scope.frag",  "main", EPST_PS_2_0,
            m_scopeCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        registerPostProcessPass(PostProcessPass("scope", s.material, m_scopeCallback, false));
    }

    // Luminance measurement — not a chain pass; rendered to a 1x1 RTT each frame
    // by measureAndAdaptExposure() when auto-exposure is enabled.
    {
        m_lumMeasureCallback = new LumMeasureCallback();
        ShaderMaterial s("lum_measure_pp");
        s.material = m_gpu->addHighLevelShaderMaterialFromFiles(
            "content/shader/fxaa.vert",        "main", EVST_VS_2_0,
            "content/shader/lum_measure.frag", "main", EPST_PS_2_0,
            m_lumMeasureCallback, EMT_SOLID, 0, EGSL_DEFAULT);
        ShaderMaterialManager::add(s);
        m_lumMaterial = s.material;
    }
}

void RenderManager::initDefaultSkyDome(std::string texture)
{
    m_currentSkydomeTexture = texture;

    m_driver->setTextureCreationFlag(irr::video::ETCF_CREATE_MIP_MAPS, false);

    m_defaultSkyDome = m_sceneManager->addSkyDomeSceneNode(
        m_driver->getTexture(texture.c_str()), 64, 32, 1.0f, 2.0f, 500.0f);

    m_driver->setTextureCreationFlag(irr::video::ETCF_CREATE_MIP_MAPS, true);

    // The env map is NOT derived from the skydome — see SceneDescriptor::
    // envmap_texture. WorldManager applies it from the scene descriptor.
}

void RenderManager::removeDefaultSkyDome()
{
    if (m_defaultSkyDome) {
        m_defaultSkyDome->remove();
        m_currentSkydomeTexture = std::string();
    }
}

void RenderManager::swapSkyDomeTexture(std::string texture)
{
    m_currentSkydomeTexture = texture;

    if (m_defaultSkyDome) 
	{
		m_driver->setTextureCreationFlag(irr::video::ETCF_CREATE_MIP_MAPS, false);
        m_defaultSkyDome->setMaterialTexture(0, m_driver->getTexture(texture.c_str()));
		m_driver->setTextureCreationFlag(irr::video::ETCF_CREATE_MIP_MAPS, true);
    }

    // Env map intentionally untouched — it is a separate scene property now.
}

void RenderManager::setEnvMap(const std::string& texturePath)
{
    m_currentEnvMapTexture = texturePath;

    irr::video::ITexture* tex = nullptr;
    if (!texturePath.empty())
    {
        // Env maps get downsampled to ENV_MAP_WIDTH before upload. Skydome
        // panoramas run to 8192x4096, which is 134 MB of VRAM for something the
        // shader deliberately blurs by roughness — and the fine detail it throws
        // away is exactly the high-frequency content that makes glossy surfaces
        // crawl. A box filter down to 512x256 is both cheaper and better looking.
        const irr::core::stringc scaledName =
            irr::core::stringc(texturePath.c_str()) + "_envscaled";

        tex = m_driver->findTexture(scaledName);
        if (!tex)
        {
            if (irr::video::IImage* src = m_driver->createImageFromFile(texturePath.c_str()))
            {
                const irr::u32 w = ENV_MAP_WIDTH;
                const irr::u32 h = ENV_MAP_WIDTH / 2;   // equirectangular is always 2:1
                if (src->getDimension().Width > w)
                {
                    // NB: not named 'small' — rpcndr.h (via windows.h) defines
                    // that as a macro for char.
                    if (irr::video::IImage* scaled = m_driver->createImage(
                            irr::video::ECF_A8R8G8B8, irr::core::dimension2d<irr::u32>(w, h)))
                    {
                        src->copyToScalingBoxFilter(scaled);
                        tex = m_driver->addTexture(scaledName, scaled);
                        scaled->drop();
                    }
                }
                else
                {
                    tex = m_driver->addTexture(scaledName, src);
                }
                src->drop();
            }
        }

        // Fall back to a straight load if anything above failed.
        if (!tex)
            tex = m_driver->getTexture(texturePath.c_str());
    }
    m_shaderConstantCallBack->setEnvMap(tex);

    // phong_perpixel fakes a prefiltered IBL by sampling this with an explicit
    // LOD, so it needs a mip chain. Guarantee one rather than trusting the
    // creation flags: the fallback path can hand back a texture that was first
    // loaded elsewhere with ETCF_CREATE_MIP_MAPS off (the skydome does exactly
    // that), and without levels textureLod() silently returns mip 0 — every
    // glossy surface then gets a razor-sharp mirror reflection.
    if (tex && GLExt::GenerateMipmap && GLExt::ActiveTexture)
    {
        GLExt::ActiveTexture(GL_TEXTURE0 + 12);
        glBindTexture(GL_TEXTURE_2D, tex->getNativeHandle());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1000);
        GLExt::GenerateMipmap(GL_TEXTURE_2D);
        GLExt::ActiveTexture(GL_TEXTURE0);
    }
}

void RenderManager::clearEnvMap()
{
    m_currentEnvMapTexture.clear();
    m_shaderConstantCallBack->setEnvMap(nullptr);
}

ISceneNode *RenderManager::getNodeFromRay(const line3d<f32>& ray)
{
    vector3df point;
    triangle3df triangle;

    return m_sceneManager->getSceneCollisionManager()->getSceneNodeAndCollisionPointFromRay(
        ray, point, triangle, 0, nullptr, true);
}

ISceneNode *RenderManager::getNodeFromRay(const line3d<f32>& ray, vector3df& outHit)
{
    triangle3df triangle;
    return m_sceneManager->getSceneCollisionManager()->getSceneNodeAndCollisionPointFromRay(
        ray, outHit, triangle, 0, nullptr, true);
}

ISceneNode *RenderManager::getNodeFromRay(const line3d<f32>& ray, vector3df& outHit, triangle3df& outTriangle)
{
    return m_sceneManager->getSceneCollisionManager()->getSceneNodeAndCollisionPointFromRay(
        ray, outHit, outTriangle, 0, nullptr, true);
}

vector3df RenderManager::getPoint3DFromRay(const line3d<f32>& ray)
{
    vector3df point;
    triangle3df triangle;

    m_sceneManager->getSceneCollisionManager()->getSceneNodeAndCollisionPointFromRay(ray, point, triangle);

    return point;
}

ISceneNode *RenderManager::getNodeFromCursorPosition(ICameraSceneNode *camera)
{
    return getNodeFromRay(m_sceneManager->getSceneCollisionManager()->getRayFromScreenCoordinates(
        m_device->getCursorControl()->getPosition(), camera ? camera : m_sceneManager->getActiveCamera()));
}

ISceneNode *RenderManager::getNodeFromCursorPosition(vector3df& outHit, ICameraSceneNode *camera)
{
    return getNodeFromRay(m_sceneManager->getSceneCollisionManager()->getRayFromScreenCoordinates(
        m_device->getCursorControl()->getPosition(), camera ? camera : m_sceneManager->getActiveCamera()), outHit);
}

vector3df RenderManager::getPoint3DFromCursorPosition(ICameraSceneNode *camera)
{
    return getPoint3DFromRay(m_sceneManager->getSceneCollisionManager()->getRayFromScreenCoordinates(
        m_device->getCursorControl()->getPosition(), camera ? camera : m_sceneManager->getActiveCamera()));
}

ISceneNode* RenderManager::getNodeFromRaycast(vector3df start, vector3df end)
{
    line3df ray(start, end);
    vector3df point;
    triangle3df tri;
    return m_sceneManager->getSceneCollisionManager()->getSceneNodeAndCollisionPointFromRay(ray, point, tri);
}

ISceneNode* RenderManager::getNodeFromRaycast(vector3df start, vector3df end, vector3df& outHit)
{
    line3df ray(start, end);
    triangle3df tri;
    return m_sceneManager->getSceneCollisionManager()->getSceneNodeAndCollisionPointFromRay(ray, outHit, tri);
}

ISceneNode* RenderManager::getNodeFromRaycast(vector3df start, vector3df end, vector3df& outHit, s32 idBitMask)
{
    line3df ray(start, end);
    triangle3df tri;
    return m_sceneManager->getSceneCollisionManager()->getSceneNodeAndCollisionPointFromRay(ray, outHit, tri, idBitMask);
}

// ---------------------------------------------------------------------------
// Triangle -> mesh buffer resolution (surface material lookup)
//
// Callers hand us a world-space triangle straight out of ISceneCollisionManager
// and want to know which texture is on it. Irrlicht's triangle selectors flatten
// every mesh buffer into one array and keep no provenance, so the owning buffer
// has to be recovered by matching geometry.
//
// The match is done in WORLD space, forward-transforming candidate vertices —
// never by inverse-transforming the query. That is not a style choice: the
// selector builds its triangles from raw mesh-buffer positions and applies
// node->getAbsoluteTransformation() to them (CTriangleSelector::getTriangles), or
// copies them verbatim when that matrix is identity (COctreeTriangleSelector,
// which is the brush-chunk case since chunk nodes sit at the origin). Repeating
// the same forward transform reproduces the same floats. The inverse round trip
// the old implementation did is the only source of error in the whole path.
//
// Because the floats round-trip exactly, a hash of the triangle's nine raw float
// bit patterns is a valid exact key. Nodes queried often enough get a sorted
// hash -> buffer table built once and binary-searched thereafter. Every index hit
// is verified against the real mesh triangle and falls back to the linear matcher
// on a miss, so a hash collision or a stray ULP costs speed, never correctness —
// watch the `surfacelookup_stats` console command if lookups get slow.
//
// Note the old implementation also matched *incorrectly*: it set three independent
// "this position appears somewhere in this buffer" flags, so on a chunk where
// several material buffers share seam vertices it returned whichever buffer
// happened to contain all three positions, not the one owning the triangle.
// ---------------------------------------------------------------------------
namespace {

// Triangle count below which an index is not worth its memory — the linear
// matcher already resolves these in a few hundred comparisons.
constexpr u32 kIndexMinTriangles = 512;

// Queries against one node before its index is built.
constexpr u32 kIndexEscalateQueries = 24;

// Ceiling on total indexed triangles (~16 bytes each). Least-recently-queried
// indexes are dropped to make room.
constexpr size_t kIndexTriangleBudget = 400000;

// Cache entries are small without an index, but a scene churning through nodes
// shouldn't grow the map without bound.
constexpr size_t kMaxCacheEntries = 4096;

// Tolerance for the linear matcher. Positions should agree bit-exactly; this only
// absorbs a stray ULP and is orders of magnitude below any real triangle, so it
// cannot produce a false match.
constexpr f32 kTriMatchEpsilon = 0.001f;

// 16 bytes with padding. The triangle index is carried so a hit can be verified
// with a single triangle fetch — verifying by rescanning the buffer would put the
// O(n) walk right back on the hot path.
struct TriHashEntry
{
    u64 key;
    u32 buffer;
    u32 triangle;
};

struct NodeTriCache
{
    // Validation stamp, re-checked on every lookup. setMesh() always allocates the
    // new mesh before dropping the old one, so a stale IMesh* can never alias a
    // live one. The transform is part of the stamp because the index is built in
    // world space — a node that moves invalidates it.
    IMesh*  mesh            = nullptr;
    u32     bufferCount     = 0;
    u32     totalIndexCount = 0;
    matrix4 absTransform;

    std::vector<aabbox3df>    bufferBounds;   // world space, epsilon-expanded
    std::vector<TriHashEntry> index;          // sorted by key; empty until escalated

    // Temporal memo. Standing on one triangle for many frames is the common case,
    // so the exact last triangle is tried first; failing that, the buffer it lived
    // in, since consecutive hits on a node almost always share a material.
    u32  lastBuffer   = 0xFFFFFFFFu;
    u32  lastTriangle = 0;

    u32  queryCount  = 0;
    u32  rebuilds    = 0;
    u64  lastTick    = 0;
    bool indexDenied = false;         // too small, or didn't fit the budget
};

std::unordered_map<const ISceneNode*, NodeTriCache>     g_triCache;
std::unordered_map<const ITexture*, E_MANAGED_MATERIAL> g_triMaterialCache;

size_t g_indexedTriangles = 0;
u64    g_triQueryTick     = 0;

struct TriLookupStats
{
    u64 calls        = 0;
    u64 earlyOut     = 0;   // node can never resolve (skinned / not a mesh node)
    u64 memoHits     = 0;
    u64 indexHits    = 0;
    u64 indexMisses  = 0;   // index existed but didn't answer — fell back
    u64 linearScans  = 0;
    u64 indexBuilds  = 0;
    u64 failed       = 0;   // triangle belongs to no buffer
};
TriLookupStats g_triStats;

// Order-sensitive FNV-1a over raw float bits. -0.0f is folded onto 0.0f so the two
// spellings of zero hash alike.
inline u64 hashFloatBits(u64 h, f32 f)
{
    u32 bits;
    memcpy(&bits, &f, sizeof(bits));
    if (bits == 0x80000000u)
        bits = 0u;

    h ^= bits;
    h *= 0x100000001b3ull;
    return h;
}

inline u64 hashTriangle(const triangle3df& t)
{
    u64 h = 0xcbf29ce484222325ull;
    h = hashFloatBits(h, t.pointA.X); h = hashFloatBits(h, t.pointA.Y); h = hashFloatBits(h, t.pointA.Z);
    h = hashFloatBits(h, t.pointB.X); h = hashFloatBits(h, t.pointB.Y); h = hashFloatBits(h, t.pointB.Z);
    h = hashFloatBits(h, t.pointC.X); h = hashFloatBits(h, t.pointC.Y); h = hashFloatBits(h, t.pointC.Z);
    return h;
}

// Fetches triangle `triIdx` of a mesh buffer, transformed exactly the way the
// triangle selector transforms it.
inline bool meshBufferTriangle(const IMeshBuffer* buf, u32 triIdx, const matrix4& m, triangle3df& out)
{
    const u32 base = triIdx * 3;
    if (base + 2 >= buf->getIndexCount())
        return false;

    const void* raw   = static_cast<const void*>(buf->getIndices());
    const bool  is32  = (buf->getIndexType() == EIT_32BIT);

    const u32 i0 = is32 ? static_cast<const u32*>(raw)[base + 0] : static_cast<const u16*>(raw)[base + 0];
    const u32 i1 = is32 ? static_cast<const u32*>(raw)[base + 1] : static_cast<const u16*>(raw)[base + 1];
    const u32 i2 = is32 ? static_cast<const u32*>(raw)[base + 2] : static_cast<const u16*>(raw)[base + 2];

    const u32 vcount = buf->getVertexCount();
    if (i0 >= vcount || i1 >= vcount || i2 >= vcount)
        return false;

    m.transformVect(out.pointA, buf->getPosition(i0));
    m.transformVect(out.pointB, buf->getPosition(i1));
    m.transformVect(out.pointC, buf->getPosition(i2));
    return true;
}

inline bool trianglesMatch(const triangle3df& a, const triangle3df& b)
{
    // Vertex order is preserved end to end: the selector stores
    // triangle3df(v[i0], v[i1], v[i2]) and only ever transforms the points in
    // place, so A/B/C map one to one and no rotation test is needed.
    return a.pointA.equals(b.pointA, kTriMatchEpsilon)
        && a.pointB.equals(b.pointB, kTriMatchEpsilon)
        && a.pointC.equals(b.pointC, kTriMatchEpsilon);
}

// Walks one buffer's index list looking for `tri`, reporting which triangle matched.
bool scanBuffer(IMeshBuffer* buf, const matrix4& m, const triangle3df& tri, u32& outTriangle)
{
    const u32 triCount = buf->getIndexCount() / 3;
    triangle3df candidate;

    for (u32 t = 0; t < triCount; ++t)
    {
        if (!meshBufferTriangle(buf, t, m, candidate))
            continue;

        // pointA alone rejects almost everything, and equals() is cheap.
        if (!candidate.pointA.equals(tri.pointA, kTriMatchEpsilon))
            continue;

        if (trianglesMatch(candidate, tri))
        {
            outTriangle = t;
            return true;
        }
    }
    return false;
}

// Linear fallback: every buffer whose world bounds contain the hit centroid.
// `bounds` may be null for deformable meshes, which are never cached.
bool linearMatch(IMesh* mesh, const matrix4& m, const triangle3df& tri, const vector3df& centroid,
                 const std::vector<aabbox3df>* bounds, u32& outBuffer, u32& outTriangle)
{
    ++g_triStats.linearScans;

    const u32 bufferCount = mesh->getMeshBufferCount();

    for (u32 b = 0; b < bufferCount; ++b)
    {
        if (bounds && b < bounds->size() && !(*bounds)[b].isPointInside(centroid))
            continue;

        if (scanBuffer(mesh->getMeshBuffer(b), m, tri, outTriangle))
        {
            outBuffer = b;
            return true;
        }
    }

    return false;
}

// Drops the least-recently-queried index until `needed` more triangles fit.
// Returns false when even that isn't enough.
bool makeIndexRoom(size_t needed, const ISceneNode* keep)
{
    if (needed > kIndexTriangleBudget)
        return false;

    while (g_indexedTriangles + needed > kIndexTriangleBudget)
    {
        NodeTriCache* victim = nullptr;
        u64 oldest = ~0ull;

        for (auto& pair : g_triCache)
        {
            if (pair.first == keep || pair.second.index.empty())
                continue;
            if (pair.second.lastTick < oldest)
            {
                oldest = pair.second.lastTick;
                victim = &pair.second;
            }
        }

        if (!victim)
            return false;

        g_indexedTriangles -= victim->index.size();
        victim->index.clear();
        victim->index.shrink_to_fit();
        victim->indexDenied = true;
    }

    return true;
}

void buildTriangleIndex(const ISceneNode* node, NodeTriCache& cache, IMesh* mesh, const matrix4& m)
{
    size_t total = 0;
    for (u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
        total += mesh->getMeshBuffer(b)->getIndexCount() / 3;

    if (total < kIndexMinTriangles || !makeIndexRoom(total, node))
    {
        cache.indexDenied = true;
        return;
    }

    cache.index.clear();
    cache.index.reserve(total);

    triangle3df tri;
    for (u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
    {
        IMeshBuffer* buf = mesh->getMeshBuffer(b);
        const u32 triCount = buf->getIndexCount() / 3;

        for (u32 t = 0; t < triCount; ++t)
            if (meshBufferTriangle(buf, t, m, tri))
                cache.index.push_back({ hashTriangle(tri), b, t });
    }

    std::sort(cache.index.begin(), cache.index.end(),
        [](const TriHashEntry& a, const TriHashEntry& b) { return a.key < b.key; });

    g_indexedTriangles += cache.index.size();
    ++g_triStats.indexBuilds;
}

// Returns the cache entry for `node`, rebuilding it when the stamp no longer
// matches the live mesh.
NodeTriCache& acquireCache(const ISceneNode* node, IMesh* mesh, const matrix4& m)
{
    if (g_triCache.size() >= kMaxCacheEntries && g_triCache.find(node) == g_triCache.end())
    {
        g_triCache.clear();
        g_indexedTriangles = 0;
    }

    NodeTriCache& cache = g_triCache[node];

    u32 bufferCount = mesh->getMeshBufferCount();
    u32 totalIndexCount = 0;
    for (u32 b = 0; b < bufferCount; ++b)
        totalIndexCount += mesh->getMeshBuffer(b)->getIndexCount();

    const bool sameMesh = (cache.mesh == mesh)
                       && (cache.bufferCount == bufferCount)
                       && (cache.totalIndexCount == totalIndexCount);
    const bool sameXform = sameMesh
                        && memcmp(cache.absTransform.pointer(), m.pointer(), sizeof(f32) * 16) == 0;

    if (!sameMesh || !sameXform)
    {
        if (!cache.index.empty())
        {
            g_indexedTriangles -= cache.index.size();
            cache.index.clear();
            cache.index.shrink_to_fit();
        }

        cache.mesh            = mesh;
        cache.bufferCount     = bufferCount;
        cache.totalIndexCount = totalIndexCount;
        cache.absTransform    = m;
        cache.lastBuffer      = 0xFFFFFFFFu;
        cache.queryCount      = 0;
        cache.indexDenied     = false;
        ++cache.rebuilds;

        // A node that keeps moving (a mover brush, an elevator) would otherwise
        // rebuild its world-space index every frame. Give up on indexing it and
        // let the linear matcher, which stays correct, handle it.
        if (cache.rebuilds > 8)
            cache.indexDenied = true;

        cache.bufferBounds.resize(bufferCount);
        for (u32 b = 0; b < bufferCount; ++b)
        {
            aabbox3df box = mesh->getMeshBuffer(b)->getBoundingBox();

            if (box.isEmpty())
            {
                // recalculateBoundingBox() was never called on this buffer. Rejecting
                // against a default (0,0,0) box would silently make every lookup on it
                // fail, so opt this buffer out of the prefilter instead — the index
                // walk that follows is still exact, just not skipped.
                const f32 huge = 1.0e18f;
                box.MinEdge = vector3df(-huge, -huge, -huge);
                box.MaxEdge = vector3df( huge,  huge,  huge);
            }
            else
            {
                m.transformBoxEx(box);
                box.MinEdge -= vector3df(kTriMatchEpsilon, kTriMatchEpsilon, kTriMatchEpsilon);
                box.MaxEdge += vector3df(kTriMatchEpsilon, kTriMatchEpsilon, kTriMatchEpsilon);
            }

            cache.bufferBounds[b] = box;
        }
    }

    cache.lastTick = ++g_triQueryTick;
    return cache;
}

// Resolves the mesh buffer owning `tri`. False when the node cannot resolve
// triangles at all, or the triangle does not belong to it.
bool resolveTriangleBuffer(ISceneNode* node, const triangle3df& tri, IMesh*& outMesh, u32& outBuffer)
{
    ++g_triStats.calls;

    if (!node)
        return false;

    // Every mesh node in this engine is an IAnimatedMeshSceneNode — RenderSystem,
    // BrushCompiler and PropManager all use addAnimatedMeshSceneNode.
    IAnimatedMeshSceneNode* animNode = dynamic_cast<IAnimatedMeshSceneNode*>(node);
    if (!animNode)
    {
        ++g_triStats.earlyOut;
        return false;
    }

    IAnimatedMesh* animMesh = animNode->getMesh();
    if (!animMesh)
    {
        ++g_triStats.earlyOut;
        return false;
    }

    // Skinned meshes are given a bounding-box triangle selector (RenderSystem),
    // so a raycast against them returns one of 12 synthetic box faces that can
    // never match a mesh triangle — scanning one is guaranteed waste. Bailing here
    // also avoids getMesh(0), which forces a CSkinnedMesh to frame 0 as a side
    // effect just by being called.
    if (animMesh->getMeshType() == EAMT_SKINNED)
    {
        ++g_triStats.earlyOut;
        return false;
    }

    // Frame-animated (non-skinned) meshes are matched against the frame the
    // selector last rebuilt from, and are never cached.
    //
    // A SKINNED mesh is fetched at frame -1 so this lookup never re-poses it.
    // getMesh(frame) runs animateMesh + skinMesh as a side effect, and this
    // function is called from gameplay raycasts — a weapon trace would have
    // re-posed the character mid-frame and left the renderer drawing that pose.
    // Skinned meshes do not resolve a material here in any case.
    const bool deformable = (animMesh->getFrameCount() > 1);
    const bool skinned    = (animMesh->getMeshType() == EAMT_SKINNED);
    IMesh* mesh = animMesh->getMesh(
        skinned ? -1 : (deformable ? static_cast<s32>(animNode->getFrameNr()) : 0));
    if (!mesh || mesh->getMeshBufferCount() == 0)
    {
        ++g_triStats.earlyOut;
        return false;
    }

    outMesh = mesh;

    const matrix4&  m        = node->getAbsoluteTransformation();
    const vector3df centroid = (tri.pointA + tri.pointB + tri.pointC) / 3.0f;

    u32 matchedTriangle = 0;

    if (deformable)
    {
        if (linearMatch(mesh, m, tri, centroid, nullptr, outBuffer, matchedTriangle))
            return true;

        ++g_triStats.failed;
        return false;
    }

    NodeTriCache& cache = acquireCache(node, mesh, m);
    ++cache.queryCount;

    // 1. Temporal memo. The exact triangle first — the player stands on one
    //    triangle for many consecutive frames, which makes this O(1) — then the
    //    buffer it lived in, since a floor is one texture is one buffer.
    if (cache.lastBuffer < cache.bufferCount)
    {
        IMeshBuffer* lastBuf = mesh->getMeshBuffer(cache.lastBuffer);

        triangle3df candidate;
        if (meshBufferTriangle(lastBuf, cache.lastTriangle, m, candidate)
            && trianglesMatch(candidate, tri))
        {
            ++g_triStats.memoHits;
            outBuffer = cache.lastBuffer;
            return true;
        }

        if (cache.bufferBounds[cache.lastBuffer].isPointInside(centroid)
            && scanBuffer(lastBuf, m, tri, cache.lastTriangle))
        {
            ++g_triStats.memoHits;
            outBuffer = cache.lastBuffer;
            return true;
        }
    }

    // 2. Exact hash index, once this node has proven itself worth indexing.
    if (cache.index.empty() && !cache.indexDenied && cache.queryCount >= kIndexEscalateQueries)
        buildTriangleIndex(node, cache, mesh, m);

    if (!cache.index.empty())
    {
        const u64 key = hashTriangle(tri);

        auto it = std::lower_bound(cache.index.begin(), cache.index.end(), key,
            [](const TriHashEntry& e, u64 k) { return e.key < k; });

        // Verify against the real mesh — a hash collision must not answer. One
        // triangle fetch per candidate, and the run is almost always length 1.
        triangle3df candidate;
        for (; it != cache.index.end() && it->key == key; ++it)
        {
            if (meshBufferTriangle(mesh->getMeshBuffer(it->buffer), it->triangle, m, candidate)
                && trianglesMatch(candidate, tri))
            {
                ++g_triStats.indexHits;
                cache.lastBuffer   = it->buffer;
                cache.lastTriangle = it->triangle;
                outBuffer = it->buffer;
                return true;
            }
        }

        ++g_triStats.indexMisses;
    }

    // 3. Linear fallback — always correct, just slower. lastBuffer was already
    //    tried by the memo above, so there is nothing to prefer here.
    if (linearMatch(mesh, m, tri, centroid, &cache.bufferBounds, outBuffer, matchedTriangle))
    {
        cache.lastBuffer   = outBuffer;
        cache.lastTriangle = matchedTriangle;
        return true;
    }

    ++g_triStats.failed;
    return false;
}

// Diffuse texture for a buffer, falling back to the node's own material slot the
// way the original implementation did (meshes whose buffers carry no texture).
ITexture* bufferDiffuseTexture(ISceneNode* node, IMesh* mesh, u32 buffer)
{
    ITexture* tex = mesh->getMeshBuffer(buffer)->getMaterial().getTexture(0);

    if (!tex && buffer < node->getMaterialCount())
        tex = node->getMaterial(buffer).getTexture(0);

    return tex;
}

} // namespace

bool RenderManager::getNodeTriangleTextureName(ISceneNode* node, const triangle3df& tri, std::string& texname)
{
    IMesh* mesh   = nullptr;
    u32    buffer = 0;

    if (!resolveTriangleBuffer(node, tri, mesh, buffer))
        return false;

    ITexture* tex = bufferDiffuseTexture(node, mesh, buffer);
    if (!tex)
        return false;

    texname = std::string(tex->getName().getPath().c_str());
    return true;
}

// Allocation-free sibling of getNodeTriangleTextureName for callers that only
// want the managed material (footsteps, impact effects). Skips the std::string
// entirely and memoises ITexture* -> material, which also sidesteps the fact that
// a texture slot can be swapped underneath a node without the mesh changing.
bool RenderManager::getNodeTriangleMaterial(ISceneNode* node, const triangle3df& tri, E_MANAGED_MATERIAL& outMaterial)
{
    outMaterial = MAT_INVALID;

    IMesh* mesh   = nullptr;
    u32    buffer = 0;

    if (!resolveTriangleBuffer(node, tri, mesh, buffer))
        return false;

    ITexture* tex = bufferDiffuseTexture(node, mesh, buffer);
    if (!tex)
        return false;

    auto it = g_triMaterialCache.find(tex);
    if (it != g_triMaterialCache.end())
    {
        outMaterial = it->second;
        return true;
    }

    // The material table is keyed by bare filename, not path.
    const E_MANAGED_MATERIAL mat = Engine::Get()->getMaterialBuilder().getMaterialFromTexture(
        Utility::FilenameFromPath(std::string(tex->getName().getPath().c_str())));

    g_triMaterialCache[tex] = mat;
    outMaterial = mat;
    return true;
}

// Scene-teardown safety net, same contract as clearEffectNodeRegistrations().
// The cache validates itself against the live mesh on every lookup, but
// BrushManager::compileAll() destroys every chunk node and rebuilds it from
// identical brush data inside one call, so a recycled node address paired with a
// recycled mesh address is not impossible. Dropping everything closes that window.
void RenderManager::clearTriangleTextureCache()
{
    g_triCache.clear();
    g_triMaterialCache.clear();
    g_indexedTriangles = 0;
}

void RenderManager::forgetNodeTriangleCache(const ISceneNode* node)
{
    auto it = g_triCache.find(node);
    if (it == g_triCache.end())
        return;

    g_indexedTriangles -= it->second.index.size();
    g_triCache.erase(it);
}

std::string RenderManager::getTriangleLookupStats()
{
    const TriLookupStats& s = g_triStats;

    // A high miss/fallback count on an indexed node means the world-space floats
    // stopped round-tripping exactly — worth investigating rather than ignoring.
    return "surface lookups: " + std::to_string(s.calls)
         + "  early-out: "     + std::to_string(s.earlyOut)
         + "  memo: "          + std::to_string(s.memoHits)
         + "  index: "         + std::to_string(s.indexHits)
         + "  index-miss: "    + std::to_string(s.indexMisses)
         + "  linear: "        + std::to_string(s.linearScans)
         + "  unresolved: "    + std::to_string(s.failed)
         + "\ncached nodes: "  + std::to_string(g_triCache.size())
         + "  indexes built: " + std::to_string(s.indexBuilds)
         + "  indexed tris: "  + std::to_string(g_indexedTriangles)
         + " / "               + std::to_string(kIndexTriangleBudget);
}

void RenderManager::resetTriangleLookupStats()
{
    g_triStats = TriLookupStats();
}

std::string RenderManager::getMeshMaterialFromRay(vector3df start, vector3df end)
{
    line3df ray;
    ray.start = start;
    ray.end = end;

    vector3df point;
    triangle3df tri;

    ISceneNode* selectedNode = 0;
    selectedNode = m_sceneManager->getSceneCollisionManager()->getSceneNodeAndCollisionPointFromRay(ray, point, tri);

    if (!selectedNode) {
        return std::string();
    }

    std::string texname;
    if (getNodeTriangleTextureName(selectedNode, tri, texname)) {

#ifdef DEBUG_TEXTURE_PICKING_STATS
        auto windowWidth = 320, windowHeight = 300;
        ImGui::SetNextWindowSize(ImVec2(windowWidth, windowHeight));
        ImGui::SetNextWindowPos(ImVec2(0, 175));
        if (ImGui::Begin("Texture Picking Debug", reinterpret_cast<bool*>(1),
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize)) {

            ImGui::Text("Texture  - %s", util::filenameFromPath(texname).c_str());
            ImGui::Text("Material - %s",
                _engine->material()->getMaterialName(
                    _engine->material()->getMaterialFromTexture(
                        util::filenameFromPath(texname).c_str())).c_str());
            ImGui::Text("SX - %f", ray.start.X);
            ImGui::Text("SY - %f", ray.start.Y);
            ImGui::Text("SZ - %f", ray.start.Z);
            ImGui::Text("EX - %f", ray.end.X);
            ImGui::Text("EY - %f", ray.end.Y);
            ImGui::Text("EZ - %f", ray.end.Z);

            ImGui::End();
        }
#endif
        return Utility::FilenameFromPath(texname);
    }

    return std::string();
}

std::string RenderManager::getMeshMaterialFromCameraRay(ICameraSceneNode *camera)
{
    ICameraSceneNode* cam = camera ? camera : m_sceneManager->getActiveCamera();

    camera->updateAbsolutePosition();

    line3df ray;
    ray.start = cam->getAbsolutePosition();
    ray.end = ray.start + (cam->getTarget() - ray.start).normalize() * 1000.0f;

    vector3df point;
    triangle3df tri;

    ISceneNode* selectedNode = 0;
    selectedNode = m_sceneManager->getSceneCollisionManager()->getSceneNodeAndCollisionPointFromRay(ray, point, tri);

    if (!selectedNode) {
        return std::string();
    }

    std::string texname;
    if (getNodeTriangleTextureName(selectedNode, tri, texname)) {

#ifdef DEBUG_TEXTURE_PICKING_STATS
        auto windowWidth = 320, windowHeight = 240;
        ImGui::SetNextWindowSize(ImVec2(windowWidth, windowHeight));
        ImGui::SetNextWindowPos(ImVec2(0, 100));
        if (ImGui::Begin("Texture Picking Debug", reinterpret_cast<bool*>(1),
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize)) {

            ImGui::Text("Texture - %s", util::filenameFromPath(texname).c_str());
            ImGui::Text("SX - %f", ray.start.X);
            ImGui::Text("SY - %f", ray.start.Y);
            ImGui::Text("SZ - %f", ray.start.Z);
            ImGui::Text("EX - %f", ray.end.X);
            ImGui::Text("EY - %f", ray.end.Y);
            ImGui::Text("EZ - %f", ray.end.Z);

            ImGui::End();
        }
#endif	
        return Utility::FilenameFromPath(texname);
    }

    return std::string();
}

void RenderManager::setPreviewScene(irr::scene::ISceneManager* sm, irr::video::ITexture* rtt)
{
    m_previewSM  = sm;
    m_previewRTT = rtt;
}

void RenderManager::setIconRigDistance(float d)
{
    s_iconRigDistance = (d > 0.0001f) ? d : 1.0f;
}

void RenderManager::setIconScene(irr::scene::ISceneManager* sm,
                                 irr::video::ITexture* rttBlack,
                                 irr::video::ITexture* rttWhite)
{
    m_iconSM       = sm;
    m_iconRTTBlack = rttBlack;
    m_iconRTTWhite = rttWhite;
}

void RenderManager::clearIconScene()
{
    m_iconSM       = nullptr;
    m_iconRTTBlack = nullptr;
    m_iconRTTWhite = nullptr;
}

void RenderManager::clearPreviewScene()
{
    m_previewSM  = nullptr;
    m_previewRTT = nullptr;
}

// Possible memory leak
IAnimatedMesh* RenderManager::loadMesh(const std::string& path, GltfBackend gltfBackend) const
{
    if (path.empty())
        return nullptr;

    const std::string ext = Utility::FileExtensionFromPath(path);

    // IrrAssimp has NO exception handling of its own, and Assimp throws
    // (DeadlyImportError, plus std::bad_alloc when the heap has been corrupted
    // by the unsolved OOB write) — an escaping throw unwinds straight out of
    // WinMain and kills the process with 0xE06D7363. GltfImport::getMesh
    // already guards its own backend; this is the matching net for Assimp, put
    // here because loadMesh is the one place every caller goes through.
    auto assimpMesh = [&]() -> IAnimatedMesh*
    {
        if (!m_assimpLoader)
            return nullptr;
        try
        {
            return m_assimpLoader->getMesh(path.c_str());
        }
        catch (const std::exception& e)
        {
            spdlog::error("RenderManager::loadMesh: Assimp threw loading \"{}\": {}", path, e.what());
            return nullptr;
        }
        catch (...)
        {
            spdlog::error("RenderManager::loadMesh: Assimp threw a non-std exception loading \"{}\"", path);
            return nullptr;
        }
    };

    if (ext == "fbx")
        return assimpMesh();

    if (ext == "glb" || ext == "gltf")
    {
        // Caller opted out of fastgltf (crash-prone on some assets)
        if (gltfBackend == GltfBackend::Assimp)
            return assimpMesh();

        // fastgltf backend; fall back to Assimp if it can't load the file
        IAnimatedMesh* mesh = m_gltfLoader ? m_gltfLoader->getMesh(path.c_str()) : nullptr;
        if (!mesh)
        {
            // Scale is matched by kGltfFallbackScale in IrrAssimpImport, so the
            // fallback is visually silent — log it, or a corrupted-parse reject
            // looks like nothing happened at all.
            spdlog::warn("RenderManager::loadMesh: fastgltf rejected \"{}\" ({}); "
                         "falling back to Assimp",
                         path, m_gltfLoader ? m_gltfLoader->getError() : "no glTF loader");
            mesh = assimpMesh();
        }
        return mesh;
    }

    return m_sceneManager->getMesh(path.c_str());
}

void RenderManager::setNodeMesh(IAnimatedMesh* trimesh, IAnimatedMeshSceneNode* node, std::string file)
{
    auto meshptr = m_sceneManager->getMesh(file.c_str()); // <<< here


    if (!node && meshptr) {
        trimesh = meshptr;
        node = m_sceneManager->addAnimatedMeshSceneNode(trimesh, nullptr, 0xFFFF);
        return;
    }

    if (meshptr) {
        trimesh = meshptr; // <<< and here
        node->setMesh(meshptr);
        return;
    }

    spdlog::error("Failed to load mesh \'" + file + "\' in RenderManager::loadMesh");
}

bool RenderManager::isWorldGeometryNode(irr::scene::ISceneNode* node)
{
    if (!node)
        return false;
    if (BrushManager::Get() && BrushManager::Get()->getChunkFromNode(node))
        return true;
    if (PropManager::Get() && PropManager::Get()->getPropFromNode(node))
        return true;
    return false;
}

RaycastResultData RenderManager::raycastWorldPosition(vector3df start, vector3df end, bool excludeDebugNodes)
{
    line3df ray;
    ray.start = start;
    ray.end = end;

    vector3df point;
    triangle3df tri;

    RaycastResultData data;

    // Pass root scene node to ensure all triangle selectors are checked
    // idBitMask = 0 means check all nodes regardless of ID
    auto node = m_sceneManager->getSceneCollisionManager()->getSceneNodeAndCollisionPointFromRay(
        ray, point, tri, 
        0,                              // idBitMask - check all IDs
        m_sceneManager->getRootSceneNode(),  // Check from root (was nullptr)
        excludeDebugNodes
    );
    if (node) {

        data.hit = true;
        data.ray = ray;
        data.point = point;
        data.tri = tri;
        data.node = node;
        
        // Calculate surface normal from triangle
        vector3df edge1 = tri.pointB - tri.pointA;
        vector3df edge2 = tri.pointC - tri.pointA;
        data.normal = edge1.crossProduct(edge2);
        data.normal.normalize();
        
        // Ensure normal points toward ray origin (away from surface)
        vector3df rayDir = point - start;
        bool insideHit = (data.normal.dotProduct(rayDir) > 0);
        if (insideHit)
            data.normal = -data.normal;

        // Ray started inside the player hitbox (weapon fired outward, spawned projectile,
        // shell casing). Skip the hitbox and recast from just past the hit face so the
        // real target is found instead. Outside hits on the player are unaffected.
        if (insideHit && data.node)
        {
            auto& hitEnt = WorldManager::Get()->managerSystem()->getEntityByID(data.node->getID());
            if (hitEnt.isValid() &&
                hitEnt.hasComponent<DescriptorComponent>() &&
                hitEnt.getComponent<DescriptorComponent>().type == ET_PLAYER)
            {
                vector3df dir = (end - start).normalize();
                return raycastWorldPosition(point + dir * 0.01f, end, excludeDebugNodes);
            }
        }

        return data;
    }

    // DEPRECATED
    //log::write("Raycast operation failed in RenderManager::raycastWorldPosition - No valid node detected", LOG_WARNING);
    return RaycastResultData();
}

vector3df RenderManager::getBoneLocalPosition(IAnimatedMeshSceneNode *mesh, int bone)
{
    return mesh->getJointNode(bone)->getPosition();
}
vector3df RenderManager::getBoneWorldPosition(IAnimatedMeshSceneNode *mesh, int bone)
{
    return mesh->getJointNode(bone)->getAbsolutePosition();
}
vector3df RenderManager::getBoneLocalPosition(IAnimatedMeshSceneNode *mesh, std::string bone)
{
    return mesh->getJointNode(bone.c_str())->getPosition();
}
vector3df RenderManager::getBoneWorldPosition(IAnimatedMeshSceneNode *mesh, std::string bone)
{
    return mesh->getJointNode(bone.c_str())->getAbsolutePosition();
}

void RenderManager::renderText2D(
    irr::core::stringw text,
    TEXT_DEFAULT_FONT font,
    irr::core::rect<irr::s32> position,
    irr::video::SColor color,
    bool hcenter,
    bool vcenter) 
{
    switch (font) {
    case TEXT_DEFAULT_FONT::SMALL:
        m_textRenderableList[1 - m_renderBufferIndex].emplace_back(Text2D(g_DefaultTextRenderableFontSm, text, position, color, hcenter, vcenter));
        break;
    default:
        m_textRenderableList[1 - m_renderBufferIndex].emplace_back(Text2D(g_DefaultTextRenderableFontSm, text, position, color, hcenter, vcenter));
        break;
    }
}

void RenderManager::renderText2D(
	irr::core::stringw text,
	TEXT_DEFAULT_FONT font,
	irr::core::vector2di position,
	irr::video::SColor color,
	bool hcenter,
	bool vcenter)
{
	switch (font) {
	case TEXT_DEFAULT_FONT::SMALL:
		m_textRenderableList[1 - m_renderBufferIndex].emplace_back(Text2D(g_DefaultTextRenderableFontSm, text, irr::core::rect<irr::s32>(position.X, position.Y, 0, 0), color, hcenter, vcenter));
		break;
	default:
		m_textRenderableList[1 - m_renderBufferIndex].emplace_back(Text2D(g_DefaultTextRenderableFontSm, text, irr::core::rect<irr::s32>(position.X, position.Y, 0, 0), color, hcenter, vcenter));
		break;
	}
}


irr::core::vector3df RenderManager::GetInVector(irr::scene::ISceneNode* node)
{
    if (node)
    {
        irr::core::matrix4 mat = node->getRelativeTransformation();
        irr::core::vector3df in(mat[8], mat[9], mat[10]);
        in.normalize();
        return in;
    }

    return irr::core::vector3df(0, 0, 0);
}
irr::core::vector3df RenderManager::GetLeftVector(irr::scene::ISceneNode* node)
{
    if (node)
    {
        irr::core::matrix4 mat = node->getRelativeTransformation();
        irr::core::vector3df left(mat[0], mat[1], mat[2]);
        left.normalize();
        return left;
    }

    return irr::core::vector3df(0, 0, 0);
}
irr::core::vector3df RenderManager::GetUpVector(irr::scene::ISceneNode* node)
{
    if (node)
    {
        irr::core::matrix4 mat = node->getRelativeTransformation();
        irr::core::vector3df up(mat[4], mat[5], mat[6]);
        up.normalize();
        return up;
    }

    return irr::core::vector3df(0, 0, 0);
}

void RenderManager::saveConfiguration(RenderConfiguration& configuration)
{
	std::ofstream ofs_render("config/render.xml");
	cereal::XMLOutputArchive render_config(ofs_render);

	m_configuration = configuration;
	render_config(configuration);
	render_config(cereal::make_nvp("textureQuality", configuration.textureQuality));
	render_config(cereal::make_nvp("propCullDistance", configuration.propCullDistance));
}

void RenderManager::getResolutionFromMode(int aspect, int mode, int& width, int& height)
{
	switch (aspect)
	{
	case 0:
	{
		switch (mode)
		{
		case 0:
		{
			width = 640;
			height = 480;

			break;
		}
		case 1:
		{
			width = 800;
			height = 600;

			break;
		}
		case 2:
		{
			width = 1024;
			height = 768;

			break;
		}
		case 3:
		{
			width = 1280;
			height = 960;

			break;
		}
		case 4:
		{
			width = 1600;
			height = 1200;

			break;
		}
		case 5:
		{
			width = 2048;
			height = 1536;

			break;
		}
		default: break;
		}

		break;
	}
	case 1:
	{
		switch (mode)
		{
		case 0:
		{
			width = 1280;
			height = 1024;

			break;
		}
		case 1:
		{
			width = 2560;
			height = 2048;

			break;
		}
		default: break;
		}

		break;
	}
	case 2:
	{
		switch (mode)
		{
		case 0:
		{
			width = 1280;
			height = 720;

			break;
		}
		case 1:
		{
			width = 1366;
			height = 768;

			break;
		}
		case 2:
		{
			width = 1600;
			height = 900;

			break;
		}
		case 3:
		{
			width = 1920;
			height = 1080;

			break;
		}
		case 4:
		{
			width = 2550;
			height = 1440;

			break;
		}
		case 5:
		{
			width = 3840;
			height = 2160;

			break;
		}
		default: break;
		}

		break;
	}
	case 3:
	{
		switch (mode)
		{
		case 0:
		{
			width = 1280;
			height = 800;

			break;
		}
		case 1:
		{
			width = 1440;
			height = 900;

			break;
		}
		case 2:
		{
			width = 1680;
			height = 1050;

			break;
		}
		case 3:
		{
			width = 1920;
			height = 1200;

			break;
		}
		case 4:
		{
			width = 2560;
			height = 1600;

			break;
		}
		case 5:
		{
			width = 3840;
			height = 2400;

			break;
		}
		default: break;
		}

		break;
	}
	default: break;
	}
}

// F9 Bounding Boxes, F10 Debug Sprites, F11 Entity Information
void RenderManager::updateDebugRender()
{
	// Draw bounding boxes
	static bool f9 = false, render_bound = false;
	if (InputManager::Get()->getKeyPressOnce(KEYBOARD_KEY::KEY_F9, &f9))
	{
		render_bound = !render_bound;
	}
	if (render_bound)
	{
		auto& sceneNodes = RenderManager::Get()->sceneManager()->getRootSceneNode()->getChildren();
		for (auto node : sceneNodes)
		{
			// Check AABB intersection
			auto nodeBox = node->getTransformedBoundingBox();

			// DEBUG: Draw candidate collision box  min (yellow) and max (magenta)
			// Write directly to the read buffer — updateDebugRender() runs inside draw(),
			// so renderLine3D() (which writes to the write buffer) would never be seen.
			auto& lines = m_lineRenderableList[m_renderBufferIndex];
			lines.emplace_back(Line3D(irr::core::line3df(nodeBox.MinEdge, irr::core::vector3df(nodeBox.MaxEdge.X, nodeBox.MinEdge.Y, nodeBox.MinEdge.Z)), irr::video::SColor(255, 255, 255, 0)));
			lines.emplace_back(Line3D(irr::core::line3df(nodeBox.MinEdge, irr::core::vector3df(nodeBox.MinEdge.X, nodeBox.MaxEdge.Y, nodeBox.MinEdge.Z)), irr::video::SColor(255, 255, 255, 0)));
			lines.emplace_back(Line3D(irr::core::line3df(nodeBox.MinEdge, irr::core::vector3df(nodeBox.MinEdge.X, nodeBox.MinEdge.Y, nodeBox.MaxEdge.Z)), irr::video::SColor(255, 255, 255, 0)));
			lines.emplace_back(Line3D(irr::core::line3df(nodeBox.MaxEdge, irr::core::vector3df(nodeBox.MinEdge.X, nodeBox.MaxEdge.Y, nodeBox.MaxEdge.Z)), irr::video::SColor(255, 255, 0, 255)));
			lines.emplace_back(Line3D(irr::core::line3df(nodeBox.MaxEdge, irr::core::vector3df(nodeBox.MaxEdge.X, nodeBox.MinEdge.Y, nodeBox.MaxEdge.Z)), irr::video::SColor(255, 255, 0, 255)));
			lines.emplace_back(Line3D(irr::core::line3df(nodeBox.MaxEdge, irr::core::vector3df(nodeBox.MaxEdge.X, nodeBox.MaxEdge.Y, nodeBox.MinEdge.Z)), irr::video::SColor(255, 255, 0, 255)));
		}
	}

	// Toggle debug sprites
	static auto f10_pressed = false;
	if (InputManager::Get()->getKeyPressOnce(KEYBOARD_KEY::KEY_F10, &f10_pressed))
	{
		WorldManager::Get()->renderSystem()->setDebugSpriteVisible(
			!WorldManager::Get()->renderSystem()->isDebugSpriteVisible());
	}

	static bool f11 = false, add_text = false;
	static std::vector<irr::scene::ITextSceneNode*> text_nodes;
	static std::vector<entityid> text_node_ids;
	if (InputManager::Get()->getKeyPressOnce(KEYBOARD_KEY::KEY_F11, &f11))
	{
		add_text = !add_text;

		if (!add_text)
		{
			if (!text_nodes.empty())
			{
				for (auto* text : text_nodes)
				{
					text->remove();
				}

				text_nodes.clear();
				text_node_ids.clear();
			}
		}
	}

	if (add_text)
	{
		auto& sceneNodes = RenderManager::Get()->sceneManager()->getRootSceneNode()->getChildren();
		for (auto node : sceneNodes)
		{
			auto it = std::find(text_node_ids.begin(), text_node_ids.end(), node->getID());
			
			if (it != text_node_ids.end())
			{
				continue;
			}
			else
			{
				text_node_ids.emplace_back(node->getID());

				auto entity = WorldManager::Get()->managerSystem()->getEntityByID(node->getID());

				if (entity.isValid() && entity.hasComponent<DescriptorComponent>() && entity.hasComponent<TransformComponent>())
				{
					std::string name = entity.getComponent<DescriptorComponent>().name + " ID: " + std::to_string(entity.getComponent<DescriptorComponent>().id);
					std::wstring text(name.begin(), name.end());

					text_nodes.emplace_back(m_sceneManager->addTextSceneNode(m_gui->getBuiltInFont(),
						text.c_str(),
						video::SColor(255, 255, 255, 255), entity.getComponent<TransformComponent>().node));
				}
			}
		}
	}
}

// =============================================================================
// Gather the closest dynamic lights to an object for per-pixel lighting upload
// =============================================================================
std::vector<LightUploadData> RenderManager::gatherClosestLights(
    irr::video::IVideoDriver*   driver,
    irr::scene::ISceneManager*  sceneManager,
    const irr::core::vector3df& objectWorldPos,
    int maxLights)
{
    std::vector<LightUploadData> result;

    const irr::u32 count = driver->getDynamicLightCount();
    result.reserve(count);

    // Get the view matrix to transform light positions to view space.
    // The shader computes lighting in view space (using gl_ModelViewMatrix built-ins),
    // so light positions must be in the same space as the fragment's vViewPos.
    const irr::core::matrix4 viewMatrix = driver->getTransform(irr::video::ETS_VIEW);

    // Grab the camera frustum so we can prioritize in-frustum lights.
    // Out-of-frustum lights get a distSq penalty, keeping visible lights
    // sticky in the top-8 slot as the camera rotates (reduces pop-in).
    const irr::scene::SViewFrustum* frustum = nullptr;
    if (sceneManager)
    {
        if (auto* cam = sceneManager->getActiveCamera())
            frustum = cam->getViewFrustum();
    }

    // Penalty multiplier applied to the sort key of out-of-frustum lights.
    // 4.0 makes them sort as if they were 2x farther away; raise to strengthen
    // the preference for in-frustum lights, lower to relax it.
    static constexpr float OUT_OF_FRUSTUM_PENALTY = 4.0f;

    for (irr::u32 i = 0; i < count; ++i)
    {
        const irr::video::SLight& light = driver->getDynamicLight(i);

        LightUploadData d;

        // Raw squared distance used for sorting
        irr::core::vector3df diff = light.Position - objectWorldPos;
        float rawDistSq = diff.dotProduct(diff);

        // Frustum visibility check: test the light position against every
        // frustum half-space. A single ISREL3D_BACK result means it's outside.
        bool inFrustum = true;
        if (frustum)
        {
            for (int p = 0; p < irr::scene::SViewFrustum::VF_PLANE_COUNT; ++p)
            {
                if (frustum->planes[p].classifyPointRelation(light.Position)
                        == irr::core::ISREL3D_BACK)
                {
                    inFrustum = false;
                    break;
                }
            }
        }

        // Apply penalty so out-of-frustum lights sort lower-priority
        d.distSq = inFrustum ? rawDistSq : rawDistSq * OUT_OF_FRUSTUM_PENALTY;

        // Upload position in VIEW SPACE so the shader can subtract it from vViewPos directly
        irr::core::vector3df viewSpacePos = light.Position;
        viewMatrix.transformVect(viewSpacePos);
        d.pos = viewSpacePos;

        d.color  = light.DiffuseColor;
        d.radius = light.Radius > 0.0f ? light.Radius : 1000.0f;

        d.isSpot = (light.Type == irr::video::ELT_SPOT);
        if (d.isSpot)
        {
            // Transform the spot direction to view space (rotation only, no translation).
            irr::core::vector3df dir = light.Direction;
            viewMatrix.rotateVect(dir);
            d.direction = dir.normalize();
            // OuterCone and InnerCone are half-angles in degrees (matches GL_SPOT_CUTOFF).
            d.cosOuter = cosf(light.OuterCone * irr::core::DEGTORAD);
            d.cosInner = cosf(light.InnerCone * irr::core::DEGTORAD);
        }

        result.push_back(d);
    }

    // Sort ascending by penalized distSq — in-frustum lights naturally
    // bubble to the front for any given distance bracket.
    std::sort(result.begin(), result.end(),
        [](const LightUploadData& a, const LightUploadData& b) { return a.distSq < b.distSq; });

    // Cap to maxLights
    if (static_cast<int>(result.size()) > maxLights)
        result.resize(static_cast<size_t>(maxLights));

    return result;
}

// =============================================================================
// Transparent sort pass - collects transparent mesh buffers from the scene,
// sorts them back-to-front relative to the camera, and re-renders them with
// depth write disabled so they blend correctly over the opaque scene.
// =============================================================================
// Copies the opaque frame out of the scene RTT so water can sample what is
// behind it — Source's _rt_WaterRefraction. Sampling m_sceneRTT directly is not
// an option: it is the render target being drawn into, and reading a bound
// attachment is undefined.
//
// Called from drawTransparentPass() only when that pass has actually found
// water to draw, so the copy costs nothing on frames without visible water.
void RenderManager::captureRefraction()
{
    if (!m_refractRTT || !GLExt::ActiveTexture)
        return;

    const auto sz = m_refractRTT->getSize();

    // glCopyTexSubImage2D reads from the bound READ framebuffer, which is the
    // scene FBO — the transparent pass runs with m_sceneRTT bound. That makes
    // this a single GL call with no second FBO to create or restore.
    GLExt::ActiveTexture(GL_TEXTURE0 + 15);
    glBindTexture(GL_TEXTURE_2D, m_refractRTT->getNativeHandle());
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                        (GLsizei)sz.Width, (GLsizei)sz.Height);

    // The RTT has no mip chain, so the min filter has to be LINEAR — the
    // default MIPMAP_LINEAR on a mipless texture samples as incomplete and
    // returns black, which would read as water turning into a void.
    // CLAMP matters too: the refraction offset can push the lookup off-screen
    // and a REPEAT wrap would fetch the opposite edge of the frame.
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    // Unit 15 sits above Irrlicht's 8 material slots, so its state tracker never
    // rebinds it — leaving the copy bound here is exactly how water reads it.
    GLExt::ActiveTexture(GL_TEXTURE0);

    m_refractionCaptured = true;
}

void RenderManager::drawTransparentPass()
{
    m_refractionCaptured = false;

    irr::scene::ICameraSceneNode* camera = m_sceneManager->getActiveCamera();
    if (!camera)
        return;

    const irr::core::vector3df camPos = camera->getAbsolutePosition();

    std::vector<TransparentMeshBuffer> transparents;

    // Walk the entire scene graph from root
    std::vector<irr::scene::ISceneNode*> nodeStack;
    nodeStack.push_back(m_sceneManager->getRootSceneNode());

    while (!nodeStack.empty())
    {
        irr::scene::ISceneNode* node = nodeStack.back();
        nodeStack.pop_back();

        if (!node->isVisible())
            continue;

        // Queue children for traversal
        for (auto* child : node->getChildren())
            nodeStack.push_back(child);

        if (node->getAutomaticCulling() & irr::scene::EAC_APP_HIDDEN)   // past the prop draw distance
            continue;

        // Only pull mesh buffers from mesh and animated mesh nodes
        irr::scene::IMesh* mesh = nullptr;
        irr::scene::ESCENE_NODE_TYPE ntype = node->getType();

        if (ntype == irr::scene::ESNT_MESH || ntype == irr::scene::ESNT_OCTREE)
        {
            mesh = static_cast<irr::scene::IMeshSceneNode*>(node)->getMesh();
        }
        else if (ntype == irr::scene::ESNT_ANIMATED_MESH)
        {
            auto* animNode = static_cast<irr::scene::IAnimatedMeshSceneNode*>(node);
            if (animNode->getMesh())
                mesh = posedMeshForNode(animNode);
        }

        if (!mesh)
            continue;

        const irr::core::vector3df nodePos = node->getAbsolutePosition();
        irr::core::vector3df toNode = nodePos - camPos;
        float distSq = toNode.dotProduct(toNode);

        for (irr::u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
        {
            // Use the SCENE NODE's material type (set by applyNodeShaders), not the
            // mesh buffer's baked-in type. The mesh file never knows about our custom shaders.
            irr::video::E_MATERIAL_TYPE nodeMatType = node->getMaterial(b).MaterialType;

            // Ask the material renderer, exactly like CSceneManager's transparent-pass
            // registration does. This catches the built-in EMT_TRANSPARENT_* types AND
            // custom GLSL shader materials created over a transparent base material
            // (water, additive_color tracers, phong_perpixel_transparent crystal).
            // Since the fork patch removed mesh nodes from drawAll()'s transparent
            // pass, this pass is their only render path — the classification here
            // must match what drawAll() would have accepted.
            irr::video::IMaterialRenderer* rnd = m_driver->getMaterialRenderer(nodeMatType);
            bool isTransparent = rnd && rnd->isTransparent();

            if (isTransparent)
            {
                TransparentMeshBuffer entry;
                entry.node        = node;
                entry.bufferIndex = b;
                entry.distSq      = distSq;
                transparents.push_back(entry);
            }
        }
    }

    if (transparents.empty())
        return;

    // Sort far-to-near (painter's algorithm)
    std::sort(transparents.begin(), transparents.end(),
        [](const TransparentMeshBuffer& a, const TransparentMeshBuffer& b)
        { return a.distSq > b.distSq; });

    // Grab the refraction copy now: after the gather so we know whether any
    // water is actually visible, and before the first draw so the copy holds
    // the opaque frame only. Transparents drawn before the water (anything
    // farther from the camera) are therefore absent from its refraction —
    // the same limitation Source's water has.
    static const irr::s32 waterMat = ShaderMaterialManager::get("water");
    const bool haveWaterMat = (waterMat != irr::video::EMT_SOLID);

    if (m_waterRefractEnabled && !m_renderingPreview && haveWaterMat)
    {
        for (const auto& entry : transparents)
        {
            if (entry.node->getMaterial(entry.bufferIndex).MaterialType == waterMat)
            {
                captureRefraction();
                break;
            }
        }
    }

    // Render each transparent buffer in sorted order
    for (const auto& entry : transparents)
    {
        irr::scene::IMesh*         mesh     = nullptr;
        irr::scene::IAnimatedMesh* animMesh = nullptr;
        irr::scene::ESCENE_NODE_TYPE ntype = entry.node->getType();

        if (ntype == irr::scene::ESNT_MESH || ntype == irr::scene::ESNT_OCTREE)
            mesh = static_cast<irr::scene::IMeshSceneNode*>(entry.node)->getMesh();
        else if (ntype == irr::scene::ESNT_ANIMATED_MESH)
        {
            auto* animNode = static_cast<irr::scene::IAnimatedMeshSceneNode*>(entry.node);
            animMesh = animNode->getMesh();
            if (animMesh)
                mesh = posedMeshForNode(animNode);
        }

        if (!mesh || entry.bufferIndex >= mesh->getMeshBufferCount())
            continue;

        irr::scene::IMeshBuffer* buf = mesh->getMeshBuffer(entry.bufferIndex);

        m_driver->setTransform(irr::video::ETS_WORLD,
            bufferWorldTransform(entry.node->getAbsoluteTransformation(),
                                 animMesh, mesh, entry.bufferIndex));

        irr::video::SMaterial mat = entry.node->getMaterial(entry.bufferIndex);

        // Water is the one member of this pass that is genuinely OPAQUE — the
        // refraction is what you see through it, not the blend — so it keeps
        // its depth write. Without one, a water VOLUME (a box, which is what a
        // water brush is) has no way to resolve its own faces against each
        // other: back-face culling is off so the surface stays visible from
        // underwater, so the top face and the bottom/side faces all pass the
        // depth test over the same pixels and the last one drawn simply wins.
        // That put a hard horizontal seam across the surface at a grazing
        // angle, with the far side shaded as above-water and the near side
        // shaded as below-water (the bottom face is back-facing, so it takes
        // the shader's underwater branch: fog off, reflection damped).
        if (!(haveWaterMat && mat.MaterialType == waterMat))
            mat.ZWriteEnable = false;

        m_driver->setMaterial(mat);
        m_driver->drawMeshBuffer(buf);
    }

    // Restore depth write for subsequent passes (debug lines, UI)
    irr::video::SMaterial restore;
    restore.ZWriteEnable = true;
    m_driver->setMaterial(restore);
}

// ---------------------------------------------------------------------------
// Texture quality
// ---------------------------------------------------------------------------

int RenderManager::textureQualityCap(int quality)
{
    // Each step is a quarter of the memory of the one above it. "Full" is not a
    // number: it leaves whatever the card reported, so a future 8K asset is not
    // silently cut by a constant written today.
    switch (quality)
    {
    case TQ_HIGH:   return 2048;
    case TQ_MEDIUM: return 1024;
    case TQ_LOW:    return 512;
    default:        return 0;
    }
}

const char* RenderManager::textureQualityName(int quality)
{
    switch (quality)
    {
    case TQ_HIGH:   return "High (2048)";
    case TQ_MEDIUM: return "Medium (1024)";
    case TQ_LOW:    return "Low (512)";
    default:        return "Full";
    }
}

void RenderManager::setTextureCapEnabled(bool enabled)
{
    if (!m_driver || m_driver->getDriverType() != irr::video::EDT_OPENGL)
        return;

    irr::video::COpenGLDriver* gl = static_cast<irr::video::COpenGLDriver*>(m_driver);
    if (m_hwMaxTextureSize == 0)
        m_hwMaxTextureSize = gl->MaxTextureSize;

    const int cap = enabled ? textureQualityCap(m_configuration.textureQuality) : 0;
    gl->MaxTextureSize = (cap > 0)
        ? core::min_((irr::u32)cap, m_hwMaxTextureSize)
        : m_hwMaxTextureSize;
}

void RenderManager::setTextureCapOverride(int px)
{
    if (!m_driver || m_driver->getDriverType() != irr::video::EDT_OPENGL)
        return;

    irr::video::COpenGLDriver* gl = static_cast<irr::video::COpenGLDriver*>(m_driver);
    if (m_hwMaxTextureSize == 0)
        m_hwMaxTextureSize = gl->MaxTextureSize;

    if (px <= 0)
    {
        setTextureCapEnabled(true);
        return;
    }
    gl->MaxTextureSize = core::min_((irr::u32)px, m_hwMaxTextureSize);
}

void RenderManager::applyTextureQuality(int quality)
{
    if (quality < 0 || quality >= TQ_COUNT)
        quality = TQ_FULL;

    // Store it before the driver check: setTextureCapEnabled() reads this field
    // to restore the cap after a ScopedUncappedTextures, and saveConfiguration()
    // writes it, so the two must agree even where the cap itself cannot be set.
    m_configuration.textureQuality = quality;

    // Only the OpenGL driver keeps the cap in a reachable member; on anything
    // else this is a no-op rather than an error, since the setting is advisory.
    if (!m_driver || m_driver->getDriverType() != irr::video::EDT_OPENGL)
        return;

    irr::video::COpenGLDriver* gl = static_cast<irr::video::COpenGLDriver*>(m_driver);

    // Latch the hardware limit on the first call, before anything has moved it.
    if (m_hwMaxTextureSize == 0)
        m_hwMaxTextureSize = gl->MaxTextureSize;

    const int cap = textureQualityCap(quality);
    gl->MaxTextureSize = (cap > 0)
        ? core::min_((irr::u32)cap, m_hwMaxTextureSize)
        : m_hwMaxTextureSize;

    spdlog::info("Texture quality: {} — upload cap {} px (hardware max {})",
                 textureQualityName(quality), gl->MaxTextureSize, m_hwMaxTextureSize);
}

// ---------------------------------------------------------------------------
// VRAM accounting
// ---------------------------------------------------------------------------

const RenderManager::VramStats& RenderManager::vramStats()
{
    // 500 ms. The texture cache only changes on a load, and the driver's own
    // figure is a round-trip that can sync the pipeline on some drivers, so
    // there is nothing to gain from asking every frame — and a number that
    // flickers faster than it can be read is worse than useless anyway.
    const irr::u32 nowMs = m_device ? m_device->getTimer()->getRealTime() : 0;
    if (m_vramStatsAtMs != 0 && nowMs - m_vramStatsAtMs < 500)
        return m_vramStats;
    m_vramStatsAtMs = nowMs ? nowMs : 1;

    VramStats s;

    if (m_driver)
    {
        const irr::u32 count = m_driver->getTextureCount();
        for (irr::u32 i = 0; i < count; ++i)
        {
            irr::video::ITexture* t = m_driver->getTextureByIndex(i);
            if (!t)
                continue;

            // getSize() is the padded, uploaded size (Irrlicht rounds up to a
            // power of two on drivers that need it), which is what the card
            // actually holds — getOriginalSize() would under-report.
            const irr::core::dimension2d<irr::u32>& dim = t->getSize();
            const irr::u32 bpp =
                irr::video::IImage::getBitsPerPixelFromFormat(t->getColorFormat()) / 8;

            irr::u64 bytes = (irr::u64)dim.Width * dim.Height * bpp;

            // A full mip chain adds a third: 1 + 1/4 + 1/16 + ... -> 4/3. The
            // exact sum of max(w>>i,1) x max(h>>i,1) is a touch larger once a
            // dimension clamps at 1, which matters only for strip textures.
            if (t->hasMipMaps())
                bytes += bytes / 3;

            if (t->isRenderTarget())
            {
                ++s.targetCount;
                s.targetBytes += bytes;
            }
            else
            {
                ++s.textureCount;
                s.textureBytes += bytes;
            }
        }
    }

    // Driver-reported adapter memory. Rather than parse GL_EXTENSIONS — which
    // a core profile will not even hand back — just ask and see whether the
    // enum was understood: an unsupported one raises GL_INVALID_ENUM and
    // leaves the destination alone. Both vendors report in KB.
    GLint nvTotal = -1, nvFree = -1;
    while (glGetError() != GL_NO_ERROR) {}
    glGetIntegerv(0x9047 /*GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX*/, &nvTotal);
    if (glGetError() == GL_NO_ERROR)
    {
        glGetIntegerv(0x9049 /*GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX*/, &nvFree);
        if (glGetError() != GL_NO_ERROR)
            nvFree = -1;
        s.gpuTotalKB = nvTotal;
        s.gpuFreeKB  = nvFree;
    }
    else
    {
        // GL_ATI_meminfo writes four ints: total free, largest free block, and
        // the same pair again for auxiliary memory. Only the first is wanted,
        // and it is free memory only — the extension never reports a total.
        GLint ati[4] = { -1, -1, -1, -1 };
        while (glGetError() != GL_NO_ERROR) {}
        glGetIntegerv(0x87FC /*TEXTURE_FREE_MEMORY_ATI*/, ati);
        if (glGetError() == GL_NO_ERROR)
            s.gpuFreeKB = ati[0];
    }
    while (glGetError() != GL_NO_ERROR) {}

    m_vramStats = s;
    return m_vramStats;
}
