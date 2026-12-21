#include "Engine/Resource/MaterialLibrary.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <unordered_set>

#include <boost/filesystem.hpp>
#include <cereal/external/rapidjson/document.h>
#include <spdlog/spdlog.h>

#include "Engine/Engine.h"
#include "Engine/Renderer/RenderManager.h"
#include "Utility/Utility.h"

using namespace irr;
using namespace video;

namespace fs = boost::filesystem;

namespace
{
    const char* kMagenta = "content/texture/color/magenta.png";

    std::string toLower(std::string s)
    {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    std::string slashes(std::string s)
    {
        std::replace(s.begin(), s.end(), '\\', '/');
        return s;
    }

    bool endsWithNoCase(const std::string& s, const std::string& suffix)
    {
        if (s.size() < suffix.size()) return false;
        return toLower(s.substr(s.size() - suffix.size())) == toLower(suffix);
    }

    std::string dirOf(const std::string& path)
    {
        const size_t p = path.find_last_of('/');
        return p == std::string::npos ? std::string() : path.substr(0, p);
    }

    std::string fileOf(const std::string& path)
    {
        const size_t p = path.find_last_of('/');
        return p == std::string::npos ? path : path.substr(p + 1);
    }

    std::string stemOf(const std::string& file)
    {
        const std::string f = fileOf(file);
        const size_t d = f.find_last_of('.');
        return d == std::string::npos ? f : f.substr(0, d);
    }

    bool isImageFile(const std::string& name)
    {
        return endsWithNoCase(name, ".png") || endsWithNoCase(name, ".jpg") ||
               endsWithNoCase(name, ".jpeg") || endsWithNoCase(name, ".bmp") ||
               endsWithNoCase(name, ".tga");
    }

    // Bare filenames of the regular files directly inside a folder.
    std::vector<std::string> listFolder(const std::string& folder)
    {
        std::vector<std::string> out;
        boost::system::error_code ec;
        if (!fs::is_directory(folder, ec))
            return out;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        {
            if (fs::is_regular_file(it->status()))
                out.push_back(it->path().filename().string());
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    // ---- suffix convention ------------------------------------------------

    enum class MapRole { NONE, ALBEDO, NORMAL, ROUGHNESS, METALLIC, AO, EMISSION, HEIGHT };

    struct SuffixRule { const char* suffix; MapRole role; };

    // Longest first within overlapping families (basecolor before color,
    // ambientocclusion before occlusion).  No bare "metal" / "col": they eat
    // real names (gunmetal.png, protocol.png).
    const SuffixRule kSuffixes[] = {
        { "ambientocclusion", MapRole::AO        },
        { "displacement",     MapRole::HEIGHT    },
        { "heightmap",        MapRole::HEIGHT    },
        { "basecolor",        MapRole::ALBEDO    },
        { "roughness",        MapRole::ROUGHNESS },
        { "metalness",        MapRole::METALLIC  },
        { "occlusion",        MapRole::AO        },
        { "metallic",         MapRole::METALLIC  },
        { "normalgl",         MapRole::NORMAL    },
        { "normaldx",         MapRole::NORMAL    },
        { "parallax",         MapRole::HEIGHT    },
        { "emissive",         MapRole::EMISSION  },
        { "emission",         MapRole::EMISSION  },
        { "diffuse",          MapRole::ALBEDO    },
        { "albedo",           MapRole::ALBEDO    },
        { "colour",           MapRole::ALBEDO    },
        { "normal",           MapRole::NORMAL    },
        { "height",           MapRole::HEIGHT    },
        { "color",            MapRole::ALBEDO    },
        { "rough",            MapRole::ROUGHNESS },
        { "illum",            MapRole::EMISSION  },
        { "diff",             MapRole::ALBEDO    },
        { "disp",             MapRole::HEIGHT    },
        { "norm",             MapRole::NORMAL    },
        { "glow",             MapRole::EMISSION  },
        { "emit",             MapRole::EMISSION  },
        { "nrm",              MapRole::NORMAL    },
        { "ao",               MapRole::AO        },
    };

    bool isSeparator(char c) { return c == '_' || c == '-' || c == ' ' || c == '.'; }

    // Split a filename stem into (role, base).  Short suffixes (< 5 chars)
    // need a visible word boundary — a separator, a digit, or a camelCase
    // capital — so "cacao" is not an AO map of "cac".
    MapRole classify(const std::string& stem, std::string& base)
    {
        const std::string lower = toLower(stem);
        for (const auto& rule : kSuffixes)
        {
            const size_t n = std::strlen(rule.suffix);
            if (lower.size() <= n || lower.compare(lower.size() - n, n, rule.suffix) != 0)
                continue;

            const size_t cut = lower.size() - n;
            if (n < 5)
            {
                const char before = stem[cut - 1];
                const bool boundary = isSeparator(before) ||
                                      std::isdigit(static_cast<unsigned char>(before)) ||
                                      std::isupper(static_cast<unsigned char>(stem[cut]));
                if (!boundary)
                    continue;
            }

            std::string b = stem.substr(0, cut);
            while (!b.empty() && isSeparator(b.back()))
                b.pop_back();
            if (b.empty())
                continue;

            base = b;
            return rule.role;
        }
        base = stem;
        return MapRole::NONE;
    }

    std::string* slotFor(MaterialDef& def, MapRole role)
    {
        switch (role)
        {
        case MapRole::NORMAL:    return &def.normal;
        case MapRole::ROUGHNESS: return &def.roughness;
        case MapRole::METALLIC:  return &def.metallic;
        case MapRole::AO:        return &def.ao;
        case MapRole::EMISSION:  return &def.emission;
        case MapRole::HEIGHT:    return &def.height;
        default:                 return nullptr;
        }
    }

    E_MANAGED_MATERIAL parseSurface(const std::string& s)
    {
        const std::string l = toLower(s);
        for (size_t i = 1; i < g_managedMaterialName.size(); i++)
            if (g_managedMaterialName[i] == l)
                return static_cast<E_MANAGED_MATERIAL>(i);
        return MAT_INVALID;
    }

    // ---- JSON writing -----------------------------------------------------

    std::string jsonEscape(const std::string& s)
    {
        std::string out;
        for (char c : s)
        {
            switch (c)
            {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) continue;
                out += c;
            }
        }
        return out;
    }

    // ---- image helpers ----------------------------------------------------

    // Load an image as A8R8G8B8 at `size` (its own size when size is 0x0).
    IImage* loadArgb(IVideoDriver* driver, const std::string& path, core::dimension2d<u32> size)
    {
        IImage* src = driver->createImageFromFile(path.c_str());
        if (!src)
        {
            spdlog::warn("MaterialLibrary: cannot load map '{}'", path);
            return nullptr;
        }
        if (size.Width == 0 || size.Height == 0)
            size = src->getDimension();

        if (src->getColorFormat() == ECF_A8R8G8B8 && src->getDimension() == size)
            return src;

        IImage* dst = driver->createImage(ECF_A8R8G8B8, size);
        src->copyToScaling(dst);   // converts format and resamples in one go
        src->drop();
        return dst;
    }
}

// ===========================================================================

MaterialLibrary& MaterialLibrary::Get()
{
    static MaterialLibrary s_instance;
    return s_instance;
}

bool MaterialLibrary::isMaterialFile(const std::string& name)
{
    return endsWithNoCase(name, ".mat");
}

std::string MaterialLibrary::normalizeName(const std::string& name)
{
    std::string key = slashes(name);
    // Bare extensionless names (old texture-browser selections) — same
    // fallback BrushCompiler always applied.
    if (!key.empty() && key.find('/') == std::string::npos && key.find('.') == std::string::npos)
        key = "content/texture/" + key + ".png";
    return key;
}

std::string MaterialLibrary::resolveMapPath(const MaterialDef& def, const std::string& path)
{
    if (path.empty())
        return std::string();
    const std::string p = slashes(path);
    if (p.compare(0, 8, "content/") == 0 || p.find(':') != std::string::npos || p[0] == '/')
        return p;
    return def.baseDir.empty() ? p : def.baseDir + "/" + p;
}

std::string MaterialLibrary::makeMapPath(const MaterialDef& def, const std::string& fullPath)
{
    const std::string p = slashes(fullPath);
    if (!def.baseDir.empty() && toLower(dirOf(p)) == toLower(def.baseDir))
        return fileOf(p);
    return p;
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

bool MaterialLibrary::load(const std::string& matPath, MaterialDef& out)
{
    out = MaterialDef{};
    out.sourceFile = slashes(matPath);
    out.baseDir    = dirOf(out.sourceFile);

    std::ifstream in(out.sourceFile, std::ios::binary);
    if (!in)
    {
        spdlog::warn("MaterialLibrary: cannot open '{}'", out.sourceFile);
        return false;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();

    CEREAL_RAPIDJSON_NAMESPACE::Document doc;
    doc.Parse(text.c_str());
    if (doc.HasParseError() || !doc.IsObject())
    {
        spdlog::warn("MaterialLibrary: '{}' is not a JSON object (parse error at offset {})",
                     out.sourceFile, doc.GetErrorOffset());
        return false;
    }

    auto str = [&](const char* key, std::string& dst)
    {
        auto it = doc.FindMember(key);
        if (it != doc.MemberEnd() && it->value.IsString())
            dst = it->value.GetString();
    };
    auto num = [&](const char* key, float& dst)
    {
        auto it = doc.FindMember(key);
        if (it != doc.MemberEnd() && it->value.IsNumber())
            dst = static_cast<float>(it->value.GetDouble());
    };
    auto flag = [&](const char* key, bool& dst)
    {
        auto it = doc.FindMember(key);
        if (it != doc.MemberEnd() && it->value.IsBool())
            dst = it->value.GetBool();
    };

    str("albedo",    out.albedo);
    str("normal",    out.normal);
    str("roughness", out.roughness);
    str("metallic",  out.metallic);
    str("ao",        out.ao);
    str("emission",  out.emission);
    str("height",    out.height);
    str("surface",   out.surface);
    str("shader",    out.shader);
    flag("flipNormalGreen", out.flipNormalGreen);
    num("roughnessValue",   out.roughnessValue);
    num("metallicValue",    out.metallicValue);
    num("normalStrength",   out.normalStrength);
    num("parallaxScale",    out.parallaxScale);

    out.roughnessValue = core::clamp(out.roughnessValue, 0.0f, 1.0f);
    out.metallicValue  = core::clamp(out.metallicValue,  0.0f, 1.0f);
    out.normalStrength = core::clamp(out.normalStrength, 0.0f, 8.0f);
    out.parallaxScale  = core::clamp(out.parallaxScale,  0.0f, 0.5f);
    return true;
}

bool MaterialLibrary::save(const std::string& matPath, const MaterialDef& def)
{
    std::ostringstream o;
    o << "{\n";
    o << "  \"albedo\": \""    << jsonEscape(def.albedo)    << "\",\n";
    o << "  \"normal\": \""    << jsonEscape(def.normal)    << "\",\n";
    o << "  \"roughness\": \"" << jsonEscape(def.roughness) << "\",\n";
    o << "  \"metallic\": \""  << jsonEscape(def.metallic)  << "\",\n";
    o << "  \"ao\": \""        << jsonEscape(def.ao)        << "\",\n";
    o << "  \"emission\": \""  << jsonEscape(def.emission)  << "\",\n";
    o << "  \"height\": \""    << jsonEscape(def.height)    << "\",\n";
    o << "  \"flipNormalGreen\": " << (def.flipNormalGreen ? "true" : "false") << ",\n";
    o << "  \"roughnessValue\": " << def.roughnessValue << ",\n";
    o << "  \"metallicValue\": "  << def.metallicValue  << ",\n";
    o << "  \"normalStrength\": " << def.normalStrength << ",\n";
    o << "  \"parallaxScale\": "  << def.parallaxScale  << ",\n";
    o << "  \"surface\": \"" << jsonEscape(def.surface) << "\",\n";
    o << "  \"shader\": \""  << jsonEscape(def.shader)  << "\"\n";
    o << "}\n";

    std::ofstream out(matPath, std::ios::binary | std::ios::trunc);
    if (!out)
    {
        spdlog::error("MaterialLibrary: cannot write '{}'", matPath);
        return false;
    }
    out << o.str();
    return static_cast<bool>(out);
}

// ---------------------------------------------------------------------------
// Discovery
// ---------------------------------------------------------------------------

MaterialDef MaterialLibrary::discover(const std::string& imagePath)
{
    MaterialDef def;
    const std::string path = slashes(imagePath);
    def.baseDir = dirOf(path);
    def.albedo  = fileOf(path);

    std::string base;
    const MapRole role = classify(stemOf(path), base);

    // A component map picked directly (someone chose brick1Normal.png as the
    // face texture) stays exactly what it was: a plain diffuse texture.
    if (role != MapRole::NONE && role != MapRole::ALBEDO)
        return def;

    const std::string baseLower = toLower(base);
    for (const std::string& file : listFolder(def.baseDir))
    {
        if (!isImageFile(file))
            continue;
        std::string otherBase;
        const MapRole r = classify(stemOf(file), otherBase);
        if (toLower(otherBase) != baseLower)
            continue;
        if (std::string* slot = slotFor(def, r))
            if (slot->empty())
                *slot = file;
    }
    return def;
}

std::string MaterialLibrary::heightPathForNormal(const std::string& normalPath)
{
    const std::string path = slashes(normalPath);
    const std::string stem = stemOf(path);
    std::string base;
    if (classify(stem, base) != MapRole::NORMAL)
        return std::string();

    // Case style of the suffix as written (brick1Normal vs planksnormal)
    size_t i = base.size();
    while (i < stem.size() && isSeparator(stem[i])) i++;
    const bool lower = (i < stem.size()) &&
                       !std::isupper(static_cast<unsigned char>(stem[i]));

    const std::string dir = dirOf(path);
    const std::string file = base + (lower ? "height" : "Height") + ".png";
    return dir.empty() ? file : dir + "/" + file;
}

void MaterialLibrary::reloadFolder(const std::string& folderIn)
{
    const std::string folder = toLower(slashes(folderIn));
    std::vector<std::string> keys;
    for (const auto& kv : m_defs)
        if (toLower(kv.second.baseDir) == folder)
            keys.push_back(kv.first);
    for (const auto& k : keys)
        reload(k);

    m_surfacesIndexed = false;
    indexSurfaces();
}

std::string MaterialLibrary::suggestMaterialPath(const std::string& imagePath)
{
    const std::string path = slashes(imagePath);
    std::string base;
    classify(stemOf(path), base);
    const std::string dir = dirOf(path);
    return (dir.empty() ? base : dir + "/" + base) + ".mat";
}

MaterialGenerateReport MaterialLibrary::generateForFolder(const std::string& folderIn, bool overwrite)
{
    MaterialGenerateReport report;
    const std::string folder = slashes(folderIn);

    struct Group
    {
        std::string albedoTagged;   // e.g. brick1Color.png
        std::string albedoPlain;    // e.g. brick1.png (no suffix)
        std::string displayBase;    // original-case base for the .mat name
        MaterialDef maps;           // non-albedo slots
        std::vector<std::string> mapFiles;
    };
    std::map<std::string, Group> groups;

    for (const std::string& file : listFolder(folder))
    {
        if (!isImageFile(file))
            continue;
        std::string base;
        const MapRole role = classify(stemOf(file), base);
        Group& g = groups[toLower(base)];

        if (role == MapRole::ALBEDO)
        {
            if (g.albedoTagged.empty()) { g.albedoTagged = file; g.displayBase = base; }
        }
        else if (role == MapRole::NONE)
        {
            if (g.albedoPlain.empty()) g.albedoPlain = file;
            if (g.displayBase.empty()) g.displayBase = base;
        }
        else
        {
            if (std::string* slot = slotFor(g.maps, role))
                if (slot->empty())
                    *slot = file;
            g.mapFiles.push_back(file);
        }
    }

    for (auto& kv : groups)
    {
        Group& g = kv.second;
        const std::string albedo = !g.albedoTagged.empty() ? g.albedoTagged : g.albedoPlain;

        if (g.mapFiles.empty())
            continue;   // plain texture, nothing to add over picking the image directly
        if (albedo.empty())
        {
            for (const auto& f : g.mapFiles)
                report.unclaimed.push_back(folder + "/" + f);
            continue;
        }

        const std::string base = g.displayBase.empty() ? kv.first : g.displayBase;
        const std::string matPath = folder + "/" + base + ".mat";

        boost::system::error_code ec;
        if (!overwrite && fs::exists(matPath, ec))
        {
            report.skipped.push_back(matPath);
            continue;
        }

        MaterialDef def = g.maps;
        def.baseDir = folder;
        def.albedo  = albedo;

        // Seed the surface from the filename keyword guess so it shows up
        // (and can be corrected) in the material editor.
        if (Engine* engine = Engine::Get())
        {
            const std::string guess =
                engine->getMaterialBuilder().getMaterialNameFromTexture(stemOf(albedo));
            if (guess != g_managedMaterialName[MAT_INVALID])
                def.surface = guess;
        }

        if (save(matPath, def))
        {
            report.written.push_back(matPath);
            Get().reload(matPath);
        }
    }

    Get().m_surfacesIndexed = false;
    Get().indexSurfaces();
    return report;
}

std::vector<std::string> MaterialLibrary::mapsClaimedInFolder(const std::string& folderIn)
{
    std::vector<std::string> out;
    const std::string folder = slashes(folderIn);
    for (const std::string& file : listFolder(folder))
    {
        if (!isMaterialFile(file))
            continue;
        const MaterialDef& def = getDef(folder + "/" + file);
        for (const std::string* p : { &def.albedo, &def.normal, &def.roughness,
                                      &def.metallic, &def.ao, &def.emission, &def.height })
        {
            if (!p->empty())
                out.push_back(toLower(resolveMapPath(def, *p)));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Resolution + binding
// ---------------------------------------------------------------------------

const MaterialDef& MaterialLibrary::getDef(const std::string& name)
{
    const std::string key = normalizeName(name);
    auto it = m_defs.find(key);
    if (it != m_defs.end())
        return it->second;

    MaterialDef def;
    if (key.empty())
    {
        // no material
    }
    else if (isMaterialFile(key))
    {
        load(key, def);   // failure leaves an empty def -> magenta
    }
    else
    {
        def = discover(key);
    }
    return m_defs.emplace(key, std::move(def)).first->second;
}

MaterialLibrary::Bound MaterialLibrary::buildBound(const MaterialDef& def)
{
    Bound b;
    b.built = true;
    IVideoDriver* driver = RenderManager::Get() ? RenderManager::Get()->driver() : nullptr;
    if (!driver)
        return b;

    const std::string albedo = resolveMapPath(def, def.albedo);
    if (!albedo.empty())
        b.albedo = driver->getTexture(albedo.c_str());
    b.albedoOk = (b.albedo != nullptr);
    if (!b.albedoOk && !albedo.empty())
        spdlog::warn("MaterialLibrary: albedo '{}' not found ({})", albedo,
                     def.sourceFile.empty() ? std::string("auto") : def.sourceFile);

    // ---- normal (+ height in alpha) ----
    const std::string normal     = resolveMapPath(def, def.normal);
    const std::string heightPath = resolveMapPath(def, def.height);
    if (!normal.empty() && !def.flipNormalGreen && heightPath.empty())
    {
        b.normal = driver->getTexture(normal.c_str());   // untouched: share the driver's copy
    }
    else if (!normal.empty() || !heightPath.empty())
    {
        IImage* img = normal.empty() ? nullptr : loadArgb(driver, normal, core::dimension2d<u32>(0, 0));
        IImage* h   = heightPath.empty() ? nullptr
                    : loadArgb(driver, heightPath, img ? img->getDimension() : core::dimension2d<u32>(0, 0));
        if (!img && h)
        {
            // Height without a normal map: a flat normal carries the height.
            img = driver->createImage(ECF_A8R8G8B8, h->getDimension());
            img->fill(SColor(255, 128, 128, 255));
        }
        if (img)
        {
            u32* px = static_cast<u32*>(img->lock());
            const u32* hp = h ? static_cast<const u32*>(h->lock()) : nullptr;
            const u32 count = img->getDimension().Width * img->getDimension().Height;
            for (u32 i = 0; i < count; i++)
            {
                u32 c = px[i];
                if (def.flipNormalGreen)
                    c ^= 0x0000FF00u;                       // G -> 255 - G
                const u32 alpha = hp ? ((hp[i] >> 16) & 0xFF) : 255u;   // height from R
                px[i] = (c & 0x00FFFFFFu) | (alpha << 24);
            }
            if (h) h->unlock();
            img->unlock();

            const std::string name = "matlib:normal#" + std::to_string(++m_generation) + ":" +
                (normal.empty() ? heightPath : normal);
            b.normal    = driver->addTexture(name.c_str(), img);
            b.hasHeight = (h != nullptr) && (b.normal != nullptr);
            img->drop();
        }
        if (h) h->drop();
    }

    // ---- packed occlusion / roughness / metallic ----
    const std::string roughPath = resolveMapPath(def, def.roughness);
    const std::string metalPath = resolveMapPath(def, def.metallic);
    const std::string aoPath    = resolveMapPath(def, def.ao);
    if (!roughPath.empty() || !metalPath.empty() || !aoPath.empty())
    {
        core::dimension2d<u32> size(0, 0);
        IImage* rough = nullptr;
        IImage* metal = nullptr;
        IImage* ao    = nullptr;
        // The first map that loads sets the packed size; the rest resample to it.
        if (!roughPath.empty() && (rough = loadArgb(driver, roughPath, size))) size = rough->getDimension();
        if (!metalPath.empty() && (metal = loadArgb(driver, metalPath, size))) size = metal->getDimension();
        if (!aoPath.empty()    && (ao    = loadArgb(driver, aoPath,    size))) size = ao->getDimension();

        if (rough || metal || ao)
        {
            IImage* packed = driver->createImage(ECF_A8R8G8B8, size);
            u32* dst = static_cast<u32*>(packed->lock());
            const u32* r = rough ? static_cast<const u32*>(rough->lock()) : nullptr;
            const u32* m = metal ? static_cast<const u32*>(metal->lock()) : nullptr;
            const u32* a = ao    ? static_cast<const u32*>(ao->lock())    : nullptr;

            const u32 rDefault = static_cast<u32>(def.roughnessValue * 255.0f + 0.5f);
            const u32 mDefault = static_cast<u32>(def.metallicValue  * 255.0f + 0.5f);
            const u32 count = size.Width * size.Height;
            for (u32 i = 0; i < count; i++)
            {
                // Channel reads match the shader: AO from R, roughness from G,
                // metallic from B — grayscale maps have r == g == b, and a glTF
                // ORM referenced by all three slots round-trips unchanged.
                const u32 occ = a ? ((a[i] >> 16) & 0xFF) : 255u;
                const u32 rgh = r ? ((r[i] >>  8) & 0xFF) : rDefault;
                const u32 met = m ? ( m[i]        & 0xFF) : mDefault;
                dst[i] = 0xFF000000u | (occ << 16) | (rgh << 8) | met;
            }

            if (r) rough->unlock();
            if (m) metal->unlock();
            if (a) ao->unlock();
            packed->unlock();

            const std::string name = "matlib:orm#" + std::to_string(++m_generation) + ":" +
                (def.sourceFile.empty() ? albedo : def.sourceFile);
            b.orm = driver->addTexture(name.c_str(), packed);
            packed->drop();
        }
        if (rough) rough->drop();
        if (metal) metal->drop();
        if (ao)    ao->drop();
    }

    // ---- emission ----
    const std::string emission = resolveMapPath(def, def.emission);
    if (!emission.empty())
        b.emission = driver->getTexture(emission.c_str());

    return b;
}

MaterialLibrary::Bound& MaterialLibrary::bind(const std::string& key)
{
    Bound& b = m_bound[key];
    if (!b.built)
        b = buildBound(getDef(key));
    return b;
}

void MaterialLibrary::writeSlots(const Bound& b, const MaterialDef& def, SMaterial& mat,
                                 const std::string& defaultShader) const
{
    IVideoDriver* driver = RenderManager::Get()->driver();

    mat.setTexture(SLOT_DIFFUSE,   b.albedoOk ? b.albedo : driver->getTexture(kMagenta));
    mat.setTexture(SLOT_NORMAL,    b.normal);
    mat.setTexture(SLOT_ROUGHNESS, b.orm);   // same texture in both slots
    mat.setTexture(SLOT_METALLIC,  b.orm);   // -> uHasORM in the shader
    mat.setTexture(SLOT_EMISSION,  b.emission);

    // Normal strength / parallax depth for the shader callback (RenderManager):
    // texture matrix of the normal slot, [0] = strength, [12] = parallax.
    // Strength 0 would read as "never set" there, so it is floored.
    core::matrix4 params;   // identity
    params[0]  = core::max_(def.normalStrength, 0.001f);
    params[12] = b.hasHeight ? core::clamp(def.parallaxScale, 0.0f, 0.5f) : 0.0f;
    mat.setTextureMatrix(SLOT_NORMAL, params);

    // Scalar fallbacks, in the encoding RenderManager's callback decodes:
    // roughness = 1 - sqrt(Shininess / 128), metallic = specular alpha.
    const float rough = core::clamp(def.roughnessValue, 0.0f, 1.0f);
    mat.Shininess = 128.0f * (1.0f - rough) * (1.0f - rough);
    mat.SpecularColor.setAlpha(static_cast<u32>(core::clamp(def.metallicValue, 0.0f, 1.0f) * 255.0f + 0.5f));

    const std::string& sn = !def.shader.empty() ? def.shader : defaultShader;
    if (!sn.empty())
    {
        const E_MATERIAL_TYPE resolved = ShaderMaterialManager::get(sn);
        if (resolved != EMT_SOLID)
            mat.MaterialType = resolved;
    }
}

bool MaterialLibrary::apply(const std::string& name, SMaterial& mat, const std::string& defaultShader)
{
    const std::string key = normalizeName(name);
    const Bound& b = bind(key);
    writeSlots(b, m_defs[key], mat, defaultShader.empty() ? std::string("phong_perpixel") : defaultShader);
    return b.albedoOk;
}

ITexture* MaterialLibrary::previewTexture(const std::string& name)
{
    const std::string key = normalizeName(name);
    auto bit = m_bound.find(key);
    if (bit != m_bound.end() && bit->second.built)
        return bit->second.albedo;

    // Albedo only — building the packed ORM just for a thumbnail is wasted work.
    const MaterialDef& def = getDef(key);
    const std::string albedo = resolveMapPath(def, def.albedo);
    if (albedo.empty() || !RenderManager::Get())
        return nullptr;
    return RenderManager::Get()->driver()->getTexture(albedo.c_str());
}

// ---------------------------------------------------------------------------
// Live edit
// ---------------------------------------------------------------------------

void MaterialLibrary::updateDef(const std::string& name, const MaterialDef& def)
{
    const std::string key = normalizeName(name);

    Bound oldBound;
    auto bit = m_bound.find(key);
    if (bit != m_bound.end())
        oldBound = bit->second;

    m_defs[key] = def;
    if (!oldBound.built)
    {
        m_bound.erase(key);   // never drawn — build lazily on first use
    }
    else
    {
        const Bound newBound = buildBound(def);
        m_bound[key] = newBound;

        // Swap in place: any material whose PBR slots are exactly the old
        // set belongs to this material.  Shader type is only touched when the
        // definition names one (the face's own shader is unknown here).
        IVideoDriver* driver = RenderManager::Get()->driver();
        ITexture* oldAlbedo = oldBound.albedoOk ? oldBound.albedo : driver->getTexture(kMagenta);
        int swapped = 0;

        auto swap = [&](SMaterial& m)
        {
            if (m.TextureLayer[SLOT_DIFFUSE].Texture   == oldAlbedo       &&
                m.TextureLayer[SLOT_NORMAL].Texture    == oldBound.normal &&
                m.TextureLayer[SLOT_ROUGHNESS].Texture == oldBound.orm    &&
                m.TextureLayer[SLOT_EMISSION].Texture  == oldBound.emission)
            {
                writeSlots(newBound, def, m, std::string());
                swapped++;
            }
        };
        auto swapMesh = [&](scene::IMesh* mesh)
        {
            if (!mesh) return;
            for (u32 i = 0; i < mesh->getMeshBufferCount(); i++)
                swap(mesh->getMeshBuffer(i)->getMaterial());
        };

        scene::ISceneManager* smgr = RenderManager::Get()->sceneManager();
        std::vector<scene::ISceneNode*> stack{ smgr->getRootSceneNode() };
        while (!stack.empty())
        {
            scene::ISceneNode* node = stack.back();
            stack.pop_back();
            for (u32 i = 0; i < node->getMaterialCount(); i++)
                swap(node->getMaterial(i));

            if (node->getType() == scene::ESNT_ANIMATED_MESH)
            {
                auto* an = static_cast<scene::IAnimatedMeshSceneNode*>(node);
                if (an->getMesh() && an->getMesh()->getFrameCount() > 0)
                    swapMesh(an->getMesh()->getMesh(0));
            }
            else if (node->getType() == scene::ESNT_MESH)
            {
                swapMesh(static_cast<scene::IMeshSceneNode*>(node)->getMesh());
            }
            const auto& children = node->getChildren();
            for (auto it = children.begin(); it != children.end(); ++it)
                stack.push_back(*it);
        }

        scene::IMeshCache* cache = smgr->getMeshCache();
        for (u32 i = 0; i < cache->getMeshCount(); i++)
        {
            scene::IAnimatedMesh* am = cache->getMeshByIndex(i);
            if (am && am->getFrameCount() > 0)
                swapMesh(am->getMesh(0));
        }

        // The old generated textures (packed ORM, normal+height) are dead now
        // that every slot above names the new pair, but a draw issued earlier
        // this frame may still be holding the raw pointer -- so they go on the
        // retired list and collectRetired() frees them a few frames on.
        // Keeping them for the session instead cost 170 MB per edit on a 4096
        // material, which is how a small scene reached 13 GB.
        retire(oldBound.normal);
        retire(oldBound.orm);

        spdlog::info("MaterialLibrary: updated '{}' ({} material slot(s) refreshed, {} texture(s) retired)",
                     key, swapped, m_retired.size());
    }

    // Keep the surface index in step
    if (!def.albedo.empty())
    {
        const std::string stem = toLower(Utility::FilenameFromPath(resolveMapPath(def, def.albedo)));
        const E_MANAGED_MATERIAL s = parseSurface(def.surface);
        if (s != MAT_INVALID)
            m_surfaceByStem[stem] = s;
        else if (isMaterialFile(key))
            m_surfaceByStem.erase(stem);
    }
}

void MaterialLibrary::retire(ITexture* tex)
{
    if (!tex)
        return;

    // Only the textures buildBound made.  Everything else came from
    // driver->getTexture(file) and is shared: removing it would pull the map
    // out from under every other material using the same file.
    const std::string name = tex->getName().getPath().c_str();
    if (name.rfind("matlib:", 0) != 0)
        return;

    for (const Retired& r : m_retired)   // two edits before the first collect
        if (r.tex == tex)
            return;

    m_retired.push_back({ tex, m_frame });
}

void MaterialLibrary::collectRetired()
{
    ++m_frame;
    if (m_retired.empty())
        return;

    IVideoDriver* driver = RenderManager::Get() ? RenderManager::Get()->driver() : nullptr;
    if (!driver)
        return;

    // Three frames clears anything queued before the swap took effect.
    const unsigned long long kGrace = 3;
    size_t kept = 0;
    for (const Retired& r : m_retired)
    {
        if (m_frame - r.frame < kGrace)
        {
            m_retired[kept++] = r;
            continue;
        }
        spdlog::debug("MaterialLibrary: freeing retired texture '{}'", r.tex->getName().getPath().c_str());
        driver->removeTexture(r.tex);
    }
    m_retired.resize(kept);
}

void MaterialLibrary::reload(const std::string& name)
{
    const std::string key = normalizeName(name);
    MaterialDef fresh;
    if (isMaterialFile(key))
        load(key, fresh);
    else if (!key.empty())
        fresh = discover(key);
    updateDef(key, fresh);
}

// ---------------------------------------------------------------------------
// Surface index (MaterialBuilder consults this before its filename regex)
// ---------------------------------------------------------------------------

void MaterialLibrary::indexSurfaces()
{
    if (m_surfacesIndexed)
        return;
    m_surfacesIndexed = true;
    m_surfaceByStem.clear();

    boost::system::error_code ec;
    if (!fs::is_directory("content", ec))
        return;

    int count = 0;
    for (fs::recursive_directory_iterator it("content", ec), end; !ec && it != end; it.increment(ec))
    {
        if (!fs::is_regular_file(it->status()))
            continue;
        const std::string path = slashes(it->path().string());
        if (!isMaterialFile(path))
            continue;

        MaterialDef def;
        if (!load(path, def) || def.albedo.empty())
            continue;
        const E_MANAGED_MATERIAL s = parseSurface(def.surface);
        if (s == MAT_INVALID)
            continue;
        m_surfaceByStem[toLower(Utility::FilenameFromPath(resolveMapPath(def, def.albedo)))] = s;
        count++;
    }
    if (count)
        spdlog::info("MaterialLibrary: {} surface type(s) from .mat files", count);
}

E_MANAGED_MATERIAL MaterialLibrary::surfaceForTextureStem(const std::string& stem) const
{
    if (m_surfaceByStem.empty())
        return MAT_INVALID;
    auto it = m_surfaceByStem.find(toLower(stem));
    return it != m_surfaceByStem.end() ? it->second : MAT_INVALID;
}
