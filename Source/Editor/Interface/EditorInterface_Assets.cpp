#include "EditorInterface.h"
#include "EditorInterface_Internal.h"

#include "Editor/EditorState.h"
#include "Engine/Resource/FilePaths.h"
#include "Utility/Utility.h"

#include <IMGUI/imgui.h>
#include <irrlicht/source/Irrlicht/COpenGLTexture.h>
#include <IReadFile.h>
#include <IImage.h>
#include "Engine/Interface/ImGuiExtensions.h"

#include "Engine/Engine.h"
#include "Game/Components.h"
#include "Engine/Prop/PropManager.h"
#include "Engine/Resource/MaterialLibrary.h"
#include "Editor/EntityVisual.h"
#include "Editor/PropIconCache.h"
#include "Editor/SpawnDragDrop.h"

#include <spdlog/spdlog.h>

#include <boost/range/iterator_range.hpp>
#include <boost/filesystem.hpp>

#include <string>
#include <vector>
#include <deque>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <fstream>
#include <iterator>
#include <cstring>

using namespace boost;
using namespace filesystem;

// ---------------------------------------------------------------------------
// Module-local asset list state
// ---------------------------------------------------------------------------
static std::vector<std::string> m_entityList, m_prefabList, m_meshList;
static std::vector<irr::video::ITexture*> m_imageEntityIconList;

static bool m_hasLoadedEntityList  = false;
static bool m_hasLoadedPrefabList  = false;
static bool m_hasLoadedMeshList    = false;

// ---------------------------------------------------------------------------
// Texture browser — folder tree + thumbnail grid
// ---------------------------------------------------------------------------

// Recursive folder tree over content/texture/, same shape as PropMeshFolder.
// files holds bare filenames (with extension) that live directly in that folder.
struct TextureFolder
{
    std::map<std::string, TextureFolder> subfolders;
    std::vector<std::string> files;
};
static TextureFolder s_textureRoot;
static bool          s_textureTreeLoaded    = false;
static std::string   s_texCurrentFolderPath; // "" == content/texture/ root

static void s_insertTextureFile(TextureFolder& folder,
    const std::vector<std::string>& parts, size_t idx)
{
    if (idx == parts.size() - 1)
    {
        folder.files.push_back(parts[idx]);
        return;
    }
    s_insertTextureFile(folder.subfolders[parts[idx]], parts, idx + 1);
}

// ---------------------------------------------------------------------------
// Thumbnail pipeline — decode on workers, upload on the main thread
// ---------------------------------------------------------------------------
//
// The browser used to call driver()->getTexture() straight from the grid, which
// decodes the FULL-RESOLUTION source and uploads it, on the main thread: 87 ms
// an icon measured over `content/texture/terrain`, so a screenful cost seconds
// and one frame peaked at 1.7 s. Phase 0 (the clipper in the grid draw) bounded
// how many icons a browse asks for; this is what makes each one cheap.
//
// Split:
//   main thread  resolve the path (.mat -> its albedo), stamp a generation,
//                push a request
//   worker       read the bytes, decode, box-average down to 128 px, push the
//                pixels back
//   main thread  createImage + memcpy + addTexture -- ~64 KB, a fraction of a ms
//
// What deliberately stays on the main thread, and why:
//   * everything OpenGL. One HGLRC made current per window DC in turn
//     (RenderManager.cpp, m_mainHGLRC); a shared context via wglShareLists is
//     not worth the risk against the known NVIDIA present problems.
//   * FileSystem->createAndOpenFile -- CFileSystem carries a mutable working
//     directory and archive list. Workers read with std::ifstream and wrap the
//     bytes in their own IReadFile (ThumbMemFile below).
//   * the driver texture cache -- findTexture/addTexture sort a shared array.
//   * MaterialLibrary. getDef() inserts into m_defs and can hit the disk, so a
//     .mat is resolved to a plain image path at QUEUE time and the worker never
//     sees the library at all.
// Only CNullDriver::createImageFromFile(IReadFile*) crosses over: it just walks
// the SurfaceLoader array, which is written once in the driver ctor, and the
// PNG/JPG/TGA loaders hold no mutable statics.
//
// The same worker-makes-pixels / main-thread-uploads split LightmapBaker
// already uses (g_pendingUploads + g_uploadMutex -> flushPendingUploads).

struct TextureThumbnail
{
    ImTextureID texId    = 0;
    bool        loaded   = false; // load attempt finished (texId may still be 0 on failure)
    irr::u64    lastUsed = 0;     // s_thumbUseClock when the grid last asked for it (LRU)
};
static std::unordered_map<std::string, TextureThumbnail> s_thumbCache;

// Icon edge in pixels. The grid draws them at 64 * dpi, so 128 has a little
// headroom for a high-dpi screen and still costs only 64 KB a texture.
static const irr::u32 k_thumbPixels = 128;

// Uploads drained per frame. Phase 0 had to cap this at 6 because each one was
// a full-resolution decode; a 128x128 createImage + memcpy + glTexImage2D is
// cheap enough that the cap is now about keeping one frame tidy, not survival.
static const size_t k_thumbUploadsPerFrame = 16;

// How many icon textures may be live at once (Phase 2).
//
// 128x128 RGBA plus mips is ~87 KB, so the whole 4593-file library would be
// ~390 MB if nothing ever went -- small next to the 32 GB the pre-Phase-1 path
// would have held, but still too much to leave growing all session. 1024 is
// ~89 MB and about twenty screenfuls, so scrolling a folder and coming back
// never evicts anything you can see.
//
// Eviction is cheap to undo precisely because of the disk cache below: a
// re-visit re-reads 64 KB instead of re-decoding a 4096-square PNG. The two
// halves of Phase 2 only make sense together.
//
// Settable with `thumbcache cap <n>`, which is how the eviction path gets
// exercised without browsing a thousand icons, and a knob for a machine with
// less VRAM to spare than this one.
static size_t s_thumbLiveCap = 1024;

// Driver textures that the thumbnail loader itself created, in load order.
// Phase 0 had to watch getTextureCount() to tell these apart from the scene's
// own; now every one of them is named "@thumb:<path>" and belongs to the grid
// by construction, so nothing else can ever point at one.
static std::vector<irr::video::ITexture*> s_thumbOwnedTextures;

// Monotonic "when was this last wanted" counter, and the value it held at the
// start of the previous frame. Anything touched since then was on screen last
// frame and is never evicted, however old its stamp looks.
static irr::u64 s_thumbUseClock      = 0;
static irr::u64 s_thumbFrameMark     = 0;
static irr::u64 s_thumbPrevFrameMark = 0;

static std::string s_thumbTextureName(const std::string& key)
{
    // A prefix the real asset cache can never produce. addTexture() does not
    // replace an existing name, so a collision would silently leave two
    // textures under one name (see the note at LightmapBaker.cpp:1527), and
    // the eviction below needs to be able to recognise its own.
    return "@thumb:" + key;
}

// ---------------------------------------------------------------------------
// Disk cache (Phase 2)
// ---------------------------------------------------------------------------
//
// Phase 1 made the first browse of a folder cost worker time instead of frame
// time. This makes the SECOND browse cost almost nothing: `terrain/PBR` is
// ~9 s of decode for the whole folder, against 292 sequential 64 KB reads.
//
// One file per icon under Binaries/cache/thumbs/, named for a hash of
// path + mtime + size, so editing a texture simply produces a different name
// and the icon is rebuilt. The stale file is left behind until `thumbcache
// clear`; that is the trade for never having to validate a hit.
//
// Read and written by the WORKER, with plain ifstream/ofstream. That is the
// whole reason the format is this dull: no IFileSystem (mutable working
// directory and archive list), no PNG encoder, no shared state. A torn file
// from a crash mid-write fails the header or the length check on read and is
// treated as a miss.
//
//   'T','H','M','2' | u32 edge | u32 w | u32 h | u32 pathLen | char path[] | u32 argb[w*h]
//
// `edge` is k_thumbPixels: change the icon size and every cached file is a
// miss rather than a wrong-sized icon. `path` is stored so a hash collision
// cannot serve one texture's pixels under another's name.
static const char   k_thumbCacheMagic[4] = { 'T', 'H', 'M', '2' };
static const char*  k_thumbCacheDir      = "cache/thumbs";
static bool         s_thumbCacheEnabled  = true;   // `thumbcache off` for A/B timing

static std::string s_thumbCachePath(const std::string& imagePath)
{
    // FNV-1a over path + mtime + size. Not a security hash: a collision costs
    // one wasted decode, because the stored path is checked on read.
    boost::system::error_code ec;
    const std::time_t mtime = boost::filesystem::last_write_time(imagePath, ec);
    const irr::u64    size  = ec ? 0 : (irr::u64)boost::filesystem::file_size(imagePath, ec);
    if (ec)
        return std::string();

    std::string key = imagePath + "|" + std::to_string((irr::s64)mtime) + "|" + std::to_string(size);
    irr::u64 h = 1469598103934665603ULL;
    for (char c : key)
    {
        h ^= (irr::u64)(unsigned char)c;
        h *= 1099511628211ULL;
    }

    char name[32];
    snprintf(name, sizeof(name), "%016llx.thm", (unsigned long long)h);
    return std::string(k_thumbCacheDir) + "/" + name;
}

// --- worker-side request / result -----------------------------------------

struct ThumbRequest
{
    std::string key;        // cache key: whatever the grid showed (.mat or image)
    std::string imagePath;  // the image to actually decode, resolved on the main thread
    irr::u32    generation = 0;
};

struct ThumbResult
{
    std::string           key;
    irr::u32              generation = 0;
    irr::u32              w = 0, h = 0;
    bool                  fromCache  = false; // served by the disk cache, not decoded
    std::vector<irr::u32> argb;               // empty == could not be decoded
};

static bool s_thumbCacheRead(const std::string& cacheFile, const std::string& imagePath,
                             ThumbResult& out)
{
    std::ifstream in(cacheFile.c_str(), std::ios::binary);
    if (!in)
        return false;

    char magic[4];
    irr::u32 edge = 0, w = 0, h = 0, pathLen = 0;
    in.read(magic, 4);
    in.read((char*)&edge, 4);
    in.read((char*)&w, 4);
    in.read((char*)&h, 4);
    in.read((char*)&pathLen, 4);
    if (!in || memcmp(magic, k_thumbCacheMagic, 4) != 0 || edge != k_thumbPixels)
        return false;
    if (w == 0 || h == 0 || w > k_thumbPixels || h > k_thumbPixels)
        return false;
    if (pathLen == 0 || pathLen > 4096)
        return false;

    std::string path(pathLen, '\0');
    in.read(&path[0], pathLen);
    if (!in || path != imagePath)
        return false;          // hash collision, or a renamed file -- decode instead

    out.w = w;
    out.h = h;
    out.argb.resize((size_t)w * h);
    in.read((char*)out.argb.data(), (std::streamsize)out.argb.size() * 4);
    if (in.gcount() != (std::streamsize)out.argb.size() * 4)
    {
        out.argb.clear();      // short file: a torn write, treat as a miss
        out.w = out.h = 0;
        return false;
    }
    return true;
}

static void s_thumbCacheWrite(const std::string& cacheFile, const std::string& imagePath,
                              const ThumbResult& res)
{
    std::ofstream out(cacheFile.c_str(), std::ios::binary | std::ios::trunc);
    if (!out)
        return;
    const irr::u32 edge    = k_thumbPixels;
    const irr::u32 pathLen = (irr::u32)imagePath.size();
    out.write(k_thumbCacheMagic, 4);
    out.write((const char*)&edge, 4);
    out.write((const char*)&res.w, 4);
    out.write((const char*)&res.h, 4);
    out.write((const char*)&pathLen, 4);
    out.write(imagePath.data(), (std::streamsize)pathLen);
    out.write((const char*)res.argb.data(), (std::streamsize)res.argb.size() * 4);
}

static std::mutex               s_thumbMutex;
static std::condition_variable  s_thumbCv;
static std::deque<ThumbRequest> s_thumbRequests;   // guarded by s_thumbMutex
static std::vector<ThumbResult> s_thumbResults;    // guarded by s_thumbMutex
static int                      s_thumbBusy  = 0;  // taken by a worker, not yet delivered
static bool                     s_thumbStop  = false;
static std::vector<std::thread> s_thumbWorkers;
static irr::video::IVideoDriver* s_thumbDriver = nullptr; // captured on the main thread

// Bumped by s_wipeThumbnails(). Results stamped with an older generation are
// thrown away on arrival, so a benchmark re-run never counts a decode that was
// already in flight when it started. Workers do not check it mid-decode --
// cancelling a 200 ms decode saves nothing worth the complexity.
static irr::u32 s_thumbGeneration = 1;

// An IReadFile over a buffer the worker owns. Irrlicht's own
// createMemoryReadFile() would do, but it lives on IFileSystem, which is
// exactly the object that must not be touched off the main thread -- and this
// is five methods.
class ThumbMemFile : public irr::io::IReadFile
{
public:
    ThumbMemFile(const std::vector<char>& data, const irr::io::path& name)
        : m_data(data), m_name(name) {}

    virtual irr::s32 read(void* buffer, irr::u32 sizeToRead)
    {
        const long left = (long)m_data.size() - m_pos;
        const long take = (std::min)((long)sizeToRead, left > 0 ? left : 0L);
        if (take > 0)
            memcpy(buffer, m_data.data() + m_pos, (size_t)take);
        m_pos += take;
        return (irr::s32)take;
    }
    virtual bool seek(long finalPos, bool relativeMovement = false)
    {
        const long p = relativeMovement ? m_pos + finalPos : finalPos;
        if (p < 0 || p > (long)m_data.size())
            return false;
        m_pos = p;
        return true;
    }
    virtual long getSize() const { return (long)m_data.size(); }
    virtual long getPos()  const { return m_pos; }
    virtual const irr::io::path& getFileName() const { return m_name; }

private:
    const std::vector<char>& m_data;
    irr::io::path            m_name;
    long                     m_pos = 0;
};

// Area-average the whole source into the icon.
//
// Do NOT reach for copyToScaling() here: it is NEAREST NEIGHBOUR (CImage.cpp
// picks Data + ((s32)sx)*BytesPerPixel with no filtering at all), so 4096 -> 128
// in one call keeps 1 texel in 1024, and so does successive halving. A texture
// picker whose icons are sampling noise has no reason to exist.
// copyToScalingBoxFilter() does average correctly but goes through virtual
// getPixel() for every sample; this reads each source texel exactly once and
// takes the raw pointer for the two formats the PNG/JPG/TGA loaders actually
// produce.
static void s_boxDownsample(irr::video::IImage* img, irr::u32* dst, irr::u32 dw, irr::u32 dh)
{
    const irr::core::dimension2d<irr::u32> s = img->getDimension();
    const irr::video::ECOLOR_FORMAT        fmt = img->getColorFormat();
    const irr::u32  pitch = img->getPitch();
    const irr::u8*  base  = (const irr::u8*)img->lock();
    const bool fast32 = base != nullptr && fmt == irr::video::ECF_A8R8G8B8;
    const bool fast24 = base != nullptr && fmt == irr::video::ECF_R8G8B8;

    for (irr::u32 y = 0; y < dh; ++y)
    {
        const irr::u32 y0 = (irr::u32)((irr::u64)y * s.Height / dh);
        irr::u32       y1 = (irr::u32)((irr::u64)(y + 1) * s.Height / dh);
        if (y1 <= y0) y1 = y0 + 1;

        for (irr::u32 x = 0; x < dw; ++x)
        {
            const irr::u32 x0 = (irr::u32)((irr::u64)x * s.Width / dw);
            irr::u32       x1 = (irr::u32)((irr::u64)(x + 1) * s.Width / dw);
            if (x1 <= x0) x1 = x0 + 1;

            irr::u64 a = 0, r = 0, g = 0, b = 0, n = 0;
            for (irr::u32 sy = y0; sy < y1; ++sy)
            {
                if (fast32)
                {
                    const irr::u32* row = (const irr::u32*)(base + (size_t)sy * pitch);
                    for (irr::u32 sx = x0; sx < x1; ++sx)
                    {
                        const irr::u32 c = row[sx];
                        a += (c >> 24) & 0xFF; r += (c >> 16) & 0xFF;
                        g += (c >>  8) & 0xFF; b +=  c        & 0xFF;
                        ++n;
                    }
                }
                else if (fast24)
                {
                    // CImage::getPixel reads ECF_R8G8B8 as SColor(255,p[0],p[1],p[2]),
                    // i.e. R,G,B in memory order -- not the BGR the name suggests.
                    const irr::u8* row = base + (size_t)sy * pitch;
                    for (irr::u32 sx = x0; sx < x1; ++sx)
                    {
                        const irr::u8* p = row + (size_t)sx * 3;
                        r += p[0]; g += p[1]; b += p[2]; a += 255;
                        ++n;
                    }
                }
                else
                {
                    // 16-bit and anything exotic: let CImage do the conversion.
                    for (irr::u32 sx = x0; sx < x1; ++sx)
                    {
                        const irr::video::SColor c = img->getPixel(sx, sy);
                        a += c.getAlpha(); r += c.getRed();
                        g += c.getGreen(); b += c.getBlue();
                        ++n;
                    }
                }
            }
            if (n == 0) n = 1;
            dst[(size_t)y * dw + x] = ((irr::u32)(a / n) << 24)
                                    | ((irr::u32)(r / n) << 16)
                                    | ((irr::u32)(g / n) <<  8)
                                    |  (irr::u32)(b / n);
        }
    }

    if (base)
        img->unlock();
}

static void s_decodeThumbnail(const std::string& path, ThumbResult& out)
{
    // Disk cache first. A hit is one sequential 64 KB read against a decode
    // that runs 30-200 ms, which is what makes the second visit to a folder
    // feel instant. Both the stat and the read are plain ifstream work and are
    // re-entrant; nothing here touches IFileSystem or the driver cache.
    const std::string cacheFile = s_thumbCacheEnabled ? s_thumbCachePath(path) : std::string();
    if (!cacheFile.empty() && s_thumbCacheRead(cacheFile, path, out))
    {
        out.fromCache = true;
        return;
    }

    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in)
        return;
    std::vector<char> bytes((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
    if (bytes.empty() || !s_thumbDriver)
        return;

    // The loaders pick themselves by file extension, so the name has to be real.
    ThumbMemFile* file = new ThumbMemFile(bytes, irr::io::path(path.c_str()));
    irr::video::IImage* img = s_thumbDriver->createImageFromFile(file);
    file->drop();
    if (!img)
        return;

    const irr::core::dimension2d<irr::u32> src = img->getDimension();
    if (src.Width == 0 || src.Height == 0)
    {
        img->drop();
        return;
    }

    // Never upscale: a 32x32 decal icon stays 32x32 and crisp, and the grid
    // stretches it the same way it always did.
    out.w = (std::min)(k_thumbPixels, src.Width);
    out.h = (std::min)(k_thumbPixels, src.Height);
    out.argb.assign((size_t)out.w * out.h, 0);
    s_boxDownsample(img, out.argb.data(), out.w, out.h);
    img->drop();

    if (!cacheFile.empty())
        s_thumbCacheWrite(cacheFile, path, out);
}

static void s_thumbWorkerMain()
{
    for (;;)
    {
        ThumbRequest req;
        {
            std::unique_lock<std::mutex> lock(s_thumbMutex);
            s_thumbCv.wait(lock, [] { return s_thumbStop || !s_thumbRequests.empty(); });
            if (s_thumbStop)
                return;
            req = std::move(s_thumbRequests.front());
            s_thumbRequests.pop_front();
            ++s_thumbBusy;
        }

        ThumbResult res;
        res.key        = req.key;
        res.generation = req.generation;
        s_decodeThumbnail(req.imagePath, res);

        {
            std::lock_guard<std::mutex> lock(s_thumbMutex);
            --s_thumbBusy;
            s_thumbResults.push_back(std::move(res));
        }
    }
}

// Made on the main thread, once: create_directories touches the shared
// filesystem state the workers must stay away from. Deliberately NOT gated on
// s_thumbCacheEnabled -- `thumbcache off` is a run-time switch, and the first
// browse of a session may well happen while it is off.
static void s_ensureThumbCacheDir()
{
    static bool tried = false;
    if (tried)
        return;
    tried = true;

    boost::system::error_code ec;
    boost::filesystem::create_directories(k_thumbCacheDir, ec);
    if (ec)
    {
        s_thumbCacheEnabled = false;
        spdlog::warn("Texture browser: cannot create {} ({}), icons will not be cached to disk",
                     k_thumbCacheDir, ec.message());
    }
}

static void s_ensureThumbWorkers()
{
    if (!s_thumbWorkers.empty())
        return;

    s_thumbDriver = RenderManager::Get() ? RenderManager::Get()->driver() : nullptr;
    if (!s_thumbDriver)
        return;

    // Two on a typical box. Four concurrent 4096-square decodes are already
    // ~256 MB of transient allocation, and the point is to leave the main thread
    // alone rather than to saturate the machine -- the editor still has a frame
    // to render while this runs.
    unsigned int n = std::thread::hardware_concurrency() / 4;
    if (n < 1) n = 1;
    if (n > 4) n = 4;

    {
        std::lock_guard<std::mutex> lock(s_thumbMutex);
        s_thumbStop = false;
    }
    for (unsigned int i = 0; i < n; ++i)
        s_thumbWorkers.emplace_back(s_thumbWorkerMain);

    spdlog::info("Texture browser: {} thumbnail decode worker(s) started", n);
}

// Stops the workers and drops anything still in flight. Must run before the
// driver does: a worker mid-decode holds an IImage the driver allocated, and
// this engine already carries one shutdown scar from an object outliving the
// driver (the shader-callback UAF). Restartable -- the browser spins the pool
// back up on the next icon.
void shutdownTextureThumbnails()
{
    {
        std::lock_guard<std::mutex> lock(s_thumbMutex);
        s_thumbStop = true;
        s_thumbRequests.clear();
    }
    s_thumbCv.notify_all();
    for (auto& t : s_thumbWorkers)
        if (t.joinable())
            t.join();
    s_thumbWorkers.clear();

    std::lock_guard<std::mutex> lock(s_thumbMutex);
    s_thumbResults.clear();
    s_thumbBusy   = 0;
    s_thumbDriver = nullptr;
}

// ---------------------------------------------------------------------------
// Thumbnail load instrumentation
// ---------------------------------------------------------------------------
// A "burst" is one idle -> busy -> idle cycle of the pipeline, i.e. what you see
// when a folder is opened. loadMs is MAIN-THREAD time only, because that is the
// number the editor's frame rate is made of; wallMs is how long the fill took,
// which is now mostly worker time and does not stall anything.
struct ThumbBurstStats
{
    bool     running      = false;
    double   loadMs       = 0.0;   // main-thread ms inside s_processThumbnailQueue
    double   worstFrameMs = 0.0;
    double   wallMs       = 0.0;   // first queue entry -> pipeline empty
    int      loads        = 0;     // icons uploaded
    int      queued       = 0;     // paths enqueued (the Phase 0 headline number)
    int      cacheHits    = 0;     // of those loads, served by the disk cache
    int      frames       = 0;     // frames that did at least one upload
    std::chrono::steady_clock::time_point start;
};
static ThumbBurstStats s_thumbBurst;   // burst in flight
static ThumbBurstStats s_thumbLast;    // last completed burst, for the UI line

// Returns a resolved ImTextureID, or 0 if the thumbnail hasn't loaded yet (queues it).
static ImTextureID s_getOrQueueThumbnail(const std::string& fullPath)
{
    // A pending entry sits in the cache with texId 0, which is both the "draw a
    // placeholder" answer and what stops the same path being queued twice.
    auto it = s_thumbCache.find(fullPath);
    if (it != s_thumbCache.end())
    {
        it->second.lastUsed = ++s_thumbUseClock;   // keeps it out of the LRU's reach
        return it->second.texId;
    }

    // Resolve a material to a plain image path HERE. getDef() mutates m_defs and
    // can read the disk, so it must not happen on a worker.
    std::string imagePath = fullPath;
    if (MaterialLibrary::isMaterialFile(fullPath))
    {
        const MaterialDef& def = MaterialLibrary::Get().getDef(fullPath);
        imagePath = MaterialLibrary::resolveMapPath(def, def.albedo);
    }

    TextureThumbnail fresh;
    fresh.lastUsed = ++s_thumbUseClock;
    s_thumbCache[fullPath] = fresh;

    if (imagePath.empty())
    {
        // Nothing to decode (a .mat with no albedo). Settle it now rather than
        // round-tripping a worker to learn the same thing.
        s_thumbCache[fullPath].loaded = true;
        return 0;
    }

    s_ensureThumbCacheDir();
    s_ensureThumbWorkers();

    if (!s_thumbBurst.running)
    {
        s_thumbBurst         = ThumbBurstStats{};
        s_thumbBurst.running = true;
        s_thumbBurst.start   = std::chrono::steady_clock::now();
    }
    s_thumbBurst.queued++;

    ThumbRequest req;
    req.key        = fullPath;
    req.imagePath  = imagePath;
    req.generation = s_thumbGeneration;
    {
        std::lock_guard<std::mutex> lock(s_thumbMutex);
        s_thumbRequests.push_back(std::move(req));
    }
    s_thumbCv.notify_one();
    return 0;
}

// Drop one resolved icon and the texture behind it, so the next draw re-queues
// it. The texture has to go as well: addTexture() never replaces an existing
// name, so leaving "@thumb:<path>" in the driver cache would quietly put two
// textures under one name and leak the first.
static void s_dropThumbnail(const std::string& key)
{
    if (s_thumbCache.erase(key) == 0)
        return;

    irr::video::IVideoDriver* driver = RenderManager::Get() ? RenderManager::Get()->driver() : nullptr;
    if (!driver)
        return;

    irr::video::ITexture* tex = driver->findTexture(s_thumbTextureName(key).c_str());
    if (!tex)
        return;

    s_thumbOwnedTextures.erase(
        std::remove(s_thumbOwnedTextures.begin(), s_thumbOwnedTextures.end(), tex),
        s_thumbOwnedTextures.end());
    driver->removeTexture(tex);
}

// Hold the live icon set to s_thumbLiveCap by dropping the least recently
// drawn, so a long session browsing the whole library cannot keep growing.
//
// Runs at the TOP of the browser's draw, before a single cell is submitted:
// by then the previous frame has been rendered, so removing a GL texture can
// never pull it out from under a draw list that still references it.
//
// Nothing drawn last frame is ever a candidate, whatever its stamp says --
// that is what s_thumbPrevFrameMark is for. Without it, a window tall enough
// to show more than the cap would evict the icons it had just uploaded and
// re-queue them forever.
static void s_evictThumbnails()
{
    if (s_thumbOwnedTextures.size() <= s_thumbLiveCap)
        return;

    std::vector<std::pair<irr::u64, const std::string*>> candidates;
    candidates.reserve(s_thumbCache.size());
    for (const auto& kv : s_thumbCache)
    {
        if (kv.second.texId == 0)              // pending or failed: nothing to free
            continue;
        if (kv.second.lastUsed >= s_thumbPrevFrameMark)
            continue;                          // on screen last frame
        candidates.emplace_back(kv.second.lastUsed, &kv.first);
    }

    // Down to 90% rather than exactly the cap, so a steady scroll evicts in
    // batches instead of one texture every frame.
    size_t want = s_thumbOwnedTextures.size() - (s_thumbLiveCap * 9 / 10);
    if (want > candidates.size())
        want = candidates.size();
    if (want == 0)
        return;

    std::partial_sort(candidates.begin(), candidates.begin() + want, candidates.end(),
        [](const std::pair<irr::u64, const std::string*>& a,
           const std::pair<irr::u64, const std::string*>& b) { return a.first < b.first; });

    // Copy the keys out first: s_dropThumbnail() erases from s_thumbCache,
    // which invalidates the string pointers these entries hold.
    std::vector<std::string> doomed;
    doomed.reserve(want);
    for (size_t i = 0; i < want; ++i)
        doomed.push_back(*candidates[i].second);
    for (const auto& key : doomed)
        s_dropThumbnail(key);

    spdlog::info("Texture browser: evicted {} icon(s), {} live (cap {})",
                 (int)doomed.size(), (int)s_thumbOwnedTextures.size(), (int)s_thumbLiveCap);
}

// Frees every icon texture the grid made and forgets every resolved icon, so the
// next browse pays the full cold cost again.
//
// Safe now in a way Phase 0's version was not: every texture it frees is one it
// created itself under an "@thumb:" name that nothing else can reference. The
// full-resolution sources the old path loaded into the shared cache are not
// touched here at all, because this path no longer puts any there.
static void s_wipeThumbnails()
{
    irr::video::IVideoDriver* driver = RenderManager::Get() ? RenderManager::Get()->driver() : nullptr;
    const int freed = (int)s_thumbOwnedTextures.size();
    if (driver)
        for (auto* tex : s_thumbOwnedTextures)
            driver->removeTexture(tex);
    s_thumbOwnedTextures.clear();

    s_thumbCache.clear();
    {
        std::lock_guard<std::mutex> lock(s_thumbMutex);
        s_thumbRequests.clear();
        s_thumbResults.clear();
        ++s_thumbGeneration;   // discard whatever is already being decoded
    }
    s_thumbBurst = ThumbBurstStats{};
    s_thumbLast  = ThumbBurstStats{};

    spdlog::info("Texture browser: wiped {} thumbnail textures", freed);
}

// Main-thread end of the pipeline: turn finished pixel buffers into textures.
// Named for what the grid calls, which is unchanged.
static void s_processThumbnailQueue()
{
    // One frame's worth of "was this on screen" before anything is drawn.
    s_thumbPrevFrameMark = s_thumbFrameMark;
    s_thumbFrameMark     = s_thumbUseClock + 1;
    s_evictThumbnails();

    std::vector<ThumbResult> batch;
    bool idle = false;
    {
        std::lock_guard<std::mutex> lock(s_thumbMutex);
        const size_t take = (std::min)(s_thumbResults.size(), k_thumbUploadsPerFrame);
        batch.insert(batch.end(),
                     std::make_move_iterator(s_thumbResults.begin()),
                     std::make_move_iterator(s_thumbResults.begin() + take));
        s_thumbResults.erase(s_thumbResults.begin(), s_thumbResults.begin() + take);
        idle = s_thumbRequests.empty() && s_thumbResults.empty() && s_thumbBusy == 0;
    }

    if (batch.empty())
    {
        // Burst finished: fold it up and log it once.
        if (idle && s_thumbBurst.running)
        {
            s_thumbBurst.wallMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - s_thumbBurst.start).count();
            s_thumbBurst.running = false;
            s_thumbLast = s_thumbBurst;
            spdlog::info("Texture browser thumbnails: {} queued, {} loaded ({} from disk cache), "
                         "{:.1f} ms main thread over {} frames (worst frame {:.1f} ms), "
                         "{:.0f} ms wall, {:.2f} ms/load",
                         s_thumbLast.queued, s_thumbLast.loads, s_thumbLast.cacheHits,
                         s_thumbLast.loadMs, s_thumbLast.frames, s_thumbLast.worstFrameMs,
                         s_thumbLast.wallMs,
                         s_thumbLast.loads ? s_thumbLast.loadMs / s_thumbLast.loads : 0.0);
        }
        return;
    }

    const auto frameStart = std::chrono::steady_clock::now();
    irr::video::IVideoDriver* driver = RenderManager::Get()->driver();

    for (ThumbResult& res : batch)
    {
        if (res.generation != s_thumbGeneration)
            continue;                       // wiped while this was being decoded

        auto it = s_thumbCache.find(res.key);
        if (it == s_thumbCache.end())
            continue;                       // invalidated while in flight
        if (it->second.texId != 0)
            continue;                       // already uploaded (double-queued by an invalidate)

        it->second.loaded = true;           // decode failed -> stays a placeholder
        if (res.argb.empty() || res.w == 0 || res.h == 0)
            continue;

        irr::video::IImage* img = driver->createImage(
            irr::video::ECF_A8R8G8B8, irr::core::dimension2d<irr::u32>(res.w, res.h));
        if (!img)
            continue;

        irr::u8* dstBase = (irr::u8*)img->lock();
        const irr::u32 pitch = img->getPitch();
        for (irr::u32 y = 0; y < res.h; ++y)
            memcpy(dstBase + (size_t)y * pitch,
                   res.argb.data() + (size_t)y * res.w, (size_t)res.w * 4);
        img->unlock();

        irr::video::ITexture* tex = driver->addTexture(s_thumbTextureName(res.key).c_str(), img);
        img->drop();
        if (!tex)
            continue;

        s_thumbOwnedTextures.push_back(tex);
        it->second.texId    = (ImTextureID)(uintptr_t)
            static_cast<irr::video::COpenGLTexture*>(tex)->getOpenGLTextureName();
        it->second.lastUsed = ++s_thumbUseClock;
        s_thumbBurst.loads++;
        if (res.fromCache)
            s_thumbBurst.cacheHits++;
    }

    const double frameMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - frameStart).count();
    s_thumbBurst.loadMs += frameMs;
    s_thumbBurst.frames++;
    if (frameMs > s_thumbBurst.worstFrameMs)
        s_thumbBurst.worstFrameMs = frameMs;
}

static TextureFolder* s_findTextureFolder(const std::string& path)
{
    TextureFolder* cur = &s_textureRoot;
    std::string token;
    for (size_t i = 0; i <= path.size(); ++i)
    {
        if (i == path.size() || path[i] == '/')
        {
            if (!token.empty())
            {
                auto it = cur->subfolders.find(token);
                if (it == cur->subfolders.end()) return nullptr;
                cur = &it->second;
                token.clear();
            }
        }
        else token += path[i];
    }
    return cur;
}

// Lower-case full paths of every map a .mat in a folder references, cached
// per folder ("content/texture/..."); cleared by refreshTextureBrowser().
static std::unordered_map<std::string, std::unordered_set<std::string>> s_claimedMaps;

static bool s_isClaimedByMaterial(const std::string& fullPath)
{
	const size_t slash = fullPath.find_last_of('/');
	const std::string dir = (slash == std::string::npos) ? std::string() : fullPath.substr(0, slash);
	auto it = s_claimedMaps.find(dir);
	if (it == s_claimedMaps.end())
	{
		const auto maps = MaterialLibrary::Get().mapsClaimedInFolder(dir);
		it = s_claimedMaps.emplace(dir, std::unordered_set<std::string>(maps.begin(), maps.end())).first;
	}
	std::string lower = fullPath;
	for (auto& c : lower) c = static_cast<char>(tolower((unsigned char)c));
	return it->second.count(lower) != 0;
}

void invalidateTextureThumbnail(const std::string& fullPath)
{
	s_dropThumbnail(fullPath);
}

// Cold-fill benchmark for the thumbnail loader, driven by the `thumbbench`
// console command so a run is reproducible and scriptable (-diagexec).
//
// Runs the folder twice from cold -- once down the old synchronous full-resolution
// path, once through the worker pipeline -- and prints both. The per-icon
// MAIN-THREAD figure is the one the editor's frame rate is made of; how many
// icons a browse *asks* for is the grid's business (see the clipper below).
std::string thumbnailBenchmark(const std::string& folder, int limit)
{
    if (!RenderManager::Get())
        { spdlog::warn("thumbbench: no renderer"); return "thumbbench: no renderer"; }

    irr::video::IVideoDriver* driver = RenderManager::Get()->driver();

    const std::string dir = folder.empty() || folder == "."
        ? std::string("content/texture")
        : (folder.compare(0, 16, "content/texture/") == 0 ? folder : "content/texture/" + folder);

    std::vector<std::string> files;
    try
    {
        directory_iterator it(dir), end;
        for (auto& entry : boost::make_iterator_range(it, end))
        {
            if (!is_regular_file(entry)) continue;
            std::string path(entry.path().string());
            std::replace(path.begin(), path.end(), '\\', '/');
            const size_t dot = path.find_last_of('.');
            if (dot == std::string::npos) continue;
            std::string ext = path.substr(dot);
            for (auto& c : ext) c = static_cast<char>(tolower((unsigned char)c));
            if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".bmp" && ext != ".mat")
                continue;
            files.push_back(path);
        }
    }
    catch (const std::exception& e)
    {
        {
            const std::string m = "thumbbench: cannot read " + dir + " (" + e.what() + ")";
            spdlog::warn("{}", m);
            return m;
        }
    }

    std::sort(files.begin(), files.end());
    if (files.empty())
        {
        const std::string m = "thumbbench: no images in " + dir;
        spdlog::warn("{}", m);
        return m;
    }

    const int total = (int)files.size();
    if (limit > 0 && (int)files.size() > limit)
        files.resize(static_cast<size_t>(limit));

    // Two passes over the same files, cold each time, so the before and after
    // are one number apart in one log line.
    //
    //   A  the Phase 0 path: driver->getTexture() on the main thread, full
    //      resolution. Kept so the figure this replaces stays measurable.
    //   B  the worker pipeline: queue, pump the drain, time only what the main
    //      thread spends.
    //
    // Pass B's wall time is not a frame cost -- it is how long the workers took
    // while the editor was free to render. The main-thread column is the one
    // that matters.

    s_wipeThumbnails();

    // ---- Pass A: synchronous, full resolution ----
    std::vector<irr::video::ITexture*> syncOwned;
    std::vector<std::pair<double, std::string>> perFile;
    perFile.reserve(files.size());
    double syncMs  = 0.0;
    int    syncBad = 0;

    const RenderManager::VramStats vramBeforeA = RenderManager::Get()->vramStats();

    for (const std::string& path : files)
    {
        const auto t0 = std::chrono::steady_clock::now();

        const irr::u32 texCountBefore = driver->getTextureCount();
        auto* tex = MaterialLibrary::isMaterialFile(path)
            ? MaterialLibrary::Get().previewTexture(path)
            : driver->getTexture(path.c_str());

        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();

        // Only the ones this call created; an existing texture belongs to the
        // scene or to MaterialLibrary and must survive the pass.
        if (tex && driver->getTextureCount() > texCountBefore)
            syncOwned.push_back(tex);
        else if (!tex)
            ++syncBad;

        syncMs += ms;
        perFile.emplace_back(ms, path);
    }

    const RenderManager::VramStats vramAfterA = RenderManager::Get()->vramStats();
    // Signed: MaterialLibrary retires textures a frame or two after it replaces
    // them, so the driver total can FALL across a run. Unsigned subtraction here
    // wrapped and reported 17592186044288 MB.
    const double syncMb = ((double)(irr::s64)vramAfterA.textureBytes
                         - (double)(irr::s64)vramBeforeA.textureBytes) / (1024.0 * 1024.0);

    for (auto* tex : syncOwned)
        driver->removeTexture(tex);
    syncOwned.clear();

    // ---- Pass B: worker decode, disk cache OFF (the pure decode cost) ----
    struct PumpResult { double mainMs; double wallMs; int loads; int hits; };
    auto runWorkerPass = [&files](bool useDiskCache) -> PumpResult
    {
        const bool was = s_thumbCacheEnabled;
        s_thumbCacheEnabled = useDiskCache;
        s_wipeThumbnails();

        for (const std::string& path : files)
            s_getOrQueueThumbnail(path);

        // Pump the drain until the pipeline empties. The editor normally does
        // this once a frame; here it is as tight as it goes, which if anything
        // flatters the OLD number by giving the workers less parallel slack.
        const auto pumpStart = std::chrono::steady_clock::now();
        while (s_thumbBurst.running
            && std::chrono::duration<double>(std::chrono::steady_clock::now() - pumpStart).count() < 180.0)
        {
            s_processThumbnailQueue();
            if (s_thumbBurst.running)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        s_thumbCacheEnabled = was;
        return PumpResult{ s_thumbLast.loadMs, s_thumbLast.wallMs,
                           s_thumbLast.loads, s_thumbLast.cacheHits };
    };

    const RenderManager::VramStats vramBeforeB = RenderManager::Get()->vramStats();
    const PumpResult decodePass = runWorkerPass(false);
    const RenderManager::VramStats vramAfterB = RenderManager::Get()->vramStats();
    const double asyncMb = ((double)(irr::s64)vramAfterB.textureBytes
                          - (double)(irr::s64)vramBeforeB.textureBytes) / (1024.0 * 1024.0);

    // ---- Pass C: worker again with the disk cache on. The first run writes
    // the cache files (it still decodes); the second is the warm number, which
    // is what every visit after the first costs in a real session.
    PumpResult warmPass = decodePass;
    bool warmValid = false;
    if (s_thumbCacheEnabled)
    {
        runWorkerPass(true);            // populate
        warmPass  = runWorkerPass(true); // measure
        warmValid = true;
    }

    const int    n        = (int)files.size();
    const double syncPer  = syncMs / (double)n;
    const double asyncPer = decodePass.loads ? decodePass.mainMs / decodePass.loads : 0.0;

    std::sort(perFile.begin(), perFile.end(),
        [](const std::pair<double, std::string>& a, const std::pair<double, std::string>& b)
        { return a.first > b.first; });

    char line[1024];
    int at = snprintf(line, sizeof(line),
        "thumbbench %s (%d of %d):\n"
        "  sync full-res   : %.0f ms main thread, %.1f ms/icon, slowest %.0f ms, %+.0f MB VRAM\n"
        "  worker, decode  : %.1f ms main thread, %.2f ms/icon, %.0f ms wall, %+.0f MB VRAM, %d uploaded (%d failed)\n",
        dir.c_str(), n, total,
        syncMs, syncPer, perFile.empty() ? 0.0 : perFile.front().first, syncMb,
        decodePass.mainMs, asyncPer, decodePass.wallMs, asyncMb,
        decodePass.loads, n - decodePass.loads);

    if (warmValid)
        at += snprintf(line + at, sizeof(line) - at,
            "  worker, cached  : %.1f ms main thread, %.2f ms/icon, %.0f ms wall, %d of %d from disk\n",
            warmPass.mainMs, warmPass.loads ? warmPass.mainMs / warmPass.loads : 0.0,
            warmPass.wallMs, warmPass.hits, warmPass.loads);

    std::string refill;
    if (warmValid && warmPass.wallMs > 0.0)
    {
        char buf[96];
        snprintf(buf, sizeof(buf), "; cached refill %.0fx faster end to end",
                 decodePass.wallMs / warmPass.wallMs);
        refill = buf;
    }
    snprintf(line + at, sizeof(line) - at,
        "  main thread     : %.0fx less (%.1f ms -> %.2f ms an icon)%s",
        asyncPer > 0.0 ? syncPer / asyncPer : 0.0, syncPer, asyncPer, refill.c_str());
    spdlog::info("{}", line);

    if (syncBad)
        spdlog::warn("  thumbbench: {} of {} failed to load on the sync pass", syncBad, n);

    for (size_t i = 0; i < perFile.size() && i < 5; ++i)
        spdlog::info("  thumbbench slowest sync #{}: {:.0f} ms  {}", i + 1, perFile[i].first, perFile[i].second);

    // Extrapolate to the whole folder, which is what the pre-clipper grid asked
    // for in one go. Left out when the run already covered it.
    if (n < total)
        spdlog::info("  thumbbench: the whole folder -- sync {:.1f} s and {:.0f} MB, "
                     "worker {:.2f} s of main thread and {:.0f} MB, "
                     "cached refill {:.2f} s wall",
                     syncPer * total / 1000.0, syncMb / n * total,
                     asyncPer * total / 1000.0, asyncMb / n * total,
                     warmPass.wallMs / n * total / 1000.0);

    return line;
}

// `thumbcache` console command: report, clear, or switch the disk cache off.
//
// Stale files accumulate by design -- the cache key is a hash of path + mtime
// + size, so editing a texture writes a new file and simply abandons the old
// one. That is the trade for never having to validate a hit. `clear` is how
// you collect them, and `off` is how you measure a cold folder twice.
std::string thumbnailCacheCommand(const std::string& arg)
{
    if (arg.compare(0, 4, "cap ") == 0)
    {
        const long n = atol(arg.c_str() + 4);
        if (n < 1)
        {
            spdlog::warn("thumbcache: cap must be at least 1");
            return std::string("thumbcache: cap must be at least 1");
        }
        s_thumbLiveCap = (size_t)n;
        char m[128];
        snprintf(m, sizeof(m), "thumbcache: live cap now %d icon(s), ~%.0f MB",
                 (int)s_thumbLiveCap, (double)s_thumbLiveCap * 87.0 / 1024.0);
        spdlog::info("{}", m);
        return std::string(m);
    }

    if (arg == "off" || arg == "on")
    {
        s_thumbCacheEnabled = (arg == "on");
        const std::string m = std::string("thumbcache: disk cache ") + arg;
        spdlog::info("{}", m);
        return m;
    }

    boost::system::error_code ec;
    if (!boost::filesystem::exists(k_thumbCacheDir, ec))
    {
        const std::string m = std::string("thumbcache: ") + k_thumbCacheDir
                            + " does not exist yet (nothing has been browsed)";
        spdlog::info("{}", m);
        return m;
    }

    int      count = 0;
    irr::u64 bytes = 0;
    std::vector<std::string> paths;
    directory_iterator it(k_thumbCacheDir), end;
    for (auto& entry : boost::make_iterator_range(it, end))
    {
        if (!is_regular_file(entry)) continue;
        if (entry.path().extension().string() != ".thm") continue;
        ++count;
        bytes += (irr::u64)boost::filesystem::file_size(entry.path(), ec);
        if (arg == "clear")
            paths.push_back(entry.path().string());
    }

    if (arg == "clear")
    {
        for (const auto& p : paths)
            boost::filesystem::remove(p, ec);
        // Every live icon's file is gone, so the next browse re-decodes.
        char m[192];
        snprintf(m, sizeof(m), "thumbcache: cleared %d file(s), %.1f MB",
                 count, (double)bytes / (1024.0 * 1024.0));
        spdlog::info("{}", m);
        return m;
    }

    char m[256];
    snprintf(m, sizeof(m), "thumbcache: %s, %d icon(s), %.1f MB on disk; %d live of %d cap (%s)",
             k_thumbCacheDir, count, (double)bytes / (1024.0 * 1024.0),
             (int)s_thumbOwnedTextures.size(), (int)s_thumbLiveCap,
             s_thumbCacheEnabled ? "enabled" : "DISABLED");
    spdlog::info("{}", m);
    return m;
}

void refreshTextureBrowser()
{
	s_claimedMaps.clear();
	// A .mat's albedo may now be a different file, so its icon has to go --
	// texture and all, or the re-queue would collide on the "@thumb:" name.
	std::vector<std::string> staleMaterials;
	for (const auto& kv : s_thumbCache)
		if (MaterialLibrary::isMaterialFile(kv.first))
			staleMaterials.push_back(kv.first);
	for (const auto& key : staleMaterials)
		s_dropThumbnail(key);
	if (s_textureTreeLoaded)
		EditorInterface::loadTextureList();
}

static bool s_containsCaseInsensitive(const std::string& haystack, const std::string& needle)
{
    auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
        [](char a, char b) { return tolower((unsigned char)a) == tolower((unsigned char)b); });
    return it != haystack.end();
}

// Shortens a filename to fit maxWidth, appending "..." -- the grid labels have
// to be exactly one line tall for the clipper's fixed row height to hold.
static std::string s_ellipsize(const std::string& text, float maxWidth)
{
    if (ImGui::CalcTextSize(text.c_str()).x <= maxWidth)
        return text;

    const float dots = ImGui::CalcTextSize("...").x;
    size_t lo = 0, hi = text.size();
    while (lo < hi)
    {
        const size_t mid = (lo + hi + 1) / 2;
        if (ImGui::CalcTextSize(text.c_str(), text.c_str() + mid).x + dots <= maxWidth)
            lo = mid;
        else
            hi = mid - 1;
    }
    return text.substr(0, lo) + "...";
}

// Recursively gathers every texture matching `filter` into out as {rel path w/ ext, filename}.
static void s_collectFilteredTextures(const TextureFolder& folder, const std::string& folderPath,
    const std::string& filter, std::vector<std::pair<std::string, std::string>>& out)
{
    for (const auto& f : folder.files)
    {
        if (!filter.empty() && !s_containsCaseInsensitive(f, filter))
            continue;
        std::string rel = folderPath.empty() ? f : folderPath + "/" + f;
        out.emplace_back(rel, f);
    }
    for (const auto& kv : folder.subfolders)
    {
        std::string childPath = folderPath.empty() ? kv.first : folderPath + "/" + kv.first;
        s_collectFilteredTextures(kv.second, childPath, filter, out);
    }
}

// ---------------------------------------------------------------------------
// Prop mesh tree — non-static so Painting.cpp can access s_propMeshRoot
// ---------------------------------------------------------------------------
PropMeshFolder s_propMeshRoot;
static bool    s_propMeshListLoaded = false;

static void s_insertPropMesh(PropMeshFolder& folder,
    const std::vector<std::string>& parts, size_t idx, const std::string& fullPath)
{
    if (idx == parts.size() - 1)
    {
        folder.files.push_back({ parts[idx], fullPath });
        return;
    }
    s_insertPropMesh(folder.subfolders[parts[idx]], parts, idx + 1, fullPath);
}

void s_loadPropMeshList()
{
    s_propMeshRoot = PropMeshFolder{};
    const std::vector<std::string> exts = { "obj", "fbx", "glb", "gltf", "b3d" };

    try
    {
        recursive_directory_iterator it("content/mesh/"), end;
        for (auto& entry : make_iterator_range(it, end))
        {
            if (!is_regular(entry)) continue;
            std::string path(entry.path().native().begin(), entry.path().native().end());
            for (auto& c : path) if (c == '\\') c = '/';
            const std::string ext = path.substr(path.find_last_of('.') + 1);
            bool validExt = false;
            for (const auto& e : exts) if (ext == e) { validExt = true; break; }
            if (!validExt) continue;

            // Strip "content/mesh/" prefix to get the tree-relative path
            const std::string prefix = "content/mesh/";
            std::string rel = path;
            if (rel.size() > prefix.size() && rel.substr(0, prefix.size()) == prefix)
                rel = rel.substr(prefix.size());

            // Split by '/' into path parts
            std::vector<std::string> parts;
            std::string token;
            for (char c : rel)
            {
                if (c == '/') { if (!token.empty()) { parts.push_back(token); token.clear(); } }
                else token += c;
            }
            if (!token.empty()) parts.push_back(token);

            if (!parts.empty())
                s_insertPropMesh(s_propMeshRoot, parts, 0, path);
        }
    }
    catch (...) {}
}

// Every mesh path in the tree, for the icon bake buttons.
static void s_collectPropMeshPaths(const PropMeshFolder& folder, std::vector<std::string>& out)
{
    for (const auto& kv : folder.subfolders)
        s_collectPropMeshPaths(kv.second, out);
    for (const auto& f : folder.files)
        out.push_back(f.second);
}

// ---------------------------------------------------------------------------
// Asset list load functions
// ---------------------------------------------------------------------------

void EditorInterface::loadEntityList()
{
	m_entityList.clear();
	EntityVisual::invalidate();	// re-read edited .ent files too

	recursive_directory_iterator it("content/entity/"), end;

	std::vector<std::string> files;
	for (auto& entry : make_iterator_range(it, end))
	{
		if (is_regular(entry))
		{
			files.emplace_back(std::string(entry.path().native().begin(), entry.path().native().end()));
		}
	}

	m_imageEntityIconList.push_back(RenderManager::Get()->driver()->getTexture("content/texture/sprite/3x3.png"));
	m_imageEntityIconList.clear();

	for (const auto& file : files)
	{
		auto fname = file.substr(file.find_first_of('\\') + 1, std::string::npos);
		auto fname_noext = fname.substr(0, fname.size() - 4);

		m_entityList.emplace_back(fname_noext);
	}
}

void EditorInterface::loadPrefabList()
{
	m_prefabList.clear();

	recursive_directory_iterator it("content/prefab/"), end;

	std::vector<std::string> files;
	for (auto& entry : make_iterator_range(it, end))
	{
		if (is_regular(entry))
		{
			files.emplace_back(std::string(entry.path().native().begin(), entry.path().native().end()));
		}
	}

	for (const auto& file : files)
	{
		auto fname = file.substr(file.find_first_of('\\') + 1, std::string::npos);
		auto fname_noext = fname.substr(0, fname.size() - 4);

		m_prefabList.emplace_back(fname_noext);
	}
}

void EditorInterface::loadTextureList()
{
	s_textureRoot = TextureFolder{};

	const std::string base = "content/texture/";

	try
	{
		recursive_directory_iterator it(base), end;
		for (auto& entry : make_iterator_range(it, end))
		{
			if (!is_regular(entry)) continue;

			std::string fullPath = entry.path().string();
			std::replace(fullPath.begin(), fullPath.end(), '\\', '/');

			if (fullPath.size() <= base.size()) continue;
			std::string relPath = fullPath.substr(base.size());

			auto dotPos = relPath.rfind('.');
			if (dotPos == std::string::npos) continue;
			std::string ext = relPath.substr(dotPos);
			for (auto& c : ext) c = static_cast<char>(tolower((unsigned char)c));
			if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".bmp" && ext != ".mat") continue;

			std::vector<std::string> parts;
			std::string token;
			for (char c : relPath)
			{
				if (c == '/') { if (!token.empty()) { parts.push_back(token); token.clear(); } }
				else token += c;
			}
			if (!token.empty()) parts.push_back(token);

			if (!parts.empty())
				s_insertTextureFile(s_textureRoot, parts, 0);
		}
	}
	catch (...) {}
}

void EditorInterface::loadMeshList()
{
	m_meshList.clear();

	recursive_directory_iterator it("content/mesh/"), end;

	std::vector<std::string> files;
	for (auto& entry : make_iterator_range(it, end))
	{
		if (is_regular(entry))
		{
			files.emplace_back(std::string(entry.path().native().begin(), entry.path().native().end()));
		}
	}

	for (const auto& file : files)
	{
		auto fname = file.substr(file.find_first_of('\\') + 1, std::string::npos);
		auto fname_noext = fname.substr(0, fname.size() - 4);

		if (fname.substr(fname.size() - 3) == "b3d")
		{
			m_meshList.emplace_back(fname_noext);
		}
	}
}

// ---------------------------------------------------------------------------
// Spawn windows
// ---------------------------------------------------------------------------

void EditorInterface::draw_window_spawn_entity()
{
	if (!m_windowData.draw_window_spawn_entity)
	{
		m_hasLoadedEntityList = false;
		return;
	}

	if (!m_hasLoadedEntityList)
	{
		loadEntityList();
		m_hasLoadedEntityList = true;
	}

	ImGui::SetNextWindowSize(DPI_SCALED_IMVEC2(420, 560), ImGuiCond_FirstUseEver);
	if (!ImGui::Begin("Entity Spawn Menu", &m_windowData.draw_window_spawn_entity))
	{
		ImGui::End();
		return;
	}

	const float dpi = RenderManager::Get()->getConfiguration().dpi_scale;

	static char  s_spawn_filter[128] = "";
	static float s_entityIconSize    = 96.0f;	// 0 == list mode (no icons)

	enum { SHOW_ALL, SHOW_MODELS, SHOW_MARKERS };
	static int   s_entityShow        = SHOW_ALL;

	float refreshW = ImGui::CalcTextSize("Refresh").x + ImGui::GetStyle().FramePadding.x * 2.f;
	ImGui::SetNextItemWidth(-refreshW - ImGui::GetStyle().ItemSpacing.x);
	ImGui::InputTextWithHint("##spawn_filter", "Filter...", s_spawn_filter, sizeof(s_spawn_filter));
	ImGui::SameLine();
	if (ImGui::Button("Refresh"))
		loadEntityList();

	ImGui::RadioButton("All", &s_entityShow, SHOW_ALL);
	ImGui::SameLine();
	ImGui::RadioButton("Models", &s_entityShow, SHOW_MODELS);
	ImGui::SetItemTooltip("Entities with a MeshComponent.");
	ImGui::SameLine();
	ImGui::RadioButton("Markers", &s_entityShow, SHOW_MARKERS);
	ImGui::SetItemTooltip("Entities without a model: lights, logic, sounds, zones...\n"
	                      "They show their editor sprite or debug shape.");

	const int queued = PropIconCache::pending();
	if (queued > 0)
	{
		ImGui::SameLine();
		ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.31f, 1.0f), "baking %d...", queued);
		if (ImGui::IsItemHovered() && !PropIconCache::currentJob().empty())
			ImGui::SetTooltip("%s", PropIconCache::currentJob().c_str());
	}

	ImGui::SetNextItemWidth(-1.0f);
	ImGui::SliderFloat("##entityIconSize", &s_entityIconSize, 0.0f, 128.0f,
	                   s_entityIconSize < 1.0f ? "name list" : "icons: %.0f px");
	ImGui::SetItemTooltip("Drag to 0 for a plain name list instead of icons.");

	ImGui::TextDisabled("Click to place at the origin, or drag into the 3D view.");
	ImGui::Separator();
	ImGui::BeginChild("##entityScroll", ImVec2(0, 0), false);

	auto leafName = [](const std::string& path)
	{
		return path.substr(path.find_last_of('\\') + 1);
	};

	// One entry: the widget, its drag source, context menu and tooltip. iconSize
	// 0 draws the plain name button of list mode.
	auto drawEntry = [&](const std::string& path, float iconSize)
	{
		const EntityVisual::Info& info = EntityVisual::get(path);
		const std::string leaf = leafName(path);

		ImGui::PushID(path.c_str());
		ImGui::BeginGroup();

		unsigned int glTex = 0;
		bool clicked;
		if (iconSize <= 0.0f)
		{
			clicked = ImGui::Button(leaf.c_str());
		}
		else
		{
			glTex = info.meshMissing ? 0 : EntityVisual::iconFor(info);
			if (glTex)
			{
				// Some editor sprites are solid black and some solid white; both
				// read on mid grey, and black is lost on the bare button.
				const ImVec4 backing = info.kind == EntityVisual::Kind::SPRITE
					? ImVec4(0.38f, 0.40f, 0.45f, 1.0f) : ImVec4(0, 0, 0, 0);
				clicked = ImGui::ImageButton("##icon",
					ImTextureRef((ImTextureID)(uintptr_t)glTex),
					ImVec2(iconSize, iconSize), ImVec2(0, 0), ImVec2(1, 1), backing,
					ImVec4(info.tint[0], info.tint[1], info.tint[2], 1.0f));
			}
			else
			{
				// Same outer size as an ImageButton, so the grid stays aligned.
				// Still clickable: a missing icon never blocks placing it.
				const ImVec2 pad = ImGui::GetStyle().FramePadding;
				const char* text = info.meshMissing                          ? "missing\nmesh"
				                 : info.kind == EntityVisual::Kind::NONE     ? "no\nmodel"
				                 : info.kind == EntityVisual::Kind::SPRITE   ? "missing\nsprite"
				                                                             : "...";
				clicked = ImGui::Button(text, ImVec2(iconSize + pad.x * 2.0f, iconSize + pad.y * 2.0f));
			}
		}

		// Immediately after the widget: this and the context menu both read the
		// last-item id.
		SpawnDragDrop::beginEntitySource(path, leaf, glTex);

		if (!info.iconKey.empty() && ImGui::BeginPopupContextItem("##iconCtx"))
		{
			ImGui::TextDisabled("%s", path.c_str());
			ImGui::Separator();
			if (ImGui::MenuItem("Re-render icon"))
				PropIconCache::requestRebake(info.iconKey);
			ImGui::EndPopup();
		}

		if (ImGui::IsItemHovered())
		{
			ImGui::BeginTooltip();
			ImGui::TextUnformatted(path.c_str());
			if (info.kind == EntityVisual::Kind::MESH)
				ImGui::TextDisabled("%s", info.meshPath.c_str());
			if (info.meshMissing)
				ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "The mesh file does not exist.");
			ImGui::EndTooltip();
		}

		if (iconSize > 0.0f)
		{
			ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + iconSize);
			ImGui::TextUnformatted(leaf.c_str());
			ImGui::PopTextWrapPos();
		}

		ImGui::EndGroup();
		ImGui::PopID();

		if (clicked)
		{
			WorldManager::Get()->spawnEntity(_asset_ent(path));
			g_sceneInteractor.selectNewSpawnedEntityNextFrame();
		}
	};

	auto drawEntries = [&](const std::vector<std::string>& paths)
	{
		if (s_entityIconSize < 1.0f)
		{
			for (const auto& path : paths)
				drawEntry(path, 0.0f);
			return;
		}

		const float iconSize = s_entityIconSize * dpi;
		const float cellPad  = 10.0f * dpi;
		const float cellW    = iconSize + ImGui::GetStyle().FramePadding.x * 2.0f + cellPad;

		int columns = static_cast<int>((ImGui::GetContentRegionAvail().x + cellPad) / cellW);
		if (columns < 1) columns = 1;

		// Laid out by explicit X so a long name cannot push its row out of line.
		const float startX = ImGui::GetCursorPosX();
		int col = 0;
		for (const auto& path : paths)
		{
			if (col > 0)
				ImGui::SameLine(startX + col * cellW);
			drawEntry(path, iconSize);
			col = (col + 1) % columns;
		}
	};

	auto lower = [](std::string s)
	{
		for (char& c : s) c = static_cast<char>(tolower((unsigned char)c));
		return s;
	};
	const std::string needle = lower(s_spawn_filter);

	// Bucket what passes the filters by top-level folder, folders in list order.
	// Within a folder the entities with a model come first.
	std::vector<std::string> folderOrder;
	std::unordered_map<std::string, std::pair<std::vector<std::string>, std::vector<std::string>>> folders;
	for (const auto& path : m_entityList)
	{
		if (!needle.empty() && lower(leafName(path)).find(needle) == std::string::npos)
			continue;

		const bool isModel = EntityVisual::get(path).kind == EntityVisual::Kind::MESH;
		if ((s_entityShow == SHOW_MODELS && !isModel) || (s_entityShow == SHOW_MARKERS && isModel))
			continue;

		const std::string folder = path.substr(0, path.find_first_of('\\'));
		if (!folders.count(folder))
			folderOrder.push_back(folder);
		auto& bucket = folders[folder];
		(isModel ? bucket.first : bucket.second).push_back(path);
	}

	std::vector<std::string> matches;
	for (const auto& folder : folderOrder)
	{
		auto& bucket = folders[folder];
		std::vector<std::string> paths = std::move(bucket.first);
		paths.insert(paths.end(), bucket.second.begin(), bucket.second.end());

		if (!needle.empty())
			matches.insert(matches.end(), paths.begin(), paths.end());	// one flat grid
		else if (ImGui::CollapsingHeader(folder.c_str()))
			drawEntries(paths);
	}
	if (!needle.empty())
		drawEntries(matches);

	ImGui::EndChild();
	ImGui::End();
}

void EditorInterface::draw_window_spawn_prefab()
{
	//if (!m_windowData.draw_window_spawn_prefab) {
	//    m_hasLoadedPrefabList = false;
	//    return;
	//}

	//if (!m_hasLoadedPrefabList) {
	//    loadPrefabList();
	//    m_hasLoadedPrefabList = true;
	//}

	//ImGui::SetNextWindowSize(DPI_SCALED_IMVEC2(250, 700));
	//if (ImGui::Begin("Prefab Spawn Menu", &m_windowData.draw_window_spawn_prefab, ImGuiWindowFlags_AlwaysAutoResize)) {
	//    for (const auto& ename : m_prefabList) {
	//        if (ImGui::Button(ename.c_str())) {
	//            /*entityid spawn = */WorldManager::Get()->spawnPrefab(_asset_pre(ename));
	//            //g_sceneInteractor.setSelectedEntity(spawn);
	//            //g_currentEntity = spawn;
	//        }
	//    }
	//    /* if (ImGui::Button(noext.c_str())) {
	//         g_sceneInteractor.setSelectedEntity(WorldManager::Get()->spawnEntity(file.c_str()));
	//     }*/
	//}
	//ImGui::End();
}

void EditorInterface::draw_window_spawn_mesh()
{
	/*if (!m_windowData.draw_window_spawn_mesh) {
	    m_hasLoadedMeshList = false;

	    return;
	}

	if (!m_hasLoadedMeshList) {
	    loadMeshList();
	    m_hasLoadedMeshList = true;
	}

	ImGui::SetNextWindowSize(DPI_SCALED_IMVEC2(250, 700), ImGuiCond_FirstUseEver);
	if (ImGui::Begin("Mesh Spawn Menu", &m_windowData.draw_window_spawn_mesh)) {
	    for (const auto& ename : m_meshList) {
	        if (ImGui::Button(ename.c_str())) {
	            WorldManager::Get()->spawnStaticMesh(_asset_b3d(ename));
	        }
	    }
	}
	ImGui::End();*/
}

void EditorInterface::draw_window_spawn_prop()
{
    if (!m_windowData.draw_window_spawn_prop)
    {
        s_propMeshListLoaded = false;
        return;
    }

    if (!s_propMeshListLoaded)
    {
        s_loadPropMeshList();
        s_propMeshListLoaded = true;
    }

    ImGui::SetNextWindowSize(DPI_SCALED_IMVEC2(560, 560), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Prop Spawn Menu", &m_windowData.draw_window_spawn_prop))
    {
        ImGui::End();
        return;
    }

    // Pending prop configuration
    static char shaderBuf[64] = "phong_perpixel";
    static bool receivesLightmap  = true;
    static bool castShadows       = true;
    static bool hasCollision      = false;
    static bool useConvexCollision = false;
    static bool dropOnSurface     = true;   // drag-and-drop placement only

    ImGui::Text("Shader:");
    ImGui::SameLine();
    ImGui::PushItemWidth(200.f);
    ImGui::InputText("##propSpawnShader", shaderBuf, sizeof(shaderBuf));
    ImGui::SetItemTooltip("Shader for newly placed props: phong_perpixel (default lit),\nfoliage/grass (wind sway), phong_perpixel_transparent (glass).");
    ImGui::PopItemWidth();

    ImGui::Checkbox("Receives Lightmap", &receivesLightmap);
    ImGui::SetItemTooltip("Apply baked lightmap lighting to the prop when lightmaps are baked.");
    ImGui::SameLine();
    ImGui::Checkbox("Cast Shadows", &castShadows);
    ImGui::Checkbox("Has Collision", &hasCollision);
    ImGui::SetItemTooltip("Give the prop a physics collider so things can't pass through it.");
    if (hasCollision)
    {
        ImGui::SameLine();
        ImGui::Checkbox("Convex Hull", &useConvexCollision);
        ImGui::SetItemTooltip("Simplified convex collision instead of exact triangles -\ncheaper; fine for solid chunky objects.");
    }
    ImGui::Checkbox("Drop On Surface", &dropOnSurface);
    ImGui::SetItemTooltip("When a prop is DRAGGED into the 3D view, lift it so its bounding box\n"
                          "rests on the surface under the cursor, instead of putting the mesh's\n"
                          "own origin there. Turn it off for meshes authored to hang or sink\n"
                          "(ceiling lamps, half-buried rubble).");

    // ---- Icon controls ----
    // Two short rows rather than one long one: this panel is usually docked
    // narrow, and a single row clipped the bake button to "Bake Miss".
    static float s_propIconSize = 96.0f;   // 0 == list mode (no icons)
    const float  dpi            = RenderManager::Get()->getConfiguration().dpi_scale;

    if (ImGui::Button("Refresh List")) { s_loadPropMeshList(); }
    ImGui::SameLine();

    const int queued = PropIconCache::pending();
    if (queued > 0)
    {
        ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.31f, 1.0f), "baking %d...", queued);
        if (ImGui::IsItemHovered() && !PropIconCache::currentJob().empty())
            ImGui::SetTooltip("%s", PropIconCache::currentJob().c_str());
    }
    else if (ImGui::Button("Bake Icons"))
    {
        std::vector<std::string> all;
        s_collectPropMeshPaths(s_propMeshRoot, all);
        PropIconCache::enqueueMissing(all);
    }
    if (queued == 0)
        ImGui::SetItemTooltip("Render an icon for every mesh that has none yet.\n"
                              "Icons are cached in content/mesh_icon/ and baked once.");

    ImGui::PushItemWidth(-1.0f);
    ImGui::SliderFloat("##propIconSize", &s_propIconSize, 0.0f, 128.0f,
                       s_propIconSize < 1.0f ? "name list" : "icons: %.0f px");
    ImGui::PopItemWidth();
    ImGui::SetItemTooltip("Drag to 0 for a plain name list instead of rendered icons.");

    ImGui::Separator();
    ImGui::Text("Click a mesh to place it at the origin, or drag it into the 3D view:");
    ImGui::BeginChild("##propMeshScroll", ImVec2(0, 0), false);

    // The panel's current settings as a prop, minus the mesh and the transform.
    // Shared by the click path below and by the drag path, so a dropped prop is
    // configured exactly like a clicked one.
    auto propTemplate = [&]()
    {
        StaticProp prop;
        prop.defaultShader     = shaderBuf;
        prop.receivesLightmap  = receivesLightmap;
        prop.castShadows       = castShadows;
        prop.hasCollision      = hasCollision;
        prop.useConvexCollision = useConvexCollision;
        prop.position = { 0.f, 0.f, 0.f };
        prop.rotation = { 0.f, 0.f, 0.f };
        prop.scale    = { 1.f, 1.f, 1.f };
        return prop;
    };

    // SpawnDragDrop cannot read the function-local statics above, and a
    // StaticProp cannot travel inside an ImGui payload, so the settings are
    // published once a frame instead.
    SpawnDragDrop::setPropTemplate(propTemplate(), dropOnSurface);

    // Spawns the clicked mesh as a prop with the panel's current settings.
    auto placeProp = [&](const std::string& meshPath)
    {
        if (!PropManager::Get()) return;

        StaticProp prop = propTemplate();
        prop.mesh = meshPath;

        uint32_t newId = PropManager::Get()->addProp(prop);
        g_sceneInteractor.setSelectedProp(newId);
        showExclusivePanel(ExclusivePanel::ENTITY);
    };

    // Per-item right-click: re-render just this icon (Garry's Mod's
    // "rerender this"), which is what you actually want when auto-framing has
    // picked a bad angle for one awkward mesh.
    auto itemContextMenu = [&](const std::string& meshPath)
    {
        if (ImGui::BeginPopupContextItem("##iconCtx"))
        {
            ImGui::TextDisabled("%s", meshPath.c_str());
            ImGui::Separator();
            if (ImGui::MenuItem("Re-render icon"))
                PropIconCache::requestRebake(meshPath);
            ImGui::EndPopup();
        }
    };

    // Recursive folder tree draw. The folder tree is kept as-is -- the
    // Vegetation Painter walks the same s_propMeshRoot -- and only the leaf
    // level becomes a wrapped icon grid.
    std::function<void(const PropMeshFolder&)> drawFolder =
        [&](const PropMeshFolder& folder)
    {
        for (const auto& kv : folder.subfolders)
        {
            if (ImGui::TreeNode(kv.first.c_str()))
            {
                drawFolder(kv.second);
                ImGui::TreePop();
            }
        }

        if (s_propIconSize < 1.0f)
        {
            // List mode — the original plain-button behaviour.
            for (const auto& f : folder.files)
            {
                ImGui::PushID(f.second.c_str());
                const bool clicked = ImGui::Button(f.first.c_str());
                // Before itemContextMenu: both read the last-item id.
                SpawnDragDrop::beginPropSource(f.second, f.first, 0);
                if (clicked)
                    placeProp(f.second);
                itemContextMenu(f.second);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", f.second.c_str());
                ImGui::PopID();
            }
            return;
        }

        // Icon grid. Same shape as the texture browser's thumbnail grid, over
        // PropIconCache instead of the driver's texture cache.
        const float iconSize = s_propIconSize * dpi;
        const float cellPad  = 10.0f * dpi;
        const float cellW    = iconSize + cellPad;

        int columns = static_cast<int>(ImGui::GetContentRegionAvail().x / cellW);
        if (columns < 1) columns = 1;

        int col = 0;
        for (const auto& f : folder.files)
        {
            ImGui::PushID(f.second.c_str());
            ImGui::BeginGroup();

            const unsigned int glTex = PropIconCache::iconFor(f.second);

            bool clicked;
            if (glTex)
            {
                clicked = ImGui::ImageButton("##icon",
                    ImTextureRef((ImTextureID)(uintptr_t)glTex),
                    ImVec2(iconSize, iconSize));
            }
            else
            {
                // Pending, baking, or a mesh that cannot be rendered. The name
                // is still clickable, so a missing icon never blocks placing it.
                clicked = ImGui::Button("...", ImVec2(iconSize, iconSize));
            }
            SpawnDragDrop::beginPropSource(f.second, f.first, glTex);
            itemContextMenu(f.second);

            if (clicked)
                placeProp(f.second);

            if (ImGui::IsItemHovered())
            {
                ImGui::BeginTooltip();
                ImGui::TextUnformatted(f.second.c_str());
                ImGui::TextDisabled("Drag into the 3D view to place at the cursor");
                ImGui::TextDisabled("Right-click: re-render icon");
                ImGui::EndTooltip();
            }

            // Name under the icon, clipped to the cell.
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + iconSize);
            ImGui::TextUnformatted(f.first.c_str());
            ImGui::PopTextWrapPos();

            ImGui::EndGroup();
            ImGui::PopID();

            if (++col < columns)
                ImGui::SameLine(0.0f, cellPad);
            else
                col = 0;
        }
        if (col != 0)
            ImGui::NewLine();
    };
    drawFolder(s_propMeshRoot);

    ImGui::EndChild();
    ImGui::End();
}

// ---------------------------------------------------------------------------
// Texture browser
// ---------------------------------------------------------------------------

void EditorInterface::draw_window_texture_browser()
{
	if (!m_windowData.draw_window_texture_browser)
		return;

	static char s_filter[128] = {};

	ImGui::SetNextWindowSize(DPI_SCALED_IMVEC2(680, 480), ImGuiCond_FirstUseEver);
	if (!ImGui::Begin("Texture Browser", &m_windowData.draw_window_texture_browser))
	{
		ImGui::End();
		return;
	}

	s_processThumbnailQueue();

	const float dpi = RenderManager::Get()->getConfiguration().dpi_scale;

	static bool s_hideClaimedMaps = true;
	static bool s_queueAllDiag    = false;   // see the "Queue all" checkbox below
	static MaterialGenerateReport s_genReport;

	ImGui::PushItemWidth(260.0f * RenderManager::Get()->getConfiguration().dpi_scale);
	ImGui::InputTextWithHint("##tx_filter", "Filter...", s_filter, sizeof(s_filter));
	ImGui::PopItemWidth();
	ImGui::SameLine();
	ImGui::Checkbox("Hide maps used by materials", &s_hideClaimedMaps);
	ImGui::SetItemTooltip("Hide the images a .mat in the same folder already uses\n"
	                      "(albedo, normal, roughness, ...), so each material shows once.");
	ImGui::SameLine();
	if (ImGui::Button("Generate materials"))
	{
		const std::string folder = s_texCurrentFolderPath.empty()
			? std::string("content/texture")
			: "content/texture/" + s_texCurrentFolderPath;
		s_genReport = MaterialLibrary::generateForFolder(folder, false);
		refreshTextureBrowser();
		ImGui::OpenPopup("Generate materials##report");
	}
	ImGui::SetItemTooltip("Write a .mat for every texture in the selected folder that has\n"
	                      "suffix-matched maps (fooColor + fooNormal / fooRoughness /\n"
	                      "fooMetallic / fooAO / fooIllum / fooHeight).  Existing .mat files are kept.\n"
	                      "Right-click any texture or material to edit it.");
	ImGui::SameLine();
	if (ImGui::Button("Generate height maps"))
	{
		openHeightBatchDialog(s_texCurrentFolderPath.empty()
			? std::string("content/texture")
			: "content/texture/" + s_texCurrentFolderPath);
	}
	ImGui::SetItemTooltip("Make <name>Height.png from every normal map in the selected folder\n"
	                      "(for parallax occlusion mapping) and hook them into the folder's .mat files.");
	ImGui::SameLine();
	if (ImGui::Button("Wipe icons"))
		s_wipeThumbnails();
	ImGui::SetItemTooltip("Frees every icon this grid made and forgets every resolved one, so the\n"
	                      "next browse pays the full cold cost again and the timing line below is\n"
	                      "comparable run to run.\n\n"
	                      "Only touches the grid's own 128x128 icons, which nothing else can\n"
	                      "reference -- the scene's textures are not affected.");
	ImGui::SameLine();
	ImGui::Checkbox("Queue all", &s_queueAllDiag);
	ImGui::SetItemTooltip("DIAGNOSTIC. Restores the pre-clipping behaviour: queue a thumbnail\n"
	                      "for every item in the list rather than only the rows on screen.\n"
	                      "Here so the cost of the two can be compared in one session.");

	// Cold-fill timing for the last burst of thumbnail loads, so the cost of
	// opening a folder is visible without reading the log.
	if (s_thumbLast.loads > 0 || s_thumbBurst.running)
	{
		const ThumbBurstStats& st = s_thumbBurst.running ? s_thumbBurst : s_thumbLast;
		ImGui::TextDisabled("%s %d queued / %d loaded (%d cached) - %.1f ms main thread over %d frames "
		                    "(worst %.1f ms, %.2f ms/load) - %d icons live",
		                    s_thumbBurst.running ? "loading:" : "last fill:",
		                    st.queued, st.loads, st.cacheHits, st.loadMs, st.frames,
		                    st.worstFrameMs, st.loads ? st.loadMs / st.loads : 0.0,
		                    (int)s_thumbOwnedTextures.size());
	}

	if (ImGui::BeginPopupModal("Generate materials##report", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
	{
		ImGui::Text("Written: %d   Already existed: %d   Maps without an albedo: %d",
			(int)s_genReport.written.size(), (int)s_genReport.skipped.size(),
			(int)s_genReport.unclaimed.size());
		ImGui::BeginChild("##genlist", DPI_SCALED_IMVEC2(560, 220), true);
		for (const auto& p : s_genReport.written)   ImGui::TextUnformatted(("+ " + p).c_str());
		for (const auto& p : s_genReport.skipped)   ImGui::TextDisabled("= %s", p.c_str());
		for (const auto& p : s_genReport.unclaimed) ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "? %s", p.c_str());
		ImGui::EndChild();
		if (!s_genReport.unclaimed.empty())
			ImGui::TextWrapped("Maps marked ? have no matching albedo - write a .mat for them by hand\n"
			                   "or right-click their albedo and add them in the material editor.");
		if (ImGui::Button("Close"))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
	ImGui::Separator();

	// ---- Left pane: folder tree ----
	ImGui::BeginChild("##tx_tree", ImVec2(160.0f * dpi, 0), true);
	{
		std::function<void(const std::string&, TextureFolder&)> drawFolder =
			[&](const std::string& path, TextureFolder& folder)
		{
			for (auto& kv : folder.subfolders)
			{
				std::string childPath = path.empty() ? kv.first : path + "/" + kv.first;
				ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
				if (childPath == s_texCurrentFolderPath) flags |= ImGuiTreeNodeFlags_Selected;
				bool open = ImGui::TreeNodeEx(kv.first.c_str(), flags);
				if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen())
					s_texCurrentFolderPath = childPath;
				if (open)
				{
					drawFolder(childPath, kv.second);
					ImGui::TreePop();
				}
			}
		};

		ImGuiTreeNodeFlags rootFlags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth
			| ImGuiTreeNodeFlags_DefaultOpen;
		if (s_texCurrentFolderPath.empty()) rootFlags |= ImGuiTreeNodeFlags_Selected;
		bool rootOpen = ImGui::TreeNodeEx("content/texture", rootFlags);
		if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen())
			s_texCurrentFolderPath.clear();
		if (rootOpen)
		{
			drawFolder("", s_textureRoot);
			ImGui::TreePop();
		}
	}
	ImGui::EndChild();

	ImGui::SameLine();

	// ---- Right pane: thumbnail grid ----
	// The scrollbar is pinned on. Without it, a column count worked out from
	// GetContentRegionAvail() can flip by one the moment the scrollbar appears,
	// which changes the row count, which changes the content height, which can
	// take the scrollbar away again -- a fixed-height grid oscillates where the
	// old auto-wrapped one just reflowed.
	ImGui::BeginChild("##tx_grid", ImVec2(0, 0), ImGuiChildFlags_Borders,
	                  ImGuiWindowFlags_AlwaysVerticalScrollbar);
	{
		std::vector<std::pair<std::string, std::string>> raw; // {rel path w/ ext, filename}
		if (s_filter[0] != '\0')
		{
			// A non-empty filter searches the whole tree, ignoring the selected folder.
			s_collectFilteredTextures(s_textureRoot, "", s_filter, raw);
		}
		else
		{
			TextureFolder* cur = s_findTextureFolder(s_texCurrentFolderPath);
			if (cur)
			{
				for (const auto& f : cur->files)
				{
					std::string rel = s_texCurrentFolderPath.empty() ? f : s_texCurrentFolderPath + "/" + f;
					raw.emplace_back(rel, f);
				}
			}
		}

		// The "hide claimed maps" test used to run inside the draw loop and
		// `continue`. It has to happen here instead: the clipper below needs a
		// final item count and a fixed cell height to work out which rows are on
		// screen, so nothing may be skipped once drawing has started.
		struct GridItem { std::string fullPath; std::string name; bool isMaterial; };
		std::vector<GridItem> items;
		items.reserve(raw.size());
		for (auto& r : raw)
		{
			std::string fullPath = "content/texture/" + r.first;
			const bool isMaterial = MaterialLibrary::isMaterialFile(fullPath);
			if (s_hideClaimedMaps && !isMaterial && s_isClaimedByMaterial(fullPath))
				continue;
			items.push_back({ std::move(fullPath), r.second, isMaterial });
		}

		const float thumbSize = 64.0f * dpi;
		const float cellPad   = 8.0f * dpi;
		const float cellW     = thumbSize + cellPad;
		int columns = static_cast<int>(ImGui::GetContentRegionAvail().x / cellW);
		if (columns < 1) columns = 1;

		// Every cell is exactly this tall, which is what lets the clipper skip
		// whole rows: icon + one line of label. The label used to be
		// TextWrapped(), so a long filename made its row taller than its
		// neighbours -- fine for a plain loop, fatal for a clipped one. Names
		// are middle-truncated instead; the tooltip still shows the full path.
		const float labelH = ImGui::GetTextLineHeight();
		const float cellH  = thumbSize + ImGui::GetStyle().ItemSpacing.y + labelH + cellPad;

		// Both button branches must be exactly thumbSize tall or the grid drifts:
		// ImageButton() adds FramePadding on top of the image size, Button() does
		// not. Zero it for the cells (this also stopped icons shifting their row
		// by a couple of pixels the moment they finished loading).
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));

		const ImVec2 gridOrigin = ImGui::GetCursorPos();
		const int    rows       = (int)((items.size() + columns - 1) / columns);

		// Diagnostic A/B: touch every item, which is what the loop below used to
		// do implicitly, so the old cost can be measured against the new one.
		if (s_queueAllDiag)
			for (const auto& item : items)
				s_getOrQueueThumbnail(item.fullPath);

		// THE Phase 0 fix. s_getOrQueueThumbnail() is only reached for cells the
		// clipper decides are on screen. It used to be called for every item in
		// the list: ImGui culls the *drawing* of an off-screen cell, but the
		// queue call happened before that, so opening a folder of 245 textures
		// queued 245 full-resolution decodes and a two-character filter -- which
		// searches the whole tree -- queued all 4593.
		//
		// Phase 1 then made each one cheap: queueing now hands a path to a
		// decode worker and returns, and the icon appears a frame or two later
		// when s_processThumbnailQueue() uploads the 128x128 result. Both
		// matter -- clipping alone still meant a screenful of 4096-square
		// sources locked the editor for seconds.
		int shown = 0;   // cells actually submitted this frame, for the log line below

		ImGuiListClipper clipper;
		clipper.Begin(rows, cellH);
		while (clipper.Step())
		{
			for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
			{
				for (int col = 0; col < columns; ++col)
				{
					const size_t idx = (size_t)row * columns + col;
					if (idx >= items.size())
						break;
					const GridItem& item = items[idx];

					// Cells are placed explicitly rather than with SameLine, so
					// one cell's contents can never move the next one.
					ImGui::SetCursorPos(ImVec2(gridOrigin.x + col * cellW,
					                           gridOrigin.y + row * cellH));

					ImGui::PushID(item.fullPath.c_str());
					ImGui::BeginGroup();

					ImTextureID texId = s_getOrQueueThumbnail(item.fullPath);
					bool clicked;
					if (texId)
						clicked = ImGui::ImageButton("##thumb", ImTextureRef(texId), ImVec2(thumbSize, thumbSize));
					else
						clicked = ImGui::Button("...", ImVec2(thumbSize, thumbSize)); // pending load / failed to load

					if (item.isMaterial)
					{
						// Badge so materials stand out from plain images
						const ImVec2 mn = ImGui::GetItemRectMin();
						ImDrawList* dl = ImGui::GetWindowDrawList();
						const ImVec2 sz = ImGui::CalcTextSize("MAT");
						dl->AddRectFilled(ImVec2(mn.x + 2, mn.y + 2), ImVec2(mn.x + sz.x + 8, mn.y + sz.y + 4),
						                  IM_COL32(20, 20, 20, 200), 3.0f);
						dl->AddText(ImVec2(mn.x + 5, mn.y + 3), IM_COL32(255, 210, 80, 255), "MAT");
					}
					if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
						openMaterialEditor(item.fullPath);

					if (clicked)
					{
						g_currentSelectedTexture = item.fullPath;
						// Opened just to browse (Tools menu / Ctrl+T): nothing is waiting
						// for a pick, so stay open.
						if (!g_textureBrowserRequestID.empty())
							m_windowData.draw_window_texture_browser = false;
					}
					if (ImGui::IsItemHovered())
					{
						ImGui::BeginTooltip();
						ImGui::TextUnformatted(item.fullPath.c_str());
						ImGui::TextDisabled("Right-click: edit material");
						ImGui::EndTooltip();
					}

					ImGui::TextUnformatted(s_ellipsize(item.name, thumbSize).c_str());

					ImGui::EndGroup();
					ImGui::PopID();
					++shown;
				}
			}
		}
		clipper.End();

		// One line per folder / filter change, so what the grid asked the loader
		// for is on the record. This is the Phase 0 number: `shown` used to be
		// `items.size()` no matter how far down the list the cell was.
		{
			static std::string s_lastGridKey;
			const std::string gridKey = s_texCurrentFolderPath + "|" + s_filter + "|"
			                          + std::to_string(items.size()) + "|" + std::to_string(columns);
			if (gridKey != s_lastGridKey)
			{
				s_lastGridKey = gridKey;
				spdlog::info("texture grid: {} items, {} rows x {} columns, {} cells on screen",
				             (int)items.size(), rows, columns, shown);
			}
		}

		ImGui::PopStyleVar();
	}
	ImGui::EndChild();

	ImGui::End();
}

void EditorInterface::show_window_texture_browser(const std::string& requestId)
{
	if (!s_textureTreeLoaded)
	{
		loadTextureList();
		s_textureTreeLoaded = true;
	}

	g_textureBrowserRequestID = requestId;
	g_currentSelectedTexture  = "null";
	m_windowData.draw_window_texture_browser = true;
}

// ---------------------------------------------------------------------------
// Prop properties (consolidated into draw_window_prop_ent)
// ---------------------------------------------------------------------------

void EditorInterface::draw_window_prop_prop()
{
    // Consolidated into draw_window_prop_ent — nothing to do here.
}
