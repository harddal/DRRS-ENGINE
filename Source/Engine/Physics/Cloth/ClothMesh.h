#pragma once

#include <irrlicht.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "ClothDef.h"

class ClothInstance;
struct ClothComposite;

// ---------------------------------------------------------------------------
// The rendered sheet of one ClothInstance (cloth_solver_plan.md section 7).
//
// TWO-SIDED BY DUPLICATION: the buffer holds every particle twice, front
// vertices [0, N) and back vertices [N, 2N), the back triangles wound the
// other way with negated normals. Back-face culling stays ON, so exactly one
// copy draws from any angle and each is lit from its own side. That keeps
// cloth on the ordinary phong_perpixel path: no shader variant, and the depth
// prepass, shadow pass and clustered lighting all see plain triangles.
// (phong_perpixel has no gl_FrontFacing flip; a culling-off single copy would
// light the back face with the front's normal and draw it dark.)
//
// LOCAL VERTICES: the node sits at the instance's origin() and the vertices
// are the solver's local positions -- the same precision argument as the
// solver itself, and a tight bounding box for frustum culling.
//
// The node is grab()bed: a scene-manager clear can detach it without freeing
// it, and valid() then reports false so ClothManager rebuilds the mesh.
//
// HOLES: once the instance's damage mask has anything painted in it, the
// sheet draws with a COMPOSITE texture instead of its look texture: the look
// (tiling baked in, so the UVs become the plain sheet UVs) with alpha from
// the mask and the scorched rim darkened, on phong_perpixel_masked. Alpha
// test, so the depth prepass and the shadow pass cut the same holes (both
// sample texture layer 0 at the material's cut-out reference). One composite
// per mask, shared with the pieces torn off the same sheet.
// ---------------------------------------------------------------------------
class ClothMesh
{
public:
	ClothMesh() = default;
	~ClothMesh();

	ClothMesh(const ClothMesh&) = delete;
	ClothMesh& operator=(const ClothMesh&) = delete;

	// (Re)creates the buffers from the instance's topology and UVs, and
	// applies the look. False if there is no scene manager (headless).
	bool build(const ClothInstance& inst, const ClothDef& look);

	// Per rendered frame: positions, normals, bounds.
	void update(const ClothInstance& inst);

	// The instance tore (its topologyVersion() moved on): re-fills the
	// vertex and index arrays in place, same node. False if there is nothing
	// left to draw (the owner drops the mesh).
	bool refreshTopology(const ClothInstance& inst);
	uint32_t topologyVersion() const { return m_version; }

	// Texture / colour / tiling, in place (the instance supplies the base UVs).
	void setLook(const ClothInstance& inst, const ClothDef& look);

	void setVisible(bool visible);

	// The node exists and is still in a scene graph.
	bool valid() const;

	// Drawing through a damage mask (see HOLES above).
	bool showsHoles() const { return m_composite != nullptr; }

	// Call once per rendered frame, before the meshes update: at most one
	// hole texture is BUILT per frame (~2-3 ms each). One round through five
	// stacked cloths otherwise built five in one frame (9.4 ms measured); the
	// rest wait a frame or two -- their geometry is already carved, only the
	// drawn hole is late.
	static void beginFrame() { s_buildsLeft = 1; }

	irr::scene::IMeshSceneNode* node() const { return m_node; }

private:
	void destroy();
	void applyUVs(const ClothInstance& inst);
	void fillTopology(const ClothInstance& inst);
	// Switches to / from the composite (see HOLES).
	void syncHoles(const ClothInstance& inst);
	void applyPlainLook(const ClothInstance& inst);

	irr::scene::IMeshSceneNode* m_node   = nullptr;   // grabbed
	irr::scene::SMeshBuffer*    m_buffer = nullptr;   // owned by the node's mesh

	irr::u32 m_particles = 0;
	uint32_t m_version   = 0;
	uint32_t m_motion    = 0xFFFFFFFFu;   // instance motionVersion last uploaded
	float    m_tileU = 1.0f;
	float    m_tileV = 1.0f;

	std::vector<irr::core::vector3df> m_normals;   // scratch, reused every frame

	static int                      s_buildsLeft;
	ClothDef                        m_look;        // what the composite is built from
	std::shared_ptr<ClothComposite> m_composite;   // null until the first hole
};
