#include "ConstraintTool.h"

#include <algorithm>
#include <cctype>

#include <IMGUI/imgui.h>

#include "Editor/EditorState.h"
#include "Editor/EditorViewport.h"
#include "Editor/SceneInteractionManager.h"
#include "Engine/Engine.h"
#include "Engine/Brush/BrushManager.h"
#include "Engine/Prop/PropManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Physics/Constraints/ConstraintRules.h"
#include "Engine/Physics/Constraints/ConstraintSettingsUI.h"
#include "Game/ConstraintAuthoringSystem.h"
#include "Game/EntityRefs.h"
#include "Game/LogicLinks.h"
#include "Utility/Utility.h"

#undef min
#undef max

using namespace irr;
using namespace physx;

namespace
{
	PxVec3 toPx(const core::vector3df& v) { return PxVec3(v.X, v.Y, v.Z); }
	core::vector3df toIrr(const PxVec3& v) { return core::vector3df(v.x, v.y, v.z); }

	// Does this scene node belong to the entity (its transform, mesh or debug
	// mesh node, or a child of one)? Node ids are NOT a reliable way back to an
	// entity on their own — they default to 0, which is a valid entity id.
	bool nodeBelongsTo(anax::Entity& entity, scene::ISceneNode* node)
	{
		scene::ISceneNode* owners[3] = { nullptr, nullptr, nullptr };
		if (entity.hasComponent<TransformComponent>()) owners[0] = entity.getComponent<TransformComponent>().node;
		if (entity.hasComponent<MeshComponent>())      owners[1] = entity.getComponent<MeshComponent>().node;
		if (entity.hasComponent<DebugMeshComponent>()) owners[2] = entity.getComponent<DebugMeshComponent>().node;

		for (scene::ISceneNode* n = node; n; n = n->getParent())
			for (scene::ISceneNode* o : owners)
				if (o && n == o)
					return true;
		return false;
	}

	std::string lowerNoSpaces(std::string s)
	{
		for (char& c : s)
			c = (c == ' ') ? '_' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return s;
	}
}

std::string editorUniqueEntityName(const std::string& base)
{
	return EntityRefs::uniqueEntityName(base);
}

// --- Setup ----------------------------------------------------------------------------

void ConstraintTool::init(SceneInteractionManager* owner)
{
	m_owner = owner;
	m_active = false;
	m_hasFirst = false;
	m_repickHost = _entity_null_value;
	m_renamePending = false;
	m_pending.clear();

	if (!m_settingsInit)
	{
		// Authored constraints start with no player keys (plan 2.1).
		for (int t = 0; t < CT_COUNT; ++t)
			m_settings[t] = constraintDefaults(t, false);
		m_settingsInit = true;
	}
}

void ConstraintTool::setActive(bool active)
{
	if (active == m_active)
		return;

	m_active   = active;
	m_hasFirst = false;

	if (active && m_owner)
	{
		// One scene tool at a time.
		m_owner->getBrushTool().setMode(BrushToolMode::OFF);
		m_owner->getPainter().m_active = false;
		m_owner->getTexturePainter().active = false;
		if (m_owner->isLinkPicking())
			m_owner->cancelLinkPick();
		// Endpoints are picked by Shift+Click; this tool reads no selection, so
		// anything still selected is only a gizmo waiting to be dragged by mistake.
		m_owner->keepOnlySelection(SceneInteractionManager::SEL_NONE);

		notify("Shift+Click the first point", 0);
	}
}

void ConstraintTool::beginRepick(entityid constraintEntity, int end)
{
	m_repickHost = constraintEntity;
	m_repickEnd  = end ? 1 : 0;
	if (m_owner && m_owner->isLinkPicking())
		m_owner->cancelLinkPick();
}

bool ConstraintTool::handleEscape()
{
	if (m_renamePending)
	{
		m_renamePending = false;
		return true;
	}
	if (isRepicking())
	{
		cancelRepick();
		return true;
	}
	if (m_hasFirst)
	{
		m_hasFirst = false;
		notify("Cancelled - Shift+Click the first point", 0);
		return true;
	}
	if (m_active)
	{
		setActive(false);
		return true;
	}
	return false;
}

void ConstraintTool::notify(const std::string& text, int level)
{
	m_status      = text;
	m_statusLevel = level;
	if (level == 2)
		spdlog::warn("Constraint Tool: {}", text);
}

// --- Picking --------------------------------------------------------------------------

bool ConstraintTool::pick(Hit& out) const
{
	out = Hit();

	auto* rm   = RenderManager::Get();
	auto* smgr = rm ? rm->sceneManager() : nullptr;
	if (!smgr || !smgr->getActiveCamera())
		return false;

	core::line3df ray = EditorViewport::rayFromMouse(smgr->getActiveCamera());
	core::vector3df dir = ray.end - ray.start;
	if (dir.getLength() < 1e-4f)
		return false;
	dir.normalize();

	auto* ms = WorldManager::Get()->managerSystem();

	// A few tries: a debug sprite's wireframe selector sphere sits in front of
	// what the designer means to click, and is skipped by casting on past it.
	for (int attempt = 0; attempt < 6; ++attempt)
	{
		core::vector3df   point;
		core::triangle3df tri;
		scene::ISceneNode* node = rm->getNodeFromRay(ray, point, tri);
		if (!node)
			return false;

		const entityid nid = static_cast<entityid>(node->getID());
		if (nid < _entity_null_value)
		{
			anax::Entity& e = ms->getEntityByID(nid);
			if (e.isValid() && e.hasComponent<DebugSpriteComponent>()
				&& e.getComponent<DebugSpriteComponent>().selectorNode == node)
			{
				ray.start = point + dir * 0.02f;
				continue;
			}
		}

		out.valid = true;
		out.point = point;
		out.normal = tri.getNormal();
		if (out.normal.getLengthSQ() < 1e-12f)
			out.normal = -dir;
		out.normal.normalize();
		if (out.normal.dotProduct(dir) > 0.0f)
			out.normal = -out.normal; // face the camera

		// Brushes and static props are the world.
		if ((PropManager::Get() && PropManager::Get()->getPropFromNode(node))
			|| (BrushManager::Get() && BrushManager::Get()->getChunkFromNode(node)))
			return true;

		if (nid < _entity_null_value)
		{
			anax::Entity& e = ms->getEntityByID(nid);
			if (e.isValid() && e.hasComponent<DescriptorComponent>() && nodeBelongsTo(e, node))
			{
				out.id   = nid;
				out.name = e.getComponent<DescriptorComponent>().name;
				out.body = ConstraintAuthoringSystem::isPhysicsBody(e);
			}
		}
		return true;
	}

	return false;
}

// --- Clicks ---------------------------------------------------------------------------

void ConstraintTool::remapPasted(const std::vector<entityid>& pastedIds)
{
	m_pasted      = pastedIds;
	m_pastedTicks = 0;
}

void ConstraintTool::applyPasteRemap()
{
	if (m_pasted.empty())
		return;

	auto* ms = WorldManager::Get()->managerSystem();

	// Wait for the spawn queue to land every pasted entity.
	for (entityid id : m_pasted)
	{
		if (!ms->getEntityByID(id).isValid())
		{
			if (++m_pastedTicks > 240)
				m_pasted.clear();
			return;
		}
	}

	// A pasted entity that another pasted entity links to (any link field --
	// logic receiver, zone, constraint end, cloth anchor, behaviour ref) gets
	// its own name, and every PASTED link to it follows. Links held by the rest
	// of the scene are untouched, so the originals keep their wiring.
	//
	// Only names that clash with a NON-pasted entity are renamed: after a cut,
	// the originals are gone, and pasting keeps both the names and any links
	// the rest of the scene had into the cut entities.
	auto isPasted = [&](const anax::Entity* e)
	{
		if (!e->hasComponent<DescriptorComponent>())
			return false;
		const entityid id = e->getComponent<DescriptorComponent>().id;
		return std::find(m_pasted.begin(), m_pasted.end(), id) != m_pasted.end();
	};

	EntityRefs::NameMap    renames;
	std::set<std::string> reserved;
	for (const auto& name : EntityRefs::referencedWithin(m_pasted))
	{
		bool clash = false;
		for (anax::Entity* e : ms->getEntitiesByName(name))
			clash = clash || !isPasted(e);
		if (!clash)
			continue;

		const std::string fresh = EntityRefs::uniqueEntityName(name, reserved);
		reserved.insert(fresh);
		renames[name] = fresh;
	}

	const int rewritten = EntityRefs::applyGroupRenames(m_pasted, renames);
	for (const auto& r : renames)
		spdlog::info("Paste: renamed pasted '{}' -> '{}' (pasted links to it follow)", r.first, r.second);
	if (!renames.empty())
		spdlog::info("Paste: {} pasted link(s) rewritten", rewritten);

	m_pasted.clear();
}

void ConstraintTool::update(float /*dt*/)
{
	fillSpawned();
	applyPasteRemap();

	auto* input = InputManager::Get();

	// Read every tick so the edge state never goes stale.
	static bool mouseWas = false;
	const bool pressed = input->getMousePressOnce(0, &mouseWas);

	// A link pick (the inspector's Link...) takes the next click, tool or not.
	if (!wantsClicks() || m_renamePending || (m_owner && m_owner->isLinkPicking()))
		return;

	// The constraint being re-picked was deleted.
	if (isRepicking() && !WorldManager::Get()->managerSystem()->getEntityByID(m_repickHost).isValid())
		cancelRepick();

	// Tool switched off from elsewhere (a brush mode, a painter).
	if (m_active && m_owner && (m_owner->getBrushTool().isActive() || m_owner->getPainter().isActive()
		|| m_owner->getTexturePainter().active))
	{
		setActive(false);
		return;
	}

	if (!pressed || !input->isKeyPressed(KEYBOARD_KEY::KEY_LSHIFT) || !EditorViewport::acceptsSceneInput())
		return;

	Hit hit;
	if (!pick(hit))
	{
		notify("Nothing under the cursor", 2);
		return;
	}

	onClick(hit);
}

void ConstraintTool::onClick(const Hit& hit)
{
	// Names are the reference: an end named like three other crates finds
	// whichever comes first. This is the one place renaming is cheap (6.2).
	//
	// A decoration ties to whatever was clicked, physics body or not — a wire
	// strung between two static poles should follow them when they are nudged —
	// so it needs a unique name just as much.
	if (hit.id < _entity_null_value && (hit.body || constraintIsDecorative(m_type)))
	{
		const size_t count = WorldManager::Get()->managerSystem()->getEntitiesByName(hit.name).size();
		if (hit.name.empty() || count > 1)
		{
			m_renameHit     = hit;
			m_renameTo      = editorUniqueEntityName(hit.name.empty() ? "body" : hit.name);
			m_renamePending = true;
			m_renameOpenNow = true;
			return;
		}
	}

	accept(hit);
}

void ConstraintTool::accept(const Hit& hit)
{
	if (hit.id < _entity_null_value && !hit.body && !constraintIsDecorative(m_type))
		notify("'" + hit.name + "' is not a physics body - it will be the world", 1);

	if (isRepicking())
	{
		applyRepick(hit);
		return;
	}

	if (!m_active)
		return;

	if (m_type == CT_KEEPUPRIGHT)
	{
		if (!hit.body)
		{
			notify("Keep Upright: Shift+Click a physics body", 2);
			return;
		}
		create(hit, hit);
		return;
	}

	if (!m_hasFirst)
	{
		m_first    = hit;
		m_hasFirst = true;
		if (hit.id >= _entity_null_value || hit.body || constraintIsDecorative(m_type))
			notify(std::string(constraintTypeName(m_type)) + ": now Shift+Click the second point (Esc cancels)", 0);
		return;
	}

	m_hasFirst = false;
	create(m_first, hit);
}

void ConstraintTool::create(const Hit& a, const Hit& b)
{
	auto* ms = WorldManager::Get()->managerSystem();

	const bool aBody = a.id < _entity_null_value && a.body;
	const bool bBody = b.id < _entity_null_value && b.body;
	const int  type  = m_type;

	// Which ends are tied BY NAME. Only a physics body can be an end of a joint,
	// but a decoration's anchor tracks any named entity's transform (see
	// ConstraintAuthoringSystem::anchorToWorld), so a wire can hang off scenery.
	const bool deco   = constraintIsDecorative(type);
	const bool aNamed = a.id < _entity_null_value && (aBody || deco);
	const bool bNamed = b.id < _entity_null_value && (bBody || deco);

	// A decorative wire holds nothing up, so both clicks may be plain world
	// geometry — hanging one between two brush walls is the whole point.
	if (type != CT_KEEPUPRIGHT && !constraintIsDecorative(type))
	{
		if (!aBody && !bBody)
		{
			notify("Needs at least one physics body - both clicks were the world", 2);
			return;
		}
		if (aBody && bBody && a.id == b.id)
		{
			notify("Both clicks are on the same body", 2);
			return;
		}
	}

	anax::Entity* entA = aNamed ? &ms->getEntityByID(a.id) : nullptr;
	anax::Entity* entB = bNamed ? &ms->getEntityByID(b.id) : nullptr;

	PxTransform     poseA(PxIdentity);
	core::vector3df scaleA(1.0f);
	if (entA)
		ConstraintAuthoringSystem::entityPose(*entA, poseA, scaleA);

	const ConstraintDesc& settings = m_settings[type];

	ConstraintAttach ca, cb;
	ca.id = aBody ? a.id : _entity_null_value; ca.point = a.point; ca.normal = a.normal;
	cb.id = bBody ? b.id : _entity_null_value; cb.point = b.point; cb.normal = b.normal;

	// The tool gun's own rules — the authored constraint is what the tool gun
	// would have made from the same two clicks.
	const ConstraintFrames frames = deriveFromClicks(settings, ca, cb, entA ? poseA.p : toPx(a.point));

	ConstraintDesc params = settings; // tool-gun semantics, lengths NOT resolved
	params.type = type;

	const std::string attachA = aNamed ? a.name : std::string();
	const std::string attachB = (bNamed && type != CT_KEEPUPRIGHT) ? b.name : std::string();

	std::array<float, 3> anchorA = { { 0.0f, 0.0f, 0.0f } };
	std::array<float, 3> anchorB = { { 0.0f, 0.0f, 0.0f } };

	PxTransform marker(PxIdentity);

	if (constraintIsLengthType(type))
	{
		anchorA = ConstraintAuthoringSystem::worldToAnchor(entA, a.point);
		anchorB = ConstraintAuthoringSystem::worldToAnchor(entB, b.point);
		marker  = PxTransform(toPx((a.point + b.point) * 0.5f)); // just the icon
	}
	else if (type == CT_SLIDER)
	{
		// The rail through the midpoint; travel and limits measure from here.
		marker = PxTransform(toPx((a.point + b.point) * 0.5f), frames.worldA.q);
	}
	else if (type == CT_KEEPUPRIGHT)
	{
		marker = PxTransform(poseA.p);
	}
	else
	{
		marker = frames.worldA;
	}

	const std::string name = uniqueName(lowerNoSpaces(std::string("c_") + constraintTypeName(type))
		+ "_" + (attachA.empty() ? std::string("world") : attachA)
		+ (type == CT_KEEPUPRIGHT ? std::string() : "_" + (attachB.empty() ? std::string("world") : attachB)));

	// Euler through the exact inverse of Math::EulerToQuaternion, so the
	// resolve at level start rebuilds this very frame.
	const entityid id = spawnConstraint(name, params, attachA, attachB, anchorA, anchorB,
		frames.drive, // a keyless motor or muscle runs, as with the tool gun
		toIrr(marker.p), Math::QuaternionToEuler(marker.q), true);

	if (id >= _entity_null_value)
	{
		notify("Could not spawn constraint.ent", 2);
		return;
	}

	notify(std::string(constraintTypeName(type)) + " created: " + name, 0);
}

std::string ConstraintTool::uniqueName(const std::string& base) const
{
	std::string name = editorUniqueEntityName(base);

	// Queued spawns are not entities yet; step past their names too.
	auto taken = [this](const std::string& n)
	{
		for (const PendingFill& p : m_pending)
			if (p.name == n)
				return true;
		return !WorldManager::Get()->managerSystem()->getEntitiesByName(n).empty();
	};
	for (int n = 2; taken(name) && n < 100000; ++n)
		name = base + "_" + std::to_string(n);
	return name;
}

entityid ConstraintTool::spawnConstraint(const std::string& name, const ConstraintDesc& params,
                                         const std::string& attachA, const std::string& attachB,
                                         const std::array<float, 3>& anchorA, const std::array<float, 3>& anchorB,
                                         int initialDrive, const core::vector3df& markerPos,
                                         const core::vector3df& markerEuler, bool selectWhenDone)
{
	PendingFill p;
	p.id = WorldManager::Get()->spawnEntity(_asset_ent("physics/constraint"), name, false,
		markerPos, markerEuler, core::vector3df(1.0f, 1.0f, 1.0f));

	if (p.id >= _entity_null_value)
		return _entity_null_value;

	p.name         = name;
	p.params       = params;
	p.attachA      = attachA;
	p.attachB      = attachB;
	p.anchorA      = anchorA;
	p.anchorB      = anchorB;
	p.initialDrive = initialDrive;
	p.select       = selectWhenDone;
	m_pending.push_back(p);
	return p.id;
}

void ConstraintTool::fillSpawned()
{
	for (size_t i = 0; i < m_pending.size();)
	{
		PendingFill& p = m_pending[i];

		anax::Entity& e = WorldManager::Get()->managerSystem()->getEntityByID(p.id);
		if (!e.isValid() || !e.hasComponent<ConstraintComponent>())
		{
			// spawnEntity is queued; it lands on the next updateEntityQueues().
			if (++p.ticks > 240)
			{
				notify("The spawned constraint never appeared (is content/entity/physics/constraint.ent missing?)", 2);
				m_pending.erase(m_pending.begin() + i);
				continue;
			}
			++i;
			continue;
		}

		auto& cc = e.getComponent<ConstraintComponent>();
		cc.params       = p.params;
		cc.attachA      = p.attachA;
		cc.attachB      = p.attachB;
		cc.anchorA      = p.anchorA;
		cc.anchorB      = p.anchorB;
		cc.initialDrive = p.initialDrive;
		cc.startEnabled = true;

		if (p.select && m_owner)
		{
			m_owner->setSelectedEntity(p.id);
			g_currentSelectedObjectType = static_cast<unsigned int>(SELECTED_OBJECT_TYPE::ENTITY);
		}

		m_pending.erase(m_pending.begin() + i);
	}
}

void ConstraintTool::applyRepick(const Hit& hit)
{
	const entityid hostId = m_repickHost;
	const int      end    = m_repickEnd;
	cancelRepick();

	auto* ms = WorldManager::Get()->managerSystem();
	anax::Entity& host = ms->getEntityByID(hostId);
	if (!host.isValid() || !host.hasComponent<ConstraintComponent>())
		return;

	auto& cc = host.getComponent<ConstraintComponent>();
	const bool body = hit.id < _entity_null_value && hit.body;

	const std::string& other = end ? cc.attachA : cc.attachB;
	if (body && hit.name == other)
	{
		notify("That body is already the other end", 2);
		return;
	}

	anax::Entity* bodyEntity = body ? &ms->getEntityByID(hit.id) : nullptr;
	(end ? cc.attachB : cc.attachA) = body ? hit.name : std::string();
	(end ? cc.anchorB : cc.anchorA) = ConstraintAuthoringSystem::worldToAnchor(bodyEntity, hit.point);

	notify(std::string("End ") + (end ? "B" : "A") + " re-picked on " + (body ? "'" + hit.name + "'" : std::string("the world")), 0);
}

// --- Drawing --------------------------------------------------------------------------

void ConstraintTool::draw()
{
	if (!wantsClicks() || Engine::Get()->isGameMode())
		return;

	auto* rm = RenderManager::Get();
	const video::SColor ghost(255, 90, 200, 255);
	const video::SColor axleCol(255, 255, 220, 40);

	Hit aim;
	const bool haveAim = EditorViewport::acceptsSceneInput() && pick(aim);

	auto cross = [&](const core::vector3df& p, float s, const video::SColor& c)
	{
		rm->renderLine3DOverlay(Line3D(core::line3df(p - core::vector3df(s, 0, 0), p + core::vector3df(s, 0, 0)), c));
		rm->renderLine3DOverlay(Line3D(core::line3df(p - core::vector3df(0, s, 0), p + core::vector3df(0, s, 0)), c));
		rm->renderLine3DOverlay(Line3D(core::line3df(p - core::vector3df(0, 0, s), p + core::vector3df(0, 0, s)), c));
	};

	// The cursor: cyan on a body, white on the world, orange on a non-physics entity.
	if (haveAim)
	{
		const video::SColor c = aim.id >= _entity_null_value ? video::SColor(255, 240, 240, 240)
			: (aim.body ? ghost : video::SColor(255, 255, 150, 40));
		cross(aim.point, 0.06f, c);
		rm->renderLine3DOverlay(Line3D(core::line3df(aim.point, aim.point + aim.normal * 0.25f), c));
	}

	if (!m_hasFirst)
		return;

	cross(m_first.point, 0.08f, ghost);
	if (haveAim)
		rm->renderLine3DOverlay(Line3D(core::line3df(m_first.point, aim.point), ghost));

	if (m_type == CT_AXIS || m_type == CT_MOTOR)
	{
		core::vector3df n = m_first.normal;
		n.normalize();
		rm->renderLine3DOverlay(Line3D(core::line3df(m_first.point - n * 0.4f, m_first.point + n * 0.4f), axleCol));
	}
}

void ConstraintTool::drawPanel()
{
	// The unique-name prompt can come from a re-pick with the tool closed.
	if (m_renamePending)
	{
		if (m_renameOpenNow)
		{
			ImGui::OpenPopup("Rename for constraint?");
			m_renameOpenNow = false;
		}

		if (ImGui::BeginPopupModal("Rename for constraint?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			const size_t count = WorldManager::Get()->managerSystem()->getEntitiesByName(m_renameHit.name).size();
			if (m_renameHit.name.empty())
				ImGui::TextUnformatted("This body has no name, so a constraint cannot refer to it.");
			else
				ImGui::Text("%d entities are named '%s'. A constraint finds its ends by name,\nso it would attach to whichever comes first.",
					static_cast<int>(count), m_renameHit.name.c_str());

			ImGui::Spacing();
			ImGui::Text("Rename this one to '%s'?", m_renameTo.c_str());
			ImGui::Spacing();

			if (ImGui::Button("Rename", ImVec2(120.0f, 0.0f)))
			{
				anax::Entity& e = WorldManager::Get()->managerSystem()->getEntityByID(m_renameHit.id);
				if (e.isValid() && e.hasComponent<DescriptorComponent>())
				{
					e.getComponent<DescriptorComponent>().name = m_renameTo;
					m_renameHit.name = m_renameTo;
				}
				m_renamePending = false;
				ImGui::CloseCurrentPopup();
				accept(m_renameHit);
			}
			ImGui::SameLine();
			if (ImGui::Button("Use anyway", ImVec2(120.0f, 0.0f)))
			{
				m_renamePending = false;
				ImGui::CloseCurrentPopup();
				accept(m_renameHit);
			}
			ImGui::SameLine();
			if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f)))
			{
				m_renamePending = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
		else if (!m_renameOpenNow)
		{
			// Closed some other way (Esc inside the popup).
			m_renamePending = false;
		}
	}

	if (!m_active)
		return;

	ImGui::SetNextWindowSize(ImVec2(360.0f, 480.0f), ImGuiCond_FirstUseEver);
	bool open = true;
	if (ImGui::Begin("Constraint Tool", &open))
	{
		if (drawConstraintTypeCombo("Type", m_type))
			m_hasFirst = false;

		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextDisabled("%s", constraintHelp(m_type));
		ImGui::TextDisabled("Shift+Click in the viewport. Esc cancels a first click; Esc again leaves the tool.");
		ImGui::PopTextWrapPos();
		ImGui::Separator();

		ImGui::PushItemWidth(-140.0f);
		drawConstraintSettings(m_settings[m_type], CSF_KEYS_FOLD);
		ImGui::PopItemWidth();

		ImGui::Separator();
		if (!m_status.empty())
		{
			const ImVec4 colour = m_statusLevel == 2 ? ImVec4(1.0f, 0.4f, 0.35f, 1.0f)
				: (m_statusLevel == 1 ? ImVec4(1.0f, 0.65f, 0.2f, 1.0f) : ImVec4(0.55f, 0.9f, 0.6f, 1.0f));
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextColored(colour, "%s", m_status.c_str());
			ImGui::PopTextWrapPos();
		}

		if (ImGui::Button("Leave tool (Esc)"))
			open = false;
	}
	ImGui::End();

	if (!open)
		setActive(false);
}
