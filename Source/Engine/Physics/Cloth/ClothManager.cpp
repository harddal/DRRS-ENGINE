#include "ClothManager.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

#include <spdlog/spdlog.h>

#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/World/WorldManager.h"

bool  ClothManager::s_editorPreview = true;
bool  ClothManager::s_collision     = true;
float ClothManager::s_coupling      = 1.0f;
bool  ClothManager::s_tearing       = true;
int   ClothManager::s_maxTears      = 512;
int   ClothManager::s_substepRes    = 32;
bool  ClothManager::s_sleep         = true;
bool  ClothManager::s_self          = true;
int   ClothManager::s_threads       = 16;   // capped by the dispatcher (physics.xml <threads>)
bool  ClothManager::s_lod           = true;
int   ClothManager::s_lodOffscreen  = 4;
int   ClothManager::s_lodFar        = 2;
float ClothManager::s_lodFarSize    = 0.04f;  // of the screen height
float ClothManager::s_bulletHole    = 0.06f;
float ClothManager::s_projectileHole = 0.15f;
float ClothManager::s_bulletPush    = 3.0f;
float ClothManager::s_slashPush     = 2.0f;
float ClothManager::s_blastSpeed    = 18.0f;
float ClothManager::s_pieceLife     = 20.0f;

namespace
{
	// A long hitch must not become one giant step; the solver stays stable at
	// any h, but a pin dragged across a whole second of motion would whip.
	const float kMaxStepSeconds = 0.05f;

	irr::core::vector3df toIrr(const ClothVec3& v) { return irr::core::vector3df(v.x, v.y, v.z); }

	bool activeCameraPosition(irr::core::vector3df& out)
	{
		auto* rm = RenderManager::Get();
		if (!rm || !rm->sceneManager())
			return false;
		auto* cam = rm->sceneManager()->getActiveCamera();
		if (!cam)
			return false;
		out = cam->getAbsolutePosition();
		return true;
	}

	std::string lodLabel(int state, int stride)
	{
		static const char* const kNames[] = { "", "far", "offscreen", "held: disturbed", "held: moving body near" };
		if (state <= 0 || state > 4)
			return "";
		char b[64];
		if (stride > 1)
			snprintf(b, sizeof(b), state == 1 ? " [lod %s, 1/%d speed, spread]" : " [lod %s, every %d ticks]", kNames[state], stride);
		else
			snprintf(b, sizeof(b), " [lod %s]", kNames[state]);
		return b;
	}

	// 1.0 -> green, 1.0 + kStrainRed and beyond -> red. Compressed reads as
	// blue so a buckling sheet is visible too.
	irr::video::SColor strainColor(float ratio)
	{
		const float kStrainRed = 0.10f;
		if (ratio < 1.0f)
		{
			float t = (1.0f - ratio) / kStrainRed;
			if (t > 1.0f) t = 1.0f;
			return irr::video::SColor(255, 0, static_cast<irr::u32>(255 * (1.0f - t)),
			                          static_cast<irr::u32>(255 * t));
		}
		float t = (ratio - 1.0f) / kStrainRed;
		if (t > 1.0f) t = 1.0f;
		return irr::video::SColor(255, static_cast<irr::u32>(255 * t),
		                          static_cast<irr::u32>(255 * (1.0f - t)), 0);
	}

	// PhysX pose -> Irrlicht matrix. Built from the rotation's basis columns
	// directly: Irrlicht's transformVect reads M[0..2] as the image of +X,
	// M[4..6] of +Y, M[8..10] of +Z, M[12..14] the translation.
	irr::core::matrix4 toMatrix(const physx::PxTransform& t)
	{
		const physx::PxMat33 r(t.q);
		irr::core::matrix4 m;
		m[0] = r.column0.x; m[1] = r.column0.y; m[2]  = r.column0.z;
		m[4] = r.column1.x; m[5] = r.column1.y; m[6]  = r.column1.z;
		m[8] = r.column2.x; m[9] = r.column2.y; m[10] = r.column2.z;
		m[12] = t.p.x;      m[13] = t.p.y;      m[14] = t.p.z;
		return m;
	}

	// Finds an anchor's entity (cached id first, then by name) and its frame.
	// 'body' = its dynamic PhysX body, if it has one.
	bool resolveAnchorEntity(entityid& cached, const std::string& name,
	                         irr::core::matrix4& frame, physx::PxRigidDynamic*& body)
	{
		body = nullptr;
		WorldManager* wm = WorldManager::Get();
		if (!wm || name.empty())
			return false;
		ManagerSystem* ms = wm->managerSystem();

		anax::Entity* ent = nullptr;
		if (cached != _entity_null_value)
		{
			anax::Entity& e = ms->getEntityByID(cached);
			if (e.isValid() && e.hasComponent<DescriptorComponent>() &&
			    e.getComponent<DescriptorComponent>().name == name)
				ent = &e;
		}
		if (!ent)
		{
			std::vector<anax::Entity*> found = ms->getEntitiesByName(name);
			for (anax::Entity* f : found)
				if (f && f->isValid()) { ent = f; break; }
		}
		if (!ent || !ent->hasComponent<DescriptorComponent>())
			return false;
		cached = ent->getComponent<DescriptorComponent>().id;

		if (ent->hasComponent<PhysicsComponent>())
		{
			physx::PxRigidActor* a = reinterpret_cast<physx::PxRigidActor*>(ent->getComponent<PhysicsComponent>().actor);
			if (a)
				body = a->is<physx::PxRigidDynamic>();
		}
		if (body)
		{
			frame = toMatrix(body->getGlobalPose());
			return true;
		}
		if (ent->hasComponent<TransformComponent>())
		{
			frame = ClothSystem::entityFrame(ent->getComponent<TransformComponent>());
			return true;
		}
		return false;
	}

	// One impulse (and angular impulse about the centre of mass) into a body,
	// unless it is kinematic, or asleep and the push is too small to matter.
	void pushBody(physx::PxRigidBody* body, const ClothVec3& j, const ClothVec3& l, float dt, float gravity)
	{
		using namespace physx;
		if (!body || (body->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC))
			return;
		const PxVec3 J(j.x, j.y, j.z), L(l.x, l.y, l.z);
		if (!J.isFinite() || !L.isFinite() || (J.isZero() && L.isZero()))
			return;
		if (PxRigidDynamic* d = body->is<PxRigidDynamic>())
		{
			if (d->isSleeping() && J.magnitude() < ClothManager::kWakeRatio * body->getMass() * gravity * dt)
				return;
		}
		body->addForce(J, PxForceMode::eIMPULSE, true);
		body->addTorque(L, PxForceMode::eIMPULSE, true);
	}
}

ClothManager& ClothManager::get()
{
	// Never destroyed on purpose: see the header (LIFETIME).
	static ClothManager* s_instance = new ClothManager();
	return *s_instance;
}

// --- spawning -------------------------------------------------------------------

ClothSolver::Params ClothManager::paramsFor(const ClothDef& def) const
{
	ClothSolver::Params p = m_params;   // gravity, substeps, slack: global
	p.stretchCompliance = def.stretchCompliance;
	p.bendCompliance    = def.bendCompliance;
	p.damping           = def.damping;
	p.tethers           = def.tethers;
	p.thickness         = def.thickness;
	p.friction          = def.friction;
	p.selfCollision     = def.selfCollide;
	p.selfThickness     = def.selfThickness;
	return p;
}

uint32_t ClothManager::add(std::unique_ptr<ClothInstance> inst, const ClothDef& look, bool console)
{
	Entry e;
	e.console = console;
	e.look    = look;
	e.collide = look.collide;

	// Damage is ignored until a game-mode step has checked the def and the
	// switch (stepAll): a weapon can fire before the cloth's first tick.
	inst->setTearable(false);

	// Headless (self-tests) or no scene yet: the cloth still simulates, it
	// just has nothing to draw. frame() retries the mesh every frame.
	std::unique_ptr<ClothMesh> mesh(new ClothMesh());
	if (mesh->build(*inst, look))
		e.mesh = std::move(mesh);

	const ClothSolver& s = inst->solver();
	spdlog::info("ClothManager: cloth {} spawned ({}): {} particles, {} stretch, {} bend, {} tethers, {} pins",
	             inst->id(), console ? "console" : "entity", s.particleCount(),
	             s.countKind(ClothSolver::CK_STRETCH), s.countKind(ClothSolver::CK_BEND),
	             s.tethers().size(), inst->pins().size());

	const uint32_t id = inst->id();
	e.inst = std::move(inst);
	m_entries.push_back(std::move(e));
	return id;
}

uint32_t ClothManager::spawn(const ClothDef& defIn, const irr::core::matrix4& frame, bool console)
{
	ClothDef def = defIn;
	def.sanitize();

	const uint32_t id = m_nextId++;
	std::unique_ptr<ClothInstance> inst(new ClothInstance(id));
	if (!inst->buildGrid(ClothInstance::gridFromDef(def, frame)))
	{
		spdlog::warn("ClothManager: build failed ({}x{} units, {}x{} segments)",
		             def.width, def.height, def.segmentsU, def.segmentsV);
		return 0;
	}
	inst->solver().params() = paramsFor(def);
	const uint32_t added = add(std::move(inst), def, console);
	if (Entry* e = entry(added))
		bindAnchors(*e, def);
	return added;
}

// --- anchors --------------------------------------------------------------------

void ClothManager::bindAnchors(Entry& e, const ClothDef& def)
{
	ClothInstance& inst = *e.inst;
	const bool hasA = !def.anchorA.empty();
	const bool hasB = !def.anchorB.empty();

	// Which pin goes where (ClothDef::anchorMode).
	for (size_t k = 0; k < inst.pins().size(); ++k)
	{
		uint8_t slot = ClothInstance::kSlotSelf;
		switch (def.anchorMode)
		{
		case ClothDef::ANCHOR_ALL_TO_A:
			slot = hasA ? ClothInstance::kSlotA : ClothInstance::kSlotSelf;
			break;
		case ClothDef::ANCHOR_SPLIT:
		{
			const bool left = inst.uvs()[inst.pins()[k]].X <= 0.5f;
			if (left) slot = hasA ? ClothInstance::kSlotA : ClothInstance::kSlotSelf;
			else      slot = hasB ? ClothInstance::kSlotB : ClothInstance::kSlotSelf;
			break;
		}
		case ClothDef::ANCHOR_CUSTOM_TO_A:
			slot = (hasA && inst.pinIsCustom(k)) ? ClothInstance::kSlotA : ClothInstance::kSlotSelf;
			break;
		default:
			break;
		}
		inst.setPinSlot(k, slot);
	}

	e.anchors[ClothInstance::kSlotA] = Anchor();
	e.anchors[ClothInstance::kSlotB] = Anchor();
	e.anchors[ClothInstance::kSlotA].name = def.anchorA;
	e.anchors[ClothInstance::kSlotB].name = def.anchorB;

	for (int s = ClothInstance::kSlotA; s < ClothInstance::kSlotCount; ++s)
	{
		Anchor& a = e.anchors[s];
		if (a.name.empty())
			continue;

		// Is any pin actually on this slot? (SPLIT with every pin on one side.)
		bool used = false;
		for (size_t k = 0; k < inst.pins().size() && !used; ++k)
			used = inst.pinSlot(k) == s;
		if (!used)
			continue;

		irr::core::matrix4 frame;
		physx::PxRigidDynamic* body = nullptr;
		if (resolveAnchorEntity(a.entity, a.name, frame, body))
		{
			a.built   = frame;
			a.hadBody = body != nullptr;
			a.state   = (body && !(body->getRigidBodyFlags() & physx::PxRigidBodyFlag::eKINEMATIC))
			          ? ANCHOR_PULLING : ANCHOR_FOLLOWING;
		}
		else
		{
			// Not there (yet): the pins stay on this entity rather than fall.
			a.state = ANCHOR_MISSING;
			for (size_t k = 0; k < inst.pins().size(); ++k)
				if (inst.pinSlot(k) == s)
					inst.setPinSlot(k, ClothInstance::kSlotSelf);
			spdlog::warn("ClothManager: cloth {} anchor '{}' not found; its pins stay on the cloth entity",
			             inst.id(), a.name);
		}
	}
}

void ClothManager::updateAnchors(Entry& e, std::vector<const physx::PxRigidActor*>& ignore)
{
	for (int s = ClothInstance::kSlotA; s < ClothInstance::kSlotCount; ++s)
	{
		Anchor& a = e.anchors[s];
		a.liveBody = nullptr;
		if (a.state != ANCHOR_FOLLOWING && a.state != ANCHOR_PULLING)
			continue;

		irr::core::matrix4 frame;
		physx::PxRigidDynamic* body = nullptr;
		if (!resolveAnchorEntity(a.entity, a.name, frame, body))
		{
			const int n = e.inst->releaseSlot(s);
			a.state = ANCHOR_RELEASED;
			spdlog::info("ClothManager: cloth {} lost anchor '{}'; released {} pin(s)", e.inst->id(), a.name, n);
			continue;
		}

		// The frame's source changed (the entity gained or lost its body):
		// re-base so the pins stay exactly where they are now.
		if ((body != nullptr) != a.hadBody)
		{
			irr::core::matrix4 invDelta;
			if (a.lastDelta.getInverse(invDelta))
				a.built = invDelta * frame;
			a.hadBody = body != nullptr;
		}

		irr::core::matrix4 invBuilt;
		if (a.built.getInverse(invBuilt))
		{
			a.lastDelta = frame * invBuilt;
			e.inst->setSlotTransform(s, a.lastDelta);
		}

		const bool dynamic = body && !(body->getRigidBodyFlags() & physx::PxRigidBodyFlag::eKINEMATIC);
		a.state = dynamic ? ANCHOR_PULLING : ANCHOR_FOLLOWING;
		if (body)
		{
			a.liveBody = body;
			ignore.push_back(body);   // never collide with what it hangs from
		}
	}
}

void ClothManager::applyCoupling(Entry& e, float dt, bool stepped)
{
	if (s_coupling <= 0.0f)
		return;

	const float g = std::sqrt(m_params.gravity.lengthSq());
	const ClothSolver& s = e.inst->solver();
	// LOD FAR steps cover less than the tick (stepDt < dt): its impulses are
	// that share of a tick's. Back to real time, so a slowed banner still holds
	// its body's whole weight.
	const float rate = (e.stepDt > 0.0f && e.stepDt < dt) ? dt / e.stepDt : 1.0f;

	// Contact: what the cloth pushed into the bodies under / against it.
	// Not while asleep: the impulses and the bodies they name are from the
	// last awake tick, and those bodies may be gone. (A sleeping cloth's pin
	// reactions below DO carry on: a body holding a cloth up must keep its
	// weight, or it would lift, move the pins and wake it, forever.)
	// Nor on an LOD-skipped tick: the impulses are the last step's, already given.
	if (e.physx && stepped && !e.inst->asleep())
	{
		const auto& lin = s.contactImpulse();
		const auto& ang = s.contactAngular();
		for (size_t m = 1; m < lin.size(); ++m)
			pushBody(e.physx->motionBody(m), lin[m] * (s_coupling * rate), ang[m] * (s_coupling * rate), dt, g);
	}

	// Anchors: the pins' reaction, into the bodies they hang from, at the pins.
	for (int slot = ClothInstance::kSlotA; slot < ClothInstance::kSlotCount; ++slot)
	{
		Anchor& a = e.anchors[slot];
		if (a.state != ANCHOR_PULLING || !a.liveBody)
			continue;

		const physx::PxVec3 comW = a.liveBody->getGlobalPose().transform(a.liveBody->getCMassLocalPose().p);
		const ClothVec3 com(comW.x, comW.y, comW.z);
		ClothVec3 j, l;
		const ClothInstance& inst = *e.inst;
		for (size_t k = 0; k < inst.pins().size(); ++k)
		{
			if (inst.pinSlot(k) != slot)
				continue;
			const uint32_t p = inst.pins()[k];
			const ClothVec3& jp = s.pinImpulse()[p];
			const irr::core::vector3df w = inst.worldPosition(p);
			j += jp;
			l += (ClothVec3(w.X, w.Y, w.Z) - com).cross(jp);
		}
		pushBody(a.liveBody, j * (s_coupling * rate), l * (s_coupling * rate), dt, g);
	}
}

ClothManager::AnchorState ClothManager::anchorState(uint32_t id, int slot)
{
	Entry* e = entry(id);
	if (!e || slot <= ClothInstance::kSlotSelf || slot >= ClothInstance::kSlotCount)
		return ANCHOR_UNUSED;
	return static_cast<AnchorState>(e->anchors[slot].state);
}

bool ClothManager::anchorsMoved(uint32_t id)
{
	Entry* e = entry(id);
	if (!e)
		return false;
	for (int s = ClothInstance::kSlotA; s < ClothInstance::kSlotCount; ++s)
	{
		Anchor& a = e->anchors[s];
		if (a.state != ANCHOR_FOLLOWING && a.state != ANCHOR_PULLING)
			continue;
		irr::core::matrix4 frame;
		physx::PxRigidDynamic* body = nullptr;
		if (!resolveAnchorEntity(a.entity, a.name, frame, body) || !frame.equals(a.built, 1.0e-5f))
			return true;
	}
	return false;
}

uint32_t ClothManager::spawnGrid(const ClothGridDesc& desc)
{
	const uint32_t id = m_nextId++;
	std::unique_ptr<ClothInstance> inst(new ClothInstance(id));
	if (!inst->buildGrid(desc))
	{
		spdlog::warn("ClothManager: grid build failed ({}x{} units, {}x{} segments)",
		             desc.width, desc.height, desc.resU, desc.resV);
		return 0;
	}
	inst->solver().params() = m_params;

	// Default look, but the real size: the generated fabric's weave is scaled
	// by it (ClothMesh).
	ClothDef look;
	look.width  = desc.width;
	look.height = desc.height;
	return add(std::move(inst), look, /*console*/ true);
}

ClothManager::Entry* ClothManager::entry(uint32_t id)
{
	for (Entry& e : m_entries)
		if (e.inst->id() == id)
			return &e;
	return nullptr;
}

ClothInstance* ClothManager::find(uint32_t id)
{
	Entry* e = entry(id);
	return e ? e->inst.get() : nullptr;
}

const ClothMesh* ClothManager::mesh(uint32_t id)
{
	Entry* e = entry(id);
	return e ? e->mesh.get() : nullptr;
}

bool ClothManager::remove(uint32_t id)
{
	for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
	{
		if (it->inst->id() == id)
		{
			if (m_followId == id)
				m_followId = 0;
			m_entries.erase(it);
			return true;
		}
	}
	return false;
}

int ClothManager::clear()
{
	const int n = static_cast<int>(m_entries.size());
	m_entries.clear();
	m_followId = 0;
	return n;
}

void ClothManager::applyDef(uint32_t id, const ClothDef& defIn)
{
	Entry* e = entry(id);
	if (!e)
		return;

	ClothDef def = defIn;
	def.sanitize();

	ClothSolver::Params& p = e->inst->solver().params();
	p.stretchCompliance = def.stretchCompliance;
	p.bendCompliance    = def.bendCompliance;
	p.damping           = def.damping;
	p.tethers           = def.tethers;
	p.thickness         = def.thickness;
	p.friction          = def.friction;
	p.selfThickness     = def.selfThickness;
	e->collide          = def.collide;

	if (!def.sameLook(e->look) && e->mesh)
		e->mesh->setLook(*e->inst, def);
	e->look = def;
}

void ClothManager::setVisible(uint32_t id, bool visible)
{
	if (Entry* e = entry(id))
	{
		e->visible = visible;
		if (e->mesh)
			e->mesh->setVisible(visible);
	}
}

void ClothManager::applyParamsToConsoleCloth()
{
	for (Entry& e : m_entries)
	{
		if (!e.console)
			continue;
		ClothSolver::Params& p = e.inst->solver().params();
		p.stretchCompliance = m_params.stretchCompliance;
		p.bendCompliance    = m_params.bendCompliance;
		p.damping           = m_params.damping;
		p.tethers           = m_params.tethers;
		p.thickness         = m_params.thickness;
		p.friction          = m_params.friction;
		p.selfThickness     = m_params.selfThickness;
	}
}

void ClothManager::setFollowCamera(bool on)
{
	m_followId = 0;
	if (!on || m_entries.empty())
		return;

	irr::core::vector3df cam;
	if (!activeCameraPosition(cam))
		return;

	ClothInstance* inst = m_entries.back().inst.get();
	m_followId    = inst->id();
	// Keep whatever offset the cloth already has; follow from here.
	m_followStart = cam - inst->pinOffset();
}

// --- ticking --------------------------------------------------------------------

void ClothManager::stepAll(float dt, bool tearing)
{
	const auto t0 = std::chrono::steady_clock::now();

	// Same gravity as the props (PHYSX_DEFAULT_GRAVITY is 4 x 9.81 on purpose).
	// No scene (editor before a level, or between levels): keep the last one.
	auto* pm = PhysicsManager::Get();
	if (pm && pm->scene())
	{
		const physx::PxVec3 g = pm->scene()->getGravity();
		m_params.gravity = ClothVec3(g.x, g.y, g.z);
	}

	if (m_followId != 0)
	{
		ClothInstance* inst = find(m_followId);
		irr::core::vector3df cam;
		if (inst && activeCameraPosition(cam))
			inst->setPinOffset(cam - m_followStart);
		else if (!inst)
			m_followId = 0;
	}

	physx::PxScene* scene = (pm && s_collision) ? pm->scene() : nullptr;
	std::vector<const physx::PxRigidActor*> ignore;

	// LOD (header: LOD): the camera once per tick; the tick count staggers
	// slowed cloths.
	++m_tick;
	const LodView view = s_lod ? lodView() : LodView();

	// Pieces torn off this tick; spawned after the loop (adding entries
	// mid-loop would invalidate 'e').
	struct Born
	{
		std::vector<ClothPiece> pieces;
		ClothSolver::Params     params;
		ClothDef                look;
		bool                    collide;
	};
	std::vector<Born> born;

	// --- 1. Serial: anchors, switches, the sleep test and the collider gather --
	// everything that reads PhysX, the entity world or this manager.
	for (size_t k = 0; k < m_entries.size(); )
	{
		Entry& e = m_entries[k];
		ClothInstance& inst = *e.inst;

		// Shredded to nothing. An entity's cloth keeps its (empty) entry: its
		// entity still owns the id, and a missing instance would make
		// ClothSystem rebuild it whole on the next frame.
		if (inst.solver().particleCount() == 0)
		{
			if (!e.console && !e.piece)
			{
				++k;
				continue;
			}
			if (m_followId == inst.id())
				m_followId = 0;
			m_entries.erase(m_entries.begin() + static_cast<std::ptrdiff_t>(k));
			continue;
		}

		// Anchors first: they set this tick's pin targets, release pins whose
		// anchor is gone, and name the bodies collision must ignore.
		ignore.clear();
		updateAnchors(e, ignore);

		// Global knobs only; stiffness etc. belong to the cloth.
		ClothSolver::Params& p = inst.solver().params();
		p.gravity  = m_params.gravity;
		p.substeps = substepsFor(inst.resolution());

		// Tearing: game mode, the global switch, and the cloth's own def.
		const bool canTear = tearing && s_tearing && e.look.tearable;
		inst.setTearable(canTear);
		inst.setTearBudget(s_maxTears);
		p.tearStretch = canTear ? e.look.tearStretch : 0.0f;

		// Sleeping (ClothInstance.h, SLEEPING): this tick's pin targets first
		// -- a moved anchor wakes it -- then, if still asleep, the cheap test
		// for a body moving within reach instead of a full collider gather.
		// Decided BEFORE the gather: a cloth that woke inside step() after a
		// skipped gather would collide with, and push, last tick's bodies.
		inst.setSleepEnabled(s_sleep);
		inst.solver().params().selfCollision = s_self && e.look.selfCollide;
		inst.updatePins();
		if (inst.asleep() && scene && e.collide)
		{
			if (!e.physx)
				e.physx.reset(new ClothPhysXCollider());
			if (e.physx->movingBodyNear(scene, inst.bounds(), 0.25f + p.thickness,
			                            ignore.empty() ? nullptr : ignore.data(), ignore.size()))
				inst.wake();
		}

		// LOD (header: LOD): slow motion when nobody looks closely and nothing
		// outside drives it. A skipped tick gathers nothing and steps nothing;
		// phase 3 still carries the pins' reaction into anchor bodies.
		inst.ageDisturbance();
		e.live      = true;
		e.stepDt    = dt;
		e.lodStride = 1;
		e.lodState  = LOD_FULL;
		if (view.valid && !inst.asleep())
		{
			int stride = 1, state = LOD_FULL;
			lodClassify(view, inst.bounds(), stride, state);
			if (stride > 1 && inst.disturbed())
			{
				stride = 1;
				state  = LOD_HELD_DISTURBED;
			}
			else if (stride > 1 && scene && e.collide)
			{
				if (!e.physx)
					e.physx.reset(new ClothPhysXCollider());
				if (e.physx->movingBodyNear(scene, inst.bounds(), 0.25f + p.thickness,
				                            ignore.empty() ? nullptr : ignore.data(), ignore.size()))
				{
					inst.wake();   // and full rate for kFullRateTicks after it passes
					stride = 1;
					state  = LOD_HELD_BODY;
				}
			}
			e.lodStride = stride;
			e.lodState  = state;
			if (state == LOD_OFFSCREEN && (m_tick + inst.id()) % static_cast<uint32_t>(stride) != 0)
			{
				++k;
				continue;
			}
			if (state == LOD_FAR)
			{
				// SPREAD, on screen: 1/stride of the substeps every tick over the
				// matching share of dt -- the same substep length, so the same
				// physics, and the mesh still moves every frame.
				const int full = p.substeps;
				int part = (full + stride / 2) / stride;
				if (part < 1)
					part = 1;
				p.substeps = part;
				e.stepDt   = dt * static_cast<float>(part) / static_cast<float>(full);
			}
		}

		// What it can hit this tick: everything within reach of its fastest
		// particle (twice this tick's travel, at least a quarter unit) plus its
		// thickness. Triangles are crossing-tested per substep, so the reach
		// only has to cover the TICK's travel, not prevent tunnelling.
		if (inst.asleep())
		{
			// Nothing gathered: what it fell asleep with stays, unused.
		}
		else if (scene && e.collide)
		{
			float vmax2 = 0.0f;
			for (const ClothVec3& v : inst.solver().velocities())
				if (v.lengthSq() > vmax2) vmax2 = v.lengthSq();
			float reach = std::sqrt(vmax2) * dt * 2.0f;
			if (reach < 0.25f) reach = 0.25f;

			if (!e.physx)
				e.physx.reset(new ClothPhysXCollider());
			e.physx->gather(scene, inst.bounds(), reach + p.thickness, inst.origin(), inst.colliders(),
			                ignore.empty() ? nullptr : ignore.data(), ignore.size());
		}
		else
		{
			inst.colliders().clear();
		}

		e.stepped = true;
		++k;
	}

	// --- 2. The solver steps, one job per cloth, on PhysX's idle workers
	// (ClothJobs.h). step() touches only its own instance. Most expensive
	// first, so the biggest cloth starts at once: last tick's measured cost
	// while awake, else an estimate (just woke: lastStepMs reads 0); asleep
	// ones cost nothing and go last.
	m_jobOrder.clear();
	for (Entry& e : m_entries)
		if (e.stepped)
			m_jobOrder.push_back(&e);
	auto cost = [](const Entry* e) -> float
	{
		const ClothInstance& inst = *e->inst;
		if (inst.asleep())
			return 0.0f;
		const float est = 1.0e-5f * static_cast<float>(inst.solver().particleCount()) *
		                  static_cast<float>(inst.solver().params().substeps);
		return inst.lastStepMs() > est ? inst.lastStepMs() : est;
	};
	std::stable_sort(m_jobOrder.begin(), m_jobOrder.end(),
	                 [&](const Entry* a, const Entry* b) { return cost(a) > cost(b); });
	size_t awake = 0;
	for (const Entry* e : m_jobOrder)
		if (!e->inst->asleep())
			++awake;

	const auto s0 = std::chrono::steady_clock::now();
	// One awake cloth: nothing to share, and a helper's wake-up would only add latency.
	physx::PxCpuDispatcher* dispatcher = (pm && pm->scene() && awake >= 2) ? pm->scene()->getCpuDispatcher() : nullptr;
	m_lastHelpers = m_jobs.run(dispatcher, m_jobOrder.size(),
	                           [this](size_t i) { m_jobOrder[i]->inst->step(m_jobOrder[i]->stepDt); }, s_threads);
	m_lastHelperRan  = m_jobs.lastHelperJobs();
	m_lastStepWallMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - s0).count();
	m_lastStepSumMs  = 0.0f;
	for (const Entry* e : m_jobOrder)
		m_lastStepSumMs += e->inst->lastStepMs();

	// --- 3. Serial again: NaN guard, coupling back to PhysX, torn pieces.
	for (size_t k = 0; k < m_entries.size(); )
	{
		Entry& e = m_entries[k];
		ClothInstance& inst = *e.inst;
		if (!e.live)
		{
			++k;
			continue;
		}
		const bool stepped = e.stepped;
		e.live    = false;
		e.stepped = false;
		if (e.piece)
			e.age += dt;   // real time, slowed or not
		if (!stepped)
		{
			// LOD-skipped: unchanged, so no NaN check and no pieces; the pins
			// still hold their anchor bodies up.
			if (pm && pm->scene())
				applyCoupling(e, dt, false);
			++k;
			continue;
		}

		// A NaN never recovers and spreads to every neighbour in one substep.
		// Drop the cloth rather than draw garbage (or, later, feed it to PhysX).
		// An entity cloth is rebuilt at rest by the next reconcile.
		if (!inst.solver().finite())
		{
			spdlog::error("ClothManager: cloth {} went non-finite; removed", inst.id());
			if (m_followId == inst.id())
				m_followId = 0;
			m_entries.erase(m_entries.begin() + static_cast<std::ptrdiff_t>(k));
			continue;
		}

		// Two-way: what the cloth did to the bodies goes back to PhysX, which
		// applies it on its next simulate() (one tick of lag, by design).
		// (Independent of the collision switch: anchors pull even with
		// collision off; contact impulses are simply empty then.)
		if (pm && pm->scene())
			applyCoupling(e, dt, true);

		if (!inst.pieces().empty())
		{
			born.push_back(Born{ std::move(inst.pieces()), inst.solver().params(), e.look, e.collide });
			inst.pieces().clear();
		}
		++k;
	}

	for (Born& b : born)
		spawnPieces(b.pieces, b.params, b.look, b.collide);
	retirePieces();

	const auto t1 = std::chrono::steady_clock::now();
	m_lastTickMs = std::chrono::duration<float, std::milli>(t1 - t0).count();
	m_avgTickMs  = (m_avgTickMs == 0.0f) ? m_lastTickMs : m_avgTickMs * 0.95f + m_lastTickMs * 0.05f;
	if (m_lastTickMs > m_peakTickMs)
		m_peakTickMs = m_lastTickMs;
}

void ClothManager::update(float dtMs)
{
	if (m_entries.empty())
	{
		m_lastTickMs = 0.0f;
		return;
	}

	float dt = dtMs / 1000.0f;
	if (!(dt > 0.0f))
		return;
	if (dt > kMaxStepSeconds)
		dt = kMaxStepSeconds;

	stepAll(dt, /*tearing*/ true);
}

void ClothManager::frame(float dtMs, bool gameMode)
{
	const bool simulating = gameMode || s_editorPreview;
	ClothMesh::beginFrame();

	// Entity cloth: spawn / rebuild / follow the transform.
	m_system.reconcile(simulating);

	// Editor preview steps on real frame time; the game steps in update().
	if (!gameMode && s_editorPreview && !m_entries.empty())
	{
		float dt = dtMs / 1000.0f;
		if (dt > kMaxStepSeconds)
			dt = kMaxStepSeconds;
		if (dt > 0.0f)
			stepAll(dt, /*tearing*/ false);
	}

	for (Entry& e : m_entries)
	{
		// Shredded: nothing left to draw.
		if (e.inst->triangles().empty())
		{
			e.mesh.reset();
			continue;
		}

		if (!e.mesh || !e.mesh->valid())
		{
			// First frame with a scene, or a scene-manager clear detached the
			// node: rebuild it.
			std::unique_ptr<ClothMesh> mesh(new ClothMesh());
			if (!mesh->build(*e.inst, e.look))
			{
				e.mesh.reset();
				continue;
			}
			e.mesh = std::move(mesh);
			e.mesh->setVisible(e.visible);
		}
		else if (e.mesh->topologyVersion() != e.inst->topologyVersion())
		{
			// Torn since the last frame: same node, new buffers.
			if (!e.mesh->refreshTopology(*e.inst))
			{
				e.mesh.reset();
				continue;
			}
		}
		if (e.visible)
			e.mesh->update(*e.inst);
	}

	debugDraw();
}

// --- debug ------------------------------------------------------------------------

void ClothManager::drawColliders(RenderManager& rm, const ClothColliderSet& set, const irr::core::vector3df& o)
{
	using irr::core::line3df;
	using irr::core::vector3df;
	const irr::video::SColor kTri(255, 230, 160, 40);
	const irr::video::SColor kVol(255, 60, 200, 230);

	auto w  = [&o](const ClothVec3& p) { return o + vector3df(p.x, p.y, p.z); };
	auto ln = [&rm](const vector3df& a, const vector3df& b, const irr::video::SColor& c) {
		rm.renderLine3DOverlay(Line3D(line3df(a, b), c));
	};

	for (const auto& t : set.tris)
	{
		ln(w(t.a), w(t.b), kTri);
		ln(w(t.b), w(t.c), kTri);
		ln(w(t.c), w(t.a), kTri);
	}

	for (const auto& b : set.boxes)
	{
		const ClothVec3 ex = b.ax * b.half.x, ey = b.ay * b.half.y, ez = b.az * b.half.z;
		for (int k = 0; k < 8; ++k)
		{
			const ClothVec3 p = b.c + ex * ((k & 1) ? 1.0f : -1.0f) + ey * ((k & 2) ? 1.0f : -1.0f)
			                        + ez * ((k & 4) ? 1.0f : -1.0f);
			// Each edge once, from its "minus" end along each axis.
			if (!(k & 1)) ln(w(p), w(p + ex * 2.0f), kVol);
			if (!(k & 2)) ln(w(p), w(p + ey * 2.0f), kVol);
			if (!(k & 4)) ln(w(p), w(p + ez * 2.0f), kVol);
		}
	}

	auto circle = [&](const ClothVec3& c, float r, const ClothVec3& u, const ClothVec3& v) {
		const int seg = 16;
		for (int i = 0; i < seg; ++i)
		{
			const float a0 = 6.2831853f * i / seg, a1 = 6.2831853f * (i + 1) / seg;
			ln(w(c + u * (r * std::cos(a0)) + v * (r * std::sin(a0))),
			   w(c + u * (r * std::cos(a1)) + v * (r * std::sin(a1))), kVol);
		}
	};
	const ClothVec3 X(1, 0, 0), Y(0, 1, 0), Z(0, 0, 1);
	for (const auto& s : set.spheres)
	{
		circle(s.c, s.r, X, Y); circle(s.c, s.r, Y, Z); circle(s.c, s.r, Z, X);
	}
	for (const auto& c : set.capsules)
	{
		circle(c.a, c.r, X, Z); circle(c.b, c.r, X, Z);
		ln(w(c.a), w(c.b), kVol);
	}

	// Convex hulls: their bounds (the planes carry no edges).
	for (const auto& c : set.convexes)
	{
		const ClothVec3 lo = c.lo, hi = c.hi;
		const ClothVec3 corner[8] = {
			{lo.x, lo.y, lo.z}, {hi.x, lo.y, lo.z}, {lo.x, hi.y, lo.z}, {hi.x, hi.y, lo.z},
			{lo.x, lo.y, hi.z}, {hi.x, lo.y, hi.z}, {lo.x, hi.y, hi.z}, {hi.x, hi.y, hi.z} };
		const int ed[12][2] = { {0,1},{2,3},{4,5},{6,7},{0,2},{1,3},{4,6},{5,7},{0,4},{1,5},{2,6},{3,7} };
		for (const auto& e : ed)
			ln(w(corner[e[0]]), w(corner[e[1]]), kVol);
	}
}

void ClothManager::debugDraw()
{
	if (m_debugMode <= 0 || m_entries.empty())
		return;

	auto* rm = RenderManager::Get();
	if (!rm)
		return;

	using irr::core::line3df;
	using irr::core::vector3df;
	using irr::video::SColor;

	const SColor kPin(255, 255, 220, 0);
	const SColor kBend(255, 40, 70, 140);
	const SColor kTether(255, 120, 60, 140);

	for (const Entry& e : m_entries)
	{
		const ClothSolver& s = e.inst->solver();
		const auto& x = s.positions();          // LOCAL to the instance origin
		const vector3df o = e.inst->origin();

		for (const ClothSolver::Distance& d : s.distances())
		{
			const vector3df a = o + toIrr(x[d.i]);
			const vector3df b = o + toIrr(x[d.j]);
			if (d.kind == ClothSolver::CK_STRETCH)
			{
				const float ratio = d.rest > 0.0f ? a.getDistanceFrom(b) / d.rest : 1.0f;
				rm->renderLine3DOverlay(Line3D(line3df(a, b), strainColor(ratio)));
			}
			else if (m_debugMode >= 2)
			{
				rm->renderLine3DOverlay(Line3D(line3df(a, b), kBend));
			}
		}

		if (m_debugMode >= 2)
		{
			for (const ClothSolver::Tether& t : s.tethers())
				rm->renderLine3DOverlay(Line3D(line3df(o + toIrr(x[t.particle]), o + toIrr(x[t.anchor])), kTether));
		}

		if (m_debugMode >= 3)
			drawColliders(*rm, e.inst->colliders(), o);

		const float r = 0.04f;
		for (uint32_t p : e.inst->pins())
		{
			const vector3df c = o + toIrr(x[p]);
			rm->renderLine3DOverlay(Line3D(line3df(c - vector3df(r, 0, 0), c + vector3df(r, 0, 0)), kPin));
			rm->renderLine3DOverlay(Line3D(line3df(c - vector3df(0, r, 0), c + vector3df(0, r, 0)), kPin));
			rm->renderLine3DOverlay(Line3D(line3df(c - vector3df(0, 0, r), c + vector3df(0, 0, r)), kPin));
		}
	}
}

size_t ClothManager::particleCount() const
{
	size_t n = 0;
	for (const Entry& e : m_entries)
		n += e.inst->solver().particleCount();
	return n;
}

void ClothManager::describe(std::vector<std::string>& out) const
{
	char buf[256];
	for (const Entry& e : m_entries)
	{
		const ClothSolver& s = e.inst->solver();
		snprintf(buf, sizeof(buf),
		         "cloth %u (%s%s): %zu particles, %zu constraints, %zu tethers, stretch max %.3f, KE %.4f J, %.3f ms, "
		         "%zu colliders, %d touching, %d segments at %d substeps%s%s%s%s",
		         e.inst->id(), e.console ? "console" : "entity", e.mesh ? "" : ", no mesh",
		         s.particleCount(), s.distances().size(), s.tethers().size(),
		         s.maxStretchRatio(), s.kineticEnergy(), e.inst->lastStepMs(),
		         e.inst->colliders().primitiveCount(), s.lastContacts(),
		         e.inst->resolution(), s.params().substeps,
		         e.inst->asleep() ? " [asleep]" : "", lodLabel(e.lodState, e.lodStride).c_str(),
		         (e.physx && e.physx->overflowed()) ? " [collider limit hit]" : "",
		         e.inst->id() == m_followId ? "  [follow]" : "");
		out.emplace_back(buf);

		if (s.params().selfCollision)
		{
			snprintf(buf, sizeof(buf), "    self-collision: %zu pairs gathered, %d pushing, thickness %.3f",
			         s.selfPairCount(), s.lastSelfContacts(), s.params().selfThickness);
			out.emplace_back(buf);
		}

		if (e.inst->tornTotal() > 0 || e.inst->doomedCount() > 0 || e.inst->cutTotal() > 0 || e.inst->splitTotal() > 0 ||
		    e.inst->holeCount() > 0)
		{
			snprintf(buf, sizeof(buf), "    tearing: %d holes, %d triangles removed, %d edges cut, %d strain splits, %zu triangles%s",
			         e.inst->holeCount(), e.inst->tornTotal(), e.inst->cutTotal(), e.inst->splitTotal(),
			         e.inst->triangles().size() / 3, e.mesh && e.mesh->showsHoles() ? " (drawn through its mask)" : "");
			out.emplace_back(buf);
		}
		if (e.piece)
		{
			snprintf(buf, sizeof(buf), "    torn-off piece, %.1f s old (removed at %.1f s)", e.age, s_pieceLife);
			out.emplace_back(buf);
		}

		const ClothColliderSet& cs = e.inst->colliders();
		snprintf(buf, sizeof(buf),
		         "    colliders: %zu spheres, %zu capsules, %zu boxes, %zu convex, %zu planes, %zu triangles, %zu moving bodies",
		         cs.spheres.size(), cs.capsules.size(), cs.boxes.size(), cs.convexes.size(),
		         cs.planes.size(), cs.tris.size(), cs.motions.size() - 1);
		out.emplace_back(buf);
		if (!cs.convexes.empty())
		{
			const auto& c = cs.convexes.front();
			const irr::core::vector3df o = e.inst->origin();
			snprintf(buf, sizeof(buf), "    first convex: %u planes, world bounds (%.2f %.2f %.2f) .. (%.2f %.2f %.2f)",
			         c.planeCount, c.lo.x + o.X, c.lo.y + o.Y, c.lo.z + o.Z, c.hi.x + o.X, c.hi.y + o.Y, c.hi.z + o.Z);
			out.emplace_back(buf);
		}
		if (!cs.boxes.empty())
		{
			const auto& b = cs.boxes.front();
			const irr::core::vector3df o = e.inst->origin();
			snprintf(buf, sizeof(buf), "    first box: centre (%.2f %.2f %.2f), half (%.2f %.2f %.2f)",
			         b.c.x + o.X, b.c.y + o.Y, b.c.z + o.Z, b.half.x, b.half.y, b.half.z);
			out.emplace_back(buf);
		}
		static const char* const kStates[] = { "-", "following", "pulling", "MISSING", "released" };
		for (int s = ClothInstance::kSlotA; s < ClothInstance::kSlotCount; ++s)
		{
			const Anchor& a = e.anchors[s];
			if (a.name.empty())
				continue;
			snprintf(buf, sizeof(buf), "    anchor %c: '%s' %s", s == ClothInstance::kSlotA ? 'A' : 'B',
			         a.name.c_str(), kStates[a.state]);
			out.emplace_back(buf);
		}
		const irr::core::aabbox3df bb = e.inst->bounds();
		snprintf(buf, sizeof(buf), "    cloth bounds (%.2f %.2f %.2f) .. (%.2f %.2f %.2f)",
		         bb.MinEdge.X, bb.MinEdge.Y, bb.MinEdge.Z, bb.MaxEdge.X, bb.MaxEdge.Y, bb.MaxEdge.Z);
		out.emplace_back(buf);
	}

	size_t slowed = 0;
	for (const Entry& e : m_entries)
		if (e.lodStride > 1)
			++slowed;
	snprintf(buf, sizeof(buf),
	         "%zu cloth(s) (%zu pieces, %zu asleep), %zu particles, %d substeps | tick %.3f ms (avg %.3f, peak %.3f) | "
	         "editor preview %s | collision %s | self %s | coupling %.2f | tearing %s | sleep %s | lod %s (%zu slowed)",
	         m_entries.size(), pieceCount(), sleepingCount(), particleCount(), m_params.substeps,
	         m_lastTickMs, m_avgTickMs, m_peakTickMs, s_editorPreview ? "on" : "off",
	         s_collision ? "on" : "off", s_self ? "on" : "off", s_coupling, s_tearing ? "on" : "off",
	         s_sleep ? "on" : "off", s_lod ? "on" : "off", slowed);
	out.emplace_back(buf);

	snprintf(buf, sizeof(buf),
	         "threads: %d helper(s) (max %d) stepped %zu cloth(s) | step phase %.3f ms wall vs %.3f ms summed over cloths",
	         m_lastHelpers, s_threads, m_lastHelperRan, m_lastStepWallMs, m_lastStepSumMs);
	out.emplace_back(buf);
}

// --- damage and tearing (Phase 4a) ------------------------------------------------

void ClothManager::spawnPieces(std::vector<ClothPiece>& pieces, const ClothSolver::Params& params,
                               const ClothDef& look, bool collide)
{
	for (ClothPiece& piece : pieces)
	{
		const uint32_t id = m_nextId++;
		std::unique_ptr<ClothInstance> inst(new ClothInstance(id));
		if (!inst->buildFromPiece(piece, look.massPerArea))
			continue;
		inst->solver().params() = params;   // the parent's stiffness, thickness, tearing
		const uint32_t added = add(std::move(inst), look, /*console*/ false);
		if (Entry* e = entry(added))
		{
			e->piece   = true;
			e->collide = collide;
		}
	}
	pieces.clear();
}

void ClothManager::retirePieces()
{
	// Old enough: gone. (No fade: a scrap on the floor that vanishes 20 s
	// later is not something anyone is watching.)
	for (size_t k = 0; k < m_entries.size(); )
	{
		if (m_entries[k].piece && m_entries[k].age > s_pieceLife)
		{
			if (m_followId == m_entries[k].inst->id())
				m_followId = 0;
			m_entries.erase(m_entries.begin() + static_cast<std::ptrdiff_t>(k));
			continue;
		}
		++k;
	}

	// Too many: the oldest go first.
	while (pieceCount() > kMaxPieces)
	{
		size_t oldest = m_entries.size();
		for (size_t k = 0; k < m_entries.size(); ++k)
			if (m_entries[k].piece && (oldest == m_entries.size() || m_entries[k].age > m_entries[oldest].age))
				oldest = k;
		if (oldest == m_entries.size())
			break;
		m_entries.erase(m_entries.begin() + static_cast<std::ptrdiff_t>(oldest));
	}
}

// --- LOD (header: LOD) ---------------------------------------------------------------

ClothManager::LodView ClothManager::lodView() const
{
	LodView v;
	auto* rm = RenderManager::Get();
	if (!rm || !rm->sceneManager())
		return v;
	irr::scene::ICameraSceneNode* cam = rm->sceneManager()->getActiveCamera();
	if (!cam || !cam->getViewFrustum())
		return v;
	v.valid      = true;
	v.eye        = cam->getAbsolutePosition();
	v.frustum    = *cam->getViewFrustum();   // as of the last frame drawn
	v.tanHalfFov = std::tan(cam->getFOV() * 0.5f);
	return v;
}

void ClothManager::lodClassify(const LodView& view, const irr::core::aabbox3df& b, int& stride, int& state) const
{
	stride = 1;
	state  = LOD_FULL;

	// OFFSCREEN: every corner of the (padded) bounds in front of one frustum
	// plane -- Irrlicht's planes face OUT (CSceneManager::isCulled, frustum box).
	// The pad covers the frustum being last frame's and a quick turn.
	const float kPad = 0.5f;
	irr::core::aabbox3df box(b.MinEdge - irr::core::vector3df(kPad, kPad, kPad),
	                         b.MaxEdge + irr::core::vector3df(kPad, kPad, kPad));
	irr::core::vector3df corners[8];
	box.getEdges(corners);
	for (int i = 0; i < irr::scene::SViewFrustum::VF_PLANE_COUNT; ++i)
	{
		bool inside = false;
		for (int j = 0; j < 8 && !inside; ++j)
			inside = view.frustum.planes[i].classifyPointRelation(corners[j]) != irr::core::ISREL3D_FRONT;
		if (!inside)
		{
			stride = s_lodOffscreen;
			state  = stride > 1 ? LOD_OFFSCREEN : LOD_FULL;
			return;
		}
	}

	// FAR: the bounding sphere's share of the screen height, from the bounds'
	// nearest point (a big sail with one end near the eye stays full rate).
	irr::core::vector3df nearest = view.eye;
	nearest.X = irr::core::clamp(nearest.X, b.MinEdge.X, b.MaxEdge.X);
	nearest.Y = irr::core::clamp(nearest.Y, b.MinEdge.Y, b.MaxEdge.Y);
	nearest.Z = irr::core::clamp(nearest.Z, b.MinEdge.Z, b.MaxEdge.Z);
	const float dist   = view.eye.getDistanceFrom(nearest);
	const float radius = b.getExtent().getLength() * 0.5f;
	if (dist > 0.0f && view.tanHalfFov > 0.0f && radius / (dist * view.tanHalfFov) < s_lodFarSize)
	{
		stride = s_lodFar;
		state  = stride > 1 ? LOD_FAR : LOD_FULL;
	}
}

int ClothManager::lodStride(uint32_t id)
{
	Entry* e = entry(id);
	return e ? e->lodStride : -1;
}

int ClothManager::lodState(uint32_t id)
{
	Entry* e = entry(id);
	return e ? e->lodState : -1;
}

size_t ClothManager::sleepingCount() const
{
	size_t n = 0;
	for (const Entry& e : m_entries)
		if (e.inst->asleep())
			++n;
	return n;
}

size_t ClothManager::pieceCount() const
{
	size_t n = 0;
	for (const Entry& e : m_entries)
		if (e.piece)
			++n;
	return n;
}

bool ClothManager::raycast(const irr::core::vector3df& from, const irr::core::vector3df& to, ClothHit& out)
{
	bool any = false;
	ClothInstance::RayHit h;
	for (const Entry& e : m_entries)
	{
		if (!e.visible || !e.inst->raycast(from, to, h))
			continue;
		if (!any || h.t < out.t)
		{
			out.cloth  = e.inst->id();
			out.tri    = h.tri;
			out.t      = h.t;
			out.point  = h.point;
			out.normal = h.normal;
			any = true;
		}
	}
	return any;
}

int ClothManager::shoot(const irr::core::vector3df& from, const irr::core::vector3df& to, float holeRadius)
{
	if (m_entries.empty())
		return 0;

	irr::core::vector3df dir = to - from;
	const float len = dir.getLength();
	if (len < 1.0e-5f)
		return 0;
	dir /= len;

	const float radius    = holeRadius < 0.0f ? s_bulletHole : holeRadius;
	const float pushReach = 0.4f + radius * 2.0f;

	int crossings = 0;
	std::vector<ClothInstance::RayHit> hits;
	for (Entry& e : m_entries)
	{
		if (!e.visible)
			continue;

		// The push: at each crossing of cloth that is still there (a round
		// through the middle of an existing hole flicks nothing)...
		e.inst->raycastAll(from, to, hits, kMaxCrossingsPerShot);
		for (const ClothInstance::RayHit& h : hits)
		{
			e.inst->pushSphere(h.point, pushReach, dir * s_bulletPush);
			++crossings;
		}

		// ...the hole: a round one painted into the sheet's damage mask
		// wherever the round meets it (and on the rim of a hole it clips),
		// carved out of the geometry on the next step. A no-op when this
		// cloth cannot tear -- editor, def, switch.
		e.inst->shootHole(from, to, radius * e.look.holeScale);
	}
	return crossings;
}

int ClothManager::substepsFor(int resolution) const
{
	int sub = m_params.substeps < 1 ? 1 : m_params.substeps;
	if (s_substepRes > 0 && resolution > s_substepRes)
		sub = (sub * resolution + s_substepRes - 1) / s_substepRes;
	return sub > kMaxSubsteps ? kMaxSubsteps : sub;
}

int ClothManager::slash(const irr::core::vector3df& a0, const irr::core::vector3df& b0,
                        const irr::core::vector3df& a1, const irr::core::vector3df& b1)
{
	// Along the swing: how the blade moved (a fan's pivot does not).
	return slashSurface({ a0, b0, b1, a0, b1, a1 }, (b1 - b0) + (a1 - a0));
}

int ClothManager::slashSurface(const std::vector<irr::core::vector3df>& blade, const irr::core::vector3df& sweepIn)
{
	if (m_entries.empty() || blade.size() < 3)
		return 0;

	irr::core::vector3df sweep = sweepIn;
	const float sweepLen = sweep.getLength();
	if (sweepLen > 1.0e-5f)
		sweep /= sweepLen;

	struct Freed
	{
		std::vector<ClothPiece> pieces;
		ClothSolver::Params     params;
		ClothDef                look;
		bool                    collide;
	};
	std::vector<Freed> freed;

	int cut = 0;
	for (Entry& e : m_entries)
	{
		if (!e.visible)
			continue;
		const int n = e.inst->cutSurface(blade.data(), blade.size());
		if (n == 0)
			continue;
		cut += n;

		// The nudge: every particle near a blade triangle that cut, along the
		// swing (a whole-blade sphere would push the far side of a big cloth).
		if (sweepLen > 1.0e-5f && s_slashPush > 0.0f)
		{
			for (size_t k = 0; k + 2 < blade.size(); k += 3)
			{
				const irr::core::vector3df c = (blade[k] + blade[k + 1] + blade[k + 2]) / 3.0f;
				float r = (blade[k] - c).getLength();
				if ((blade[k + 1] - c).getLength() > r) r = (blade[k + 1] - c).getLength();
				if ((blade[k + 2] - c).getLength() > r) r = (blade[k + 2] - c).getLength();
				e.inst->pushSphere(c, r, sweep * s_slashPush);
			}
		}

		if (!e.inst->pieces().empty())
		{
			freed.push_back(Freed{ std::move(e.inst->pieces()), e.inst->solver().params(), e.look, e.collide });
			e.inst->pieces().clear();
		}
	}

	// After the loop: spawning adds entries.
	for (Freed& f : freed)
		spawnPieces(f.pieces, f.params, f.look, f.collide);
	if (!freed.empty())
		retirePieces();
	return cut;
}

int ClothManager::slashArc(const irr::core::vector3df& pivot, const irr::core::vector3df& from,
                           const irr::core::vector3df& to, float reach, int steps)
{
	if (m_entries.empty() || !(reach > 0.0f))
		return 0;
	if (steps < 1)
		steps = 1;

	// The fan the blade sweeps, as one surface: one cut, one rebuild, and no
	// edge cut twice where two wedges meet.
	std::vector<irr::core::vector3df> fan;
	fan.reserve(static_cast<size_t>(steps) * 3);
	irr::core::vector3df prev = from;
	prev.normalize();
	const irr::core::vector3df first = prev;
	for (int i = 1; i <= steps; ++i)
	{
		const float t = static_cast<float>(i) / static_cast<float>(steps);
		irr::core::vector3df dir = from * (1.0f - t) + to * t;
		dir.normalize();
		fan.push_back(pivot);
		fan.push_back(pivot + prev * reach);
		fan.push_back(pivot + dir * reach);
		prev = dir;
	}
	return slashSurface(fan, prev - first);
}

void ClothManager::explode(const irr::core::vector3df& centre, float radius, float speed)
{
	if (m_entries.empty() || !(radius > 0.0f))
		return;
	if (speed < 0.0f)
		speed = s_blastSpeed;

	for (Entry& e : m_entries)
	{
		irr::core::aabbox3df box = e.inst->bounds();
		box.MinEdge -= irr::core::vector3df(radius, radius, radius);
		box.MaxEdge += irr::core::vector3df(radius, radius, radius);
		if (!box.isPointInside(centre))
			continue;

		e.inst->pushRadial(centre, radius, speed);
		// Shredded core (35% of the radius), ragged scorched fringe out to
		// 70%. The rest of the blast only throws the cloth around.
		m_blastSeed = m_blastSeed * 1664525u + 1013904223u;
		e.inst->blastHole(centre, radius * 0.7f, 0.5f, 0.6f, m_blastSeed);
	}
}
