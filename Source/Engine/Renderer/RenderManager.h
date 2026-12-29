#pragma once

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "irrlicht.h"

#include "cereal/cereal.hpp"
#include <IMGUI/imgui.h>
#include "IrrAssimp/IrrAssimp.h"
#include "GltfImport/GltfImport.h"
#include "Engine/Input/IrrImGuiEventReceiver.h"

#include "Engine/Resource/AnimatedSpriteLoader.h"
#include "Engine/Resource/MaterialBuilder.h"   // E_MANAGED_MATERIAL

#include <SPK.h>
#include <SPK_IRR.h>

#define DPI_SCALED_IMVEC2(x, y) ImVec2(x * RenderManager::Get()->getConfiguration().dpi_scale, y * RenderManager::Get()->getConfiguration().dpi_scale)

// Irrlicht material texture slots (GL units 0-7). Units 8-12 are raw GL units
// managed outside Irrlicht: 8-10 clustered light data, 11 shadow map, 12 env map.
enum PBR_TEXTURE_SLOTS
{
	SLOT_DIFFUSE,
	SLOT_LIGHT,
	SLOT_ENV,        // FREE since the env map moved to raw unit 12 (terrain still uses slot 2 for its splat map)
	SLOT_SHADOW,     // FREE since the shadow map moved to raw unit 11
	SLOT_NORMAL,
	SLOT_ROUGHNESS,
	SLOT_METALLIC,
	SLOT_EMISSION,
	SLOT_COUNT
};

struct RenderConfiguration
{
    bool
        fullscreen,
        vSync,
		pointFilterOverride;

    int
        api,
        width,
        height,
		editor_width,
		editor_height,
        depth,
		aspect,
		mode,
		dpi_scale,
        anisotropyFactor,
        antialiasingFactor,
        frameLimit,
        // 0 Full, 1 High (2048), 2 Medium (1024), 3 Low (512). Caps texture
        // dimensions at upload; see RenderManager::applyTextureQuality.
        // NOT in serialize() below -- stored separately, see the note there.
        textureQuality;

    // Props farther than this from the camera are not drawn (world units, 0 = no
    // limit). See PropManager::update for the exceptions. Stored like textureQuality.
    float propCullDistance;

    template <class Archive>
    void serialize(Archive& archive)
    {
        archive(
            CEREAL_NVP(fullscreen),
            CEREAL_NVP(vSync),
			CEREAL_NVP(pointFilterOverride),
            CEREAL_NVP(api),
            CEREAL_NVP(width),
            CEREAL_NVP(height),
			CEREAL_NVP(editor_width),
			CEREAL_NVP(editor_height),
            CEREAL_NVP(depth),
			CEREAL_NVP(aspect),
			CEREAL_NVP(mode),
			CEREAL_NVP(dpi_scale),
            CEREAL_NVP(anisotropyFactor),
            CEREAL_NVP(antialiasingFactor),
            CEREAL_NVP(frameLimit));
        // textureQuality is deliberately absent. cereal's XML input THROWS on a
        // missing NVP, and the loader in RenderManager's constructor answers any
        // throw by resetting the whole struct to defaults -- so adding a field
        // here would silently wipe an existing user's resolution, fullscreen and
        // vsync the first time they ran the new build. It is read and written as
        // a sibling of <value0> instead, where its absence is recoverable.
    }

    RenderConfiguration() :
        fullscreen(false),
        vSync(false),
		pointFilterOverride(false),
        api(0),
        width(1024),
        height(768),
		editor_width(1024),
		editor_height(768),
        depth(32),
		aspect(0),
		mode(0),
		dpi_scale(1),
        anisotropyFactor(0),
        antialiasingFactor(0),
        frameLimit(60),
        textureQuality(0),
        propCullDistance(50.0f)
    {}
};

enum class TEXT_DEFAULT_FONT
{
    // 16x10
    SMALL
};

// 16x10
extern irr::gui::IGUIFont* g_DefaultTextRenderableFontSm;

struct Text2D
{
    Text2D() : hcenter(false), vcenter(false) {}
    Text2D(
        irr::gui::IGUIFont* font,
        irr::core::stringw text,
        irr::core::rect<irr::s32> position = irr::core::rect<irr::s32>(0, 0, 0, 0),
        irr::video::SColor color = irr::video::SColor(255, 255, 255, 255),
        bool hcenter = false,
        bool vcenter = false)
    {
        this->font = font;
        this->text = text;
        this->position = position;
        this->color = color;
        this->hcenter = hcenter;
        this->vcenter = vcenter;
    }

    bool hcenter, vcenter;

    irr::gui::IGUIFont* font;
    irr::core::stringw text;
    irr::core::rect<irr::s32> position;
    irr::video::SColor color;
};

struct Line3D
{
    irr::core::line3df line;
    irr::video::SColor color;

    Line3D() {}
    Line3D(irr::core::line3df line, irr::video::SColor color = irr::video::SColor(255, 255, 255, 255))
    {
        this->line = line;
        color.setAlpha(255);
        this->color = color;
    }
};

struct Image2D
{
    Image2D(
        irr::video::ITexture* image,
        irr::core::vector2di position = irr::core::vector2di(0, 0),
        irr::video::SColor color = irr::video::SColor(255, 255, 255, 255),
        bool use_alpha = true,
        bool use_center = false)
    {
        this->image = image;
        this->use_alpha = use_alpha;
        this->position = position;
        this->color = color;
        this->use_center = use_center;
        this->isScaled = false;
    }

    Image2D(
        irr::video::ITexture* image,
        irr::core::rect<irr::s32> destRect,
        irr::video::SColor color = irr::video::SColor(255, 255, 255, 255),
        bool use_alpha = true)
    {
        this->image = image;
        this->destRect = destRect;
        this->color = color;
        this->use_alpha = use_alpha;
        this->use_center = false;
        this->isScaled = true;
    }

    // Scaled draw of one region of the texture (sprite sheets, bitmap fonts).
    Image2D(
        irr::video::ITexture* image,
        irr::core::rect<irr::s32> destRect,
        irr::core::rect<irr::s32> srcRect,
        irr::video::SColor color,
        bool use_alpha)
        : Image2D(image, destRect, color, use_alpha)
    {
        this->srcRect = srcRect;
        this->hasSrcRect = true;
    }

    bool use_alpha;
    // NOIMP
    bool use_center;
    bool isScaled;

    irr::core::vector2di position;
    irr::core::rect<irr::s32> destRect;
    // Whole texture unless hasSrcRect.
    irr::core::rect<irr::s32> srcRect;
    bool hasSrcRect = false;

    irr::video::ITexture* image;

    irr::video::SColor color;
};

struct Rectangle2D
{
    Rectangle2D(
        irr::core::rect<irr::s32> position,
        irr::video::SColor color = irr::video::SColor(255, 255, 255, 255))
    {
        this->position = position;
        this->color = color;
    }

    irr::core::rect<irr::s32> position;
    irr::video::SColor color;
};

struct RaycastResultData
{
    bool hit;

    irr::core::line3df ray;
    irr::core::vector3df point;
    irr::core::vector3df normal;  // Surface normal at hit point
    irr::core::triangle3df tri;

    irr::scene::ISceneNode *node;

    RaycastResultData() :
        hit(false), node(nullptr), normal(0, 0, 0) {}
};

// Data for a single dynamic light to be uploaded to a shader
struct LightUploadData
{
    irr::core::vector3df pos;
    irr::video::SColorf  color;
    float                radius;
    float                distSq;    // squared dist to object (used for sorting, not uploaded)

    // Spotlight-only fields — ignored for point lights
    irr::core::vector3df direction; // view-space direction the spot is pointing
    float                cosOuter;  // cos(outerCone half-angle); used to clip outside cone
    float                cosInner;  // cos(innerCone half-angle); used for soft edge falloff
    bool                 isSpot = false;
};

// A transparent mesh buffer queued for the sorted transparent pass
struct TransparentMeshBuffer
{
    irr::scene::ISceneNode*  node;
    irr::u32                 bufferIndex;
    float                    distSq;       // squared distance to camera (for sort)
    bool                     isRefraction = false;
};

struct ShaderMaterial
{
    std::string name;
    irr::s32    material;
    bool        isRefraction = false;

    // Alpha cut-out threshold, or 0 for a material that never discards. The
    // geometry prepass has no way to see a custom shader's own discard, so it
    // needs the cut-off declared here — otherwise a leaf card stamps its whole
    // quad into the depth channel and everything reading that buffer (SSAO,
    // soft particles, water) believes the holes are solid. Keep this at or
    // ABOVE the .frag's own threshold: over-discarding in the prepass reads as
    // slightly missing AO, under-discarding reads as a phantom silhouette.
    float       alphaCutoff = 0.0f;

    ShaderMaterial(std::string name, irr::s32 material = 0, bool isRefraction = false)
        : name(std::move(name)), material(material), isRefraction(isRefraction) {}
};

class ShaderMaterialManager
{
public:
    static void add(ShaderMaterial material);
    static irr::video::E_MATERIAL_TYPE get(std::string name);
    static bool isRefraction(irr::s32 materialType);
    // 0 when the material is not a cut-out (or is unknown to the manager).
    static float alphaCutoff(irr::s32 materialType);
    // The alpha cut-out a material renders with, or 0 if it never discards:
    // EMT_TRANSPARENT_ALPHA_CHANNEL_REF's own reference, else alphaCutoff().
    // Every pass that must match the shaded silhouette (prepass, shadow
    // depth, lightmap occluders) asks this.
    static float cutoutRef(const irr::video::SMaterial& material);
    static const std::vector<ShaderMaterial>& getAll() { return s_ShaderMaterialList; }

private:
    static std::vector<ShaderMaterial> s_ShaderMaterialList;
};

// A body of water as the renderer sees it — the box the player swims in plus
// the WaterComponent look fields the underwater pass needs. Plain data so the
// engine does not depend on Game components; GameplaySystem refills the list
// every logic tick. Colours are authored sRGB, exactly as WaterComponent holds
// them — the shader linearises them the same way water.frag does.
struct WaterVolume
{
    irr::core::aabbox3df bounds;
    float shallowColor[3] = { 0.72f, 0.88f, 0.86f };   // $refracttint
    float deepColor[3]    = { 0.02f, 0.11f, 0.16f };   // $fogcolor
    float fogStart        = 0.0f;
    float fogEnd          = 12.0f;
};

struct PostProcessPass
{
    std::string                             name;
    irr::s32                                materialTypeIndex;
    irr::video::IShaderConstantSetCallBack* callback;
    bool                                    enabled;
    bool                                    needsOriginalScene = false; // binds m_sceneRTT as texture 1

    PostProcessPass(std::string n, irr::s32 mat, irr::video::IShaderConstantSetCallBack* cb, bool en = true)
        : name(std::move(n)), materialTypeIndex(mat), callback(cb), enabled(en) {}
};

// What the scene-wide fog (Scene Properties) applies to. Stored in scene files:
// append only. Fog brushes are not affected.
enum FOG_TARGET
{
    FOG_MAP_AND_SKYBOX = 0,
    FOG_MAP_ONLY       = 1,
    FOG_SKYBOX_ONLY    = 2
};

class ShaderConstantSetCallBack : public irr::video::IShaderConstantSetCallBack
{
public:
    // Called by Irrlicht before OnSetConstants with the SMaterial about to be rendered.
    // Cache it here — IMaterialRendererServices::getMaterial() doesn't exist in this
    // Irrlicht version, so this is the only reliable way to read per-mesh material data.
    void OnSetMaterial(const irr::video::SMaterial& material) override { m_currentMaterial = material; }

    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32 userData) override;

    void setEnvMap(irr::video::ITexture* t) { m_envMap = t; }
    irr::video::ITexture* envMap() const    { return m_envMap; }

    // Fog — edit directly from the editor, same pattern as bloom/sharpen callbacks
    float fogColor[3] = { 0.0f, 0.3f, 0.6f };
    float fogDensity  = 0.0f;   // 0 = fog off; ~0.02 = dense zone fog
    float fogStart    = 5.0f;   // view-space distance before fog begins
    int   fogTarget   = FOG_MAP_AND_SKYBOX;

    // Spotlight shadow PCF half-width in atlas texels (uShadowSoftness; console
    // r_shadow_softness). Static: one value for every lit shader and callback.
    static float shadowSoftness;

    // Parallax occlusion mapping: most height-field march steps per pixel
    // (uParallaxSteps; console r_parallax_steps).  0 turns POM off everywhere.
    static float parallaxSteps;

    // Baked lighting, for A/B comparison. How strongly normal maps respond to the
    // baked light direction (uBakedDirection; console r_baked_direction), and
    // whether baked reflection probes are used (console r_reflection_probes).
    static float bakedDirection;
    static bool  reflectionProbes;

protected:
    // Subclassed shaders read their per-material tuning out of MaterialTypeParams.
    // This Irrlicht version gives a callback no other route to the SMaterial being
    // drawn (IMaterialRendererServices::getMaterial() does not exist), so the
    // cached copy is it.
    const irr::video::SMaterial& currentMaterial() const { return m_currentMaterial; }

private:
    irr::video::SMaterial m_currentMaterial;
    irr::video::ITexture* m_envMap = nullptr;
};

// Callback for the barrel heat shader (barrel_heat.frag, generated from
// phong_perpixel — see Tools/assemble_character_shaders.py). When the heat is 0
// the output is identical to phong_perpixel.
//
// Heat comes from one of two places:
//  - PER MATERIAL, when the material carries it (writeMaterialHeat). This is what
//    lets every mounted gun in a level glow on its own. It rides the texture
//    matrix of SLOT_SHADOW, a layer that has held no texture since the shadow
//    map moved to raw unit 11; shaders never read gl_TextureMatrix, so the GL
//    driver loading it is inert (the same trick the normal slot uses for
//    strength/parallax).
//  - The GLOBAL values below otherwise — the minigun's path, unchanged.
class BarrelHeatShaderCallback : public ShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial& material) override
    {
        ShaderConstantSetCallBack::OnSetMaterial(material);
    }

    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32 userData) override
    {
        // Upload all base PBR + lighting uniforms first.
        ShaderConstantSetCallBack::OnSetConstants(services, userData);

        // Through a const ref: the non-const getter allocates a matrix on
        // every material that never had one.
        const irr::core::matrix4& hm = currentMaterial().TextureLayer[SLOT_SHADOW].getTextureMatrix();
        const bool own = hm[3] > 0.5f;   // identity has 0 here: "no per-material heat"

        const float heat    = own ? hm[12] : m_heatLevel;
        const float zMin    = own ? hm[13] : m_barrelZMin;
        const float zMax    = own ? hm[14] : m_barrelZMax;
        const float profile = own ? hm[7]  : 0.0f;   // 0 muzzle-hot (minigun), 1 chamber-hot

        // Bore mask: per material only. The global (minigun) path has none.
        const float heatLeft   = own ? hm[6]  : heat;
        const float boreX      = own ? hm[8]  : 0.0f;
        const float boreY      = own ? hm[9]  : 0.0f;
        const float boreRadius = own ? hm[11] : 0.0f;

        // fTime is already uploaded by the base class.
        services->setPixelShaderConstant("uHeatLevel",     &heat,       1);
        services->setPixelShaderConstant("uBarrelZMin",    &zMin,       1);
        services->setPixelShaderConstant("uBarrelZMax",    &zMax,       1);
        services->setPixelShaderConstant("uHeatProfile",   &profile,    1);
        services->setPixelShaderConstant("uHeatLevelLeft", &heatLeft,   1);
        services->setPixelShaderConstant("uBoreX",         &boreX,      1);
        services->setPixelShaderConstant("uBoreY",         &boreY,      1);
        services->setPixelShaderConstant("uBoreRadius",    &boreRadius, 1);
    }

    // Where the barrels are, for a gun whose barrel buffers also carry other
    // parts inside the barrel's Z span. radius 0 = no mask: Z alone decides.
    // Axes run along object-space Z at (+-x, y): twin barrels, or one at x 0.
    struct BoreMask
    {
        float x = 0.0f, y = 0.0f, radius = 0.0f;
    };

    // Stamp per-material heat onto a material on the barrel_heat shader. The one
    // definition of the encoding; OnSetConstants above is the only reader.
    // chamberHot: hottest at zMin (the chamber), cooling toward zMax (the
    // muzzle), and cold a short way behind zMin — for a one-piece gun whose
    // receiver and stock share the barrel's buffer. Otherwise the minigun's
    // muzzle-hot ramp.
    // heatLeft: the -X barrel's heat when the bore mask is on (heat is +X's);
    // negative = the same as heat.
    //
    // Layout of the SLOT_SHADOW texture matrix (layer 3 carries no texture):
    // [3] flag, [6] heatLeft, [7] profile, [8]/[9]/[11] bore x/y/radius,
    // [12] heat, [13]/[14] Z range. Every field is written every call.
    static void writeMaterialHeat(irr::video::SMaterial& material, float heat,
                                  float zMin, float zMax, bool chamberHot,
                                  float heatLeft = -1.0f, const BoreMask& bore = BoreMask())
    {
        irr::core::matrix4& m = material.getTextureMatrix(SLOT_SHADOW);
        m[3]  = 1.0f;
        m[6]  = heatLeft < 0.0f ? heat : heatLeft;
        m[7]  = chamberHot ? 1.0f : 0.0f;
        m[8]  = bore.x;
        m[9]  = bore.y;
        m[11] = bore.radius;
        m[12] = heat;
        m[13] = zMin;
        m[14] = zMax;
    }

    void setHeatLevel(float heat)                    { m_heatLevel   = heat; }
    float getHeatLevel() const                       { return m_heatLevel;  }
    void setBarrelZRange(float zMin, float zMax)     { m_barrelZMin  = zMin; m_barrelZMax = zMax; }

private:
    float m_heatLevel  = 0.0f;
    float m_barrelZMin = 0.0f;
    float m_barrelZMax = 1.0f;  // safe default: no divide-by-zero until init sets real bounds
};

// Callback for the sign text shader (sign_text.frag).
//
// One job: push the tint the generated glyph geometry is coloured with. The
// font atlas is white in RGB with the glyph shape entirely in alpha, so this
// value is the ONLY thing that colours sign lettering.
//
// The tint rides SMaterial::DiffuseColor's RGB, which is INERT on this shader:
// phong_perpixel takes albedo from the texture alone and the base callback
// feeds only DiffuseColor's ALPHA through, as uAlpha.
//
// NOT MaterialTypeParams. sign_text.frag keeps phong_perpixel's whole prefix
// so it can reuse phong's own main(), which means it still declares uTexTiling,
// uFresnel* and uTexScroll -- and the base callback fills those from
// MaterialTypeParams[0..7]. ALL EIGHT slots are spoken for. Writing a tint into
// slots 0..2 sets a UV tiling of (r, g) instead, which re-samples the glyph
// atlas at a fraction of its size and renders the lettering as slivers. That
// was the first attempt (2026-12-20); the hair shaders get away with those
// slots only because they strip the declarations and use their own main().
class SignTextShaderCallback : public ShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial& material) override
    {
        ShaderConstantSetCallBack::OnSetMaterial(material);
    }

    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32 userData) override
    {
        ShaderConstantSetCallBack::OnSetConstants(services, userData);

        // SignSystem writes the sign's colour times its baked lightmap tint
        // into DiffuseColor, so the shader stays a single multiply whatever the
        // baked-lighting work does later. 8 bits a channel, which is all a
        // colour picker offers anyway.
        //
        // Irrlicht's own default is opaque white, so a material nobody has
        // touched tints to white rather than black -- an unstyled sign is
        // readable instead of invisible.
        const irr::video::SColor& c = currentMaterial().DiffuseColor;
        irr::f32 tint[3] = { c.getRed()   / 255.0f,
                             c.getGreen() / 255.0f,
                             c.getBlue()  / 255.0f };
        services->setPixelShaderConstant("uSignTint", tint, 3);
    }
};

// Callback for the skin shader (skin.frag).
//
// Adds the pre-integrated scattering LUT's sampler index and the four
// MaterialTypeParams the shader tunes itself with. skin.frag deliberately does
// not declare the base callback's UV-tiling / fresnel / scroll uniforms, so
// those pushes no-op against it (an unknown uniform name returns false in
// COpenGLSLMaterialRenderer without logging) and params[0..3] are free here.
class SkinShaderCallback : public ShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial& material) override
    {
        ShaderConstantSetCallBack::OnSetMaterial(material);
    }

    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32 userData) override
    {
        ShaderConstantSetCallBack::OnSetConstants(services, userData);

        // Raw GL unit 13, bound once per frame by bindPerFrameTextures(). Above
        // Irrlicht's 8 material slots, so its state tracker never disturbs it.
        int lutSlot = 13;
        services->setPixelShaderConstant("tSkinLUT", &lutSlot, 1);
        services->setPixelShaderConstant("uHasSkinLUT", &m_hasLUT, 1);

        // MaterialTypeParams[0..3] -> subsurface strength, curvature scale,
        // specular strength, transmission strength. Zero means "shader default",
        // so an override that sets nothing still looks right.
        //
        // Curvature default is 0.2, lowered from an original 4.0 (briefly tested
        // at 1.0 in between — see player_tps.ent's bufferShaderOverrides comment
        // for that history). The false-positive blotching this estimate produces
        // at ANY appreciable scale — a mesh-wide red terminator smear, not just
        // at one crease, unaffected by recalculating the paladin's normals —
        // turned out to need this much headroom on the paladin. 1.0 (the
        // physically true radius, where a head's ~68mm produces a terminator a
        // couple of pixels wide at gameplay distance) was still too strong.
        // If a future asset needs the effect stronger, prefer raising ITS
        // per-buffer override over raising this default — the screen-space
        // curvature estimate can't tell true tight curvature from a mesh seam
        // or grazing silhouette, so pushing the shared default back up reopens
        // this same failure mode for every skin-shaded character.
        const irr::f32* p = currentMaterial().MaterialTypeParams;
        float sss   = p[0] > 0.0f ? p[0] : 1.0f;
        float curv  = p[1] > 0.0f ? p[1] : 0.2f;
        float spec  = p[2] > 0.0f ? p[2] : 1.0f;
        float trans = p[3] > 0.0f ? p[3] : 0.35f;
        services->setPixelShaderConstant("uSSSStrength",     &sss,   1);
        services->setPixelShaderConstant("uCurvatureScale",  &curv,  1);
        services->setPixelShaderConstant("uSpecStrength",    &spec,  1);
        services->setPixelShaderConstant("uTransStrength",   &trans, 1);
        services->setPixelShaderConstant("uDebugTint",       &m_debugTint, 1);
    }

    // Console r_charshaderdebug: renders the buffer flat green, to settle
    // whether this shader is bound before anyone tunes a parameter.
    void setDebugTint(bool on) { m_debugTint = on ? 1.0f : 0.0f; }

    // Set once when the LUT asset resolves. Without it a missing table would
    // sample unit 13's default black texture and render every face black
    // instead of falling back to Lambert.
    void setHasLUT(bool has) { m_hasLUT = has ? 1.0f : 0.0f; }

private:
    float m_hasLUT    = 0.0f;
    float m_debugTint = 0.0f;
};

// Callback for the hair shader (hair.frag). Same arrangement as the skin
// callback; see MaterialTypeParams mapping below and in hair.frag's header.
class HairShaderCallback : public ShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial& material) override
    {
        ShaderConstantSetCallBack::OnSetMaterial(material);
    }

    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32 userData) override
    {
        ShaderConstantSetCallBack::OnSetConstants(services, userData);

        // [0] roughness (the ORM bound to a hair material is a 1x1 texel holding
        // glTF's DEFAULT roughness of 1.0, which switches every specular path in
        // the engine off — so hair states its own), [1] specular strength,
        // [2] strand axis (>=0.5 picks the U-derivative tangent over the V one),
        // [3] alpha cutoff.
        // Roughness moves slot in the blended fringe pass. SMaterial aliases
        // MaterialTypeParam onto MaterialTypeParams[0], and Irrlicht's
        // EMT_TRANSPARENT_ALPHA_CHANNEL renderer feeds that value straight into
        // glAlphaFunc as the alpha reference — so a roughness of 0.32 sitting in
        // slot 0 would alpha-test away the entire soft fringe this pass exists
        // to draw, and the pass would look like it had done nothing at all.
        // drawHairBlendPass() therefore zeroes slot 0 (reference 0) and copies
        // roughness to slot 4, which nothing else on this shader reads.
        const irr::f32* p = currentMaterial().MaterialTypeParams;
        const irr::f32  roughSlot = (m_blendPass > 0.5f) ? p[4] : p[0];
        float rough  = roughSlot > 0.0f ? roughSlot : 0.35f;
        float spec   = p[1] > 0.0f ? p[1] : 1.0f;
        float axis   = p[2];
        float cutoff = p[3] > 0.0f ? p[3] : 0.33f;
        services->setPixelShaderConstant("uHairRoughness", &rough,  1);
        services->setPixelShaderConstant("uSpecStrength",  &spec,   1);
        services->setPixelShaderConstant("uStrandAxis",    &axis,   1);
        services->setPixelShaderConstant("uAlphaCutoff",   &cutoff, 1);
        services->setPixelShaderConstant("uDebugTint",     &m_debugTint, 1);
        const bool blendOk  = services->setPixelShaderConstant("uBlendPass",  &m_blendPass, 1);
        const bool cutoffOk = services->setPixelShaderConstant("uCoreCutoff", &s_coreCutoff, 1);
        services->setPixelShaderConstant("uFringeGain", &s_fringeGain, 1);
        services->setPixelShaderConstant("uCoreOff",    &s_coreOff, 1);

        // Report the binding once per instance. A uniform the linked program
        // does not expose fails silently here, and a fringe pass running with
        // uBlendPass stuck at 0 is indistinguishable from one that never ran.
        if (!m_reported)
        {
            m_reported = true;
            reportBinding(m_blendPass > 0.5f, blendOk, cutoffOk);
        }
    }

    // Live tuning from the console (r_haircutoff / r_hairgain). Static because
    // both the core and the fringe instance must agree on the cutoff, and a
    // rebuild per threshold guess is not a workable iteration loop.
    // r_haircoreoff: the core pass discards everything, leaving ONLY the blended
    // fringe on screen. The one test that cannot be confused by overlap or
    // occlusion — hair still visible means the fringe works, bald means it does not.
    static void setCoreOff(bool on)    { s_coreOff = on ? 1.0f : 0.0f; }
    static bool coreOff()              { return s_coreOff > 0.5f; }
    static void setCoreCutoff(float v) { s_coreCutoff = v; }
    static void setFringeGain(float v) { s_fringeGain = v; }
    static float coreCutoff()          { return s_coreCutoff; }
    static float fringeGain()          { return s_fringeGain; }

    // Console r_charshaderdebug: renders the buffer flat magenta.
    void setDebugTint(bool on) { m_debugTint = on ? 1.0f : 0.0f; }

    // One instance drives the alpha-tested core, a second the blended fringe.
    // Same shader, same material params, different alpha handling.
    void setBlendPass(bool on) { m_blendPass = on ? 1.0f : 0.0f; }

private:
    float m_debugTint = 0.0f;
    float m_blendPass = 0.0f;

    // Logs which instance this is and whether its uniforms bound. Out of line:
    // the logger is not included by this header.
    static void reportBinding(bool isFringe, bool blendOk, bool cutoffOk);

    bool  m_reported = false;

    static float s_coreCutoff;   // 0 = use the material's own MaterialTypeParams[3]
    static float s_fringeGain;
    static float s_coreOff;
};

// Callback for foliage.frag (materials "foliage" and "grass"; see the header of
// Tools/shader_src/foliage_main.glsl). Adds the per-buffer leaf flag — read from
// FoliagePrep's load-time texture classification, so this is only a lookup —
// and the global tuning block the console's r_foliage edits live. foliage.frag
// does not declare the base callback's tiling / fresnel / scroll uniforms, so
// MaterialTypeParams are unused by it.
class FoliageShaderCallback : public ShaderConstantSetCallBack
{
public:
    // Shared by every instance: one look for all vegetation.
    struct Tuning
    {
        float wrap         = 0.5f;   // wrap-diffuse width
        float transmission = 1.0f;   // light through leaves
        float transPower   = 4.0f;   // view-scatter lobe tightness
        float ao           = 1.0f;   // canopy AO strength
        float hemi         = 0.55f;  // ambient on downward-facing leaves
        float card         = 0.15f;  // true card normal mixed back in
        float specular     = 0.5f;   // leaf specular + env scale
        float normalMap    = 0.5f;   // leaf normal-map strength
        float debug        = 0.0f;   // 1 leaf mask, 2 normals, 3 AO
    };
    static Tuning& tuning() { return s_tuning; }

    explicit FoliageShaderCallback(float alphaCutoff) : m_alphaCutoff(alphaCutoff) {}

    void OnSetMaterial(const irr::video::SMaterial& material) override
    {
        ShaderConstantSetCallBack::OnSetMaterial(material);
    }

    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32 userData) override;

private:
    float m_alphaCutoff;
    static Tuning s_tuning;
};

// Callback for the terrain_blend shader.
// Extends ShaderConstantSetCallBack: suppresses the env map (slot 2 is the splat map)
// and uploads the five terrain-specific sampler indices + detail tiling.
// Splat map and detail textures are pre-bound by PropManager::enablePainting on the
// node's SMaterial TextureLayer[2..6]; the callback just tells the shader which units.
class TerrainShaderCallback : public ShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial& material) override
    {
        ShaderConstantSetCallBack::OnSetMaterial(material);
    }

    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32 userData) override;

    // Global tiling applied to all terrain detail layers (A, B, C, D).
    float tiling[4] = { 8.f, 8.f, 8.f, 8.f };
};

// Additive color shader callback — reads DiffuseColor from the material and uploads
// it as uColor so billboards and beam meshes render with the correct tint and alpha.
class AdditiveColorCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial& material) override { m_currentMaterial = material; }
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override
    {
        int texSlot = 0;
        services->setPixelShaderConstant("tDiffuse", &texSlot, 1);

        const auto& c = m_currentMaterial.DiffuseColor;
        float color[4] = { c.getRed() / 255.f, c.getGreen() / 255.f, c.getBlue() / 255.f, c.getAlpha() / 255.f };
        services->setPixelShaderConstant("uColor", color, 4);
    }
private:
    irr::video::SMaterial m_currentMaterial;
};

// Dedicated callback for the water shader.
// Per-entity colors are encoded by RenderSystem into the material's AmbientColor
// (shallow) and DiffuseColor (deep, alpha = opacity) so the single global callback
// still delivers per-mesh values via the OnSetMaterial cache.
class WaterShaderCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial& material) override { m_currentMaterial = material; }

    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32 userData) override;

private:
    irr::video::SMaterial m_currentMaterial;
};


// Callback for the FXAA/blit post-process passes.
class FXAAShaderCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32 userData) override;
};

// Extracts pixels above a luminance threshold for bloom.
class BloomBrightCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float threshold = 0.6f;
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Separable Gaussian blur — set direction to (1,0) or (0,1) before registering.
class BloomBlurCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float direction[2] = { 1.0f, 0.0f };
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Adds the blurred bloom buffer onto the original scene.
class BloomCompositeCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float strength = 1.5f;
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Uncharted 2 filmic tonemapping + sRGB gamma in one pass.
class TonemapCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float exposure   = 1.0f;
    float whitePoint = 11.2f;
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Unsharp-mask sharpening — applied after FXAA to recover softness.
class SharpenCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float strength = 0.4f;
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Pixelation effect — snaps UVs to a coarser grid. pixelSize=1 is no effect.
class PixelateCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float pixelSize = 4.0f;
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Telescopic sight — sharp circular aperture over a heavily blurred surround.
// Driven by the sniper rifle while its scope is raised; disabled otherwise, so
// the taps cost nothing when nothing is looking through a scope.
class ScopeCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float aperture   = 0.42f; // radius; 1.0 == half the SHORT screen axis
    float softness   = 0.02f; // feather across the aperture edge
    float blurRadius = 9.0f;  // tap spread in pixels
    float vignette   = 0.35f; // brightness of the blurred surround
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Saturation boost + multiplicative color tint + brightness lift (LDR, after tonemap).
class ColorGradeCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float saturation   = 1.0f;             // >1 = boosted saturation (Unreal mode: ~1.6)
    float brightness   = 0.0f;             // additive lift; 0 = no change
    float colorTint[3] = { 1.0f, 1.0f, 1.0f }; // multiplicative RGB tint
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Posterize — stepped color banding simulating a limited palette (Unreal 1 8-bit look).
class PosterizeCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float levels   = 24.0f; // color steps per channel; lower = more banding
    float strength = 0.7f;  // 0=off, 1=full banding
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Film grain — per-frame hash noise simulating analog film/CRT texture.
class FilmGrainCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float strength = 0.025f; // 0=off; 0.02-0.05 = subtle; >0.1 = heavy
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Radiation exposure — yellow vignette + chromatic aberration + scanline flicker.
class RadiationCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float intensity = 0.0f;
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Underwater camera pass — fogs the part of each view ray that lies inside the
// water volume the camera's near plane is in. Everything here is written once
// per rendered frame by RenderManager::updateUnderwaterPass(); tunables are
// driven from the console (r_underwater_*).
class UnderwaterCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    // Per-frame state
    float invView[16]     = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    float projTan[2]      = { 1.0f, 1.0f };
    float nearZ           = 0.1f;
    float prepassValid    = 0.0f;
    float boxMin[3]       = {};
    float boxMax[3]       = {};
    float shallowColor[3] = { 1.0f, 1.0f, 1.0f };
    float deepColor[3]    = { 0.0f, 0.0f, 0.0f };
    float fogStart        = 0.0f;
    float fogEnd          = 12.0f;

    // Tunables
    float absorb     = 1.0f;     // per-channel colour loss, relative to fogEnd (0 = off)
    float distortion = 0.0025f;  // wobble amplitude, fraction of the screen
    float ripple     = 0.02f;    // waterline ripple, fraction of screen height (peak is 1.6x)
    float minDist    = 3.0f;     // fog/absorb distance floor, world units (fogs the viewmodel)

    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Shadow depth pass — matrices come from GL built-ins; the only per-draw values
// are the alpha cut-out reference (carried in MaterialTypeParam, free on this
// EMT_SOLID-based material) and the diffuse sampler it tests against.
class ShadowDepthCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial& material) override
    {
        m_alphaRef = material.MaterialTypeParam;
    }

    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override
    {
        int texSlot = 0;
        services->setPixelShaderConstant("tDiffuse",  &texSlot,    1);
        services->setPixelShaderConstant("uAlphaRef", &m_alphaRef, 1);
    }

private:
    float m_alphaRef = 0.0f;
};

// Geometry prepass — pushes the diffuse sampler, the alpha cut-out reference and
// the decal receiver id. Everything else the prepass shader needs comes from GL
// built-in matrices. uAlphaRef travels in MaterialTypeParam and uReceiverId in
// MaterialTypeParam2; the EMT_SOLID base this material is built over reads
// neither, so both slots are free.
class PrepassCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial& material) override
    {
        m_alphaRef   = material.MaterialTypeParam;
        m_receiverId = material.MaterialTypeParam2;
    }

    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override
    {
        int texSlot = 0;
        services->setPixelShaderConstant("tDiffuse",    &texSlot,     1);
        services->setPixelShaderConstant("uAlphaRef",   &m_alphaRef,   1);
        services->setPixelShaderConstant("uReceiverId", &m_receiverId, 1);
    }

private:
    float m_alphaRef   = 0.0f;
    float m_receiverId = 0.0f;
};

// Soft particles — fades SPARK quads near scene geometry using prepass depth.
class SoftParticleCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float softDistance = 0.5f;   // world units over which the fade ramps
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override
    {
        int texSlot = 0, prepassSlot = 14;
        services->setPixelShaderConstant("tDiffuse",  &texSlot,      1);
        services->setPixelShaderConstant("tPrepass",  &prepassSlot,  1);
        services->setPixelShaderConstant("uSoftDist", &softDistance, 1);
    }
};

// SSAO generation — hemisphere sampling against the prepass buffer (half res).
class SSAOGenCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    float radius    = 1.0f;   // world-space hemisphere radius
    float intensity = 1.0f;   // occlusion strength
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Depth-aware 4x4 blur over the raw AO buffer (matches ssao_gen's 4x4 rotation pattern).
class SSAOBlurCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

// Multiplies blurred AO (raw unit 13) onto the scene — first chain pass.
class SSAOApplyCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override
    {
        int sceneSlot = 0, aoSlot = 13;
        services->setPixelShaderConstant("tScene", &sceneSlot, 1);
        services->setPixelShaderConstant("tAO",    &aoSlot,    1);
    }
};

// Samples an 8x8 grid of the scene and writes log-average luminance to a 1x1 RTT.
class LumMeasureCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override
    {
        int slot = 0;
        services->setPixelShaderConstant("tScene", &slot, 1);
    }
};

class ClusteredLightManager;
class DecalManager;
class SceneOcclusion;

class RenderManager
{
public:
    RenderManager& operator =(const RenderManager&) = delete;

    RenderManager(const std::string& name = std::string(), const std::string& args = std::string());
    ~RenderManager();

	static void destroy() {
		delete s_Instance;
		s_Instance = nullptr;
	}

	void getResolutionFromMode(int aspect, int mode, int& width, int& height);
	
    void beginImGui();

    void draw(irr::f32 dt);

    // Buffer management - called by Engine::update() to control when buffers swap
    void swapGameBuffers() { m_renderBufferIndex = 1 - m_renderBufferIndex; }
    void clearGameWriteBuffer()
    {
        int writeBuffer = 1 - m_renderBufferIndex;
        m_textRenderableList[writeBuffer].clear();
        m_imageRenderableList[writeBuffer].clear();
        m_lineRenderableList[writeBuffer].clear();
        m_rectangleRenderableList[writeBuffer].clear();
    }
    // Called before EVERY simulation step. 2D HUD submissions are state, redrawn
    // each step, so the latest step must replace the earlier ones rather than
    // add to them: on a frame that ran 2+ steps (catch-up, or timescale
    // substeps) every translucent overlay used to be queued once per step and
    // stacked into a brighter flash. 3D lines are deliberately left alone —
    // a one-shot debug line drawn in an earlier step must still reach the frame.
    void clearGame2DWriteBuffer()
    {
        int writeBuffer = 1 - m_renderBufferIndex;
        m_textRenderableList[writeBuffer].clear();
        m_imageRenderableList[writeBuffer].clear();
        m_rectangleRenderableList[writeBuffer].clear();
    }

    void onWindowResizeEvent();

    void createShaderMaterial(
        std::string name, std::string fragment, std::string vertex,
        irr::video::E_MATERIAL_TYPE materialType = irr::video::EMT_SOLID,
        irr::video::E_PIXEL_SHADER_TYPE psVersion = irr::video::EPST_PS_2_0,
        irr::video::E_VERTEX_SHADER_TYPE vsVersion = irr::video::EVST_VS_2_0,
        float alphaCutoff = 0.0f);

    void createDefaultShaders();

	// Gather up to maxLights closest lights to objectWorldPos from the active scene.
	// Lights inside the camera frustum are prioritized to reduce camera-rotation pop-in.
	static std::vector<LightUploadData> gatherClosestLights(
		irr::video::IVideoDriver* driver,
		irr::scene::ISceneManager* sceneManager,
		const irr::core::vector3df& objectWorldPos,
		int maxLights);

    // True once (then cleared) after the OS window's close button or ALT+F4 was
    // pressed. The WM_CLOSE itself is swallowed, so the app owns the decision to
    // actually quit — Engine::update() forwards this to Engine::requestQuit().
    bool consumeWindowCloseRequest();

    irr::IrrlichtDevice*                 device()             const { return m_device; }
    irr::video::IVideoDriver*            driver()             const { return m_driver; }
    irr::scene::ISceneManager*           sceneManager()       const { return m_sceneManager; }
    irr::video::IGPUProgrammingServices* gpu()                const { return m_gpu; }
    irr::gui::IGUIEnvironment*           gui()                const { return m_gui; }
    ShaderConstantSetCallBack*           mainShaderCallback()  const { return m_shaderConstantCallBack; }
    BarrelHeatShaderCallback*            barrelHeatCallback()  const { return m_barrelHeatCallback; }
    TerrainShaderCallback*               terrainCallback()     const { return m_terrainCallback; }
    SkinShaderCallback*                  skinCallback()        const { return m_skinCallback; }
    SignTextShaderCallback*              signTextCallback()    const { return m_signTextCallback; }
    HairShaderCallback*                  hairCallback()        const { return m_hairCallback; }
    // The fringe pass runs on its OWN callback instance. Anything set per
    // instance — the debug tint above all — has to be set on both or the two
    // passes silently disagree.
    HairShaderCallback*                  hairBlendCallback()   const { return m_hairBlendCallback; }
    FoliageShaderCallback*               foliageCallback()     const { return m_foliageCallback; }
	irr::scene::IMeshManipulator*        manipulator()  const { return m_manipulator; }
	IrrAssimp*                           assimp()       const { return m_assimpLoader; }
	GltfImport*                          gltf()         const { return m_gltfLoader; }

    // What our textures cost on the GPU. The driver-reported figures come from
    // GL_NVX_gpu_memory_info or GL_ATI_meminfo and cover the whole adapter
    // (back buffers, VBOs and other processes included); the texture totals are
    // ours alone, summed from the driver's texture cache. Both are worth having:
    // the first says how close the card is to full, the second how much of that
    // we put there. -1 means the card exposes neither extension (Intel does not).
    struct VramStats
    {
        irr::u32 textureCount = 0;   // cache entries that are not render targets
        irr::u64 textureBytes = 0;   // their footprint, mip chains included
        irr::u32 targetCount  = 0;   // render targets (shadow atlas, bloom, RTT panels)
        irr::u64 targetBytes  = 0;
        irr::s32 gpuTotalKB   = -1;  // dedicated video memory on the adapter
        irr::s32 gpuFreeKB    = -1;  // still unallocated, as the driver sees it
    };

    // Cached and refreshed on an interval -- walking the texture cache and
    // round-tripping to the driver every frame would cost more than the number
    // is worth. Safe to call from UI code once a frame.
    const VramStats& vramStats();

    // Texture quality. Irrlicht clamps every texture to Driver->MaxTextureSize
    // at upload time, preserving aspect ratio (COpenGLTexture::getImageValues,
    // then copyToScaling), so lowering that one value downsizes the whole
    // content set with no per-asset work and no change to any call site. Render
    // targets are NOT affected: COpenGLFBOTexture sets ImageSize directly and
    // never consults the cap, so the shadow atlas and bloom chain keep their
    // resolution. Only textures uploaded AFTER the change are affected, which is
    // why the menu says it applies on restart.
    enum TextureQuality { TQ_FULL = 0, TQ_HIGH, TQ_MEDIUM, TQ_LOW, TQ_COUNT };

    static int         textureQualityCap(int quality);    // pixels; 0 = hardware max
    static const char* textureQualityName(int quality);
    void               applyTextureQuality(int quality);

    // What the card actually reported, before any cap was applied. Zero until
    // the first applyTextureQuality(); the live cap is the driver's own
    // MaxTextureSize, which this is the ceiling for.
    irr::u32 hardwareMaxTextureSize() const { return m_hwMaxTextureSize; }

    // Turn the cap off and on again without changing the configured quality.
    void setTextureCapEnabled(bool enabled);

    // Some atlases are addressed in PIXELS, not normalised UVs: bitmap font
    // glyph cells (BitmapFont.cpp builds rects from cellW/cellH) and the HUD's
    // sprite rects. Downscaling one of those leaves every source rect pointing
    // at the wrong region -- the glyphs do not get smaller, they get wrong. Any
    // texture loaded inside this scope bypasses the cap. They are small, so the
    // exemption costs almost nothing.
    struct ScopedUncappedTextures
    {
        ScopedUncappedTextures()  { RenderManager::Get()->setTextureCapEnabled(false); }
        ~ScopedUncappedTextures() { RenderManager::Get()->setTextureCapEnabled(true);  }
        ScopedUncappedTextures(const ScopedUncappedTextures&) = delete;
        ScopedUncappedTextures& operator=(const ScopedUncappedTextures&) = delete;
    };

    // The opposite exemption: clamp uploads HARDER than the configured quality
    // for the duration of a scope. Prop icon baking loads ~500 meshes one after
    // another purely to photograph them at 128px; at full resolution a single
    // three-map PBR prop costs ~67 MB of VRAM (2048^2 x 3, ALWAYS_32_BIT + mips)
    // and the texture cache is keyed per FILE, so nothing is shared between them.
    // Capping to 256 makes that ~1 MB with no visible difference in the icon.
    void setTextureCapOverride(int px);

    struct ScopedTextureSizeCap
    {
        explicit ScopedTextureSizeCap(int px) { RenderManager::Get()->setTextureCapOverride(px); }
        ~ScopedTextureSizeCap()               { RenderManager::Get()->setTextureCapEnabled(true); }
        ScopedTextureSizeCap(const ScopedTextureSizeCap&) = delete;
        ScopedTextureSizeCap& operator=(const ScopedTextureSizeCap&) = delete;
    };

	// Which backend handles glTF (.glb/.gltf).  Ignored for other formats.
	enum class GltfBackend
	{
		Fast,   // fastgltf, falling back to Assimp if it rejects the file
		Assimp  // skip fastgltf entirely — diagnostic escape hatch only.  The
		        // bad_alloc that once forced this on the weapons was a v141
		        // miscompile of fastgltf's clz(), fixed 2026-07-28; nothing
		        // needs it now.  Both backends emit 30 fps frames, so clip
		        // ranges are identical either way.
	};

	// Load a mesh by path, routing on file extension to the right backend:
	// fbx -> Assimp, glb/gltf -> per gltfBackend, everything else -> Irrlicht's
	// own loaders.  ALWAYS use this instead of calling sceneManager()->getMesh()
	// directly — the scene manager has no glTF or FBX loader registered, so a
	// direct call silently returns nullptr for those formats.  Results are
	// cached by the backends (keyed on path, shared across backends), same as
	// getMesh() — so whichever backend loads a given path first wins.
	irr::scene::IAnimatedMesh* loadMesh(const std::string& path,
	                                    GltfBackend gltfBackend = GltfBackend::Fast) const;

    void setAmbientLight(irr::video::SColor color = irr::video::SColor(255, 255, 255, 255)) const { m_sceneManager->setAmbientLight(color); }

    void initDefaultSkyDome(std::string texture = "content/texture/color/black.png");
    void removeDefaultSkyDome();
    void swapSkyDomeTexture(std::string texture = "content/texture/color/black.png");
    std::string getCurrentSkydomeTexture() const { return m_currentSkydomeTexture; }
    std::string getCurrentEnvMapTexture() const { return m_currentEnvMapTexture; }

    // Set an equirectangular (lat-long) texture as the ambient specular environment map.
    // All phong_perpixel and barrel_heat surfaces will reflect it based on their metallic/roughness.
    // Pass an empty string to disable.
    void setEnvMap(const std::string& texturePath);
    void clearEnvMap();

    irr::scene::ISceneNode *getNodeFromCursorPosition(irr::scene::ICameraSceneNode *camera = nullptr);
    irr::scene::ISceneNode *getNodeFromCursorPosition(irr::core::vector3df& outHit, irr::scene::ICameraSceneNode *camera = nullptr);
    irr::core::vector3df getPoint3DFromCursorPosition(irr::scene::ICameraSceneNode *camera = nullptr);

    // Ray-explicit overloads. The cursor-based versions above build their ray from
    // ISceneCollisionManager, which normalises against the driver viewport and assumes
    // the 3D view covers the window — false in the editor, where the view is a dock
    // panel. Editor callers build the ray via EditorViewport and pass it here.
    irr::scene::ISceneNode *getNodeFromRay(const irr::core::line3df& ray);
    irr::scene::ISceneNode *getNodeFromRay(const irr::core::line3df& ray, irr::core::vector3df& outHit);
    // Same, keeping the triangle that was hit (its normal is what a surface-click tool wants).
    irr::scene::ISceneNode *getNodeFromRay(const irr::core::line3df& ray, irr::core::vector3df& outHit, irr::core::triangle3df& outTriangle);
    irr::core::vector3df getPoint3DFromRay(const irr::core::line3df& ray);

    irr::scene::ISceneNode* getNodeFromRaycast(irr::core::vector3df start, irr::core::vector3df end);
    irr::scene::ISceneNode* getNodeFromRaycast(irr::core::vector3df start, irr::core::vector3df end, irr::core::vector3df& outHit);
    irr::scene::ISceneNode* getNodeFromRaycast(irr::core::vector3df start, irr::core::vector3df end, irr::core::vector3df& outHit, irr::s32 idBitMask);

    float getRaycastLength(irr::core::vector3df startpoint, RaycastResultData& data) const { return hypot(hypot(startpoint.X - data.point.X, startpoint.Y - data.point.Y), startpoint.Z - data.point.Z); }

    // Resolves which mesh buffer of `node` owns `tri` (as returned by
    // ISceneCollisionManager) and reports its diffuse texture. Nodes queried
    // repeatedly get an exact hash index built lazily, so this is cheap enough to
    // call many times per frame; see the implementation comment for why the match
    // must happen in world space.
    bool getNodeTriangleTextureName(irr::scene::ISceneNode* node, const irr::core::triangle3df& tri, std::string& texname);

    // Allocation-free form for callers that only want the managed material
    // (footsteps, impact effects). Prefer this on hot paths — it constructs no
    // std::string and memoises the texture -> material mapping.
    bool getNodeTriangleMaterial(irr::scene::ISceneNode* node, const irr::core::triangle3df& tri, E_MANAGED_MATERIAL& outMaterial);

    std::string getMeshMaterialFromRay(irr::core::vector3df start, irr::core::vector3df end);
    std::string getMeshMaterialFromCameraRay(irr::scene::ICameraSceneNode *camera = nullptr);

    // Triangle-lookup cache maintenance. The cache validates itself against the
    // live mesh on every lookup; these exist for teardown paths that destroy and
    // immediately recreate nodes, where an address can be recycled.
    static void clearTriangleTextureCache();
    static void forgetNodeTriangleCache(const irr::scene::ISceneNode* node);

    // Diagnostics behind the `surfacelookup_stats` console command.
    static std::string getTriangleLookupStats();
    static void        resetTriangleLookupStats();

    // Casts a ray and returns the first hit. Automatically skips the player hitbox when the ray
    // originates inside it (weapons/projectiles/shells fired by the player) so they cannot
    // self-damage or bounce off their own hitbox. Hits on the hitbox from outside are unaffected.
    RaycastResultData raycastWorldPosition(irr::core::vector3df start, irr::core::vector3df end, bool excludeDebugNodes = false);

    // True when the node is non-entity world geometry — a CSG brush chunk or a
    // static prop. Their nodes carry no ECS id (getID() == -1), so weapon and
    // projectile hit-resolution must treat them as solid static surfaces
    // instead of resolving them to an entity.
    static bool isWorldGeometryNode(irr::scene::ISceneNode* node);

	static bool getAABBIntersection(irr::scene::ISceneNode* n1, irr::scene::ISceneNode* n2) { return n1->getTransformedBoundingBox().intersectsWithBox(n2->getTransformedBoundingBox()); }
	static bool calculate_bbox_collision(irr::scene::IAnimatedMeshSceneNode* sn1, irr::scene::IAnimatedMeshSceneNode* sn2) { return sn1->getTransformedBoundingBox().intersectsWithBox(sn2->getTransformedBoundingBox()); }

    void setNodeMesh(irr::scene::IAnimatedMesh* trimesh, irr::scene::IAnimatedMeshSceneNode* node, std::string file);

    void setPreviewScene(irr::scene::ISceneManager* sm, irr::video::ITexture* rtt);
    void clearPreviewScene();

    // Prop icon bake — a SECOND, independent preview slot. Kept separate from
    // the one above so baking icons never fights the Entity Builder or Particle
    // Designer for m_previewSM (both can be open while the spawn menu bakes).
    // Uses a fixed, camera-relative light rig so an icon never depends on what
    // is near the world origin in whatever map happens to be open.
    //
    // The scene is drawn TWICE, over black and over white, because the icon's
    // cut-out cannot be taken from the shader's alpha: gl_FragColor.a is
    // texColor.a, and plenty of base-colour maps carry an alpha channel that
    // means nothing (foetus_in_jar's jar is alpha-0 everywhere). Differencing
    // the two gives an exact matte, and gives partial coverage for genuinely
    // blended surfaces instead of losing them. PropIconCache composites them.
    void setIconScene(irr::scene::ISceneManager* sm,
                      irr::video::ITexture* rttBlack,
                      irr::video::ITexture* rttWhite);
    void clearIconScene();
    // Bumped once per icon pass. PropIconCache arms a bake, remembers this
    // value, and only reads the RTT back once it has moved -- which makes the
    // readback correct whichever order the engine loop builds UI and draws in.
    unsigned int iconRenderCount() const { return m_iconRenderCount; }
    bool isRenderingIcon() const { return m_renderingIcon; }
    // Camera distance of the bake currently armed, so the icon light rig can
    // scale with it (the rig lives in view space, see RenderManager.cpp).
    void setIconRigDistance(float d);

    // A small 3D scene the game lays over the finished frame (the lock of the
    // lockpicking minigame). Drawn once per frame into 'rtt', cleared to
    // transparent, before anything else; whoever set it then draws 'rtt' with
    // ImGui. In its own slot because the two above belong to the editor, which
    // can have them in use while the game is being played inside it.
    void setOverlayScene(irr::scene::ISceneManager* sm, irr::video::ITexture* rtt)
    {
        m_overlaySM  = sm;
        m_overlayRTT = rtt;
    }
    void clearOverlayScene() { setOverlayScene(nullptr, nullptr); }

    void setPreviewParticle(irr::scene::ISceneNode* node) { m_previewParticle = node; }
    void clearPreviewParticle()                           { m_previewParticle = nullptr; }

    irr::core::vector3df getBoneLocalPosition(irr::scene::IAnimatedMeshSceneNode *mesh, int bone);
    irr::core::vector3df getBoneWorldPosition(irr::scene::IAnimatedMeshSceneNode *mesh, int bone);
    irr::core::vector3df getBoneLocalPosition(irr::scene::IAnimatedMeshSceneNode *mesh, std::string bone);
    irr::core::vector3df getBoneWorldPosition(irr::scene::IAnimatedMeshSceneNode *mesh, std::string bone);

	AnimatedSprite getAnimatedSprite(const std::string& name) { return m_AnimatedSpriteLoader.getAnimatedSprite(name); }

    void renderLine3D(const Line3D& line) { m_lineRenderableList[1 - m_renderBufferIndex].emplace_back(line); }

    void renderBox3D(const irr::core::aabbox3df& box, irr::video::SColor color)
    {
        using irr::core::vector3df;
        using irr::core::line3df;
        const vector3df& mn = box.MinEdge;
        const vector3df& mx = box.MaxEdge;
        auto& buf = m_lineRenderableList[1 - m_renderBufferIndex];
        // bottom face
        buf.emplace_back(Line3D(line3df({mn.X,mn.Y,mn.Z},{mx.X,mn.Y,mn.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mn.Y,mn.Z},{mx.X,mn.Y,mx.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mn.Y,mx.Z},{mn.X,mn.Y,mx.Z}), color));
        buf.emplace_back(Line3D(line3df({mn.X,mn.Y,mx.Z},{mn.X,mn.Y,mn.Z}), color));
        // top face
        buf.emplace_back(Line3D(line3df({mn.X,mx.Y,mn.Z},{mx.X,mx.Y,mn.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mx.Y,mn.Z},{mx.X,mx.Y,mx.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mx.Y,mx.Z},{mn.X,mx.Y,mx.Z}), color));
        buf.emplace_back(Line3D(line3df({mn.X,mx.Y,mx.Z},{mn.X,mx.Y,mn.Z}), color));
        // verticals
        buf.emplace_back(Line3D(line3df({mn.X,mn.Y,mn.Z},{mn.X,mx.Y,mn.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mn.Y,mn.Z},{mx.X,mx.Y,mn.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mn.Y,mx.Z},{mx.X,mx.Y,mx.Z}), color));
        buf.emplace_back(Line3D(line3df({mn.X,mn.Y,mx.Z},{mn.X,mx.Y,mx.Z}), color));
    }

    // Call from updateUI() — renders this frame, not subject to double-buffer swap timing
    void renderBox3DOverlay(const irr::core::aabbox3df& box, irr::video::SColor color)
    {
        using irr::core::vector3df;
        using irr::core::line3df;
        const vector3df& mn = box.MinEdge;
        const vector3df& mx = box.MaxEdge;
        auto& buf = m_overlayLineList;
        buf.emplace_back(Line3D(line3df({mn.X,mn.Y,mn.Z},{mx.X,mn.Y,mn.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mn.Y,mn.Z},{mx.X,mn.Y,mx.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mn.Y,mx.Z},{mn.X,mn.Y,mx.Z}), color));
        buf.emplace_back(Line3D(line3df({mn.X,mn.Y,mx.Z},{mn.X,mn.Y,mn.Z}), color));
        buf.emplace_back(Line3D(line3df({mn.X,mx.Y,mn.Z},{mx.X,mx.Y,mn.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mx.Y,mn.Z},{mx.X,mx.Y,mx.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mx.Y,mx.Z},{mn.X,mx.Y,mx.Z}), color));
        buf.emplace_back(Line3D(line3df({mn.X,mx.Y,mx.Z},{mn.X,mx.Y,mn.Z}), color));
        buf.emplace_back(Line3D(line3df({mn.X,mn.Y,mn.Z},{mn.X,mx.Y,mn.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mn.Y,mn.Z},{mx.X,mx.Y,mn.Z}), color));
        buf.emplace_back(Line3D(line3df({mx.X,mn.Y,mx.Z},{mx.X,mx.Y,mx.Z}), color));
        buf.emplace_back(Line3D(line3df({mn.X,mn.Y,mx.Z},{mn.X,mx.Y,mx.Z}), color));
    }

    // Call from updateUI() — same-frame rendering, not subject to double-buffer timing
    void renderLine3DOverlay(const Line3D& line)
    {
        m_overlayLineList.emplace_back(line);
    }

    // Same as renderLine3DOverlay but drawn with the depth test disabled, so
    // the line is always visible on top of scene geometry (editor gizmo cues
    // like the sculpt cursor that must not hide behind bulged surfaces).
    void renderLine3DOverlayOnTop(const Line3D& line)
    {
        m_overlayLineListOnTop.emplace_back(line);
    }

    void renderText2D(
        irr::core::stringw text,
        irr::gui::IGUIFont* font = g_DefaultTextRenderableFontSm,
        irr::core::rect<irr::s32> position = irr::core::rect<irr::s32>(0, 0, 0, 0),
        irr::video::SColor color = irr::video::SColor(255, 255, 255, 255),
        bool hcenter = false,
        bool vcenter = false) { m_textRenderableList[1 - m_renderBufferIndex].emplace_back(Text2D(font, text, position, color, hcenter, vcenter)); }
    void renderText2D(
        irr::core::stringw text,
        TEXT_DEFAULT_FONT font,
        irr::core::rect<irr::s32> position = irr::core::rect<irr::s32>(0, 0, 0, 0),
        irr::video::SColor color = irr::video::SColor(255, 255, 255, 255),
        bool hcenter = false,
        bool vcenter = false);

	void renderText2D(
		irr::core::stringw text,
		irr::gui::IGUIFont* font = g_DefaultTextRenderableFontSm,
		irr::core::vector2di position = irr::core::vector2di(0, 0),
		irr::video::SColor color = irr::video::SColor(255, 255, 255, 255),
		bool hcenter = false,
		bool vcenter = false) {
		m_textRenderableList[1 - m_renderBufferIndex].emplace_back(Text2D(font, text, irr::core::rect<irr::s32>(position.X, position.Y, 0, 0), color, hcenter, vcenter));
	}
	void renderText2D(
		irr::core::stringw text,
		TEXT_DEFAULT_FONT font,
		irr::core::vector2di position = irr::core::vector2di(0, 0),
		irr::video::SColor color = irr::video::SColor(255, 255, 255, 255),
		bool hcenter = false,
		bool vcenter = false);

    void renderImage2D(
        irr::video::ITexture* image,
        irr::core::vector2di position = irr::core::vector2di(0, 0),
        irr::video::SColor color = irr::video::SColor(255, 255, 255, 255),
        bool use_alpha = true,
        bool use_center = false) { m_imageRenderableList[1 - m_renderBufferIndex].emplace_back(Image2D(image, position, color, use_alpha, use_center)); }

    void renderImage2DScaled(
        irr::video::ITexture* image,
        irr::core::rect<irr::s32> destRect,
        irr::video::SColor color = irr::video::SColor(255, 255, 255, 255),
        bool use_alpha = true) { m_imageRenderableList[1 - m_renderBufferIndex].emplace_back(Image2D(image, destRect, color, use_alpha)); }

    // Draws srcRect of the texture (in texels) scaled into destRect. 2D draws
    // filter bilinearly and wrap, so atlas cells need a transparent gutter.
    void renderImage2DRegion(
        irr::video::ITexture* image,
        irr::core::rect<irr::s32> destRect,
        irr::core::rect<irr::s32> srcRect,
        irr::video::SColor color = irr::video::SColor(255, 255, 255, 255),
        bool use_alpha = true) { m_imageRenderableList[1 - m_renderBufferIndex].emplace_back(Image2D(image, destRect, srcRect, color, use_alpha)); }

    void renderRectangle2D(
        irr::core::rect<irr::s32> position,
        irr::video::SColor color = irr::video::SColor(255, 255, 255, 255)) { m_rectangleRenderableList[1 - m_renderBufferIndex].emplace_back(Rectangle2D(position, color)); }

    static irr::core::vector3df GetInVector(irr::scene::ISceneNode* node);
    static irr::core::vector3df GetLeftVector(irr::scene::ISceneNode* node);
    static irr::core::vector3df GetUpVector(irr::scene::ISceneNode* node);

    RenderConfiguration getConfiguration() const { return m_configuration; }
	void saveConfiguration(RenderConfiguration& configuration);

    static RenderManager* Get() { return s_Instance; }

    void registerViewmodelNode(irr::scene::ISceneNode* node)   { m_viewmodelNodes.push_back(node); }
    void unregisterViewmodelNode(irr::scene::ISceneNode* node)
    {
        auto it = std::find(m_viewmodelNodes.begin(), m_viewmodelNodes.end(), node);
        if (it != m_viewmodelNodes.end()) m_viewmodelNodes.erase(it);
    }

    // Nodes registered here are hidden during the main scene pass so they are
    // excluded from bloom/tonemap, then drawn directly to the backbuffer after
    // the post-process chain. Use this for debug meshes and debug billboards.
    void registerDebugNode(irr::scene::ISceneNode* node)   { m_debugNodes.push_back(node); }
    void unregisterDebugNode(irr::scene::ISceneNode* node)
    {
        auto it = std::find(m_debugNodes.begin(), m_debugNodes.end(), node);
        if (it != m_debugNodes.end()) m_debugNodes.erase(it);
    }

    // 3D skybox (Source-style): nodes registered here are the tagged miniature.
    // They are hidden during the shadow/main/pre passes and instead rendered in
    // drawSkyboxPass() from a parallax-scaled sky camera, then depth-cleared so
    // the real world composites on top. The anchor + scale come from an
    // MT_SKY_CAMERA marker, fed in each frame via setSkyCamera(). Always
    // unregister a node before removing it to avoid a dangling pointer.
    void registerSkyboxNode(irr::scene::ISceneNode* node)
    {
        if (std::find(m_skyboxNodes.begin(), m_skyboxNodes.end(), node) == m_skyboxNodes.end())
            m_skyboxNodes.push_back(node);
    }
    void unregisterSkyboxNode(irr::scene::ISceneNode* node)
    {
        auto it = std::find(m_skyboxNodes.begin(), m_skyboxNodes.end(), node);
        if (it != m_skyboxNodes.end()) m_skyboxNodes.erase(it);
    }
    void setSkyCamera(const irr::core::vector3df& anchor, float scale, bool enabled)
    {
        m_skyAnchor    = anchor;
        m_skyScale     = (scale > 0.0001f) ? scale : 1.0f;
        m_sky3dEnabled = enabled;
    }
    bool isSky3dEnabled() const { return m_sky3dEnabled; }
    const irr::core::vector3df& skyAnchor() const { return m_skyAnchor; }
    float skyScale() const { return m_skyScale; }

    // --- Render-pass bisect switches (console: r_prepass / r_decals / r_transparent) ---
    // Debug only. Each skips a whole pass so a visual artifact can be attributed
    // to it without a rebuild. All default to on.
    void setPrePassEnabled(bool e)     { m_prePassEnabled = e; }
    bool isPrePassEnabled() const      { return m_prePassEnabled; }
    // Blit the raw prepass RTT over the finished frame (rgb = view-space normal,
    // alpha = linear view depth) so its contents can be inspected directly.
    void setShowPrePass(bool e)        { m_showPrePass = e; }
    bool isShowPrePass() const         { return m_showPrePass; }

    // --- Water refraction (console: r_water_refract) ---
    // Off makes water fall back to plain alpha blending, which is also what
    // happens automatically when the GL copy path is unavailable.
    void setWaterRefractEnabled(bool e) { m_waterRefractEnabled = e; }
    bool isWaterRefractEnabled() const  { return m_waterRefractEnabled; }
    // True only for the transparent pass that captured the copy.
    // WaterShaderCallback reads this to pick its path. Preview render targets
    // never get a capture, so they must never be told they have one.
    bool isRefractionCaptured() const   { return m_refractionCaptured && !m_renderingPreview; }

    // --- Water currents ---
    // The surface scrolls by the distance each body of water has flowed. That is
    // accumulated here rather than computed as velocity * time, which would make
    // the whole surface jump whenever a script changed the speed.
    void setWaterCurrent(irr::u32 id, const irr::core::vector3df& velocity);
    void removeWaterCurrent(irr::u32 id) { m_waterCurrents.erase(id); }
    // World X/Z distance flowed; zero for an id with no current. normalTiling
    // wraps it where the normal map repeats, 0 = do not wrap.
    irr::core::vector2df waterCurrentOffset(irr::u32 id, float normalTiling) const;

    // --- Underwater camera effect (console: r_underwater) ---
    // GameplaySystem clears and refills the volume list every logic tick. The
    // renderer decides submersion itself, once per RENDERED frame, from the
    // camera it is actually drawing with — never from a gameplay flag, which
    // runs 0..N times a frame and lags the camera by a frame.
    void clearWaterVolumes()                  { m_waterVolumes.clear(); }
    void addWaterVolume(const WaterVolume& v) { m_waterVolumes.push_back(v); }
    void setUnderwaterEnabled(bool e)         { m_underwaterEnabled = e; }
    bool isUnderwaterEnabled() const          { return m_underwaterEnabled; }
    // True when this frame's near plane touched a water volume.
    bool isCameraUnderwater() const           { return m_underwaterActive; }
    UnderwaterCallback* underwaterCallback() const { return m_underwaterCallback; }
    // Reads the atlas back and reports whether it holds depth or a shaded
    // render; also writes shadow_atlas_dump.png. See the definition.
    void dumpShadowAtlas();

    void setShowShadowAtlas(bool e)    { m_showShadowAtlas = e; }
    bool isShowShadowAtlas() const     { return m_showShadowAtlas; }
    void setDecalsEnabled(bool e)      { m_decalsEnabled = e; }
    bool isDecalsEnabled() const       { return m_decalsEnabled; }
    void setTransparentEnabled(bool e) { m_transparentEnabled = e; }
    bool isTransparentEnabled() const  { return m_transparentEnabled; }


    // Additive/transparent effect nodes (muzzle flashes, particle systems) that were
    // tuned for LDR. Like debug nodes they are excluded from the HDR scene capture and
    // composited onto the tonemapped backbuffer, preserving their intended appearance.
    void registerLDREffectNode(irr::scene::ISceneNode* node)   { m_ldrEffectNodes.push_back(node); }
    void unregisterLDREffectNode(irr::scene::ISceneNode* node)
    {
        auto it = std::find(m_ldrEffectNodes.begin(), m_ldrEffectNodes.end(), node);
        if (it != m_ldrEffectNodes.end()) m_ldrEffectNodes.erase(it);
    }

    // Scene-teardown safety net: drops all viewmodel/LDR-effect registrations.
    // Called from Engine::closeScene() after entities are killed — any entry
    // still present at that point references a node that is being (or has been)
    // deleted with the scene, and dereferencing it in the render loop crashes.
    // Owners that survive teardown must re-register on their next init.
    void clearEffectNodeRegistrations()
    {
        m_viewmodelNodes.clear();
        m_ldrEffectNodes.clear();
    }

    void registerPostProcessPass(PostProcessPass pass) { m_postProcessPasses.push_back(std::move(pass)); }
    // Read-only view of the chain, for the console's r_pass bisect command.
    const std::vector<PostProcessPass>& postProcessPasses() const { return m_postProcessPasses; }
    void setPostProcessPassEnabled(const std::string& name, bool enabled)
    {
        for (auto& pass : m_postProcessPasses)
            if (pass.name == name) { pass.enabled = enabled; return; }
    }
    bool getPostProcessPassEnabled(const std::string& name) const
    {
        for (const auto& pass : m_postProcessPasses)
            if (pass.name == name) return pass.enabled;
        return false;
    }
    void setBloomEnabled(bool enabled)
    {
        setPostProcessPassEnabled("bloom_bright",    enabled);
        setPostProcessPassEnabled("bloom_blur_h",    enabled);
        setPostProcessPassEnabled("bloom_blur_v",    enabled);
        setPostProcessPassEnabled("bloom_composite", enabled);
    }
    BloomBrightCallback*    bloomBrightCallback()    const { return m_bloomBrightCallback; }
    BloomCompositeCallback* bloomCompositeCallback() const { return m_bloomCompositeCallback; }
    TonemapCallback*        tonemapCallback()        const { return m_tonemapCallback; }
    SharpenCallback*        sharpenCallback()        const { return m_sharpenCallback; }
    PixelateCallback*       pixelateCallback()       const { return m_pixelateCallback; }
    ScopeCallback*          scopeCallback()          const { return m_scopeCallback; }
    ColorGradeCallback*     colorGradeCallback()     const { return m_colorGradeCallback; }
    PosterizeCallback*      posterizeCallback()      const { return m_posterizeCallback; }
    FilmGrainCallback*      filmGrainCallback()      const { return m_filmGrainCallback; }
    RadiationCallback*      radiationCallback()      const { return m_radiationCallback; }

    void setTonemapEnabled(bool enabled)     { setPostProcessPassEnabled("tonemap",     enabled); }
    void setSharpenEnabled(bool enabled)     { setPostProcessPassEnabled("sharpen",     enabled); }
    void setPixelateEnabled(bool enabled)    { setPostProcessPassEnabled("pixelate",    enabled); }
    void setScopeEnabled(bool enabled)       { setPostProcessPassEnabled("scope",       enabled); }
    void setColorGradeEnabled(bool enabled)  { setPostProcessPassEnabled("colorgrade",  enabled); }
    void setPosterizeEnabled(bool enabled)   { setPostProcessPassEnabled("posterize",   enabled); }
    void setFilmGrainEnabled(bool enabled)   { setPostProcessPassEnabled("filmgrain",   enabled); }
    void setRadiationEnabled(bool enabled)   { setPostProcessPassEnabled("radiation",   enabled); }

    bool isPixelateEnabled()   const { return getPostProcessPassEnabled("pixelate");   }
    bool isColorGradeEnabled() const { return getPostProcessPassEnabled("colorgrade"); }
    bool isPosterizeEnabled()  const { return getPostProcessPassEnabled("posterize");  }
    bool isFilmGrainEnabled()  const { return getPostProcessPassEnabled("filmgrain");  }

    // Shadow mapping — atlas of up to 4 spotlight shadow maps (one quadrant
    // each); casters are assigned per frame by ClusteredLightManager.
    void  setShadowBias(float b)     { m_shadowBias = b; }
    float getShadowBias()    const   { return m_shadowBias; }

    // Nodes that must never cast a shadow, for systems that own generated
    // geometry the prop checkbox cannot reach (sign text). Unlike PropManager's
    // per-prop flag, which is collected fresh every shadow pass, this registry
    // PERSISTS, so an owner should unregister before its node is destroyed
    // (SignSystem does it in onEntityRemoved). A missed one is untidy rather
    // than dangerous: the set is only ever tested with count(), never
    // dereferenced, so a stale address at worst spares an unrelated node that
    // later reuses it from casting.
    void registerNonShadowCaster(irr::scene::ISceneNode* node);
    void unregisterNonShadowCaster(irr::scene::ISceneNode* node);
    bool  hasShadowLight()   const   { return m_shadowCount > 0; }
    irr::video::ITexture* getShadowMapRTT()       const { return m_shadowMapRTT; }

    // --- Editor viewport panel ---------------------------------------------
    // Resolution the 3D scene is actually rendered at: the window in game mode, the
    // viewport panel in editor mode. Post-process callbacks must size their kernels
    // off this, NOT off driver()->getScreenSize().
    irr::core::dimension2du renderSize() const
    {
        return (m_renderSize.Width > 0 && m_renderSize.Height > 0)
            ? m_renderSize
            : m_driver->getScreenSize();
    }

    // Enables the render-to-panel path. The editor turns this on once the viewport
    // window exists; leaving it off keeps the legacy fullscreen behaviour.
    void useViewportPanel(bool enable) { m_useViewportPanel = enable; }

    // True when the multi-viewport backends are installed for this session. Whether
    // panels can actually be torn out right now additionally depends on the runtime
    // editor mode — beginImGui() maintains ImGuiConfigFlags_ViewportsEnable from it,
    // because play-in-editor must not spawn platform windows.
    bool viewportsEnabled() const { return m_viewportsEnabled; }

    // Native handle of the main window (HWND), for the few places that need to convert
    // between client and desktop coordinates. void* so callers need not include windows.h.
    void* mainWindowHandle() const { return m_mainHwnd; }

    // Editor pushes the viewport panel size in each frame (during ImGui submission,
    // which runs before draw()). Kept as a plain setter so RenderManager has no
    // dependency on editor headers.
    void setViewportPanelSize(const irr::core::dimension2du& size) { m_requestedRenderSize = size; }
    bool usingViewportPanel() const    { return m_useViewportPanel; }

    // GL texture name of the viewport colour target, for ImGui::Image. 0 until the
    // first frame has been copied. Note Irrlicht RTTs are stored bottom-up, so draw
    // it with uv0=(0,1), uv1=(1,0).
    unsigned int viewportGLTexture() const;

    // Clustered forward lighting — per-frame light/froxel textures replacing the
    // per-draw-call gatherClosestLights path. Null until the constructor runs.
    ClusteredLightManager* clusteredLights() const { return m_clusteredLights; }
    // Screen-space decals (bullet holes, scorch marks) — spawn from game code.
    DecalManager* decals() const { return m_decalManager; }
    // Skips nodes hidden behind brush walls. Never null.
    SceneOcclusion* occlusion() const { return m_occlusion; }
    // Next frame, draw the pre-pass with and without occlusion culling and log how
    // many pixels differ (r_occlusion check).
    void requestOcclusionCheck() { m_occlusionCheck = true; }

    // Live value of RenderConfiguration::propCullDistance; the menu saves it.
    void  setPropCullDistance(float d) { m_configuration.propCullDistance = d > 0.0f ? d : 0.0f; }
    float propCullDistance() const     { return m_configuration.propCullDistance; }
    // True while the Entity Builder / Particle Designer preview scene renders;
    // the preview uses its own camera + lights, so shaders fall back to the
    // legacy 8-light path for those draws.
    bool isRenderingPreview() const { return m_renderingPreview; }

    // SSAO — thin depth/normal pre-pass + half-res AO, applied as the first
    // post-process pass. Toggle covers the pre-pass, AO passes, and chain pass.
    void setSSAOEnabled(bool enabled)
    {
        m_ssaoEnabled = enabled;
        setPostProcessPassEnabled("ssao_apply", enabled);
    }
    bool isSSAOEnabled() const { return m_ssaoEnabled; }
    SSAOGenCallback* ssaoGenCallback() const { return m_ssaoGenCallback; }
    SoftParticleCallback* softParticleCallback() const { return m_softParticleCallback; }
    // False when launched with -nosoftparticles: ParticleSystemLoader keeps the
    // original fixed-function particle materials (A/B isolation switch).
    bool softParticleShaderEnabled() const { return m_softParticleShaderEnabled; }

    // Adaptive (auto) exposure — eye-adaptation effect.
    // When enabled, manual tonemapCallback()->exposure is overridden each frame.
    void setAutoExposure(bool enabled)                        { m_autoExposure = enabled; }
    bool getAutoExposure() const                              { return m_autoExposure; }
    void setAdaptSpeed(float brighten, float darken)          { m_adaptSpeedUp = brighten; m_adaptSpeedDown = darken; }
    void setExposureRange(float minExp, float maxExp)         { m_minExposure = minExp; m_maxExposure = maxExp; }
    float getAdaptedExposure() const                          { return m_adaptedExposure; }

private:
    static RenderManager* s_Instance;

	void updateDebugRender();

    // Sorted transparent pass - called from draw() after opaque scene
    void drawTransparentPass();

    // 3D skybox pass — draws the 2D skydome + tagged miniature from the
    // parallax-scaled sky camera, then clears depth so the world draws on top.
    // Called just before drawAll() when m_sky3dEnabled.
    void drawSkyboxPass(bool useClusters);

    bool m_drawDebugStatistics;

    irr::scene::ICameraSceneNode* m_defaultCamera;

    RenderConfiguration m_configuration;

    irr::SIrrlichtCreationParameters m_irrlichtParams;

    irr::IrrlichtDevice* m_device;
    irr::gui::IGUIEnvironment* m_gui;
    irr::video::IVideoDriver* m_driver;
    irr::video::IGPUProgrammingServices* m_gpu;
	irr::scene::IMeshManipulator* m_manipulator;
    irr::scene::ISceneManager* m_sceneManager;

    VramStats m_vramStats;
    irr::u32  m_vramStatsAtMs = 0;   // real-time stamp of the last refresh

    // The card's own limit, read once before any quality cap is applied, so
    // "Full" can be restored exactly rather than guessed at.
    irr::u32  m_hwMaxTextureSize = 0;

    ShaderConstantSetCallBack* m_shaderConstantCallBack;
    AdditiveColorCallback*     m_additiveColorCallback = nullptr;
    WaterShaderCallback*       m_waterCallback;
    BarrelHeatShaderCallback*  m_barrelHeatCallback;
    TerrainShaderCallback*     m_terrainCallback;
    SkinShaderCallback*        m_skinCallback    = nullptr;
    SignTextShaderCallback*    m_signTextCallback = nullptr;
    HairShaderCallback*        m_hairCallback    = nullptr;
    HairShaderCallback*        m_hairBlendCallback = nullptr;
    // Two instances because the discard threshold differs: foliage 0.5, grass 0.4.
    FoliageShaderCallback*     m_foliageCallback = nullptr;
    FoliageShaderCallback*     m_grassCallback   = nullptr;

    // Nodes drawSceneDepth() skips: props with castShadows off. Refilled at the
    // start of every drawShadowPass(); a member only to reuse the allocation.
    std::unordered_set<irr::scene::ISceneNode*> m_nonShadowCasters;

    // Merged into the above at the start of each pass. See
    // registerNonShadowCaster().
    std::unordered_set<irr::scene::ISceneNode*> m_permanentNonShadowCasters;

    // Material type of the blended fringe pass, and the core it pairs with.
    // Cached because drawHairBlendPass() runs per frame over the whole graph.
    irr::s32                   m_hairBlendMat    = -1;
    irr::s32                   m_hairCoreMat     = -1;

    // Pre-integrated subsurface scattering LUT for skin.frag (built by
    // Tools/generate_skin_lut.py). Bound to raw GL unit 13 per frame; null when
    // the asset is missing, which the shader treats as "no scattering".
    irr::video::ITexture*      m_skinLUT         = nullptr;

    IrrImGuiEventReceiver m_imguiEventReceiver;

    irr::video::SColor m_backgroundColor;

    std::string m_currentSkydomeTexture;
    std::string m_currentEnvMapTexture;

    // Width the env map is downsampled to on load (height is half — equirect is
    // 2:1). phong_perpixel blurs it by roughness anyway, so detail beyond this
    // buys nothing but VRAM and specular crawl.
    static const irr::u32 ENV_MAP_WIDTH = 512;
    irr::scene::ISceneNode* m_defaultSkyDome;

    // Double-buffered 2D renderable lists to avoid race conditions with decoupled rendering
    std::vector<Text2D> m_textRenderableList[2];
    std::vector<Image2D> m_imageRenderableList[2];
    std::vector<Line3D> m_lineRenderableList[2];
    std::vector<Rectangle2D> m_rectangleRenderableList[2];
    int m_renderBufferIndex = 0;  // Which buffer to render from (0 or 1)

    // Single-buffer overlay lines — written during updateUI(), consumed and cleared each draw()
    std::vector<Line3D> m_overlayLineList;
    std::vector<Line3D> m_overlayLineListOnTop;   // drawn with depth test off

	irr::video::ITexture* m_effectRenderTarget;

    // Entity Builder preview — independent scene manager rendered to RTT each frame
    irr::scene::ISceneManager* m_previewSM       = nullptr;
    irr::video::ITexture*      m_previewRTT      = nullptr;
    irr::scene::ISceneNode*    m_previewParticle = nullptr;

    // Prop icon bake slot (see setIconScene)
    irr::scene::ISceneManager* m_iconSM          = nullptr;
    irr::video::ITexture*      m_iconRTTBlack    = nullptr;
    irr::video::ITexture*      m_iconRTTWhite    = nullptr;
    unsigned int               m_iconRenderCount = 0;

    // Overlay slot (see setOverlayScene)
    irr::scene::ISceneManager* m_overlaySM       = nullptr;
    irr::video::ITexture*      m_overlayRTT      = nullptr;

	AnimatedSpriteLoader m_AnimatedSpriteLoader;

	IrrAssimp* m_assimpLoader;
	GltfImport* m_gltfLoader = nullptr;

    // Viewmodel nodes are rendered in a separate pass after clearing the depth
    // buffer so they never clip into world geometry.
    std::vector<irr::scene::ISceneNode*> m_viewmodelNodes;

    // Debug nodes are hidden during the main scene pass (excluded from bloom/
    // tonemap) and drawn directly to the backbuffer after post-processing.
    std::vector<irr::scene::ISceneNode*> m_debugNodes;

    // LDR-composited effect nodes — same hide/restore/render-after-PP pattern as
    // debug nodes, but for gameplay effects (muzzle flashes, SPARK particles).
    std::vector<irr::scene::ISceneNode*> m_ldrEffectNodes;

    // 3D skybox pass state. m_skyboxNodes are hidden during the shadow/main/pre
    // passes and manually rendered in drawSkyboxPass() with m_skyCamera, whose
    // position tracks the main camera scaled about m_skyAnchor by 1/m_skyScale.
    std::vector<irr::scene::ISceneNode*> m_skyboxNodes;
    irr::scene::ICameraSceneNode* m_skyCamera = nullptr;
    irr::core::vector3df m_skyAnchor;
    float m_skyScale     = 16.0f;
    bool  m_sky3dEnabled = false;
    bool  m_prePassEnabled     = true;   // r_prepass
    bool  m_showPrePass        = false;  // r_showprepass
    bool  m_showShadowAtlas    = false;  // r_showshadowatlas
    bool  m_decalsEnabled      = true;   // r_decals
    bool  m_transparentEnabled = true;   // r_transparent

    // FBO ID of the scene RTT, captured each frame after setRenderTarget(m_sceneRTT).
    // Used to blit world depth into the backbuffer before LDR effect rendering.
    int   m_sceneFBOId        = -1;

    // -------------------------------------------------------------------------
    // Editor viewport panel
    //
    // In editor mode the 3D view is an ImGui dock panel rather than the whole
    // window, so the scene renders at PANEL resolution into the bottom-left of the
    // backbuffer and is copied into m_viewportRTT for the panel to display.
    // Everything here is inert unless m_useViewportPanel is set and the engine is in
    // editor mode; the game path still resolves straight to the backbuffer.
    // -------------------------------------------------------------------------
    void applyRenderViewport();
    void copyBackbufferToViewportRTT();
    void updateRenderSize();

    irr::video::ITexture* m_viewportRTT   = nullptr;
    bool                  m_useViewportPanel = false;

    // -------------------------------------------------------------------------
    // Multi-viewport (tear dock panels out into real OS windows)
    //
    // Editor + windowed only. Fullscreen is excluded because Irrlicht minimises
    // the app and drops the display mode on WM_ACTIVATE/WA_INACTIVE, which any
    // torn-off window would trigger just by being clicked.
    //
    // Every platform window shares Irrlicht's ONE HGLRC, made current on each
    // window's HDC in turn. ImGui 1.92 stores a single GLuint per texture and the
    // GL3 backend caches its shader/VBO handles, so separate contexts would render
    // the font atlas and every editor preview black.
    //
    // Handles are void* so this header need not pull in windows.h.
    // -------------------------------------------------------------------------
    void initMultiViewport();
    void shutdownMultiViewport();
    void renderPlatformWindows();

    bool  m_viewportsEnabled = false;
    void* m_mainHwnd         = nullptr;   // HWND
    void* m_mainHDC          = nullptr;   // HDC   — Irrlicht's own; never GetDC() it
    void* m_mainHGLRC        = nullptr;   // HGLRC — the single shared context

    // Render resolution. Tracks the window in game mode and the viewport panel in
    // editor mode. Deliberately separate from m_configuration.width/height, which
    // must keep tracking the WINDOW (InputManager derives its mouse-centering point
    // from it).
    irr::core::dimension2du m_renderSize = irr::core::dimension2du(0, 0);

    // Size the editor asked for this frame; consumed by updateRenderSize().
    irr::core::dimension2du m_requestedRenderSize = irr::core::dimension2du(0, 0);

    // Debounce state for the RTT chain. recreatePostProcessRTTs() frees and reallocs
    // seven textures plus the shared depth renderbuffer, so a splitter drag must not
    // trigger it every frame.
    irr::core::dimension2du m_pendingRenderSize = irr::core::dimension2du(0, 0);
    int                     m_pendingSizeFrames = 0;
    // -------------------------------------------------------------------------
    // Post-process pipeline
    // -------------------------------------------------------------------------
    void recreatePostProcessRTTs(irr::u32 width, irr::u32 height);
    void createShadowResources();
    void drawShadowPass();
    // Stamps the scene into the bound target with the depth-only shader.
    // Hand-rolled because SOverrideMaterial cannot override MaterialType.
    void drawSceneDepth();
    void runPostProcessChain();
    void drawFullscreenQuad();
    void drawPrePassDebugOverlay();
    void drawShadowAtlasDebugOverlay();

    // Second pass over every hair buffer: the soft fringe a cut-out discards,
    // alpha-blended with depth test but no depth write. See the definition.
    void drawHairBlendPass();

public:
    // Console r_hairdebugmode. Isolates WHY the fringe pass is invisible:
    //   0 = normal
    //   1 = draw the hair buffers with a plain fixed-function material and the
    //       depth test OFF. Takes hair.frag out of the equation entirely: if the
    //       head turns into solid untextured cards, the manual draw reaches the
    //       screen and the fault is inside the shader; if nothing appears, the
    //       draw itself is wrong (transform, culling or render state).
    //   2 = same, but with the depth test ON, which isolates depth rejection.
    void setHairDebugMode(int m) { m_hairDebugMode = m; }
    int  hairDebugMode() const   { return m_hairDebugMode; }
private:
    int m_hairDebugMode = 0;
public:
    void measureAndAdaptExposure(irr::f32 dt);
    irr::video::ITexture* m_sceneRTT      = nullptr;
    irr::video::ITexture* m_ppRTT[2]      = { nullptr, nullptr };
    irr::video::ITexture* m_lumRTT        = nullptr;
    irr::s32              m_lumMaterial  = -1;
    irr::s32              m_blitMat      = -1;

    std::vector<PostProcessPass> m_postProcessPasses;
    FXAAShaderCallback*          m_blitCallback            = nullptr;
    FXAAShaderCallback*          m_fxaaCallback            = nullptr;
    BloomBrightCallback*         m_bloomBrightCallback     = nullptr;
    BloomBlurCallback*           m_bloomBlurHCallback      = nullptr;
    BloomBlurCallback*           m_bloomBlurVCallback      = nullptr;
    BloomCompositeCallback*      m_bloomCompositeCallback  = nullptr;
    TonemapCallback*             m_tonemapCallback         = nullptr;
    SharpenCallback*             m_sharpenCallback         = nullptr;
    PixelateCallback*            m_pixelateCallback        = nullptr;
    ScopeCallback*               m_scopeCallback           = nullptr;
    ColorGradeCallback*          m_colorGradeCallback      = nullptr;
    PosterizeCallback*           m_posterizeCallback       = nullptr;
    FilmGrainCallback*           m_filmGrainCallback       = nullptr;
    RadiationCallback*           m_radiationCallback       = nullptr;
    LumMeasureCallback*          m_lumMeasureCallback      = nullptr;

    // Thin geometry pre-pass + SSAO (Stage 3)
    void drawPrePass();
    void drawPrePassViewmodels();   // stamps viewmodels into the prepass (SSAO gun coverage)
    void drawSSAO();
    irr::video::ITexture* m_prepassRTT      = nullptr;   // full res RGBA16F: normal.xyz + view depth
    irr::video::ITexture* m_ssaoRTT[2]      = { nullptr, nullptr }; // half res: raw AO, blurred AO
    irr::s32              m_prepassMat      = -1;
    irr::s32              m_ssaoGenMat      = -1;
    irr::s32              m_ssaoBlurMat     = -1;
    PrepassCallback*      m_prepassCallback = nullptr;   // diffuse sampler + alpha cut-out ref
    SSAOGenCallback*      m_ssaoGenCallback  = nullptr;
    SSAOBlurCallback*     m_ssaoBlurCallback = nullptr;
    SSAOApplyCallback*    m_ssaoApplyCallback = nullptr;
    SoftParticleCallback* m_softParticleCallback = nullptr;
    bool m_softParticleShaderEnabled = true;
    bool                  m_ssaoEnabled     = true;

    // Water refraction — a copy of the opaque scene taken immediately before the
    // sorted transparent pass, so water can sample what is behind it without
    // reading the render target it is drawing into. Source's _rt_WaterRefraction.
    // Only captured on frames where the transparent pass actually found water.
    void captureRefraction();
    irr::video::ITexture* m_refractRTT          = nullptr;  // full res, same format as the scene RTT
    bool                  m_waterRefractEnabled = true;     // r_water_refract
    bool                  m_refractionCaptured  = false;    // valid for this frame's transparent pass

    // Water currents by entity id, advanced once per drawn frame.
    struct WaterCurrent
    {
        irr::core::vector3df velocity;
        double offsetX = 0.0;
        double offsetZ = 0.0;
    };
    void advanceWaterCurrents();
    std::unordered_map<irr::u32, WaterCurrent> m_waterCurrents;
    irr::u32              m_waterCurrentTime    = 0;        // ms, last advance

    // Underwater camera pass. Picks the volume this frame's near plane is in,
    // fills m_underwaterCallback and toggles the "underwater" chain pass.
    void updateUnderwaterPass();
    std::vector<WaterVolume> m_waterVolumes;
    UnderwaterCallback*   m_underwaterCallback  = nullptr;
    bool                  m_underwaterEnabled   = true;     // r_underwater
    bool                  m_underwaterActive    = false;    // near plane is in water this frame

    // Shadow mapping — 4096x4096 R32F atlas, four 2048x2048 quadrants.
    irr::video::ITexture*          m_shadowMapRTT   = nullptr;
    irr::s32                       m_shadowDepthMat = -1;
    ShadowDepthCallback*           m_shadowDepthCallback = nullptr;
    irr::scene::ICameraSceneNode*  m_shadowCamera   = nullptr;
    irr::core::matrix4             m_shadowMats[4];   // lightProj*lightView per slot
    float                          m_shadowRects[4][4] = {}; // atlas: u, v, scale, active
    int                            m_shadowCount    = 0;
    // World units: the atlas stores linear light-space depth (shadow_depth.frag).
    // Was 0.002 in NDC depth, which a perspective light turns into ~1 m. Kept
    // small: it is also the width of the lit rim at every contact (see
    // shadowFactorPCF in phong_perpixel.frag).
    float                          m_shadowBias     = 0.005f;

    // Clustered lighting
    ClusteredLightManager* m_clusteredLights  = nullptr;
    bool                   m_renderingPreview = false;
    // True only inside the icon pass. Makes the legacy light upload substitute
    // its fixed rig and the per-frame UBO substitute a fixed ambient, so icons
    // are reproducible instead of inheriting the open map's lighting.
    bool                   m_renderingIcon    = false;

    // Screen-space decals
    DecalManager*          m_decalManager     = nullptr;

    // Occlusion culling
    SceneOcclusion*        m_occlusion        = nullptr;
    bool                   m_occlusionCheck   = false;
    void checkOcclusion();

    // Per-frame UBO (std140 "PerFrame" block, binding point 0). Holds time,
    // camera basis, fog, ambient, shadow params, cluster params — everything
    // that used to be re-uploaded as loose uniforms on every draw call.
    unsigned int m_perFrameUBO = 0;
    void updatePerFrameUBO(bool useClusters);
    // Binds frame-constant textures to raw GL units above Irrlicht's material
    // slots: 11 = shadow map RTT, 12 = environment map.
    void bindPerFrameTextures();

    // Adaptive exposure state
    float m_adaptedExposure  = 1.0f;
    float m_adaptSpeedUp     = 3.0f;  // how fast exposure rises  (dark scene entered)
    float m_adaptSpeedDown   = 1.0f;  // how fast exposure drops  (bright scene entered)
    float m_minExposure      = 0.1f;
    float m_maxExposure      = 10.0f;
    bool  m_autoExposure     = false;
};
