#include "EditorInterface.h"
#include "EditorInterface_Internal.h"

#include "Editor/EditorState.h"
#include "Editor/ImGuiLogSink.h"

#include <IMGUI/imgui.h>
#include "Engine/Interface/ImGuiExtensions.h"

#include "Engine/Engine.h"
#include "Game/Components.h"
#include "Utility/Utility.h"

void EditorInterface::draw_window_scene_stats()
{
	if (!m_windowData.draw_window_scene_stats) { return; }

	if (ImGui::Begin("Scene Stats", &m_windowData.draw_window_scene_stats))
	{
		ImGui::Text(
			"FPS: %i\n"
			"Triangles: %i\n\n"
			"Scene Nodes:   %i\n"
			"Entities:      %i\n"
			"PhysX Objects: %i\n\n",
			RenderManager::Get()->driver()->getFPS(),
			RenderManager::Get()->driver()->getPrimitiveCountDrawn(),
			RenderManager::Get()->sceneManager()->getRootSceneNode()->getChildren().size(),
			WorldManager::Get()->world()->getEntityCount(),
			PhysicsManager::Get()->scene()->getNbActors(physx::PxActorTypeFlags(physx::PxActorTypeFlag::eRIGID_DYNAMIC)));
	}
	ImGui::End();
}

void EditorInterface::draw_window_console()
{
	// The editor drives the engine's one GameConsole rather than a window of
	// its own, so every registered command, every cvar and the log mirror
	// behave exactly as they do in game mode. The menu item and the CTRL+TAB /
	// tilde shortcuts only move the open flag.
	//
	// draw() is called every frame, not just while the flag is set: it owns the
	// slide-down animation and returns immediately once fully retracted, so
	// closing the console still animates out. ImGui's own delta is REAL frame
	// time -- Engine::getDeltaTime() is the fixed logic step, which is not what
	// the animation wants.
	GameConsole& console = Engine::Get()->gameConsole();
	console.setOpen(m_windowData.draw_window_console);
	console.draw(ImGui::GetIO().DeltaTime * 1000.0f);
}

void EditorInterface::draw_window_log()
{
	if (!m_windowData.draw_window_log) { return; }

	if (ImGui::Begin("Log", &m_windowData.draw_window_log))
	{
		if (ImGui::SmallButton("Clear"))
			ImGuiLogSink::instance()->clear();

		ImGui::Separator();
		ImGui::BeginChild("##log_scroll", ImVec2(0, 0), false, ImGuiWindowFlags_HorizontalScrollbar);

		auto entries = ImGuiLogSink::instance()->snapshot();
		for (const auto& e : entries)
		{
			ImVec4 color;
			switch (e.level)
			{
				case spdlog::level::warn:     color = ImVec4(1.00f, 0.85f, 0.20f, 1.0f); break;
				case spdlog::level::err:      color = ImVec4(1.00f, 0.35f, 0.35f, 1.0f); break;
				case spdlog::level::critical: color = ImVec4(1.00f, 0.20f, 0.20f, 1.0f); break;
				case spdlog::level::debug:    color = ImVec4(0.55f, 0.75f, 1.00f, 1.0f); break;
				case spdlog::level::trace:    color = ImVec4(0.55f, 0.55f, 0.65f, 1.0f); break;
				default:                      color = ImGui::GetStyleColorVec4(ImGuiCol_Text); break;
			}
			ImGui::TextColored(color, "%s", e.text.c_str());
		}

		if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
			ImGui::SetScrollHereY(1.0f);

		ImGui::EndChild();
	}
	ImGui::End();
}

void EditorInterface::draw_window_editor_settings()
{
	static bool open = false;
	static EditorConfiguration config = g_sceneInteractor.getConfiguration();

	if (!m_windowData.draw_window_editor_settings) { return; }

	if (ImGui::Begin("Editor Settings", &m_windowData.draw_window_editor_settings))
	{
		if (!open) {
			config = g_sceneInteractor.getConfiguration();
			open = true;
		}

		ImGui::Checkbox("Draw Light Range Sphere", &config.drawPointLightBounds);
		ImGui::SetItemTooltip("Show a wireframe sphere around the selected light\nvisualizing its Radius (reach).");

		ImGui::Checkbox("Animate Particle Effects", &config.animateParticles);
		ImGui::SetItemTooltip("Particle-emitter entities play in the editor viewport.\nConsole: fx_editor_preview 0/1 (this session only).");

		ImGui::Separator();

		ImGui::Text("Startup Scene");
		ImGui::SetItemTooltip("Scene the editor loads on launch.\nLeave blank to use the built-in default (TempleDungeon).");
		{
			char buf[512];
			memset(buf, 0, sizeof(buf));
			for (auto i = 0U; i < config.startupScenePath.size() && i < sizeof(buf) - 1; i++) buf[i] = config.startupScenePath[i];

			ImGui::PushID("startup_scene_file");
			ImGui::SetNextItemWidth(-64.0f);
			if (ImGui::InputText("##path", buf, sizeof(buf), ImGuiInputTextFlags_EnterReturnsTrue))
				config.startupScenePath = buf;

			ImGui::SameLine();
			if (ImGui::Button("...##browse"))
			{
				std::string chosen = Utility::OpenFileDialog(dialog_filter_scene_zip, "content\\scene");
				if (!chosen.empty())
					config.startupScenePath = chosen;
			}
			ImGui::PopID();
		}
		if (ImGui::SmallButton("Clear (use default scene)"))
			config.startupScenePath.clear();

		ImGui::Separator();

		if (ImGui::Button("Save"))
		{
			g_sceneInteractor.saveConfiguration(config);
			m_windowData.draw_window_editor_settings = false;
			open = false;
		}
		if (ImGui::Button("Cancel"))
		{
			m_windowData.draw_window_editor_settings = false;
			open = false;
		}
	}
	ImGui::End();
}

void EditorInterface::draw_window_entity_debug_info()
{
	if (!m_windowData.draw_window_entity_debug_info) { return; }

	ImGui::SetNextWindowSize(DPI_SCALED_IMVEC2(250, 350), ImGuiCond_FirstUseEver);
	if (ImGui::Begin("Entity Debugging Information", &m_windowData.draw_window_entity_debug_info))
	{
		if (g_currentSelectedObjectType == static_cast<unsigned int>(SELECTED_OBJECT_TYPE::ENTITY) && g_currentEntity < _entity_null_value)
		{
			auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(g_currentEntity);

			if (entity.isValid())
			{
				if (entity.hasComponent<DescriptorComponent>() && ImGui::CollapsingHeader("Descriptor"))
				{
					ImGui::Text("Entity ID: %i", entity.getComponent<DescriptorComponent>().id);
					ImGui::Text("Entity Name: %s", entity.getComponent<DescriptorComponent>().name);
				}
				if (entity.hasComponent<TransformComponent>() && ImGui::CollapsingHeader("Transform"))
				{
					ImGui::Text("Node ID: %i", entity.getComponent<TransformComponent>().node->getID());
				}
				if (entity.hasComponent<DataComponent>() && ImGui::CollapsingHeader("Data"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<RenderComponent>() && ImGui::CollapsingHeader("Render"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<MeshComponent>() && ImGui::CollapsingHeader("Mesh"))
				{
					ImGui::Text("Mesh Node ID: %i", entity.getComponent<MeshComponent>().node->getID());
				}
				if (entity.hasComponent<CameraComponent>() && ImGui::CollapsingHeader("Camera"))
				{
					ImGui::Text("Camera Node ID: %i", entity.getComponent<CameraComponent>().camera->getID());
				}
				if (entity.hasComponent<LightComponent>() && ImGui::CollapsingHeader("Light"))
				{
					ImGui::Text("Light Node ID: %i", entity.getComponent<LightComponent>().node->getID());
				}
				if (entity.hasComponent<PhysicsComponent>() && ImGui::CollapsingHeader("Physics"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<CCTComponent>() && ImGui::CollapsingHeader("CCT"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<BillboardSpriteComponent>() && ImGui::CollapsingHeader("Billboard Sprite"))
				{
					ImGui::Text("Mesh ID: %i", entity.getComponent<BillboardSpriteComponent>().node->getID());
				}
				if (entity.hasComponent<DebugSpriteComponent>() && ImGui::CollapsingHeader("DebugSprite"))
				{
					ImGui::Text("Mesh Node ID: %i", entity.getComponent<DebugSpriteComponent>().node->getID());
					ImGui::Text("Selector Node ID: %i", entity.getComponent<DebugSpriteComponent>().selectorNode->getID());
				}
				if (entity.hasComponent<DebugMeshComponent>() && ImGui::CollapsingHeader("DebugMesh"))
				{
					ImGui::Text("Mesh Node ID: %i", entity.getComponent<DebugMeshComponent>().node->getID());
				}
				if (entity.hasComponent<ScriptComponent>() && ImGui::CollapsingHeader("Script"))
				{
					auto& sc = entity.getComponent<ScriptComponent>();
					if (sc.scripts.empty())
						ImGui::Text("No scripts attached");

					static const char* k_hookNames[] = {
						"init", "update", "destroy", "onInteraction", "onKill", "onUse",
						"canUse", "onLogicEvent", "onPlayerCollide", "npcUpdate", "onImpact" };
					static_assert(sizeof(k_hookNames) / sizeof(k_hookNames[0]) == size_t(ScriptHook::Count),
						"k_hookNames must match ScriptHook");

					for (const auto& s : sc.scripts)
					{
						std::string hooks;
						for (size_t h = 0; h < size_t(ScriptHook::Count); ++h)
						{
							if (!s.hooks[h]) continue;
							if (!hooks.empty()) hooks += ",";
							hooks += k_hookNames[h];
						}

						ImGui::Text("%s | %s | %s | %s%s",
							s.file.c_str(), s.module.empty() ? "-" : s.module.c_str(),
							hooks.empty() ? "no hooks" : hooks.c_str(),
							s.enabled ? "enabled" : "disabled",
							s.compileFailed ? " | COMPILE FAILED" : (s.initialized ? "" : " | not initialised"));
					}

					if (!sc.vars.empty())
					{
						ImGui::Text("vars:");
						for (const auto& kv : sc.vars)
							ImGui::BulletText("%s = %s", kv.first.c_str(), kv.second.c_str());
					}
				}
				if (entity.hasComponent<LogicComponent>() && ImGui::CollapsingHeader("Logic Event"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<SoundComponent>() && ImGui::CollapsingHeader("Sound"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<MarkerComponent>() && ImGui::CollapsingHeader("Marker"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<TriggerZoneComponent>() && ImGui::CollapsingHeader("Trigger Zone"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<NPCComponent>() && ImGui::CollapsingHeader("NPC"))
				{
					auto& npc = entity.getComponent<NPCComponent>();
					ImGui::Text("Display Name: %s", npc.displayName.c_str());
					// factionOf(), not npc.faction — it is the resolver that
					// applies the pacified override and the range clamp, so this
					// shows what the hostility table will actually be indexed with.
					ImGui::Text("Faction: %s", factionName(factionOf(entity)));
					ImGui::Text("Pacified: %s", npc.pacified ? "yes" : "no");
				}
				if (entity.hasComponent<AutoKillComponent>() && ImGui::CollapsingHeader("Auto Kill"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<DamageReceiverComponent>() && ImGui::CollapsingHeader("Damage Receiver"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<ItemComponent>() && ImGui::CollapsingHeader("Item"))
				{
					ImGui::Text("No Data Present");
				}
				if (entity.hasComponent<SoundListenerComponent>() && ImGui::CollapsingHeader("Sound Listener"))
				{
					ImGui::Text("No Data Present");
				}
			}
			else
			{
				ImGui::Text("No valid entity selected.");
			}
		}
	}
	ImGui::End();
}
