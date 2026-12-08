// Material editor — edits a MaterialLibrary definition (a .mat file, or the
// suffix-discovered material of a plain image) and applies every change live
// through MaterialLibrary::updateDef, which swaps textures in place on the
// existing brush chunks (no recompile, baked lightmaps survive).

#include "EditorInterface.h"
#include "EditorInterface_Internal.h"

#include <IMGUI/imgui.h>
#include <irrlicht/source/Irrlicht/COpenGLTexture.h>

#include "Engine/Renderer/RenderManager.h"
#include "Engine/Resource/HeightFromNormal.h"
#include "Engine/Resource/MaterialLibrary.h"

#include <boost/filesystem.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
    bool        s_open = false;
    std::string s_name;          // key the library knows this material by
    MaterialDef s_edit;          // working copy
    bool        s_unsaved = false;
    std::string s_status;

    struct MapSlot
    {
        const char*   label;
        const char*   requestId;
        std::string MaterialDef::* field;
        const char*   hint;
    };
    const MapSlot kSlots[] = {
        { "Albedo",    "matedit_albedo",    &MaterialDef::albedo,    "Base colour (slot 0)." },
        { "Normal",    "matedit_normal",    &MaterialDef::normal,    "Tangent-space normal map (slot 4)." },
        { "Roughness", "matedit_roughness", &MaterialDef::roughness, "Grayscale, white = rough.  G channel is read." },
        { "Metallic",  "matedit_metallic",  &MaterialDef::metallic,  "Grayscale, white = metal.  B channel is read." },
        { "AO",        "matedit_ao",        &MaterialDef::ao,        "Ambient occlusion, white = unoccluded.  R channel is read." },
        { "Emission",  "matedit_emission",  &MaterialDef::emission,  "Self-illumination colour (slot 7)." },
        { "Height",    "matedit_height",    &MaterialDef::height,    "Grayscale, white = high.  Drives parallax occlusion mapping.\nNo height map? Generate one from the normal map below." },
    };

    ImTextureID texId(irr::video::ITexture* tex)
    {
        if (!tex)
            return 0;
        return (ImTextureID)(uintptr_t)
            static_cast<irr::video::COpenGLTexture*>(tex)->getOpenGLTextureName();
    }

    void applyLive()
    {
        MaterialLibrary::Get().updateDef(s_name, s_edit);
        s_unsaved = true;
        s_status.clear();
    }

    void drawMapRow(const MapSlot& slot)
    {
        ImGui::PushID(slot.requestId);
        std::string& value = s_edit.*(slot.field);

        const float thumb = 40.0f * RenderManager::Get()->getConfiguration().dpi_scale;
        irr::video::ITexture* tex = nullptr;
        if (!value.empty())
            tex = RenderManager::Get()->driver()->getTexture(
                MaterialLibrary::resolveMapPath(s_edit, value).c_str());

        if (ImTextureID id = texId(tex))
            ImGui::Image(ImTextureRef(id), ImVec2(thumb, thumb));
        else
            ImGui::Dummy(ImVec2(thumb, thumb));
        ImGui::SameLine();

        ImGui::BeginGroup();
        ImGui::Text("%s", slot.label);
        ImGui::SetItemTooltip("%s", slot.hint);
        if (value.empty())
            ImGui::TextDisabled("(none)");
        else if (!tex)
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s  (missing)", value.c_str());
        else
            ImGui::TextUnformatted(value.c_str());
        ImGui::EndGroup();

        ImGui::SameLine();
        if (ImGui::SmallButton("Browse"))
            EditorInterface::show_window_texture_browser(slot.requestId);
        ImGui::SameLine();
        ImGui::BeginDisabled(value.empty());
        if (ImGui::SmallButton("X"))
        {
            value.clear();
            applyLive();
        }
        ImGui::EndDisabled();

        if (g_textureBrowserRequestID == slot.requestId && g_currentSelectedTexture != "null")
        {
            if (!MaterialLibrary::isMaterialFile(g_currentSelectedTexture))
            {
                value = MaterialLibrary::makeMapPath(s_edit, g_currentSelectedTexture);
                applyLive();
            }
            else
            {
                s_status = "Pick an image, not a .mat, for a map slot.";
            }
            g_currentSelectedTexture = "null";
            g_textureBrowserRequestID.clear();
        }
        ImGui::PopID();
    }

    bool saveTo(const std::string& path)
    {
        MaterialDef def = s_edit;
        // Map paths were written relative to the old folder; keep them valid
        // from the new file's folder.
        const size_t slash = path.find_last_of('/');
        const std::string newDir = (slash == std::string::npos) ? std::string() : path.substr(0, slash);
        if (newDir != def.baseDir)
        {
            MaterialDef rebased = def;
            rebased.baseDir = newDir;
            for (const auto& slot : kSlots)
            {
                const std::string& v = def.*(slot.field);
                if (!v.empty())
                    rebased.*(slot.field) =
                        MaterialLibrary::makeMapPath(rebased, MaterialLibrary::resolveMapPath(def, v));
            }
            def = rebased;
        }

        if (!MaterialLibrary::save(path, def))
        {
            s_status = "Could not write " + path;
            return false;
        }
        def.sourceFile = path;
        MaterialLibrary::Get().updateDef(path, def);
        refreshTextureBrowser();
        return true;
    }
}

// ===========================================================================
// Height-from-normal jobs
//
// Image load and PNG write stay on the main thread (Irrlicht's file system and
// image writers are not thread-safe); only HeightFromNormal::compute — pure
// math, ~150 ms per 2048^2 map — runs on a worker.  One job at a time, pumped
// every frame from drawMaterialEditorWindow().
// ===========================================================================
namespace
{
    using namespace irr;
    using namespace irr::video;

    struct HeightJob
    {
        std::string normalPath;      // loadable path
        std::string outPath;
        HeightFromNormal::Options opt;
        bool        batch = false;
        std::string forMaterial;     // single jobs: the editor material it fills
    };

    struct HeightJobOutput
    {
        HeightFromNormal::Result res;
        std::vector<uint8_t>     height;
    };

    struct RunningJob
    {
        HeightJob job;
        int w = 0, h = 0, origW = 0, origH = 0;
        std::future<HeightJobOutput> fut;
    };

    std::deque<HeightJob>       s_jobQueue;
    std::unique_ptr<RunningJob> s_running;

    struct BatchState
    {
        bool        active   = false;
        bool        finished = false;
        std::string folder;
        int         total = 0, done = 0, matsUpdated = 0;
        std::string current;
        std::vector<std::string> written, skipped, failed, directX, unsure;
        std::unordered_map<std::string, std::string> outByNormal;   // lower-case normal path -> height path
        std::unordered_map<std::string, bool>        dxByNormal;
    } s_batch;

    // Single-job UI state (material editor)
    float       s_genSoften = 3.0f;
    float       s_genDetail = 0.25f;
    int         s_genConv   = HeightFromNormal::CONV_AUTO;
    bool        s_batchDialogRequest = false;
    std::string s_batchDialogFolder;
    bool        s_batchOverwrite = false;

    std::string lowerSlashes(std::string s)
    {
        for (auto& c : s)
            c = (c == '\\') ? '/' : static_cast<char>(tolower(static_cast<unsigned char>(c)));
        return s;
    }

    std::string fileName(const std::string& path)
    {
        const size_t p = path.find_last_of("/\\");
        return p == std::string::npos ? path : path.substr(p + 1);
    }

    int nextPow2(int v)
    {
        int p = 1;
        while (p < v && p < 8192) p <<= 1;
        return p;
    }

    // Normal map -> tightly packed RGB at power-of-two size (resampled when needed).
    bool loadNormalRGB(const std::string& path, std::vector<uint8_t>& rgb, RunningJob& rj)
    {
        IVideoDriver* driver = RenderManager::Get()->driver();
        IImage* src = driver->createImageFromFile(path.c_str());
        if (!src)
            return false;
        rj.origW = static_cast<int>(src->getDimension().Width);
        rj.origH = static_cast<int>(src->getDimension().Height);
        rj.w = nextPow2(rj.origW);
        rj.h = nextPow2(rj.origH);

        IImage* img = driver->createImage(ECF_A8R8G8B8, core::dimension2d<u32>(rj.w, rj.h));
        src->copyToScaling(img);   // format conversion (+ resample for odd sizes)
        src->drop();

        const u32* px = static_cast<const u32*>(img->lock());
        const size_t n = static_cast<size_t>(rj.w) * rj.h;
        rgb.resize(n * 3);
        for (size_t i = 0; i < n; i++)
        {
            rgb[i * 3 + 0] = static_cast<uint8_t>((px[i] >> 16) & 0xFF);
            rgb[i * 3 + 1] = static_cast<uint8_t>((px[i] >>  8) & 0xFF);
            rgb[i * 3 + 2] = static_cast<uint8_t>( px[i]        & 0xFF);
        }
        img->unlock();
        img->drop();
        return true;
    }

    // Is a texture bound anywhere in the scene graph or the mesh cache?
    bool textureInUse(ITexture* tex)
    {
        auto usesTex = [tex](const SMaterial& m)
        {
            for (u32 l = 0; l < MATERIAL_MAX_TEXTURES; l++)
                if (m.TextureLayer[l].Texture == tex) return true;
            return false;
        };
        auto meshUses = [&](scene::IMesh* mesh)
        {
            if (!mesh) return false;
            for (u32 i = 0; i < mesh->getMeshBufferCount(); i++)
                if (usesTex(mesh->getMeshBuffer(i)->getMaterial())) return true;
            return false;
        };

        scene::ISceneManager* smgr = RenderManager::Get()->sceneManager();
        std::vector<scene::ISceneNode*> stack{ smgr->getRootSceneNode() };
        while (!stack.empty())
        {
            scene::ISceneNode* node = stack.back();
            stack.pop_back();
            for (u32 i = 0; i < node->getMaterialCount(); i++)
                if (usesTex(node->getMaterial(i))) return true;
            const auto& children = node->getChildren();
            for (auto it = children.begin(); it != children.end(); ++it)
                stack.push_back(*it);
        }
        scene::IMeshCache* cache = smgr->getMeshCache();
        for (u32 i = 0; i < cache->getMeshCount(); i++)
        {
            scene::IAnimatedMesh* am = cache->getMeshByIndex(i);
            if (am && am->getFrameCount() > 0 && meshUses(am->getMesh(0))) return true;
        }
        return false;
    }

    // After overwriting an image on disk: drop the driver's stale copy (editor
    // previews load height maps as textures) unless a material still uses it.
    void forgetCachedTexture(const std::string& path)
    {
        IVideoDriver* driver = RenderManager::Get()->driver();
        const std::string want = lowerSlashes(path);
        for (u32 i = driver->getTextureCount(); i-- > 0;)
        {
            ITexture* t = driver->getTextureByIndex(i);
            const std::string name = lowerSlashes(t->getName().getPath().c_str());
            if (name.size() >= want.size() &&
                name.compare(name.size() - want.size(), want.size(), want) == 0 &&
                !textureInUse(t))
            {
                driver->removeTexture(t);
            }
        }
        invalidateTextureThumbnail(path);
    }

    bool writeHeightPNG(const RunningJob& rj, const std::vector<uint8_t>& height)
    {
        IVideoDriver* driver = RenderManager::Get()->driver();
        IImage* img = driver->createImage(ECF_A8R8G8B8, core::dimension2d<u32>(rj.w, rj.h));
        u32* px = static_cast<u32*>(img->lock());
        for (size_t i = 0; i < height.size(); i++)
        {
            const u32 v = height[i];
            px[i] = 0xFF000000u | (v << 16) | (v << 8) | v;
        }
        img->unlock();
        if (rj.origW != rj.w || rj.origH != rj.h)
        {
            IImage* sized = driver->createImage(ECF_A8R8G8B8, core::dimension2d<u32>(rj.origW, rj.origH));
            img->copyToScaling(sized);
            img->drop();
            img = sized;
        }
        const bool ok = driver->writeImageToFile(img, rj.job.outPath.c_str());
        img->drop();
        if (ok)
            forgetCachedTexture(rj.job.outPath);
        return ok;
    }

    void finishSingle(const HeightJob& job, const HeightFromNormal::Result& res, bool ok)
    {
        if (!s_open || job.forMaterial != s_name)
            return;   // editor moved on; the file is written regardless
        if (!ok)
        {
            s_status = "Height generation failed for " + job.normalPath;
            return;
        }
        s_edit.height = MaterialLibrary::makeMapPath(s_edit, job.outPath);
        std::string note;
        if (res.directX && !s_edit.flipNormalGreen)
        {
            s_edit.flipNormalGreen = true;
            note = "  Normal map is DirectX-style: turned on Flip normal green.";
        }
        else if (!res.directX && s_edit.flipNormalGreen && job.opt.convention == HeightFromNormal::CONV_AUTO)
        {
            note = "  Note: the normal map looks OpenGL-style but Flip normal green is on.";
        }
        if (!res.sure)
            note += "  (Convention detection was not clear-cut.)";
        applyLive();
        s_status = "Wrote " + job.outPath + "." + note;
    }

    void finalizeBatch()
    {
        // Point every .mat in the folder at its new height map, set the green
        // flip where the map was detected as DirectX-style, then reload the
        // folder so live scene materials pick the maps up.
        boost::system::error_code ec;
        for (boost::filesystem::directory_iterator it(s_batch.folder, ec), end; !ec && it != end; it.increment(ec))
        {
            const std::string file = it->path().filename().string();
            if (!MaterialLibrary::isMaterialFile(file))
                continue;
            const std::string matPath = s_batch.folder + "/" + file;
            MaterialDef def;
            if (!MaterialLibrary::load(matPath, def) || def.normal.empty())
                continue;
            const std::string key = lowerSlashes(MaterialLibrary::resolveMapPath(def, def.normal));
            auto out = s_batch.outByNormal.find(key);
            if (out == s_batch.outByNormal.end())
                continue;

            // A .mat that already names a height map (perhaps hand-made) keeps it
            bool changed = false;
            if (def.height.empty())
            {
                def.height = MaterialLibrary::makeMapPath(def, out->second);
                changed = true;
            }
            if (s_batch.dxByNormal[key] && !def.flipNormalGreen)
            {
                def.flipNormalGreen = true;
                changed = true;
            }
            if (changed && MaterialLibrary::save(matPath, def))
                s_batch.matsUpdated++;
        }

        MaterialLibrary::Get().reloadFolder(s_batch.folder);
        refreshTextureBrowser();
        s_batch.finished = true;
        s_batch.current.clear();
        spdlog::info("Height maps: {} written, {} skipped, {} failed, {} .mat updated in {}",
                     s_batch.written.size(), s_batch.skipped.size(), s_batch.failed.size(),
                     s_batch.matsUpdated, s_batch.folder);
    }

    void pumpHeightJobs()
    {
        if (s_running &&
            s_running->fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            HeightJobOutput out = s_running->fut.get();
            const HeightJob& job = s_running->job;
            const bool ok = out.res.ok && writeHeightPNG(*s_running, out.height);

            if (job.batch)
            {
                s_batch.done++;
                if (ok)
                {
                    s_batch.written.push_back(job.outPath);
                    const std::string key = lowerSlashes(job.normalPath);
                    s_batch.outByNormal[key] = job.outPath;
                    s_batch.dxByNormal[key]  = out.res.directX;
                    if (out.res.directX) s_batch.directX.push_back(fileName(job.normalPath));
                    if (!out.res.sure)   s_batch.unsure.push_back(fileName(job.normalPath));
                }
                else
                {
                    s_batch.failed.push_back(job.normalPath);
                }
            }
            else
            {
                finishSingle(job, out.res, ok);
            }
            s_running.reset();
        }

        if (!s_running && !s_jobQueue.empty())
        {
            auto rj = std::make_unique<RunningJob>();
            rj->job = s_jobQueue.front();
            s_jobQueue.pop_front();
            if (rj->job.batch)
                s_batch.current = fileName(rj->job.normalPath);

            std::vector<uint8_t> rgb;
            if (!loadNormalRGB(rj->job.normalPath, rgb, *rj))
            {
                if (rj->job.batch) { s_batch.done++; s_batch.failed.push_back(rj->job.normalPath); }
                else               finishSingle(rj->job, HeightFromNormal::Result{}, false);
            }
            else
            {
                const int w = rj->w, h = rj->h;
                const HeightFromNormal::Options opt = rj->job.opt;
                rj->fut = std::async(std::launch::async, [rgb = std::move(rgb), w, h, opt]()
                {
                    HeightJobOutput o;
                    o.res = HeightFromNormal::compute(rgb.data(), w, h, opt, o.height);
                    return o;
                });
                s_running = std::move(rj);
            }
        }

        if (s_batch.active && !s_batch.finished && !s_running && s_jobQueue.empty())
            finalizeBatch();
    }

    bool singleJobPending(const std::string& material)
    {
        if (s_running && !s_running->job.batch && s_running->job.forMaterial == material)
            return true;
        for (const auto& j : s_jobQueue)
            if (!j.batch && j.forMaterial == material)
                return true;
        return false;
    }

    HeightFromNormal::Options currentOptions()
    {
        HeightFromNormal::Options o;
        o.softenPx       = s_genSoften;
        o.detailFraction = s_genDetail;
        o.convention     = s_genConv;
        return o;
    }

    void drawGenerateOptions()
    {
        ImGui::SetNextItemWidth(200.0f * RenderManager::Get()->getConfiguration().dpi_scale);
        ImGui::SliderFloat("Soften##hgen", &s_genSoften, 0.0f, 12.0f, "%.1f px");
        ImGui::SetItemTooltip("Blur of the height in pixels (at 2048 wide).  Bevels sharp edges such as\n"
                              "mortar joints, which parallax otherwise draws as stacked slices.  0 = off.");
        ImGui::SetNextItemWidth(200.0f * RenderManager::Get()->getConfiguration().dpi_scale);
        ImGui::SliderFloat("Detail##hgen", &s_genDetail, 0.0f, 1.0f, "%.2f");
        ImGui::SetItemTooltip("Drops undulations wider than this fraction of the texture, so the relief\n"
                              "goes into local detail instead of one big bulge.  0 = keep everything.");
        const char* convs[] = { "Auto-detect", "OpenGL (Y+)", "DirectX (Y-)" };
        ImGui::SetNextItemWidth(200.0f * RenderManager::Get()->getConfiguration().dpi_scale);
        ImGui::Combo("Normal convention##hgen", &s_genConv, convs, 3);
    }

    void startBatch(const std::string& folder)
    {
        s_batch = BatchState{};
        s_batch.active = true;
        s_batch.folder = folder;

        std::vector<std::string> files;
        boost::system::error_code ec;
        for (boost::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
            if (boost::filesystem::is_regular_file(it->status()))
                files.push_back(it->path().filename().string());
        std::sort(files.begin(), files.end());

        for (const auto& f : files)
        {
            const std::string full = folder + "/" + f;
            const std::string out = MaterialLibrary::heightPathForNormal(full);
            if (out.empty())
                continue;
            if (!s_batchOverwrite && boost::filesystem::exists(out, ec))
            {
                s_batch.skipped.push_back(out);
                // Still let existing heights reach .mat files that lack them
                s_batch.outByNormal[lowerSlashes(full)] = out;
                continue;
            }
            HeightJob job;
            job.normalPath = full;
            job.outPath    = out;
            job.opt        = currentOptions();
            job.batch      = true;
            s_jobQueue.push_back(job);
            s_batch.total++;
        }
    }

    void drawBatchDialog()
    {
        if (s_batchDialogRequest)
        {
            ImGui::OpenPopup("Generate height maps##batch");
            s_batchDialogRequest = false;
        }
        if (!ImGui::BeginPopupModal("Generate height maps##batch", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            return;

        ImGui::Text("Folder: %s", s_batchDialogFolder.c_str());
        const bool running = s_batch.active && !s_batch.finished;

        if (!s_batch.active || s_batch.finished)
        {
            if (!s_batch.active)
            {
                ImGui::TextWrapped("Writes <name>Height.png beside every normal map in this folder\n"
                                   "(fooNormal.png -> fooHeight.png), then points the folder's .mat\n"
                                   "files at them and turns on Flip normal green for DirectX-style maps.");
                ImGui::Separator();
                drawGenerateOptions();
                ImGui::Checkbox("Overwrite existing height maps", &s_batchOverwrite);
                if (ImGui::Button("Start"))
                    startBatch(s_batchDialogFolder);
                ImGui::SameLine();
                if (ImGui::Button("Cancel##batch"))
                    ImGui::CloseCurrentPopup();
            }
            else
            {
                ImGui::Text("Written: %d   Skipped (existed): %d   Failed: %d   .mat files updated: %d",
                            (int)s_batch.written.size(), (int)s_batch.skipped.size(),
                            (int)s_batch.failed.size(), s_batch.matsUpdated);
                ImGui::BeginChild("##hbatchlist", DPI_SCALED_IMVEC2(560, 200), true);
                for (const auto& p : s_batch.written) ImGui::TextUnformatted(("+ " + p).c_str());
                for (const auto& p : s_batch.skipped) ImGui::TextDisabled("= %s", p.c_str());
                for (const auto& p : s_batch.failed)  ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "! %s", p.c_str());
                ImGui::EndChild();
                for (const auto& n : s_batch.directX)
                    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "DirectX-style: %s (flip set in its .mat)", n.c_str());
                for (const auto& n : s_batch.unsure)
                    ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "Convention unclear: %s - check it in the material editor", n.c_str());
                if (ImGui::Button("Close##batch"))
                {
                    s_batch = BatchState{};
                    ImGui::CloseCurrentPopup();
                }
            }
        }
        else if (running)
        {
            ImGui::Text("Generating %d / %d: %s", s_batch.done + 1, s_batch.total, s_batch.current.c_str());
            ImGui::ProgressBar(s_batch.total ? (float)s_batch.done / (float)s_batch.total : 1.0f,
                               DPI_SCALED_IMVEC2(400, 0));
            if (ImGui::Button("Stop after this map"))
            {
                for (auto it = s_jobQueue.begin(); it != s_jobQueue.end();)
                    it = it->batch ? s_jobQueue.erase(it) : it + 1;
                s_batch.total = s_batch.done + (s_running ? 1 : 0);
            }
        }
        ImGui::EndPopup();
    }

    // Material-editor section under the map rows
    void drawGenerateFromNormal()
    {
        if (s_edit.normal.empty())
            return;
        const std::string normalPath = MaterialLibrary::resolveMapPath(s_edit, s_edit.normal);
        const std::string outPath    = MaterialLibrary::heightPathForNormal(normalPath);

        if (!ImGui::CollapsingHeader("Generate height from normal"))
            return;
        if (outPath.empty())
        {
            ImGui::TextWrapped("The normal map's name does not end in Normal / Nrm / Norm, so there is\n"
                               "no <name>Height.png to write it to.  Rename it, or use Tools/normal_to_height.py.");
            return;
        }

        drawGenerateOptions();
        ImGui::TextDisabled("Writes %s", outPath.c_str());
        boost::system::error_code ec;
        if (boost::filesystem::exists(outPath, ec))
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Exists - Generate overwrites it.");

        if (singleJobPending(s_name))
        {
            ImGui::TextUnformatted("Generating...");
        }
        else if (ImGui::Button("Generate##hgen"))
        {
            HeightJob job;
            job.normalPath  = normalPath;
            job.outPath     = outPath;
            job.opt         = currentOptions();
            job.forMaterial = s_name;
            s_jobQueue.push_back(job);
        }
        ImGui::SetItemTooltip("Integrates the normal map into a height map (fast FFT; ~0.2 s for 2048x2048).\n"
                              "Re-run with other Soften / Detail values and watch the wall update.");
    }
}

void openHeightBatchDialog(const std::string& folder)
{
    s_batchDialogFolder  = folder;
    s_batchDialogRequest = true;
}

void openMaterialEditor(const std::string& materialName)
{
    if (materialName.empty())
        return;
    s_name    = materialName;
    s_edit    = MaterialLibrary::Get().getDef(materialName);
    s_open    = true;
    s_unsaved = false;
    s_status.clear();
    ImGui::SetWindowFocus("Material Editor");
}

void drawMaterialEditorWindow()
{
    // Jobs and the batch dialog run whether or not the editor window is open
    pumpHeightJobs();
    drawBatchDialog();

    if (!s_open)
        return;

    ImGui::SetNextWindowSize(DPI_SCALED_IMVEC2(520, 560), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Material Editor", &s_open))
    {
        ImGui::End();
        return;
    }

    const bool isFile = MaterialLibrary::isMaterialFile(s_name);
    ImGui::TextWrapped("%s", s_name.c_str());
    if (isFile)
        ImGui::TextDisabled(".mat file - edits apply live; Save writes the file.");
    else
        ImGui::TextDisabled("Plain image: maps found by filename suffix.  Edits apply live to\n"
                            "every face using this image; Save as .mat keeps them.");
    ImGui::Separator();

    for (const auto& slot : kSlots)
        drawMapRow(slot);
    drawGenerateFromNormal();

    ImGui::Separator();

    if (ImGui::Checkbox("Flip normal green (DirectX-style map)", &s_edit.flipNormalGreen))
        applyLive();
    ImGui::SetItemTooltip("Turn this on if bumps look lit from the wrong side.");

    ImGui::BeginDisabled(s_edit.normal.empty());
    ImGui::SliderFloat("Normal strength", &s_edit.normalStrength, 0.0f, 4.0f, "%.2f");
    if (ImGui::IsItemDeactivatedAfterEdit()) applyLive();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Exaggerates (>1) or softens (<1) the normal map's bumps.\n"
                          "Shows under dynamic lights and reflections; baked lightmaps ignore it.");

    ImGui::BeginDisabled(s_edit.height.empty());
    ImGui::SliderFloat("Parallax depth", &s_edit.parallaxScale, 0.0f, 0.15f, "%.3f");
    if (ImGui::IsItemDeactivatedAfterEdit()) applyLive();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Relief depth in texture repeats (0.04 on a 2 m tile = 8 cm).\n"
                          "Needs a height map.  0 = off.  Console: r_parallax_steps caps the cost.");

    ImGui::BeginDisabled(!s_edit.roughness.empty());
    ImGui::SliderFloat("Roughness", &s_edit.roughnessValue, 0.0f, 1.0f);
    if (ImGui::IsItemDeactivatedAfterEdit()) applyLive();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Used only when there is no roughness map.");

    ImGui::BeginDisabled(!s_edit.metallic.empty());
    ImGui::SliderFloat("Metallic", &s_edit.metallicValue, 0.0f, 1.0f);
    if (ImGui::IsItemDeactivatedAfterEdit()) applyLive();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Used only when there is no metallic map.");

    // Surface type -> footsteps, impact effects, bolt stick/shatter
    const char* current = s_edit.surface.empty() ? "(guess from texture name)" : s_edit.surface.c_str();
    if (ImGui::BeginCombo("Surface", current))
    {
        if (ImGui::Selectable("(guess from texture name)", s_edit.surface.empty()))
        {
            s_edit.surface.clear();
            applyLive();
        }
        for (size_t i = 1; i < g_managedMaterialName.size(); i++)
        {
            const std::string& n = g_managedMaterialName[i];
            if (ImGui::Selectable(n.c_str(), s_edit.surface == n))
            {
                s_edit.surface = n;
                applyLive();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Physical surface for footsteps, bullet impacts and projectiles.");

    char shaderBuf[64];
    strncpy(shaderBuf, s_edit.shader.c_str(), sizeof(shaderBuf) - 1);
    shaderBuf[sizeof(shaderBuf) - 1] = '\0';
    if (ImGui::InputTextWithHint("Shader", "(face default)", shaderBuf, sizeof(shaderBuf)))
        s_edit.shader = shaderBuf;
    if (ImGui::IsItemDeactivatedAfterEdit()) applyLive();
    ImGui::SetItemTooltip("ShaderMaterialManager name, e.g. phong_perpixel.  Empty keeps the face's shader.\n"
                          "Clearing it takes effect on faces only after they recompile.");

    ImGui::Separator();

    if (isFile)
    {
        if (ImGui::Button("Save"))
        {
            if (saveTo(s_name))
            {
                s_unsaved = false;
                s_status  = "Saved.";
            }
        }
    }
    else
    {
        const std::string target = MaterialLibrary::suggestMaterialPath(s_name);
        if (ImGui::Button("Save as .mat"))
        {
            if (saveTo(target))
            {
                // Keep editing the new file from here on
                s_name    = target;
                s_edit    = MaterialLibrary::Get().getDef(target);
                s_unsaved = false;
                s_status  = "Wrote " + target + " - assign it with Apply Texture to use it.";
            }
        }
        ImGui::SetItemTooltip("Writes %s", target.c_str());
    }
    ImGui::SameLine();
    if (ImGui::Button("Revert"))
    {
        MaterialLibrary::Get().reload(s_name);
        s_edit    = MaterialLibrary::Get().getDef(s_name);
        s_unsaved = false;
        s_status  = isFile ? "Reverted to the file on disk." : "Reverted to the discovered maps.";
    }

    if (s_unsaved)
    {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "unsaved");
    }
    if (!s_status.empty())
        ImGui::TextWrapped("%s", s_status.c_str());

    ImGui::End();
}
