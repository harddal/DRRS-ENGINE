#include "EditorInterface.h"
#include "EditorInterface_Internal.h"

#include "Editor/EditorState.h"
#include "Engine/Resource/FilePaths.h"
#include "Utility/Utility.h"

#include <IMGUI/imgui.h>
#include "Engine/Interface/ImGuiExtensions.h"

#include "Engine/Engine.h"
#include "Engine/Physics/Buoyancy.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/World/Systems/ParticleSystem.h"
#include "SPK.h"
#include "Game/Components.h"
#include "Engine/Script/ScriptManager.h"
#include "Engine/Renderer/IrrAssimp/IrrAssimpImport.h"
#include "Game/LogicLinks.h"
#include "Game/Item/ItemDatabase.h"
#include "Game/Gore/FractureManager.h"
#include "Engine/World/Systems/RenderSystem.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Engine/Physics/Constraints/ConstraintSettingsUI.h"
#include "Engine/Physics/Cloth/ClothManager.h"
#include "Engine/Renderer/SignTextMesh.h"
#include "Game/ConstraintAuthoringSystem.h"
#include <tinyxml2.h>
#include <boost/filesystem.hpp>

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <string>

// Which file dialog an [export] string global should open, if any. A script
// global is just a string to the engine, so the kind of file it names has to be
// guessed: the extension it already holds decides it, and failing that the
// variable's own name. A global that does not look like a path at all (an
// entity name, an animation name) gets no button rather than a misleading one.
//
// Returning dialog_filter_* keeps every browse button on the same filters the
// rest of the editor uses. The start directory is only a hint -- the dialog
// remembers where the user went last.
struct ScriptPathHint
{
	bool        isPath = false;
	const char* filter = "Any File\0*.*\0";
	const char* dir    = "content";
};

static ScriptPathHint scriptPathHintFor(const std::string& name, const std::string& value)
{
	auto hasExt = [&](std::initializer_list<const char*> exts)
	{
		const size_t dot = value.find_last_of('.');
		if (dot == std::string::npos) return false;
		std::string ext = value.substr(dot + 1);
		for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		for (const char* e : exts)
			if (ext == e) return true;
		return false;
	};

	std::string lname = name;
	for (auto& c : lname) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	auto named = [&](std::initializer_list<const char*> words)
	{
		for (const char* w : words)
			if (lname.find(w) != std::string::npos) return true;
		return false;
	};

	if (hasExt({ "wav", "ogg", "mp3", "flac" }) || named({ "sound", "audio", "sfx", "music", "noise" }))
		return { true, dialog_filter_sound,     "content\\sound" };

	if (hasExt({ "glb", "gltf", "obj", "fbx", "b3d", "x", "md2", "md3" }) || named({ "mesh", "model" }))
		return { true, dialog_filter_mesh,      "content\\mesh" };

	if (hasExt({ "png", "jpg", "jpeg", "bmp", "tga" }) || named({ "texture", "sprite", "image", "icon", "decal" }))
		return { true, dialog_filter_image,     "content\\texture" };

	if (hasExt({ "scn", "pak" }) || named({ "scene", "level", "map" }))
		return { true, dialog_filter_scene_zip, "content\\scene" };

	if (hasExt({ "ent" }) || named({ "entity", "prefab" }))
		return { true, dialog_filter_entity,    "content\\entity" };

	if (hasExt({ "asc" }) || named({ "script" }))
		return { true, dialog_filter_script,    "content\\script" };

	// Anything else that still reads as a path: a .psys emitter, a .mat, a
	// .item, a folder-qualified name. Opens unfiltered at content/.
	if (hasExt({ "psys", "mat", "item", "xml", "txt", "csv", "anim" })
		|| value.find('/') != std::string::npos
		|| named({ "file", "path" }))
		return { true };

	return {};
}

// Tooltip for the item just drawn: the script's own [tooltip "..."] first, then
// whatever the panel has to say about that kind of field. Nothing if both are empty.
static void scriptGlobalTooltip(const std::string& authored, const std::string& builtin = std::string())
{
	if (authored.empty() && builtin.empty()) return;
	if (!ImGui::BeginItemTooltip()) return;

	ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
	if (!authored.empty()) ImGui::TextUnformatted(authored.c_str());
	if (!authored.empty() && !builtin.empty()) ImGui::Separator();
	if (!builtin.empty()) ImGui::TextUnformatted(builtin.c_str());
	ImGui::PopTextWrapPos();

	ImGui::EndTooltip();
}

// The [export] globals of one script instance, edited in place. Writes go straight
// into the module's globals; save() reads them back by name. A [hidden] one is
// skipped here and only here: it is still saved and restored like the rest.
static void drawExposedGlobals(ScriptInstance& script)
{
	for (size_t slot = 0; slot < script.exposed_global_indexes.size(); ++slot)
	{
		const int        i    = script.exposed_global_indexes[slot];
		const ExportInfo info = slot < script.exposed_info.size() ? script.exposed_info[slot] : ExportInfo();

		if (info.hidden)
			continue;

		if (i < 0 || size_t(i) >= script.global_values.size() || size_t(i) >= script.globals.size())
			continue;

		std::string var_name = ScriptInstance::declName(script.globals[i].second);

		if (var_name.size() > 2)
		{
			if (var_name.at(0) == 'g' && var_name.at(1) == '_')
				var_name = var_name.substr(2);
		}

		// Unique per-slot ID: exposed globals can share a display name
		// with each other or with behavior properties in the same window
		ImGui::PushID(("script_gbl_" + std::to_string(i)).c_str());

		switch (script.global_values.at(i).first)
		{
		case AS_DATA_TYPE::INT:
			{
				auto* value = reinterpret_cast<int*>(script.global_values.at(i).second);

				// An int global named *falloff* is a distance-attenuation curve,
				// the same four SoLoud offers everywhere else in the editor, and
				// is worth a named list rather than a number nobody can read.
				// (Same convention as the "g_" prefix above and the path hints
				// below: the engine sees a plain int, the panel reads the name.)
				std::string lower = var_name;
				for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

				if (lower.find("falloff") != std::string::npos)
				{
					if (*value < 0 || *value > 3) *value = 1;
					ImGui::Combo(var_name.c_str(), value, "None\0Inverse\0Linear\0Exponential\0");
					scriptGlobalTooltip(info.tooltip,
						"How the volume falls off with distance.\n\n"
						"None         no attenuation; direction still pans.\n"
						"Inverse      natural, 1/distance. The engine default.\n"
						"Linear       straight line to silence at the far range.\n"
						"Exponential  drops away fast up close.");
				}
				else
				{
					ImGui::InputInt(var_name.c_str(), value, 1, 10);
					scriptGlobalTooltip(info.tooltip);
				}
				break;
			}
		case AS_DATA_TYPE::BOOL:
			{
				auto* value = reinterpret_cast<bool*>(script.global_values.at(i).second);
				ImGui::Checkbox(var_name.c_str(), value);
				scriptGlobalTooltip(info.tooltip);
				break;
			}
		case AS_DATA_TYPE::FLOAT:
			{
				auto* value = reinterpret_cast<float*>(script.global_values.at(i).second);
				ImGui::InputFloat(var_name.c_str(), value, 0, 0, "%.2f");
				scriptGlobalTooltip(info.tooltip);
				break;
			}
		case AS_DATA_TYPE::STRING:
			{
				auto* value = reinterpret_cast<std::string*>(script.global_values.at(i).second);
				char strbuf[256];
				memset(strbuf, 0, 256);
				for (auto j = 0U; j < value->size() && j < 255; j++) strbuf[j] = value->at(j);

				// A global that names a file gets a browse button, so a path
				// never has to be typed (or mistyped -- a wrong path is a silent
				// failure in most scripts: a sound that just never plays).
				const ScriptPathHint hint = scriptPathHintFor(var_name, *value);

				if (hint.isPath)
				{
					const float btnW = ImGui::CalcTextSize("...").x + ImGui::GetStyle().FramePadding.x * 2.0f;
					ImGui::SetNextItemWidth(ImGui::CalcItemWidth() - btnW - ImGui::GetStyle().ItemSpacing.x);
				}

				if (ImGui::InputText(hint.isPath ? "##script_gbl_path" : var_name.c_str(),
					strbuf, 256, ImGuiInputTextFlags_EnterReturnsTrue))
					value->assign(strbuf);

				// The field itself only commits on Enter, which is easy to miss.
				scriptGlobalTooltip(info.tooltip, hint.isPath
					? *value + "\n\nPress Enter to apply a typed path, or pick one with the button."
					: std::string());

				if (hint.isPath)
				{
					ImGui::SameLine();
					if (ImGui::Button("..."))
					{
						std::string chosen = Utility::RemoveAbsDir(Utility::OpenFileDialog(hint.filter, hint.dir));
						if (!chosen.empty())
							value->assign(chosen);
					}
					ImGui::SameLine();
					ImGui::TextUnformatted(var_name.c_str());
					scriptGlobalTooltip(info.tooltip);
				}
				break;
			}
		case AS_DATA_TYPE::VECTOR2:
			{
				auto* value = reinterpret_cast<irr::core::vector2df*>(script.global_values.at(i).second);
				float f2v[2] = { value->X, value->Y };
				if (ImGui::InputFloat2(var_name.c_str(), f2v, "%.2f"))
				{
					value->X = f2v[0];
					value->Y = f2v[1];
				}
				scriptGlobalTooltip(info.tooltip);
				break;
			}
		case AS_DATA_TYPE::VECTOR3:
			{
				auto* value = reinterpret_cast<irr::core::vector3df*>(script.global_values.at(i).second);
				float f3v[3];
				value->getAs3Values(f3v);
				if (ImGui::InputFloat3(var_name.c_str(), f3v, "%.2f"))
				{
					value->X = f3v[0];
					value->Y = f3v[1];
					value->Z = f3v[2];
				}
				scriptGlobalTooltip(info.tooltip);
				break;
			}
		default:
			break;
		}

		ImGui::PopID();
	}
}

// The attached-script list: add, remove, reorder, swap the file, open the editor
// and edit each instance's [export] globals.
//
// Shared by the ScriptComponent of an entity and the Scripts section of a static
// prop, which carries its own list (StaticProp::scripts) because props are not
// ECS entities. ownerId is what the hooks are dispatched with -- an entity id,
// or propHandleFromId(prop.id) for a prop.
void EditorInterface::draw_script_list(std::vector<ScriptInstance>& scripts, int ownerId)
{
	// Structural edits are recorded during the loop and applied after it, so
	// add, remove and move never invalidate the instance reference in use.
	enum class ScriptOp { None, Remove, MoveUp, MoveDown };
	ScriptOp op      = ScriptOp::None;
	size_t   opIndex = 0;

	ImGui::TextUnformatted("Scripts");
	ImGui::SameLine();
	if (ImGui::SmallButton("+ Add##script_add"))
	{
		std::string chosen = Utility::RemoveAbsDir(Utility::OpenFileDialog(dialog_filter_script, "content\\script"));
		if (!chosen.empty())
		{
			scripts.emplace_back(chosen);
			WorldManager::Get()->scriptSystem()->compileInstance(scripts.back());
		}
	}

	if (scripts.empty())
		ImGui::TextDisabled("No scripts attached");

	for (size_t idx = 0; idx < scripts.size(); ++idx)
	{
		auto& inst = scripts[idx];
		ImGui::PushID(static_cast<int>(idx));

		ImGui::Checkbox("##script_enabled", &inst.enabled);
		ImGui::SetItemTooltip("Unchecked: update() and every other hook are skipped.\nRe-checking does not re-run init().");

		ImGui::SameLine();
		const std::string label = inst.file.empty() ? std::string("<no file>") : Utility::FilenameFromPath(inst.file) + ".asc";
		ImGui::TextUnformatted(label.c_str());
		if (!inst.file.empty())
			ImGui::SetItemTooltip("%s\nmodule: %s", inst.file.c_str(), inst.module.c_str());

		ImGui::SameLine();
		ImGui::BeginDisabled(idx == 0);
		if (ImGui::ArrowButton("##script_up", ImGuiDir_Up)) { op = ScriptOp::MoveUp; opIndex = idx; }
		ImGui::EndDisabled();

		ImGui::SameLine();
		ImGui::BeginDisabled(idx + 1 >= scripts.size());
		if (ImGui::ArrowButton("##script_down", ImGuiDir_Down)) { op = ScriptOp::MoveDown; opIndex = idx; }
		ImGui::EndDisabled();

		ImGui::SameLine();
		ImGui::BeginDisabled(inst.file.empty());
		if (ImGui::SmallButton("Edit##script_edit_open"))
			EditorInterface::open_script_in_editor(inst.file);
		ImGui::EndDisabled();

		ImGui::SameLine();
		if (ImGui::SmallButton("...##script_browse"))
		{
			std::string chosen = Utility::RemoveAbsDir(Utility::OpenFileDialog(dialog_filter_script, "content\\script"));
			if (!chosen.empty())
			{
				// destroy (if it ran init) -> discard -> fresh file and values
				ScriptSystem::teardownInstance(inst, ownerId);
				inst.script_data.clear();
				inst.file = chosen;
				WorldManager::Get()->scriptSystem()->compileInstance(inst);
			}
		}

		ImGui::SameLine();
		if (ImGui::SmallButton("x##script_remove")) { op = ScriptOp::Remove; opIndex = idx; }
		ImGui::SetItemTooltip("Remove this script (runs its destroy() if it has started)");

		if (inst.compileFailed)
			ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Invalid script file!");

		size_t sameFile = 0;
		for (const auto& other : scripts)
			if (!inst.file.empty() && other.file == inst.file) ++sameFile;
		if (sameFile > 1)
			ImGui::TextDisabled("(attached %zu times)", sameFile);

		ImGui::Indent();
		drawExposedGlobals(inst);
		ImGui::Unindent();

		if (idx + 1 < scripts.size())
			ImGui::Separator();

		ImGui::PopID();
	}

	switch (op)
	{
	case ScriptOp::Remove:
		ScriptSystem::teardownInstance(scripts[opIndex], ownerId);
		scripts.erase(scripts.begin() + opIndex);
		break;
	case ScriptOp::MoveUp:
		std::swap(scripts[opIndex], scripts[opIndex - 1]);
		break;
	case ScriptOp::MoveDown:
		std::swap(scripts[opIndex], scripts[opIndex + 1]);
		break;
	default:
		break;
	}
}



static void s_loadAnimList(MeshComponent& mc)
{
    mc.animationList.clear();
    if (!mc.isAnimated || mc.mesh.empty())
        return;

    const std::string animPath = mc.mesh.substr(0, mc.mesh.find_last_of('.') + 1) + "anim";

    generateAnimFile(mc.mesh);

    tinyxml2::XMLDocument doc;
    if (doc.LoadFile(animPath.c_str()) != tinyxml2::XML_SUCCESS)
        return;

    auto* root = doc.FirstChild();
    if (!root) return;
    root = root->NextSibling();
    if (!root) return;

    for (auto* elem = root->FirstChildElement(); elem; elem = elem->NextSiblingElement())
    {
        const std::string tag = elem->Name();
        if (tag == "fps")
        {
            mc.fps = atoi(elem->GetText());
        }
        else if (tag == "animationList")
        {
            for (auto* sub = elem->FirstChildElement(); sub; sub = sub->NextSiblingElement())
            {
                std::string frames   = sub->GetText();
                std::string name     = sub->Attribute("name");
                bool        loop     = Utility::ProcessBoolStatement(std::string(sub->Attribute("loop")));
                mc.animationList.push_back(sAnimationData(
                    name,
                    std::stoi(frames.substr(0, frames.find_first_of(','))),
                    std::stoi(frames.substr(frames.find_first_of(',') + 1)),
                    loop));
            }
        }
    }
}

void EditorInterface::draw_window_add_component()
{
	if (!m_windowData.draw_window_add_component) { return; }

	if (ImGui::Begin("Add Component", &m_windowData.draw_window_add_component, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking))
	{
		static int current_selected_component = 0;
		const char* component_list =
			"Auto Kill\0"
			"Billboard Sprite\0"
			"Camera\0"
			"Character Controller\0"
			"Damage Receiver\0"
			"Data\0"
			"Debug Mesh\0"
			"Debug Sprite\0"
			"Descriptor\0"
			"Interaction\0"
			"Item\0"
			"Light\0"
			"Logic\0"
			"Marker\0"
			"Mesh\0"
			"NPC\0"
			"Physics\0"
			"Render\0"
			"Script\0"
			"Sound\0"
			"Sound Listener\0"
			"Transform\0"
			"Trigger Zone\0"
			"Dialog\0"
			"Tween\0"
			"Nav Agent\0"
			"Water\0"
			"Particle\0"
			"Behavior\0"
			"Skybox\0"
			"Constraint\0"
			"Cloth\0"
			"Sign\0\0"; // 33 - append only, index-aligned with ENTITY_COMPONENT

		ImGui::Combo("Component", &current_selected_component, component_list, 33);
		ImGui::SameLine();

		{
			if (ImGui::Button("Add"))
			{
				auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(g_currentEntity);

				if (entity.isValid())
				{
					switch (static_cast<ENTITY_COMPONENT>(current_selected_component))
					{
					case ENTITY_COMPONENT::BILLBOARDSPRITE:
						if (entity.hasComponent<BillboardSpriteComponent>()) break;
						entity.addComponent<BillboardSpriteComponent>();
						break;
					case ENTITY_COMPONENT::CAMERA:
						if (entity.hasComponent<CameraComponent>()) break;
						entity.addComponent<CameraComponent>();
						break;
					case ENTITY_COMPONENT::CHARACTERCONTROLLER:
						if (entity.hasComponent<CCTComponent>()) break;
						entity.addComponent<CCTComponent>();
						break;
					case ENTITY_COMPONENT::DEBUGMESH:
						if (entity.hasComponent<DebugMeshComponent>()) break;
						entity.addComponent<DebugMeshComponent>();
						break;
					case ENTITY_COMPONENT::DEBUGSPRITE:
						if (entity.hasComponent<DebugSpriteComponent>()) break;
						entity.addComponent<DebugSpriteComponent>();
						break;
					case ENTITY_COMPONENT::DESCRIPTOR:
						if (entity.hasComponent<DescriptorComponent>()) break;
						entity.addComponent<DescriptorComponent>();
						break;
					case ENTITY_COMPONENT::LIGHT:
						if (entity.hasComponent<LightComponent>()) break;
						entity.addComponent<LightComponent>();
						break;
					case ENTITY_COMPONENT::MESH:
						if (entity.hasComponent<MeshComponent>()) break;
						entity.addComponent<MeshComponent>();
						break;
					case ENTITY_COMPONENT::PHYSICS:
						if (entity.hasComponent<PhysicsComponent>()) break;
						entity.addComponent<PhysicsComponent>();
						break;
					case ENTITY_COMPONENT::RENDER:
						if (entity.hasComponent<RenderComponent>()) break;
						entity.addComponent<RenderComponent>();
						break;
					case ENTITY_COMPONENT::SCRIPT:
						if (entity.hasComponent<ScriptComponent>()) break;
						entity.addComponent<ScriptComponent>();
						break;
					case ENTITY_COMPONENT::SOUND:
						if (entity.hasComponent<SoundComponent>()) break;
						entity.addComponent<SoundComponent>();
						break;
					case ENTITY_COMPONENT::SOUNDLISTENER:
						if (entity.hasComponent<SoundListenerComponent>()) break;
						entity.addComponent<SoundListenerComponent>();
						break;
					case ENTITY_COMPONENT::TRANSFORM:
						if (entity.hasComponent<TransformComponent>()) break;
						entity.addComponent<TransformComponent>();
						break;
					case ENTITY_COMPONENT::AUTOKILL:
						if (entity.hasComponent<AutoKillComponent>()) break;
						entity.addComponent<AutoKillComponent>();
						break;
					case ENTITY_COMPONENT::DAMAGERECEIVER:
						if (entity.hasComponent<DamageReceiverComponent>()) break;
						entity.addComponent<DamageReceiverComponent>();
						break;
					case ENTITY_COMPONENT::DATA:
						if (entity.hasComponent<DataComponent>()) break;
						entity.addComponent<DataComponent>();
						break;
					case ENTITY_COMPONENT::INTERACTION:
						if (entity.hasComponent<InteractionComponent>()) break;
						entity.addComponent<InteractionComponent>();
						break;
					case ENTITY_COMPONENT::ITEM:
						if (entity.hasComponent<ItemComponent>()) break;
						entity.addComponent<ItemComponent>();
						break;
					case ENTITY_COMPONENT::LOGIC:
						if (entity.hasComponent<LogicComponent>()) break;
						entity.addComponent<LogicComponent>();
						break;
					case ENTITY_COMPONENT::MARKER:
						if (entity.hasComponent<MarkerComponent>()) break;
						entity.addComponent<MarkerComponent>();
						break;
					case ENTITY_COMPONENT::NPC:
						if (entity.hasComponent<NPCComponent>()) break;
						entity.addComponent<NPCComponent>();
						break;
					case ENTITY_COMPONENT::TRIGGERZONE:
						if (entity.hasComponent<TriggerZoneComponent>()) break;
						entity.addComponent<TriggerZoneComponent>();
						break;
					case ENTITY_COMPONENT::DIALOG:
						if (entity.hasComponent<DialogComponent>()) break;
						entity.addComponent<DialogComponent>();
						break;
					case ENTITY_COMPONENT::TWEEN:
						if (entity.hasComponent<TweenComponent>()) break;
						entity.addComponent<TweenComponent>();
						break;
					case ENTITY_COMPONENT::NAVAGENT:
						if (entity.hasComponent<NavAgentComponent>()) break;
						entity.addComponent<NavAgentComponent>();
						break;
					case ENTITY_COMPONENT::WATER:
						if (entity.hasComponent<WaterComponent>()) break;
						entity.addComponent<WaterComponent>();
						break;
					case ENTITY_COMPONENT::PARTICLE:
						if (entity.hasComponent<ParticleComponent>()) break;
						entity.addComponent<ParticleComponent>();
						break;
					case ENTITY_COMPONENT::BEHAVIOR:
						if (entity.hasComponent<BehaviorComponent>()) break;
						entity.addComponent<BehaviorComponent>();
						break;
					case ENTITY_COMPONENT::SKYBOX:
						if (entity.hasComponent<SkyboxComponent>()) break;
						entity.addComponent<SkyboxComponent>();
						break;
					case ENTITY_COMPONENT::CONSTRAINT:
						if (entity.hasComponent<ConstraintComponent>()) break;
						entity.addComponent<ConstraintComponent>();
						// anax does not re-filter on addComponent: without this the
						// authoring system (gizmos, validation) never sees it.
						entity.activate();
						break;
					case ENTITY_COMPONENT::CLOTH:
						if (entity.hasComponent<ClothComponent>()) break;
						entity.addComponent<ClothComponent>();
						entity.activate();   // same anax re-filter as above (ClothSystem)
						break;
					case ENTITY_COMPONENT::SIGN:
						if (entity.hasComponent<SignComponent>()) break;
						entity.addComponent<SignComponent>();
						entity.activate();   // same anax re-filter as above (SignSystem)
						break;
					}

					WorldManager::Get()->world()->refresh();
				}

				m_windowData.draw_window_add_component = false;
			}

			ImGui::SameLine();
		}

		if (ImGui::Button("Cancel"))
		{
			m_windowData.draw_window_add_component = false;
		}
	}
	ImGui::End();
}

// Font faces available to a sign: every .json under content/texture/font/.
// Scanned rather than hard-coded, so baking a new family with
// Tools/make_bitmap_font.py makes it appear in the combo with no code change.
// Cached because this runs inside a per-frame panel; the Rescan button is the
// way to pick up a sheet baked while the editor is open.
static std::vector<std::string>& s_signFontList(bool rescan = false)
{
	static std::vector<std::string> s_fonts;
	static bool s_scanned = false;
	if (s_scanned && !rescan)
		return s_fonts;

	s_scanned = true;
	s_fonts.clear();
	boost::system::error_code ec;
	for (boost::filesystem::directory_iterator it("content/texture/font", ec), end;
	     !ec && it != end; it.increment(ec))
	{
		if (!boost::filesystem::is_regular_file(it->status()))
			continue;
		const boost::filesystem::path& path = it->path();
		if (path.extension().string() != ".json")
			continue;
		s_fonts.push_back(path.stem().string());
	}
	std::sort(s_fonts.begin(), s_fonts.end());
	return s_fonts;
}

// Does this family have a baked bold / italic face? The convention the baker
// and SignTextMesh share is a "_bold" / "_italic" / "_bolditalic" suffix on the
// stem, so the check is a lookup rather than anything cleverer.
static bool s_signFaceExists(const std::string& base, const char* suffix)
{
	const std::vector<std::string>& fonts = s_signFontList();
	return std::find(fonts.begin(), fonts.end(), base + suffix) != fonts.end();
}

// The family a stem belongs to, with any face suffix stripped, so switching
// Bold off returns to "roboto" rather than leaving "roboto_bold" selected.
static std::string s_signFontBase(const std::string& stem)
{
	static const char* kSuffixes[] = { "_bolditalic", "_bold", "_italic" };
	for (int i = 0; i < 3; ++i)
	{
		const std::string suf = kSuffixes[i];
		if (stem.size() > suf.size() &&
		    stem.compare(stem.size() - suf.size(), suf.size(), suf) == 0)
			return stem.substr(0, stem.size() - suf.size());
	}
	return stem;
}

// LINK button for an entity-name field: starts a one-shot pick handled by
// SceneInteractionManager (viewport Shift+Click or hierarchy click).
static void s_drawLinkPickButton(entityid hostId, LinkPickField field, const char* tooltip)
{
	ImGui::PushID(static_cast<int>(field));

	const bool pickingThis = g_sceneInteractor.isLinkPicking()
		&& g_sceneInteractor.linkPickField() == field
		&& g_sceneInteractor.linkPickHost() == hostId;

	if (pickingThis)
	{
		ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.85f, 0.55f, 0.10f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.95f, 0.65f, 0.15f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.75f, 0.45f, 0.05f, 1.0f));
		if (ImGui::SmallButton("Picking... (Esc)"))
			g_sceneInteractor.cancelLinkPick();
		ImGui::PopStyleColor(3);
	}
	else
	{
		if (ImGui::SmallButton("Link..."))
			g_sceneInteractor.beginLinkPick(hostId, field);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", tooltip);
	}

	ImGui::PopID();
}

// Removable token chips for a comma-separated entity-name list. Chips turn red
// when the name resolves to no entity and yellow when it resolves to several.
// Shared with the brush editor panel (declared in EditorInterface_Internal.h).
void s_drawNameListChips(std::string& csv, const char* idLabel)
{
	if (csv.empty() || csv == "null")
		return;

	ImGui::PushID(idLabel);

	auto tokens = LogicLinks::splitNameList(csv);
	std::string removed;
	const float windowRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;

	for (auto i = 0U; i < tokens.size(); i++)
	{
		const auto& tok = tokens[i];
		const auto matches = WorldManager::Get()->managerSystem()->getEntitiesByName(tok).size();

		int styleCount = 0;
		if (matches == 0)
		{
			ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.70f, 0.15f, 0.15f, 1.0f));
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.85f, 0.25f, 0.25f, 1.0f));
			styleCount = 2;
		}
		else if (matches > 1)
		{
			ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.70f, 0.55f, 0.10f, 1.0f));
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.85f, 0.70f, 0.20f, 1.0f));
			styleCount = 2;
		}

		const std::string label = tok + " x";

		if (i > 0)
		{
			// Wrap chips when the next one would overflow the window
			const float nextWidth = ImGui::CalcTextSize(label.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f;
			if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + nextWidth < windowRight)
				ImGui::SameLine();
		}

		ImGui::PushID(static_cast<int>(i));
		if (ImGui::SmallButton(label.c_str()))
			removed = tok;
		ImGui::PopID();

		if (ImGui::IsItemHovered())
		{
			if (matches == 0)
				ImGui::SetTooltip("No entity named '%s' - click to remove", tok.c_str());
			else if (matches > 1)
				ImGui::SetTooltip("%d entities share this name (all will activate) - click to remove", static_cast<int>(matches));
			else
				ImGui::SetTooltip("Click to remove");
		}

		if (styleCount > 0)
			ImGui::PopStyleColor(styleCount);
	}

	if (!removed.empty())
		LogicLinks::removeName(csv, removed);

	ImGui::PopID();
}

// ---- Constraint inspector (physx_constraints_editor_plan.md, 6.3) ----

// Index-aligned with CONSTRAINT_SIGNAL_ACTION.
static const char* const k_constraintSignalNames[CSA_COUNT] = {
	"Nothing", "Toggle enabled", "Enable", "Disable", "Break",
	"Toggle drive", "Reverse", "Forward", "Back", "Stop"
};

// One end's body field: name, [Link...] [Sel] [World], and a status chip.
static void s_drawConstraintEnd(entityid hostId, ConstraintComponent& cc, int end)
{
	std::string&          name   = end ? cc.attachB : cc.attachA;
	std::array<float, 3>& anchor = end ? cc.anchorB : cc.anchorA;

	ImGui::PushID(end);

	// Where this end is in the world right now — kept when it becomes the world.
	irr::core::vector3df worldPoint;
	const bool haveWorld = ConstraintAuthoringSystem::anchorToWorld(name, anchor, worldPoint);

	char buf[256] = {};
	for (size_t i = 0; i < name.size() && i < 255; ++i) buf[i] = name[i];

	ImGui::TextUnformatted(end ? "Attach B" : "Attach A");
	ImGui::SameLine(80.0f);
	ImGui::SetNextItemWidth(150.0f);
	if (ImGui::InputText("##attach", buf, sizeof(buf), ImGuiInputTextFlags_EnterReturnsTrue) && name != buf)
	{
		// A newly named body is tied at its origin; Re-pick moves it onto the surface.
		name   = buf;
		anchor = { { 0.0f, 0.0f, 0.0f } };
		if (name.empty() && haveWorld)
			anchor = { { worldPoint.X, worldPoint.Y, worldPoint.Z } };
	}
	ImGui::SetItemTooltip("Entity name of this end. Empty = the world.");

	ImGui::SameLine();
	s_drawLinkPickButton(hostId, end ? LinkPickField::CONSTRAINT_ATTACH_B : LinkPickField::CONSTRAINT_ATTACH_A,
		"Pick the body for this end (Shift+Click in viewport or click in hierarchy)");

	size_t count = 0;
	anax::Entity* body = ConstraintAuthoringSystem::findNamed(name, &count);

	ImGui::SameLine();
	ImGui::BeginDisabled(body == nullptr);
	if (ImGui::SmallButton("Sel") && body)
	{
		g_sceneInteractor.setSelectedEntity(body->getComponent<DescriptorComponent>().id);
		g_currentSelectedObjectType = static_cast<unsigned int>(SELECTED_OBJECT_TYPE::ENTITY);
	}
	ImGui::EndDisabled();
	ImGui::SetItemTooltip("Select this body.");

	ImGui::SameLine();
	ImGui::BeginDisabled(name.empty());
	if (ImGui::SmallButton("World"))
	{
		name.clear();
		if (haveWorld)
			anchor = { { worldPoint.X, worldPoint.Y, worldPoint.Z } };
	}
	ImGui::EndDisabled();
	ImGui::SetItemTooltip("Make this end the world (keeps a two-point anchor where it is).");

	// Status: grey world, red missing, yellow ambiguous, orange no physics, green ok.
	ImGui::SameLine();
	if (name.empty())
		ImGui::TextDisabled("world");
	else if (count == 0)
		ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.3f, 1.0f), "not found");
	else if (count > 1)
		ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f), "%d share this name", static_cast<int>(count));
	else if (!ConstraintAuthoringSystem::isPhysicsBody(*body))
		ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "no physics: world");
	else
		ImGui::TextColored(ImVec4(0.45f, 0.9f, 0.5f, 1.0f), "ok");

	ImGui::PopID();
}

static void s_drawConstraintInspector(anax::Entity& entity)
{
	auto& cc = entity.getComponent<ConstraintComponent>();
	const entityid hostId = entity.getComponent<DescriptorComponent>().id;

	ImGui::PushID("constraint_inspector");

	// --- Type. A change keeps what still applies, like the tool gun's modes.
	int type = cc.params.type;
	ImGui::SetNextItemWidth(180.0f);
	if (drawConstraintTypeCombo("Type", type))
	{
		const ConstraintDesc old = cc.params;
		ConstraintDesc next = constraintDefaults(type, false);

		next.breakMult = old.breakMult;
		if (constraintIsLengthType(old.type) && constraintIsLengthType(type))
		{
			next.width   = old.width;
			next.collide = old.collide;
		}
		if ((old.type == CT_AXIS || old.type == CT_MOTOR) && (type == CT_AXIS || type == CT_MOTOR))
		{
			next.friction = old.friction;
			next.limited  = old.limited;
			next.limitLo  = old.limitLo;
			next.limitHi  = old.limitHi;
		}

		// Becoming a two-point type: a world end with no anchor yet would tie
		// to the world origin. Start it at the marker instead.
		if (constraintIsLengthType(type) && !constraintIsLengthType(old.type))
		{
			const irr::core::vector3df m = entity.getComponent<TransformComponent>().getPosition();
			for (int i = 0; i < 2; ++i)
			{
				std::string& n = i ? cc.attachB : cc.attachA;
				std::array<float, 3>& a = i ? cc.anchorB : cc.anchorA;
				if (n.empty())
					a = { { m.X, m.Y, m.Z } };
			}
		}

		cc.params = next;
	}
	ImGui::PushTextWrapPos(0.0f);
	ImGui::TextDisabled("%s", constraintHelp(type));
	ImGui::PopTextWrapPos();

	ImGui::Separator();

	// --- Ends
	s_drawConstraintEnd(hostId, cc, 0);
	if (type != CT_KEEPUPRIGHT)
		s_drawConstraintEnd(hostId, cc, 1);
	else
		ImGui::TextDisabled("Keep Upright holds Attach A's spawn tilt against the world.");

	// --- Frame
	auto& tool = g_sceneInteractor.getConstraintTool();
	if (constraintIsLengthType(type))
	{
		ImGui::Spacing();
		ImGui::TextDisabled("Anchors - each end's tie point, in its body's scaled local space\n(world space for a world end). The marker is only an icon.");
		for (int i = 0; i < 2; ++i)
		{
			ImGui::PushID(100 + i);
			std::array<float, 3>& a = i ? cc.anchorB : cc.anchorA;
			ImGui::SetNextItemWidth(220.0f);
			ImGui::InputFloat3(i ? "B" : "A", a.data(), "%.3f");
			ImGui::SameLine();
			if (tool.isRepicking(hostId, i))
			{
				ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.85f, 0.55f, 0.10f, 1.0f));
				if (ImGui::SmallButton("Shift+Click a surface... (Esc)"))
					tool.cancelRepick();
				ImGui::PopStyleColor();
			}
			else if (ImGui::SmallButton("Re-pick on surface"))
			{
				tool.beginRepick(hostId, i);
			}
			ImGui::PopID();
		}
	}
	else if (type == CT_SLIDER)
	{
		ImGui::TextDisabled("Pivot = this marker. Rotate it so the red (+X) arrow is the travel direction.");
	}
	else if (type == CT_BALLSOCKET)
	{
		ImGui::TextDisabled("Pivot = this marker. Its red (+X) arrow is the cone axis.");
	}
	else if (type != CT_KEEPUPRIGHT)
	{
		ImGui::TextDisabled("Pivot = this marker. Rotate it so the red (+X) arrow is the axle.");
	}

	// --- Settings (shared with the tool gun)
	ImGui::Spacing();
	ImGui::SeparatorText("Settings");
	ImGui::PushItemWidth(-150.0f);
	drawConstraintSettings(cc.params, CSF_KEYS_FOLD);
	ImGui::PopItemWidth();

	// --- Start
	ImGui::SeparatorText("Start");
	ImGui::Checkbox("Start enabled", &cc.startEnabled);
	ImGui::SetItemTooltip("Off: the constraint exists but holds nothing until a signal or script enables it.\nEnabling snaps the bodies back to how they were at level start.");

	if (type == CT_MOTOR || type == CT_WINCH)
	{
		ImGui::TextUnformatted("Initial drive");
		ImGui::SameLine();
		ImGui::RadioButton("off", &cc.initialDrive, 0);
		ImGui::SameLine();
		ImGui::RadioButton(type == CT_WINCH ? "reel in" : "forward", &cc.initialDrive, 1);
		ImGui::SameLine();
		ImGui::RadioButton(type == CT_WINCH ? "pay out" : "back", &cc.initialDrive, -1);
	}
	else if (type == CT_HYDRAULIC || type == CT_MUSCLE)
	{
		bool on = cc.initialDrive != 0;
		if (ImGui::Checkbox(type == CT_HYDRAULIC ? "Extend at start" : "Running at start", &on))
			cc.initialDrive = on ? 1 : 0;
	}

	// --- Logic
	ImGui::SeparatorText("Logic");
	{
		int action = (cc.signalAction >= 0 && cc.signalAction < CSA_COUNT) ? cc.signalAction : CSA_NONE;
		ImGui::SetNextItemWidth(180.0f);
		if (ImGui::Combo("On signal", &action, k_constraintSignalNames, CSA_COUNT))
			cc.signalAction = action;
		ImGui::SetItemTooltip("What a logic pulse (trigger, button, relay) does to this constraint.\nA script on this entity takes the signal instead, as everywhere else.");

		char recv[512] = {};
		for (size_t i = 0; i < cc.receiver.size() && i < 511; ++i) recv[i] = cc.receiver[i];
		ImGui::SetNextItemWidth(180.0f);
		if (ImGui::InputText("On break", recv, sizeof(recv), ImGuiInputTextFlags_EnterReturnsTrue))
			cc.receiver = recv;
		ImGui::SetItemTooltip("Comma-separated names fired when this constraint BREAKS (overload or a Break signal).\nNot fired when it is removed.");
		ImGui::SameLine();
		s_drawLinkPickButton(hostId, LinkPickField::CONSTRAINT_RECEIVER,
			"Pick an entity to fire when this breaks (Shift+Click in viewport or click in hierarchy)");
		s_drawNameListChips(cc.receiver, "##constraint_recv_chips");
	}

	// --- Problems
	std::vector<ConstraintAuthoringSystem::Issue> issues;
	ConstraintAuthoringSystem::validateOne(entity, issues);
	if (!issues.empty())
	{
		ImGui::Spacing();
		ImGui::PushTextWrapPos(0.0f);
		for (const auto& issue : issues)
			ImGui::TextColored(issue.error ? ImVec4(1.0f, 0.35f, 0.3f, 1.0f) : ImVec4(1.0f, 0.8f, 0.25f, 1.0f),
				"%s %s", issue.error ? "Error:" : "Warning:", issue.text.c_str());
		ImGui::PopTextWrapPos();
	}

	// --- Live (only while playing, if the editor UI is ever shown over play)
	if (Engine::Get()->isGameMode())
	{
		ImGui::SeparatorText("Live");
		static const char* const states[] = { "PENDING", "LIVE", "DISABLED", "GONE" };
		const ConstraintManager& cm = ConstraintManager::get();
		ImGui::Text("handle #%u  %s", cc.handle, (cc.state >= 0 && cc.state < 4) ? states[cc.state] : "?");
		if (cm.isValid(cc.handle))
		{
			const ConstraintDesc* live = cm.desc(cc.handle);
			if (live && live->breakMult > 0.0f)
				ImGui::Text("load %.0f%% of break", cm.load(cc.handle) * 100.0f);
			else
				ImGui::Text("force %.0f (unbreakable)", cm.load(cc.handle));
			if (type == CT_AXIS || type == CT_MOTOR)  ImGui::Text("angle %.1f deg", cm.angle(cc.handle));
			if (type == CT_SLIDER)                    ImGui::Text("slide %.2f", cm.slide(cc.handle));
			if (constraintIsLengthType(type))         ImGui::Text("length %.2f", cm.length(cc.handle));
			ImGui::Text("drive %d", cm.drive(cc.handle));
		}
	}

	ImGui::PopID();
}

// Cloth (To Do Lists/cloth_solver_plan.md, Phase 1). Every widget edits
// cc.def directly; ClothSystem::reconcile() notices the change next frame and
// rebuilds (shape, mass, pins) or applies it in place (everything else).
static void s_drawClothInspector(anax::Entity& entity)
{
	auto& cc = entity.getComponent<ClothComponent>();
	ClothDef& d = cc.def;

	ImGui::PushID("cloth_inspector");

	auto row = [](const char* label) {
		ImGui::TableNextRow();
		ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted(label);
		ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
	};

	auto beginTable = [](const char* id) {
		if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingFixedFit))
			return false;
		ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 90.0f);
		ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);
		return true;
	};

	// --- Shape -------------------------------------------------------------------
	ImGui::SeparatorText("Shape");
	if (beginTable("##cloth_shape"))
	{
		row("Size");
		float size[2] = { d.width, d.height };
		if (ImGui::DragFloat2("##size", size, 0.02f, 0.05f, 100.0f, "%.2f"))
		{
			d.width  = (std::max)(0.05f, size[0]);
			d.height = (std::max)(0.05f, size[1]);
		}
		ImGui::SetItemTooltip("Width (along the entity's X) and height, in world units.\n"
		                      "The top edge is centred on the entity.");

		row("Segments");
		int seg[2] = { d.segmentsU, d.segmentsV };
		if (ImGui::DragInt2("##segments", seg, 0.2f, 1, 128))
		{
			d.segmentsU = seg[0];
			d.segmentsV = seg[1];
		}
		ImGui::SetItemTooltip("Grid resolution across and down. Cost grows with\n"
		                      "(segments + 1)^2 particles: 20 x 20 is ~440, 32 x 32 ~1100.");

		static const char* k_pinNames[] = { "None (falls)", "Top edge", "Top corners", "Left edge",
		                                    "Four corners", "Bottom edge", "Side edges", "All edges" };
		row("Pinned");
		ImGui::Combo("##pin", &d.pin, k_pinNames, 8);
		ImGui::SetItemTooltip("Which particles hold still (follow this entity, or an anchor).\n"
		                      "Top edge: banner, curtain.  Top corners: sagging tarp.\n"
		                      "Left edge: flag on a pole.  Four corners: net, tied tarp.\n"
		                      "Side edges: hammock, sling.  All edges: trampoline.\n"
		                      "Hand-placed pins (below) are added on top.");

		// Hand-placed pins: click the map to toggle a pin on the nearest
		// particle. Stored normalised ("u,v;..."), so they survive a change of
		// segment count. Top of the map = top edge of the cloth.
		row("Hand pins");
		{
			auto pins = ClothDef::parsePins(d.customPins);
			const int cols = d.segmentsU + 1, rows = d.segmentsV + 1;
			const float availW = ImGui::GetContentRegionAvail().x;
			const float w = availW < 220.0f ? availW : 220.0f;
			float h = w * (d.height / d.width);
			if (h > 220.0f) h = 220.0f;
			if (h < 40.0f)  h = 40.0f;
			const float pad = 6.0f;

			const ImVec2 p0 = ImGui::GetCursorScreenPos();
			ImGui::InvisibleButton("##pinmap", ImVec2(w, h));
			const bool hovered = ImGui::IsItemHovered();
			ImDrawList* dl = ImGui::GetWindowDrawList();
			dl->AddRectFilled(p0, ImVec2(p0.x + w, p0.y + h), IM_COL32(30, 32, 38, 255), 3.0f);
			dl->AddRect(p0, ImVec2(p0.x + w, p0.y + h), IM_COL32(90, 95, 110, 255), 3.0f);

			auto toScreen = [&](float u, float v) {
				return ImVec2(p0.x + pad + u * (w - 2 * pad), p0.y + pad + v * (h - 2 * pad));
			};
			auto snap = [&](float u, float v) {
				const int c = static_cast<int>(u * d.segmentsU + 0.5f);
				const int r = static_cast<int>(v * d.segmentsV + 0.5f);
				return std::make_pair(static_cast<float>(c) / d.segmentsU, static_cast<float>(r) / d.segmentsV);
			};

			// The mode's pins (as ClothInstance::buildGrid picks them).
			auto isModePin = [&](int r, int c) {
				const bool top = r == 0, bottom = r == rows - 1, left = c == 0, right = c == cols - 1;
				switch (d.pin)
				{
				case 1: return top;
				case 2: return top && (left || right);
				case 3: return left;
				case 4: return (top || bottom) && (left || right);
				case 5: return bottom;
				case 6: return left || right;
				case 7: return top || bottom || left || right;
				default: return false;
				}
			};

			// Faint grid (every particle when small, every Nth line when dense).
			const int stepC = cols > 33 ? (cols + 31) / 32 : 1, stepR = rows > 33 ? (rows + 31) / 32 : 1;
			for (int r = 0; r < rows; r += stepR)
				for (int c = 0; c < cols; c += stepC)
				{
					const ImVec2 q = toScreen(static_cast<float>(c) / d.segmentsU, static_cast<float>(r) / d.segmentsV);
					dl->AddCircleFilled(q, 1.2f, IM_COL32(110, 115, 130, 255));
				}
			for (int r = 0; r < rows; ++r)
				for (int c = 0; c < cols; ++c)
					if (isModePin(r, c))
						dl->AddCircleFilled(toScreen(static_cast<float>(c) / d.segmentsU,
						                             static_cast<float>(r) / d.segmentsV), 2.5f, IM_COL32(200, 180, 60, 255));
			for (const auto& pp : pins)
			{
				const auto sp = snap(pp.first, pp.second);
				dl->AddCircleFilled(toScreen(sp.first, sp.second), 4.0f, IM_COL32(255, 130, 30, 255));
			}

			if (hovered)
			{
				const ImVec2 m = ImGui::GetIO().MousePos;
				float u = (m.x - p0.x - pad) / (w - 2 * pad), v = (m.y - p0.y - pad) / (h - 2 * pad);
				u = u < 0 ? 0 : (u > 1 ? 1 : u);
				v = v < 0 ? 0 : (v > 1 ? 1 : v);
				const auto sp = snap(u, v);
				dl->AddCircle(toScreen(sp.first, sp.second), 5.0f, IM_COL32(255, 255, 255, 200));

				if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
				{
					bool removed = false;
					for (auto it = pins.begin(); it != pins.end(); ++it)
					{
						const auto sq = snap(it->first, it->second);
						if (sq == sp) { pins.erase(it); removed = true; break; }
					}
					if (!removed)
						pins.push_back(sp);
					d.customPins = ClothDef::formatPins(pins);
				}
				ImGui::SetTooltip("Click to add / remove a pin here (u %.2f, v %.2f).\n"
				                  "Yellow: the Pinned mode's pins.  Orange: hand-placed.", sp.first, sp.second);
			}

			if (!pins.empty())
			{
				ImGui::SameLine();
				if (ImGui::SmallButton("Clear##pins"))
					d.customPins.clear();
			}
		}

		row("Lie flat");
		ImGui::Checkbox("##flat", &d.flat);
		ImGui::SetItemTooltip("Build the sheet lying along the entity's +Z instead of\n"
		                      "hanging down its -Y, so it swings down from its pins.\n"
		                      "A sheet built hanging is already at rest.");

		ImGui::EndTable();
	}

	// --- Anchors -------------------------------------------------------------------------
	ImGui::SeparatorText("Anchors");
	if (beginTable("##cloth_anchors"))
	{
		const entityid hostId = entity.getComponent<DescriptorComponent>().id;
		static const char* const kState[] = { "", "following", "pulling", "not found", "released" };
		static const ImVec4 kStateCol[] = {
			ImVec4(0.6f, 0.6f, 0.6f, 1.0f), ImVec4(0.6f, 0.8f, 1.0f, 1.0f), ImVec4(0.4f, 0.9f, 0.4f, 1.0f),
			ImVec4(1.0f, 0.4f, 0.4f, 1.0f), ImVec4(1.0f, 0.65f, 0.2f, 1.0f) };

		auto anchorRow = [&](const char* label, std::string& name, LinkPickField field, int slot) {
			ImGui::TableNextRow();
			ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted(label);
			ImGui::TableSetColumnIndex(1);
			ImGui::PushID(label);
			char buf[128] = {};
			for (size_t i = 0; i < name.size() && i < 127; ++i) buf[i] = name[i];
			ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
			if (ImGui::InputText("##name", buf, sizeof(buf), ImGuiInputTextFlags_EnterReturnsTrue))
				name = buf;
			ImGui::SameLine();
			s_drawLinkPickButton(hostId, field,
			                     "Pick the entity these pins hang from: Shift+Click it in the\n"
			                     "viewport, or click it in the hierarchy. With a dynamic PhysX\n"
			                     "body it is pulled by the cloth in return.");
			if (!name.empty())
			{
				ImGui::SameLine();
				if (ImGui::SmallButton("x"))
					name.clear();
				const int st = cc.instanceId ? static_cast<int>(ClothManager::get().anchorState(cc.instanceId, slot)) : 0;
				if (st > 0 && st < 5)
				{
					ImGui::SameLine();
					ImGui::TextColored(kStateCol[st], "%s", kState[st]);
				}
			}
			ImGui::PopID();
		};

		anchorRow("Anchor A", d.anchorA, LinkPickField::CLOTH_ANCHOR_A, ClothInstance::kSlotA);
		anchorRow("Anchor B", d.anchorB, LinkPickField::CLOTH_ANCHOR_B, ClothInstance::kSlotB);

		static const char* k_anchorModes[] = { "All pins -> A", "Left half -> A, right -> B", "Hand pins -> A" };
		row("Which pins");
		ImGui::Combo("##anchormode", &d.anchorMode, k_anchorModes, 3);
		ImGui::SetItemTooltip("All pins -> A: the whole pinned edge hangs from A (banner on a cart).\n"
		                      "Left/right: hammock or net between A and B.\n"
		                      "Hand pins -> A: the Pinned mode stays on this entity, the\n"
		                      "hand-placed pins tie to A (curtain with a corner tied to a crate).\n"
		                      "Pins whose side has no anchor stay on this entity. If an\n"
		                      "anchor is destroyed in game, its pins let go.");

		ImGui::EndTable();
	}

	// --- Physical --------------------------------------------------------------------
	ImGui::SeparatorText("Material");
	if (beginTable("##cloth_phys"))
	{
		row("Mass");
		ImGui::DragFloat("##mass", &d.massPerArea, 0.01f, 0.01f, 20.0f, "%.2f kg/m^2");
		ImGui::SetItemTooltip("Weight per square unit. Only matters against other\n"
		                      "forces (wind, water, pushing props) -- gravity alone\n"
		                      "drapes light and heavy cloth the same.");

		row("Stretch");
		ImGui::DragFloat("##stretch", &d.stretchCompliance, 0.0001f, 0.0f, 0.1f, "%.1e",
		                 ImGuiSliderFlags_Logarithmic);
		ImGui::SetItemTooltip("Stretch compliance (m/N). 0 = does not stretch at all.\n"
		                      "1e-3 is a little elastic, 1e-1 is rubber.");

		row("Bend");
		ImGui::DragFloat("##bend", &d.bendCompliance, 0.0001f, 0.0f, 0.03f, "%.1e",
		                 ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
		ImGui::SetItemTooltip("Bend compliance (m/N): how easily it folds.\n"
		                      "1e-4 stiff canvas, 1e-3 cotton, 1e-2 silk.\n"
		                      "Capped at 3e-2: softer, a fine cloth shakes\n"
		                      "itself apart.");

		row("Damping");
		ImGui::DragFloat("##damping", &d.damping, 0.01f, 0.0f, 10.0f, "%.2f /s");
		ImGui::SetItemTooltip("How fast motion dies out (air drag stand-in).");

		row("Tethers");
		ImGui::Checkbox("##tethers", &d.tethers);
		ImGui::SetItemTooltip("Keep every particle within 1% of its distance to the\n"
		                      "nearest pin. Stops hanging cloth sagging like rubber;\n"
		                      "turn off only to see what they do.");

		ImGui::EndTable();
	}

	// --- Collision ------------------------------------------------------------------
	ImGui::SeparatorText("Collision");
	if (beginTable("##cloth_collide"))
	{
		row("Collide");
		ImGui::Checkbox("##collide", &d.collide);
		ImGui::SetItemTooltip("Collide with the PhysX world: brushes, static and\n"
		                      "dynamic props, ragdolls, the player. Dynamic props\n"
		                      "are pushed back (console: cloth_coupling).");

		if (d.collide)
		{
			row("Thickness");
			ImGui::DragFloat("##thickness", &d.thickness, 0.001f, 0.001f, 0.5f, "%.3f");
			ImGui::SetItemTooltip("How far the cloth stays off surfaces, in units.\n"
			                      "Too small and it z-fights what it lies on;\n"
			                      "too big and it floats.");

			row("Friction");
			ImGui::DragFloat("##friction", &d.friction, 0.01f, 0.0f, 2.0f, "%.2f");
			ImGui::SetItemTooltip("Grip on surfaces. Holds on a slope when it exceeds\n"
			                      "tan(slope angle): 0.58 for 30 degrees, 1.0 for 45.");
		}

		row("Self-collide");
		ImGui::Checkbox("##selfcollide", &d.selfCollide);
		ImGui::SetItemTooltip("Collide with itself: folds pile up instead of passing\n"
		                      "through each other and tangling (console: cloth_self).");
		if (d.selfCollide)
		{
			row("Self thickness");
			ImGui::DragFloat("##selfthickness", &d.selfThickness, 0.001f, 0.002f, 0.2f, "%.3f");
			ImGui::SetItemTooltip("How far apart its own layers stay, in units. Keep it\n"
			                      "under about a third of a segment's size: thicker\n"
			                      "stiffens folds and makes piles puffy.");
		}

		ImGui::EndTable();
	}

	// --- Tearing ----------------------------------------------------------------------
	ImGui::SeparatorText("Tearing");
	if (beginTable("##cloth_tear"))
	{
		row("Tearable");
		ImGui::Checkbox("##tearable", &d.tearable);
		ImGui::SetItemTooltip("Rounds, projectiles and blasts punch holes in it,\n"
		                      "melee swings cut it cleanly, and it rips where it\n"
		                      "is pulled too far. Game mode only:\n"
		                      "the editor preview never tears. Pieces that come\n"
		                      "loose fall on their own and vanish after a while.\n"
		                      "Off = shots and blasts still push it about.");

		if (d.tearable)
		{
			row("Rips at");
			ImGui::DragFloat("##tearstretch", &d.tearStretch, 0.01f, 1.05f, 10.0f, "x%.2f");
			ImGui::SetItemTooltip("An edge held longer than this x its rest length\n"
			                      "for a few ticks rips, the rip running across the\n"
			                      "pull (nothing is lost). Keep above 1.35 (a sheet\n"
			                      "wrapped over a box corner reaches that). 10 =\n"
			                      "only damage tears it.");

			row("Hole size");
			ImGui::DragFloat("##holescale", &d.holeScale, 0.01f, 0.0f, 10.0f, "x%.2f");
			ImGui::SetItemTooltip("Multiplies the hole each hit makes. 0.7 tough\n"
			                      "canvas, 1 cotton, 1.5 silk or rotten sailcloth.\n"
			                      "Console: cloth_hole sets the base sizes.");
		}

		ImGui::EndTable();
	}

	// --- Look ----------------------------------------------------------------------
	ImGui::SeparatorText("Look");
	if (beginTable("##cloth_look"))
	{
		row("Texture");
		char pathBuf[256] = {};
		for (size_t i = 0; i < d.texture.size() && i < 255; ++i) pathBuf[i] = d.texture[i];
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x
			- ImGui::CalcTextSize("...").x
			- ImGui::GetStyle().FramePadding.x * 4.0f
			- ImGui::GetStyle().ItemSpacing.x);
		if (ImGui::InputText("##texture", pathBuf, sizeof(pathBuf), ImGuiInputTextFlags_EnterReturnsTrue))
			d.texture = pathBuf;
		ImGui::SetItemTooltip("Empty = a generated woven fabric in the colour below.");
		ImGui::SameLine();
		if (ImGui::Button("...##texture_browse"))
		{
			std::string chosen = Utility::RemoveAbsDir(
				Utility::OpenFileDialog("Images (*.png;*.jpg;*.tga)\0*.png;*.jpg;*.jpeg;*.tga\0All Files\0*.*\0",
				                        "content\\texture"));
			if (!chosen.empty())
				d.texture = chosen;
		}

		if (d.texture.empty())
		{
			row("Colour");
			float col[3] = { d.colorR, d.colorG, d.colorB };
			if (ImGui::ColorEdit3("##colour", col))
			{
				d.colorR = col[0];
				d.colorG = col[1];
				d.colorB = col[2];
			}
		}

		row("Tiling");
		float tile[2] = { d.uvTilingU, d.uvTilingV };
		if (ImGui::DragFloat2("##tiling", tile, 0.01f, 0.01f, 100.0f, "%.2f"))
		{
			d.uvTilingU = (std::max)(0.01f, tile[0]);
			d.uvTilingV = (std::max)(0.01f, tile[1]);
		}
		ImGui::SetItemTooltip("Texture repeats across and down the sheet.");

		ImGui::EndTable();
	}

	// --- Live --------------------------------------------------------------------------
	ImGui::SeparatorText("Simulation");
	if (const ClothInstance* inst = cc.instanceId ? ClothManager::get().find(cc.instanceId) : nullptr)
	{
		const ClothSolver& s = inst->solver();
		ImGui::TextDisabled("%zu particles, %zu constraints, %.3f ms/step",
		                    s.particleCount(), s.distances().size(), inst->lastStepMs());
	}
	else
	{
		ImGui::TextDisabled("not built");
	}

	bool preview = ClothManager::editorPreview();
	if (ImGui::Checkbox("Simulate in editor", &preview))
		ClothManager::setEditorPreview(preview);
	ImGui::SetItemTooltip("Global. Off = every cloth shows its rest shape.\n"
	                      "Console: cloth_editor_preview 0/1");

	ImGui::SameLine();
	if (ImGui::Button("Reset"))
	{
		if (cc.instanceId)
			ClothManager::get().remove(cc.instanceId);
		cc.instanceId = 0;   // reconcile rebuilds it at rest next frame
	}
	ImGui::SetItemTooltip("Rebuild the cloth at rest (restart the simulation).");

	int debug = ClothManager::get().debugMode();
	ImGui::SetNextItemWidth(160.0f);
	if (ImGui::Combo("Debug lines", &debug, "Off\0Edges by strain\0+ bend & tethers\0+ colliders\0\0"))
		ClothManager::get().setDebugMode(debug);
	ImGui::SetItemTooltip("Global. Console: cloth_debug 0/1/2/3");

	ImGui::PopID();
}

bool EditorInterface::draw_component_properties(ENTITY_COMPONENT component, anax::Entity& entity)
{
	switch (component)
	{
	case ENTITY_COMPONENT::AUTOKILL:
		{
			if (!entity.hasComponent<AutoKillComponent>())
				return false;

			ImGui::Text("Component contains no adjustable properties");
			break;
		}
	case ENTITY_COMPONENT::BILLBOARDSPRITE:
		{
			if (!entity.hasComponent<BillboardSpriteComponent>())
				return false;

			auto& billboardsprite = entity.getComponent<BillboardSpriteComponent>();

			if (ImGui::BeginTable("##bb_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 80.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Visible");
				ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##bb_vis", &billboardsprite.isVisible);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Animated");
				ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##bb_anim", &billboardsprite.animated);
				ImGui::SetItemTooltip("Play the sprite as a flipbook animation.\nThe texture is treated as a sprite sheet and cut into frames of Frame Width x Frame Height pixels.");

				if (billboardsprite.animated)
				{
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Loop");
					ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##bb_loop", &billboardsprite.loop);

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("FPS");
					ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
					ImGui::InputInt("##bb_fps", &billboardsprite.fps);
					ImGui::SetItemTooltip("Flipbook playback speed in frames per second.");

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Frame Width");
					ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
					ImGui::InputInt("##bb_fw", &billboardsprite.split_x);
					ImGui::SetItemTooltip("Width in pixels of a single frame in the sprite sheet.");

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Frame Height");
					ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
					ImGui::InputInt("##bb_fh", &billboardsprite.split_y);
					ImGui::SetItemTooltip("Height in pixels of a single frame in the sprite sheet.");
				}

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Scale X");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				ImGui::InputFloat("##bb_sx", &billboardsprite.scale_x);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Scale Y");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				ImGui::InputFloat("##bb_sy", &billboardsprite.scale_y);

				ImGui::EndTable();
			}

			ImGui::Spacing();

			auto tstr = billboardsprite.sprite;
			char buf[256];

			memset(buf, '\0', 256);
			for (auto c = 0U; c < tstr.size(); c++) buf[c] = tstr[c];

			if (ImGui::InputText("##bb_sprite_tex", buf, 256, ImGuiInputTextFlags_EnterReturnsTrue))
			{
				tstr = buf;
				billboardsprite.node->setMaterialTexture(0, RenderManager::Get()->driver()->getTexture(tstr.c_str()));
			}
			ImGui::SameLine();
			if (ImGui::Button("...##bb_sprite_browse"))
				show_window_texture_browser("mesh2d_sprite");

			if (g_textureBrowserRequestID == "mesh2d_sprite" && g_currentSelectedTexture != "null")
			{
				billboardsprite.sprite = g_currentSelectedTexture;
				billboardsprite.node->setMaterialTexture(
					0, RenderManager::Get()->driver()->getTexture(billboardsprite.sprite.c_str()));
				g_currentSelectedTexture = "null";
				g_textureBrowserRequestID.clear();
			}

			break;
		}
	case ENTITY_COMPONENT::CAMERA:
		{
			if (!entity.hasComponent<CameraComponent>())
				return false;

			auto& camera = entity.getComponent<CameraComponent>();

			if (ImGui::BeginTable("##camera_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 90.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("World Camera");
				ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##world_cam", &camera.isWorldCamera);
				ImGui::SetItemTooltip("When checked, this camera does not become the active view when it spawns.\nUse for cameras that are switched to later (cutscenes, sky camera, security monitors).");

				float fl3_off[3]; camera.offset.getAs3Values(fl3_off);
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Position");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				if (ImGui::InputFloat3("##cam_off", fl3_off, "%.2f"))
					camera.offset = irr::core::vector3df(fl3_off[0], fl3_off[1], fl3_off[2]);
				ImGui::SetItemTooltip("Camera position offset from the entity's origin.");

				float fl3_tar[3]; camera.target.getAs3Values(fl3_tar);
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Rotation");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				if (ImGui::InputFloat3("##cam_tar", fl3_tar, "%.2f"))
					camera.target = irr::core::vector3df(fl3_tar[0], fl3_tar[1], fl3_tar[2]);
				ImGui::SetItemTooltip("Look-at target point relative to the entity - a position the camera aims at,\nnot Euler angles (default 0,0,100 looks straight ahead).");

				ImGui::EndTable();
			}

			break;
		}
	case ENTITY_COMPONENT::CHARACTERCONTROLLER:
		{
			if (!entity.hasComponent<CCTComponent>())
				return false;

			auto& cct = entity.getComponent<CCTComponent>();

			if (ImGui::BeginTable("##cct_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 60.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Active");
				ImGui::TableSetColumnIndex(1);
				if (ImGui::Checkbox("##cct_active", &cct.active))
					WorldManager::Get()->renderSystem()->forceTransformUpdate();
				ImGui::SetItemTooltip("Enable the physics character-controller capsule that moves this entity\nand collides it with the world (used by the player and walking NPCs).");
				ImGui::EndTable();
			}

			break;
		}
	case ENTITY_COMPONENT::DAMAGERECEIVER:
		{
			if (!entity.hasComponent<DamageReceiverComponent>())
				return false;

			auto& dam = entity.getComponent<DamageReceiverComponent>();

			if (ImGui::BeginTable("##dam_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 60.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Health");
				ImGui::TableSetColumnIndex(1); ImGui::InputInt("##health", &dam.threshold);
				ImGui::SetItemTooltip("Total damage this entity can take before it dies.\nAlso used as its starting health (default 100).");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Min Dmg");
				ImGui::TableSetColumnIndex(1);
				if (ImGui::InputInt("##mindamage", &dam.minimumDamageRequired) &&
					dam.minimumDamageRequired < 0)
					dam.minimumDamageRequired = 0;
				ImGui::SetItemTooltip("Hits weaker than this do nothing at all - no damage, no death,\n"
				                      "no hitmarker (the impact FX still plays so the shot reads).\n"
				                      "Compared against a single hit's damage, so a weapon whose\n"
				                      "per-shot damage is below this can never destroy this entity.\n"
				                      "0 (default) lets everything through.");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Gib Dmg");
				ImGui::TableSetColumnIndex(1);
				if (ImGui::InputInt("##gibdamage", &dam.minimumGibDamage) &&
					dam.minimumGibDamage < 0)
					dam.minimumGibDamage = 0;
				ImGui::SetItemTooltip("Damage ONE hit must deal to gib this entity (flesh only).\n"
				                      "A shotgun blast counts as one hit; separate rounds never add up,\n"
				                      "so a low-damage weapon cannot gib no matter how long it fires.\n"
				                      "0 (default) uses Health x gore_gib_ratio (0.8), or\n"
				                      "x gore_gib_explosive_ratio (0.5) for a blast.");

				{
					static const char* impact_surface_names[IMPACT_SURFACE_COUNT] = {
						"Auto", "Flesh", "Wood", "Metal", "Stone", "Glass", "Dirt", "None"
					};

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Impact FX");
					ImGui::TableSetColumnIndex(1);
					ImGui::Combo("##impactsurface", &dam.impactSurface, impact_surface_names, IM_ARRAYSIZE(impact_surface_names));
					ImGui::SetItemTooltip("Particle + decal thrown by a hit that does NOT fracture the prop.\n"
					                      "Auto: the entity's behavior decides first (a creature behavior\n"
					                      "bleeds); otherwise it is classified from its first texture name\n"
					                      "(crate_wood -> Wood, ...). Set explicitly only when Auto guesses\n"
					                      "wrong. None = silent.");
				}

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Self impact");
				ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##impactself", &dam.impactSelfDamage);
				ImGui::SetItemTooltip("Physics impacts where THIS entity is the one moving also hurt it,\n"
				                      "so a crate dropped or thrown onto the floor can break itself.\n"
				                      "Off (default): it is only hurt when another moving body hits it.\n"
				                      "Tuning: content/physics/surfaces.xml (damage*), phys_dmg_* commands.");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Fracture");
				ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##fracture", &dam.fractureOnDeath);
				ImGui::SetItemTooltip("Break into shards on death instead of playing the gore effects.\n"
				                      "Static meshes only - a skinned mesh falls back to gibs.\n"
				                      "Shards are visual only: they cannot be shot and do not block the player.");

				if (dam.fractureOnDeath)
				{
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Shards");
					ImGui::TableSetColumnIndex(1); ImGui::SliderInt("##fracturecells", &dam.fractureCells, 2, 128);
					ImGui::SetItemTooltip("Target number of pieces. Clamped to 2-32 at fracture time.");

					const char* fracture_profiles[FRACTURE_PROFILE_COUNT];

					for (int fp = 0; fp < FRACTURE_PROFILE_COUNT; ++fp)
						fracture_profiles[fp] = fractureProfileName(fp);

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Material");
					ImGui::TableSetColumnIndex(1);
					ImGui::Combo("##fractureprofile", &dam.fractureProfile, fracture_profiles, IM_ARRAYSIZE(fracture_profiles));
					ImGui::SetItemTooltip("How the shards bounce and tumble once they are in the air.");

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Hollow");
					ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##fracturehollow", &dam.fractureHollow);
					ImGui::SetItemTooltip("Tick for props modelled as a thin shell with no wall thickness\n"
					                      "(barrels, pipes, most hollow props).\n"
					                      "Shell fragments are not capped and render double-sided.\n"
					                      "Leave off for anything modelled solid - those get the interior material.");
				}
				ImGui::EndTable();
			}

			break;
		}
	case ENTITY_COMPONENT::DATA:
		{
			if (!entity.hasComponent<DataComponent>())
				return false;

			auto& data = entity.getComponent<DataComponent>();

			char buffer[256];
			memset(buffer, 0, sizeof buffer);

			for (auto i = 0U; i < data.data.size(); i++)
			{
				for (auto n = 0U; n < data.data.at(i).length(); n++)
					buffer[n] = data.data.at(i).at(n);

				ImGui::PushID(std::to_string(i).c_str());
				if (ImGui::Button(" - "))
					data.data.erase(data.data.begin() + i);
				ImGui::PopID();

				ImGui::SameLine();

				if (ImGui::InputText(std::string("Slot " + std::to_string(i)).c_str(), buffer, sizeof buffer,
				                     ImGuiInputTextFlags_EnterReturnsTrue))
					data.data.at(i) = buffer;

				memset(buffer, 0, sizeof buffer);
			}

			if (ImGui::Button("Add Slot"))
				data.data.emplace_back(std::string());
			ImGui::SetItemTooltip("Add a free-form text slot. Slots hold arbitrary strings that\nscripts and game code can read from this entity.");

			break;
		}
	case ENTITY_COMPONENT::DEBUGMESH:
		{
			if (!entity.hasComponent<DebugMeshComponent>())
				return false;

			auto& debugmesh = entity.getComponent<DebugMeshComponent>();

			char buf[256];
			memset(buf, 0, 256);
			for (auto i = 0U; i < debugmesh.mesh.size() && i < 256; i++) buf[i] = debugmesh.mesh[i];
			if (ImGui::InputText("Mesh##debugmesh", buf, 256, ImGuiInputTextFlags_EnterReturnsTrue))
			{
				debugmesh.mesh = buf;
				WorldManager::Get()->renderSystem()->setDebugMeshComponentData(entity);
			}

			auto tstr = debugmesh.texture;

			memset(buf, 0, 256);
			for (auto c = 0U; c < tstr.size(); c++) buf[c] = tstr[c];

			if (ImGui::InputText("##debugmesh_tex", buf, 256, ImGuiInputTextFlags_EnterReturnsTrue))
			{
				tstr = buf;
				debugmesh.node->setMaterialTexture(0, RenderManager::Get()->driver()->getTexture(tstr.c_str()));
			}
			ImGui::SameLine();
			if (ImGui::Button("...##debugmesh_browse"))
				show_window_texture_browser("debugmesh_texture");

			if (g_textureBrowserRequestID == "debugmesh_texture" && g_currentSelectedTexture != "null")
			{
				debugmesh.texture = g_currentSelectedTexture;
				debugmesh.node->setMaterialTexture(
					0, RenderManager::Get()->driver()->getTexture(debugmesh.texture.c_str()));
				g_currentSelectedTexture = "null";
				g_textureBrowserRequestID.clear();
			}

			break;
		}
	case ENTITY_COMPONENT::DEBUGSPRITE:
		{
			if (!entity.hasComponent<DebugSpriteComponent>())
				return false;

			auto& debugsprite = entity.getComponent<DebugSpriteComponent>();

			auto tstr = debugsprite.sprite;
			char buf[256];

			memset(buf, '\0', 256);
			for (auto c = 0U; c < tstr.size(); c++) buf[c] = tstr[c];

			if (ImGui::InputText("##debugsprite_tex", buf, 256, ImGuiInputTextFlags_EnterReturnsTrue))
			{
				tstr = buf;
				debugsprite.node->setMaterialTexture(0, RenderManager::Get()->driver()->getTexture(tstr.c_str()));
			}
			ImGui::SameLine();
			if (ImGui::Button("...##debugsprite_browse"))
				show_window_texture_browser("debugsprite_texture");

			if (g_textureBrowserRequestID == "debugsprite_texture" && g_currentSelectedTexture != "null")
			{
				debugsprite.sprite = g_currentSelectedTexture;
				debugsprite.node->setMaterialTexture(
					0, RenderManager::Get()->driver()->getTexture(debugsprite.sprite.c_str()));
				g_currentSelectedTexture = "null";
				g_textureBrowserRequestID.clear();
			}

			break;
		}
	case ENTITY_COMPONENT::DESCRIPTOR:
		{
			if (!entity.hasComponent<DescriptorComponent>())
				return false;

			auto& descriptor = entity.getComponent<DescriptorComponent>();

			char buf[256];
			memset(buf, 0, 256);
			for (auto i = 0U; i < descriptor.name.size() && i < 256; i++) buf[i] = descriptor.name[i];

			std::string str_type;
			switch (descriptor.type)
			{
			case ET_NULL:    str_type = "NULL";    break;
			case ET_STATIC:  str_type = "STATIC";  break;
			case ET_DYNAMIC: str_type = "DYNAMIC"; break;
			case ET_PLAYER:  str_type = "PLAYER";  break;
			case ET_MARKER:  str_type = "MARKER";  break;
			case ET_DEBUG:   str_type = "DEBUG";   break;
			default:         str_type = "NULL";    break;
			}

			if (ImGui::BeginTable("##desc_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 60.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("ID");
				ImGui::TableSetColumnIndex(1); ImGui::Text("%d", descriptor.id);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Name");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				ImGui::PushID("DescriptorNameInput");
				if (ImGui::InputText("##desc_name", buf, 256, ImGuiInputTextFlags_EnterReturnsTrue)
					&& descriptor.name != buf)
				{
					const std::string oldName = descriptor.name;
					descriptor.name = buf;
					// Constraint ends, receivers and trigger zones refer by name.
					offerRenameReferences(oldName, descriptor.name);
				}
				ImGui::PopID();

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Type");
				ImGui::TableSetColumnIndex(1);
				// PLAYER, MARKER and DEBUG are assigned by the systems that own
				// them, and the combo cannot represent them. Show the real value
				// and lock the control rather than let a stray click demote a
				// player start or a marker to NULL.
				const bool typeLocked = (descriptor.type > ET_DYNAMIC);
				int ect = typeLocked ? 0 : static_cast<int>(descriptor.type);
				ImGui::PushID("DescriptorType");
				ImGui::SetNextItemWidth(-1);
				ImGui::BeginDisabled(typeLocked);
				if (ImGui::Combo("##desc_type", &ect, "NULL\0STATIC\0DYNAMIC\0") && !typeLocked)
				{
					ect = ect < 0 ? 0 : (ect > 2 ? 2 : ect);
					descriptor.type = static_cast<ENTITY_TYPE>(ect);
				}
				ImGui::EndDisabled();
				ImGui::SetItemTooltip(
					"STATIC marks immovable scenery. Static entities are baked into the\n"
					"lightmap, act as bake occluders, and carry decals as part of the\n"
					"static world (a blood pool wraps across them and the brush chunks\n"
					"beside them instead of being cut off at the seam).\n\n"
					"WARNING: GameplaySystem skips STATIC entities entirely. Interaction,\n"
					"item pickup, dialog, damage, death actions, AutoKill, Logic, Marker\n"
					"and TriggerZone all stop working - silently, with no error. Scripts,\n"
					"tweens, physics, animation and weapon hit detection are unaffected.\n"
					"If the entity needs any of those, leave it DYNAMIC and tick\n"
					"\"Receives Lightmap\" on its Mesh component instead.\n\n"
					"DYNAMIC can move at runtime and runs the full gameplay loop.");
				ImGui::PopID();

				if (typeLocked)
				{
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(1);
					ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f), "actually %s", str_type.c_str());
				}

				ImGui::EndTable();
			}

			break;
		}
	case ENTITY_COMPONENT::INTERACTION:
		{
			if (!entity.hasComponent<InteractionComponent>())
				return false;

			auto& interaction = entity.getComponent<InteractionComponent>();

			char prompt[64] = {};
			for (size_t i = 0; i < interaction.prompt.size() && i < sizeof(prompt) - 1; ++i)
				prompt[i] = interaction.prompt[i];

			ImGui::TextUnformatted("Prompt");
			ImGui::SameLine();
			ImGui::SetNextItemWidth(-1);
			if (ImGui::InputText("##interact_prompt", prompt, sizeof(prompt)))
				interaction.prompt = prompt;
			ImGui::SetItemTooltip("What the crosshair offers to do at this entity.\nEmpty shows \"Interact\". A script may overwrite it\nas the entity's state changes (a door says Open,\nClose or Locked).");
			break;
		}
	case ENTITY_COMPONENT::ITEM:
		{
			if (!entity.hasComponent<ItemComponent>())
				return false;

			ImGui::Text("Component contains no adjustable properties");
			break;
		}
	case ENTITY_COMPONENT::LIGHT:
		{
			if (!entity.hasComponent<LightComponent>())
				return false;

			auto& light = entity.getComponent<LightComponent>();

			{
				std::string str_type;
				switch (light.type)
				{
				case LT_POINT: str_type = "POINT"; break;
				case LT_SPOT:  str_type = "SPOT";  break;
				case LT_AREA:  str_type = "AREA";  break;
				default:       str_type = "NULL";  break;
				}
				ImGui::Text(std::string("Type: " + str_type).c_str());
			}
			{
				std::string str_type;
				switch (light.mode)
				{
				case LM_STATIC:         str_type = "STATIC";         break;
				case LM_DYNAMIC:        str_type = "DYNAMIC";        break;
				case LM_DYNAMIC_SHADOW: str_type = "DYNAMIC_SHADOW"; break;
				default:                str_type = "NULL";           break;
				}
				ImGui::Text(std::string("Mode: " + str_type).c_str());
			}

			// Real-time shadows are opt-in (the *_shadow entities place lights
			// already in DYNAMIC_SHADOW). DYNAMIC <-> DYNAMIC_SHADOW needs no node
			// rebuild, only fresh light data. Static lights are baked instead.
			if (light.mode != LM_STATIC)
			{
				bool castsShadows = (light.mode == LM_DYNAMIC_SHADOW);
				if (ImGui::Checkbox("Cast Shadows##light_shadows", &castsShadows))
				{
					light.mode = castsShadows ? LM_DYNAMIC_SHADOW : LM_DYNAMIC;
					light.update_component_data = true;
				}
				ImGui::SetItemTooltip("Real-time shadows from this light. Up to the four shadow-casting\n"
				                      "spotlights nearest the camera get one each frame.");
				if (castsShadows && light.type != LT_SPOT)
					ImGui::TextDisabled("Only spotlights cast real-time shadows so far.");
			}

			if (ImGui::BeginTable("##light_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 80.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Radius");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				ImGui::InputFloat("##light_radius", &light.radius, 0.1f, 0.0f, "%.2f");
				ImGui::SetItemTooltip("Reach of the light in world units - illumination falls off to zero at this distance.");

				if (light.type == LT_SPOT)
				{
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Inner Cone");
					ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
					ImGui::InputFloat("##light_inner", &light.innerCone, 0.1f, 0.0f, "%.2f");
					ImGui::SetItemTooltip("Cone angle (degrees) that receives full brightness.");

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Outer Cone");
					ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
					ImGui::InputFloat("##light_outer", &light.outerCone, 0.1f, 0.0f, "%.2f");
					ImGui::SetItemTooltip("Cone angle (degrees) at which the light has faded to nothing.\nWiden the gap to Inner Cone for a softer spotlight edge.");

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Attenuation");
					ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
					ImGui::InputFloat("##light_atten", &light.falloff, 0.1f, 0.0f, "%.2f");
					ImGui::SetItemTooltip("Falloff exponent between the inner and outer cone - higher values give a sharper edge.");
				}

				if (light.mode == LM_STATIC)
				{
					const bool sun = light.type == LT_AREA;
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted(sun ? "Disc Angle" : "Lamp Size");
					ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
					if (sun)
						ImGui::DragFloat("##light_source", &light.sourceAngle, 0.05f, 0.0f, 45.0f, "%.2f deg");
					else
						ImGui::DragFloat("##light_source", &light.sourceRadius, 0.01f, 0.0f, 5.0f, "%.2f m");
					ImGui::SetItemTooltip("Softness of this light's baked shadows. A bigger lamp gives\n"
					                      "shadows that start sharp at the object and blur with distance.\n"
					                      "0 = perfectly sharp everywhere. Takes effect on the next bake.");
				}

				ImGui::EndTable();
			}

			ImColor color(light.color_diffuse.r, light.color_diffuse.g, light.color_diffuse.b, light.color_diffuse.a);
			ImColorPicker("##light_color", &color);
			light.color_diffuse.r = color.Value.x;
			light.color_diffuse.g = color.Value.y;
			light.color_diffuse.b = color.Value.z;
			light.color_diffuse.a = color.Value.w;

			ImGui::PushID("LIGHT_INTENSITY");
			ImGui::SliderFloat("Intensity", &light.intensity, 0.0f, 8.0f, "%.2f");
			ImGui::PopID();

			{
				bool coronaChanged = ImGui::Checkbox("Corona", &light.showCorona);
				ImGui::SetItemTooltip("Draw a camera-facing glow sprite at the light's position\n(visible bulb glow / distant light flare).");
				if (light.showCorona) {
					ImGui::PushID("CORONA_PROPS");
					if (ImGui::BeginTable("##corona_tbl", 2, ImGuiTableFlags_SizingFixedFit)) {
						ImGui::TableSetupColumn("##cl", ImGuiTableColumnFlags_WidthFixed, 80.0f);
						ImGui::TableSetupColumn("##cv", ImGuiTableColumnFlags_WidthStretch);

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Size");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						ImGui::DragFloat("##corona_size", &light.coronaSize, 0.05f, 0.1f, 20.0f, "%.2f");
						ImGui::SetItemTooltip("World-space size of the glow sprite.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Full Range");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						ImGui::DragFloat("##corona_near", &light.coronaFadeNear, 0.25f, 0.0f, 200.0f, "%.1f");
						ImGui::SetItemTooltip("Camera distance up to which the corona shows at full brightness.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Fade Range");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						ImGui::DragFloat("##corona_far", &light.coronaFadeFar, 0.5f, 0.0f, 500.0f, "%.1f");
						ImGui::SetItemTooltip("Camera distance at which the corona has fully faded out\n(fades linearly between Full Range and this).");

						ImGui::EndTable();
					}
					ImGui::PopID();
				}
				if (coronaChanged)
					WorldManager::Get()->renderSystem()->setLightComponentData(entity);
			}

			light.update_component_data = true;
			WorldManager::Get()->renderSystem()->forceTransformUpdate();

			break;
		}
	case ENTITY_COMPONENT::LOGIC:
		{
			if (!entity.hasComponent<LogicComponent>())
				return false;

			auto& logic = entity.getComponent<LogicComponent>();

			char buf[512];
			memset(buf, 0, 512);
			for (auto i = 0U; i < logic.receiver.size() && i < 511; i++) buf[i] = logic.receiver[i];

			if (ImGui::BeginTable("##logic_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 90.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Event Receiver");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				if (ImGui::InputText("##logic_recv", buf, 512, ImGuiInputTextFlags_EnterReturnsTrue))
					logic.receiver = buf;
				ImGui::SetItemTooltip("Comma-separated names of entities to activate when this entity fires\n(doors opening, lights toggling, sounds playing...).");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				s_drawLinkPickButton(entity.getComponent<DescriptorComponent>().id,
					LinkPickField::LOGIC_RECEIVER,
					"Pick an entity to add as receiver (Shift+Click in viewport or click in hierarchy)");
				ImGui::TableSetColumnIndex(1);
				s_drawNameListChips(logic.receiver, "##logic_recv_chips");

				ImGui::EndTable();
			}

			break;
		}
	case ENTITY_COMPONENT::MARKER:
		{
			if (!entity.hasComponent<MarkerComponent>())
				return false;

			auto& marker = entity.getComponent<MarkerComponent>();

			// Editable marker type. String order must match the MARKER_TYPE enum.
			const char* marker_types =
				"MT_NULL\0"
				"MT_PLAYER_START\0"
				"MT_FREECAMERA\0"
				"MT_WAYPOINT\0"
				"MT_SKY_CAMERA\0"
				"MT_REFLECTION_PROBE\0\0";
			int type_idx = static_cast<int>(marker.type);
			if (ImGui::Combo("Type", &type_idx, marker_types, 6))
				marker.type = static_cast<MARKER_TYPE>(type_idx);
			ImGui::SetItemTooltip("PLAYER_START - where the player spawns\nFREECAMERA - free-fly camera start point\nWAYPOINT - NPC patrol route node (link waypoints by name)\nSKY_CAMERA - anchor of the 3D skybox miniature\nREFLECTION_PROBE - captures the room's reflections when lightmaps are baked");

			if (marker.type == MARKER_TYPE::MT_PLAYER_START)
			{
				// Normally loaded when play starts; needed here to name the items.
				// Returns immediately once loaded.
				ItemDatabase::Load();

				ImGui::SeparatorText("Starting Items");

				if (!marker.startItems.empty()
					&& ImGui::BeginTable("##start_items", 3, ImGuiTableFlags_SizingFixedFit))
				{
					ImGui::TableSetupColumn("##item",   ImGuiTableColumnFlags_WidthStretch);
					ImGui::TableSetupColumn("##count",  ImGuiTableColumnFlags_WidthFixed, 90.0f);
					ImGui::TableSetupColumn("##remove", ImGuiTableColumnFlags_WidthFixed);

					int removeIndex = -1;

					for (int i = 0; i < static_cast<int>(marker.startItems.size()); ++i)
					{
						auto&          item = marker.startItems[i];
						const ItemDef& def  = ItemDatabase::Get(item.id);

						ImGui::PushID(i);
						ImGui::TableNextRow();

						ImGui::TableSetColumnIndex(0);
						ImGui::AlignTextToFramePadding();
						if (def.valid())
						{
							ImGui::TextUnformatted(def.name.c_str());
							ImGui::SetItemTooltip("%s (%s)", item.id.c_str(), def.category.c_str());
						}
						else
						{
							ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s (missing)", item.id.c_str());
							ImGui::SetItemTooltip("There is no content/item/%s.item, so the player will not get this.", item.id.c_str());
						}

						ImGui::TableSetColumnIndex(1);
						ImGui::SetNextItemWidth(-1);
						if (ImGui::InputInt("##count", &item.count))
						{
							if (item.count < 1)   item.count = 1;
							if (item.count > 999) item.count = 999;
						}

						ImGui::TableSetColumnIndex(2);
						if (ImGui::Button("X"))
							removeIndex = i;
						ImGui::SetItemTooltip("Remove");

						ImGui::PopID();
					}

					ImGui::EndTable();

					if (removeIndex >= 0)
						marker.startItems.erase(marker.startItems.begin() + removeIndex);
				}

				ImGui::SetNextItemWidth(-1);
				if (ImGui::BeginCombo("##add_start_item", "Add item..."))
				{
					for (auto& category : ItemDatabase::Categories())
					{
						bool headerDrawn = false;

						for (auto& def : ItemDatabase::All())
						{
							if (def.category != category)
								continue;

							if (!headerDrawn)
							{
								ImGui::SeparatorText(category.c_str());
								headerDrawn = true;
							}

							ImGui::PushID(def.id.c_str());
							if (ImGui::Selectable(def.name.c_str()))
							{
								// Picking one already listed adds another of it.
								bool listed = false;
								for (auto& item : marker.startItems)
								{
									if (item.id != def.id)
										continue;

									if (item.count < 999)
										++item.count;
									listed = true;
									break;
								}

								if (!listed)
								{
									MarkerStartItem item;
									item.id = def.id;
									marker.startItems.emplace_back(item);
								}
							}
							ImGui::SetItemTooltip("%s", def.id.c_str());
							ImGui::PopID();
						}
					}

					ImGui::EndCombo();
				}
				ImGui::SetItemTooltip("Items the player already has in the inventory when starting at this marker.");

				ImGui::Checkbox("Also give on level transition", &marker.startItemsOnTransition);
				ImGui::SetItemTooltip(
					"Off: only a player starting fresh here gets the items.\n"
					"On: a player arriving here from another level gets them too,\n"
					"every time they arrive, on top of what they carry.\n\n"
					"Loading a saved game never gives them again.");
			}

			if (marker.type == MARKER_TYPE::MT_REFLECTION_PROBE)
			{
				ImGui::TextWrapped(
					"Place one near the middle of each room, at about head height and "
					"clear of walls and props, then bake. The bake pictures the room "
					"and measures its size; glossy and metal surfaces inside reflect it. "
					"Up to 16 per map.");
			}

			if (marker.type == MARKER_TYPE::MT_SKY_CAMERA)
			{
				ImGui::DragFloat("Sky Scale", &marker.skyScale, 0.5f, 1.0f, 1000.0f);
				ImGui::TextWrapped(
					"3D skybox parallax scale. The sky camera moves 1/scale as far "
					"as the player, so the tagged miniature reads as 'scale' times "
					"larger and farther. 16 is typical.");
			}

			break;
		}
	case ENTITY_COMPONENT::SKYBOX:
		{
			if (!entity.hasComponent<SkyboxComponent>())
				return false;

			ImGui::TextWrapped(
				"This entity's mesh is rendered into the 3D skybox miniature "
				"(distant, parallaxing background). Place an MT_SKY_CAMERA marker "
				"to set the anchor and parallax scale.");

			break;
		}
	case ENTITY_COMPONENT::MESH:
		{
			if (!entity.hasComponent<MeshComponent>())
				return false;

			auto& mesh = entity.getComponent<MeshComponent>();
			{
				char buf[256];
				memset(buf, 0, 256);
				for (auto i = 0U; i < mesh.mesh.size() && i < 256; i++) buf[i] = mesh.mesh[i];
				ImGui::PushID("mesh_file");
				if (ImGui::InputText("Mesh", buf, 256, ImGuiInputTextFlags_EnterReturnsTrue))
				{
					mesh.mesh = buf;
					WorldManager::Get()->renderSystem()->setMeshComponentData(entity);
					s_loadAnimList(mesh);
				}
				ImGui::SameLine();
				if (ImGui::Button("...##mesh_browse"))
				{
					std::string chosen = Utility::RemoveAbsDir(Utility::OpenFileDialog(dialog_filter_mesh, "content\\mesh"));
					if (!chosen.empty())
					{
						mesh.mesh = chosen;
						WorldManager::Get()->renderSystem()->setMeshComponentData(entity);
						s_loadAnimList(mesh);
					}
				}
				ImGui::PopID();
			}

			if (ImGui::Checkbox("Animated", &mesh.isAnimated))
			{
				WorldManager::Get()->renderSystem()->setMeshComponentData(entity);
				s_loadAnimList(mesh);
			}
			ImGui::SetItemTooltip("Load the mesh as an animated model and read its clips\nfrom the matching .anim file next to the mesh.");
			ImGui::Checkbox("Cast Shadows   ", &mesh.castShadows);
			ImGui::Checkbox("Receive Shadows", &mesh.receiveShadows);

			// Lightmap opt-in. ET_STATIC is baked unconditionally and ignores the
			// flag, so the box is shown ticked and disabled there rather than
			// offering a control that does nothing.
			{
				const bool isStatic = entity.hasComponent<DescriptorComponent>()
					&& entity.getComponent<DescriptorComponent>().type == ET_STATIC;

				bool rlm = isStatic ? true : mesh.receivesLightmap;
				ImGui::BeginDisabled(isStatic);
				if (ImGui::Checkbox("Receives Lightmap", &rlm) && !isStatic)
					mesh.receivesLightmap = rlm;
				ImGui::EndDisabled();
				ImGui::SetItemTooltip(isStatic
					? "Always on for STATIC entities - they are baked unconditionally."
					: "Include this DYNAMIC entity in the lightmap bake.\n"
					  "Tick Cast Shadows too, or it receives light on every face\n"
					  "and throws no shadow of its own.\n"
					  "Takes effect on the next bake.");

				if (!isStatic && mesh.receivesLightmap)
				{
					ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f),
						"Baked light is frozen in place");
					ImGui::SetItemTooltip(
						"The bake assumes this entity never moves. Its UV2 and lightmap\n"
						"travel with the node, so if it DOES move at runtime the baked\n"
						"shadows move with it - wrong-looking, but harmless: nothing\n"
						"crashes and dynamic lighting still works.\n\n"
						"Skinned and rigid-animated meshes are skipped by the baker\n"
						"regardless, so this flag does nothing on a character or on an\n"
						"animated glTF - no lightmap appears and the skeleton is safe.\n\n"
						"Each baked entity also gets its own rebuilt copy of the mesh\n"
						"plus its own atlas, so N copies of one model cost N times the\n"
						"vertices instead of sharing the cached mesh.");
				}
			}
			ImGui::Checkbox("Use Point Filtering", &mesh.texturePointFilter);
			ImGui::SetItemTooltip("Nearest-neighbour texture sampling - crisp pixelated texels\ninstead of smooth blurring. Good for low-res/retro textures.");
			if (ImGui::Checkbox("Recalculate Normals", &mesh.recalculateNormals))
				RenderSystem::applyRecalculateNormals(mesh, mesh.recalculateNormals, true);
			ImGui::SetItemTooltip("Rebuild vertex normals from the faces, smoothed across shared vertices.\n"
				"Applied immediately; unticking restores the mesh's authored normals.\n"
				"Use when an imported mesh shades wrong (black faces, inverted lighting).\n"
				"Edits the mesh itself, so this applies to - and reticks the box on -\n"
				"every entity sharing this mesh file. Does not survive skinning\n"
				"on animated characters.");
			ImGui::Checkbox("Cook Navigation", &mesh.navCookable);
			ImGui::SetItemTooltip("Include this mesh's triangles when building the NPC navigation mesh\n(walkable floors, blocking walls).");
			if (ImGui::Checkbox("Transparent", &mesh.transparent))
				WorldManager::Get()->renderSystem()->setMeshComponentData(entity);
			ImGui::SetItemTooltip("Draw with alpha blending in the transparent pass.\nRequired for the Opacity slider and for textures with soft alpha.");
			if (ImGui::Checkbox("Disable Z Write", &mesh.disableZDraw))
				WorldManager::Get()->renderSystem()->setMeshComponentData(entity);
			ImGui::SetItemTooltip("Don't write this mesh to the depth buffer, so it can't hide things drawn after it.\nUse for glow layers and overlapping transparent effects that sort badly.");

			// Opacity -> uAlpha (via DiffuseColor alpha). Only visible on transparent
			// material types; lets mappers fade cloud layers without re-exporting textures.
			if (ImGui::DragFloat("Opacity", &mesh.opacity, 0.01f, 0.0f, 1.0f, "%.2f"))
			{
				if (mesh.node)
				{
					const irr::u32 a = static_cast<irr::u32>(
						irr::core::clamp(mesh.opacity, 0.0f, 1.0f) * 255.0f);
					for (auto i = 0U; i < mesh.node->getMaterialCount(); i++)
						mesh.node->getMaterial(i).DiffuseColor.setAlpha(a);
				}
			}
			if (!mesh.transparent)
				ImGui::TextDisabled("(Opacity needs a transparent material)");

			// UV animation (MaterialTypeParams[4..7]) — drives uTexScroll/uTexWarp*
			// in phong_perpixel.frag. Used for scrolling cloud layers, water, etc.
			{
				// Tiling lives in params[0..1]; 0 means "untiled" in the shader, so
				// show it as 1.0 rather than a confusing 0.00 on untouched meshes.
				float uvTiling[2] = {
					mesh.materialTypeParams[0] != 0.0f ? mesh.materialTypeParams[0] : 1.0f,
					mesh.materialTypeParams[1] != 0.0f ? mesh.materialTypeParams[1] : 1.0f };
				bool tilingChanged = ImGui::DragFloat2("UV Tiling", uvTiling, 0.1f, -64.0f, 64.0f, "%.2f");
				ImGui::SetItemTooltip("How many times the texture repeats across the surface (1 = unchanged mapping).\nNegative values mirror the texture.");
				if (tilingChanged)
				{
					mesh.materialTypeParams[0] = uvTiling[0];
					mesh.materialTypeParams[1] = uvTiling[1];
					if (mesh.node)
						for (auto i = 0U; i < mesh.node->getMaterialCount(); i++)
						{
							mesh.node->getMaterial(i).MaterialTypeParams[0] = uvTiling[0];
							mesh.node->getMaterial(i).MaterialTypeParams[1] = uvTiling[1];
						}
				}

				float uvScroll[2] = { mesh.materialTypeParams[4], mesh.materialTypeParams[5] };
				bool scrollChanged = ImGui::DragFloat2("UV Scroll", uvScroll, 0.01f, -5.0f, 5.0f, "%.3f");
				ImGui::SetItemTooltip("Constant texture scroll speed in UVs per second - scrolling clouds,\nwaterfalls, conveyors. Needs a shader that supports scrolling\n(phong variants do; additive_color does not).");
				if (scrollChanged)
				{
					mesh.materialTypeParams[4] = uvScroll[0];
					mesh.materialTypeParams[5] = uvScroll[1];
					if (mesh.node)
						for (auto i = 0U; i < mesh.node->getMaterialCount(); i++)
						{
							mesh.node->getMaterial(i).MaterialTypeParams[4] = uvScroll[0];
							mesh.node->getMaterial(i).MaterialTypeParams[5] = uvScroll[1];
						}
				}

				if (ImGui::DragFloat("UV Warp Amp", &mesh.materialTypeParams[6], 0.005f, 0.0f, 0.5f, "%.3f"))
					if (mesh.node)
						for (auto i = 0U; i < mesh.node->getMaterialCount(); i++)
							mesh.node->getMaterial(i).MaterialTypeParams[6] = mesh.materialTypeParams[6];
				ImGui::SetItemTooltip("Strength of the sine-wave UV wobble (heat haze, underwater shimmer). 0 = off.");

				if (ImGui::DragFloat("UV Warp Speed", &mesh.materialTypeParams[7], 0.1f, 0.0f, 20.0f, "%.1f"))
					if (mesh.node)
						for (auto i = 0U; i < mesh.node->getMaterialCount(); i++)
							mesh.node->getMaterial(i).MaterialTypeParams[7] = mesh.materialTypeParams[7];
				ImGui::SetItemTooltip("How fast the UV wobble oscillates.");
			}

			ImGui::Text("Texture(s):");

			char buf[256];
			auto iter = 0U;
			for (auto& tstr : mesh.textures)
			{
				memset(buf, '\0', 256);

				ImGui::PushID(("texture_remove" + std::to_string(iter)).c_str());
				if (ImGui::Button(" - "))
				{
					if (iter > 0)
						mesh.textures.erase(mesh.textures.begin() + iter);
				}
				ImGui::PopID();

				ImGui::SameLine();

				for (auto c = 0U; c < tstr.size(); c++) buf[c] = tstr[c];
				ImGui::PushID(("mesh_tex_input_" + std::to_string(iter)).c_str());
				if (ImGui::InputText("##path", buf, 256, ImGuiInputTextFlags_EnterReturnsTrue))
				{
					tstr = buf;
					if (mesh.node)
						mesh.node->setMaterialTexture(iter, RenderManager::Get()->driver()->getTexture(tstr.c_str()));
				}
				ImGui::PopID();

				ImGui::SameLine();

				ImGui::PushID(("texture_browse_" + std::to_string(iter)).c_str());
				const std::string meshTexRequestId = "mesh_tex_" + std::to_string(iter);
				if (ImGui::Button("..."))
					show_window_texture_browser(meshTexRequestId);
				if (g_textureBrowserRequestID == meshTexRequestId && g_currentSelectedTexture != "null")
				{
					tstr = g_currentSelectedTexture;
					if (mesh.node)
						mesh.node->setMaterialTexture(iter, RenderManager::Get()->driver()->getTexture(tstr.c_str()));
					g_currentSelectedTexture = "null";
					g_textureBrowserRequestID.clear();
				}
				ImGui::PopID();

				iter++;
			}

			if (ImGui::Button("Add##mesh_texture"))
			{
				if (mesh.textures.size() < _IRR_MATERIAL_MAX_TEXTURES_)
					mesh.textures.emplace_back(std::string());
			}

			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Text("PBR Maps");

			{
				auto pbrRow = [&](const char* label, const char* id, std::string& path, int slot)
				{
					char pbr_buf[256] = {};
					auto n = path.size() < 255 ? path.size() : 255u;
					memcpy(pbr_buf, path.c_str(), n);

					ImGui::Text("%-9s", label);
					ImGui::SameLine();
					ImGui::PushID(id);
					ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 36);
					if (ImGui::InputText("##path", pbr_buf, 256, ImGuiInputTextFlags_EnterReturnsTrue))
					{
						path = pbr_buf;
						if (mesh.node && !path.empty())
							mesh.node->setMaterialTexture(slot, RenderManager::Get()->driver()->getTexture(path.c_str()));
					}
					ImGui::SameLine();
					const std::string pbrRequestId = id; // id is already a unique per-row tag, e.g. "pbr_n"
					if (ImGui::Button("..."))
						show_window_texture_browser(pbrRequestId);
					if (g_textureBrowserRequestID == pbrRequestId && g_currentSelectedTexture != "null")
					{
						path = g_currentSelectedTexture;
						if (mesh.node)
							mesh.node->setMaterialTexture(slot, RenderManager::Get()->driver()->getTexture(path.c_str()));
						g_currentSelectedTexture = "null";
						g_textureBrowserRequestID.clear();
					}
					ImGui::PopID();
				};

				pbrRow("Normal",    "pbr_n", mesh.texNormal,    SLOT_NORMAL);
				pbrRow("Roughness", "pbr_r", mesh.texRoughness, SLOT_ROUGHNESS);
				pbrRow("Metallic",  "pbr_m", mesh.texMetallic,  SLOT_METALLIC);
				pbrRow("Emission",  "pbr_e", mesh.texEmission,  SLOT_EMISSION);
			}

			ImGui::Separator();

			{
				const auto& allShaders = ShaderMaterialManager::getAll();
				std::vector<const char*> shaderNames;
				shaderNames.reserve(allShaders.size());
				for (const auto& s : allShaders)
					shaderNames.push_back(s.name.c_str());

				int currentIdx = 0;
				for (int si = 0; si < (int)shaderNames.size(); ++si)
					if (mesh.shaderName == shaderNames[si]) { currentIdx = si; break; }

				ImGui::SetNextItemWidth(-1);
				if (ImGui::Combo("##meshShader", &currentIdx, shaderNames.data(), (int)shaderNames.size()))
				{
					mesh.shaderName = shaderNames[currentIdx];
					auto mat = ShaderMaterialManager::get(mesh.shaderName);
					for (irr::u32 mi = 0; mi < mesh.node->getMaterialCount(); ++mi)
						mesh.node->getMaterial(mi).MaterialType = mat;
				}
				ImGui::SetItemTooltip("Shader material used to draw this mesh (lit, transparent, additive...).");
			}

			// Per-buffer shader overrides — a character needs skin on one buffer
			// and hair on another while the rest stays on the default shader.
			// Same idea as the props' Buffer Overrides list, plus a name match
			// and the four shader params.
			// TreeNode, not CollapsingHeader: this list belongs to Mesh, not beside
			// it, and CollapsingHeader draws the same full-width bar regardless of
			// C++ nesting, which read as a sibling section to Transform/Render/Mesh
			// rather than a child of Mesh.
			if (ImGui::TreeNode("Buffer Shaders"))
			{
				const auto& allShaders = ShaderMaterialManager::getAll();
				std::vector<const char*> ovrShaderNames;
				ovrShaderNames.reserve(allShaders.size());
				for (const auto& sm : allShaders)
					ovrShaderNames.push_back(sm.name.c_str());

				bool dirty = false;

				for (int i = 0; i < static_cast<int>(mesh.bufferShaderOverrides.size()); i++)
				{
					auto& ovr = mesh.bufferShaderOverrides[i];
					ImGui::PushID(i);

					int shaderIdx = 0;
					for (int si = 0; si < static_cast<int>(ovrShaderNames.size()); ++si)
						if (ovr.shaderName == ovrShaderNames[si]) { shaderIdx = si; break; }

					ImGui::PushItemWidth(110);
					if (ImGui::Combo("##ovrShader", &shaderIdx, ovrShaderNames.data(), (int)ovrShaderNames.size()))
					{
						ovr.shaderName = ovrShaderNames[shaderIdx];
						dirty = true;
					}
					ImGui::PopItemWidth();
					ImGui::SameLine();

					char matchBuf[128] = {};
					strncpy_s(matchBuf, ovr.match.c_str(), sizeof(matchBuf) - 1);
					ImGui::PushItemWidth(120);
					if (ImGui::InputText("##ovrMatch", matchBuf, sizeof(matchBuf), ImGuiInputTextFlags_EnterReturnsTrue))
					{
						ovr.match = matchBuf;
						dirty = true;
					}
					ImGui::PopItemWidth();
					ImGui::SetItemTooltip("Substring of the buffer's DIFFUSE TEXTURE name.\n"
						"Leave empty to select by buffer index instead.\n"
						"A .glb names its embedded textures '<file>_embedded_<image index>'.");
					ImGui::SameLine();

					int bufIdx = static_cast<int>(ovr.bufferIndex);
					ImGui::PushItemWidth(50);
					ImGui::BeginDisabled(!ovr.match.empty());
					if (ImGui::InputInt("##ovrBuf", &bufIdx, 0))
					{
						ovr.bufferIndex = static_cast<irr::u32>(bufIdx < 0 ? 0 : bufIdx);
						dirty = true;
					}
					ImGui::EndDisabled();
					ImGui::PopItemWidth();
					ImGui::SetItemTooltip("Mesh buffer index — used only when the match field is empty.");
					ImGui::SameLine();

					if (ImGui::SmallButton("X"))
					{
						mesh.bufferShaderOverrides.erase(mesh.bufferShaderOverrides.begin() + i);
						ImGui::PopID();
						dirty = true;
						break;
					}

					// Named, per-shader controls instead of an anonymous DragFloat4 —
					// "0 = shader default" is easy to misread as "off" when the four
					// slots aren't labelled, and the skin defaults in particular are
					// not the values the header comment implies (curvature scale
					// defaults to 4.0, a deliberate 4x punch-up over the physically
					// true radius — see SkinShaderCallback::OnSetConstants).
					if (ovr.shaderName == "skin")
					{
						if (ImGui::DragFloat("Subsurface Strength##ovr0", &ovr.params[0], 0.01f, 0.0f, 2.0f, "%.2f"))
							dirty = true;
						ImGui::SetItemTooltip("0 = shader default (1.0). 0 exactly also disables SSS entirely\nand blends back to plain Lambert diffuse.");

						if (ImGui::DragFloat("Curvature Scale##ovr1", &ovr.params[1], 0.02f, 0.0f, 8.0f, "%.2f"))
							dirty = true;
						ImGui::SetItemTooltip("0 = shader default (4.0 — a deliberate 4x exaggeration over the\n"
							"true surface radius, or the SSS terminator band is only a couple\n"
							"of pixels wide at gameplay distance and reads as nothing).\n"
							"Screen-space curvature is an estimate: a mesh seam, a hard normal\n"
							"break, or a grazing view angle can spike it toward the LUT's most\n"
							"scattering (reddest) row. If a hard red line shows at a crease or\n"
							"silhouette, lower this first before touching the shader.");

						if (ImGui::DragFloat("Specular Strength##ovr2", &ovr.params[2], 0.01f, 0.0f, 2.0f, "%.2f"))
							dirty = true;
						ImGui::SetItemTooltip("0 = shader default (1.0).");

						if (ImGui::DragFloat("Transmission##ovr3", &ovr.params[3], 0.01f, 0.0f, 2.0f, "%.2f"))
							dirty = true;
						ImGui::SetItemTooltip("0 = shader default (0.35). Back-lit glow through thin, sharply\n"
							"curved parts (ears, nose, fingers) — also driven by curvature, so\n"
							"it shares the same false-positive risk at seams/silhouettes.");
					}
					else if (ovr.shaderName == "hair")
					{
						if (ImGui::DragFloat("Roughness##ovr0", &ovr.params[0], 0.01f, 0.0f, 1.0f, "%.2f"))
							dirty = true;
						ImGui::SetItemTooltip("0 = shader default (0.35).");

						if (ImGui::DragFloat("Specular Strength##ovr1", &ovr.params[1], 0.01f, 0.0f, 2.0f, "%.2f"))
							dirty = true;
						ImGui::SetItemTooltip("0 = shader default (1.0).");

						bool strandU = ovr.params[2] >= 0.5f;
						if (ImGui::Checkbox("Strand Axis: U (unchecked = V)##ovr2", &strandU))
						{
							ovr.params[2] = strandU ? 1.0f : 0.0f;
							dirty = true;
						}

						if (ImGui::DragFloat("Alpha Cutoff##ovr3", &ovr.params[3], 0.005f, 0.0f, 1.0f, "%.3f"))
							dirty = true;
						ImGui::SetItemTooltip("0 = shader default (0.33). Core pass only; the blended fringe\npass uses its own fixed ~0.02 regardless of this value.");
					}
					else
					{
						ImGui::PushItemWidth(-1);
						if (ImGui::DragFloat4("##ovrParams", ovr.params, 0.01f, 0.0f, 8.0f, "%.2f"))
							dirty = true;
						ImGui::PopItemWidth();
						ImGui::SetItemTooltip("Shader params, meaning depends on the shader.\n"
							"skin: subsurface, curvature scale, specular, transmission.\n"
							"hair: roughness, specular, strand axis (0 = V / 1 = U), alpha cutoff.\n"
							"0 means 'shader default'.");
					}

					ImGui::PopID();
				}

				if (ImGui::SmallButton("+ Add Buffer Shader"))
				{
					mesh.bufferShaderOverrides.push_back(MeshBufferShader());
					dirty = true;
				}
				ImGui::SetItemTooltip("Draw one mesh buffer with a different shader than the rest\n"
					"(skin and hair on a character, glass on a vehicle).");

				if (dirty)
					RenderSystem::applyMeshShaders(mesh);

				ImGui::TreePop();
			}

			ImGui::DragFloat("Roughness", &mesh.node->getMaterial(0).Shininess, 1.0f, 0.0f, 128.00);
			ImGui::SetItemTooltip("Specular glossiness: 0 = matte, 128 = tight sharp highlight.\nA Roughness map, if assigned above, takes precedence per-pixel.");

			static auto specular = static_cast<irr::f32>(mesh.node->getMaterial(0).SpecularColor.getAlpha()) / 255.0f;
			if (ImGui::DragFloat("Emissive", &specular, 0.05f, 0.0f, 1.0f))
				mesh.node->getMaterial(0).SpecularColor.setAlpha(static_cast<irr::u32>(specular * 255.0f));
			ImGui::SetItemTooltip("Self-illumination amount (0-1): the surface glows regardless of scene lighting.\nAn Emission map, if assigned above, adds on top of this.");

			ImGui::Spacing();

			if (mesh.isAnimated)
			{
				ImGui::InputInt("FPS", &mesh.fps, 1.f, 1.f, 1);
				ImGui::SetItemTooltip("Animation playback rate in frames per second (initial value comes from the .anim file).");
			}

			if (mesh.animationList.size() > 0)
			{
				static int s_previewAnimIdx = -1;

				if (!s_previewNode)
					s_previewAnimIdx = -1;

				if (ImGui::CollapsingHeader("Animations", ImGuiTreeNodeFlags_DefaultOpen))
				{
					for (int i = 0; i < static_cast<int>(mesh.animationList.size()); i++)
					{
						const auto& an = mesh.animationList[i];
						ImGui::PushID(i);

						const bool isActive = (i == s_previewAnimIdx);

						if (isActive)
							ImGui::TextColored(ImVec4(0.4f, 0.85f, 0.4f, 1.0f), "%-24s %d - %d",
							                  an.name.c_str(),
							                  static_cast<int>(an.frames.X),
							                  static_cast<int>(an.frames.Y));
						else
							ImGui::Text("%-24s %d - %d", an.name.c_str(),
							            static_cast<int>(an.frames.X),
							            static_cast<int>(an.frames.Y));

						ImGui::SameLine();

						if (ImGui::SmallButton(isActive ? "Playing" : "Play"))
						{
							if (s_previewNode)
							{
								s_previewAnimIdx = i;
								s_previewNode->setAnimationSpeed(static_cast<irr::f32>(mesh.fps));
								s_previewNode->setFrameLoop(an.frames.X, an.frames.Y);
								s_previewNode->setLoopMode(an.loop);
							}
						}

						ImGui::PopID();
					}
				}
			}

			break;
		}
	case ENTITY_COMPONENT::NPC:
		{
			if (!entity.hasComponent<NPCComponent>())
				return false;

			auto& npc = entity.getComponent<NPCComponent>();

			// Three rows, and that is the whole component now. The vision/chase/
			// attack/state/waypoint inputs that used to live here drove NPCSystem's
			// pipeline; every one of them is a BehaviorProperty on the individual
			// behaviour today, edited in the Behavior panel.
			char npc_name_buf[256] = {};
			for (auto i = 0U; i < npc.displayName.length() && i < 255; i++) npc_name_buf[i] = npc.displayName[i];

			if (ImGui::BeginTable("##npc_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 100.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Display Name");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				if (ImGui::InputText("##npc_name", npc_name_buf, 256, ImGuiInputTextFlags_EnterReturnsTrue))
					npc.displayName = npc_name_buf;
				ImGui::SetItemTooltip("Name shown on the HUD and in dialog. Not the entity name.");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Faction");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				{
					// Order matches the FACTION enum, which is APPEND-ONLY: the index
					// is what gets serialized, so reordering these re-factions every
					// saved NPC.
					static const char* faction_items[] = { "NEUTRAL", "PLAYER", "UNDEAD", "CULT", "CIVILIAN" };
					int fsel = static_cast<int>(npc.faction);
					if (fsel < 0 || fsel >= static_cast<int>(FACTION::FACTION_COUNT)) fsel = 0;
					if (ImGui::Combo("##npc_faction", &fsel, faction_items, IM_ARRAYSIZE(faction_items)))
						npc.faction = static_cast<FACTION>(fsel);
				}
				ImGui::SetItemTooltip("Whose side this NPC is on. WHO it will attack is the\n"
				                      "hostility table in Faction.h, not a per-NPC setting.\n"
				                      "The player entity needs no NPC component - it is\n"
				                      "identified by its ET_PLAYER descriptor type.");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Pacified");
				ImGui::TableSetColumnIndex(1);
				ImGui::Checkbox("##npc_pacified", &npc.pacified);
				ImGui::SetItemTooltip("Overrides the table for this one NPC: attacks nobody,\n"
				                      "and nobody attacks it. The tamed-monster escape hatch.");

				ImGui::EndTable();
			}

			break;
		}
	case ENTITY_COMPONENT::PHYSICS:
		{
			if (!entity.hasComponent<PhysicsComponent>())
				return false;

			auto& physics = entity.getComponent<PhysicsComponent>();

			std::string str_type;
			switch (physics.type)
			{
			case PHYSICS_COLLIDER_TYPE::PCT_BOX:      str_type = "BOX";      break;
			case PHYSICS_COLLIDER_TYPE::PCT_CAPSULE:  str_type = "CAPSULE";  break;
			case PHYSICS_COLLIDER_TYPE::PCT_CONVEX:   str_type = "CONVEX";   break;
			case PHYSICS_COLLIDER_TYPE::PCT_PLANE:    str_type = "PLANE";    break;
			case PHYSICS_COLLIDER_TYPE::PCT_SPHERE:   str_type = "SPHERE";   break;
			case PHYSICS_COLLIDER_TYPE::PCT_TRIANGLE: str_type = "TRIANGLE"; break;
			default:                                  str_type = "NULL";     break;
			}

			if (ImGui::BeginTable("##physics_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 80.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Collider");
				ImGui::TableSetColumnIndex(1);
				ImGui::TextDisabled("%s", str_type.c_str());
				ImGui::SameLine();
				int pct = static_cast<unsigned int>(physics.type);
				ImGui::PushID("PhysicsType");
				ImGui::SetNextItemWidth(50.0f);
				if (ImGui::InputInt("##phys_type", &pct, 1, 1))
				{
					pct = pct < 0 ? 0 : (pct > 5 ? 5 : pct);
					physics.type = static_cast<PHYSICS_COLLIDER_TYPE>(pct);
				}
				ImGui::SetItemTooltip("Collision shape:\n0 BOX, 1 CAPSULE, 2 CONVEX (simplified hull), 3 PLANE, 4 SPHERE,\n5 TRIANGLE (exact static mesh - immovable, uses the collision mesh below)");
				ImGui::PopID();

				if (physics.type == PHYSICS_COLLIDER_TYPE::PCT_TRIANGLE)
				{
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Mesh");
					ImGui::TableSetColumnIndex(1);
					ImGui::TextDisabled("%s", physics.collisionMesh.empty() ? "None" : physics.collisionMesh.c_str());
					ImGui::SameLine();
					ImGui::PushID("LoadCollsionMeshButton");
					if (ImGui::Button("Load..."))
					{
						auto mesh = Utility::OpenFileDialog(dialog_filter_mesh, "content\\mesh");
						std::size_t found = mesh.find("content\\");
						if (found != std::string::npos)
							physics.collisionMesh = mesh.substr(found);
						else
							Utility::Warning("Assets must exist in local path!");
					}
					ImGui::SetItemTooltip("Mesh used for exact triangle collision.\nCan be a simplified version of the visual mesh for performance.");
					ImGui::PopID();
				}
				else
				{
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Kinematic");
					ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##phys_kin", &physics.kinematic);
					ImGui::SetItemTooltip("Body is moved only by code/animation: it pushes dynamic objects around\nbut ignores gravity and forces itself (moving platforms, doors).");

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Offset");
					ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
					ImGui::DragFloat3("##phys_offset", &physics.colliderOffset.x, 0.01f, -100.0f, 100.0f, "%.3f");
					ImGui::SetItemTooltip("Where the collider sits relative to the entity origin, in local space.\nZero centres it on the origin, which is right for a mesh modelled there.\nA door leaf is modelled with its origin AT THE HINGE so it can swing,\nso its box needs half a leaf of offset to cover the leaf and not the gap.\nTakes effect when the entity next enters the world.");

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Density");
					ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
					// Fractional densities matter now that they decide float or sink,
					// and 0 would build a massless actor.
					ImGui::DragFloat("##phys_density", &physics.density, 0.05f, 0.01f, 100.0f, "%.2f");
					ImGui::SetItemTooltip("Mass per unit of volume - determines how heavy the body is\nand how hard it is to push. Below the water density it floats.");

					// Volume from the collider PhysX actually built, so the mass
					// tracks the density field live. The collider is sized when the
					// entity enters the world, not when the transform is edited.
					const bool dynamicShape = physics.type == PCT_BOX || physics.type == PCT_SPHERE ||
					                          physics.type == PCT_CAPSULE;
					const float volume = (dynamicShape && physics.actor)
						? Buoyancy::colliderVolume(*physics.actor) : 0.0f;

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Mass");
					ImGui::TableSetColumnIndex(1);
					if (volume > 0.0f)
					{
						ImGui::Text("%.2f", physics.density * volume);
						ImGui::SameLine();
						ImGui::TextDisabled("= %.2f x %.3f vol", physics.density, volume);
					}
					else
					{
						ImGui::TextDisabled("-- (no collider built)");
					}
					ImGui::SetItemTooltip("Density x collider volume. The volume is measured from the\ncollider built when the entity entered the world.");

					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Water");
					ImGui::TableSetColumnIndex(1);
					const float waterDensity = Buoyancy::waterDensity();
					if (physics.kinematic)
						ImGui::TextDisabled("ignored (kinematic)");
					else if (waterDensity <= 0.0f)
						ImGui::TextDisabled("sinks (buoyancy off)");
					else
					{
						// Archimedes: a floating body sits with density / water
						// density of its volume under, whatever its shape.
						const float ratio = physics.density / waterDensity;
						if (ratio < 0.99f)
							ImGui::Text("floats, %.0f%% under", ratio * 100.0f);
						else if (ratio <= 1.01f)
							ImGui::Text("neutral (hovers)");
						else
							ImGui::Text("sinks");
						ImGui::SameLine();
						ImGui::TextDisabled("(water %.2f)", waterDensity);
					}
					ImGui::SetItemTooltip("How this body sits in water at the current water density\n(console: phys_water_density).");
				}

				ImGui::EndTable();
			}

			break;
		}
	case ENTITY_COMPONENT::RENDER:
		{
			if (!entity.hasComponent<RenderComponent>())
				return false;

			auto& render = entity.getComponent<RenderComponent>();

			if (ImGui::BeginTable("##render_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 60.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Visible");
				ImGui::TableSetColumnIndex(1);
				if (ImGui::Checkbox("##render_vis", &render.isVisible))
					WorldManager::Get()->renderSystem()->forceTransformUpdate();
				ImGui::EndTable();
			}

			break;
		}
	case ENTITY_COMPONENT::SCRIPT:
		{
			if (!entity.hasComponent<ScriptComponent>())
				return false;

			const int entid = entity.hasComponent<DescriptorComponent>()
				? static_cast<int>(entity.getComponent<DescriptorComponent>().id) : 0xFFFF;

			draw_script_list(entity.getComponent<ScriptComponent>().scripts, entid);
			break;
		}
	case ENTITY_COMPONENT::BEHAVIOR:
		{
			if (!entity.hasComponent<BehaviorComponent>())
				return false;

			auto& bc = entity.getComponent<BehaviorComponent>();

			char typeBuf[128];
			memset(typeBuf, 0, sizeof(typeBuf));
			for (auto i = 0U; i < bc.behaviorType.size() && i < sizeof(typeBuf) - 1; i++)
				typeBuf[i] = bc.behaviorType[i];

			ImGui::Text("Behavior Type:");
			ImGui::SameLine();
			if (ImGui::InputText("##behaviortype", typeBuf, sizeof(typeBuf), ImGuiInputTextFlags_EnterReturnsTrue))
				bc.behaviorType = typeBuf;
			ImGui::SetItemTooltip("Name of the C++ behavior class to attach - must match a type\nregistered in the BehaviorFactory. Its properties appear below in game mode.");

			if (bc.behavior)
			{
				ImGui::Spacing();
				ImGui::Separator();
				ImGui::Spacing();

				int behaviorPropIdx = 0;
				for (auto prop : bc.behavior->getProperties())
				{
					// Unique per-property ID: names can collide with script globals
					// or component labels elsewhere in the window
					ImGui::PushID(("behavior_prop_" + std::to_string(behaviorPropIdx++)).c_str());

					switch (prop.type)
					{
					case BehaviorPropType::INT:
						if (ImGui::InputInt(prop.name.c_str(), static_cast<int*>(prop.ptr), 1, 10))
							bc.syncPropertyToMap(prop);
						break;
					case BehaviorPropType::FLOAT:
						if (ImGui::InputFloat(prop.name.c_str(), static_cast<float*>(prop.ptr), 0, 0, "%.2f"))
							bc.syncPropertyToMap(prop);
						break;
					case BehaviorPropType::BOOL:
						if (ImGui::Checkbox(prop.name.c_str(), static_cast<bool*>(prop.ptr)))
							bc.syncPropertyToMap(prop);
						break;
					case BehaviorPropType::STRING:
					case BehaviorPropType::ENTITY:      // entity names -- plain text for now
					case BehaviorPropType::ENTITY_LIST:
					{
						auto* str = static_cast<std::string*>(prop.ptr);
						char strbuf[256];
						memset(strbuf, 0, sizeof(strbuf));
						for (auto j = 0U; j < str->size() && j < sizeof(strbuf) - 1; j++) strbuf[j] = str->at(j);
						if (ImGui::InputText(prop.name.c_str(), strbuf, sizeof(strbuf), ImGuiInputTextFlags_EnterReturnsTrue))
						{
							str->assign(strbuf);
							bc.syncPropertyToMap(prop);
						}
						break;
					}
					case BehaviorPropType::VECTOR3:
					{
						auto* v = static_cast<irr::core::vector3df*>(prop.ptr);
						float f3v[3];
						v->getAs3Values(f3v);
						if (ImGui::InputFloat3(prop.name.c_str(), f3v, "%.2f"))
						{
							v->X = f3v[0]; v->Y = f3v[1]; v->Z = f3v[2];
							bc.syncPropertyToMap(prop);
						}
						break;
					}
					default: break;
					}

					ImGui::PopID();
				}
			}
			else
			{
				ImGui::TextDisabled("(no behavior loaded — enter game mode)");
			}

			break;
		}
	case ENTITY_COMPONENT::SOUND:
		{
			if (!entity.hasComponent<SoundComponent>())
				return false;

			auto& sound = entity.getComponent<SoundComponent>();

			int eraseIdx = -1;
			for (auto iter = 0U; iter < sound.sounds.size(); iter++)
			{
				auto& s = sound.sounds[iter];
				ImGui::PushID(static_cast<int>(iter));

				bool open = ImGui::TreeNode("##snd_tree", "%s", s.name.empty() ? "(unnamed)" : s.name.c_str());
				ImGui::SameLine();
				ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.45f, 0.10f, 0.10f, 1.0f));
				ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.60f, 0.15f, 0.15f, 1.0f));
				if (ImGui::SmallButton("X"))
					eraseIdx = static_cast<int>(iter);
				ImGui::PopStyleColor(2);

				if (open)
				{
					char nameBuf[256] = {};
					for (auto i = 0U; i < s.name.size() && i < 255; i++) nameBuf[i] = s.name[i];
					char fileBuf[256] = {};
					for (auto i = 0U; i < s.file.size() && i < 255; i++) fileBuf[i] = s.file[i];

					const float btnW = ImGui::CalcTextSize("...").x + ImGui::GetStyle().FramePadding.x * 2.0f;

					if (ImGui::BeginTable("##snd_props", 2, ImGuiTableFlags_SizingFixedFit))
					{
						ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 80.0f);
						ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Name");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						if (ImGui::InputText("##snd_name", nameBuf, sizeof(nameBuf), ImGuiInputTextFlags_EnterReturnsTrue))
							if (strlen(nameBuf) > 0) s.name = nameBuf;

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("File");
						ImGui::TableSetColumnIndex(1);
						ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - btnW - ImGui::GetStyle().ItemSpacing.x);
						if (ImGui::InputText("##snd_file", fileBuf, sizeof(fileBuf), ImGuiInputTextFlags_EnterReturnsTrue))
							s.file = fileBuf;
						ImGui::SameLine();
						if (ImGui::Button("...##snd_browse"))
						{
							std::string chosen = Utility::RemoveAbsDir(
								Utility::OpenFileDialog(dialog_filter_sound, "content\\sound"));
							if (!chosen.empty()) s.file = chosen;
						}

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Volume");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						ImGui::DragFloat("##snd_vol", &s.volume, 1.0f, 0.0f, 100.0f, "%.0f");

						// --- 3D range. Greyed out for a 2D sound, which has no
						// distance to fall off over. The values are still edited
						// and saved, so ticking 3D later finds them as set.
						ImGui::BeginDisabled(!s.is3D);

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Min Dist");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						ImGui::DragFloat("##snd_mindist", &s.minDist, 0.1f, 0.1f, 10000.0f, "%.1f");
						ImGui::SetItemTooltip("Distance within which the sound plays at full volume;\nit attenuates with distance beyond this.");
						if (s.minDist < 0.01f) s.minDist = 0.01f;

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Max Dist");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						ImGui::DragFloat("##snd_maxdist", &s.maxDist, 1.0f, 0.0f, 100000.0f, "%.0f");
						ImGui::SetItemTooltip("Distance at which the sound is inaudible. The curve below\nruns from Min Dist to here.\n\nAt or below Min Dist it means NO far limit: the sound keeps\nfading with distance but is never cut off. 100000 is the\nengine's own 'unlimited'.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Falloff");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						{
							// Order matches SoLoud::AudioSource::ATTENUATION_MODELS.
							const char* falloffNames = "None\0Inverse\0Linear\0Exponential\0";
							if (s.falloff < 0 || s.falloff > 3) s.falloff = 1;
							ImGui::Combo("##snd_falloff", &s.falloff, falloffNames);
							ImGui::SetItemTooltip(
								"How the volume falls between Min Dist and Max Dist.\n\n"
								"None         full volume everywhere; direction still pans.\n"
								"Inverse      natural, 1/distance. The engine default.\n"
								"Linear       straight line to silence at Max Dist. Predictable\n"
								"             edge, so it is the one for a sound that must not\n"
								"             be heard outside a room.\n"
								"Exponential  drops away fast up close.");
						}

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Rolloff");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						ImGui::BeginDisabled(s.falloff == 0);
						ImGui::DragFloat("##snd_rolloff", &s.rolloff, 0.05f, 0.1f, 10.0f, "%.2f");
						ImGui::SetItemTooltip("Steepness of the curve. 1 is gentle and carries a long way,\n2 is the engine's long-standing default, higher keeps the\nsound close in. No effect on the None curve.");
						ImGui::EndDisabled();
						if (s.rolloff < 0.1f) s.rolloff = 0.1f;

						ImGui::EndDisabled();

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("3D");
						ImGui::TableSetColumnIndex(1);
						ImGui::Checkbox("##snd_3d", &s.is3D);
						ImGui::SetItemTooltip("Positional audio: volume and panning follow the listener's distance and direction.\nUncheck for music and UI sounds.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Loop");
						ImGui::TableSetColumnIndex(1);
						ImGui::Checkbox("##snd_loop", &s.loop);

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Start Paused");
						ImGui::TableSetColumnIndex(1);
						ImGui::Checkbox("##snd_paused", &s.startPaused);
						ImGui::SetItemTooltip("Load the sound silent; playback must be started later\nby a script or trigger.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Dry");
						ImGui::TableSetColumnIndex(1);
						ImGui::Checkbox("##snd_dry", &s.interfaceBus);
						ImGui::SetItemTooltip("Bypass reverb zones. Tick for music and for ambience\nloops that already have their room recorded in.");

						ImGui::EndTable();
					}

					ImGui::TreePop();
				}

				ImGui::PopID();
			}

			if (eraseIdx >= 0)
				sound.sounds.erase(sound.sounds.begin() + eraseIdx);

			ImGui::Spacing();
			if (ImGui::Button("+ Add Sound"))
				sound.sounds.emplace_back();

			break;
		}
	case ENTITY_COMPONENT::SOUNDLISTENER:
		{
			if (!entity.hasComponent<SoundListenerComponent>())
				return false;

			ImGui::Text("Component contains no adjustable properties");
			break;
		}
	case ENTITY_COMPONENT::TRANSFORM:
		{
			if (!entity.hasComponent<TransformComponent>())
				return false;

			auto& transform = entity.getComponent<TransformComponent>();

			float fl3_pos[3]; transform.getPosition().getAs3Values(fl3_pos);
			float fl3_rot[3]; transform.getRotation().getAs3Values(fl3_rot);
			float fl3_scl[3]; transform.getScale().getAs3Values(fl3_scl);

			const ImVec4 ax_col[3][3] = {
				{ {0.40f,0.08f,0.08f,1.0f}, {0.55f,0.12f,0.12f,1.0f}, {0.65f,0.15f,0.15f,1.0f} },
				{ {0.08f,0.35f,0.08f,1.0f}, {0.12f,0.48f,0.12f,1.0f}, {0.15f,0.58f,0.15f,1.0f} },
				{ {0.08f,0.15f,0.45f,1.0f}, {0.12f,0.22f,0.60f,1.0f}, {0.15f,0.28f,0.72f,1.0f} },
			};
			auto xyzDrag = [&](const char** ids, float v[], float speed) -> bool {
				float fw = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * 2.0f) / 3.0f;
				bool ch = false;
				for (int i = 0; i < 3; ++i) {
					if (i > 0) ImGui::SameLine();
					ImGui::PushStyleColor(ImGuiCol_FrameBg,        ax_col[i][0]);
					ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ax_col[i][1]);
					ImGui::PushStyleColor(ImGuiCol_FrameBgActive,  ax_col[i][2]);
					ImGui::SetNextItemWidth(fw);
					ch |= ImGui::DragFloat(ids[i], &v[i], speed, 0.0f, 0.0f, "%.3f");
					ImGui::PopStyleColor(3);
				}
				return ch;
			};

			if (ImGui::BeginTable("##transform_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 70.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

				const char* pos_ids[] = { "##posX", "##posY", "##posZ" };
				const char* rot_ids[] = { "##rotX", "##rotY", "##rotZ" };
				const char* scl_ids[] = { "##sclX", "##sclY", "##sclZ" };

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Position");
				ImGui::TableSetColumnIndex(1);
				if (xyzDrag(pos_ids, fl3_pos, 0.1f))
				{
					transform.setPosition(irr::core::vector3df(fl3_pos[0], fl3_pos[1], fl3_pos[2]));
					WorldManager::Get()->renderSystem()->forceTransformUpdate();
				}

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Rotation");
				ImGui::TableSetColumnIndex(1);
				if (xyzDrag(rot_ids, fl3_rot, 0.5f))
				{
					transform.setRotation(irr::core::vector3df(fl3_rot[0], fl3_rot[1], fl3_rot[2]));
					WorldManager::Get()->renderSystem()->forceTransformUpdate();
				}

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Scale");
				ImGui::TableSetColumnIndex(1);
				if (xyzDrag(scl_ids, fl3_scl, 0.01f))
				{
					transform.setScale(irr::core::vector3df(fl3_scl[0], fl3_scl[1], fl3_scl[2]));
					WorldManager::Get()->renderSystem()->forceTransformUpdate();
				}

				ImGui::EndTable();
			}

			ImGui::Spacing();

			if (transform.isChild)
			{
				auto &parent_ent = WorldManager::Get()->managerSystem()->getEntityByID(transform.parent);
				if (parent_ent.isValid())
				{
					ImGui::Text("--- Parent ---");
					ImGui::Spacing();
					auto pname = parent_ent.getComponent<DescriptorComponent>().name;
					auto pid = parent_ent.getComponent<DescriptorComponent>().id;
					ImGui::Text("Parent Name: %s", pname);
					ImGui::Text("Parent ID  : %i", pid);
				}
				else
				{
					ImGui::Text("Parent entity is not valid!");
				}
			}

			if (transform.isParent && transform.isChild)
			{
				ImGui::Spacing();
				ImGui::Spacing();
			}

			if (transform.isParent)
			{
				if (!transform.children.empty())
				{
					ImGui::Text("--- %i Children ---", transform.children.size());
					ImGui::Spacing();

					for (auto child_id : transform.children)
					{
						auto &child_ent = WorldManager::Get()->managerSystem()->getEntityByID(child_id);
						if (child_ent.isValid())
						{
							auto pname = child_ent.getComponent<DescriptorComponent>().name;
							auto pid   = child_ent.getComponent<DescriptorComponent>().id;
							ImGui::Text("   Child Name: %s", pname);
							ImGui::Text("   Child ID  : %i", pid);
						}
						else
						{
							ImGui::Text("   Child entity is not valid!");
						}

						ImGui::Spacing();
					}
				}

				static char buf[8];
				ImGui::InputText("Add Child by ID", buf, 8, ImGuiInputTextFlags_CharsDecimal);
				ImGui::SetItemTooltip("Attach another entity as a transform child using its numeric entity ID\n(shown in that entity's Descriptor component).");
				ImGui::SameLine();
				if (ImGui::Button("Add##transform_child"))
				{
					auto &new_child = WorldManager::Get()->managerSystem()->getEntityByID(std::stoi(std::string(buf)));
					memset(buf, 0, 8);

					if (new_child.isValid())
					{
						if (new_child.hasComponent<TransformComponent>())
							transform.addChild(new_child.getComponent<TransformComponent>().node);
					}
				}
			}

			break;
		}
	case ENTITY_COMPONENT::TRIGGERZONE:
		{
			if (!entity.hasComponent<TriggerZoneComponent>())
				return false;

			auto& zone = entity.getComponent<TriggerZoneComponent>();
			const auto zoneHostId = entity.getComponent<DescriptorComponent>().id;

			char zone_ent_buf[512] = {};
			for (auto i = 0U; i < zone.entity.size() && i < 511; i++) zone_ent_buf[i] = zone.entity[i];
			char zone_trig_buf[512] = {};
			for (auto i = 0U; i < zone.triggered_entity.size() && i < 511; i++) zone_trig_buf[i] = zone.triggered_entity[i];

			std::string mask_type;
			switch (zone.mask)
			{
			case TRIGGER_ZONE_MASK::NONE:        mask_type = "NONE";        break;
			case TRIGGER_ZONE_MASK::PLAYER_ONLY: mask_type = "PLAYER_ONLY"; break;
			case TRIGGER_ZONE_MASK::ENTITY_NAME: mask_type = "ENTITY_NAME"; break;
			default:                             mask_type = "INVALID";     break;
			}

			if (ImGui::BeginTable("##zone_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 90.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Detect Entity");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				if (ImGui::InputText("##zone_ent", zone_ent_buf, 512, ImGuiInputTextFlags_EnterReturnsTrue))
					zone.entity = zone_ent_buf;
				ImGui::SetItemTooltip("Name of the entity whose position is tested against this zone.\nOnly used when Mask is 2 (ENTITY_NAME).");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				s_drawLinkPickButton(zoneHostId, LinkPickField::ZONE_DETECT_ENTITY,
					"Pick the entity to detect - replaces the current value");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Trigger Entity");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				if (ImGui::InputText("##zone_trig", zone_trig_buf, 512, ImGuiInputTextFlags_EnterReturnsTrue))
					zone.triggered_entity = zone_trig_buf;
				ImGui::SetItemTooltip("Comma-separated names of entities activated when the zone fires\n(their Logic events fire, lights toggle, sounds play...).");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				s_drawLinkPickButton(zoneHostId, LinkPickField::ZONE_TRIGGERED_ENTITY,
					"Pick an entity to add as trigger target (Shift+Click in viewport or click in hierarchy)");
				ImGui::TableSetColumnIndex(1);
				s_drawNameListChips(zone.triggered_entity, "##zone_trig_chips");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Mask");
				ImGui::TableSetColumnIndex(1);
				ImGui::TextDisabled("%s", mask_type.c_str());
				ImGui::SameLine();
				int mtype = static_cast<unsigned int>(zone.mask);
				ImGui::PushID(1);
				ImGui::SetNextItemWidth(50.0f);
				if (ImGui::InputInt("##zone_mask", &mtype, 1, 1))
				{
					mtype = mtype < 0 ? 0 : (mtype > 2 ? 0 : mtype);
					zone.mask = static_cast<TRIGGER_ZONE_MASK>(mtype);
				}
				ImGui::SetItemTooltip("Who can fire the zone:\n0 NONE (disabled), 1 PLAYER_ONLY, 2 ENTITY_NAME (only the Detect Entity above)");
				ImGui::PopID();

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Single Use");
				ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##zone_single", &zone.single_use);
				ImGui::SetItemTooltip("Fire once and never reset.\nUncheck to let the zone fire again after being left.");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Toggle");
				ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##zone_toggle", &zone.toggle);
				ImGui::SetItemTooltip("Each firing toggles the target's state (e.g. light on/off)\ninstead of setting it one way.");

				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Invert Output");
				ImGui::TableSetColumnIndex(1); ImGui::Checkbox("##zone_invert", &zone.invert);
				ImGui::SetItemTooltip("Deactivate targets instead of activating them\n(e.g. turn a light off rather than on).");

				ImGui::EndTable();
			}

			break;
		}
	case ENTITY_COMPONENT::DIALOG:
		{
			if (!entity.hasComponent<DialogComponent>())
				return false;

			auto& dialog_component = entity.getComponent<DialogComponent>();

			ImGui::Text("Dialog(s):");

			char buf[256];
			auto iter = 0U;
			for (auto& dstr : dialog_component.data)
			{
				memset(buf, '\0', 256);

				ImGui::PushID(("dialog_remove" + std::to_string(iter)).c_str());
				if (ImGui::Button(" - "))
				{
					if (iter > 0)
						dialog_component.data.erase(dialog_component.data.begin() + iter);
				}
				ImGui::PopID();

				ImGui::SameLine();

				for (auto c = 0U; c < dstr.size(); c++) buf[c] = dstr[c];
				ImGui::PushID(("dialog_input_" + std::to_string(iter)).c_str());
				if (ImGui::InputText("##text", buf, 256, ImGuiInputTextFlags_EnterReturnsTrue))
					dstr = buf;
				ImGui::PopID();

				iter++;
			}

			if (ImGui::Button("Add##dialog_line"))
			{
				if (dialog_component.data.size() < 128)
					dialog_component.data.emplace_back(std::string());
			}

			break;
		}
	case ENTITY_COMPONENT::TWEEN:
		{
			if (!entity.hasComponent<TweenComponent>())
				return false;

			auto& tw = entity.getComponent<TweenComponent>();

			ImGui::Text("Buffer Index: %d", tw.movingBufferIndex);
			ImGui::SetItemTooltip("Which mesh buffer of the model is the moving part\n(e.g. the button cap, the switch lever). Set in the .ent file.");
			ImGui::SameLine();
			ImGui::TextDisabled("(requires reload to change)");
			ImGui::Spacing();

			float start_pos[3];
			tw.startPosition.getAs3Values(start_pos);
			if (ImGui::InputFloat3("Start Pos", start_pos, "%.3f"))
				tw.startPosition = irr::core::vector3df(start_pos[0], start_pos[1], start_pos[2]);
			ImGui::SetItemTooltip("Local position of the moving part when the tween is inactive (resting pose).");

			float start_rot[3];
			tw.startRotation.getAs3Values(start_rot);
			if (ImGui::InputFloat3("Start Rot", start_rot, "%.3f"))
				tw.startRotation = irr::core::vector3df(start_rot[0], start_rot[1], start_rot[2]);

			ImGui::Spacing();

			float target_pos[3];
			tw.targetPosition.getAs3Values(target_pos);
			if (ImGui::InputFloat3("Target Pos", target_pos, "%.3f"))
				tw.targetPosition = irr::core::vector3df(target_pos[0], target_pos[1], target_pos[2]);
			ImGui::SetItemTooltip("Local position when the tween is active (e.g. a button's pushed-in pose).");

			float target_rot[3];
			tw.targetRotation.getAs3Values(target_rot);
			if (ImGui::InputFloat3("Target Rot", target_rot, "%.3f"))
				tw.targetRotation = irr::core::vector3df(target_rot[0], target_rot[1], target_rot[2]);

			ImGui::Spacing();

			float pivot[3];
			tw.pivot.getAs3Values(pivot);
			if (ImGui::InputFloat3("Pivot", pivot, "%.4f"))
				tw.pivot = irr::core::vector3df(pivot[0], pivot[1], pivot[2]);
			ImGui::SetItemTooltip("Point the moving part turns about, in the model's own space.\n"
			                      "Leave at 0,0,0 for a part that only slides (a button).\n"
			                      "A lever or toggle needs its hinge here, or it swings around\n"
			                      "the model origin instead of the pin it is bolted to.");

			ImGui::Spacing();
			ImGui::SliderFloat("Speed", &tw.speed, 0.01f, 1.0f, "%.2f");
			ImGui::SetItemTooltip("Interpolation speed between start and target - higher = snappier.");
			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();

			ImGui::Text("t: %.2f  active: %s", tw.t, tw.active ? "true" : "false");
			if (ImGui::Button(tw.active ? "Set Inactive" : "Set Active"))
				tw.active = !tw.active;

			break;
		}
	case ENTITY_COMPONENT::NAVAGENT:
		{
			if (!entity.hasComponent<NavAgentComponent>())
				return false;

			auto& agent = entity.getComponent<NavAgentComponent>();

			ImGui::InputFloat("Move Speed",      &agent.moveSpeed,      0.1f, 1.0f, "%.2f");
			ImGui::SetItemTooltip("Movement speed along the navmesh path, world units per second.");
			ImGui::InputFloat("Arrival Radius",  &agent.arrivalRadius,  0.05f, 0.25f, "%.2f");
			ImGui::SetItemTooltip("Distance at which a path corner counts as reached and the agent\nmoves on to the next one. Too small can cause circling on the spot.");

			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();

			if (agent.hasPath)
			{
				ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "Following path");
				ImGui::Text("Waypoint %d / %d", agent.pathIndex + 1, static_cast<int>(agent.path.size()));
			}
			else
			{
				ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "No active path");
			}

			break;
		}
	case ENTITY_COMPONENT::WATER:
		{
			if (!entity.hasComponent<WaterComponent>())
				return false;

			auto& water = entity.getComponent<WaterComponent>();

			bool changed = false;

			// --- $refracttint / $fogcolor / $reflecttint ---
			ImGui::Text("Refraction Tint");
			ImGui::SetItemTooltip("Source's $refracttint - tints what you see THROUGH the surface.\nNear-white keeps the pool bottom's own colour.");
			ImColor shallowCol(water.shallowColor[0], water.shallowColor[1], water.shallowColor[2]);
			ImGui::PushID("water_shallow");
			if (ImColorPicker("##water_shallow_col", &shallowCol))
			{
				water.shallowColor[0] = shallowCol.Value.x;
				water.shallowColor[1] = shallowCol.Value.y;
				water.shallowColor[2] = shallowCol.Value.z;
				changed = true;
			}
			ImGui::PopID();

			ImGui::Spacing();

			ImGui::Text("Water Fog Color");
			ImGui::SetItemTooltip("Source's $fogcolor - the colour deep water converges to.\nThis is the strongest control over the water's perceived colour.");
			ImColor deepCol(water.deepColor[0], water.deepColor[1], water.deepColor[2]);
			ImGui::PushID("water_deep");
			if (ImColorPicker("##water_deep_col", &deepCol))
			{
				water.deepColor[0] = deepCol.Value.x;
				water.deepColor[1] = deepCol.Value.y;
				water.deepColor[2] = deepCol.Value.z;
				changed = true;
			}
			ImGui::PopID();

			ImGui::Spacing();

			ImGui::Text("Reflection Tint");
			ImGui::SetItemTooltip("Source's $reflecttint - tints the reflected environment. White = untinted.");
			ImColor reflectCol(water.reflectColor[0], water.reflectColor[1], water.reflectColor[2]);
			ImGui::PushID("water_reflect");
			if (ImColorPicker("##water_reflect_col", &reflectCol))
			{
				water.reflectColor[0] = reflectCol.Value.x;
				water.reflectColor[1] = reflectCol.Value.y;
				water.reflectColor[2] = reflectCol.Value.z;
				changed = true;
			}
			ImGui::PopID();

			ImGui::Spacing();
			ImGui::Separator();

			// --- Depth fog ($fogstart / $fogend) ---
			if (ImGui::DragFloat("Fog Start", &water.fogStart, 0.05f, 0.0f, 4096.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Source's $fogstart. Depth of water (world units, along the view ray)\nat which the fog begins. 0 = fogging starts right at the shoreline.");

			if (ImGui::DragFloat("Fog End", &water.fogEnd, 0.1f, 0.01f, 4096.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Source's $fogend. Depth of water at which it becomes solid fog colour.\nSmall = murky pool, large = clear lake.");

			ImGui::Separator();

			// --- Refraction / reflection ---
			if (ImGui::DragFloat("Refract Amount", &water.refractAmount, 0.001f, 0.0f, 0.5f, "%.3f"))
				changed = true;
			ImGui::SetItemTooltip("Source's $refractamount. Screen-space distortion strength of the\nbackground seen through the water. 0 = perfectly flat glass.");

			if (ImGui::DragFloat("Reflect Amount", &water.reflectAmount, 0.01f, 0.0f, 1.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Source's $reflectamount. Multiplier on the fresnel reflection.\n1.0 is physical; 0.3-0.8 keeps the surface readable.");

			if (ImGui::DragFloat("Fresnel Power", &water.fresnelPower, 0.05f, 0.1f, 16.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Source's $fresnelpower (their default is 6). Controls how quickly the\nsurface turns mirror-like as the view angle flattens. Lower = sooner.");

			ImGui::Separator();

			// --- Wave surface ---
			if (ImGui::DragFloat("Normal Tiling", &water.normalTiling, 0.002f, 0.001f, 4.0f, "%.3f"))
				changed = true;
			ImGui::SetItemTooltip("Wave normal-map tiles per world unit. 0.05 = one tile every 20 units.\nRipples are tiled against WORLD space, so scaling the brush\ndoes not stretch them.");

			if (ImGui::DragFloat("Wave Strength", &water.waveStrength, 0.02f, 0.0f, 4.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Choppiness - gain on the wave normal. 0 is a dead-flat mirror.");

			if (ImGui::DragFloat("Flow Speed", &water.flowSpeed, 0.02f, 0.0f, 8.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Scroll rate multiplier. 1.0 is a gentle pool; raise it for a river.");

			if (ImGui::DragFloat("Fallback Alpha", &water.alpha, 0.01f, 0.0f, 1.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Surface opacity used ONLY when the refraction copy is unavailable\n(preview panels, or console r_water_refract 0). With refraction on,\nthe surface is opaque and the refraction provides the see-through.");

			if (changed && entity.hasComponent<MeshComponent>())
			{
				// Push straight into the live material so edits show up without a
				// scene reload. Mirrors the packing in RenderSystem.cpp - keep the
				// two in sync (and with WaterShaderCallback, which unpacks them).
				auto& mesh = entity.getComponent<MeshComponent>();
				if (mesh.node)
				{
					const auto& sc = water.shallowColor;
					const auto& dc = water.deepColor;
					const auto& rc = water.reflectColor;
					auto to255 = [](float v) {
						return static_cast<irr::u32>(irr::core::clamp(v, 0.0f, 1.0f) * 255.0f);
					};

					for (irr::u32 i = 0; i < mesh.node->getMaterialCount(); ++i)
					{
						auto& mat = mesh.node->getMaterial(i);
						mat.AmbientColor.set (255, to255(sc[0]), to255(sc[1]), to255(sc[2]));
						mat.DiffuseColor.set (to255(water.alpha),
						                      to255(dc[0]), to255(dc[1]), to255(dc[2]));
						mat.SpecularColor.set(255, to255(rc[0]), to255(rc[1]), to255(rc[2]));

						mat.MaterialTypeParams[0] = water.fogStart;
						mat.MaterialTypeParams[1] = water.fogEnd;
						mat.MaterialTypeParams[2] = water.refractAmount;
						mat.MaterialTypeParams[3] = water.reflectAmount;
						mat.MaterialTypeParams[4] = water.normalTiling;
						mat.MaterialTypeParams[5] = water.flowSpeed;
						mat.MaterialTypeParams[6] = water.fresnelPower;
						mat.MaterialTypeParams[7] = water.waveStrength;
					}
				}
			}

			break;
		}
	case ENTITY_COMPONENT::PARTICLE:
		{
			if (!entity.hasComponent<ParticleComponent>())
				return false;

			auto& pc = entity.getComponent<ParticleComponent>();

			if (ImGui::BeginTable("##particle_props", 2, ImGuiTableFlags_SizingFixedFit))
			{
				ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 90.0f);
				ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

				// Effect Path
				char pathBuf[256] = {};
				for (auto i = 0U; i < pc.effectPath.size() && i < 255; i++) pathBuf[i] = pc.effectPath[i];
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Effect Path");
				ImGui::TableSetColumnIndex(1);
				ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x
					- ImGui::CalcTextSize("...").x
					- ImGui::GetStyle().FramePadding.x * 4.0f
					- ImGui::GetStyle().ItemSpacing.x);
				if (ImGui::InputText("##pc_path", pathBuf, sizeof(pathBuf), ImGuiInputTextFlags_EnterReturnsTrue))
					pc.effectPath = pathBuf;
				ImGui::SameLine();
				if (ImGui::Button("...##pc_browse"))
				{
					std::string chosen = Utility::RemoveAbsDir(
						Utility::OpenFileDialog("PSYS Files (*.psys)\0*.psys\0All Files\0*.*\0", "content\\particle"));
					if (!chosen.empty())
						pc.effectPath = chosen;
				}

				// Mode
				static const char* k_modeNames[PM_COUNT] = { "Endless", "One-shot", "Repeating" };
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Mode");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				ImGui::Combo("##pc_mode", &pc.mode, k_modeNames, PM_COUNT);
				ImGui::SetItemTooltip(
					"Endless: keeps running; restarted whenever the effect goes idle.\n"
					"One-shot: plays once when activated and again on each Fire.\n"
					"   (The editor replays it every second so you can see it.)\n"
					"Repeating: plays, waits a random delay after it ends, plays again.");

				if (pc.mode == PM_REPEATING)
				{
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Delay (s)");
					ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
					float delay[2] = { pc.repeatDelayMin, pc.repeatDelayMax };
					if (ImGui::DragFloat2("##pc_delay", delay, 0.05f, 0.0f, 600.0f, "%.2f"))
					{
						pc.repeatDelayMin = (std::max)(0.0f, delay[0]);
						pc.repeatDelayMax = (std::max)(pc.repeatDelayMin, delay[1]);
					}
					ImGui::SetItemTooltip("Random wait between the end of one shot and the next (min, max).");
				}

				// Start Active
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Start Active");
				ImGui::TableSetColumnIndex(1);
				if (ImGui::Checkbox("##pc_startactive", &pc.startActive))
					pc.active = pc.startActive;
				ImGui::SetItemTooltip("Running when the level starts. Off = waits for a signal or script.");

				// On Signal
				static const char* k_signalNames[PS_COUNT] = { "Toggle", "Fire", "Start", "Stop" };
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("On Signal");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				ImGui::Combo("##pc_signal", &pc.onSignal, k_signalNames, PS_COUNT);
				ImGui::SetItemTooltip(
					"What a logic signal (trigger, button, relay...) does:\n"
					"Toggle: switch on/off.  Fire: (re)start the effect now.\n"
					"Start: switch on.  Stop: switch off.\n"
					"Switching off stops emission; particles already alive fade out.");

				// Scale
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Scale");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				if (ImGui::DragFloat("##pc_scale", &pc.scale, 0.01f, 0.01f, 100.0f, "%.2f"))
					pc.scale = (std::max)(0.01f, pc.scale);
				ImGui::SetItemTooltip("Size relative to the .psys as authored: sprite size,\nemitter zones and launch speed. Gravity is not scaled.\n"
					"Multiplied by the entity's own transform scale.");

				// The transform scale multiplies this, so show what the effect
				// actually runs at whenever the entity is not at size 1.
				if (entity.hasComponent<TransformComponent>())
				{
					const auto s = entity.getComponent<TransformComponent>().getScale();
					const float mean = (s.X + s.Y + s.Z) / 3.0f;
					if (mean > 0.0001f && (mean < 0.999f || mean > 1.001f))
					{
						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Effective");
						ImGui::TableSetColumnIndex(1);
						ImGui::TextDisabled("%.2f  (x%.2f entity scale)", pc.scale * mean, mean);
						ImGui::SetItemTooltip("The entity transform's scale, averaged over XYZ,\nmultiplies the value above. Scale the entity with the\ngizmo to size the effect in the world.");
					}
				}

				// Effect Name (cache key override)
				char nameBuf[256] = {};
				for (auto i = 0U; i < pc.effectName.size() && i < 255; i++) nameBuf[i] = pc.effectName[i];
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Cache Key");
				ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
				if (ImGui::InputText("##pc_name", nameBuf, sizeof(nameBuf), ImGuiInputTextFlags_EnterReturnsTrue))
					pc.effectName = nameBuf;
				ImGui::SetItemTooltip("Optional name the effect is cached under.\nLeave empty to use the file path (recommended).");

				// Handle (read-only)
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Handle");
				ImGui::TableSetColumnIndex(1);
				if (!pc.failedKey.empty())
					ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "failed to load");
				else
					ImGui::TextDisabled("%u%s", pc.handle, pc.spent ? " (spent)" : "");

				ImGui::EndTable();
			}

			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();

			// Editor preview. Effects run in the editor by default; the switch is
			// global and persisted in Editor Settings.
			bool preview = ParticleSystem::editorPreview();
			if (ImGui::Checkbox("Animate in editor##pc_preview", &preview))
				ParticleSystem::setEditorPreview(preview);
			ImGui::SetItemTooltip("Global. The default is set in Editor Settings.\nConsole: fx_editor_preview 0/1");

			ImGui::SameLine();
			if (ImGui::Button("Restart##pc_restart"))
				ParticleSystem::fire(entity);
			ImGui::SetItemTooltip("Play the effect again from the start\n(also retries a file that failed to load).");

			break;
		}
	case ENTITY_COMPONENT::CONSTRAINT:
		{
			if (!entity.hasComponent<ConstraintComponent>())
				return false;

			s_drawConstraintInspector(entity);
			break;
		}
	case ENTITY_COMPONENT::SIGN:
		{
			if (!entity.hasComponent<SignComponent>())
				return false;

			auto& sign = entity.getComponent<SignComponent>();
			bool changed = false;

			// ---- the text ------------------------------------------------
			// The component keeps one string per line (cereal's XML archive
			// normalises whitespace and would eat embedded newlines), so the
			// editor joins for display and splits back on every edit.
			{
				std::string joined;
				for (size_t i = 0; i < sign.lines.size(); ++i)
				{
					if (i) joined += "\n";
					joined += sign.lines[i];
				}

				char buf[1024];
				const size_t n = (std::min)(joined.size(), sizeof(buf) - 1);
				memcpy(buf, joined.c_str(), n);
				buf[n] = 0;

				if (ImGui::InputTextMultiline("Text", buf, sizeof(buf),
				        ImVec2(-1.0f, ImGui::GetTextLineHeight() * 6.0f)))
				{
					sign.lines.clear();
					std::string line;
					for (const char* c = buf; *c; ++c)
					{
						if (*c == '\n') { sign.lines.push_back(line); line.clear(); }
						else if (*c != '\r') { line += *c; }
					}
					sign.lines.push_back(line);
					changed = true;
				}
				ImGui::SetItemTooltip("What the sign says. One line per line.\n"
				                      "Rebuilt as glyph geometry on the next frame.");
			}

			ImGui::Spacing();

			// ---- font family and faces -----------------------------------
			{
				const std::string base = s_signFontBase(sign.font);
				std::vector<std::string>& fonts = s_signFontList();

				// Families only: a "_bold" sheet is reached through the Bold
				// checkbox, not by picking it out of the list as its own font.
				std::vector<const char*> items;
				std::vector<std::string> families;
				for (size_t i = 0; i < fonts.size(); ++i)
					if (s_signFontBase(fonts[i]) == fonts[i])
						families.push_back(fonts[i]);
				int current = 0;
				for (size_t i = 0; i < families.size(); ++i)
				{
					items.push_back(families[i].c_str());
					if (families[i] == base) current = static_cast<int>(i);
				}

				if (!items.empty() &&
				    ImGui::Combo("Font", &current, &items[0], static_cast<int>(items.size())))
				{
					sign.font = families[current];
					changed = true;
				}
				if (items.empty())
					ImGui::TextDisabled("No font sheets in content/texture/font/");
				ImGui::SetItemTooltip("Bitmap font sheet baked by Tools/make_bitmap_font.py.\n"
				                      "Bake a new family and press Rescan to see it here.");

				ImGui::SameLine();
				if (ImGui::SmallButton("Rescan"))
					s_signFontList(true);

				// Bold is greyed without a sheet because weight is never
				// synthesised -- smearing a bitmap glyph to fake it reads as a
				// rendering fault. Italic stays available either way: the
				// builder shears the regular face when there is no sheet, which
				// reads as italic rather than as a bug.
				const std::string family = s_signFontBase(sign.font);
				const bool hasBold   = s_signFaceExists(family, "_bold");
				const bool hasItalic = s_signFaceExists(family, "_italic");

				ImGui::BeginDisabled(!hasBold);
				if (ImGui::Checkbox("Bold", &sign.bold)) changed = true;
				ImGui::EndDisabled();
				ImGui::SetItemTooltip(hasBold
					? "Uses the %s_bold sheet."
					: "No %s_bold sheet baked. Bake one with\n"
					  "Tools/make_bitmap_font.py to enable this.", family.c_str());

				ImGui::SameLine();
				if (ImGui::Checkbox("Italic", &sign.italic)) changed = true;
				ImGui::SetItemTooltip(hasItalic
					? "Uses the %s_italic sheet."
					: "No %s_italic sheet baked, so the regular face is\n"
					  "sheared about 12 degrees instead. A real sheet is\n"
					  "cleaner: the shear resamples the bitmap.", family.c_str());

				// Which sheet the two checkboxes actually landed on. Worth
				// showing: "roboto + bold + italic" can resolve to any of four
				// sheets depending on what was baked, and a fallback is
				// otherwise invisible until someone looks closely at the text.
				bool synth = false;
				const std::string face =
					SignTextMesh::resolveFace(family, sign.bold, sign.italic, &synth);
				ImGui::SameLine();
				ImGui::TextDisabled("-> %s%s", face.c_str(), synth ? " + shear" : "");
				ImGui::SetItemTooltip("The sheet this resolves to, after falling back\n"
				                      "through whatever faces the family has baked.");
			}

			ImGui::Spacing();

			// ---- colour ---------------------------------------------------
			{
				float col[3] = { sign.color.r, sign.color.g, sign.color.b };
				if (ImGui::ColorEdit3("Ink", col))
				{
					sign.color.r = col[0]; sign.color.g = col[1]; sign.color.b = col[2];
					changed = true;
				}
				ImGui::SetItemTooltip("Colour of the lettering. The font sheet is white,\n"
				                      "so this is the only thing colouring the text.");

				// Read-only: stamped from the board's lightmap at bake time.
				// Shown because a sign that looks too dark in a baked room is
				// otherwise a mystery.
				float baked[3] = { sign.bakedTint.r, sign.bakedTint.g, sign.bakedTint.b };
				ImGui::BeginDisabled(true);
				ImGui::ColorEdit3("Baked Tint", baked, ImGuiColorEditFlags_NoInputs);
				ImGui::EndDisabled();
				ImGui::SameLine();
				ImGui::TextDisabled(sign.tintStamped ? "(from lightmap)" : "(not baked yet)");
				ImGui::SetItemTooltip("Multiplied into the ink so text does not float unlit in a\n"
				                      "baked room. Stamped by the lightmap bake, so it goes stale\n"
				                      "exactly like the lightmap: move the sign, re-bake.");
			}

			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();

			// ---- size, which is the whole point ---------------------------
			if (ImGui::SliderFloat("Cap Height", &sign.capHeight, 0.01f, 0.5f, "%.3f m"))
				changed = true;
			ImGui::SetItemTooltip("Height of a capital letter, in METRES.\n"
			                      "INDEPENDENT of the entity's scale: resize the board and\n"
			                      "the lettering stays exactly this tall. That is the point\n"
			                      "of the component.");
			ImGui::SameLine();
			ImGui::TextDisabled("%.0f mm", sign.capHeight * 1000.0f);

			{
				const char* aligns[] = { "Left", "Centre", "Right" };
				if (ImGui::Combo("Align", &sign.align, aligns, 3)) changed = true;
				ImGui::SetItemTooltip("How lines sit relative to each other, and which edge of\n"
				                      "the block the anchor pins: Left keeps the left edge put\n"
				                      "as the text grows, Centre keeps the middle put.\n"
				                      "Use Anchor U to move the block across the board.");
			}

			if (ImGui::SliderFloat("Line Spacing", &sign.lineSpacing, 0.5f, 3.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Multiples of the font sheet's own line height.");

			if (ImGui::SliderFloat("Tracking", &sign.tracking, -0.3f, 1.0f, "%.3f"))
				changed = true;
			ImGui::SetItemTooltip("Extra space between glyphs, as a fraction of cap height.\n"
			                      "Negative tightens.");

			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();

			// ---- placement on the face ------------------------------------
			if (ImGui::SliderFloat("Anchor U", &sign.anchorU, -1.0f, 1.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Across the face: 0 centre, -1 and +1 the edges.\n"
			                      "A FRACTION of the board, so it survives a resize.");

			if (ImGui::SliderFloat("Anchor V", &sign.anchorV, -1.0f, 1.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Up the face: 0 centre, -1 bottom, +1 top.\n"
			                      "A FRACTION of the board, so it survives a resize.");

			if (ImGui::SliderFloat("Surface Offset", &sign.surfaceOffset, 0.0f, 0.05f, "%.4f m"))
				changed = true;
			ImGui::SetItemTooltip("How far the text floats off the board, in metres.\n"
			                      "Scale-compensated, so it stays this far out on a big board.\n"
			                      "Raise it if the lettering shimmers against the surface.");

			{
				const char* axes[] = { "Auto (thinnest)", "X", "Y", "Z" };
				int axisIdx = sign.faceAxis + 1;   // -1 auto -> 0
				if (ImGui::Combo("Face Axis", &axisIdx, axes, 4))
				{
					sign.faceAxis = axisIdx - 1;
					changed = true;
				}
				ImGui::SetItemTooltip("Which axis is the board's normal. Auto picks the thinnest\n"
				                      "side of the bounding box, which is right for any plank or\n"
				                      "plate. Override it for a cube or an odd mesh.");
			}

			if (ImGui::Checkbox("Flip Face", &sign.flipFace)) changed = true;
			ImGui::SetItemTooltip("Put the text on the other side. A blank board is symmetric,\n"
			                      "so nothing in the mesh says which side is the front.");

			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();

			// ---- wrapping, sides, range -----------------------------------
			if (ImGui::Checkbox("Two Sided", &sign.twoSided)) changed = true;
			ImGui::SetItemTooltip("Mirrored copy of the text on the far face, so a hanging\n"
			                      "sign reads from both sides. Doubles the glyph count.");

			if (ImGui::SliderFloat("Max Width", &sign.maxWidth, 0.0f, 1.0f, "%.2f"))
				changed = true;
			ImGui::SetItemTooltip("Word wrap, as a fraction of the board's width; 0 never wraps.\n"
			                      "The one setting a resize reaches: the letters keep their size\n"
			                      "on a wider board, but more of them fit on a line, so the text\n"
			                      "reflows. A word too long to fit is broken mid-word.");
			ImGui::SameLine();
			ImGui::TextDisabled(sign.maxWidth > 0.0f ? "wrapping" : "off");

			if (ImGui::SliderFloat("Fade Distance", &sign.fadeDistance, 0.0f, 100.0f, "%.0f m"))
				changed = true;
			ImGui::SetItemTooltip("Hide the text past this range; 0 never hides. Small lettering\n"
			                      "is a few pixels of noise at distance. The board itself stays.");

			ImGui::Spacing();
			ImGui::Separator();
			ImGui::Spacing();
			ImGui::Text("Glyph node: %s", sign.textNode ? "built" : "none");

			// One flag for every field: a sign's mesh is a few hundred verts,
			// so rebuilding on a keystroke is cheaper than tracking which
			// fields need geometry and which only need a transform.
			if (changed)
				sign.dirty = true;

			break;
		}
	case ENTITY_COMPONENT::CLOTH:
		{
			if (!entity.hasComponent<ClothComponent>())
				return false;

			s_drawClothInspector(entity);
			break;
		}
	default:
		return false;
	}

	return true;
}

void EditorInterface::add_component(ENTITY_COMPONENT component, anax::Entity& entity)
{
	switch (component)
	{
	case ENTITY_COMPONENT::AUTOKILL:            entity.addComponent<AutoKillComponent>();          break;
	case ENTITY_COMPONENT::BILLBOARDSPRITE:     entity.addComponent<BillboardSpriteComponent>();   break;
	case ENTITY_COMPONENT::CAMERA:              entity.addComponent<CameraComponent>();            break;
	case ENTITY_COMPONENT::CHARACTERCONTROLLER: entity.addComponent<CCTComponent>();               break;
	case ENTITY_COMPONENT::DAMAGERECEIVER:      entity.addComponent<DamageReceiverComponent>();    break;
	case ENTITY_COMPONENT::DATA:                entity.addComponent<DataComponent>();              break;
	case ENTITY_COMPONENT::DEBUGMESH:           entity.addComponent<DebugMeshComponent>();         break;
	case ENTITY_COMPONENT::DEBUGSPRITE:         entity.addComponent<DebugSpriteComponent>();       break;
	case ENTITY_COMPONENT::DESCRIPTOR:          entity.addComponent<DescriptorComponent>();        break;
	case ENTITY_COMPONENT::INTERACTION:         entity.addComponent<InteractionComponent>();       break;
	case ENTITY_COMPONENT::ITEM:                entity.addComponent<ItemComponent>();              break;
	case ENTITY_COMPONENT::LIGHT:               entity.addComponent<LightComponent>();             break;
	case ENTITY_COMPONENT::LOGIC:               entity.addComponent<LogicComponent>();             break;
	case ENTITY_COMPONENT::MARKER:              entity.addComponent<MarkerComponent>();            break;
	case ENTITY_COMPONENT::MESH:                entity.addComponent<MeshComponent>();              break;
	case ENTITY_COMPONENT::NPC:                 entity.addComponent<NPCComponent>();               break;
	case ENTITY_COMPONENT::PHYSICS:             entity.addComponent<PhysicsComponent>();           break;
	case ENTITY_COMPONENT::RENDER:              entity.addComponent<RenderComponent>();            break;
	case ENTITY_COMPONENT::SCRIPT:              entity.addComponent<ScriptComponent>();            break;
	case ENTITY_COMPONENT::SOUND:               entity.addComponent<SoundComponent>();             break;
	case ENTITY_COMPONENT::SOUNDLISTENER:       entity.addComponent<SoundListenerComponent>();     break;
	case ENTITY_COMPONENT::TRANSFORM:           entity.addComponent<TransformComponent>();         break;
	case ENTITY_COMPONENT::TRIGGERZONE:         entity.addComponent<TriggerZoneComponent>();       break;
	case ENTITY_COMPONENT::DIALOG:              entity.addComponent<DialogComponent>();            break;
	case ENTITY_COMPONENT::TWEEN:               entity.addComponent<TweenComponent>();             break;
	case ENTITY_COMPONENT::NAVAGENT:            entity.addComponent<NavAgentComponent>();          break;
	case ENTITY_COMPONENT::WATER:               entity.addComponent<WaterComponent>();             break;
	case ENTITY_COMPONENT::PARTICLE:            entity.addComponent<ParticleComponent>();          break;
	case ENTITY_COMPONENT::BEHAVIOR:            entity.addComponent<BehaviorComponent>();          break;
	case ENTITY_COMPONENT::SKYBOX:              entity.addComponent<SkyboxComponent>();            break;
	case ENTITY_COMPONENT::CONSTRAINT:          entity.addComponent<ConstraintComponent>();        break;
	case ENTITY_COMPONENT::CLOTH:               entity.addComponent<ClothComponent>();             break;
	case ENTITY_COMPONENT::SIGN:                entity.addComponent<SignComponent>();              break;
	}
}

bool EditorInterface::has_component(ENTITY_COMPONENT component, anax::Entity& entity)
{
	switch (component)
	{
	case ENTITY_COMPONENT::AUTOKILL:            return entity.hasComponent<AutoKillComponent>();
	case ENTITY_COMPONENT::BILLBOARDSPRITE:     return entity.hasComponent<BillboardSpriteComponent>();
	case ENTITY_COMPONENT::CAMERA:              return entity.hasComponent<CameraComponent>();
	case ENTITY_COMPONENT::CHARACTERCONTROLLER: return entity.hasComponent<CCTComponent>();
	case ENTITY_COMPONENT::DAMAGERECEIVER:      return entity.hasComponent<DamageReceiverComponent>();
	case ENTITY_COMPONENT::DATA:                return entity.hasComponent<DataComponent>();
	case ENTITY_COMPONENT::DEBUGMESH:           return entity.hasComponent<DebugMeshComponent>();
	case ENTITY_COMPONENT::DEBUGSPRITE:         return entity.hasComponent<DebugSpriteComponent>();
	case ENTITY_COMPONENT::DESCRIPTOR:          return entity.hasComponent<DescriptorComponent>();
	case ENTITY_COMPONENT::INTERACTION:         return entity.hasComponent<InteractionComponent>();
	case ENTITY_COMPONENT::ITEM:                return entity.hasComponent<ItemComponent>();
	case ENTITY_COMPONENT::LIGHT:               return entity.hasComponent<LightComponent>();
	case ENTITY_COMPONENT::LOGIC:               return entity.hasComponent<LogicComponent>();
	case ENTITY_COMPONENT::MARKER:              return entity.hasComponent<MarkerComponent>();
	case ENTITY_COMPONENT::MESH:                return entity.hasComponent<MeshComponent>();
	case ENTITY_COMPONENT::NPC:                 return entity.hasComponent<NPCComponent>();
	case ENTITY_COMPONENT::PHYSICS:             return entity.hasComponent<PhysicsComponent>();
	case ENTITY_COMPONENT::RENDER:              return entity.hasComponent<RenderComponent>();
	case ENTITY_COMPONENT::SCRIPT:              return entity.hasComponent<ScriptComponent>();
	case ENTITY_COMPONENT::SOUND:               return entity.hasComponent<SoundComponent>();
	case ENTITY_COMPONENT::SOUNDLISTENER:       return entity.hasComponent<SoundListenerComponent>();
	case ENTITY_COMPONENT::TRANSFORM:           return entity.hasComponent<TransformComponent>();
	case ENTITY_COMPONENT::TRIGGERZONE:         return entity.hasComponent<TriggerZoneComponent>();
	case ENTITY_COMPONENT::DIALOG:              return entity.hasComponent<DialogComponent>();
	case ENTITY_COMPONENT::TWEEN:               return entity.hasComponent<TweenComponent>();
	case ENTITY_COMPONENT::NAVAGENT:            return entity.hasComponent<NavAgentComponent>();
	case ENTITY_COMPONENT::WATER:               return entity.hasComponent<WaterComponent>();
	case ENTITY_COMPONENT::PARTICLE:            return entity.hasComponent<ParticleComponent>();
	case ENTITY_COMPONENT::BEHAVIOR:            return entity.hasComponent<BehaviorComponent>();
	case ENTITY_COMPONENT::SKYBOX:              return entity.hasComponent<SkyboxComponent>();
	case ENTITY_COMPONENT::CONSTRAINT:          return entity.hasComponent<ConstraintComponent>();
	case ENTITY_COMPONENT::CLOTH:               return entity.hasComponent<ClothComponent>();
	case ENTITY_COMPONENT::SIGN:                return entity.hasComponent<SignComponent>();
	default:                                    return false;
	}
}
