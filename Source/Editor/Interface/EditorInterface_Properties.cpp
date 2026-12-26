#include "EditorInterface.h"
#include "EditorInterface_Internal.h"

#include "Editor/EditorState.h"
#include "Engine/Resource/FilePaths.h"
#include "Utility/Utility.h"

#include <IMGUI/imgui.h>
#include "Engine/Interface/ImGuiExtensions.h"

#include "Engine/Engine.h"
#include "Game/Components.h"

#include "Engine/Navigation/NavigationManager.h"
#include "Engine/Renderer/ClusteredLightManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Renderer/Lightmapper/LightmapBaker.h"
#include "Engine/Prop/PropManager.h"

#include <memory>
#include <string>
#include <sstream>

void EditorInterface::draw_window_prop_ent(bool display_override)
{
	if (display_override) { m_windowData.draw_window_prop_ent = true; }

	if (!m_windowData.draw_window_prop_ent) { return; }

	std::string label = "Entity Properties";

	/*if (g_sceneInteractor.isPropSelected())
	{
		label = "Prop Properties";
	}
	else
	{
		switch (static_cast<SELECTED_OBJECT_TYPE>(g_currentSelectedObjectType))
		{
		case SELECTED_OBJECT_TYPE::NONE:
			label = "Properties";
			break;
		case SELECTED_OBJECT_TYPE::ENTITY:
			label = "Entity Properties";
			break;
		case SELECTED_OBJECT_TYPE::MESH:
			label = "Mesh Properties";
			break;
		case SELECTED_OBJECT_TYPE::PREFAB:
			label = "Prefab Properties";
			break;
		default:
			label = "Properties";
			break;
		}
	}*/

	// No close button: it closes only when Brush or Constraint is selected
	// instead (showExclusivePanel), so one of the three is always open.
	if (ImGui::Begin(label.c_str(), nullptr))
	{
		// PROP
		if (g_sceneInteractor.isPropSelected() && PropManager::Get())
		{
			const uint32_t selectedId = g_sceneInteractor.getSelectedProp();
			StaticProp* prop = PropManager::Get()->getProp(selectedId);

			if (prop)
			{
				ImGui::TextDisabled("ID %u", prop->id);
				ImGui::Spacing();

				// Shared axis-color helper (X=red, Y=green, Z=blue)
				const ImVec4 ax[3][3] = {
					{ {0.40f,0.08f,0.08f,1.0f}, {0.55f,0.12f,0.12f,1.0f}, {0.65f,0.15f,0.15f,1.0f} },
					{ {0.08f,0.35f,0.08f,1.0f}, {0.12f,0.48f,0.12f,1.0f}, {0.15f,0.58f,0.15f,1.0f} },
					{ {0.08f,0.15f,0.45f,1.0f}, {0.12f,0.22f,0.60f,1.0f}, {0.15f,0.28f,0.72f,1.0f} },
				};
				auto xyzDrag = [&](const char** ids, float v[], float speed) -> bool {
					float fw = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * 2.0f) / 3.0f;
					bool ch = false;
					for (int i = 0; i < 3; ++i) {
						if (i > 0) ImGui::SameLine();
						ImGui::PushStyleColor(ImGuiCol_FrameBg,        ax[i][0]);
						ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ax[i][1]);
						ImGui::PushStyleColor(ImGuiCol_FrameBgActive,  ax[i][2]);
						ImGui::SetNextItemWidth(fw);
						ch |= ImGui::DragFloat(ids[i], &v[i], speed, 0.0f, 0.0f, "%.3f");
						ImGui::PopStyleColor(3);
					}
					return ch;
				};

				// --- Mesh ---
				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (ImGui::CollapsingHeader("Mesh"))
				{
					static char meshBuf[256];
					strncpy_s(meshBuf, prop->mesh.c_str(), sizeof(meshBuf) - 1);
					if (ImGui::BeginTable("##pp_mesh", 2, ImGuiTableFlags_SizingFixedFit))
					{
						ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 80.0f);
						ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);
						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Path");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						if (ImGui::InputText("##propmesh", meshBuf, sizeof(meshBuf), ImGuiInputTextFlags_EnterReturnsTrue))
						{
							StaticProp copy = *prop;
							copy.mesh = meshBuf;
							PropManager::Get()->removeProp(selectedId);
							uint32_t newId = PropManager::Get()->addProp(copy);
							g_sceneInteractor.setSelectedProp(newId);
						}
						ImGui::EndTable();
					}
				}

				// --- Transform ---
				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (ImGui::CollapsingHeader("Transform"))
				{
					float pos[3] = { prop->position.X, prop->position.Y, prop->position.Z };
					float rot[3] = { prop->rotation.X, prop->rotation.Y, prop->rotation.Z };
					float scl[3] = { prop->scale.X,    prop->scale.Y,    prop->scale.Z    };
					bool changed = false;

					const char* pos_ids[] = { "##ppX", "##ppY", "##ppZ" };
					const char* rot_ids[] = { "##prX", "##prY", "##prZ" };
					const char* scl_ids[] = { "##psX", "##psY", "##psZ" };

					if (ImGui::BeginTable("##pp_xform", 2, ImGuiTableFlags_SizingFixedFit))
					{
						ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 80.0f);
						ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Position");
						ImGui::TableSetColumnIndex(1); if (xyzDrag(pos_ids, pos, 0.1f))  changed = true;

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Rotation");
						ImGui::TableSetColumnIndex(1); if (xyzDrag(rot_ids, rot, 0.5f))  changed = true;

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Scale");
						ImGui::TableSetColumnIndex(1); if (xyzDrag(scl_ids, scl, 0.01f)) changed = true;

						ImGui::EndTable();
					}

					if (changed)
					{
						prop->position = { pos[0], pos[1], pos[2] };
						prop->rotation = { rot[0], rot[1], rot[2] };
						prop->scale    = { scl[0], scl[1], scl[2] };
						PropManager::Get()->applyTransform(selectedId);
					}
				}

				// --- Rendering ---
				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (ImGui::CollapsingHeader("Rendering"))
				{
					static const char* shaderNames[] = { "phong_perpixel", "foliage", "grass", "phong_perpixel_transparent" };
					static const int   shaderCount   = 4;
					int currentShader = 0;
					for (int s = 0; s < shaderCount; s++)
						if (prop->defaultShader == shaderNames[s]) { currentShader = s; break; }

					if (ImGui::BeginTable("##pp_render", 2, ImGuiTableFlags_SizingFixedFit))
					{
						ImGui::TableSetupColumn("##lbl", ImGuiTableColumnFlags_WidthFixed, 80.0f);
						ImGui::TableSetupColumn("##val", ImGuiTableColumnFlags_WidthStretch);

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Shader");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						if (ImGui::Combo("##propShader", &currentShader, shaderNames, shaderCount))
						{
							prop->defaultShader = shaderNames[currentShader];
							PropManager::Get()->applyShaders(selectedId);
						}
						ImGui::SetItemTooltip("Shader used to draw this prop. 'foliage'/'grass' add wind sway;\n'phong_perpixel_transparent' enables glass/fresnel settings.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Cull Dist.");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						if (ImGui::InputFloat("##propCull", &prop->cullDistance, 0.0f, 0.0f, "%.1f"))
							if (prop->cullDistance < 0.0f) prop->cullDistance = 0.0f;
						ImGui::SetItemTooltip("Camera distance beyond which the prop is hidden - keeps dense\nvegetation/detail cheap in the distance.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Vegetation");
						ImGui::TableSetColumnIndex(1);
						if (ImGui::Checkbox("##propVeg", &prop->isVegetation))
							PropManager::Get()->applyShaders(selectedId);
						ImGui::SetItemTooltip("Treat as vegetation: gets the swaying foliage shader\nand distance-based hide/show handled by the prop manager.");

						// An animated prop cannot be lightmapped: the baker reads vertex
						// buffers straight and would rebuild the mesh without its
						// skeleton. The bake skips it either way, so the toggle is
						// shown greyed rather than silently ignored.
						const bool propAnimated = LightmapBaker::meshIsAnimated(prop->trimesh);

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Rcv Lightmap");
						ImGui::TableSetColumnIndex(1);
						ImGui::BeginDisabled(propAnimated);
						ImGui::Checkbox("##propRlm", &prop->receivesLightmap);
						ImGui::EndDisabled();
						if (propAnimated)
							ImGui::SetItemTooltip("Unavailable: this prop's mesh is animated. Baked lighting is static,\nso animated props are skipped by the bake and lit dynamically instead.");
						else
							ImGui::SetItemTooltip("Apply baked lightmap lighting to this prop when lightmaps are baked.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Cast Shadows");
						ImGui::TableSetColumnIndex(1);
						ImGui::Checkbox("##propCs", &prop->castShadows);
						if (propAnimated)
							ImGui::SetItemTooltip("Real-time shadow casting. Animated props never contribute to the\nlightmap bake's occluders, whatever this is set to.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Collision");
						ImGui::TableSetColumnIndex(1);
						bool hc = prop->hasCollision;
						if (ImGui::Checkbox("##propHc", &hc))
						{
							prop->hasCollision = hc;
							PropManager::Get()->applyCollision(selectedId);
						}
						if (prop->hasCollision)
						{
							ImGui::SameLine();
							bool ucc = prop->useConvexCollision;
							if (ImGui::Checkbox("Convex##propUcc", &ucc))
							{
								prop->useConvexCollision = ucc;
								PropManager::Get()->applyCollision(selectedId);
							}
							ImGui::SetItemTooltip("Use a simplified convex hull instead of exact triangle collision -\nmuch cheaper; fine for solid chunky objects, wrong for hollow ones.");
						}

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Roughness");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						if (ImGui::DragFloat("##propRoughness", &prop->roughness, 1.0f, 0.0f, 128.0f))
							for (auto i = 0; i < prop->node->getMaterialCount(); i++)
								prop->node->getMaterial(i).Shininess = prop->roughness;
						ImGui::SetItemTooltip("Specular glossiness: 0 = matte, 128 = tight sharp highlight.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Emissive");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						if (ImGui::DragFloat("##propEmissive", &prop->emissive, 0.05f, 0.0f, 1.0f))
							for (auto i = 0; i < prop->node->getMaterialCount(); i++)
								prop->node->getMaterial(i).SpecularColor.setAlpha(
									static_cast<irr::u32>(prop->emissive * 255.0f));
						ImGui::SetItemTooltip("Self-illumination amount (0-1): the surface glows regardless of scene lighting.");

						// Tiling is params[0..1]; the shader reads 0 as 1.0 (untiled),
						// so display 1.0 rather than a confusing 0.00 on untouched props.
						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("UV Tiling");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						float uvTiling[2] = {
							prop->materialTypeParams[0] != 0.0f ? prop->materialTypeParams[0] : 1.0f,
							prop->materialTypeParams[1] != 0.0f ? prop->materialTypeParams[1] : 1.0f };
						bool propTilingChanged = ImGui::DragFloat2("##propUVTiling", uvTiling, 0.1f, -64.0f, 64.0f, "%.2f");
						ImGui::SetItemTooltip("How many times the texture repeats across the surface (1 = unchanged mapping).");
						if (propTilingChanged)
						{
							prop->materialTypeParams[0] = uvTiling[0];
							prop->materialTypeParams[1] = uvTiling[1];
							for (auto i = 0; i < prop->node->getMaterialCount(); i++) {
								prop->node->getMaterial(i).MaterialTypeParams[0] = uvTiling[0];
								prop->node->getMaterial(i).MaterialTypeParams[1] = uvTiling[1];
							}
						}

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("UV Scroll");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						float uvScroll[2] = { prop->materialTypeParams[4], prop->materialTypeParams[5] };
						bool propScrollChanged = ImGui::DragFloat2("##propUVScroll", uvScroll, 0.01f, -5.0f, 5.0f, "%.2f");
						ImGui::SetItemTooltip("Constant texture scroll speed in UVs per second (clouds, waterfalls, conveyors).");
						if (propScrollChanged)
						{
							prop->materialTypeParams[4] = uvScroll[0];
							prop->materialTypeParams[5] = uvScroll[1];
							for (auto i = 0; i < prop->node->getMaterialCount(); i++) {
								prop->node->getMaterial(i).MaterialTypeParams[4] = uvScroll[0];
								prop->node->getMaterial(i).MaterialTypeParams[5] = uvScroll[1];
							}
						}

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Warp Amp");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						if (ImGui::DragFloat("##propUVWarpAmp", &prop->materialTypeParams[6], 0.005f, 0.0f, 0.5f, "%.3f"))
							for (auto i = 0; i < prop->node->getMaterialCount(); i++)
								prop->node->getMaterial(i).MaterialTypeParams[6] = prop->materialTypeParams[6];
						ImGui::SetItemTooltip("Strength of the sine-wave UV wobble (heat haze, underwater shimmer). 0 = off.");

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Warp Speed");
						ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
						if (ImGui::DragFloat("##propUVWarpSpd", &prop->materialTypeParams[7], 0.1f, 0.0f, 20.0f, "%.1f"))
							for (auto i = 0; i < prop->node->getMaterialCount(); i++)
								prop->node->getMaterial(i).MaterialTypeParams[7] = prop->materialTypeParams[7];
						ImGui::SetItemTooltip("How fast the UV wobble oscillates.");

						ImGui::EndTable();
					}
				}

				// --- Animation ---
				// Only a handful of props carry a clip, so the whole section is
				// hidden unless the mesh actually animates (same test the bake
				// uses to skip them). Nothing here applies to a one-frame mesh.
				if (LightmapBaker::meshIsAnimated(prop->trimesh))
				{
					ImGui::SetNextItemOpen(true, ImGuiCond_Once);
					if (ImGui::CollapsingHeader("Animation"))
					{
						const float meshRate   = prop->trimesh ? prop->trimesh->getAnimationSpeed() : 0.0f;
						const int   frameCount = prop->trimesh ? static_cast<int>(prop->trimesh->getFrameCount()) : 0;

						if (ImGui::BeginTable("##pp_anim", 2, ImGuiTableFlags_SizingFixedFit))
						{
							ImGui::TableSetupColumn("##albl", ImGuiTableColumnFlags_WidthFixed, 80.0f);
							ImGui::TableSetupColumn("##aval", ImGuiTableColumnFlags_WidthStretch);

							ImGui::TableNextRow();
							ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Mesh Rate");
							ImGui::TableSetColumnIndex(1);
							ImGui::TextDisabled("%.1f fps, %d frames", meshRate, frameCount);
							ImGui::SetItemTooltip("The rate and length stored in the mesh file itself - what this prop\nplays at when the override below is 0.");

							ImGui::TableNextRow();
							ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("FPS");
							ImGui::TableSetColumnIndex(1);
							float resetW = ImGui::CalcTextSize("Reset").x + ImGui::GetStyle().FramePadding.x * 2.0f;
							ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - resetW - ImGui::GetStyle().ItemSpacing.x);
							if (ImGui::DragFloat("##propAnimFps", &prop->animationFPS, 0.25f, -240.0f, 240.0f, "%.2f"))
								PropManager::Get()->applyAnimation(selectedId);
							ImGui::SetItemTooltip("Playback rate for this prop's clip, in frames per second.\n0 = use the mesh file's own rate; negative plays it backwards.");
							ImGui::SameLine();
							if (ImGui::Button("Reset##propAnimFpsReset"))
							{
								prop->animationFPS = 0.0f;
								PropManager::Get()->applyAnimation(selectedId);
							}
							ImGui::SetItemTooltip("Back to the mesh file's own rate.");

							ImGui::TableNextRow();
							ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Effective");
							ImGui::TableSetColumnIndex(1);
							ImGui::TextDisabled("%.2f fps%s", prop->animationFPS != 0.0f ? prop->animationFPS : meshRate,
							                    prop->animationFPS != 0.0f ? " (override)" : " (mesh default)");

							ImGui::EndTable();
						}
					}
				}

				// --- Textures ---
				if (ImGui::CollapsingHeader("Textures"))
				{
					while (prop->textures.size() < 2)
						prop->textures.emplace_back("");

					auto* driver = RenderManager::Get()->driver();
					static char texBuf0[256], texBuf1[256];
					strncpy_s(texBuf0, prop->textures[0].c_str(), sizeof(texBuf0) - 1);
					strncpy_s(texBuf1, prop->textures[1].c_str(), sizeof(texBuf1) - 1);

					if (ImGui::BeginTable("##pp_tex", 2, ImGuiTableFlags_SizingFixedFit))
					{
						ImGui::TableSetupColumn("##tlbl", ImGuiTableColumnFlags_WidthFixed, 80.0f);
						ImGui::TableSetupColumn("##tval", ImGuiTableColumnFlags_WidthStretch);

						float btnW = ImGui::CalcTextSize("...").x + ImGui::GetStyle().FramePadding.x * 2.0f;

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Diffuse");
						ImGui::TableSetColumnIndex(1);
						ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - btnW - ImGui::GetStyle().ItemSpacing.x);
						if (ImGui::InputText("##propTex0", texBuf0, sizeof(texBuf0), ImGuiInputTextFlags_EnterReturnsTrue))
						{
							prop->textures[0] = texBuf0;
							prop->node->setMaterialTexture(0, driver->getTexture(texBuf0));
						}
						ImGui::SameLine();
						if (ImGui::Button("...##propTex0btn"))
							show_window_texture_browser("prop_diffuse");
						if (g_textureBrowserRequestID == "prop_diffuse" && g_currentSelectedTexture != "null")
						{
							prop->textures[0] = g_currentSelectedTexture;
							strncpy_s(texBuf0, g_currentSelectedTexture.c_str(), sizeof(texBuf0) - 1);
							prop->node->setMaterialTexture(0, driver->getTexture(g_currentSelectedTexture.c_str()));
							g_currentSelectedTexture = "null";
							g_textureBrowserRequestID.clear();
						}

						ImGui::TableNextRow();
						ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Normal Map");
						ImGui::TableSetColumnIndex(1);
						ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - btnW - ImGui::GetStyle().ItemSpacing.x);
						if (ImGui::InputText("##propTex1", texBuf1, sizeof(texBuf1), ImGuiInputTextFlags_EnterReturnsTrue))
						{
							prop->textures[1] = texBuf1;
							prop->node->setMaterialTexture(1, driver->getTexture(texBuf1));
						}
						ImGui::SameLine();
						if (ImGui::Button("...##propTex1btn"))
							show_window_texture_browser("prop_normal");
						if (g_textureBrowserRequestID == "prop_normal" && g_currentSelectedTexture != "null")
						{
							prop->textures[1] = g_currentSelectedTexture;
							strncpy_s(texBuf1, g_currentSelectedTexture.c_str(), sizeof(texBuf1) - 1);
							prop->node->setMaterialTexture(1, driver->getTexture(g_currentSelectedTexture.c_str()));
							g_currentSelectedTexture = "null";
							g_textureBrowserRequestID.clear();
						}

						ImGui::EndTable();
					}
				}

				// --- Fresnel / Glass ---
				if (prop->defaultShader == "phong_perpixel_transparent")
				{
					ImGui::SetNextItemOpen(true, ImGuiCond_Once);
					if (ImGui::CollapsingHeader("Fresnel / Glass"))
					{
						if (ImGui::BeginTable("##pp_glass", 2, ImGuiTableFlags_SizingFixedFit))
						{
							ImGui::TableSetupColumn("##glbl", ImGuiTableColumnFlags_WidthFixed, 100.0f);
							ImGui::TableSetupColumn("##gval", ImGuiTableColumnFlags_WidthStretch);

							ImGui::TableNextRow();
							ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Transparency");
							ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
							if (ImGui::DragFloat("##propGlassTrans", &prop->crystalTransparency, 0.01f, 0.0f, 1.0f, "%.2f"))
								for (auto i = 0; i < prop->node->getMaterialCount(); i++)
									prop->node->getMaterial(i).DiffuseColor.setAlpha(
										static_cast<irr::u32>(prop->crystalTransparency * 255.0f));
							ImGui::SetItemTooltip("Base opacity of the glass (0 = invisible, 1 = solid).");

							ImGui::TableNextRow();
							ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Fresnel Glow");
							ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
							if (ImGui::DragFloat("##propGlassGlow", &prop->crystalGlow, 0.01f, 0.0f, 5.0f, "%.2f"))
								for (auto i = 0; i < prop->node->getMaterialCount(); i++)
									prop->node->getMaterial(i).MaterialTypeParams[2] = prop->crystalGlow;
							ImGui::SetItemTooltip("Strength of the rim glow on silhouette edges (fresnel effect).");

							ImGui::TableNextRow();
							ImGui::TableSetColumnIndex(0); ImGui::TextUnformatted("Fresnel Power");
							ImGui::TableSetColumnIndex(1); ImGui::SetNextItemWidth(-1);
							if (ImGui::DragFloat("##propGlassPower", &prop->crystalShimmer, 0.1f, 0.5f, 20.0f, "%.1f"))
								for (auto i = 0; i < prop->node->getMaterialCount(); i++)
									prop->node->getMaterial(i).MaterialTypeParams[3] = prop->crystalShimmer;
							ImGui::SetItemTooltip("Fresnel exponent - higher confines the glow to grazing angles/edges.");

							ImGui::EndTable();
						}
					}
				}

				// --- Buffer Overrides ---
				if (ImGui::CollapsingHeader("Buffer Overrides"))
				{
					for (int i = 0; i < static_cast<int>(prop->bufferShaderOverrides.size()); i++)
					{
						auto& ovr = prop->bufferShaderOverrides[i];
						ImGui::PushID(i);

						int bufIdx = static_cast<int>(ovr.bufferIndex);
						static char ovrBuf[64];
						strncpy_s(ovrBuf, ovr.shaderName.c_str(), sizeof(ovrBuf) - 1);

						ImGui::PushItemWidth(50);
						if (ImGui::InputInt("##bufIdx", &bufIdx)) ovr.bufferIndex = static_cast<uint32_t>(bufIdx);
						ImGui::PopItemWidth();
						ImGui::SameLine();
						ImGui::PushItemWidth(120);
						if (ImGui::InputText("##ovrShader", ovrBuf, sizeof(ovrBuf), ImGuiInputTextFlags_EnterReturnsTrue))
						{
							ovr.shaderName = ovrBuf;
							PropManager::Get()->applyShaders(selectedId);
						}
						ImGui::PopItemWidth();
						ImGui::SameLine();
						if (ImGui::SmallButton("X"))
						{
							prop->bufferShaderOverrides.erase(prop->bufferShaderOverrides.begin() + i);
							PropManager::Get()->applyShaders(selectedId);
							ImGui::PopID();
							break;
						}
						ImGui::PopID();
					}
					if (ImGui::SmallButton("+ Add Override"))
						prop->bufferShaderOverrides.push_back({ 0, "phong_perpixel" });
					ImGui::SetItemTooltip("Draw one mesh buffer with a different shader than the rest\n(e.g. glass windows on an otherwise opaque building mesh).");
				}

				// --- Scripts ---
				// The prop's own instance list, not a ScriptComponent: props are
				// not ECS entities. Hooks are dispatched by ScriptSystem with
				// propHandleFromId(prop->id), so that is what teardown and the
				// prop:: bindings expect here too.
				if (ImGui::CollapsingHeader("Scripts"))
				{
					draw_script_list(prop->scripts,
						static_cast<int>(propHandleFromId(prop->id)));

					ImGui::Spacing();
					ImGui::TextDisabled("Hooks: init, update, destroy, onInteraction.");
					ImGui::SetItemTooltip(
						"Prop scripts run in game mode only. Their id argument is a PROP\n"
						"handle, not an entity id: prefer the prop:: functions with it\n"
						"(prop::position, prop::rotate, prop::emissive, ...).\n"
						"transform:: is forwarded to the prop, so a movement script written\n"
						"for entities (object/rotator, bobber, sway, ...) can be attached as\n"
						"it is. entity:: and light:: cannot act on a prop and log once,\n"
						"naming it. vars:: works as it does on an entity.");
				}

				// --- Delete ---
				ImGui::Spacing();
				ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.45f, 0.10f, 0.10f, 1.0f));
				ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.60f, 0.15f, 0.15f, 1.0f));
				if (ImGui::Button("Delete Prop", ImVec2(-1.0f, 0.0f)))
				{
					ImGui::PopStyleColor(2);
					PropManager::Get()->removeProp(selectedId);
					g_sceneInteractor.clearSelectedProp();
				}
				else ImGui::PopStyleColor(2);
			}
			else
			{
				ImGui::Text("No valid prop selected.");
			}
		}
		else
		{
		// MESH
		/*if (g_currentSelectedObjectType == static_cast<unsigned int>(SELECTED_OBJECT_TYPE::MESH) && g_currentMesh < _entity_null_value) {
		    auto mesh = WorldManager::Get()->getStaticMeshNode(g_currentMesh);

		    float fl3_pos[3];
		    mesh->getPosition().getAs3Values(fl3_pos);
		    if (ImGui::InputFloat3("Positon", fl3_pos, "%.2f")) {
		        mesh->setPosition(irr::core::vector3df(fl3_pos[0], fl3_pos[1], fl3_pos[2]));
		        WorldManager::Get()->renderSystem()->forceTransformUpdate();
		    }
		    float fl3_rot[3];
		    mesh->getRotation().getAs3Values(fl3_rot);
		    if (ImGui::InputFloat3("Rotation", fl3_rot, "%.2f")) {
		        mesh->setRotation(irr::core::vector3df(fl3_rot[0], fl3_rot[1], fl3_rot[2]));
		        WorldManager::Get()->renderSystem()->forceTransformUpdate();
		    }
		    float fl3_scl[3];
		    mesh->getScale().getAs3Values(fl3_scl);
		    if (ImGui::InputFloat3("Scale", fl3_scl, "%.2f")) {
		        mesh->setScale(irr::core::vector3df(fl3_scl[0], fl3_scl[1], fl3_scl[2]));
		        WorldManager::Get()->renderSystem()->forceTransformUpdate();
		    }
		}*/

		// ENTITY
		if (g_currentSelectedObjectType == static_cast<unsigned int>(SELECTED_OBJECT_TYPE::ENTITY) && g_currentEntity <
			_entity_null_value)
		{
			auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(g_currentEntity);

			if (entity.isValid())
			{
				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<DescriptorComponent>() && ImGui::CollapsingHeader("Descriptor"))
				{
					draw_component_properties(ENTITY_COMPONENT::DESCRIPTOR, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<TransformComponent>() && ImGui::CollapsingHeader("Transform"))
				{
					draw_component_properties(ENTITY_COMPONENT::TRANSFORM, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<DataComponent>() && ImGui::CollapsingHeader("Data"))
				{
					draw_component_properties(ENTITY_COMPONENT::DATA, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<RenderComponent>() && ImGui::CollapsingHeader("Render"))
				{
					draw_component_properties(ENTITY_COMPONENT::RENDER, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<MeshComponent>() && ImGui::CollapsingHeader("Mesh"))
				{
					draw_component_properties(ENTITY_COMPONENT::MESH, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<CameraComponent>() && ImGui::CollapsingHeader("Camera"))
				{
					draw_component_properties(ENTITY_COMPONENT::CAMERA, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<LightComponent>() && ImGui::CollapsingHeader("Light"))
				{
					draw_component_properties(ENTITY_COMPONENT::LIGHT, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<PhysicsComponent>() && ImGui::CollapsingHeader("Physics"))
				{
					draw_component_properties(ENTITY_COMPONENT::PHYSICS, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<CCTComponent>() && ImGui::CollapsingHeader("CCT"))
				{
					draw_component_properties(ENTITY_COMPONENT::CHARACTERCONTROLLER, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<BillboardSpriteComponent>() && ImGui::CollapsingHeader("Billboard Sprite"))
				{
					draw_component_properties(ENTITY_COMPONENT::BILLBOARDSPRITE, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<DebugSpriteComponent>() && ImGui::CollapsingHeader("DebugSprite"))
				{
					draw_component_properties(ENTITY_COMPONENT::DEBUGSPRITE, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<DebugMeshComponent>() && ImGui::CollapsingHeader("DebugMesh"))
				{
					draw_component_properties(ENTITY_COMPONENT::DEBUGMESH, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<ScriptComponent>() && ImGui::CollapsingHeader("Script"))
				{
					draw_component_properties(ENTITY_COMPONENT::SCRIPT, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<LogicComponent>() && ImGui::CollapsingHeader("Logic Event"))
				{
					draw_component_properties(ENTITY_COMPONENT::LOGIC, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<SoundComponent>() && ImGui::CollapsingHeader("Sound"))
				{
					draw_component_properties(ENTITY_COMPONENT::SOUND, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<ParticleComponent>() && ImGui::CollapsingHeader("Particle Effect"))
				{
					draw_component_properties(ENTITY_COMPONENT::PARTICLE, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<MarkerComponent>() && ImGui::CollapsingHeader("Marker"))
				{
					draw_component_properties(ENTITY_COMPONENT::MARKER, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<SkyboxComponent>() && ImGui::CollapsingHeader("Skybox"))
				{
					draw_component_properties(ENTITY_COMPONENT::SKYBOX, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<TriggerZoneComponent>() && ImGui::CollapsingHeader("Trigger Zone"))
				{
					draw_component_properties(ENTITY_COMPONENT::TRIGGERZONE, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<NPCComponent>() && ImGui::CollapsingHeader("NPC"))
				{
					draw_component_properties(ENTITY_COMPONENT::NPC, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<AutoKillComponent>() && ImGui::CollapsingHeader("Auto Kill"))
				{
					draw_component_properties(ENTITY_COMPONENT::AUTOKILL, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<DamageReceiverComponent>() && ImGui::CollapsingHeader("Damage Receiver"))
				{
					draw_component_properties(ENTITY_COMPONENT::DAMAGERECEIVER, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<ItemComponent>() && ImGui::CollapsingHeader("Item"))
				{
					draw_component_properties(ENTITY_COMPONENT::ITEM, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<SoundListenerComponent>() && ImGui::CollapsingHeader("Sound Listener"))
				{
					draw_component_properties(ENTITY_COMPONENT::SOUNDLISTENER, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<DialogComponent>() && ImGui::CollapsingHeader("Dialog"))
				{
					draw_component_properties(ENTITY_COMPONENT::DIALOG, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<TweenComponent>() && ImGui::CollapsingHeader("Tween"))
				{
					draw_component_properties(ENTITY_COMPONENT::TWEEN, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<NavAgentComponent>() && ImGui::CollapsingHeader("Nav Agent"))
				{
					draw_component_properties(ENTITY_COMPONENT::NAVAGENT, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<WaterComponent>() && ImGui::CollapsingHeader("Water"))
				{
					draw_component_properties(ENTITY_COMPONENT::WATER, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<BehaviorComponent>() && ImGui::CollapsingHeader("Behavior"))
				{
					draw_component_properties(ENTITY_COMPONENT::BEHAVIOR, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<ConstraintComponent>() && ImGui::CollapsingHeader("Constraint"))
				{
					draw_component_properties(ENTITY_COMPONENT::CONSTRAINT, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<ClothComponent>() && ImGui::CollapsingHeader("Cloth"))
				{
					draw_component_properties(ENTITY_COMPONENT::CLOTH, entity);
				}

				ImGui::SetNextItemOpen(true, ImGuiCond_Once);
				if (entity.hasComponent<SignComponent>() && ImGui::CollapsingHeader("Sign"))
				{
					draw_component_properties(ENTITY_COMPONENT::SIGN, entity);
				}

				// "What's holding this crate?" without F8: constraint entities
				// that name this body.
				if (entity.hasComponent<PhysicsComponent>())
					drawConstraintsOnBody(entity);

				ImGui::Separator();

				if (ImGui::Button("Add Component..."))
				{
					m_windowData.draw_window_add_component = true;
				}
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("Opens tool to add a component to the selected entity.\n\nCAREFUL! Still contains bugs that may crash the editor.");
			}
			else
			{
				ImGui::Text("No valid entity selected");
			}
		}
		else
		{
			ImGui::Text("No Valid Entity Selected!");
		}
		} // end else (not prop)
	}
	ImGui::End();
}

namespace
{
	// The Scene Properties sliders drive the renderer live. This is what they
	// held when the window opened, so Cancel can put it all back.
	struct SceneLiveSettings
	{
		irr::video::SColorf ambient;
		float bloomThreshold = 0, bloomStrength = 0, exposure = 0, whitePoint = 0, sharpen = 0;
		bool  pixelate = false;       float pixelSize = 0;
		float fogColor[3] = {}, fogDensity = 0, fogStart = 0;
		int   fogTarget = 0;
		bool  colorGrade = false;     float saturation = 0, brightness = 0, tint[3] = {};
		bool  posterize = false;      float posterizeLevels = 0, posterizeStrength = 0;
		bool  filmGrain = false;      float filmGrainStrength = 0;
		bool  clustered = false;
		bool  ssao = false;           float ssaoRadius = 0, ssaoIntensity = 0;
		bool  softParticles = false;  float softDistance = 0;

		// Not on the sliders, but Reset forces these on (auto exposure off),
		// so Cancel after a Reset must put them back too.
		static constexpr const char* k_resetPasses[] = {
			"fxaa", "bloom_bright", "bloom_blur_h", "bloom_blur_v", "bloom_composite", "tonemap", "sharpen" };
		bool passEnabled[7] = {};
		bool autoExposure = false;

		void capture(bool softParticlesOn);
		void apply() const;
	};

	// The window's working copy; Save commits it. A pointer, built when the
	// window opens: SceneDescriptor's constructor reads RenderManager::Get(),
	// which is null during static initialisation (a global crashed at launch).
	std::unique_ptr<SceneDescriptor> s_sceneDesc;
	SceneLiveSettings s_sceneRevert;
	bool              s_scenePropsWasOpen = false;

	// The soft particle toggle has no getter that tracks it (RenderManager
	// only knows the startup value), so the window keeps the state itself.
	bool s_softParticles     = true;
	bool s_softParticlesInit = false;

	void SceneLiveSettings::capture(bool softParticlesOn)
	{
		auto* rm = RenderManager::Get();
		ambient        = rm->sceneManager()->getAmbientLight();
		bloomThreshold = rm->bloomBrightCallback()->threshold;
		bloomStrength  = rm->bloomCompositeCallback()->strength;
		exposure       = rm->tonemapCallback()->exposure;
		whitePoint     = rm->tonemapCallback()->whitePoint;
		sharpen        = rm->sharpenCallback()->strength;
		pixelate       = rm->isPixelateEnabled();
		pixelSize      = rm->pixelateCallback()->pixelSize;

		auto* cb = rm->mainShaderCallback();
		for (int i = 0; i < 3; ++i) fogColor[i] = cb->fogColor[i];
		fogDensity = cb->fogDensity;
		fogStart   = cb->fogStart;
		fogTarget  = cb->fogTarget;

		colorGrade = rm->isColorGradeEnabled();
		saturation = rm->colorGradeCallback()->saturation;
		brightness = rm->colorGradeCallback()->brightness;
		for (int i = 0; i < 3; ++i) tint[i] = rm->colorGradeCallback()->colorTint[i];

		posterize         = rm->isPosterizeEnabled();
		posterizeLevels   = rm->posterizeCallback()->levels;
		posterizeStrength = rm->posterizeCallback()->strength;
		filmGrain         = rm->isFilmGrainEnabled();
		filmGrainStrength = rm->filmGrainCallback()->strength;

		if (auto* clm = rm->clusteredLights())
			clustered = clm->isEnabled();

		ssao = rm->isSSAOEnabled();
		if (auto* s = rm->ssaoGenCallback())
		{
			ssaoRadius    = s->radius;
			ssaoIntensity = s->intensity;
		}

		softParticles = softParticlesOn;
		if (auto* spc = rm->softParticleCallback())
			softDistance = spc->softDistance;

		for (int i = 0; i < 7; ++i)
			passEnabled[i] = rm->getPostProcessPassEnabled(k_resetPasses[i]);
		autoExposure = rm->getAutoExposure();
	}

	void SceneLiveSettings::apply() const
	{
		auto* rm = RenderManager::Get();
		rm->sceneManager()->setAmbientLight(ambient);
		rm->bloomBrightCallback()->threshold   = bloomThreshold;
		rm->bloomCompositeCallback()->strength = bloomStrength;
		rm->tonemapCallback()->exposure        = exposure;
		rm->tonemapCallback()->whitePoint      = whitePoint;
		rm->sharpenCallback()->strength        = sharpen;
		rm->setPixelateEnabled(pixelate);
		rm->pixelateCallback()->pixelSize      = pixelSize;

		auto* cb = rm->mainShaderCallback();
		for (int i = 0; i < 3; ++i) cb->fogColor[i] = fogColor[i];
		cb->fogDensity = fogDensity;
		cb->fogStart   = fogStart;
		cb->fogTarget  = fogTarget;

		rm->setColorGradeEnabled(colorGrade);
		rm->colorGradeCallback()->saturation = saturation;
		rm->colorGradeCallback()->brightness = brightness;
		for (int i = 0; i < 3; ++i) rm->colorGradeCallback()->colorTint[i] = tint[i];

		rm->setPosterizeEnabled(posterize);
		rm->posterizeCallback()->levels   = posterizeLevels;
		rm->posterizeCallback()->strength = posterizeStrength;
		rm->setFilmGrainEnabled(filmGrain);
		rm->filmGrainCallback()->strength = filmGrainStrength;

		if (auto* clm = rm->clusteredLights())
			if (clm->isEnabled() != clustered)
				clm->setEnabled(clustered);

		rm->setSSAOEnabled(ssao);
		if (auto* s = rm->ssaoGenCallback())
		{
			s->radius    = ssaoRadius;
			s->intensity = ssaoIntensity;
		}

		if (s_softParticles != softParticles)
		{
			s_softParticles = softParticles;
			ParticleManager::Get()->setSoftParticleShader(softParticles);
		}
		if (auto* spc = rm->softParticleCallback())
			spc->softDistance = softDistance;

		for (int i = 0; i < 7; ++i)
			rm->setPostProcessPassEnabled(k_resetPasses[i], passEnabled[i]);
		if (rm->getAutoExposure() != autoExposure)
			rm->setAutoExposure(autoExposure);
	}
}

// Opened from Scene > Scene Properties (or Ctrl+Q); closed only by Save or
// Cancel. Every open starts from the current scene: a fresh working copy of
// its descriptor and a snapshot of the live renderer settings for Cancel.
void EditorInterface::draw_window_prop_scene()
{
	if (!m_windowData.draw_window_prop_scene)
	{
		s_scenePropsWasOpen = false;
		return;
	}

	if (!s_softParticlesInit)
	{
		s_softParticles     = RenderManager::Get()->softParticleShaderEnabled();
		s_softParticlesInit = true;
	}

	if (!s_scenePropsWasOpen)
	{
		s_scenePropsWasOpen = true;
		s_sceneDesc = std::make_unique<SceneDescriptor>(WorldManager::Get()->getCurrentSceneDescriptor());
		s_sceneRevert.capture(s_softParticles);
		ImGui::SetNextWindowFocus();   // bring its tab forward if docked
	}

	bool closeWindow = false;

	if (ImGui::Begin("Scene Properties", nullptr))
	{
		auto& scenedesc = *s_sceneDesc;

		char buf_name[256];
		memset(buf_name, 0, 256);
		for (auto i = 0U; i < scenedesc.name.size() && i < 256; i++)
		{
			buf_name[i] = scenedesc.name[i];
		}
		ImGui::PushID("SceneNameInput");
		if (ImGui::InputText("##scene_name", buf_name, 256, ImGuiInputTextFlags_EnterReturnsTrue))
		{
			scenedesc.name = buf_name;
		}
		ImGui::PopID();
		ImGui::SameLine();
		ImGui::Text("Name");

		char buf_creator[256];
		memset(buf_creator, 0, 256);
		for (auto i = 0U; i < scenedesc.creator.size() && i < 256; i++)
		{
			buf_creator[i] = scenedesc.creator[i];
		}
		ImGui::PushID("SceneCreatorInput");
		if (ImGui::InputText("##scene_creator", buf_creator, 256, ImGuiInputTextFlags_EnterReturnsTrue))
		{
			scenedesc.creator = buf_creator;
		}
		ImGui::PopID();
		ImGui::SameLine();
		ImGui::Text("Creator");

		char buf_notes[256];
		memset(buf_notes, 0, 256);
		for (auto i = 0U; i < scenedesc.notes.size() && i < 256; i++)
		{
			buf_notes[i] = scenedesc.notes[i];
		}
		ImGui::PushID("SceneNotesInput");
		if (ImGui::InputText("##scene_notes", buf_notes, 256, ImGuiInputTextFlags_EnterReturnsTrue))
		{
			scenedesc.notes = buf_notes;
		}
		ImGui::PopID();
		ImGui::SameLine();
		ImGui::Text("Notes");

		if (ImGui::Button("Set Skydome Texture"))
			show_window_texture_browser("scene_skydome");
		ImGui::SetItemTooltip("Choose the panoramic sky texture for this scene.\nApplied when you press Save below.");
		if (g_textureBrowserRequestID == "scene_skydome" && g_currentSelectedTexture != "null")
		{
			scenedesc.skydome_texture = g_currentSelectedTexture;
			g_currentSelectedTexture = "null";
			g_textureBrowserRequestID.clear();
		}

		if (ImGui::Button("Set Env Map Texture"))
			show_window_texture_browser("scene_envmap");
		ImGui::SetItemTooltip("Reflection probe for ambient specular on PBR surfaces.\n"
		                      "This is NOT the skydome — pick a low-frequency image with a\n"
		                      "visible horizon and ground. High-contrast skies (starfields)\n"
		                      "make glossy surfaces sparkle and light nothing.\n"
		                      "Applied when you press Save below.");
		if (g_textureBrowserRequestID == "scene_envmap" && g_currentSelectedTexture != "null")
		{
			scenedesc.envmap_texture = g_currentSelectedTexture;
			g_currentSelectedTexture = "null";
			g_textureBrowserRequestID.clear();
		}
		ImGui::SameLine();
		ImGui::TextDisabled("%s", scenedesc.envmap_texture.empty()
		                          ? "(none)" : scenedesc.envmap_texture.c_str());

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();

		float ambArr[3] = { scenedesc.ambient_light.r, scenedesc.ambient_light.g, scenedesc.ambient_light.b };
		ImGui::ColorEdit3("Ambient Color", ambArr);
		scenedesc.ambient_light = irr::video::SColorf(ambArr[0], ambArr[1], ambArr[2], 1.0f);
		RenderManager::Get()->sceneManager()->setAmbientLight(scenedesc.ambient_light);

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();

		ImGui::Text("Bloom:");
		ImGui::SliderFloat("Threshold", &RenderManager::Get()->bloomBrightCallback()->threshold, 0.0f, 1.0f, "%.2f");
		ImGui::SetItemTooltip("Brightness a pixel must exceed before it blooms - lower = more of the scene glows.");
		ImGui::PushID("BLOOM_STR");
		ImGui::SliderFloat("Strength", &RenderManager::Get()->bloomCompositeCallback()->strength, 0.0f, 2.0f, "%.2f");
		ImGui::PopID();
		ImGui::Text("Tonemapping:");
		ImGui::SliderFloat("Exposure", &RenderManager::Get()->tonemapCallback()->exposure, 0.0f, 15.0f, "%.2f");
		ImGui::SetItemTooltip("Overall scene brightness before tonemapping - like a camera's exposure setting.");
		ImGui::SliderFloat("White Point", &RenderManager::Get()->tonemapCallback()->whitePoint, 0.0f, 20.0f, "%.2f");
		ImGui::SetItemTooltip("Brightness that maps to pure white - lower makes highlights blow out sooner.");
		ImGui::Text("Sharpening:");
		ImGui::PushID("SHARPEN_STR");
		ImGui::SliderFloat("Strength", &RenderManager::Get()->sharpenCallback()->strength, 0.0f, 2.0f, "%.2f");
		ImGui::PopID();
		ImGui::Text("Pixelation:");
		{
			bool usePixelate = RenderManager::Get()->isPixelateEnabled();
			if (ImGui::Checkbox("##usePixelate", &usePixelate))
				RenderManager::Get()->setPixelateEnabled(usePixelate);
		}
		ImGui::SameLine();
		ImGui::PushID("PIXELATE_SIZE");
		ImGui::SliderFloat("Size", &RenderManager::Get()->pixelateCallback()->pixelSize, 1.0f, 32.0f, "%.1f");
		ImGui::PopID();

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();

		// ---- Fog ----
		ImGui::Text("Fog:");
		{
			auto* cb = RenderManager::Get()->mainShaderCallback();
			float fogArr[3] = { cb->fogColor[0], cb->fogColor[1], cb->fogColor[2] };
			ImGui::ColorEdit3("Fog Color", fogArr);
			cb->fogColor[0] = fogArr[0]; cb->fogColor[1] = fogArr[1]; cb->fogColor[2] = fogArr[2];
			ImGui::PushID("FOG_DENSITY");
			ImGui::SliderFloat("Density",    &cb->fogDensity, 0.0f, 0.1f, "%.4f");
			ImGui::SetItemTooltip("Fog thickness - how quickly things dissolve into the fog color. 0 disables fog.");
			ImGui::PopID();
			ImGui::PushID("FOG_START");
			ImGui::SliderFloat("Start Dist", &cb->fogStart,   0.0f, 200.0f, "%.1f");
			ImGui::SetItemTooltip("Distance from the camera where fog begins to appear.");
			ImGui::PopID();
			ImGui::PushID("FOG_TARGET");
			ImGui::Combo("Affects", &cb->fogTarget, "Map and 3D skybox\0Map only\0" "3D skybox only\0");
			ImGui::SetItemTooltip("What this fog covers. In the 3D skybox, distances count at full size, "
				"so the same settings match the map.\nFog brushes are separate and always apply.");
			ImGui::PopID();
		}

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();

		// ---- Color Grading ----
		ImGui::Text("Color Grading:");
		{
			bool useColorGrade = RenderManager::Get()->isColorGradeEnabled();
			if (ImGui::Checkbox("##useColorGrade", &useColorGrade))
				RenderManager::Get()->setColorGradeEnabled(useColorGrade);
		}
		ImGui::SameLine();
		ImGui::PushID("CG_SAT");
		ImGui::SliderFloat("Saturation", &RenderManager::Get()->colorGradeCallback()->saturation, 0.0f, 4.0f, "%.2f");
		ImGui::PopID();
		ImGui::PushID("CG_BRIGHT");
		ImGui::SliderFloat("Brightness", &RenderManager::Get()->colorGradeCallback()->brightness, -0.5f, 0.5f, "%.3f");
		ImGui::PopID();
		ImGui::ColorEdit3("Tint", RenderManager::Get()->colorGradeCallback()->colorTint);

		// ---- Posterize ----
		ImGui::Text("Posterize:");
		{
			bool usePosterize = RenderManager::Get()->isPosterizeEnabled();
			if (ImGui::Checkbox("##usePosterize", &usePosterize))
				RenderManager::Get()->setPosterizeEnabled(usePosterize);
		}
		ImGui::SameLine();
		ImGui::PushID("PZ_LEVELS");
		ImGui::SliderFloat("Levels",   &RenderManager::Get()->posterizeCallback()->levels,   4.0f, 64.0f, "%.0f");
		ImGui::SetItemTooltip("Number of color steps per channel - fewer = more banded, cartoon-like look.");
		ImGui::PopID();
		ImGui::PushID("PZ_STR");
		ImGui::SliderFloat("Strength", &RenderManager::Get()->posterizeCallback()->strength, 0.0f, 1.0f,  "%.2f");
		ImGui::PopID();

		// ---- Film Grain ----
		ImGui::Text("Film Grain:");
		{
			bool useFilmGrain = RenderManager::Get()->isFilmGrainEnabled();
			if (ImGui::Checkbox("##useFilmGrain", &useFilmGrain))
				RenderManager::Get()->setFilmGrainEnabled(useFilmGrain);
		}
		ImGui::SameLine();
		ImGui::PushID("FG_STR");
		ImGui::SliderFloat("Strength", &RenderManager::Get()->filmGrainCallback()->strength, 0.0f, 0.2f, "%.3f");
		ImGui::PopID();

		// ---- Lighting path (A/B toggle: clustered froxel textures vs. legacy 8-light gather) ----
		if (auto* clm = RenderManager::Get()->clusteredLights())
		{
			bool clustered = clm->isEnabled();
			if (ImGui::Checkbox("Clustered Lighting", &clustered))
				clm->setEnabled(clustered);
			ImGui::SetItemTooltip("Clustered forward lighting path - supports many dynamic lights at once.\nUncheck to fall back to the legacy 8-light path (comparison/debugging).");
			if (clustered)
			{
				ImGui::SameLine();
				ImGui::TextDisabled("(%d lights)", clm->lightCount());
			}
		}

		// ---- SSAO (prepass + half-res AO applied before bloom/tonemap) ----
		{
			bool ssaoOn = RenderManager::Get()->isSSAOEnabled();
			if (ImGui::Checkbox("SSAO", &ssaoOn))
				RenderManager::Get()->setSSAOEnabled(ssaoOn);
			ImGui::SetItemTooltip("Screen-space ambient occlusion - soft contact shadowing\nin corners, crevices and where objects meet.");
			if (ssaoOn)
			{
				auto* cb = RenderManager::Get()->ssaoGenCallback();
				ImGui::PushID("SSAO_RADIUS");
				ImGui::SliderFloat("Radius", &cb->radius, 0.1f, 5.0f, "%.2f");
				ImGui::SetItemTooltip("World-space radius sampled around each pixel - larger = broader, softer occlusion.");
				ImGui::PopID();
				ImGui::PushID("SSAO_INTENSITY");
				ImGui::SliderFloat("Intensity", &cb->intensity, 0.0f, 2.0f, "%.2f");
				ImGui::PopID();
			}
		}

		// ---- Soft particles (checkbox = shader on/off; slider = fade distance) ----
		if (auto* spc = RenderManager::Get()->softParticleCallback())
		{
			if (ImGui::Checkbox("Soft Particles", &s_softParticles))
				ParticleManager::Get()->setSoftParticleShader(s_softParticles);
			ImGui::SetItemTooltip("Fade particles where they intersect world geometry,\navoiding hard clipping lines through smoke and fog sprites.");
			if (s_softParticles)
			{
				ImGui::PushID("SOFT_PART");
				ImGui::SliderFloat("Fade Dist", &spc->softDistance, 0.0f, 2.0f, "%.2f");
				ImGui::SetItemTooltip("Distance over which a particle fades out as it approaches a surface.");
				ImGui::PopID();
			}
		}

		//ImGui::Text("Lightmaps:");

		//static LightmapBaker::BakeSettings s_bakeSettings;
		//static int s_bakeResolution = static_cast<int>(s_bakeSettings.resolution);

		//ImGui::PushID("BakeResolution");
		//if (ImGui::InputInt("Resolution", &s_bakeResolution, 64, 256))
		//{
		//	s_bakeResolution = irr::core::clamp(s_bakeResolution, 64, 2048);
		//	s_bakeSettings.resolution = static_cast<uint32_t>(s_bakeResolution);
		//}
		//ImGui::PopID();

		//ImGui::PushID("BakeShadowBias");
		//ImGui::InputFloat("Shadow Bias", &s_bakeSettings.shadowBias, 0.001f, 0.01f, "%.4f");
		//ImGui::PopID();

		//// Flush any completed CPU bakes to the GPU every frame
		//if (LightmapBaker::isBaking() || LightmapBaker::hasPendingUploads())
		//	LightmapBaker::flushPendingUploads(RenderManager::Get()->driver());

		//const bool bakeRunning = LightmapBaker::isBaking() || LightmapBaker::hasPendingUploads();
		//if (bakeRunning)
		//{
		//	const float progress = LightmapBaker::getBakeProgress();
		//	char label[32];
		//	snprintf(label, sizeof(label), "%.0f%%", progress * 100.0f);
		//	ImGui::ProgressBar(progress, ImVec2(-1.0f, 0.0f), label);

		//	ImGui::BeginDisabled();
		//	ImGui::Button("Bake Lightmaps");
		//	ImGui::EndDisabled();
		//}
		//else
		//{
		//	if (ImGui::Button("Bake Lightmaps"))
		//	{
		//		spdlog::info("EditorInterface: starting lightmap bake...");
		//		LightmapBaker::bakeSceneAsync(s_bakeSettings);
		//	}
		//}

		//ImGui::Spacing();
		//ImGui::Text("NavMesh: ");
		//ImGui::SameLine();
		//if (NavigationManager::Get() && NavigationManager::Get()->isNavMeshBuilt())
		//	ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "Baked");
		//else
		//	ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Not baked");

		//if (ImGui::Button("Bake NavMesh"))
		//{
		//	if (NavigationManager::Get())
		//	{
		//		NavigationManager::Get()->clearGeometry();

		//		int cookCount = 0;
		//		for (auto& entity : WorldManager::Get()->world()->getEntities())
		//		{
		//			if (!entity.hasComponent<MeshComponent>())
		//				continue;

		//			auto& mesh = entity.getComponent<MeshComponent>();
		//			if (!mesh.navCookable || !mesh.trimesh)
		//				continue;

		//			irr::core::matrix4 worldTransform;
		//			if (entity.hasComponent<TransformComponent>() && entity.getComponent<TransformComponent>().node)
		//				worldTransform = entity.getComponent<TransformComponent>().node->getAbsoluteTransformation();

		//			NavigationManager::Get()->addMeshGeometry(mesh.trimesh, worldTransform);
		//			++cookCount;
		//		}

		//		if (cookCount > 0)
		//		{
		//			spdlog::info("EditorInterface: baking navmesh from {} mesh(es)...", cookCount);
		//			NavigationManager::Get()->buildNavMesh();
		//		}
		//		else
		//		{
		//			spdlog::warn("EditorInterface: no meshes flagged as navCookable");
		//		}
		//	}
		//}

		//ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();

		bool sceneSaveClicked = ImGui::Button("Save");
		ImGui::SetItemTooltip("Apply the skydome and store all settings above into the scene descriptor,\nso they persist when the scene file is saved. Closes the window.");
		if (sceneSaveClicked)
		{
			RenderManager::Get()->swapSkyDomeTexture(scenedesc.skydome_texture);
			RenderManager::Get()->setEnvMap(scenedesc.envmap_texture);

			scenedesc.bloomThreshold    = RenderManager::Get()->bloomBrightCallback()->threshold;
			scenedesc.bloomStrength     = RenderManager::Get()->bloomCompositeCallback()->strength;
			scenedesc.tonemapExposure   = RenderManager::Get()->tonemapCallback()->exposure;
			scenedesc.tonemapwhitePoint = RenderManager::Get()->tonemapCallback()->whitePoint;
			scenedesc.sharpenStrength   = RenderManager::Get()->sharpenCallback()->strength;
			scenedesc.pixelateSize      = RenderManager::Get()->pixelateCallback()->pixelSize;
			scenedesc.usePixelate       = RenderManager::Get()->isPixelateEnabled();

			{
				auto* cb = RenderManager::Get()->mainShaderCallback();
				scenedesc.fogDensity  = cb->fogDensity;
				scenedesc.fogStart    = cb->fogStart;
				scenedesc.fogTarget   = cb->fogTarget;
				scenedesc.fogColor    = irr::video::SColorf(cb->fogColor[0], cb->fogColor[1], cb->fogColor[2], 1.0f);
			}
			scenedesc.useColorGrade = RenderManager::Get()->isColorGradeEnabled();
			scenedesc.cgSaturation  = RenderManager::Get()->colorGradeCallback()->saturation;
			scenedesc.cgBrightness  = RenderManager::Get()->colorGradeCallback()->brightness;
			scenedesc.cgTintR       = RenderManager::Get()->colorGradeCallback()->colorTint[0];
			scenedesc.cgTintG       = RenderManager::Get()->colorGradeCallback()->colorTint[1];
			scenedesc.cgTintB       = RenderManager::Get()->colorGradeCallback()->colorTint[2];
			scenedesc.usePosterize      = RenderManager::Get()->isPosterizeEnabled();
			scenedesc.posterizeLevels   = RenderManager::Get()->posterizeCallback()->levels;
			scenedesc.posterizeStrength = RenderManager::Get()->posterizeCallback()->strength;
			scenedesc.useFilmGrain      = RenderManager::Get()->isFilmGrainEnabled();
			scenedesc.filmGrainStrength = RenderManager::Get()->filmGrainCallback()->strength;
			scenedesc.useSSAO           = RenderManager::Get()->isSSAOEnabled();
			if (auto* ssao = RenderManager::Get()->ssaoGenCallback())
			{
				scenedesc.ssaoRadius    = ssao->radius;
				scenedesc.ssaoIntensity = ssao->intensity;
			}

			// The lightmap bake settings live on the TOOLBAR, not in this
			// window, so take them from the live descriptor rather than from
			// the snapshot taken when this window opened - otherwise saving
			// here reverts a density changed since.
			{
				const SceneDescriptor& live = WorldManager::Get()->currentSceneDescriptor();
				scenedesc.lightmapDensity    = live.lightmapDensity;
				scenedesc.lightmapResolution = live.lightmapResolution;
				scenedesc.lightmapShadowBias = live.lightmapShadowBias;
			}

			WorldManager::Get()->setCurrentSceneDescriptor(scenedesc);
			closeWindow = true;
		}
		ImGui::SameLine();
		bool sceneCancelClicked = ImGui::Button("Cancel");
		ImGui::SetItemTooltip("Discard every change made since the window opened and close it.");
		if (sceneCancelClicked)
		{
			s_sceneRevert.apply();
			closeWindow = true;
		}
		ImGui::SameLine();
		bool sceneResetClicked = ImGui::Button("Reset");
		ImGui::SetItemTooltip("Revert to the scene's last saved values\n(bloom/tonemap/sharpen return to engine defaults).");
		if (sceneResetClicked)
		{
			auto desc = WorldManager::Get()->getCurrentSceneDescriptor();
			WorldManager::Get()->setCurrentSceneDescriptor(desc);

			RenderManager::Get()->sceneManager()->setAmbientLight(desc.ambient_light);
			RenderManager::Get()->setPostProcessPassEnabled("fxaa", true);
			RenderManager::Get()->setBloomEnabled(true);
			RenderManager::Get()->bloomBrightCallback()->threshold = 1.0f;
			RenderManager::Get()->bloomCompositeCallback()->strength = 2.0f;
			RenderManager::Get()->setTonemapEnabled(true);
			RenderManager::Get()->tonemapCallback()->exposure = 10.0f;
			RenderManager::Get()->tonemapCallback()->whitePoint = 11.2f;
			RenderManager::Get()->setSharpenEnabled(true);
			RenderManager::Get()->sharpenCallback()->strength = 0.6f;
			RenderManager::Get()->setAutoExposure(false);

			{
				auto* cb = RenderManager::Get()->mainShaderCallback();
				cb->fogDensity  = desc.fogDensity;
				cb->fogStart    = desc.fogStart;
				cb->fogTarget   = desc.fogTarget;
				cb->fogColor[0] = desc.fogColor.r;
				cb->fogColor[1] = desc.fogColor.g;
				cb->fogColor[2] = desc.fogColor.b;
			}
			RenderManager::Get()->setColorGradeEnabled(desc.useColorGrade);
			RenderManager::Get()->colorGradeCallback()->saturation    = desc.cgSaturation;
			RenderManager::Get()->colorGradeCallback()->brightness    = desc.cgBrightness;
			RenderManager::Get()->colorGradeCallback()->colorTint[0]  = desc.cgTintR;
			RenderManager::Get()->colorGradeCallback()->colorTint[1]  = desc.cgTintG;
			RenderManager::Get()->colorGradeCallback()->colorTint[2]  = desc.cgTintB;
			RenderManager::Get()->setPosterizeEnabled(desc.usePosterize);
			RenderManager::Get()->posterizeCallback()->levels   = desc.posterizeLevels;
			RenderManager::Get()->posterizeCallback()->strength = desc.posterizeStrength;
			RenderManager::Get()->setFilmGrainEnabled(desc.useFilmGrain);
			RenderManager::Get()->filmGrainCallback()->strength = desc.filmGrainStrength;
			RenderManager::Get()->setSSAOEnabled(desc.useSSAO);
			if (auto* ssao = RenderManager::Get()->ssaoGenCallback())
			{
				ssao->radius    = desc.ssaoRadius;
				ssao->intensity = desc.ssaoIntensity;
			}

			scenedesc = WorldManager::Get()->getCurrentSceneDescriptor();
		}
	}
	ImGui::End();

	if (closeWindow)
		m_windowData.draw_window_prop_scene = false;
}

void EditorInterface::draw_window_help_about()
{
	if (!m_windowData.draw_window_help_about) { return; }

	if (ImGui::Begin("About", &m_windowData.draw_window_help_about, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking))
	{
		ImGui::Text("Engine v%s", "0.3a"/*ENGINE_BUILD_VERSION""*/);
		ImGui::Text("Created by Dallas Hardwicke");
		ImGui::Spacing();
		// TODO: Get special message for IJG copyright
		ImGui::Text(
			"Special thanks to:\n\t- Irrlicht\n\t- NVIDIA\n\t- Anax\n\t- AngelScript\n\t- DearImGui\n\t- Boost\n\t- Cereal\n\t- AssImp\n\t- SoLoud\n\t- tinyXML\n\t- jpeglib\n\t- IJG\n\t- zlib\n\t- libPng");
		ImGui::Spacing();
		ImGui::Text(
			"ALL CODE CONTAINED HEREIN (THIS PROGRAM AND SUBSEQUENT LIBRARIES)\n"
			"IS PROPERTY OF ITS RIGHTFUL OWNER AND USED WITH PERMISSION WHERE NECCESARY\n"
			"USE OF OPEN SOURCE LIBRARIES IN THIS PROGRAM REQUIRE THAT THIS PROGRAMS SOURCE CODE BE MADE PUBLICLY AVAILABLE\n"
			"SOURCE CODE CAN BE ACCESSED AT: https://github.com/harddal/DRRS-ENGINE");
		ImGui::Spacing();
	}
	ImGui::End();
}
