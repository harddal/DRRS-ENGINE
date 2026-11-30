#include "Weapon_ToolGun.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

// Windows.h defines min/max as macros and this project does not use NOMINMAX.
#undef min
#undef max

#include <IMGUI/imgui.h>

#include "Engine/Engine.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/World/WorldManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Physics/Constraints/ConstraintSettingsUI.h"

// windows.h's MB_RIGHT is a MessageBox flag and silently shadows the mouse
// button enum — see the note in WeaponController.cpp.
#undef MB_RIGHT

using namespace irr;
using namespace physx;

namespace
{
	float s_range = 200.0f;     // units; GMod's tool gun reaches across the map
	int   s_mode  = CT_ROPE;    // static so it survives the weapon being rebuilt

	constexpr float kMessageTime = 2.5f;  // seconds a status line stays up
	constexpr float kTracerTime  = 0.12f; // seconds the click tracer shows

	// trace()'s reason for a ray that hit nothing at all, as opposed to one
	// that hit something it cannot attach to (the crosshair tells them apart).
	const char* const kNothingThere = "Nothing there";

	// Placeholders copied from the existing pack (fire = plasma_rifle/fire,
	// error = rocket_launcher/error, mode = rocket_launcher/beep, undo =
	// minigun/spin_down) — drop real ones over them. Numbered variants
	// <name>1.wav, <name>2.wav, ... are picked at random if present.
	const char* const kSndFire  = "content/sound/weapon/tool_gun/fire";
	const char* const kSndError = "content/sound/weapon/tool_gun/error";
	const char* const kSndUndo  = "content/sound/weapon/tool_gun/undo";
	const char* const kSndMode  = "content/sound/weapon/tool_gun/mode";

	// The muzzle face's centre, in MESH space. Measured on the baked world model
	// at glTF (0, 0.143, 0.465); GltfImport mirrors Z on the way in.
	const core::vector3df kMuzzleLocal(0.0f, 0.143f, -0.465f);

	PxVec3 toPx(const core::vector3df& v)  { return PxVec3(v.X, v.Y, v.Z); }
	core::vector3df toIrr(const PxVec3& v) { return core::vector3df(v.x, v.y, v.z); }

	std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// --- Per-mode settings ---------------------------------------------------------
	// One ConstraintDesc per mode doubles as that mode's settings. Static, so
	// tuning survives the weapon being rebuilt (WeaponController::init).
	ConstraintDesc* settingsTable()
	{
		static ConstraintDesc table[CT_COUNT];
		static bool initialised = false;

		if (!initialised)
		{
			initialised = true;

			// Shared with the editor (ConstraintTypes.h); the tool gun's modes
			// get the numpad keys.
			for (int t = 0; t < CT_COUNT; ++t)
				table[t] = constraintDefaults(t, true);
		}

		return table;
	}
}

// --- Tunables ---------------------------------------------------------------------

float Weapon_ToolGun::range()               { return s_range; }
void  Weapon_ToolGun::setRange(float units) { s_range = std::max(2.0f, units); }
int   Weapon_ToolGun::mode()                { return s_mode; }

bool Weapon_ToolGun::setMode(int type)
{
	if (type < 0 || type >= CT_COUNT)
		return false;
	s_mode = type;
	return true;
}

// --- PlayerWeapon -----------------------------------------------------------------

void Weapon_ToolGun::precache()
{
}

void Weapon_ToolGun::init()
{
	m_descriptor.name = "Player_Weapon_ToolGun";
	m_descriptor.id = _entity_null_value;

	m_weapon_type = WEAP_TOOLGUN;

	// tool_gun.glb is baked at real size (0.55 units, origin at the grip
	// centre — see kMuzzleLocal), so it is held at scale 1 like a pistol: grip
	// low right and off the bottom of the screen, the top of the gun ~7 degrees
	// under the crosshair at the default 72 degree FOV. Computed, not yet seen
	// in game — tune with F2. The gravity-gun stand-in (centre origin, 1.0
	// long) would sit too far forward under these numbers.
	m_viewPositionOffset = irr::core::vector3df(0.1600f, -0.2600f, 0.2000f);
	m_viewRotationOffset = irr::core::vector3df(0.0f, 180.0f, 0.0f);
	m_viewScaleOffset    = irr::core::vector3df(1.0f, 1.0f, 1.0f);

	// Checked through the filesystem so a missing model does not log a load
	// error on every init.
	m_mesh.mesh = _asset_glb("player/weapon/world_model/tool_gun");
	{
		auto* device = RenderManager::Get()->device();
		if (!device || !device->getFileSystem()->existFile(m_mesh.mesh.c_str()))
			m_mesh.mesh = _asset_glb("player/weapon/world_model/gravity_gun");
	}

	m_mesh.trimesh = RenderManager::Get()->loadMesh(m_mesh.mesh);

	const bool usingStandIn = (m_mesh.trimesh == nullptr);
	if (usingStandIn)
	{
		spdlog::warn("Weapon_ToolGun::init(): failed to load mesh \"{}\", stand-in mesh loaded", m_mesh.mesh);
		m_mesh.trimesh = RenderManager::Get()->sceneManager()->getMesh("content/mesh/primitive/double_tetrahedron.obj");
	}

	m_mesh.node = RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(m_mesh.trimesh, nullptr, m_descriptor.id);

	if (usingStandIn)
		m_mesh.node->setMaterialTexture(0, RenderManager::Get()->driver()->getTexture("content/texture/color/magenta.png"));

	m_mesh.node->setMaterialFlag(irr::video::EMF_BILINEAR_FILTER, true);
	m_mesh.node->setMaterialFlag(irr::video::EMF_TRILINEAR_FILTER, true);
	m_mesh.node->setMaterialFlag(irr::video::EMF_ANISOTROPIC_FILTER, true);
	m_mesh.node->setMaterialFlag(irr::video::EMF_ANTI_ALIASING, true);
	m_mesh.node->setMaterialFlag(irr::video::EMF_USE_MIP_MAPS, true);

	enableIdleBreathing(1.0f);

	m_mesh.node->setScale(m_viewScaleOffset);

	auto perpixelMat = ShaderMaterialManager::get("phong_perpixel");
	if (perpixelMat != irr::video::EMT_SOLID)
		m_mesh.node->setMaterialType(perpixelMat);

	for (auto i = 0U; i < m_mesh.node->getMaterialCount(); i++)
	{
		m_mesh.node->getMaterial(i).Shininess = 0.f;
		m_mesh.node->getMaterial(i).SpecularColor.setAlpha(0);
	}

	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

	if (!player.isValid())
	{
		spdlog::error("In function Weapon_ToolGun::init() -> getEntityByName(\"player\") : Entity 'player' does not exist");
		return;
	}

	if (player.hasComponent<CameraComponent>())
	{
		m_mesh.node->setParent(player.getComponent<CameraComponent>().camera);

		m_mesh.node->setPosition(m_viewPositionOffset);
		m_mesh.node->setRotation(m_viewRotationOffset);
	}
	else
	{
		spdlog::error("In function Weapon_ToolGun::init() -> player.getComponent<CameraComponent>() : Entity 'player' does not have specified component");
	}

	RenderManager::Get()->registerViewmodelNode(m_mesh.node);
	m_mesh.node->setVisible(false);
}

void Weapon_ToolGun::destroy()
{
	cancel();
	m_menuOpen = false;
	m_undo.clear();

	RenderManager::Get()->unregisterViewmodelNode(m_mesh.node);
	m_mesh.node->remove();

	WorldManager::Get()->freeEntityID(m_descriptor.id);
}

void Weapon_ToolGun::update()
{
	if (!m_mesh.node || !m_mesh.node->isVisible())
		return;

	const float dt = core::clamp(Engine::Get()->getDeltaTime() * 0.001f, 0.0001f, 0.1f);

	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	if (!player.isValid() || !player.hasComponent<CameraComponent>())
		return;

	auto* camera = player.getComponent<CameraComponent>().camera;

	const core::vector3df eye     = camera->getAbsolutePosition();
	const core::vector3df forward = (camera->getTarget() - eye).normalize();

	auto* input = InputManager::Get();

	// --- Menu (hold T) ---------------------------------------------------------
	// Read THROUGH the input lock, because opening the menu is what sets the
	// lock (InventoryController folds wantsCursor() in after this update).
	// Never while the console is up: typing a 't' there is not a request.
	const bool menuKey = input->isKeyPressed(KEY_T, true) && !Engine::Get()->isDebugConsoleVisible();
	if (menuKey && !m_menuOpen)
		input->centerMouse();
	m_menuOpen = menuKey;

	if (m_menuOpen)
	{
		// Track the buttons through the lock as well, so a click made inside
		// the menu is not read as a trigger pull the moment the menu closes.
		m_attackWas = input->isMouseButtonPressed(MOUSE_BUTTON::MB_LEFT, true);
		m_altWas    = input->isMouseButtonPressed(MOUSE_BUTTON::MB_RIGHT, true);
		drawHud(dt);
		return;
	}

	// A first click on a prop that has since gone (fractured, deleted).
	if (m_hasFirst)
	{
		Hit unused;
		if (!firstClickWorld(unused))
		{
			cancel();
			notify("The first object is gone", true);
		}
	}

	// --- Buttons (edge-triggered by hand) -------------------------------------
	const bool attack = input->isMouseButtonPressed(MOUSE_BUTTON::MB_LEFT);
	const bool alt    = input->isMouseButtonPressed(MOUSE_BUTTON::MB_RIGHT);
	const bool rel    = input->isActionPressed("reload");
	const bool undoK  = input->isKeyPressed(KEY_Z);

	const bool attackPressed = attack && !m_attackWas;
	const bool altPressed    = alt    && !m_altWas;
	const bool reloadPressed = rel    && !m_reloadWas;
	const bool undoPressed   = undoK  && !m_undoWas;

	m_attackWas = attack;
	m_altWas    = alt;
	m_reloadWas = rel;
	m_undoWas   = undoK;

	if (altPressed && m_hasFirst)
	{
		cancel();
		notify("Cancelled", false);
	}

	if (undoPressed)
		undo();

	if (reloadPressed)
		removeOnAimed(eye, forward, input->isKeyPressed(KEYBOARD_KEY::KEY_LSHIFT));

	if (attackPressed)
	{
		Hit hit;
		std::string why;
		if (trace(eye, forward, hit, why))
		{
			m_tracerFrom = muzzleWorld();
			m_tracerTo   = hit.point;
			m_tracerAge  = 0.0f;

			click(hit, eye);
		}
		else
		{
			notify(why, true);
		}
	}

	drawPreview(eye, forward);
	drawTracer(dt);

	// What the crosshair is over decides its colour, so a click's result is
	// known before it is made.
	{
		Hit aim;
		std::string why;
		CrosshairTarget target = CROSSHAIR_WORLD;
		if (trace(eye, forward, aim, why))
			target = aim.actor ? CROSSHAIR_PROP : CROSSHAIR_WORLD;
		else
			target = (why == kNothingThere) ? CROSSHAIR_NONE : CROSSHAIR_INVALID;

		drawCrosshair(target);
	}

	drawHud(dt);
}

void Weapon_ToolGun::equip()
{
	m_mesh.node->setVisible(true);

	resetViewKick();
	playEquipSound();

	// The click that picked the gun from the bar is not a request to it.
	auto* input = InputManager::Get();
	m_attackWas = input->isMouseButtonPressed(MOUSE_BUTTON::MB_LEFT, true);
	m_altWas    = input->isMouseButtonPressed(MOUSE_BUTTON::MB_RIGHT, true);
	m_reloadWas = input->isActionPressed("reload");
	m_undoWas   = input->isKeyPressed(KEY_Z);

	addViewKick(
		irr::core::vector3df(0.0f, -0.10f, -0.06f),
		irr::core::vector3df(-12.0f, 0.0f, 6.0f));
}

void Weapon_ToolGun::unequip()
{
	cancel();
	m_menuOpen = false;
	m_mesh.node->setVisible(false);
}

void Weapon_ToolGun::ownerDied()
{
	cancel();
	m_menuOpen = false;
}

void Weapon_ToolGun::idle()   {}
void Weapon_ToolGun::move()   {}

// Driven from update(): clicks are edge-detected there.
void Weapon_ToolGun::fire()   {}

// Edge-detected in update() — WeaponController calls this every frame the
// action is held, which would remove on a loop.
void Weapon_ToolGun::reload() {}

bool Weapon_ToolGun::wantsCursor() const
{
	return m_menuOpen && m_mesh.node && m_mesh.node->isVisible();
}

// --- Aiming -----------------------------------------------------------------------

bool Weapon_ToolGun::trace(const core::vector3df& eye, const core::vector3df& forward,
                           Hit& out, std::string& why) const
{
	out = Hit();

	const RaycastData ray = PhysicsManager::Get()->raycast(eye, forward, s_range, RHG_ANY_HIT, RHG_CHARACTER);
	if (!ray.hit || !ray.data.hasBlock)
	{
		why = kNothingThere;
		return false;
	}

	out.point  = toIrr(ray.data.block.position);
	out.normal = toIrr(ray.data.block.normal);

	PxRigidActor* actor = ray.data.block.actor;
	if (!actor || !actor->is<PxRigidDynamic>())
		return true; // the world, or a static that might as well be

	// PhysicsSystem stores the DescriptorComponent id in userData. Insist the
	// entity's PhysicsComponent owns this very actor, as the gravity gun does.
	const entityid id = static_cast<entityid>(reinterpret_cast<std::uintptr_t>(actor->userData));
	if (id >= _entity_null_value)
	{
		why = "Can't attach to that";
		return false;
	}

	anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);
	if (!entity.isValid() || !entity.hasComponent<PhysicsComponent>()
		|| reinterpret_cast<PxRigidActor*>(entity.getComponent<PhysicsComponent>().actor) != actor)
	{
		why = "Can't attach to that";
		return false;
	}

	out.id    = id;
	out.actor = actor;
	return true;
}

bool Weapon_ToolGun::firstClickWorld(Hit& out) const
{
	out = m_first;

	if (!m_first.actor)
		return true;

	anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByID(m_first.id);
	if (!entity.isValid() || !entity.hasComponent<PhysicsComponent>()
		|| reinterpret_cast<PxRigidActor*>(entity.getComponent<PhysicsComponent>().actor) != m_first.actor
		|| !m_first.actor->getScene())
		return false;

	const PxTransform pose = m_first.actor->getGlobalPose();
	out.point  = toIrr(pose.transform(m_firstLocalPoint));
	out.normal = toIrr(pose.rotate(m_firstLocalNormal));
	return true;
}

// --- Actions ----------------------------------------------------------------------

void Weapon_ToolGun::click(const Hit& hit, const core::vector3df& /*eye*/)
{
	ConstraintDesc& settings = settingsTable()[s_mode];
	const char* name = constraintTypeName(s_mode);

	addViewKick(
		irr::core::vector3df(0.0f, 0.0f, -0.012f),
		irr::core::vector3df(-1.2f, 0.0f, 0.0f));

	// One click: keep upright holds a prop against the world.
	if (s_mode == CT_KEEPUPRIGHT)
	{
		if (!hit.actor)
		{
			notify("Keep Upright: click a physics prop", true);
			return;
		}

		ConstraintManager::Attach a;
		a.id = hit.id; a.point = hit.point; a.normal = hit.normal;

		std::string error;
		const ConstraintHandle h = ConstraintManager::get().create(settings, a, a, &error);
		if (h == kNoConstraint)
		{
			notify(std::string(name) + ": " + error, true);
			return;
		}

		m_undo.push_back(h);
		notify(std::string(name) + " added", false);
		playSound(kSndFire, 0.7f);
		return;
	}

	if (!m_hasFirst)
	{
		m_first    = hit;
		m_hasFirst = true;

		if (hit.actor)
		{
			const PxTransform pose = hit.actor->getGlobalPose();
			m_firstLocalPoint  = pose.transformInv(toPx(hit.point));
			m_firstLocalNormal = pose.rotateInv(toPx(hit.normal));
		}

		notify(std::string(name) + ": now click the second point", false);
		playSound(kSndFire, 0.5f);
		return;
	}

	Hit first;
	if (!firstClickWorld(first))
	{
		cancel();
		notify("The first object is gone", true);
		return;
	}

	ConstraintManager::Attach a, b;
	a.id = first.id; a.point = first.point; a.normal = first.normal;
	b.id = hit.id;   b.point = hit.point;   b.normal = hit.normal;

	std::string error;
	const ConstraintHandle h = ConstraintManager::get().create(settings, a, b, &error);

	m_hasFirst = false;

	if (h == kNoConstraint)
	{
		notify(std::string(name) + ": " + error, true);
		return;
	}

	m_undo.push_back(h);
	notify(std::string(name) + " created", false);
	playSound(kSndFire, 0.7f);
}

void Weapon_ToolGun::cancel()
{
	m_hasFirst = false;
	m_first    = Hit();
}

void Weapon_ToolGun::undo()
{
	while (!m_undo.empty())
	{
		const ConstraintHandle h = m_undo.back();
		m_undo.pop_back();

		const int type = ConstraintManager::get().type(h);
		if (type >= 0 && ConstraintManager::get().remove(h))
		{
			notify(std::string("Undone: ") + constraintTypeName(type), false);
			playSound(kSndUndo, 0.6f);
			return;
		}
	}

	notify("Nothing to undo", true);
}

void Weapon_ToolGun::removeOnAimed(const core::vector3df& eye, const core::vector3df& forward, bool allTypes)
{
	Hit hit;
	std::string why;
	if (!trace(eye, forward, hit, why) || !hit.actor)
	{
		notify("Aim at a physics prop to remove its constraints", true);
		return;
	}

	const int removed = ConstraintManager::get().removeAllOn(hit.id, allTypes ? -1 : s_mode);
	if (removed == 0)
	{
		notify(allTypes ? std::string("No constraints on that")
		                : std::string("No ") + constraintTypeName(s_mode) + " on that", true);
		return;
	}

	notify("Removed " + std::to_string(removed) + " constraint" + (removed == 1 ? "" : "s"), false);
	playSound(kSndUndo, 0.6f);
}

void Weapon_ToolGun::notify(const std::string& message, bool error)
{
	m_message      = message;
	m_messageAge   = 0.0f;
	m_messageError = error;

	if (error)
		playSound(kSndError, 0.6f);
}

void Weapon_ToolGun::playSound(const char* basePath, float volume)
{
	if (SoundManager::Get() && SoundManager::Get()->sound())
		SoundManager::Get()->sound()->playRandomized2D(basePath, 0.04f, 2, volume, "toolgun");
}

// --- Drawing ----------------------------------------------------------------------

void Weapon_ToolGun::drawPreview(const core::vector3df& eye, const core::vector3df& forward)
{
	if (!m_hasFirst)
		return;

	Hit first;
	if (!firstClickWorld(first))
		return;

	auto* rm = RenderManager::Get();
	const video::SColor color(255, 90, 200, 255);

	// Where the second click would land.
	Hit aim;
	std::string why;
	const core::vector3df end = trace(eye, forward, aim, why) ? aim.point : eye + forward * 4.0f;

	rm->renderLine3D(Line3D(core::line3df(first.point, end), color));

	// The first point, and for axis types the axle it will turn about.
	const float s = 0.06f;
	rm->renderLine3D(Line3D(core::line3df(first.point - core::vector3df(s, 0, 0), first.point + core::vector3df(s, 0, 0)), color));
	rm->renderLine3D(Line3D(core::line3df(first.point - core::vector3df(0, s, 0), first.point + core::vector3df(0, s, 0)), color));
	rm->renderLine3D(Line3D(core::line3df(first.point - core::vector3df(0, 0, s), first.point + core::vector3df(0, 0, s)), color));

	if (s_mode == CT_AXIS || s_mode == CT_MOTOR)
	{
		core::vector3df n = first.normal;
		n.normalize();
		rm->renderLine3D(Line3D(core::line3df(first.point - n * 0.4f, first.point + n * 0.4f),
		                        video::SColor(255, 255, 220, 40)));
	}
}

core::vector3df Weapon_ToolGun::muzzleWorld()
{
	// update() runs before the camera and the viewmodel have had their absolute
	// transforms rebuilt for this frame; refresh the chain so the tracer leaves
	// the muzzle rather than where it was last frame.
	if (scene::ISceneNode* parent = m_mesh.node->getParent())
		parent->updateAbsolutePosition();
	m_mesh.node->updateAbsolutePosition();

	core::vector3df p = kMuzzleLocal;
	m_mesh.node->getAbsoluteTransformation().transformVect(p);
	return p;
}

// The shared precise crosshair (PlayerWeapon::drawPreciseCrosshair), coloured
// by what a click would attach to.
void Weapon_ToolGun::drawCrosshair(CrosshairTarget target)
{
	video::SColor ink;
	switch (target)
	{
	case CROSSHAIR_PROP:    ink = video::SColor(255,  90, 230, 255); break; // attaches to the prop
	case CROSSHAIR_WORLD:   ink = video::SColor(255, 245, 245, 245); break; // anchors to the world
	case CROSSHAIR_INVALID: ink = video::SColor(255, 255,  80,  70); break; // cannot attach
	default:                ink = video::SColor(140, 245, 245, 245); break; // out of range
	}

	drawPreciseCrosshair(ink);
}

void Weapon_ToolGun::drawTracer(float dt)
{
	if (m_tracerAge >= kTracerTime)
		return;

	RenderManager::Get()->renderLine3D(Line3D(core::line3df(m_tracerFrom, m_tracerTo),
	                                          video::SColor(255, 150, 230, 255)));
	m_tracerAge += dt;
}

void Weapon_ToolGun::drawHud(float dt)
{
	auto* rm = RenderManager::Get();
	const auto& cfg = rm->getConfiguration();

	const int line = static_cast<int>(cfg.height * 0.028f);
	const int y    = static_cast<int>(cfg.height * 0.80f);
	const s32 w    = static_cast<s32>(cfg.width);

	const std::string title = std::string("TOOL: ") + constraintTypeName(s_mode)
		+ "      hold T menu    Z undo    R remove (SHIFT all)";

	rm->renderText2D(widen(title).c_str(), TEXT_DEFAULT_FONT::SMALL,
		core::rect<s32>(0, y, w, y + line), video::SColor(200, 200, 225, 245), true, true);

	std::string status;
	video::SColor color(220, 200, 225, 245);

	if (m_messageAge < kMessageTime)
	{
		status = m_message;
		const u32 a = static_cast<u32>(230.0f * core::clamp((kMessageTime - m_messageAge) / 0.5f, 0.0f, 1.0f));
		color = m_messageError ? video::SColor(a, 255, 120, 100) : video::SColor(a, 140, 230, 160);
		m_messageAge += dt;
	}
	else if (m_hasFirst)
	{
		status = std::string(constraintTypeName(s_mode)) + ": click the second point   (ALT-FIRE cancels)";
	}

	if (!status.empty())
	{
		rm->renderText2D(widen(status).c_str(), TEXT_DEFAULT_FONT::SMALL,
			core::rect<s32>(0, y + line, w, y + line * 2), color, true, true);
	}
}

// Once per rendered frame, from WeaponController::updateUI().
void Weapon_ToolGun::drawUI()
{
	if (!wantsCursor())
		return;

	ConstraintDesc* table = settingsTable();

	const ImGuiViewport* viewport = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSize(ImVec2(680.0f, 520.0f), ImGuiCond_Always);

	const ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings
		| ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove;

	if (!ImGui::Begin("Tool Gun  (release T to close)", nullptr, flags))
	{
		ImGui::End();
		return;
	}

	// --- Modes ---------------------------------------------------------------------
	ImGui::BeginChild("modes", ImVec2(170.0f, 0.0f), ImGuiChildFlags_Borders);
	for (int type : kConstraintMenuOrder)
	{
		if (ImGui::Selectable(constraintTypeName(type), s_mode == type) && s_mode != type)
		{
			s_mode = type;
			cancel();
			playSound(kSndMode, 0.5f);
		}
	}
	ImGui::EndChild();

	ImGui::SameLine();

	// --- Settings ------------------------------------------------------------------
	ImGui::BeginChild("settings", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);

	ConstraintDesc& s = table[s_mode];
	const int t = s_mode;

	ImGui::TextUnformatted(constraintTypeName(t));
	ImGui::Separator();
	ImGui::PushTextWrapPos(0.0f);
	ImGui::TextDisabled("%s", constraintHelp(t));
	ImGui::PopTextWrapPos();
	ImGui::Spacing();

	ImGui::PushItemWidth(-170.0f);

	// Shared with the editor's constraint inspector and Constraint Tool.
	drawConstraintSettings(s, CSF_NONE);

	ImGui::PopItemWidth();

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::TextDisabled("%d constraint(s) in the world", ConstraintManager::get().count());

	ImGui::EndChild();

	ImGui::End();
}
