#include "Bindings.h"

#include "Engine/Engine.h"

#include "irrlicht.h"

#include "PxPhysics.h"
#include "ScriptExceptions.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Engine/Physics/CharacterInteraction.h"
#include "Game/Physics/ImpactScript.h"
#include "angelscript/sdk/add_on/scriptarray/scriptarray.h"

#include <unordered_set>

using namespace anax;
using namespace std;
using namespace physx;
using namespace irr::core;

inline PxVec3 pxvec2irrvec3(vector3df v)
{
    return PxVec3(v.X, v.Y, v.Z);
}

static void AS_Displace_CCT(int e, vector3df d)
{
    try 
    {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

        if (!entity.isValid())
            throw ex_ent_invalid_name;

        if (entity.hasComponent<CCTComponent>())
            entity.getComponent<CCTComponent>().displacement = pxvec2irrvec3(d);
        else
            throw ex_ent_invalid_comp;
    }
    catch (exception& ex)
    {
        spdlog::error(std::string(ex.what()) + "\'" + std::to_string(e) + "\'" + std::string(" Function: ScriptBindings::AS_Displace_CCT"));
    }
}

static void AS_Resize_CCT(int e, float y)
{
    try 
    {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

        if (!entity.isValid())
            throw ex_ent_invalid_name;

        if (entity.hasComponent<CCTComponent>())
            entity.getComponent<CCTComponent>().controller->resize(y);
        else
            throw ex_ent_invalid_comp;
    }
    catch (exception& ex)
    {
        spdlog::error(std::string(ex.what()) + "\'" + std::to_string(e) + "\'" + std::string(" Function: ScriptBindings::AS_Resize_CCT"));
    }
}

// Gross, please fix
static vector3df g_lastRayHit = vector3df(0, 0, 0);
static bool AS_Raycast(vector3df p, vector3df d, float md = 1000)
{
    auto hit = PhysicsManager::Get()->raycast(p, d, md);

    if (hit.data.getNbAnyHits()) 
    {
        g_lastRayHit.X = hit.data.getAnyHit(0).position.x;
        g_lastRayHit.Y = hit.data.getAnyHit(0).position.y;
        g_lastRayHit.Z = hit.data.getAnyHit(0).position.z;
    }

    return hit.hit;
}

static vector3df AS_Get_last_Raycast_Hit()
{
    return g_lastRayHit;
}

// ---- Kinematic movers ------------------------------------------------------
// Every one of these addresses the body through its ENTITY. They used to look
// the actor up by DescriptorComponent::name, and nothing makes those unique: a
// scene with two door_wooden_old entities drove whichever one the physics system
// listed first, whichever one the script meant.

// Shared complaint, kept to one line per (function, entity) because these are
// called from update() and so fail on every frame.
static bool AS_kinematic_body(int e, anax::Entity*& out, const char* fn)
{
    auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

    if (!entity.isValid())
    {
        logScriptIdError("entity does not exist", e, fn);
        return false;
    }

    if (!entity.hasComponent<PhysicsComponent>())
    {
        logScriptIdError("entity has no Physics component", e, fn);
        return false;
    }

    if (!entity.getComponent<PhysicsComponent>().kinematic)
    {
        logScriptIdError("entity's body is not kinematic", e, fn);
        return false;
    }

    out = &entity;
    return true;
}

static vector3df AS_Get_Kinematic_Position(int e)
{
    anax::Entity* entity = nullptr;
    if (!AS_kinematic_body(e, entity, "physx::getKinematicPosition"))
        return vector3df();

    return WorldManager::Get()->physicsSystem()->getKinematicActorPosition(*entity);
}

static vector3df AS_Get_Kinematic_Rotation(int e)
{
    anax::Entity* entity = nullptr;
    if (!AS_kinematic_body(e, entity, "physx::getKinematicRotation"))
        return vector3df();

    return WorldManager::Get()->physicsSystem()->getKinematicActorRotation(*entity);
}

static void AS_Displace_Kinemat(int e, vector3df d)
{
    anax::Entity* entity = nullptr;
    if (!AS_kinematic_body(e, entity, "physx::setKinematicPosition"))
        return;

    WorldManager::Get()->physicsSystem()->setKinematicActorPosition(*entity, d);
}

static void AS_Rotate_Kinemat(int e, vector3df r)
{
    anax::Entity* entity = nullptr;
    if (!AS_kinematic_body(e, entity, "physx::setKinematicRotation"))
        return;

    auto* physics = WorldManager::Get()->physicsSystem();
    physics->setKinematicActorPose(*entity, physics->getKinematicActorPosition(*entity), r);
}

// A mover the player's controller walks THROUGH while it is moving, so a door
// swinging into someone standing in its arc neither shoves them nor shuts
// around them. Only the player's controllers honour it: the leaf still blocks
// NPCs, still stops props and is still hit by every raycast.
//
// Passing false ASKS for it to go solid again -- the engine holds the pass open
// until the player is clear of the leaf. See CharacterInteraction.h.
static void AS_Set_Player_Passable(int e, bool passable)
{
    anax::Entity* entity = nullptr;
    if (!AS_kinematic_body(e, entity, "physx::setPlayerPassable"))
        return;

    CharacterInteraction::setPassable(entity->getComponent<PhysicsComponent>().actor, passable);
}

static bool AS_Get_Player_Passable(int e)
{
    anax::Entity* entity = nullptr;
    if (!AS_kinematic_body(e, entity, "physx::isPlayerPassable"))
        return false;

    return CharacterInteraction::isPassable(entity->getComponent<PhysicsComponent>().actor);
}

static void AS_Pose_Kinemat(int e, vector3df p, vector3df r)
{
    anax::Entity* entity = nullptr;
    if (!AS_kinematic_body(e, entity, "physx::setKinematicPose"))
        return;

    WorldManager::Get()->physicsSystem()->setKinematicActorPose(*entity, p, r);
}

// ---- Constraints (Engine/Physics/Constraints/ConstraintManager.h) ----
// Entity -1 is the world. Points and axes are WORLD space. Every creator
// returns a handle, 0 on failure (the reason is logged).

static ConstraintManager::Attach AS_attach(int e, const vector3df& point, const vector3df& normal = vector3df(0, 1, 0))
{
    ConstraintManager::Attach a;
    a.id     = e < 0 ? _entity_null_value : static_cast<entityid>(e);
    a.point  = point;
    a.normal = normal;
    return a;
}

// An entity's origin, for the creators that need no explicit point.
static vector3df AS_origin(int e)
{
    if (e < 0)
        return vector3df();

    auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
    if (entity.isValid() && entity.hasComponent<TransformComponent>())
        return entity.getComponent<TransformComponent>().getPosition();

    return vector3df();
}

// Script-made constraints are NOT persistent: the script's init() makes them
// again after a load, and saving them too doubled them. constraintSetPersistent
// opts one in (a trap that welds a door shut once, for good).
static ConstraintHandle AS_makeConstraint(const ConstraintDesc& desc, const ConstraintManager::Attach& a,
                                          const ConstraintManager::Attach& b, const char* fn)
{
    std::string error;
    const ConstraintHandle h = ConstraintManager::get().create(desc, a, b, &error, false);
    if (h == kNoConstraint)
        spdlog::error(std::string("ScriptBindings::") + fn + ": " + error);
    return h;
}

static ConstraintDesc AS_desc(int type)
{
    ConstraintDesc d;
    d.type = type;
    return d;
}

static ConstraintHandle AS_Constraint_Weld(int a, int b, float breakMult)
{
    ConstraintDesc d = AS_desc(CT_WELD);
    d.breakMult = breakMult;
    return AS_makeConstraint(d, AS_attach(a, AS_origin(a)), AS_attach(b, AS_origin(b)), "constraintWeld");
}

static ConstraintHandle AS_Constraint_NoCollide(int a, int b)
{
    return AS_makeConstraint(AS_desc(CT_NOCOLLIDE), AS_attach(a, AS_origin(a)), AS_attach(b, AS_origin(b)), "constraintNoCollide");
}

static ConstraintHandle AS_Constraint_Ballsocket(int a, int b, vector3df pivot)
{
    return AS_makeConstraint(AS_desc(CT_BALLSOCKET), AS_attach(a, pivot), AS_attach(b, pivot), "constraintBallsocket");
}

static ConstraintHandle AS_Constraint_Axis(int a, int b, vector3df anchor, vector3df axis)
{
    return AS_makeConstraint(AS_desc(CT_AXIS), AS_attach(a, anchor, axis), AS_attach(b, anchor, axis), "constraintAxis");
}

static ConstraintHandle AS_Constraint_Motor(int a, int b, vector3df anchor, vector3df axis, float degPerSec, float torque)
{
    ConstraintDesc d = AS_desc(CT_MOTOR);
    d.speed  = degPerSec;
    d.torque = torque;
    const ConstraintHandle h = AS_makeConstraint(d, AS_attach(a, anchor, axis), AS_attach(b, anchor, axis), "constraintMotor");
    if (h != kNoConstraint)
        ConstraintManager::get().setMotor(h, degPerSec, torque);
    return h;
}

static ConstraintHandle AS_Constraint_Slider(int a, vector3df pa, int b, vector3df pb)
{
    return AS_makeConstraint(AS_desc(CT_SLIDER), AS_attach(a, pa), AS_attach(b, pb), "constraintSlider");
}

static ConstraintHandle AS_Constraint_Rope(int a, vector3df pa, int b, vector3df pb, float extraLength, float width)
{
    ConstraintDesc d = AS_desc(CT_ROPE);
    d.length  = extraLength;
    d.width   = width;
    d.collide = true;
    return AS_makeConstraint(d, AS_attach(a, pa), AS_attach(b, pb), "constraintRope");
}

static ConstraintHandle AS_Constraint_Elastic(int a, vector3df pa, int b, vector3df pb, float stiffness, float damping, float width)
{
    ConstraintDesc d = AS_desc(CT_ELASTIC);
    d.stiffness = stiffness;
    d.damping   = damping;
    d.width     = width;
    d.collide   = true;
    return AS_makeConstraint(d, AS_attach(a, pa), AS_attach(b, pb), "constraintElastic");
}

static ConstraintHandle AS_Constraint_KeepUpright(int a, float strength, float damping)
{
    ConstraintDesc d = AS_desc(CT_KEEPUPRIGHT);
    d.stiffness = strength;
    d.damping   = damping;
    const ConstraintManager::Attach at = AS_attach(a, AS_origin(a));
    return AS_makeConstraint(d, at, at, "constraintKeepUpright");
}

static void AS_Constraint_Remove(ConstraintHandle h)                       { ConstraintManager::get().remove(h); }
static bool AS_Constraint_Valid(ConstraintHandle h)                        { return ConstraintManager::get().isValid(h); }
static int  AS_Constraint_RemoveAll(int e)                                 { return e < 0 ? 0 : ConstraintManager::get().removeAllOn(static_cast<entityid>(e)); }
static void AS_Constraint_SetMotor(ConstraintHandle h, float deg, float t) { ConstraintManager::get().setMotor(h, deg, t); }
static void AS_Constraint_SetLength(ConstraintHandle h, float length)      { ConstraintManager::get().setLength(h, length); }
static void AS_Constraint_SetDrive(ConstraintHandle h, int direction)      { ConstraintManager::get().setDrive(h, direction); }

// ---- Authored constraints and readback ----
// HANDLES ARE NOT STABLE ACROSS A SAVE/LOAD: slot indices change. Never keep one
// in vars::. Keep the constraint entity's NAME and call constraintNamed() when
// the handle is needed, or cache it in a script global that init() refills.

static ConstraintHandle AS_Constraint_Of(int constraintEntity)
{
    return constraintEntity < 0 ? kNoConstraint
        : ConstraintManager::get().findByOwner(static_cast<entityid>(constraintEntity));
}

static ConstraintHandle AS_Constraint_Named(const std::string& name)
{
    const auto matches = WorldManager::Get()->managerSystem()->getEntitiesByName(name);
    if (matches.empty())
        return kNoConstraint;

    // First match wins, as the inspector's yellow chip warns. Once per name.
    if (matches.size() > 1)
    {
        static std::unordered_set<std::string> warned;
        if (warned.insert(name).second)
            spdlog::warn("physx::constraintNamed: {} entities are named '{}' - using the first", matches.size(), name);
    }

    if (!matches.front()->hasComponent<DescriptorComponent>())
        return kNoConstraint;

    return ConstraintManager::get().findByOwner(matches.front()->getComponent<DescriptorComponent>().id);
}

static CScriptArray* AS_Constraints_On(int body)
{
    std::vector<ConstraintHandle> handles;
    if (body >= 0)
        ConstraintManager::get().findOn(static_cast<entityid>(body), handles);

    asIScriptContext* ctx  = asGetActiveContext();
    asITypeInfo*      type = ctx ? ctx->GetEngine()->GetTypeInfoByDecl("array<uint>") : nullptr;
    if (!type)
        return nullptr;

    CScriptArray* array = CScriptArray::Create(type, static_cast<asUINT>(handles.size()));
    for (asUINT i = 0; i < handles.size(); ++i)
        *static_cast<asUINT*>(array->At(i)) = handles[i];
    return array;
}

static int   AS_Constraint_Type(ConstraintHandle h)                  { return ConstraintManager::get().type(h); }
static bool  AS_Constraint_Enabled(ConstraintHandle h)               { return ConstraintManager::get().isEnabled(h); }
static void  AS_Constraint_SetEnabled(ConstraintHandle h, bool on)   { ConstraintManager::get().setEnabled(h, on); }
static void  AS_Constraint_Break(ConstraintHandle h)                 { ConstraintManager::get().breakNow(h); }
static float AS_Constraint_Length(ConstraintHandle h)                { return ConstraintManager::get().length(h); }
static int   AS_Constraint_Drive(ConstraintHandle h)                 { return ConstraintManager::get().drive(h); }
static float AS_Constraint_Angle(ConstraintHandle h)                 { return ConstraintManager::get().angle(h); }
static float AS_Constraint_Slide(ConstraintHandle h)                 { return ConstraintManager::get().slide(h); }
static float AS_Constraint_Load(ConstraintHandle h)                  { return ConstraintManager::get().load(h); }
static void  AS_Constraint_SetLimits(ConstraintHandle h, float lo, float hi) { ConstraintManager::get().setLimits(h, lo, hi); }
static void  AS_Constraint_SetBreak(ConstraintHandle h, float mult)  { ConstraintManager::get().setBreakMult(h, mult); }
static void  AS_Constraint_SetPersistent(ConstraintHandle h, bool p) { ConstraintManager::get().setPersistent(h, p); }

static void AS_Constraint_SetServo(ConstraintHandle h, float targetDeg, float stiffness, float maxTorque)
{
    ConstraintManager::get().setServo(h, targetDeg, stiffness, maxTorque);
}

// onImpact context (ImpactScript.h): valid only during an onImpact call.
static float     AS_Impact_Speed()        { return ImpactScript::speed(); }
static int       AS_Impact_Other()        { return ImpactScript::other(); }
static vector3df AS_Impact_Point()        { return ImpactScript::point(); }
static vector3df AS_Impact_Normal()       { return ImpactScript::normal(); }
static int       AS_Impact_Surface()      { return ImpactScript::surface(); }
static int       AS_Impact_OtherSurface() { return ImpactScript::otherSurface(); }
static float     AS_Impact_Mass()         { return ImpactScript::mass(); }

void ScriptBindings::RegisterPhysX(asIScriptEngine* engine)
{
    engine->SetDefaultNamespace("physx");

    engine->RegisterGlobalFunction("void displaceCharacterController(int entityId, vector3d displacement)", asFUNCTION(AS_Displace_CCT), asCALL_CDECL);
    engine->RegisterGlobalFunction("void setCharacterControllerHeight(int entityId, float height)", asFUNCTION(AS_Resize_CCT), asCALL_CDECL);

    engine->RegisterGlobalFunction("bool raycastHit(vector3d origin, vector3d direction)", asFUNCTION(AS_Raycast), asCALL_CDECL);
    engine->RegisterGlobalFunction("bool raycastHit(vector3d origin, vector3d direction, float maxDist)", asFUNCTION(AS_Raycast), asCALL_CDECL);

    engine->RegisterGlobalFunction("vector3d getLastRaycastHitPos()", asFUNCTION(AS_Get_last_Raycast_Hit), asCALL_CDECL);

    // Kinematic movers. Rotation is Euler degrees, the same angles the
    // transform and the editor use. setKinematicPose moves and turns in one
    // call, which is what a door swinging about a hinge off its own origin
    // needs: the leaf's centre travels an arc, so neither half on its own is
    // the right answer.
    engine->RegisterGlobalFunction("vector3d getKinematicPosition(int entityId)", asFUNCTION(AS_Get_Kinematic_Position), asCALL_CDECL);
    engine->RegisterGlobalFunction("void setKinematicPosition(int entityId, vector3d position)", asFUNCTION(AS_Displace_Kinemat), asCALL_CDECL);
    engine->RegisterGlobalFunction("vector3d getKinematicRotation(int entityId)", asFUNCTION(AS_Get_Kinematic_Rotation), asCALL_CDECL);
    engine->RegisterGlobalFunction("void setKinematicRotation(int entityId, vector3d rotation)", asFUNCTION(AS_Rotate_Kinemat), asCALL_CDECL);
    engine->RegisterGlobalFunction("void setKinematicPose(int entityId, vector3d position, vector3d rotation)", asFUNCTION(AS_Pose_Kinemat), asCALL_CDECL);

    // Non-solid to the PLAYER's controller only, while a leaf is on the move.
    // setPlayerPassable(self, false) is a request: the pass stays open until the
    // player is out of the leaf, so a door never closes around them.
    engine->RegisterGlobalFunction("void setPlayerPassable(int entityId, bool passable)", asFUNCTION(AS_Set_Player_Passable), asCALL_CDECL);
    engine->RegisterGlobalFunction("bool isPlayerPassable(int entityId)", asFUNCTION(AS_Get_Player_Passable), asCALL_CDECL);

    // Constraints. Entity -1 = the world; points and axes are world space;
    // handles are 0 on failure.
    engine->RegisterGlobalFunction("uint constraintWeld(int entityA, int entityB, float breakMult)", asFUNCTION(AS_Constraint_Weld), asCALL_CDECL);
    engine->RegisterGlobalFunction("uint constraintNoCollide(int entityA, int entityB)", asFUNCTION(AS_Constraint_NoCollide), asCALL_CDECL);
    engine->RegisterGlobalFunction("uint constraintBallsocket(int entityA, int entityB, vector3d pivot)", asFUNCTION(AS_Constraint_Ballsocket), asCALL_CDECL);
    engine->RegisterGlobalFunction("uint constraintAxis(int entityA, int entityB, vector3d anchor, vector3d axis)", asFUNCTION(AS_Constraint_Axis), asCALL_CDECL);
    engine->RegisterGlobalFunction("uint constraintMotor(int entityA, int entityB, vector3d anchor, vector3d axis, float degreesPerSecond, float torque)", asFUNCTION(AS_Constraint_Motor), asCALL_CDECL);
    engine->RegisterGlobalFunction("uint constraintSlider(int entityA, vector3d pointA, int entityB, vector3d pointB)", asFUNCTION(AS_Constraint_Slider), asCALL_CDECL);
    engine->RegisterGlobalFunction("uint constraintRope(int entityA, vector3d pointA, int entityB, vector3d pointB, float extraLength, float width)", asFUNCTION(AS_Constraint_Rope), asCALL_CDECL);
    engine->RegisterGlobalFunction("uint constraintElastic(int entityA, vector3d pointA, int entityB, vector3d pointB, float stiffness, float damping, float width)", asFUNCTION(AS_Constraint_Elastic), asCALL_CDECL);
    engine->RegisterGlobalFunction("uint constraintKeepUpright(int entity, float strength, float damping)", asFUNCTION(AS_Constraint_KeepUpright), asCALL_CDECL);

    engine->RegisterGlobalFunction("void constraintRemove(uint handle)", asFUNCTION(AS_Constraint_Remove), asCALL_CDECL);
    engine->RegisterGlobalFunction("bool constraintValid(uint handle)", asFUNCTION(AS_Constraint_Valid), asCALL_CDECL);
    engine->RegisterGlobalFunction("int constraintRemoveAll(int entity)", asFUNCTION(AS_Constraint_RemoveAll), asCALL_CDECL);
    engine->RegisterGlobalFunction("void constraintSetMotor(uint handle, float degreesPerSecond, float torque)", asFUNCTION(AS_Constraint_SetMotor), asCALL_CDECL);

    // onImpact(int) context getters; outside the call: 0 / -1 / zero vector.
    engine->RegisterGlobalFunction("float impactSpeed()", asFUNCTION(AS_Impact_Speed), asCALL_CDECL);
    engine->RegisterGlobalFunction("int impactOther()", asFUNCTION(AS_Impact_Other), asCALL_CDECL);
    engine->RegisterGlobalFunction("vector3d impactPoint()", asFUNCTION(AS_Impact_Point), asCALL_CDECL);
    engine->RegisterGlobalFunction("vector3d impactNormal()", asFUNCTION(AS_Impact_Normal), asCALL_CDECL);
    engine->RegisterGlobalFunction("int impactSurface()", asFUNCTION(AS_Impact_Surface), asCALL_CDECL);
    engine->RegisterGlobalFunction("int impactOtherSurface()", asFUNCTION(AS_Impact_OtherSurface), asCALL_CDECL);
    engine->RegisterGlobalFunction("float impactMass()", asFUNCTION(AS_Impact_Mass), asCALL_CDECL);
    engine->RegisterGlobalFunction("void constraintSetLength(uint handle, float length)", asFUNCTION(AS_Constraint_SetLength), asCALL_CDECL);
    engine->RegisterGlobalFunction("void constraintSetDrive(uint handle, int direction)", asFUNCTION(AS_Constraint_SetDrive), asCALL_CDECL);

    // Authored constraints (an entity with a Constraint component) and
    // readback. Valid from init() onward: authored constraints resolve before
    // the first script tick. Handles do NOT survive a save/load — keep names.
    engine->RegisterGlobalFunction("uint constraintOf(int constraintEntity)", asFUNCTION(AS_Constraint_Of), asCALL_CDECL);
    engine->RegisterGlobalFunction("uint constraintNamed(const string &in name)", asFUNCTION(AS_Constraint_Named), asCALL_CDECL);
    engine->RegisterGlobalFunction("array<uint>@ constraintsOn(int body)", asFUNCTION(AS_Constraints_On), asCALL_CDECL);
    engine->RegisterGlobalFunction("int constraintType(uint handle)", asFUNCTION(AS_Constraint_Type), asCALL_CDECL);
    engine->RegisterGlobalFunction("bool constraintEnabled(uint handle)", asFUNCTION(AS_Constraint_Enabled), asCALL_CDECL);
    engine->RegisterGlobalFunction("void constraintSetEnabled(uint handle, bool on)", asFUNCTION(AS_Constraint_SetEnabled), asCALL_CDECL);
    engine->RegisterGlobalFunction("void constraintBreak(uint handle)", asFUNCTION(AS_Constraint_Break), asCALL_CDECL);
    engine->RegisterGlobalFunction("float constraintLength(uint handle)", asFUNCTION(AS_Constraint_Length), asCALL_CDECL);
    engine->RegisterGlobalFunction("int constraintDrive(uint handle)", asFUNCTION(AS_Constraint_Drive), asCALL_CDECL);
    engine->RegisterGlobalFunction("float constraintAngle(uint handle)", asFUNCTION(AS_Constraint_Angle), asCALL_CDECL);
    engine->RegisterGlobalFunction("float constraintSlide(uint handle)", asFUNCTION(AS_Constraint_Slide), asCALL_CDECL);
    engine->RegisterGlobalFunction("float constraintLoad(uint handle)", asFUNCTION(AS_Constraint_Load), asCALL_CDECL);
    engine->RegisterGlobalFunction("void constraintSetServo(uint handle, float targetDegrees, float stiffness, float maxTorque)", asFUNCTION(AS_Constraint_SetServo), asCALL_CDECL);
    engine->RegisterGlobalFunction("void constraintSetLimits(uint handle, float lo, float hi)", asFUNCTION(AS_Constraint_SetLimits), asCALL_CDECL);
    engine->RegisterGlobalFunction("void constraintSetBreak(uint handle, float mult)", asFUNCTION(AS_Constraint_SetBreak), asCALL_CDECL);
    engine->RegisterGlobalFunction("void constraintSetPersistent(uint handle, bool persistent)", asFUNCTION(AS_Constraint_SetPersistent), asCALL_CDECL);

    engine->SetDefaultNamespace("");
}