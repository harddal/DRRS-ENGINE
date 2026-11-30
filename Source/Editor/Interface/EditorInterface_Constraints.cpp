// Editor UI for authored physics constraints that is not a component panel:
// the per-body "Constraints" list, Tools > Check Constraints, the
// rename-references prompt and Tools > Chain Bodies.
// See To Do Lists/physx_constraints_editor_plan.md, sections 6.6 - 6.9.

#include "EditorInterface.h"
#include "EditorInterface_Internal.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>

#include <IMGUI/imgui.h>

#include "Editor/EditorState.h"
#include "Engine/Engine.h"
#include "Engine/Brush/BrushManager.h"
#include "Engine/Physics/Constraints/ConstraintRules.h"
#include "Game/Components.h"
#include "Game/ConstraintAuthoringSystem.h"
#include "Game/LogicLinks.h"
#include "Utility/Utility.h"

#undef min
#undef max

using namespace irr;
using namespace physx;

namespace
{
	// --- Check Constraints ----------------------------------------------------------
	bool                                         s_checkOpen = false;
	std::vector<ConstraintAuthoringSystem::Issue> s_issues;

	// The on-save status line, and when it was set.
	std::string                           s_notice;
	std::chrono::steady_clock::time_point s_noticeTime;
	constexpr double                      kNoticeSeconds = 8.0;

	// --- Rename references ----------------------------------------------------------
	bool        s_renameOpenNow = false;
	bool        s_renamePending = false;
	std::string s_renameFrom, s_renameTo;
	int         s_renameCount = 0;

	std::string nameOf(entityid id)
	{
		anax::Entity& e = WorldManager::Get()->managerSystem()->getEntityByID(id);
		return e.isValid() && e.hasComponent<DescriptorComponent>() ? e.getComponent<DescriptorComponent>().name
		                                                             : std::string("#") + std::to_string(id);
	}

	void selectEntity(entityid id)
	{
		g_sceneInteractor.setSelectedEntity(id);
		g_currentSelectedObjectType = static_cast<unsigned int>(SELECTED_OBJECT_TYPE::ENTITY);
	}

	// CSV token rename; returns how many tokens changed.
	int renameInList(std::string& csv, const std::string& from, const std::string& to, bool apply)
	{
		if (csv.empty() || csv == "null")
			return 0;

		auto tokens = LogicLinks::splitNameList(csv);
		int  n = 0;
		for (auto& t : tokens)
		{
			if (t == from)
			{
				++n;
				if (apply)
					t = to;
			}
		}
		if (apply && n > 0)
			csv = LogicLinks::joinNameList(tokens);
		return n;
	}

	int renameSingle(std::string& field, const std::string& from, const std::string& to, bool apply)
	{
		if (field != from)
			return 0;
		if (apply)
			field = to;
		return 1;
	}

	// Every by-name reference to 'from': constraint ends and OnBreak lists,
	// logic receivers, trigger zones, trigger brushes. Counts, or rewrites.
	int renameReferences(const std::string& from, const std::string& to, bool apply)
	{
		if (from.empty())
			return 0;

		int n = 0;
		for (auto entity : WorldManager::Get()->world()->getEntities())
		{
			if (entity.hasComponent<ConstraintComponent>())
			{
				auto& cc = entity.getComponent<ConstraintComponent>();
				n += renameSingle(cc.attachA, from, to, apply);
				n += renameSingle(cc.attachB, from, to, apply);
				n += renameInList(cc.receiver, from, to, apply);
			}
			if (entity.hasComponent<LogicComponent>())
				n += renameInList(entity.getComponent<LogicComponent>().receiver, from, to, apply);
			if (entity.hasComponent<TriggerZoneComponent>())
			{
				auto& zone = entity.getComponent<TriggerZoneComponent>();
				n += renameSingle(zone.entity, from, to, apply);
				n += renameInList(zone.triggered_entity, from, to, apply);
			}
		}

		if (BrushManager::Get())
			for (Brush& brush : BrushManager::Get()->getAllBrushesMutable())
				n += renameInList(brush.receiver, from, to, apply);

		return n;
	}

	void drawCheckWindow()
	{
		if (!s_checkOpen)
			return;

		ImGui::SetNextWindowSize(ImVec2(560.0f, 320.0f), ImGuiCond_FirstUseEver);
		if (ImGui::Begin("Check Constraints", &s_checkOpen))
		{
			if (ImGui::Button("Re-check"))
				runConstraintCheck(true);
			ImGui::SameLine();

			int errors = 0;
			for (const auto& i : s_issues)
				errors += i.error ? 1 : 0;
			ImGui::Text("%d error(s), %d warning(s)", errors, static_cast<int>(s_issues.size()) - errors);
			ImGui::Separator();

			if (s_issues.empty())
				ImGui::TextColored(ImVec4(0.45f, 0.9f, 0.5f, 1.0f), "No problems found.");

			for (size_t i = 0; i < s_issues.size(); ++i)
			{
				const auto& issue = s_issues[i];
				ImGui::PushID(static_cast<int>(i));
				if (ImGui::SmallButton("Sel"))
					selectEntity(issue.id);
				ImGui::SameLine();
				ImGui::TextColored(issue.error ? ImVec4(1.0f, 0.35f, 0.3f, 1.0f) : ImVec4(1.0f, 0.8f, 0.25f, 1.0f),
					"%s", issue.error ? "ERROR" : "warn ");
				ImGui::SameLine();
				ImGui::Text("%s: %s", nameOf(issue.id).c_str(), issue.text.c_str());
				ImGui::PopID();
			}
		}
		ImGui::End();
	}

	void drawRenamePrompt()
	{
		if (s_renameOpenNow)
		{
			ImGui::OpenPopup("Update references?##constraint_rename");
			s_renameOpenNow = false;
		}

		if (!s_renamePending)
			return;

		if (ImGui::BeginPopupModal("Update references?##constraint_rename", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			ImGui::Text("%d reference(s) to '%s' (constraint ends, receivers, trigger zones, brushes).",
				s_renameCount, s_renameFrom.c_str());

			const size_t others = WorldManager::Get()->managerSystem()->getEntitiesByName(s_renameFrom).size();
			if (others > 0)
				ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.25f, 1.0f),
					"%d other entit%s still named '%s' - they would lose these links.",
					static_cast<int>(others), others == 1 ? "y is" : "ies are", s_renameFrom.c_str());

			ImGui::Spacing();
			if (ImGui::Button("Update references", ImVec2(160.0f, 0.0f)))
			{
				const int n = renameReferences(s_renameFrom, s_renameTo, true);
				spdlog::info("Editor: renamed {} reference(s) '{}' -> '{}'", n, s_renameFrom, s_renameTo);
				s_renamePending = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (ImGui::Button("Leave them", ImVec2(120.0f, 0.0f)))
			{
				s_renamePending = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
		else
		{
			s_renamePending = false;
		}
	}
}

// --- Public ---------------------------------------------------------------------------

void drawConstraintsOnBody(anax::Entity& body)
{
	if (!body.hasComponent<DescriptorComponent>())
		return;

	const std::string& name = body.getComponent<DescriptorComponent>().name;

	std::vector<entityid> ids;
	WorldManager::Get()->constraintAuthoringSystem()->constraintsNaming(name, ids);
	if (ids.empty())
		return;

	const std::string header = "Constraints (" + std::to_string(ids.size()) + ")###constraints_on_body";
	if (!ImGui::CollapsingHeader(header.c_str()))
		return;

	auto* ms = WorldManager::Get()->managerSystem();
	for (size_t i = 0; i < ids.size(); ++i)
	{
		anax::Entity& e = ms->getEntityByID(ids[i]);
		if (!e.isValid() || !e.hasComponent<ConstraintComponent>())
			continue;

		const auto& cc = e.getComponent<ConstraintComponent>();
		const std::string& other = (cc.attachA == name) ? cc.attachB : cc.attachA;

		ImGui::PushID(static_cast<int>(i));
		if (ImGui::SmallButton("Sel"))
			selectEntity(ids[i]);
		ImGui::SameLine();
		ImGui::Text("%-12s %s  ->  %s", constraintTypeName(cc.params.type), nameOf(ids[i]).c_str(),
			cc.params.type == CT_KEEPUPRIGHT ? "(upright)" : (other.empty() ? "world" : other.c_str()));
		ImGui::PopID();
	}
}

void drawConstraintWindows()
{
	g_sceneInteractor.getConstraintTool().drawPanel();
	drawCheckWindow();
	drawRenamePrompt();
}

void runConstraintCheck(bool openWindow)
{
	s_issues.clear();
	WorldManager::Get()->constraintAuthoringSystem()->validate(s_issues);

	if (openWindow)
	{
		s_checkOpen = true;
		return;
	}

	// The on-save pass: never blocks the save.
	int errors = 0;
	for (const auto& i : s_issues)
	{
		errors += i.error ? 1 : 0;
		spdlog::warn("Constraint '{}': {}{}", nameOf(i.id), i.error ? "" : "(warning) ", i.text);
	}

	if (s_issues.empty())
	{
		s_notice.clear();
		return;
	}

	s_notice = "Constraints: " + std::to_string(errors) + " error(s), "
		+ std::to_string(s_issues.size() - errors) + " warning(s)";
	s_noticeTime = std::chrono::steady_clock::now();
}

const char* constraintCheckNotice()
{
	if (s_notice.empty())
		return nullptr;

	const double age = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_noticeTime).count();
	if (age > kNoticeSeconds)
	{
		s_notice.clear();
		return nullptr;
	}
	return s_notice.c_str();
}

void offerRenameReferences(const std::string& oldName, const std::string& newName)
{
	if (oldName.empty() || oldName == newName)
		return;

	const int n = renameReferences(oldName, newName, false);
	if (n == 0)
		return;

	s_renameFrom    = oldName;
	s_renameTo      = newName;
	s_renameCount   = n;
	s_renamePending = true;
	s_renameOpenNow = true;
}

void chainSelectedBodies(int type)
{
	auto* ms = WorldManager::Get()->managerSystem();
	auto& tool = g_sceneInteractor.getConstraintTool();

	// Selection order is click order.
	std::vector<anax::Entity*> bodies;
	for (entityid id : g_sceneInteractor.getSelectedEntities())
	{
		anax::Entity& e = ms->getEntityByID(id);
		if (e.isValid() && ConstraintAuthoringSystem::isPhysicsBody(e) && e.hasComponent<DescriptorComponent>())
			bodies.push_back(&e);
	}

	if (bodies.size() < 2)
	{
		spdlog::warn("Chain Bodies: select two or more physics bodies, in order");
		return;
	}

	// Names are the references: a duplicate would chain to the wrong body.
	for (anax::Entity* b : bodies)
	{
		const std::string& n = b->getComponent<DescriptorComponent>().name;
		if (ms->getEntitiesByName(n).size() > 1)
		{
			const std::string unique = tool.uniqueName(n);
			spdlog::info("Chain Bodies: renamed '{}' -> '{}' so the constraints can find it", n, unique);
			b->getComponent<DescriptorComponent>().name = unique;
		}
	}

	auto boxOf = [](anax::Entity* e, core::aabbox3df& box) -> bool
	{
		if (e->hasComponent<MeshComponent>() && e->getComponent<MeshComponent>().node)
		{
			box = e->getComponent<MeshComponent>().node->getTransformedBoundingBox();
			return true;
		}
		if (e->hasComponent<TransformComponent>())
		{
			const core::vector3df p = e->getComponent<TransformComponent>().getPosition();
			box = core::aabbox3df(p, p);
			return true;
		}
		return false;
	};

	const ConstraintDesc settings = constraintDefaults(type, false);
	int made = 0;

	for (size_t i = 0; i + 1 < bodies.size(); ++i)
	{
		anax::Entity* a = bodies[i];
		anax::Entity* b = bodies[i + 1];

		core::aabbox3df boxA, boxB;
		if (!boxOf(a, boxA) || !boxOf(b, boxB))
			continue;

		// The facing ends: the AABB face centre of each body on the axis the
		// pair is most spread along.
		const core::vector3df ca = boxA.getCenter();
		const core::vector3df cb = boxB.getCenter();
		const core::vector3df d  = cb - ca;
		const core::vector3df ea = boxA.getExtent() * 0.5f;
		const core::vector3df eb = boxB.getExtent() * 0.5f;

		core::vector3df faceA = ca, faceB = cb;
		const float ax = std::fabs(d.X), ay = std::fabs(d.Y), az = std::fabs(d.Z);
		if (ax >= ay && ax >= az)      { const float s = d.X >= 0.0f ? 1.0f : -1.0f; faceA.X += s * ea.X; faceB.X -= s * eb.X; }
		else if (ay >= ax && ay >= az) { const float s = d.Y >= 0.0f ? 1.0f : -1.0f; faceA.Y += s * ea.Y; faceB.Y -= s * eb.Y; }
		else                           { const float s = d.Z >= 0.0f ? 1.0f : -1.0f; faceA.Z += s * ea.Z; faceB.Z -= s * eb.Z; }

		const std::string nameA = a->getComponent<DescriptorComponent>().name;
		const std::string nameB = b->getComponent<DescriptorComponent>().name;

		std::array<float, 3> anchorA = { { 0.0f, 0.0f, 0.0f } };
		std::array<float, 3> anchorB = { { 0.0f, 0.0f, 0.0f } };
		core::vector3df markerPos = (faceA + faceB) * 0.5f;
		PxQuat          markerRot(PxIdentity);

		if (constraintIsLengthType(type))
		{
			anchorA = ConstraintAuthoringSystem::worldToAnchor(a, faceA);
			anchorB = ConstraintAuthoringSystem::worldToAnchor(b, faceB);
		}
		else
		{
			// The pivot sits between neighbours. Hinges turn about the
			// horizontal axis across the chain (a drawbridge plank); a
			// ballsocket's cone points along it.
			PxVec3 along(d.X, d.Y, d.Z);
			if (along.magnitudeSquared() < 1e-8f)
				along = PxVec3(1.0f, 0.0f, 0.0f);
			along.normalize();

			PxVec3 axis = along;
			if (type == CT_AXIS || type == CT_MOTOR)
			{
				axis = along.cross(PxVec3(0.0f, 1.0f, 0.0f));
				if (axis.magnitudeSquared() < 1e-6f)
					axis = PxVec3(1.0f, 0.0f, 0.0f);
				axis.normalize();
			}
			markerRot = constraintRotationFromX(axis);
		}

		std::string typeName = constraintTypeName(type);
		std::transform(typeName.begin(), typeName.end(), typeName.begin(),
			[](char c) { return c == ' ' ? '_' : static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });

		if (tool.spawnConstraint(tool.uniqueName("c_" + typeName + "_" + nameA + "_" + nameB), settings, nameA, nameB, anchorA, anchorB, 0,
			markerPos, Math::QuaternionToEuler(markerRot), false) < _entity_null_value)
			++made;
	}

	spdlog::info("Chain Bodies: {} {} constraint(s) between {} bodies", made, constraintTypeName(type), bodies.size());
}
