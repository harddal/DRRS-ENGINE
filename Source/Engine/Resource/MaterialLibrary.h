#pragma once

// MaterialLibrary — resolves a brush-face "material name" into a full set of
// PBR texture slots for phong_perpixel (slot 0 albedo, 4 normal, 5+6 packed
// ORM, 7 emission).  RenderManager's shader callback raises uHasNormalMap /
// uHasRoughnessMap / uHasORM ... purely from which slots hold a texture, so
// binding the slots is all a material has to do.
//
// A material name is either:
//   * a .mat file (JSON, see MaterialDef) — explicit definition, or
//   * a plain image path — the albedo; sibling maps in the same folder are
//     discovered by filename suffix (brick1Color.png -> brick1Normal.png,
//     brick1Roughness.png, ...), case-insensitively.  Pre-existing levels that
//     reference bare images pick up their PBR maps with no data change.
//
// Roughness / metallic / AO are always packed into ONE in-memory RGBA texture
// (R = occlusion, G = roughness, B = metallic — the glTF ORM layout) bound to
// both slots 5 and 6, which is the shader's signal that R is real occlusion.
// Missing channels are filled from roughnessValue / metallicValue / 1.0.
//
// A height map is packed into the normal map's ALPHA (a flat normal is made
// when there is no normal map) and drives parallax occlusion mapping in
// phong_perpixel.  normalStrength and parallaxScale reach the shader through
// the normal slot's texture matrix ([0] and [12]; identity = 1 and off).
// Height maps can be generated from normal maps: Tools/normal_to_height.py.
//
// .mat map paths are relative to the .mat's own folder unless they start
// with "content/".

#include <string>
#include <unordered_map>
#include <vector>

#include "Engine/Resource/MaterialBuilder.h"

namespace irr { namespace video { class ITexture; class SMaterial; } }

struct MaterialDef
{
    // Map paths as written in the .mat (possibly folder-relative).  Use
    // MaterialLibrary::resolveMapPath() to get a loadable path.
    std::string albedo;
    std::string normal;
    std::string roughness;   // G channel is read (grayscale or glTF ORM)
    std::string metallic;    // B channel is read
    std::string ao;          // R channel is read
    std::string emission;
    std::string height;      // white = high; packed into the normal map's alpha

    bool  flipNormalGreen = false;  // DirectX-style (Y-) normal maps
    float normalStrength  = 1.0f;   // tangent XY multiplier (bump exaggeration)
    float parallaxScale   = 0.004f; // relief depth in texture repeats; needs a height map
    float roughnessValue  = 1.0f;   // used where no roughness map
    float metallicValue   = 0.0f;   // used where no metallic map

    std::string surface;     // g_managedMaterialName entry; "" = guess from albedo name
    std::string shader;      // ShaderMaterialManager key; "" = face default

    // Not serialized
    std::string sourceFile;  // the .mat path when loaded from disk, else ""
    std::string baseDir;     // folder map paths are relative to (no trailing '/')
};

// Result of a folder scan that writes .mat files.
struct MaterialGenerateReport
{
    std::vector<std::string> written;    // .mat paths created
    std::vector<std::string> skipped;    // .mat paths that already existed
    std::vector<std::string> unclaimed;  // map images with no albedo to attach to
};

class MaterialLibrary
{
public:
    static MaterialLibrary& Get();

    static bool isMaterialFile(const std::string& name);   // ends in .mat

    // Fill PBR slots + MaterialType on mat.  Returns false when the albedo
    // could not be loaded (slot 0 then holds the magenta error texture).
    // defaultShader is used when the definition names no shader.
    bool apply(const std::string& name, irr::video::SMaterial& mat,
               const std::string& defaultShader);

    // Definition for a name (loaded / discovered on first use, then cached).
    // Never null: unknown names yield an empty definition.
    const MaterialDef& getDef(const std::string& name);

    // Albedo texture for editor thumbnails; null when unresolvable.
    irr::video::ITexture* previewTexture(const std::string& name);

    // Replace a cached definition (editor live edit) and swap the new
    // textures into every scene node / cached mesh already using the old
    // ones — no brush recompile, so baked lightmaps survive.
    void updateDef(const std::string& name, const MaterialDef& def);

    // Drop a cached definition so the next lookup re-reads the disk.
    void reload(const std::string& name);

    // Surface type authored in a .mat whose albedo has this filename stem
    // (Utility::FilenameFromPath form).  MAT_INVALID when none.
    E_MANAGED_MATERIAL surfaceForTextureStem(const std::string& stem) const;

    // Walk content/ once for .mat files and index their surfaces.
    void indexSurfaces();

    // ---- files ----
    static bool load(const std::string& matPath, MaterialDef& out);
    static bool save(const std::string& matPath, const MaterialDef& def);

    // "content/..." stays, anything else is joined onto def.baseDir.
    static std::string resolveMapPath(const MaterialDef& def, const std::string& path);

    // Inverse of resolveMapPath: a bare filename when the map lives in
    // baseDir, otherwise the full content path.
    static std::string makeMapPath(const MaterialDef& def, const std::string& fullPath);

    // Suffix-convention lookup for a bare albedo image path.
    static MaterialDef discover(const std::string& imagePath);

    // Where "Save as .mat" puts a material discovered from this image:
    // its folder + suffix-stripped stem (brick1Color.png -> brick1.mat).
    static std::string suggestMaterialPath(const std::string& imagePath);

    // Height map a normal map's generated height goes to: <base>Height.png
    // beside it ("height" when the normal suffix is lower-case, matching
    // Tools/normal_to_height.py).  "" when the name is not a normal map.
    static std::string heightPathForNormal(const std::string& normalPath);

    // Re-read every cached material whose maps live in this folder (after
    // new maps were written there); live scene materials are swapped in place.
    void reloadFolder(const std::string& folder);

    // Write a .mat for every albedo group in a folder (non-recursive).
    // Existing .mat files are left alone unless overwrite.
    static MaterialGenerateReport generateForFolder(const std::string& folder, bool overwrite);

    // Every image path a .mat in this folder references (for hiding the
    // component maps in the texture browser).
    std::vector<std::string> mapsClaimedInFolder(const std::string& folder);

    // Free the generated textures that updateDef replaced, once enough frames
    // have passed that no in-flight draw can still name them.  Call once a
    // frame; cheap and does nothing when nothing is pending.
    void collectRetired();

private:
    struct Bound
    {
        irr::video::ITexture* albedo   = nullptr;
        irr::video::ITexture* normal   = nullptr;
        irr::video::ITexture* orm      = nullptr;
        irr::video::ITexture* emission = nullptr;
        bool hasHeight = false;      // normal map alpha holds the height field
        bool albedoOk = false;
        bool built    = false;
    };

    MaterialLibrary() = default;

    static std::string normalizeName(const std::string& name);
    Bound& bind(const std::string& key);
    Bound  buildBound(const MaterialDef& def);
    void   writeSlots(const Bound& b, const MaterialDef& def,
                      irr::video::SMaterial& mat, const std::string& defaultShader) const;

    // Queue a texture buildBound generated for deletion.  Ignores anything
    // else: a map loaded straight from a file is the driver's shared copy and
    // other materials are still drawing with it.
    void   retire(irr::video::ITexture* tex);

    std::unordered_map<std::string, MaterialDef> m_defs;
    std::unordered_map<std::string, Bound>       m_bound;
    std::unordered_map<std::string, E_MANAGED_MATERIAL> m_surfaceByStem;
    bool m_surfacesIndexed = false;
    unsigned m_generation = 0;   // names generated textures so edits never collide

    // Generated textures waiting to be freed, with the frame they were
    // replaced on.  A 4096 material is 85 MB a map, so holding these for the
    // whole session is what turned a few slider drags into gigabytes.
    struct Retired { irr::video::ITexture* tex; unsigned long long frame; };
    std::vector<Retired> m_retired;
    unsigned long long   m_frame = 0;
};
