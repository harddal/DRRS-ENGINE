#include "Bindings.h"

#include <anax/anax.hpp>

#include "Engine/Engine.h"
#include "Engine/Prop/PropManager.h"
#include "ScriptExceptions.h"
#include "Engine/Resource/FilePaths.h"

// ---------------------------------------------------------------------------
// transform:: on a static prop
//
// A prop script's hooks are handed propHandleFromId(prop.id), not an entity id
// (see Types.h). The tag bit puts prop handles outside the entity id space, so
// a handle arriving here is never ambiguous -- it cannot mean "entity <n>".
// Rather than fail, the transform:: bindings forward it to the prop:: function
// of the same name, which is what the caller meant: every one of the eight has
// an exact prop equivalent. That is what lets the shared object scripts
// (rotator, bobber, oscillator, sway, scale_pulse, elevator, sliding_door) run
// on props as well as entities.
//
// Bindings with no prop equivalent -- light::, entity::kill, setParent -- still
// reject a handle, and say why once (logScriptIdError).
// ---------------------------------------------------------------------------
static irr::core::vector3df AS_Prop_GetPosition(entityid h);
static irr::core::vector3df AS_Prop_GetRotation(entityid h);
static irr::core::vector3df AS_Prop_GetScale(entityid h);
static void AS_Prop_SetPosition(entityid h, irr::core::vector3df v);
static void AS_Prop_SetRotation(entityid h, irr::core::vector3df v);
static void AS_Prop_SetScale(entityid h, irr::core::vector3df v);
static void AS_Prop_Move(entityid h, irr::core::vector3df v);
static void AS_Prop_Rotate(entityid h, irr::core::vector3df v);

static irr::core::vector3df AS_Get_Entity_Position(entityid e)
{
    if (isPropHandle(e)) return AS_Prop_GetPosition(e);

    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

        if (!entity.isValid())
            throw ex_ent_invalid_name;

        if (entity.hasComponent<TransformComponent>())
            return entity.getComponent<TransformComponent>().getPosition();

        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Get_Entity_Position");
    }

    return irr::core::vector3df();
}

static irr::core::vector3df AS_Get_Entity_Rotation(entityid e)
{
    if (isPropHandle(e)) return AS_Prop_GetRotation(e);

    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

        if (!entity.isValid())
            throw ex_ent_invalid_name;

        if (entity.hasComponent<TransformComponent>())
            return entity.getComponent<TransformComponent>().getRotation();

        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Get_Entity_Rotation");
    }

    return irr::core::vector3df();
}

static irr::core::vector3df AS_Get_Entity_Scale(entityid e)
{
    if (isPropHandle(e)) return AS_Prop_GetScale(e);

    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

        if (!entity.isValid())
            throw ex_ent_invalid_name;

        if (entity.hasComponent<TransformComponent>())
            return entity.getComponent<TransformComponent>().getScale();

        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Get_Entity_Scale");
    }

    return irr::core::vector3df();
}

static void AS_Set_Entity_Position(entityid e, irr::core::vector3df v)
{
    if (isPropHandle(e)) { AS_Prop_SetPosition(e, v); return; }

    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

        if (!entity.isValid())
            throw ex_ent_invalid_name;

        if (entity.hasComponent<TransformComponent>())
            entity.getComponent<TransformComponent>().setPosition(v);
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Set_Entity_Position");
    }
}

static void AS_Set_Entity_Rotation(entityid e, irr::core::vector3df v)
{
    if (isPropHandle(e)) { AS_Prop_SetRotation(e, v); return; }

    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

        if (!entity.isValid())
            throw ex_ent_invalid_name;

        if (entity.hasComponent<TransformComponent>())
            entity.getComponent<TransformComponent>().setRotation(v);
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Set_Entity_Rotation");
    }
}

static void AS_Set_Entity_Scale(entityid e, irr::core::vector3df v)
{
    if (isPropHandle(e)) { AS_Prop_SetScale(e, v); return; }

    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

        if (!entity.isValid())
            throw ex_ent_invalid_name;

        if (entity.hasComponent<TransformComponent>())
            entity.getComponent<TransformComponent>().setScale(v);
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Set_Entity_Scale");
    }
}

static void AS_Move_Entity(entityid e, irr::core::vector3df v)
{
    if (isPropHandle(e)) { AS_Prop_Move(e, v); return; }

    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

        if (!entity.isValid())
            throw ex_ent_invalid_name;

        if (entity.hasComponent<TransformComponent>()) {
            entity.getComponent<TransformComponent>().setPosition(entity.getComponent<TransformComponent>().getPosition() + v);
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) 
    {
        logScriptIdError(ex.what(), e, "AS_Move_Entity");
    }
}

static void AS_Rotate_Entity(entityid e, irr::core::vector3df v)
{
    if (isPropHandle(e)) { AS_Prop_Rotate(e, v); return; }

    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

        if (!entity.isValid())
            throw ex_ent_invalid_name;

        if (entity.hasComponent<TransformComponent>()) {
            entity.getComponent<TransformComponent>().setRotation(entity.getComponent<TransformComponent>().getRotation() + v);
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Rotate_Entity");
    }
}

static std::string AS_Get_Entity_Name_By_ID(entityid id) { return WorldManager::Get()->managerSystem()->getNameByID(id); }
static int AS_Get_Entity_ID_By_Name(std::string& name) { return WorldManager::Get()->managerSystem()->getIDByName(name); }

// False for an id entity::spawn() has only just returned: that entity is queued.
static bool AS_Entity_Exists(entityid id)
{
    for (auto& entity : WorldManager::Get()->managerSystem()->getEntities())
    {
        if (entity.isValid() && entity.getComponent<DescriptorComponent>().id == id)
            return true;
    }

    return false;
}

static void AS_Set_Entity_Parent(entityid child, entityid parent)
{
    try {
        auto& child_entity = WorldManager::Get()->managerSystem()->getEntityByID(child);
        if (!child_entity.isValid())
            throw ex_ent_invalid_name;

        auto& parent_entity = WorldManager::Get()->managerSystem()->getEntityByID(parent);
        if (!parent_entity.isValid())
            throw ex_ent_invalid_name;

        if (child_entity.hasComponent<TransformComponent>() &&
            parent_entity.hasComponent<TransformComponent>()) {
			parent_entity.getComponent<TransformComponent>().addChild(child_entity.getComponent<TransformComponent>().node);
        }
        else {
            throw ex_ent_invalid_comp;
        }
    }
    catch (std::exception& ex)
    {
        spdlog::error(std::string(ex.what()) + "\'" + std::to_string(child) + ", " + std::to_string(parent) + "\'" + " Failed to set entity parent in: ScriptBindings::AS_Set_Entity_Parent");
    }
}

static void AS_Set_Camera_To_Entity(entityid child)
{
	try {
		auto& child_entity = WorldManager::Get()->managerSystem()->getEntityByID(child);
		if (!child_entity.isValid())
		{
			throw ex_ent_invalid_name;
		}

		if (child_entity.hasComponent<TransformComponent>())
		{
			auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

			if (!player.isValid())
			{
				player = WorldManager::Get()->managerSystem()->getEntityByName("freecamera");
				if (!player.isValid())
				{
					throw ex_ent_invalid_name;
				}
			}

			//player.getComponent<TransformComponent>().addChild(child_entity.getComponent<TransformComponent>().node);

			// BUG: Doens't fully work entity lags behind camera rotation
			player.getComponent<CameraComponent>().camera->addChild(child_entity.getComponent<TransformComponent>().node);
			child_entity.getComponent<TransformComponent>().isChild = true;
			
		}
		else {
			throw ex_ent_invalid_comp;
		}
	}
	catch (std::exception& ex)
	{
		spdlog::error(std::string(ex.what()) + "\'" + std::to_string(child) + "\'" + " Failed to set camera to parent in: ScriptBindings::AS_Set_Camera_To_Entity");
	}
}

static entityid AS_Spawn_Entity_0(std::string e)
{
	// DEBUG: Do not use '_asset_ent' macro here as it converts the string 'e' to a string, causing AS to not call the function
	return WorldManager::Get()->spawnEntity(g_entity_path + e + std::string(".ent"));
}

static entityid AS_Spawn_Entity_1(std::string e, irr::core::vector3df p)
{
	// DEBUG: Do not use '_asset_ent' macro here as it converts the string 'e' to a string, causing AS to not call the function
    return WorldManager::Get()->spawnEntity(g_entity_path + e + std::string(".ent"), "", false, p);
}

static entityid AS_Spawn_Entity_2(std::string e, irr::core::vector3df p, irr::core::vector3df r)
{
	// DEBUG: Do not use '_asset_ent' macro here as it converts the string 'e' to a string, causing AS to not call the function
    return WorldManager::Get()->spawnEntity(g_entity_path + e + std::string(".ent"), "", false, p, r);
}

static entityid AS_Spawn_Entity_3(std::string e, irr::core::vector3df p, irr::core::vector3df r, irr::core::vector3df s)
{
	// DEBUG: Do not use '_asset_ent' macro here as it converts the string 'e' to a string, causing AS to not call the function
    return WorldManager::Get()->spawnEntity(g_entity_path + e + std::string(".ent"), "", false, p, r, s);
}

static void AS_Kill_Entity_By_ID(entityid e)
{
    WorldManager::Get()->killEntityByID(e);
}

static void AS_Kill_Entity_By_Name(std::string& name)
{
    WorldManager::Get()->killEntityByName(name);
}

static void AS_Camera_SwitchTo(entityid id)
{
	WorldManager::Get()->cameraSystem()->switchToCamera(id);
}

static void AS_Camera_SwitchTo_Name(std::string name)
{
	WorldManager::Get()->cameraSystem()->switchToCamera(WorldManager::Get()->managerSystem()->getIDByName(name));
}

static void AS_Camera_SwitchToPlayer()
{
	WorldManager::Get()->cameraSystem()->switchToPlayerCamera();
}

// ---------------------------------------------------------------------------
// sign:: -- the dynamic sign system's script surface.
//
// Every setter does the same two things: assign a field and raise `dirty`.
// SignSystem rebuilds the glyph geometry on its next pass, so a script can
// retype a sign as often as it likes without touching the renderer. That is
// what makes a countdown, a scoreboard or an updating hint possible.
// ---------------------------------------------------------------------------

static std::string AS_Sign_GetText(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<SignComponent>()) {
            const auto& sign = entity.getComponent<SignComponent>();
            std::string out;
            for (size_t i = 0; i < sign.lines.size(); ++i) {
                if (i) out += "\n";
                out += sign.lines[i];
            }
            return out;
        }
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Sign_GetText");
    }
    return std::string();
}

static void AS_Sign_SetText(entityid e, std::string& text)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<SignComponent>()) {
            auto& sign = entity.getComponent<SignComponent>();
            // Split on newlines: the component stores one string per line
            // because cereal's XML normalises whitespace and would eat an
            // embedded \n on the way back out of a .ent or a save.
            sign.lines.clear();
            std::string line;
            for (size_t i = 0; i < text.size(); ++i) {
                const char ch = text[i];
                if (ch == '\n') { sign.lines.push_back(line); line.clear(); }
                else if (ch != '\r') { line += ch; }
            }
            sign.lines.push_back(line);
            sign.dirty = true;
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Sign_SetText");
    }
}

static void AS_Sign_SetColor(entityid e, irr::core::vector3df v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<SignComponent>()) {
            auto& sign = entity.getComponent<SignComponent>();
            sign.color.r = v.X; sign.color.g = v.Y; sign.color.b = v.Z;
            sign.dirty = true;   // the tint rides MaterialTypeParams, set on rebuild
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Sign_SetColor");
    }
}

static irr::core::vector3df AS_Sign_GetColor(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<SignComponent>()) {
            const auto& sign = entity.getComponent<SignComponent>();
            return irr::core::vector3df(sign.color.r, sign.color.g, sign.color.b);
        }
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Sign_GetColor");
    }
    return irr::core::vector3df(1.0f, 1.0f, 1.0f);
}

static void AS_Sign_SetCapHeight(entityid e, float metres)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<SignComponent>()) {
            auto& sign = entity.getComponent<SignComponent>();
            sign.capHeight = metres;   // METRES, independent of the board's scale
            sign.dirty = true;
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Sign_SetCapHeight");
    }
}

static float AS_Light_GetRadius(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>())
            return entity.getComponent<LightComponent>().radius;
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_GetRadius");
    }
    return 0.0f;
}

static void AS_Light_SetRadius(entityid e, float v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>()) {
            auto& light = entity.getComponent<LightComponent>();
            light.radius = v;
            light.update();
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_SetRadius");
    }
}

static float AS_Light_GetOuterCone(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>())
            return entity.getComponent<LightComponent>().outerCone;
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_GetOuterCone");
    }
    return 0.0f;
}

static void AS_Light_SetOuterCone(entityid e, float v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>()) {
            auto& light = entity.getComponent<LightComponent>();
            light.outerCone = v;
            light.update();
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_SetOuterCone");
    }
}

static float AS_Light_GetInnerCone(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>())
            return entity.getComponent<LightComponent>().innerCone;
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_GetInnerCone");
    }
    return 0.0f;
}

static void AS_Light_SetInnerCone(entityid e, float v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>()) {
            auto& light = entity.getComponent<LightComponent>();
            light.innerCone = v;
            light.update();
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_SetInnerCone");
    }
}

static float AS_Light_GetFalloff(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>())
            return entity.getComponent<LightComponent>().falloff;
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_GetFalloff");
    }
    return 0.0f;
}

static void AS_Light_SetFalloff(entityid e, float v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>()) {
            auto& light = entity.getComponent<LightComponent>();
            light.falloff = v;
            light.update();
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_SetFalloff");
    }
}

static irr::core::vector3df AS_Light_GetColor(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>()) {
            auto& c = entity.getComponent<LightComponent>().color_diffuse;
            return irr::core::vector3df(c.r, c.g, c.b);
        }
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_GetColor");
    }
    return irr::core::vector3df();
}

static void AS_Light_SetColor(entityid e, irr::core::vector3df v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>()) {
            auto& light = entity.getComponent<LightComponent>();
            light.color_diffuse.r = v.X; light.color_diffuse.g = v.Y; light.color_diffuse.b = v.Z;
            light.update();
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_SetColor");
    }
}

static irr::core::vector3df AS_Light_GetOffset(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>())
            return entity.getComponent<LightComponent>().offset;
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_GetOffset");
    }
    return irr::core::vector3df();
}

static void AS_Light_SetOffset(entityid e, irr::core::vector3df v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>()) {
            auto& light = entity.getComponent<LightComponent>();
            light.offset = v;
            light.update();
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_SetOffset");
    }
}

static bool AS_Light_GetVisible(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>())
            return entity.getComponent<LightComponent>().visible;
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_GetVisible");
    }
    return false;
}

static void AS_Light_SetVisible(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>()) {
            auto& light = entity.getComponent<LightComponent>();
            light.visible = v;
            light.update();
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_SetVisible");
    }
}

static int AS_Light_GetType(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>())
            return static_cast<int>(entity.getComponent<LightComponent>().type);
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_GetType");
    }
    return 0;
}

static void AS_Light_SetType(entityid e, int v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>()) {
            auto& light = entity.getComponent<LightComponent>();
            light.type = static_cast<LIGHT_TYPE>(v);
            light.update();
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_SetType");
    }
}

static int AS_Light_GetMode(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>())
            return static_cast<int>(entity.getComponent<LightComponent>().mode);
        throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_GetMode");
    }
    return 0;
}

static void AS_Light_SetMode(entityid e, int v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (entity.hasComponent<LightComponent>()) {
            auto& light = entity.getComponent<LightComponent>();
            light.mode = static_cast<LIGHT_MODE>(v);
            light.update();
        }
        else
            throw ex_ent_invalid_comp;
    }
    catch (std::exception& ex) {
        logScriptIdError(ex.what(), e, "AS_Light_SetMode");
    }
}


// ---------------------------------------------------------------------------
// prop:: -- static props (PropManager), which are not ECS entities.
//
// Every function takes the prop handle a prop script's hooks are called with
// (see Types.h). Passing an entity id resolves to nullptr and logs, exactly as
// passing a prop handle to an entity:: binding does.
// ---------------------------------------------------------------------------

static StaticProp* AS_Prop_Of(entityid handle, const char* fn)
{
    auto* pm = PropManager::Get();
    StaticProp* prop = pm ? pm->getPropFromHandle(handle) : nullptr;

    // Throttled: a prop:: call in update() that fails fails every frame.
    if (!prop)
        logScriptIdError("Script Exception! No such prop (is this a prop handle, not an entity id?). Id: ", handle, fn);

    return prop;
}

static irr::core::vector3df AS_Prop_GetPosition(entityid h)
{
    auto* p = AS_Prop_Of(h, "AS_Prop_GetPosition");
    return p ? p->position : irr::core::vector3df();
}

static irr::core::vector3df AS_Prop_GetRotation(entityid h)
{
    auto* p = AS_Prop_Of(h, "AS_Prop_GetRotation");
    return p ? p->rotation : irr::core::vector3df();
}

static irr::core::vector3df AS_Prop_GetScale(entityid h)
{
    auto* p = AS_Prop_Of(h, "AS_Prop_GetScale");
    return p ? p->scale : irr::core::vector3df(1.0f, 1.0f, 1.0f);
}

// The stored transform is the truth for save/load, so every setter writes the
// prop and then pushes it to the node through applyTransform.
static void AS_Prop_SetPosition(entityid h, irr::core::vector3df v)
{
    if (auto* p = AS_Prop_Of(h, "AS_Prop_SetPosition"))
    {
        p->position = v;
        PropManager::Get()->applyTransform(p->id);
    }
}

static void AS_Prop_SetRotation(entityid h, irr::core::vector3df v)
{
    if (auto* p = AS_Prop_Of(h, "AS_Prop_SetRotation"))
    {
        p->rotation = v;
        PropManager::Get()->applyTransform(p->id);
    }
}

static void AS_Prop_SetScale(entityid h, irr::core::vector3df v)
{
    if (auto* p = AS_Prop_Of(h, "AS_Prop_SetScale"))
    {
        p->scale = v;
        PropManager::Get()->applyTransform(p->id);
    }
}

static void AS_Prop_Move(entityid h, irr::core::vector3df v)
{
    if (auto* p = AS_Prop_Of(h, "AS_Prop_Move"))
    {
        p->position += v;
        PropManager::Get()->applyTransform(p->id);
    }
}

static void AS_Prop_Rotate(entityid h, irr::core::vector3df v)
{
    if (auto* p = AS_Prop_Of(h, "AS_Prop_Rotate"))
    {
        p->rotation += v;
        PropManager::Get()->applyTransform(p->id);
    }
}

static bool AS_Prop_GetVisible(entityid h)
{
    auto* p = AS_Prop_Of(h, "AS_Prop_GetVisible");
    return p && p->node ? p->node->isVisible() : false;
}

// A vegetation prop merged into a batch has no individual node to hide, and a
// prop with cullDistance set has its visibility rewritten by PropManager::update
// every frame -- both are reported rather than silently ignored.
static void AS_Prop_SetVisible(entityid h, bool visible)
{
    auto* p = AS_Prop_Of(h, "AS_Prop_SetVisible");
    if (!p || !p->node) return;

    if (p->inBatch)
    {
        spdlog::warn("prop::visible({}) ignored: prop is merged into a vegetation batch", h);
        return;
    }
    if (p->cullDistance > 0.0f)
        spdlog::warn("prop::visible({}) will be overwritten next frame: the prop has a cull distance", h);

    p->node->setVisible(visible);
}

static float AS_Prop_GetEmissive(entityid h)
{
    auto* p = AS_Prop_Of(h, "AS_Prop_GetEmissive");
    return p ? p->emissive : 0.0f;
}

static void AS_Prop_SetEmissive(entityid h, float v)
{
    auto* p = AS_Prop_Of(h, "AS_Prop_SetEmissive");
    if (!p) return;

    p->emissive = v;
    if (!p->node) return;

    for (irr::u32 m = 0; m < p->node->getMaterialCount(); m++)
        p->node->getMaterial(m).SpecularColor.setAlpha(
            static_cast<irr::u32>(irr::core::clamp(v, 0.0f, 1.0f) * 255.0f));
}

static float AS_Prop_GetParam(entityid h, int index)
{
    auto* p = AS_Prop_Of(h, "AS_Prop_GetParam");
    if (!p) return 0.0f;
    if (index < 0 || index > 7)
    {
        spdlog::error("prop::param index {} out of range [0,7]", index);
        return 0.0f;
    }
    return p->materialTypeParams[index];
}

static void AS_Prop_SetParam(entityid h, int index, float v)
{
    auto* p = AS_Prop_Of(h, "AS_Prop_SetParam");
    if (!p) return;
    if (index < 0 || index > 7)
    {
        spdlog::error("prop::param index {} out of range [0,7]", index);
        return;
    }

    p->materialTypeParams[index] = v;
    if (!p->node) return;

    for (irr::u32 m = 0; m < p->node->getMaterialCount(); m++)
        p->node->getMaterial(m).MaterialTypeParams[index] = v;
}

static void AS_Prop_SetShader(entityid h, std::string shader)
{
    if (auto* p = AS_Prop_Of(h, "AS_Prop_SetShader"))
    {
        p->defaultShader = shader;
        PropManager::Get()->applyShaders(p->id);
    }
}

static void AS_Prop_SetCollision(entityid h, bool on)
{
    if (auto* p = AS_Prop_Of(h, "AS_Prop_SetCollision"))
    {
        p->hasCollision = on;
        PropManager::Get()->applyCollision(p->id);
    }
}

static std::string AS_Prop_GetMesh(entityid h)
{
    auto* p = AS_Prop_Of(h, "AS_Prop_GetMesh");
    return p ? p->mesh : std::string();
}

static bool AS_Prop_IsProp(entityid h)
{
    auto* pm = PropManager::Get();
    return pm && pm->getPropFromHandle(h) != nullptr;
}

void ScriptBindings::RegisterEntity(asIScriptEngine* engine)
{
    engine->SetDefaultNamespace("transform");
    {
        engine->RegisterGlobalFunction("vector3d position(int entityId)", asFUNCTION(AS_Get_Entity_Position), asCALL_CDECL);
        engine->RegisterGlobalFunction("void position(int entityId, vector3d pos)", asFUNCTION(AS_Set_Entity_Position), asCALL_CDECL);
        engine->RegisterGlobalFunction("vector3d rotation(int entityId)", asFUNCTION(AS_Get_Entity_Rotation), asCALL_CDECL);
        engine->RegisterGlobalFunction("void rotation(int entityId, vector3d rot)", asFUNCTION(AS_Set_Entity_Rotation), asCALL_CDECL);
        engine->RegisterGlobalFunction("vector3d scale(int entityId)", asFUNCTION(AS_Get_Entity_Scale), asCALL_CDECL);
        engine->RegisterGlobalFunction("void scale(int entityId, vector3d scale)", asFUNCTION(AS_Set_Entity_Scale), asCALL_CDECL);

        engine->RegisterGlobalFunction("void move(int entityId, vector3d delta)", asFUNCTION(AS_Move_Entity), asCALL_CDECL);
        engine->RegisterGlobalFunction("void rotate(int entityId, vector3d delta)", asFUNCTION(AS_Rotate_Entity), asCALL_CDECL);
    }

    engine->SetDefaultNamespace("entity");
    {
        engine->RegisterGlobalFunction("int spawn(string name)", asFUNCTION(AS_Spawn_Entity_0), asCALL_CDECL);
        engine->RegisterGlobalFunction("int spawn(string name, vector3d position)", asFUNCTION(AS_Spawn_Entity_1), asCALL_CDECL);
        engine->RegisterGlobalFunction("int spawn(string name, vector3d position, vector3d rotation)", asFUNCTION(AS_Spawn_Entity_2), asCALL_CDECL);
        engine->RegisterGlobalFunction("int spawn(string name, vector3d position, vector3d rotation, vector3d scale)", asFUNCTION(AS_Spawn_Entity_3), asCALL_CDECL);

        engine->RegisterGlobalFunction("void kill(int entityId)", asFUNCTION(AS_Kill_Entity_By_ID), asCALL_CDECL);
        engine->RegisterGlobalFunction("void kill(string name)", asFUNCTION(AS_Kill_Entity_By_Name), asCALL_CDECL);

        engine->RegisterGlobalFunction("string get(int entityId)", asFUNCTION(AS_Get_Entity_Name_By_ID), asCALL_CDECL);
        engine->RegisterGlobalFunction("int get(string name)", asFUNCTION(AS_Get_Entity_ID_By_Name), asCALL_CDECL);
        engine->RegisterGlobalFunction("bool exists(int entityId)", asFUNCTION(AS_Entity_Exists), asCALL_CDECL);

        engine->RegisterGlobalFunction("void setParent(int childId, int parentId)", asFUNCTION(AS_Set_Entity_Parent), asCALL_CDECL);
        engine->RegisterGlobalFunction("void setParentCamera(int entityId)", asFUNCTION(AS_Set_Camera_To_Entity), asCALL_CDECL);
    }

    engine->SetDefaultNamespace("camera");
    {
        engine->RegisterGlobalFunction("void switchTo(int entityId)",    asFUNCTION(AS_Camera_SwitchTo),       asCALL_CDECL);
		engine->RegisterGlobalFunction("void switchTo(string name)",    asFUNCTION(AS_Camera_SwitchTo_Name), asCALL_CDECL);
        engine->RegisterGlobalFunction("void switchToPlayer()", asFUNCTION(AS_Camera_SwitchToPlayer), asCALL_CDECL);
    }

    engine->SetDefaultNamespace("light");
    {
        engine->RegisterGlobalFunction("float radius(int entityId)",                asFUNCTION(AS_Light_GetRadius),    asCALL_CDECL);
        engine->RegisterGlobalFunction("void radius(int entityId, float radius)",  asFUNCTION(AS_Light_SetRadius),    asCALL_CDECL);
        engine->RegisterGlobalFunction("float outerCone(int entityId)",            asFUNCTION(AS_Light_GetOuterCone), asCALL_CDECL);
        engine->RegisterGlobalFunction("void outerCone(int entityId, float deg)",  asFUNCTION(AS_Light_SetOuterCone), asCALL_CDECL);
        engine->RegisterGlobalFunction("float innerCone(int entityId)",            asFUNCTION(AS_Light_GetInnerCone), asCALL_CDECL);
        engine->RegisterGlobalFunction("void innerCone(int entityId, float deg)",  asFUNCTION(AS_Light_SetInnerCone), asCALL_CDECL);
        engine->RegisterGlobalFunction("float falloff(int entityId)",              asFUNCTION(AS_Light_GetFalloff),   asCALL_CDECL);
        engine->RegisterGlobalFunction("void falloff(int entityId, float falloff)",asFUNCTION(AS_Light_SetFalloff),   asCALL_CDECL);
        engine->RegisterGlobalFunction("vector3d color(int entityId)",             asFUNCTION(AS_Light_GetColor),     asCALL_CDECL);
        engine->RegisterGlobalFunction("void color(int entityId, vector3d rgb)",   asFUNCTION(AS_Light_SetColor),     asCALL_CDECL);
        engine->RegisterGlobalFunction("vector3d offset(int entityId)",            asFUNCTION(AS_Light_GetOffset),    asCALL_CDECL);
        engine->RegisterGlobalFunction("void offset(int entityId, vector3d offset)",asFUNCTION(AS_Light_SetOffset),   asCALL_CDECL);
        engine->RegisterGlobalFunction("bool visible(int entityId)",               asFUNCTION(AS_Light_GetVisible),   asCALL_CDECL);
        engine->RegisterGlobalFunction("void visible(int entityId, bool visible)", asFUNCTION(AS_Light_SetVisible),   asCALL_CDECL);
        engine->RegisterGlobalFunction("int type(int entityId)",                   asFUNCTION(AS_Light_GetType),      asCALL_CDECL);
        engine->RegisterGlobalFunction("void type(int entityId, int type)",        asFUNCTION(AS_Light_SetType),      asCALL_CDECL);
        engine->RegisterGlobalFunction("int mode(int entityId)",                   asFUNCTION(AS_Light_GetMode),      asCALL_CDECL);
        engine->RegisterGlobalFunction("void mode(int entityId, int mode)",        asFUNCTION(AS_Light_SetMode),      asCALL_CDECL);
    }

    engine->SetDefaultNamespace("sign");
    {
        // Text is one string with embedded newlines; the component keeps a
        // vector of lines, so setText splits and getText joins.
        engine->RegisterGlobalFunction("string getText(int entityId)",                   asFUNCTION(AS_Sign_GetText),      asCALL_CDECL);
        engine->RegisterGlobalFunction("void setText(int entityId, string text)",        asFUNCTION(AS_Sign_SetText),      asCALL_CDECL);
        engine->RegisterGlobalFunction("vector3d getColor(int entityId)",                asFUNCTION(AS_Sign_GetColor),     asCALL_CDECL);
        engine->RegisterGlobalFunction("void setColor(int entityId, vector3d rgb)",      asFUNCTION(AS_Sign_SetColor),     asCALL_CDECL);
        // Cap height is in METRES and is deliberately NOT affected by the
        // entity's scale -- resizing the board never resizes the lettering.
        engine->RegisterGlobalFunction("void setCapHeight(int entityId, float metres)",  asFUNCTION(AS_Sign_SetCapHeight), asCALL_CDECL);
    }

    engine->SetDefaultNamespace("prop");
    {
        engine->RegisterGlobalFunction("bool isProp(int propId)",                      asFUNCTION(AS_Prop_IsProp),       asCALL_CDECL);
        engine->RegisterGlobalFunction("string mesh(int propId)",                      asFUNCTION(AS_Prop_GetMesh),      asCALL_CDECL);

        engine->RegisterGlobalFunction("vector3d position(int propId)",                asFUNCTION(AS_Prop_GetPosition),  asCALL_CDECL);
        engine->RegisterGlobalFunction("void position(int propId, vector3d pos)",      asFUNCTION(AS_Prop_SetPosition),  asCALL_CDECL);
        engine->RegisterGlobalFunction("vector3d rotation(int propId)",                asFUNCTION(AS_Prop_GetRotation),  asCALL_CDECL);
        engine->RegisterGlobalFunction("void rotation(int propId, vector3d rot)",      asFUNCTION(AS_Prop_SetRotation),  asCALL_CDECL);
        engine->RegisterGlobalFunction("vector3d scale(int propId)",                   asFUNCTION(AS_Prop_GetScale),     asCALL_CDECL);
        engine->RegisterGlobalFunction("void scale(int propId, vector3d scale)",       asFUNCTION(AS_Prop_SetScale),     asCALL_CDECL);
        engine->RegisterGlobalFunction("void move(int propId, vector3d delta)",        asFUNCTION(AS_Prop_Move),         asCALL_CDECL);
        engine->RegisterGlobalFunction("void rotate(int propId, vector3d delta)",      asFUNCTION(AS_Prop_Rotate),       asCALL_CDECL);

        engine->RegisterGlobalFunction("bool visible(int propId)",                     asFUNCTION(AS_Prop_GetVisible),   asCALL_CDECL);
        engine->RegisterGlobalFunction("void visible(int propId, bool visible)",       asFUNCTION(AS_Prop_SetVisible),   asCALL_CDECL);
        engine->RegisterGlobalFunction("float emissive(int propId)",                   asFUNCTION(AS_Prop_GetEmissive),  asCALL_CDECL);
        engine->RegisterGlobalFunction("void emissive(int propId, float v)",            asFUNCTION(AS_Prop_SetEmissive),  asCALL_CDECL);
        engine->RegisterGlobalFunction("float param(int propId, int index)",           asFUNCTION(AS_Prop_GetParam),     asCALL_CDECL);
        engine->RegisterGlobalFunction("void param(int propId, int index, float v)",    asFUNCTION(AS_Prop_SetParam),     asCALL_CDECL);
        engine->RegisterGlobalFunction("void shader(int propId, string shader)",       asFUNCTION(AS_Prop_SetShader),    asCALL_CDECL);
        engine->RegisterGlobalFunction("void collision(int propId, bool on)",          asFUNCTION(AS_Prop_SetCollision), asCALL_CDECL);
    }

    engine->SetDefaultNamespace("");
}