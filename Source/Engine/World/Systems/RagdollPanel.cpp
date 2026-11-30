// RagdollSystem::drawPanel - the in-game ragdoll tuning panel.
//
// Kept out of RagdollSystem.cpp so the runtime file stays about the runtime.
// Toggled by 'ragdoll_panel'; drawn every frame from Engine::run beside the
// console, and usable while the console is open (that is when the game shows
// a cursor).
//
// Edits go straight into the CACHED profile of the chosen mesh and drop its
// rig, so the next activation builds from them; 'Restart bodies' re-drops the
// ragdolls already lying there so the change is seen at once. 'Save overrides'
// writes only what was edited, as <override> elements, into the sidecar -
// creating it from the in-memory profile first if the mesh had none - so a
// later regeneration keeps the hand edits (RagdollProfile::load).

#include "Engine/World/Systems/RagdollSystem.h"

#include "Engine/Renderer/RenderManager.h"

#include <IMGUI/imgui.h>
#include <spdlog/spdlog.h>

#include <fstream>

namespace
{
    bool fileExists(const std::string& path)
    {
        std::ifstream f(path);
        return f.good();
    }
}

void RagdollSystem::drawPanel()
{
    if (!panelOpen)
        return;

    const float screenW = static_cast<float>(RenderManager::Get()->getConfiguration().width);
    ImGui::SetNextWindowPos(ImVec2(screenW - 500.0f, 80.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(480.0f, 640.0f), ImGuiCond_FirstUseEver);

    if (!ImGui::Begin("Ragdoll tuning", &panelOpen))
    {
        ImGui::End();
        return;
    }

    ImGui::TextDisabled("Open the console (~) for a cursor. Edits apply to the next ragdoll;");
    ImGui::TextDisabled("'Restart bodies' re-drops the ones already lying there.");
    ImGui::Checkbox("Debug draw (ragdoll_debug)", &debugDraw);
    ImGui::Separator();

    // --- Mesh choice: every profile the system has resolved this session ---------
    std::vector<std::string> meshes;
    for (const auto& c : m_cache)
        if (c.second.valid)
            meshes.push_back(c.first);

    if (meshes.empty())
    {
        ImGui::TextWrapped("No ragdoll profiles loaded yet. Kill something, or run "
                           "'ragdoll_generate' on an NPC, and its mesh appears here.");
        ImGui::End();
        return;
    }

    if (m_panelMesh.empty() || m_cache.find(m_panelMesh) == m_cache.end() || !m_cache[m_panelMesh].valid)
        m_panelMesh = meshes[0];

    if (ImGui::BeginCombo("Mesh", m_panelMesh.c_str()))
    {
        for (const std::string& m : meshes)
            if (ImGui::Selectable(m.c_str(), m == m_panelMesh))
                m_panelMesh = m;
        ImGui::EndCombo();
    }

    CacheEntry& entry = m_cache[m_panelMesh];
    PanelEdits& edits = m_edits[m_panelMesh];
    RagdollProfile& profile = entry.profile;

    ImGui::Text("%s  -  %zu bodies, %s", profile.path.c_str(), profile.bodies.size(),
                profile.generated ? "generated" : "hand-written");

    bool changed = false;

    // Body/limit editors. Each records the attribute it touched, so a save
    // writes exactly the hand edits and nothing the generator owns.
    auto editBody = [&](RagdollBodySpec& spec, const char* label, const char* attr, float& value,
                        float speed, float lo, float hi)
    {
        if (ImGui::DragFloat(label, &value, speed, lo, hi, "%.3f"))
        {
            edits.body[spec.joint][attr] = value;
            changed = true;
        }
    };

    auto editLimit = [&](RagdollBodySpec& spec, const char* label, const char* attr, float& value,
                         float lo, float hi)
    {
        if (ImGui::DragFloat(label, &value, 0.25f, lo, hi, "%.1f deg"))
        {
            edits.limits[spec.joint][attr] = value;
            changed = true;
        }
    };

    ImGui::Separator();
    ImGui::BeginChild("bodies", ImVec2(0.0f, -90.0f), false);

    for (size_t i = 0; i < profile.bodies.size(); ++i)
    {
        RagdollBodySpec& spec = profile.bodies[i];
        const bool edited = edits.body.count(spec.joint) || edits.limits.count(spec.joint);

        ImGui::PushID(static_cast<int>(i));
        const std::string header = spec.joint + (edited ? "  *" : "");
        if (ImGui::TreeNode(header.c_str()))
        {
            editBody(spec, "radius", "radius", spec.radius, 0.002f, 0.005f, 3.0f);
            editBody(spec, "half height (-1 = derived)", "halfHeight", spec.halfHeight, 0.002f, -1.0f, 5.0f);
            editBody(spec, "density", "density", spec.density, 0.01f, 0.05f, 10.0f);

            RagdollJointSpec& lim = spec.limits;
            editLimit(spec, "swing Y (bend plane)", "swingY", lim.swingY, 1.0f, 170.0f);
            editLimit(spec, "swing Z (sideways)",   "swingZ", lim.swingZ, 1.0f, 170.0f);
            editLimit(spec, "twist low",            "twistLo", lim.twistLo, -170.0f, 170.0f);
            editLimit(spec, "twist high",           "twistHi", lim.twistHi, -170.0f, 170.0f);

            if (lim.hasBend)
            {
                editLimit(spec, "cone centre", "centre", lim.centre, -150.0f, 150.0f);
                ImGui::TextDisabled("bend toward %.2f %.2f %.2f (mesh space)",
                                    lim.bend.X, lim.bend.Y, lim.bend.Z);
            }
            else
            {
                ImGui::TextDisabled("no bend direction: a symmetric cone about the rest pose");
            }

            ImGui::TreePop();
        }
        ImGui::PopID();
    }

    ImGui::EndChild();

    if (changed)
    {
        // Rebuilt on the next rigFor(). Live ragdolls keep the rig they were
        // built on (shared_ptr) until restarted.
        entry.rig.reset();
        entry.mesh = nullptr;
    }

    // --- Actions -------------------------------------------------------------------
    ImGui::Separator();

    if (ImGui::Button("Restart bodies"))
    {
        restartMesh(m_panelMesh);
        m_panelStatus = "restarted the ragdolls of this mesh";
    }

    ImGui::SameLine();
    if (ImGui::Button("Save overrides"))
    {
        const std::string sidecar = RagdollProfile::sidecarPath(m_panelMesh);

        bool ok = true;
        if (!fileExists(sidecar))
        {
            // Generated in memory: write it out as the base first. It already
            // carries the edits, and the overrides below repeat them, so a later
            // regeneration still keeps them.
            RagdollProfile base = profile;
            base.generated = true;
            ok = base.save(sidecar);
        }

        if (ok && (!edits.body.empty() || !edits.limits.empty()))
            ok = RagdollProfile::writeOverrides(sidecar, edits.body, edits.limits);

        m_panelStatus = ok ? "saved overrides to " + sidecar : "SAVE FAILED - see the log";
        if (ok)
            edits = PanelEdits();
    }

    ImGui::SameLine();
    if (ImGui::Button("Revert"))
    {
        // Back to the file (or a fresh generation). Live ragdolls are frozen.
        m_edits.erase(m_panelMesh);
        reloadProfiles();
        m_panelStatus = "reverted - profiles are re-read on next use";
    }

    if (!m_panelStatus.empty())
        ImGui::TextWrapped("%s", m_panelStatus.c_str());

    ImGui::End();
}
