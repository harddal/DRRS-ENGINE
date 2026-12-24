#include "ClothTests.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>
#include <string>

#include <spdlog/spdlog.h>

#include "ClothJobs.h"
#include "ClothManager.h"
#include "Engine/Engine.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/World/WorldManager.h"

// Engine-side half of the cloth self-tests: the entity pipeline, end to end.
// Kept out of ClothTests.cpp so the solver tests still build headless.

namespace
{
	int s_pass = 0;
	int s_fail = 0;

	void check(bool ok, const char* name, const std::string& detail)
	{
		if (ok)
		{
			++s_pass;
			spdlog::info("[cloth_test] PASS {} ({})", name, detail);
		}
		else
		{
			++s_fail;
			spdlog::error("[cloth_test] FAIL {} ({})", name, detail);
		}
	}

	std::string fmtd(const char* f, double a = 0.0, double b = 0.0, double c = 0.0)
	{
		char buf[256];
		snprintf(buf, sizeof(buf), f, a, b, c);
		return buf;
	}

	// Phase 2: a cloth dropped onto REAL PhysX geometry through the real
	// gather path -- a static box actor and a floor cooked the way the brush
	// world is (cookStaticTriangleMeshFromMemory), far from anything else.
	void testPhysXCollision()
	{
		using namespace physx;
		PhysicsManager* pm = PhysicsManager::Get();
		if (!pm)
		{
			check(false, "physx/scene", "no PhysicsManager");
			return;
		}
		if (!Engine::Get()->hasScene())
			Engine::Get()->openScene();
		PxScene* scene = pm->scene();
		check(scene != nullptr, "physx/scene", "");
		if (!scene)
			return;

		const PxVec3 at(40.0f, 0.0f, 40.0f);

		// 1 x 1 x 1 static box, top at y 1.5.
		PxRigidStatic* box = pm->physics()->createRigidStatic(PxTransform(at + PxVec3(0.0f, 1.0f, 0.0f)));
		PxShape* boxShape = PxRigidActorExt::createExclusiveShape(*box, PxBoxGeometry(0.5f, 0.5f, 0.5f),
		                                                          *pm->getDefaultMaterial());
		boxShape->setQueryFilterData(PxFilterData(RHG_STATIC, 0, 0, 0));
		scene->addActor(*box);

		// 10 x 10 floor at y 0: two triangles through the brush-world cook path.
		irr::scene::SMeshBuffer* mb = new irr::scene::SMeshBuffer();
		const float h = 5.0f;
		const irr::video::SColor white(255, 255, 255, 255);
		mb->Vertices.push_back(irr::video::S3DVertex(at.x - h, 0, at.z - h, 0, 1, 0, white, 0, 0));
		mb->Vertices.push_back(irr::video::S3DVertex(at.x - h, 0, at.z + h, 0, 1, 0, white, 0, 1));
		mb->Vertices.push_back(irr::video::S3DVertex(at.x + h, 0, at.z + h, 0, 1, 0, white, 1, 1));
		mb->Vertices.push_back(irr::video::S3DVertex(at.x + h, 0, at.z - h, 0, 1, 0, white, 1, 0));
		const irr::u16 idx[6] = { 0, 1, 2, 0, 2, 3 };
		for (irr::u16 i : idx) mb->Indices.push_back(i);
		irr::scene::SMesh* mesh = new irr::scene::SMesh();
		mesh->addMeshBuffer(mb);
		mb->drop();
		PxRigidStatic* floor = nullptr;
		pm->cookStaticTriangleMeshFromMemory(mesh, floor, PxVec3(0, 0, 0), PxQuat(PxIdentity), PxVec3(1, 1, 1));
		mesh->drop();
		check(floor != nullptr, "physx/floor_cooked", "");

		// A level 5 x 5 sheet centred over the box, free: 2 units overhang on
		// each side, so the skirt reaches the floor and the TRIANGLE path is
		// exercised, not just the box.
		ClothGridDesc d;
		d.origin = irr::core::vector3df(at.x - 2.5f, 2.5f, at.z - 2.5f);
		d.axisU  = irr::core::vector3df(1.0f, 0.0f, 0.0f);
		d.axisV  = irr::core::vector3df(0.0f, 0.0f, 1.0f);
		d.width = d.height = 5.0f;
		d.resU = d.resV = 30;
		d.pin = CPM_NONE;

		ClothManager& cm = ClothManager::get();
		const bool collisionWas = ClothManager::collisionEnabled();
		ClothManager::setCollisionEnabled(true);
		const uint32_t id = cm.spawnGrid(d);
		for (int i = 0; i < 180; ++i)
			cm.update(1000.0f / 60.0f);

		ClothInstance* inst = cm.find(id);
		if (inst)
		{
			const ClothColliderSet& set = inst->colliders();
			check(set.boxes.size() >= 1 && set.tris.size() >= 2, "physx/gathered",
			      fmtd("%.0f boxes, %.0f triangles", (double)set.boxes.size(), (double)set.tris.size()));

			const float thick = inst->solver().params().thickness;
			float worstBox = 1e30f, lowest = 1e30f;
			int hanging = 0;
			for (uint32_t i = 0; i < inst->solver().particleCount(); ++i)
			{
				const irr::core::vector3df w = inst->worldPosition(i);
				// Distance to the box (axis-aligned): positive outside.
				const float qx = std::fabs(w.X - at.x) - 0.5f, qy = std::fabs(w.Y - 1.0f) - 0.5f,
				            qz = std::fabs(w.Z - at.z) - 0.5f;
				const float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0, oz = qz > 0 ? qz : 0;
				float dist = std::sqrt(ox * ox + oy * oy + oz * oz);
				if (qx <= 0 && qy <= 0 && qz <= 0)
					dist = (qx > qy ? (qx > qz ? qx : qz) : (qy > qz ? qy : qz));
				if (dist < worstBox) worstBox = dist;
				if (w.Y < lowest) lowest = w.Y;
				if (w.Y < 1.3f) ++hanging;
			}
			check(worstBox >= thick - 5e-3f, "physx/box_no_penetration",
			      fmtd("closest particle %.4f from the box (thickness %.3f)", worstBox, thick));
			check(lowest >= thick - 5e-3f && lowest < 0.1f, "physx/floor_no_penetration",
			      fmtd("lowest particle y %.4f (resting on the floor at 0)", lowest));
			check(hanging > 40 && inst->solver().lastContacts() > 0, "physx/drapes",
			      fmtd("%.0f particles below the box top, %.0f touching", hanging,
			           (double)inst->solver().lastContacts()));
		}
		else
		{
			check(false, "physx/cloth_alive", "cloth was removed (went non-finite?)");
		}

		cm.remove(id);
		ClothManager::setCollisionEnabled(collisionWas);
		scene->removeActor(*box);
		box->release();
		if (floor)
		{
			scene->removeActor(*floor);
			floor->release();
		}
	}

	// Phase 3: anchors on a real dynamic body, and both kinds of push-back.
	// Gravity is switched off on the test cubes so the ONLY thing that can move
	// them is the cloth.
	void testPhysXCoupling()
	{
		using namespace physx;
		PhysicsManager* pm = PhysicsManager::Get();
		WorldManager*   wm = WorldManager::Get();
		if (!pm || !pm->scene() || !wm)
		{
			check(false, "coupling/setup", "no physics scene");
			return;
		}
		ClothManager& cm = ClothManager::get();
		const bool wasGame = Engine::Get()->isGameMode();
		Engine::Get()->setGameMode(true);
		const float tickMs = 1000.0f / 60.0f;

		auto actorOf = [&](entityid id) -> PxRigidDynamic* {
			anax::Entity& e = wm->managerSystem()->getEntityByID(id);
			if (!e.isValid() || !e.hasComponent<PhysicsComponent>())
				return nullptr;
			PxRigidActor* a = reinterpret_cast<PxRigidActor*>(e.getComponent<PhysicsComponent>().actor);
			return a ? a->is<PxRigidDynamic>() : nullptr;
		};
		auto tick = [&](int n) {
			for (int i = 0; i < n; ++i)
			{
				pm->update(tickMs);     // engine order: PhysX, then cloth
				cm.update(tickMs);
			}
			cm.frame(tickMs, true);     // reconcile + meshes, like a rendered frame
		};

		// --- a banner hanging from a floating cube ----------------------------------------
		const irr::core::vector3df boxAt(60.0f, 6.0f, 60.0f);
		const entityid boxId = wm->spawnEntity(_asset_ent("prop/cube"), "cloth_test_anchor_box", false, boxAt);
		wm->updateEntityQueues();
		PxRigidDynamic* box = actorOf(boxId);
		check(box != nullptr, "coupling/anchor_body_exists", "prop/cube has a dynamic actor");
		if (!box)
		{
			Engine::Get()->setGameMode(wasGame);
			return;
		}
		box->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, true);
		box->wakeUp();

		const entityid clothId = wm->spawnEntity(_asset_ent("cloth/banner"), "cloth_test_anchored", false, boxAt);
		wm->updateEntityQueues();
		anax::Entity& clothEnt = wm->managerSystem()->getEntityByID(clothId);
		if (!clothEnt.isValid() || !clothEnt.hasComponent<ClothComponent>())
		{
			check(false, "coupling/banner_spawned", "");
			Engine::Get()->setGameMode(wasGame);
			return;
		}
		ClothComponent& cc = clothEnt.getComponent<ClothComponent>();
		cc.def.anchorA    = "cloth_test_anchor_box";
		cc.def.anchorMode = ClothDef::ANCHOR_ALL_TO_A;
		cm.frame(tickMs, true);   // reconcile: build + bind

		check(cm.anchorState(cc.instanceId, ClothInstance::kSlotA) == ClothManager::ANCHOR_PULLING,
		      "coupling/anchor_binds_pulling", fmtd("state %.0f", cm.anchorState(cc.instanceId, ClothInstance::kSlotA)));

		ClothInstance* inst = cm.find(cc.instanceId);
		irr::core::vector3df offset0;
		if (inst && !inst->pins().empty())
			offset0 = inst->worldPosition(inst->pins().front()) -
			          irr::core::vector3df(box->getGlobalPose().p.x, box->getGlobalPose().p.y, box->getGlobalPose().p.z);
		const float y0 = box->getGlobalPose().p.y;

		tick(60);

		inst = cm.find(cc.instanceId);
		const PxVec3 bp = box->getGlobalPose().p;
		check(bp.y < y0 - 0.05f && box->getLinearVelocity().y < 0.0f, "coupling/banner_pulls_body_down",
		      fmtd("cube fell %.3f, now moving %.3f units/s", y0 - bp.y, box->getLinearVelocity().y));
		if (inst && !inst->pins().empty())
		{
			const irr::core::vector3df off = inst->worldPosition(inst->pins().front()) - irr::core::vector3df(bp.x, bp.y, bp.z);
			check(off.getDistanceFrom(offset0) < 0.05f, "coupling/pins_ride_body",
			      fmtd("pin drifted %.4f from its spot on the cube", off.getDistanceFrom(offset0)));
		}

		// --- the anchor is destroyed: its pins let go ----------------------------------------
		const uint32_t instId = cc.instanceId;
		wm->killEntityByID(static_cast<int>(boxId));
		wm->updateEntityQueues();
		tick(1);
		inst = cm.find(instId);
		check(inst && inst->pins().empty() &&
		      cm.anchorState(instId, ClothInstance::kSlotA) == ClothManager::ANCHOR_RELEASED,
		      "coupling/release_on_anchor_death", inst ? fmtd("%.0f pins left", (double)inst->pins().size()) : "cloth gone");

		wm->killEntityByID(static_cast<int>(clothId));
		wm->updateEntityQueues();

		// --- a sheet dropped onto a floating cube pushes it down ----------------------------
		const irr::core::vector3df padAt(70.0f, 2.0f, 70.0f);
		const entityid padId = wm->spawnEntity(_asset_ent("prop/cube"), "cloth_test_contact_box", false, padAt);
		wm->updateEntityQueues();
		PxRigidDynamic* pad = actorOf(padId);
		if (pad)
		{
			pad->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, true);
			pad->wakeUp();
			const PxBounds3 b = pad->getWorldBounds();

			ClothGridDesc d;
			d.width = d.height = 1.0f;   // smaller than the cube's top: all of it lands on it
			d.resU = d.resV = 12;
			d.pin   = CPM_NONE;
			d.axisU = irr::core::vector3df(1.0f, 0.0f, 0.0f);
			d.axisV = irr::core::vector3df(0.0f, 0.0f, 1.0f);
			d.origin = irr::core::vector3df(padAt.X - 0.5f, b.maximum.y + 0.5f, padAt.Z - 0.5f);
			const uint32_t sheet = cm.spawnGrid(d);
			const float py0 = pad->getGlobalPose().p.y;
			tick(90);
			check(pad->getGlobalPose().p.y < py0 - 0.01f, "coupling/contact_pushes_body",
			      fmtd("cube pushed down %.4f by the sheet on it", py0 - pad->getGlobalPose().p.y));
			cm.remove(sheet);
		}
		else
		{
			check(false, "coupling/contact_body_exists", "");
		}
		wm->killEntityByID(static_cast<int>(padId));
		wm->updateEntityQueues();

		Engine::Get()->setGameMode(wasGame);
	}

	// Phase 4a: shots, cuts, pieces, blasts -- through the manager, on a real
	// banner entity, with meshes. (The weapon hooks themselves live in Game/:
	// WaterBallistics::pierce / stepProjectile, WeaponEffects::explosionAt.)
	void testTearing()
	{
		WorldManager*   wm = WorldManager::Get();
		PhysicsManager* pm = PhysicsManager::Get();
		ClothManager&   cm = ClothManager::get();
		const bool wasGame = Engine::Get()->isGameMode();
		const bool previewWas = ClothManager::editorPreview();
		Engine::Get()->setGameMode(true);
		const float tickMs = 1000.0f / 60.0f;
		auto tick = [&](int n) {
			for (int i = 0; i < n; ++i)
			{
				if (pm && pm->scene())
					pm->update(tickMs);
				cm.update(tickMs);
			}
			cm.frame(tickMs, true);
		};

		// banner.ent: 1.2 x 2.4, 12 x 24 segments (0.1 cells), top edge pinned.
		// Top edge centred on (80, 6, 80): it spans x 79.4..80.6, y 3.6..6, z 80.
		const entityid id = wm->spawnEntity(_asset_ent("cloth/banner"), "cloth_tear_test", false,
		                                    irr::core::vector3df(80.0f, 6.0f, 80.0f));
		wm->updateEntityQueues();
		anax::Entity& ent = wm->managerSystem()->getEntityByID(id);
		if (!ent.isValid() || !ent.hasComponent<ClothComponent>())
		{
			check(false, "tear/engine_banner_spawned", "");
			Engine::Get()->setGameMode(wasGame);
			return;
		}
		ClothComponent& cc = ent.getComponent<ClothComponent>();
		cm.frame(tickMs, true);
		tick(20);

		ClothInstance* inst = cm.find(cc.instanceId);
		if (!inst)
		{
			check(false, "tear/engine_banner_built", "");
			Engine::Get()->setGameMode(wasGame);
			return;
		}
		const size_t tris0 = inst->triangles().size() / 3;

		// --- one round through the middle --------------------------------------------
		const int crossings = cm.shoot(irr::core::vector3df(80.03f, 4.83f, 78.0f), irr::core::vector3df(80.03f, 4.83f, 82.0f));
		tick(1);
		inst = cm.find(cc.instanceId);
		const ClothMesh* mesh = cm.mesh(cc.instanceId);
		const size_t tris1 = inst ? inst->triangles().size() / 3 : 0;
		// A round hole: painted into the mask, carved out of the geometry on
		// the next step, and a second round through it meets nothing.
		ClothManager::ClothHit again;
		const bool through = !cm.raycast(irr::core::vector3df(80.03f, 4.83f, 78.0f), irr::core::vector3df(80.03f, 4.83f, 82.0f), again);
		check(crossings == 1 && inst && inst->holeCount() == 1 && inst->tornTotal() > 0 && through,
		      "tear/engine_round_punches_hole",
		      fmtd("%.0f crossing(s), triangles %.0f -> %.0f (carved), clear through", crossings, (double)tris0, (double)tris1));
		if (mesh && mesh->valid() && inst)
		{
			irr::scene::IMesh* m = mesh->node()->getMesh();
			const irr::u32 verts = m && m->getMeshBufferCount() ? m->getMeshBuffer(0)->getVertexCount() : 0;
			const irr::u32 idx   = m && m->getMeshBufferCount() ? m->getMeshBuffer(0)->getIndexCount() : 0;
			check(mesh->topologyVersion() == inst->topologyVersion() &&
			      verts == 2 * inst->solver().particleCount() && idx == 2 * inst->triangles().size(),
			      "tear/engine_mesh_refreshed", fmtd("%.0f vertices, %.0f indices", verts, idx));
			// Drawn through the mask: alpha-tested material, the composite on
			// layer 0, which the prepass and shadow pass cut out at 0.5 too.
			const irr::video::SMaterial& mat = mesh->node()->getMaterial(0);
			check(mesh->showsHoles() && mat.MaterialType == ShaderMaterialManager::get("phong_perpixel_masked") &&
			      ShaderMaterialManager::cutoutRef(mat) > 0.0f && mat.getTexture(0) &&
			      std::string(mat.getTexture(0)->getName().getPath().c_str()).find("cloth_composite") != std::string::npos,
			      "hole/engine_drawn_through_mask",
			      fmtd("cut-out ref %.2f", ShaderMaterialManager::cutoutRef(mat)));
		}
		else
		{
			check(false, "tear/engine_mesh_refreshed", "no mesh");
		}

		// --- a burst across the whole width cuts the bottom off --------------------------
		const size_t pieces0 = cm.pieceCount();
		for (float x = 79.3f; x <= 80.71f; x += 0.04f)
			cm.shoot(irr::core::vector3df(x, 5.0f, 78.0f), irr::core::vector3df(x, 5.0f, 82.0f));
		tick(2);
		inst = cm.find(cc.instanceId);
		check(cm.pieceCount() == pieces0 + 1 && inst && !inst->pins().empty() && inst->solver().finite(),
		      "tear/engine_cut_drops_piece",
		      fmtd("pieces %.0f -> %.0f, banner keeps %.0f particles", (double)pieces0, (double)cm.pieceCount(),
		           inst ? (double)inst->solver().particleCount() : 0.0));

		// The piece falls, then ages out.
		const float lifeWas = ClothManager::pieceLifetime();
		ClothManager::setPieceLifetime(0.5f);
		tick(45);
		check(cm.pieceCount() == pieces0, "tear/engine_piece_retires", fmtd("%.0f pieces left", (double)cm.pieceCount()));
		ClothManager::setPieceLifetime(lifeWas);

		// --- a blast shreds what is left; the entity keeps its instance ------------------
		const uint32_t before = cc.instanceId;
		const int tornBefore = inst ? inst->tornTotal() : 0;
		cm.explode(irr::core::vector3df(80.0f, 5.5f, 79.7f), 3.0f);
		tick(6);
		inst = cm.find(cc.instanceId);
		check(cc.instanceId == before && inst && inst->tornTotal() > tornBefore + 20,
		      "tear/engine_blast_tears_in_place",
		      inst ? fmtd("torn %.0f -> %.0f, %.0f triangles left", tornBefore, inst->tornTotal(),
		                  (double)(inst->triangles().size() / 3)) : "instance gone (would be rebuilt whole)");

		wm->killEntityByID(static_cast<int>(id));
		wm->updateEntityQueues();

		// --- an untearable cloth only flutters --------------------------------------------
		{
			ClothDef def;
			def.width = def.height = 1.0f;
			def.segmentsU = def.segmentsV = 10;
			def.tearable = false;
			irr::core::matrix4 frame;
			frame.setTranslation(irr::core::vector3df(90.0f, 6.0f, 90.0f));
			const uint32_t sheet = cm.spawn(def, frame, true);
			tick(2);
			const int n = cm.shoot(irr::core::vector3df(90.0f, 5.5f, 88.0f), irr::core::vector3df(90.0f, 5.5f, 92.0f));
			cm.explode(irr::core::vector3df(90.0f, 5.5f, 89.8f), 2.0f);
			tick(3);
			ClothInstance* s = cm.find(sheet);
			check(n == 1 && s && s->tornTotal() == 0 && s->solver().kineticEnergy() > 0.0f, "tear/engine_untearable_flutters",
			      s ? fmtd("torn %.0f, KE %.4f J", s->tornTotal(), s->solver().kineticEnergy()) : "gone");
			cm.remove(sheet);
		}

		// --- the editor preview never tears -------------------------------------------------
		{
			Engine::Get()->setGameMode(false);
			ClothManager::setEditorPreview(true);
			ClothGridDesc d;
			d.origin = irr::core::vector3df(95.0f, 6.0f, 95.0f);
			d.width = d.height = 1.0f;
			d.resU = d.resV = 10;
			const uint32_t sheet = cm.spawnGrid(d);
			for (int i = 0; i < 3; ++i)
				cm.frame(tickMs, false);
			cm.shoot(irr::core::vector3df(95.5f, 5.5f, 93.0f), irr::core::vector3df(95.5f, 5.5f, 97.0f));
			for (int i = 0; i < 3; ++i)
				cm.frame(tickMs, false);
			ClothInstance* s = cm.find(sheet);
			check(s && s->tornTotal() == 0, "tear/engine_editor_never_tears", s ? fmtd("torn %.0f", s->tornTotal()) : "gone");
			cm.remove(sheet);
		}

		ClothManager::setEditorPreview(previewWas);
		Engine::Get()->setGameMode(wasGame);
	}

	void testSlash()
	{
		WorldManager*   wm = WorldManager::Get();
		PhysicsManager* pm = PhysicsManager::Get();
		ClothManager&   cm = ClothManager::get();
		const bool wasGame = Engine::Get()->isGameMode();
		Engine::Get()->setGameMode(true);
		const float tickMs = 1000.0f / 60.0f;
		auto tick = [&](int n) {
			for (int i = 0; i < n; ++i)
			{
				if (pm && pm->scene())
					pm->update(tickMs);
				cm.update(tickMs);
			}
			cm.frame(tickMs, true);
		};

		// banner.ent at (70, 6, 70): x 69.4..70.6, y 3.6..6, z 70, 0.1 cells.
		const entityid id = wm->spawnEntity(_asset_ent("cloth/banner"), "cloth_slash_test", false,
		                                    irr::core::vector3df(70.0f, 6.0f, 70.0f));
		wm->updateEntityQueues();
		anax::Entity& ent = wm->managerSystem()->getEntityByID(id);
		if (!ent.isValid() || !ent.hasComponent<ClothComponent>())
		{
			check(false, "cut/engine_banner_spawned", "");
			Engine::Get()->setGameMode(wasGame);
			return;
		}
		ClothComponent& cc = ent.getComponent<ClothComponent>();
		cm.frame(tickMs, true);
		tick(20);
		ClothInstance* inst = cm.find(cc.instanceId);
		if (!inst)
		{
			check(false, "cut/engine_banner_built", "");
			Engine::Get()->setGameMode(wasGame);
			return;
		}

		// A sword-height swing from in front: a 100-degree fan at y 4.75 (mid
		// cell), wide enough to cross the whole banner.
		const uint32_t before = cc.instanceId;
		const size_t pieces0 = cm.pieceCount();
		const float y = 4.75f;
		const float half = 50.0f * irr::core::DEGTORAD;
		const int n = cm.slashArc(irr::core::vector3df(70.0f, y, 68.5f),
		                          irr::core::vector3df(-std::sin(half), 0.0f, std::cos(half)),
		                          irr::core::vector3df( std::sin(half), 0.0f, std::cos(half)), 3.0f);
		inst = cm.find(cc.instanceId);
		float lowest = 1e30f;
		if (inst)
			for (uint32_t i = 0; i < inst->solver().particleCount(); ++i)
				if (inst->worldPosition(i).Y < lowest)
					lowest = inst->worldPosition(i).Y;
		check(n > 0 && cc.instanceId == before && inst && inst->tornTotal() == 0 && cm.pieceCount() == pieces0 + 1,
		      "cut/engine_slash_drops_bottom",
		      fmtd("%.0f edges cut, pieces %.0f -> %.0f", n, (double)pieces0, (double)cm.pieceCount()));
		check(inst && std::fabs(lowest - y) < 0.02f, "cut/engine_slash_edge_at_cut",
		      fmtd("banner now ends at y %.4f (cut at %.2f)", lowest, y));

		tick(1);
		inst = cm.find(cc.instanceId);
		const ClothMesh* mesh = cm.mesh(cc.instanceId);
		if (mesh && mesh->valid() && inst)
		{
			irr::scene::IMesh* m = mesh->node()->getMesh();
			const irr::u32 verts = m && m->getMeshBufferCount() ? m->getMeshBuffer(0)->getVertexCount() : 0;
			check(mesh->topologyVersion() == inst->topologyVersion() && verts == 2 * inst->solver().particleCount(),
			      "cut/engine_mesh_refreshed", fmtd("%.0f vertices", verts));
		}
		else
		{
			check(false, "cut/engine_mesh_refreshed", "no mesh");
		}

		// The rest hangs on, stable.
		tick(60);
		inst = cm.find(cc.instanceId);
		check(inst && inst->solver().finite() && inst->solver().maxStretchRatio() < 1.2f, "cut/engine_rest_hangs_on",
		      inst ? fmtd("max stretch %.3f", inst->solver().maxStretchRatio()) : "gone");

		wm->killEntityByID(static_cast<int>(id));
		wm->updateEntityQueues();

		// Untearable: the blade passes through without a mark.
		{
			ClothDef def;
			def.width = def.height = 1.0f;
			def.segmentsU = def.segmentsV = 10;
			def.tearable = false;
			irr::core::matrix4 frame;
			frame.setTranslation(irr::core::vector3df(60.0f, 6.0f, 60.0f));
			const uint32_t sheet = cm.spawn(def, frame, true);
			tick(2);
			const int m = cm.slashArc(irr::core::vector3df(60.0f, 5.45f, 58.5f),
			                          irr::core::vector3df(-std::sin(half), 0.0f, std::cos(half)),
			                          irr::core::vector3df( std::sin(half), 0.0f, std::cos(half)), 3.0f);
			ClothInstance* s = cm.find(sheet);
			check(m == 0 && s && s->cutTotal() == 0, "cut/engine_untearable_uncut", fmtd("%.0f edges cut", m));
			cm.remove(sheet);
		}

		// Resolution: a 48-segment cloth runs 8 x 48 / 32 = 12 substeps, a
		// 20-segment one the global 8 (ClothSolver.h, RESOLUTION).
		{
			ClothDef fine;
			fine.width = fine.height = 2.0f;
			fine.segmentsU = fine.segmentsV = 48;
			irr::core::matrix4 frame;
			frame.setTranslation(irr::core::vector3df(50.0f, 6.0f, 50.0f));
			const uint32_t a = cm.spawn(fine, frame, true);
			ClothDef coarse = fine;
			coarse.segmentsU = coarse.segmentsV = 20;
			frame.setTranslation(irr::core::vector3df(54.0f, 6.0f, 50.0f));
			const uint32_t b = cm.spawn(coarse, frame, true);
			tick(1);
			ClothInstance* fa = cm.find(a);
			ClothInstance* fb = cm.find(b);
			const int sa = fa ? fa->solver().params().substeps : 0;
			const int sb = fb ? fb->solver().params().substeps : 0;
			check(sa == 12 && sb == cm.params().substeps && cm.substepsFor(64) == 16, "resolution/engine_substeps_scale",
			      fmtd("48 segments: %.0f substeps, 20: %.0f, 64 would get %.0f", sa, sb, cm.substepsFor(64)));
			cm.remove(a);
			cm.remove(b);
		}

		Engine::Get()->setGameMode(wasGame);
	}

	// Sleeping, on a real banner entity with PhysX around it.
	void testSleepEngine()
	{
		using namespace physx;
		WorldManager*   wm = WorldManager::Get();
		PhysicsManager* pm = PhysicsManager::Get();
		ClothManager&   cm = ClothManager::get();
		const bool wasGame = Engine::Get()->isGameMode();
		Engine::Get()->setGameMode(true);
		const float tickMs = 1000.0f / 60.0f;
		auto tick = [&](int n) {
			for (int i = 0; i < n; ++i)
			{
				if (pm && pm->scene())
					pm->update(tickMs);
				cm.update(tickMs);
			}
			cm.frame(tickMs, true);
		};

		// banner.ent at (40, 6, 40): x 39.4..40.6, y 3.6..6, z 40.
		const entityid id = wm->spawnEntity(_asset_ent("cloth/banner"), "cloth_sleep_test", false,
		                                    irr::core::vector3df(40.0f, 6.0f, 40.0f));
		wm->updateEntityQueues();
		anax::Entity& ent = wm->managerSystem()->getEntityByID(id);
		if (!ent.isValid() || !ent.hasComponent<ClothComponent>())
		{
			check(false, "sleep/engine_banner_spawned", "");
			Engine::Get()->setGameMode(wasGame);
			return;
		}
		ClothComponent& cc = ent.getComponent<ClothComponent>();
		cm.frame(tickMs, true);
		tick(120);
		ClothInstance* inst = cm.find(cc.instanceId);
		check(inst && inst->asleep() && inst->lastStepMs() == 0.0f, "sleep/engine_banner_sleeps",
		      inst ? fmtd("asleep %.0f, %.0f of %.0f cloth asleep", inst->asleep(), (double)cm.sleepingCount(), (double)cm.count()) : "gone");

		// A round through it wakes it.
		cm.shoot(irr::core::vector3df(40.03f, 4.83f, 38.0f), irr::core::vector3df(40.03f, 4.83f, 42.0f));
		inst = cm.find(cc.instanceId);
		check(inst && !inst->asleep(), "sleep/engine_shot_wakes", "");
		tick(900);
		inst = cm.find(cc.instanceId);
		check(inst && inst->asleep(), "sleep/engine_settles_again", inst ? fmtd("KE %.5f J", inst->solver().kineticEnergy()) : "gone");

		// A crate falling past it, close enough to touch, wakes it (no hit,
		// no pin moved: only the moving-body test can see this).
		const entityid boxId = wm->spawnEntity(_asset_ent("prop/cube"), "cloth_sleep_box", false,
		                                       irr::core::vector3df(40.0f, 8.0f, 40.7f));
		wm->updateEntityQueues();
		bool woke = false;
		for (int i = 0; i < 90 && !woke; ++i)
		{
			tick(1);
			inst = cm.find(cc.instanceId);
			woke = inst && !inst->asleep();
		}
		check(woke, "sleep/engine_moving_body_wakes", "");

		// Self-collision: on from the def (the banner's .ent predates the field,
		// so this is the default), off with the global switch, back on after.
		inst = cm.find(cc.instanceId);
		const bool selfOn = inst && inst->solver().params().selfCollision &&
		                    inst->solver().params().selfThickness == cc.def.selfThickness && cc.def.selfCollide;
		ClothManager::setSelfCollision(false);
		tick(1);
		inst = cm.find(cc.instanceId);
		const bool selfOff = inst && !inst->solver().params().selfCollision;
		ClothManager::setSelfCollision(true);
		tick(1);
		inst = cm.find(cc.instanceId);
		check(selfOn && selfOff && inst && inst->solver().params().selfCollision, "self/engine_def_and_switch",
		      fmtd("on %.0f, off %.0f", selfOn, selfOff));

		// Off = it never sleeps.
		ClothManager::setSleepEnabled(false);
		tick(120);
		inst = cm.find(cc.instanceId);
		check(inst && !inst->asleep(), "sleep/engine_switch_off", "");
		ClothManager::setSleepEnabled(true);

		wm->killEntityByID(static_cast<int>(boxId));
		wm->killEntityByID(static_cast<int>(id));
		wm->updateEntityQueues();
		Engine::Get()->setGameMode(wasGame);
	}

	// Per-cloth jobs on PhysX's workers (ClothJobs.h): every job runs exactly
	// once, and a cloth steps bit-identically whichever thread takes it.
	void testThreads()
	{
		PhysicsManager* pm = PhysicsManager::Get();
		if (pm && !Engine::Get()->hasScene())
			Engine::Get()->openScene();
		physx::PxCpuDispatcher* disp = (pm && pm->scene()) ? pm->scene()->getCpuDispatcher() : nullptr;
		const int workers = disp ? static_cast<int>(disp->getWorkerCount()) : 0;
		if (workers == 0)
		{
			check(true, "threads/engine_skipped", "no dispatcher workers (physics.xml <threads> 0): serial only");
			return;
		}

		ClothJobs jobs;

		// 1. Many tiny jobs: each index once, none lost or doubled.
		{
			const size_t n = 5000;
			std::unique_ptr<std::atomic<int>[]> hits(new std::atomic<int>[n]);
			for (size_t i = 0; i < n; ++i)
				hits[i].store(0);
			int bad = 0;
			for (int round = 0; round < 20; ++round)
			{
				jobs.run(disp, n, [&](size_t i) { hits[i].fetch_add(1, std::memory_order_relaxed); }, 16);
				for (size_t i = 0; i < n; ++i)
					if (hits[i].exchange(0) != 1)
						++bad;
			}
			check(bad == 0, "threads/engine_each_job_once", fmtd("%.0f bad of 100000 (workers %.0f)", bad, workers));
		}

		// 2. Four moving cloths (self-collision on), stepped serially and in
		// parallel from the same start: positions must match to the bit.
		auto build = [](std::vector<std::unique_ptr<ClothInstance>>& out)
		{
			const ClothPinMode pins[4] = { CPM_LEFT_EDGE, CPM_TOP_EDGE, CPM_TOP_CORNERS, CPM_LEFT_EDGE };
			for (int k = 0; k < 4; ++k)
			{
				std::unique_ptr<ClothInstance> c(new ClothInstance(900u + static_cast<uint32_t>(k)));
				ClothGridDesc d;
				d.width = d.height = 2.0f;
				d.resU = d.resV = 24 + 4 * k;
				d.massPerArea = 0.25f;
				d.origin = irr::core::vector3df(50.0f + 3.0f * k, 10.0f, 50.0f);
				d.axisU  = irr::core::vector3df(1, 0, 0);
				d.axisV  = irr::core::vector3df(0, -0.8f, 0.6f);
				d.pin    = pins[k];
				c->buildGrid(d);
				ClothSolver::Params& p = c->solver().params();
				p.gravity       = ClothVec3(0.0f, -39.24f, 0.0f);
				p.substeps      = 8;
				p.selfCollision = true;
				c->setSleepEnabled(false);
				out.push_back(std::move(c));
			}
		};
		std::vector<std::unique_ptr<ClothInstance>> serial, parallel;
		build(serial);
		build(parallel);
		const float dt = 1.0f / 60.0f;
		size_t helperRan = 0;
		for (int t = 0; t < 90; ++t)
		{
			for (auto& c : serial)
				c->step(dt);
			jobs.run(disp, parallel.size(), [&](size_t i) { parallel[i]->step(dt); }, 16);
			helperRan += jobs.lastHelperJobs();
		}
		size_t differ = 0, total = 0;
		for (size_t k = 0; k < serial.size(); ++k)
		{
			const auto& a = serial[k]->solver().positions();
			const auto& b = parallel[k]->solver().positions();
			if (a.size() != b.size())
			{
				differ += a.size() + 1;
				continue;
			}
			total += a.size();
			for (size_t i = 0; i < a.size(); ++i)
				if (std::memcmp(&a[i], &b[i], sizeof(ClothVec3)) != 0)
					++differ;
		}
		check(differ == 0 && total > 0, "threads/engine_bit_identical",
		      fmtd("%.0f of %.0f particles differ", (double)differ, (double)total));
		check(helperRan > 0, "threads/engine_helpers_work",
		      fmtd("%.0f of 360 cloth steps ran on a worker", (double)helperRan));
	}

	// LOD (ClothManager.h, LOD): slow motion offscreen / when small, full rate
	// on screen and whenever something drives the cloth.
	void testLod()
	{
		ClothManager& cm = ClothManager::get();
		auto* rm = RenderManager::Get();
		irr::scene::ICameraSceneNode* cam = rm && rm->sceneManager() ? rm->sceneManager()->getActiveCamera() : nullptr;
		if (!cam)
		{
			check(true, "lod/engine_skipped", "no active camera");
			return;
		}
		const bool sleepWas = ClothManager::sleepEnabled();
		ClothManager::setSleepEnabled(false);   // count steps without sleep interfering
		const float tickMs = 1000.0f / 60.0f;

		const irr::core::vector3df eye = cam->getAbsolutePosition();
		irr::core::vector3df fwd = cam->getTarget() - eye;
		fwd.Y = 0.0f;
		if (fwd.getLength() < 1e-4f)
			fwd = irr::core::vector3df(0, 0, 1);
		fwd.normalize();
		irr::core::vector3df right = irr::core::vector3df(0, 1, 0).crossProduct(fwd);
		right.normalize();

		auto spawnAt = [&](const irr::core::vector3df& centre) -> uint32_t
		{
			ClothGridDesc d;
			d.width = d.height = 2.0f;
			d.resU = d.resV = 16;
			d.origin = centre - right * 1.0f + irr::core::vector3df(0, 1.0f, 0);
			d.axisU  = right;
			d.axisV  = irr::core::vector3df(0, -1, 0);
			d.pin    = CPM_TOP_EDGE;
			return cm.spawnGrid(d);
		};
		// Steps over n ticks (motionVersion bumps once per awake step).
		auto stepsOver = [&](uint32_t id, int n) -> int
		{
			ClothInstance* c = cm.find(id);
			if (!c)
				return -1;
			const uint32_t v0 = c->motionVersion();
			for (int i = 0; i < n; ++i)
				cm.update(tickMs);
			c = cm.find(id);
			return c ? static_cast<int>(c->motionVersion() - v0) : -1;
		};

		const int offStride = ClothManager::lodOffscreenStride();

		// Behind the camera: slow motion once the spawn's disturbance has passed.
		const uint32_t behind = spawnAt(eye - fwd * 12.0f + irr::core::vector3df(0, 1.0f, 0));
		stepsOver(behind, ClothInstance::kFullRateTicks + 5);
		const int sBehind = stepsOver(behind, 40);
		check(sBehind == 40 / offStride && cm.lodState(behind) == ClothManager::LOD_OFFSCREEN, "lod/engine_offscreen_slowed",
		      fmtd("%.0f steps in 40 ticks (want %.0f), state %.0f", sBehind, 40 / offStride, cm.lodState(behind)));

		// A push wakes it: full rate for kFullRateTicks.
		if (ClothInstance* c = cm.find(behind))
			c->pushSphere(c->worldPosition(c->pins().front()) + irr::core::vector3df(0, -1.0f, 0), 1.0f,
			              irr::core::vector3df(0, 0, 3.0f));
		const int sPushed = stepsOver(behind, 20);
		check(sPushed == 20 && cm.lodState(behind) == ClothManager::LOD_HELD_DISTURBED, "lod/engine_push_full_rate",
		      fmtd("%.0f steps in 20 ticks, state %.0f", sPushed, cm.lodState(behind)));

		// Moving pins (a carried cloth): full rate while they move.
		stepsOver(behind, ClothInstance::kFullRateTicks + 5);
		int sCarried = 0;
		if (ClothInstance* c = cm.find(behind))
		{
			const uint32_t v0 = c->motionVersion();
			for (int i = 1; i <= 20; ++i)
			{
				c->setPinOffset(irr::core::vector3df(0.02f * i, 0, 0));
				cm.update(tickMs);
				c = cm.find(behind);
				if (!c)
					break;
			}
			sCarried = c ? static_cast<int>(c->motionVersion() - v0) : -1;
		}
		check(sCarried == 20, "lod/engine_moving_pins_full_rate", fmtd("%.0f steps in 20 ticks", sCarried));

		// In front, close: every tick.
		const uint32_t front = spawnAt(eye + fwd * 4.0f);
		stepsOver(front, ClothInstance::kFullRateTicks + 5);
		const int sFront = stepsOver(front, 20);
		check(sFront == 20 && cm.lodState(front) == ClothManager::LOD_FULL, "lod/engine_onscreen_full_rate",
		      fmtd("%.0f steps in 20 ticks, state %.0f", sFront, cm.lodState(front)));

		// In front but small (twice the distance where it drops under lodFarSize).
		const float r = std::sqrt(8.0f) * 0.5f;   // 2 x 2 sheet's bounds, roughly
		const float dFar = 2.0f * r / (ClothManager::lodFarSize() * std::tan(cam->getFOV() * 0.5f));
		if (dFar < cam->getFarValue() * 0.8f)
		{
			const uint32_t far1 = spawnAt(eye + fwd * dFar);
			stepsOver(far1, ClothInstance::kFullRateTicks + 5);
			// Spread, not skipped: a step every tick, 1/stride of the substeps.
			const int sFar = stepsOver(far1, 40);
			const int farStride = ClothManager::lodFarStride();
			const int full = cm.substepsFor(16);
			int part = (full + farStride / 2) / farStride;
			if (part < 1) part = 1;
			ClothInstance* fc = cm.find(far1);
			const int subs = fc ? fc->solver().params().substeps : -1;
			check(sFar == 40 && subs == part && cm.lodState(far1) == ClothManager::LOD_FAR, "lod/engine_far_spread",
			      fmtd("%.0f steps in 40 ticks at %.0f units, %.0f substeps", sFar, dFar, subs));
			cm.remove(far1);
		}
		else
		{
			check(true, "lod/engine_far_skipped", fmtd("far distance %.0f beyond the far plane", dFar));
		}

		// Switch off: everything every tick.
		ClothManager::setLodEnabled(false);
		const int sOff = stepsOver(behind, 20);
		ClothManager::setLodEnabled(true);
		check(sOff == 20, "lod/engine_switch_off", fmtd("%.0f steps in 20 ticks", sOff));

		cm.remove(behind);
		cm.remove(front);
		ClothManager::setSleepEnabled(sleepWas);
	}

	void moveEntity(anax::Entity& e, const irr::core::vector3df& pos)
	{
		auto& tc = e.getComponent<TransformComponent>();
		tc.position = pos;
		if (tc.node)
		{
			tc.node->setPosition(pos);
			tc.node->updateAbsolutePosition();
		}
	}
}

namespace ClothTests
{
	int runEngine()
	{
		s_pass = 0;
		s_fail = 0;
		spdlog::info("[cloth_test] engine integration starting");
		// The pipeline tests count ticks and place cloth wherever: LOD off
		// for them (testLod covers it, with it on).
		const bool lodWas = ClothManager::lodEnabled();
		ClothManager::setLodEnabled(false);

		WorldManager* wm = WorldManager::Get();
		ClothManager& cm = ClothManager::get();
		const bool previewWas = ClothManager::editorPreview();
		const float kFrameMs = 16.0f;

		// banner.ent: 1.2 x 2.4, 12 x 24 segments, top edge pinned.
		const irr::core::vector3df start(0.0f, 5.0f, 0.0f);
		const entityid id = wm->spawnEntity(_asset_ent("cloth/banner"), "cloth_engine_test", false, start);
		wm->updateEntityQueues();

		anax::Entity& e = wm->managerSystem()->getEntityByID(id);
		const bool hasComp = e.isValid() && e.hasComponent<ClothComponent>();
		check(hasComp, "engine/preset_loads", "content/entity/cloth/banner.ent has a ClothComponent");
		if (!hasComp)
		{
			spdlog::info("[cloth_test] ENGINE SUMMARY {} passed, {} failed", s_pass, s_fail);
			return s_fail;
		}
		auto& cc = e.getComponent<ClothComponent>();

		// --- build at rest (editor, preview off) ---------------------------------
		ClothManager::setEditorPreview(false);
		cm.frame(kFrameMs, false);

		ClothInstance* inst = cm.find(cc.instanceId);
		check(inst != nullptr, "engine/instance_built", fmtd("instance id %.0f", cc.instanceId));
		if (inst)
		{
			check(inst->solver().particleCount() == 13 * 25, "engine/particle_count",
			      fmtd("%.0f (want 325)", (double)inst->solver().particleCount()));

			const irr::core::vector3df p0 = inst->worldPosition(inst->pins().front());
			const irr::core::vector3df p1 = inst->worldPosition(inst->pins().back());
			check(p0.equals(irr::core::vector3df(-0.6f, 5.0f, 0.0f), 1e-3f) &&
			      p1.equals(irr::core::vector3df(0.6f, 5.0f, 0.0f), 1e-3f),
			      "engine/top_edge_on_entity", fmtd("pins x %.2f .. %.2f at y %.2f", p0.X, p1.X, p0.Y));

			const ClothMesh* mesh = cm.mesh(cc.instanceId);
			check(mesh && mesh->valid() && mesh->node()->isVisible(), "engine/mesh_in_scene",
			      mesh ? "node attached and visible" : "no mesh");
			if (mesh && mesh->valid())
			{
				irr::scene::IMesh* m = mesh->node()->getMesh();
				const irr::u32 verts = m && m->getMeshBufferCount() ? m->getMeshBuffer(0)->getVertexCount() : 0;
				check(verts == 2 * 325, "engine/mesh_two_sided", fmtd("%.0f vertices (want 650: front + back)", verts));
			}
		}

		// --- move the entity, preview off: rebuilt at rest in the new place ------
		const uint32_t firstId = cc.instanceId;
		moveEntity(e, irr::core::vector3df(3.0f, 5.0f, 0.0f));
		cm.frame(kFrameMs, false);
		inst = cm.find(cc.instanceId);
		if (inst)
		{
			const irr::core::vector3df p0 = inst->worldPosition(inst->pins().front());
			check(p0.equals(irr::core::vector3df(2.4f, 5.0f, 0.0f), 1e-3f), "engine/follows_move_at_rest",
			      fmtd("first pin at (%.2f, %.2f, %.2f)", p0.X, p0.Y, p0.Z));
		}
		check(cm.find(firstId) == nullptr || firstId == cc.instanceId, "engine/old_instance_released", "");

		// --- preview on: it simulates, and stays finite ------------------------------
		ClothManager::setEditorPreview(true);
		for (int i = 0; i < 60; ++i)
			cm.frame(kFrameMs, false);
		inst = cm.find(cc.instanceId);
		check(inst && inst->solver().finite() && cc.builtSimulating, "engine/preview_simulates",
		      inst ? fmtd("max stretch %.4f", inst->solver().maxStretchRatio()) : "gone");

		// --- live edit in place vs. rebuild -------------------------------------------
		const uint32_t beforeEdit = cc.instanceId;
		cc.def.bendCompliance = 5.0e-3f;
		cm.frame(kFrameMs, false);
		inst = cm.find(cc.instanceId);
		check(cc.instanceId == beforeEdit && inst &&
		      std::fabs(inst->solver().params().bendCompliance - 5.0e-3f) < 1e-9f,
		      "engine/stiffness_edit_in_place", fmtd("same instance %.0f", cc.instanceId == beforeEdit ? 1.0 : 0.0));

		cc.def.segmentsU = 6;
		cm.frame(kFrameMs, false);
		inst = cm.find(cc.instanceId);
		check(cc.instanceId != beforeEdit && inst && inst->solver().particleCount() == 7 * 25,
		      "engine/shape_edit_rebuilds", inst ? fmtd("%.0f particles (want 175)", (double)inst->solver().particleCount()) : "gone");

		// --- scene clear heals ----------------------------------------------------------
		const uint32_t beforeClear = cc.instanceId;
		cm.clear();
		cm.frame(kFrameMs, false);
		check(cc.instanceId != 0 && cc.instanceId != beforeClear && cm.find(cc.instanceId),
		      "engine/rebuilt_after_clear", fmtd("new instance %.0f", cc.instanceId));

		// --- removal ------------------------------------------------------------------------
		const uint32_t lastId = cc.instanceId;
		wm->killEntityByID(static_cast<int>(id));
		wm->updateEntityQueues();
		check(cm.find(lastId) == nullptr, "engine/removed_with_entity", "");

		ClothManager::setEditorPreview(previewWas);

		testPhysXCollision();
		testPhysXCoupling();
		testTearing();
		testSlash();
		testSleepEngine();
		testThreads();
		ClothManager::setLodEnabled(true);
		testLod();
		ClothManager::setLodEnabled(lodWas);
		spdlog::info("[cloth_test] ENGINE SUMMARY {} passed, {} failed", s_pass, s_fail);
		return s_fail;
	}
}
