#include "Editor/PropIconCache.h"

#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/FoliagePrep.h"

#include <irrlicht/source/Irrlicht/COpenGLTexture.h>

#include <boost/filesystem.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <deque>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace irr;
using namespace irr::core;
using namespace irr::scene;
using namespace irr::video;

namespace fs = boost::filesystem;

// windows.h arrives through the Irrlicht/boost chain and defines max/min as
// macros, which turns every std::max( into a syntax error on the '('.
#undef max
#undef min

namespace PropIconCache
{
namespace
{
    // ---------------------------------------------------------------------
    // Tunables
    // ---------------------------------------------------------------------

    // Rendered and stored at this size. 64 (what the texture grid uses for
    // images) is too small to read a prop's silhouette; 256 quadruples
    // browse-time VRAM for little gain.
    const u32 k_iconSize = 128;

    // Textures are capped to this while a bake's mesh loads. A 128px icon
    // cannot tell the difference, and it is the difference between ~1 MB and
    // ~67 MB of VRAM for a three-map PBR prop.
    const int k_bakeTextureCap = 256;

    // Three-quarter view from above, matching the angle the Entity Builder
    // preview opens at (azimuth 45, elevation ~20).
    const vector3df k_iconViewDir = vector3df(0.72f, 0.52f, 0.72f);
    const float     k_iconFovDeg  = 38.0f;

    const char* k_meshRoot = "content/mesh/";
    const char* k_iconRoot = "content/mesh_icon/";

    // Entity presets (see Look) are keyed by .ent path and get their own folder.
    const char* k_entityRoot     = "content/entity/";
    const char* k_entityIconRoot = "content/mesh_icon/_entity/";

    // ---------------------------------------------------------------------
    // Cache state
    // ---------------------------------------------------------------------

    enum class State
    {
        Unknown,   // not probed yet
        Ready,     // icon on disk, loaded, tex valid
        Queued,    // waiting for a bake
        None,      // no icon possible (mesh won't load / has no mesh buffers)
    };

    struct Entry
    {
        unsigned int tex = 0;
        State        st  = State::Unknown;
    };

    std::unordered_map<std::string, Entry> s_entries;
    std::deque<std::string>                s_queue;
    std::unordered_set<std::string>        s_queued;   // membership test for s_queue
    std::unordered_map<std::string, Look>  s_looks;    // keys that are not plain meshes

    // Bake infrastructure, created on the first bake and kept.
    ISceneManager*  s_iconSM       = nullptr;
    ICameraSceneNode* s_iconCam    = nullptr;
    ITexture*       s_iconRTTBlack = nullptr;   // subject over black
    ITexture*       s_iconRTTWhite = nullptr;   // subject over white
    ITexture*       s_whitePixel   = nullptr;   // albedo stand-in, see applyIconMaterials

    // The bake in flight.
    bool            s_armed      = false;
    std::string     s_armedPath;
    IAnimatedMeshSceneNode* s_armedNode = nullptr;
    IAnimatedMesh*  s_armedMesh         = nullptr;
    bool            s_armedMeshWasCached = false;
    s32             s_armedMeshRefs     = 0;      // before our node took one
    std::vector<std::string> s_armedNewTextures;  // uploaded by this bake only
    unsigned int    s_armedRenderCount  = 0;

    // ---------------------------------------------------------------------
    // Paths
    // ---------------------------------------------------------------------

    std::string normalizeSlashes(std::string p)
    {
        for (char& c : p) if (c == '\\') c = '/';
        return p;
    }

    // content/mesh/prop_static/barrel.glb -> content/mesh_icon/prop_static/barrel.glb.png
    //
    // The source extension is KEPT, not replaced: content/mesh holds five mesh
    // formats and barrel.obj beside barrel.glb would otherwise share one icon
    // file, each overwriting the other. A mesh outside content/mesh/ keeps its
    // own relative shape under the icon root rather than being rejected, so
    // loose paths still get an icon.
    std::string iconPathFor(const std::string& meshPath)
    {
        std::string rel = normalizeSlashes(meshPath);

        const std::string entityPrefix = k_entityRoot;
        if (rel.compare(0, entityPrefix.size(), entityPrefix) == 0)
            return std::string(k_entityIconRoot) + rel.substr(entityPrefix.size()) + ".png";

        const std::string prefix = k_meshRoot;
        if (rel.size() > prefix.size() && rel.compare(0, prefix.size(), prefix) == 0)
            rel = rel.substr(prefix.size());
        else if (!rel.empty() && rel[0] == '/')
            rel = rel.substr(1);

        return std::string(k_iconRoot) + rel + ".png";
    }

    // Meshes that cannot produce an icon -- overwhelmingly animation-only .fbx
    // clips, which load with zero mesh buffers. Garry's Mod screens these out up
    // front by filename (IsUselessModel: "_anim", "_gesture", "gestures_"...);
    // we can only find out by loading, so we remember the answer.
    //
    // ONE index file, not a marker file each: a content tree with ~1000
    // animation clips in it would otherwise put ~1000 empty files into the
    // commit alongside the icons.
    const char* k_noIconIndex = "content/mesh_icon/_noicon.txt";

    std::unordered_set<std::string> s_noIcon;
    bool                            s_noIconLoaded = false;

    void loadNoIconIndex()
    {
        if (s_noIconLoaded) return;
        s_noIconLoaded = true;

        std::ifstream in(k_noIconIndex);
        std::string line;
        while (std::getline(in, line))
        {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) s_noIcon.insert(line);
        }
    }

    void writeNoIconIndex()
    {
        boost::system::error_code ec;
        fs::create_directories(fs::path(k_noIconIndex).parent_path(), ec);

        std::vector<std::string> sorted(s_noIcon.begin(), s_noIcon.end());
        std::sort(sorted.begin(), sorted.end());   // stable on disk = clean diffs

        std::ofstream out(k_noIconIndex, std::ios::trunc);
        out << "# Meshes with no renderable geometry (animation-only clips and\n"
               "# the like). PropIconCache skips these instead of re-loading them\n"
               "# every session. Delete a line to have that mesh tried again.\n";
        for (const std::string& p : sorted)
            out << p << "\n";
    }

    bool markedNoIcon(const std::string& meshPath)
    {
        loadNoIconIndex();
        return s_noIcon.count(normalizeSlashes(meshPath)) != 0;
    }

    // ---------------------------------------------------------------------
    // Infrastructure
    // ---------------------------------------------------------------------

    bool ensureInfra()
    {
        if (s_iconSM) return true;

        RenderManager* rm = RenderManager::Get();
        if (!rm || !rm->sceneManager() || !rm->driver()) return false;

        s_iconSM = rm->sceneManager()->createNewSceneManager(false);
        if (!s_iconSM) return false;

        s_iconCam = s_iconSM->addCameraSceneNode();
        s_iconCam->setAspectRatio(1.0f);

        // Ambient and the light rig both come from RenderManager's icon pass,
        // not from this scene manager -- the per-pixel shader reads them from
        // the per-frame UBO and the legacy light upload, neither of which looks
        // at a secondary scene manager. Setting it here anyway keeps any
        // fixed-function fallback from rendering black.
        s_iconSM->setAmbientLight(SColorf(0.34f, 0.35f, 0.38f, 1.0f));

        s_iconRTTBlack = rm->driver()->addRenderTargetTexture(
            dimension2du(k_iconSize, k_iconSize), "prop_icon_rtt_black", ECF_A8R8G8B8);
        s_iconRTTWhite = rm->driver()->addRenderTargetTexture(
            dimension2du(k_iconSize, k_iconSize), "prop_icon_rtt_white", ECF_A8R8G8B8);

        if (!s_iconRTTBlack || !s_iconRTTWhite)
        {
            spdlog::error("PropIconCache: could not create the {}x{} icon render targets",
                          k_iconSize, k_iconSize);
            return false;
        }

        // 1x1 neutral grey, bound as albedo wherever a mesh brings no diffuse
        // map of its own. phong_perpixel.frag has no "has diffuse" flag -- it
        // samples tDiffuse unconditionally (line 427) -- so an unbound slot
        // reads black and the icon comes out a silhouette. Grey rather than
        // white: at full white the rig's key light clips and flattens the form
        // the clay render exists to show.
        if (IImage* px = rm->driver()->createImage(ECF_A8R8G8B8, dimension2du(1, 1)))
        {
            px->setPixel(0, 0, SColor(255, 186, 186, 190));
            s_whitePixel = rm->driver()->addTexture("prop_icon_clay_1x1", px);
            px->drop();
        }
        return true;
    }

    // ---------------------------------------------------------------------
    // Bake: arm
    // ---------------------------------------------------------------------

    bool meshIsCached(const std::string& path)
    {
        IMeshCache* cache = RenderManager::Get()->sceneManager()->getMeshCache();
        const std::string want = normalizeSlashes(path);
        for (u32 i = 0; i < cache->getMeshCount(); ++i)
            if (normalizeSlashes(cache->getMeshName(i).getPath().c_str()) == want)
                return true;
        return false;
    }

    std::unordered_set<std::string> textureNameSnapshot()
    {
        std::unordered_set<std::string> names;
        IVideoDriver* driver = RenderManager::Get()->driver();
        for (u32 i = 0; i < driver->getTextureCount(); ++i)
            if (ITexture* t = driver->getTextureByIndex(i))
                names.insert(t->getName().getPath().c_str());
        return names;
    }

    // Mirror of PropManager::spawnNode()/applyNodeShaders() material setup. The
    // icon must look like the prop will once placed, and a node that skips this
    // renders black -- the engine's shaders are not the default material type.
    void applyIconMaterials(IAnimatedMeshSceneNode* node)
    {
        const s32 mat = static_cast<s32>(ShaderMaterialManager::get("phong_perpixel"));
        for (u32 b = 0; b < node->getMaterialCount(); ++b)
            node->getMaterial(b).MaterialType = static_cast<E_MATERIAL_TYPE>(mat);

        node->setMaterialFlag(EMF_ANTI_ALIASING,     true);
        node->setMaterialFlag(EMF_GOURAUD_SHADING,   false);
        node->setMaterialFlag(EMF_LIGHTING,          true);
        node->setMaterialFlag(EMF_NORMALIZE_NORMALS, true);
        node->setMaterialFlag(EMF_BILINEAR_FILTER,   false);
        node->setMaterialFlag(EMF_TRILINEAR_FILTER,  true);
        node->setMaterialFlag(EMF_ANISOTROPIC_FILTER, true);

        int untextured = 0;
        for (u32 b = 0; b < node->getMaterialCount(); ++b)
        {
            SMaterial& m = node->getMaterial(b);
            m.Shininess = 0.0f;                 // StaticProp::roughness default
            m.SpecularColor.setAlpha(0);        // StaticProp::emissive default; 255 renders black
            m.DiffuseColor.setAlpha(255);       // uAlpha -- an icon is never see-through

            // .obj/.fbx carry no embedded images, so their buffers arrive with
            // nothing in slot 0 and would photograph as a black silhouette.
            // A white albedo turns that into a readable clay render instead.
            // (A placed prop gets its real maps from StaticProp::textures, which
            // an unplaced mesh has no way to know.)
            if (!m.getTexture(0) && s_whitePixel)
            {
                m.setTexture(0, s_whitePixel);
                ++untextured;
            }
        }
        if (untextured > 0)
            spdlog::debug("PropIconCache: {} of {} buffer(s) had no diffuse map; "
                          "icon uses a white albedo for those",
                          untextured, node->getMaterialCount());

        // Leaf cards need their canopy normals or they shade as flat quads.
        if (FoliagePrep::usesFoliageShader(node))
        {
            node->setMaterialFlag(EMF_BACK_FACE_CULLING, false);
            if (IAnimatedMesh* m = node->getMesh())
                FoliagePrep::prepareMesh(m, node);
        }
    }

    // Frame the box exactly: project its eight corners onto the camera basis
    // and solve for the nearest distance that still contains every one. Fitting
    // the bounding SPHERE instead is simpler but circumscribes the box, so a
    // prop that is not roughly spherical -- which is most of them -- ends up
    // sitting in a wide margin. The camera moves rather than the node being
    // scaled: scaling would change what the wind and parallax shaders see.
    void frameCamera(const aabbox3df& box)
    {
        const vector3df center = box.getCenter();

        vector3df dir = k_iconViewDir;    // camera sits along +dir from the subject
        dir.normalize();

        // Camera basis. 'fwd' points from the subject back towards the camera,
        // so a corner's fwd component is how much closer to the lens it is.
        vector3df worldUp(0.0f, 1.0f, 0.0f);
        vector3df right = worldUp.crossProduct(dir);
        if (right.getLengthSQ() < 1e-6f)           // looking straight down
            right = vector3df(1.0f, 0.0f, 0.0f);
        right.normalize();
        vector3df up = dir.crossProduct(right);
        up.normalize();

        const float halfFov  = (k_iconFovDeg * 0.5f) * (PI / 180.0f);
        const float tanHalf  = std::tan(halfFov);
        const float radius   = std::max(box.getExtent().getLength() * 0.5f, 0.0001f);

        float dist = 0.0f;
        for (int i = 0; i < 8; ++i)
        {
            const vector3df c = vector3df(
                (i & 1) ? box.MaxEdge.X : box.MinEdge.X,
                (i & 2) ? box.MaxEdge.Y : box.MinEdge.Y,
                (i & 4) ? box.MaxEdge.Z : box.MinEdge.Z) - center;

            const float x = c.dotProduct(right);
            const float y = c.dotProduct(up);
            const float z = c.dotProduct(dir);   // towards the camera

            // Aspect is 1:1, so the same half-angle bounds both axes.
            dist = std::max(dist, z + std::fabs(x) / tanHalf);
            dist = std::max(dist, z + std::fabs(y) / tanHalf);
        }
        dist *= 1.04f;                      // a little air, so nothing touches the edge
        dist = std::max(dist, radius * 0.1f + 0.001f);

        s_iconCam->setFOV(k_iconFovDeg * (PI / 180.0f));
        s_iconCam->setAspectRatio(1.0f);
        s_iconCam->setNearValue(std::max(0.001f, dist - radius * 1.5f));
        s_iconCam->setFarValue(dist + radius * 3.0f);
        s_iconCam->setPosition(center + dir * dist);
        s_iconCam->setTarget(center);
        s_iconCam->updateAbsolutePosition();

        RenderManager::Get()->setIconRigDistance(dist);
    }

    void markNoIcon(const std::string& meshPath)
    {
        s_entries[meshPath] = Entry{ 0, State::None };
        loadNoIconIndex();
        if (s_noIcon.insert(normalizeSlashes(meshPath)).second)
            writeNoIconIndex();
    }

    bool armNext()
    {
        while (!s_queue.empty())
        {
            const std::string path = s_queue.front();
            s_queue.pop_front();
            s_queued.erase(path);

            if (!ensureInfra())
                return false;

            RenderManager* rm = RenderManager::Get();

            // 'path' is the icon's key; for an entity preset the mesh is elsewhere.
            const auto        lookIt   = s_looks.find(path);
            const Look*       look     = lookIt != s_looks.end() ? &lookIt->second : nullptr;
            const std::string meshPath = look ? look->mesh : path;

            s_armedMeshWasCached = meshIsCached(meshPath);
            std::unordered_set<std::string> before = textureNameSnapshot();

            IAnimatedMesh* mesh = nullptr;
            {
                // Only cap for a mesh we are loading fresh; one already resident
                // keeps the full-resolution textures the open scene uploaded.
                RenderManager::ScopedTextureSizeCap cap(
                    s_armedMeshWasCached ? 0 : k_bakeTextureCap);
                mesh = rm->loadMesh(meshPath);
            }

            if (!mesh || mesh->getMeshBufferCount() == 0)
            {
                // "no buffers" is the normal verdict on an animation clip, and a
                // content tree holds hundreds; debug, or a bake buries the log.
                // A failure to load at all is worth a warning.
                if (mesh) spdlog::debug("PropIconCache: no icon for '{}' (no mesh buffers)", path);
                else      spdlog::warn ("PropIconCache: no icon for '{}' (failed to load)", path);
                markNoIcon(path);
                continue;   // try the next job in this same update
            }

            s_armedMeshRefs = mesh->getReferenceCount();

            IAnimatedMeshSceneNode* node = s_iconSM->addAnimatedMeshSceneNode(mesh);
            if (!node)
            {
                markNoIcon(path);
                continue;
            }
            node->setPosition(vector3df(0, 0, 0));
            node->setAnimationSpeed(0.0f);   // icons are a still, never frame 1 of a walk
            if (look)
            {
                // Before applyIconMaterials(), which fills an empty slot 0.
                // Not size-capped: they are evicted next frame anyway, and one
                // that has to stay (see teardownArmed) is then full resolution.
                for (const auto& t : look->textures)
                    if (ITexture* tex = rm->driver()->getTexture(t.second.c_str()))
                        node->setMaterialTexture(static_cast<u32>(t.first), tex);
            }
            applyIconMaterials(node);
            node->updateAbsolutePosition();

            frameCamera(node->getBoundingBox());

            // Everything the loader just uploaded, so teardown knows what is ours.
            s_armedNewTextures.clear();
            IVideoDriver* driver = rm->driver();
            for (u32 i = 0; i < driver->getTextureCount(); ++i)
            {
                if (ITexture* t = driver->getTextureByIndex(i))
                {
                    const std::string name = t->getName().getPath().c_str();
                    if (!before.count(name))
                        s_armedNewTextures.push_back(name);
                }
            }

            s_armedPath        = path;
            s_armedNode        = node;
            s_armedMesh        = mesh;
            s_armedRenderCount = rm->iconRenderCount();
            s_armed            = true;

            rm->setIconScene(s_iconSM, s_iconRTTBlack, s_iconRTTWhite);
            return true;
        }
        return false;
    }

    // ---------------------------------------------------------------------
    // Bake: read back and tear down
    // ---------------------------------------------------------------------

    // phong_perpixel writes LINEAR colour -- the scene RTT is float and
    // tonemap.frag does the sRGB encode at the end of the post chain. The icon
    // targets get none of that, so the encode happens here instead.
    u8 gammaLut(int linear)
    {
        static u8 lut[256];
        static bool built = false;
        if (!built)
        {
            for (int i = 0; i < 256; ++i)
            {
                const float v = std::pow(i / 255.0f, 1.0f / 2.2f);
                lut[i] = static_cast<u8>(std::min(255.0f, v * 255.0f + 0.5f));
            }
            built = true;
        }
        return lut[std::min(255, std::max(0, linear))];
    }

    // Composite the two passes into a straight-alpha image.
    //
    // Over black a pixel reads Cb = F (foreground, already premultiplied by its
    // own coverage); over white it reads Cw = F + (1-a). So a = 1 - (Cw - Cb),
    // and the un-premultiplied colour is Cb / a. Opaque pixels give Cw == Cb
    // and fall out as a = 1 with no division, which is nearly all of them.
    IImage* compositeMatte(IImage* black, IImage* white)
    {
        const dimension2du sz = black->getDimension();
        IImage* out = RenderManager::Get()->driver()->createImage(ECF_A8R8G8B8, sz);
        if (!out) return nullptr;

        for (u32 y = 0; y < sz.Height; ++y)
            for (u32 x = 0; x < sz.Width; ++x)
            {
                const SColor cb = black->getPixel(x, y);
                const SColor cw = white->getPixel(x, y);

                const int d[3] = { cw.getRed()   - cb.getRed(),
                                   cw.getGreen() - cb.getGreen(),
                                   cw.getBlue()  - cb.getBlue() };

                // Average the three channels: a single channel is noisier at
                // the 8-bit quantisation these targets store.
                int diff = (d[0] + d[1] + d[2] + 1) / 3;
                diff = std::min(255, std::max(0, diff));
                const int alpha = 255 - diff;

                if (alpha <= 2)                       // background
                {
                    out->setPixel(x, y, SColor(0, 0, 0, 0));
                    continue;
                }

                const float inv = 255.0f / static_cast<float>(alpha);
                const int r = static_cast<int>(cb.getRed()   * inv + 0.5f);
                const int g = static_cast<int>(cb.getGreen() * inv + 0.5f);
                const int b = static_cast<int>(cb.getBlue()  * inv + 0.5f);

                out->setPixel(x, y, SColor(static_cast<u32>(alpha),
                                           gammaLut(r), gammaLut(g), gammaLut(b)));
            }
        return out;
    }

    bool saveIcon(const std::string& meshPath)
    {
        IVideoDriver* driver = RenderManager::Get()->driver();

        // lock() on an RTT downloads it with glGetTexImage (COpenGLTexture.cpp),
        // which is what createImage() relies on here.
        IImage* black = driver->createImage(s_iconRTTBlack, position2di(0, 0), s_iconRTTBlack->getSize());
        IImage* white = driver->createImage(s_iconRTTWhite, position2di(0, 0), s_iconRTTWhite->getSize());
        if (!black || !white)
        {
            if (black) black->drop();
            if (white) white->drop();
            spdlog::warn("PropIconCache: could not read the icon targets back for '{}'", meshPath);
            return false;
        }

        IImage* img = compositeMatte(black, white);
        black->drop();
        white->drop();
        if (!img)
        {
            spdlog::warn("PropIconCache: could not composite the icon matte for '{}'", meshPath);
            return false;
        }

        const std::string finalPath = iconPathFor(meshPath);
        // ".tmp" goes BEFORE the extension: writeImageToFile() picks its writer
        // by extension, so "icon.png.tmp" matches no writer and fails silently.
        const std::string tmpPath   = finalPath.substr(0, finalPath.size() - 4) + ".tmp.png";

        boost::system::error_code ec;
        fs::create_directories(fs::path(finalPath).parent_path(), ec);

        const bool ok = driver->writeImageToFile(img, tmpPath.c_str());
        img->drop();

        if (!ok)
        {
            spdlog::warn("PropIconCache: writeImageToFile failed for '{}'", tmpPath);
            fs::remove(tmpPath, ec);
            return false;
        }

        // Temp-then-rename, so an interrupted bake never leaves a truncated or
        // zero-byte PNG behind to be cached as a permanently broken icon.
        if (fs::file_size(tmpPath, ec) == 0 || ec)
        {
            fs::remove(tmpPath, ec);
            return false;
        }
        fs::remove(finalPath, ec);
        fs::rename(tmpPath, finalPath, ec);
        return !ec;
    }

    void teardownArmed()
    {
        RenderManager* rm = RenderManager::Get();
        rm->clearIconScene();

        // ORDER MATTERS. SMaterial holds its textures as raw pointers with no
        // grab(), so removeTexture() while a live mesh buffer still points at
        // one leaves a dangling pointer. Node, then mesh, then textures.
        if (s_armedNode) { s_armedNode->remove(); s_armedNode = nullptr; }

        // Clicking an entry places it, and the click can land in the one frame
        // its own icon is being baked. The scene then draws this very mesh, and
        // evicting its textures would leave that node with dangling pointers. A
        // reference we did not take is how that shows; keep everything.
        const bool inUse = s_armedMesh && s_armedMesh->getReferenceCount() > s_armedMeshRefs;
        if (inUse)
            spdlog::info("PropIconCache: '{}' went into use during its bake; not evicting it",
                         s_armedPath);

        if (s_armedMesh && !s_armedMeshWasCached && !inUse)
            rm->sceneManager()->getMeshCache()->removeMesh(s_armedMesh);
        s_armedMesh = nullptr;

        // A cached mesh uploaded nothing itself, so for one of those the list is
        // only what a Look loaded.
        if (!inUse)
        {
            IVideoDriver* driver = rm->driver();
            for (const std::string& name : s_armedNewTextures)
                if (ITexture* t = driver->findTexture(name.c_str()))
                    driver->removeTexture(t);
        }
        s_armedNewTextures.clear();

        s_armed = false;
        s_armedPath.clear();
    }

    // ---------------------------------------------------------------------
    // Disk probe
    // ---------------------------------------------------------------------

    // Is there a usable icon file? A zero-byte PNG counts as a miss and is
    // deleted rather than cached as a permanently broken icon.
    bool iconOnDisk(const std::string& meshPath)
    {
        const std::string iconPath = iconPathFor(meshPath);
        boost::system::error_code ec;

        if (!fs::exists(iconPath, ec) || ec)
            return false;
        if (fs::file_size(iconPath, ec) == 0 || ec)
        {
            fs::remove(iconPath, ec);
            return false;
        }
        return true;
    }

    // Returns the loaded GL texture name, or 0. Only call this for an icon that
    // is about to be DRAWN: uploading one costs ~85 KB of VRAM, so a folder
    // nobody has opened should not pay for its icons.
    unsigned int tryLoadIcon(const std::string& meshPath)
    {
        if (!iconOnDisk(meshPath)) return 0;

        ITexture* tex = RenderManager::Get()->driver()->getTexture(iconPathFor(meshPath).c_str());
        if (!tex) return 0;
        return static_cast<COpenGLTexture*>(tex)->getOpenGLTextureName();
    }

    void enqueue(const std::string& meshPath)
    {
        if (s_queued.insert(meshPath).second)
            s_queue.push_back(meshPath);
    }

    void forget(const std::string& meshPath)
    {
        boost::system::error_code ec;
        const std::string iconPath = iconPathFor(meshPath);

        // Drop the driver's cached copy too, or getTexture() hands back the old
        // image after the file on disk has been replaced.
        if (ITexture* t = RenderManager::Get()->driver()->findTexture(iconPath.c_str()))
            RenderManager::Get()->driver()->removeTexture(t);

        fs::remove(iconPath, ec);

        loadNoIconIndex();
        if (s_noIcon.erase(normalizeSlashes(meshPath)) > 0)
            writeNoIconIndex();

        s_entries.erase(meshPath);
    }

} // anonymous namespace

// -------------------------------------------------------------------------
// Public interface
// -------------------------------------------------------------------------

void update()
{
    RenderManager* rm = RenderManager::Get();
    if (!rm || !rm->driver()) return;

    if (s_armed)
    {
        // Wait for the icon pass to have actually run. Comparing the counter
        // rather than assuming "next frame" keeps this correct whichever order
        // the engine loop builds UI and draws in.
        if (rm->iconRenderCount() == s_armedRenderCount)
            return;

        const std::string path = s_armedPath;
        const bool ok = saveIcon(path);
        teardownArmed();

        if (ok)
            s_entries[path] = Entry{ tryLoadIcon(path), State::Ready };
        else
        {
            spdlog::warn("PropIconCache: failed to write the icon for '{}'", path);
            markNoIcon(path);
        }
    }

    if (!s_armed)
        armNext();
}

unsigned int iconFor(const std::string& meshPath)
{
    auto it = s_entries.find(meshPath);
    if (it != s_entries.end())
    {
        // A Ready entry whose texture was dropped from the driver cache
        // (material editor purge, scene reload) reloads itself.
        if (it->second.st == State::Ready && it->second.tex == 0)
            it->second.tex = tryLoadIcon(meshPath);
        return it->second.tex;
    }

    // First sight of this mesh: one disk probe, then never again.
    if (unsigned int tex = tryLoadIcon(meshPath))
    {
        s_entries[meshPath] = Entry{ tex, State::Ready };
        return tex;
    }

    if (markedNoIcon(meshPath))
    {
        s_entries[meshPath] = Entry{ 0, State::None };
        return 0;
    }

    s_entries[meshPath] = Entry{ 0, State::Queued };
    enqueue(meshPath);
    return 0;
}

void setLook(const std::string& key, const Look& look)
{
    auto it = s_looks.find(key);
    if (it != s_looks.end())
    {
        if (it->second == look)
            return;
        it->second = look;
        requestRebake(key);
        return;
    }
    s_looks[key] = look;

    // First sight this session: an icon older than the file that defines it was
    // baked from something else. Only dropped here; iconFor() queues the bake
    // when something wants to draw it.
    boost::system::error_code ec;
    const std::string iconPath = iconPathFor(key);
    if (!fs::exists(iconPath, ec) || ec)
        return;
    const std::time_t iconTime   = fs::last_write_time(iconPath, ec);
    if (ec) return;
    const std::time_t sourceTime = fs::last_write_time(look.source, ec);
    if (!ec && sourceTime > iconTime)
        forget(key);
}

void requestRebake(const std::string& meshPath)
{
    forget(meshPath);
    s_entries[meshPath] = Entry{ 0, State::Queued };
    enqueue(meshPath);
}

void enqueueMissing(const std::vector<std::string>& meshPaths)
{
    for (const std::string& p : meshPaths)
    {
        auto it = s_entries.find(p);
        if (it != s_entries.end() && it->second.st != State::Unknown)
            continue;                       // already Ready, Queued or None

        // Deliberately a file-existence test, not tryLoadIcon(): queueing a
        // bake must not upload every already-baked icon in the tree as a side
        // effect. They load when something draws them.
        if (iconOnDisk(p))  continue;
        if (markedNoIcon(p)) { s_entries[p] = Entry{ 0, State::None }; continue; }

        s_entries[p] = Entry{ 0, State::Queued };
        enqueue(p);
    }
    spdlog::info("PropIconCache: {} icon(s) queued", s_queue.size());
}

void rebakeAll(const std::vector<std::string>& meshPaths)
{
    for (const std::string& p : meshPaths)
        forget(p);   // also clears any no-icon verdict, so they are all retried
    for (const std::string& p : meshPaths)
    {
        s_entries[p] = Entry{ 0, State::Queued };
        enqueue(p);
    }
    spdlog::info("PropIconCache: re-baking {} icon(s)", s_queue.size());
}

int pending()
{
    return static_cast<int>(s_queue.size()) + (s_armed ? 1 : 0);
}

const std::string& currentJob()
{
    static const std::string empty;
    return s_armed ? s_armedPath : empty;
}

void shutdown()
{
    s_queue.clear();
    s_queued.clear();

    if (s_armed)
        teardownArmed();

    if (RenderManager::Get())
        RenderManager::Get()->clearIconScene();

    if (RenderManager::Get() && RenderManager::Get()->driver())
    {
        if (s_iconRTTBlack) { RenderManager::Get()->driver()->removeTexture(s_iconRTTBlack); s_iconRTTBlack = nullptr; }
        if (s_iconRTTWhite) { RenderManager::Get()->driver()->removeTexture(s_iconRTTWhite); s_iconRTTWhite = nullptr; }
        if (s_whitePixel)   { RenderManager::Get()->driver()->removeTexture(s_whitePixel);   s_whitePixel   = nullptr; }
    }
    if (s_iconSM)
    {
        s_iconSM->drop();
        s_iconSM  = nullptr;
        s_iconCam = nullptr;
    }
    s_entries.clear();
    // s_looks stays: EntityVisual registers a look once and keeps using its key.
}

} // namespace PropIconCache
