#pragma once

#include <irrlicht.h>

#include "ConstraintTypes.h" // ROPE_STYLE

// A lit rope or rod between two moving points: a tube mesh around a verlet
// centreline pinned at both ends. Source's move_rope idea — the rope is a
// picture, not a body. The physics is the distance joint; this only has to
// agree with it, which it does by construction: a slack rope sags under its own
// length, and a rope pulled to its length cannot sag at all and draws straight.
//
// It does not collide with anything. Neither does GMod's.
//
// Texture: one per ROPE_STYLE, from content/texture/rope/ when present (see
// RopeVisual.cpp), otherwise a generated stand-in in the style's own colours,
// so ropes and wires need no art to work.
class RopeVisual
{
public:
	explicit RopeVisual(float width, int style = RS_ROPE);
	~RopeVisual();

	RopeVisual(const RopeVisual&) = delete;
	RopeVisual& operator=(const RopeVisual&) = delete;

	// 'length' is the rope's full length; a span shorter than it sags.
	// 'straight' draws a rod regardless (elastic, hydraulic, slider rails).
	// dtSeconds is the rendered frame's, not the physics step's.
	void update(const irr::core::vector3df& a, const irr::core::vector3df& b,
	            float length, bool straight, float dtSeconds);

	// A rope hanging from 'a' with its other end loose. 'held', when given, is a
	// point along it someone has hold of: the rope runs straight down to there and
	// the rest hangs from it. 'length' may grow from frame to frame (unrolling).
	void updateLoose(const irr::core::vector3df& a, float length,
	                 const irr::core::vector3df* held, float dtSeconds);

	void setVisible(bool visible);

private:
	static const int kPoints = 16;
	static const int kSides  = 6;

	// Returns the largest distance any point moved, so update() can tell when
	// the curve has stopped settling.
	float simulate(const irr::core::vector3df& a, const irr::core::vector3df& b,
	               float length, float dtSeconds);
	void rebuildMesh();

	irr::scene::IMeshSceneNode* m_node = nullptr;
	irr::scene::SMeshBuffer*    m_buffer = nullptr; // owned by the node's mesh

	irr::core::vector3df m_pos[kPoints];
	irr::core::vector3df m_prev[kPoints];
	bool  m_initialised = false;
	float m_width;
	int   m_style;

	// What the last update() was given, and whether the verlet has come to
	// rest since. A rope whose ends and length have not moved and whose curve
	// has settled is skipped entirely: no simulate, no vertex upload. That is
	// the normal state of a decorative wire, of which a level may hold dozens.
	irr::core::vector3df m_endA, m_endB;
	float m_lastLength = -1.0f;
	bool  m_lastStraight = false;
	bool  m_settled = false;
	bool  m_wasHeld = false; // updateLoose only
};
