#pragma once

#include <irrlicht.h>

// A lit rope or rod between two moving points: a tube mesh around a verlet
// centreline pinned at both ends. Source's move_rope idea — the rope is a
// picture, not a body. The physics is the distance joint; this only has to
// agree with it, which it does by construction: a slack rope sags under its own
// length, and a rope pulled to its length cannot sag at all and draws straight.
//
// It does not collide with anything. Neither does GMod's.
//
// Texture: content/texture/rope/rope.png when present (see RopeVisual.cpp),
// otherwise a generated plain stand-in, so ropes need no art to work.
class RopeVisual
{
public:
	explicit RopeVisual(float width);
	~RopeVisual();

	RopeVisual(const RopeVisual&) = delete;
	RopeVisual& operator=(const RopeVisual&) = delete;

	// 'length' is the rope's full length; a span shorter than it sags.
	// 'straight' draws a rod regardless (elastic, hydraulic, slider rails).
	// dtSeconds is the rendered frame's, not the physics step's.
	void update(const irr::core::vector3df& a, const irr::core::vector3df& b,
	            float length, bool straight, float dtSeconds);

	void setVisible(bool visible);

private:
	static const int kPoints = 16;
	static const int kSides  = 6;

	void simulate(const irr::core::vector3df& a, const irr::core::vector3df& b,
	              float length, float dtSeconds);
	void rebuildMesh();

	irr::scene::IMeshSceneNode* m_node = nullptr;
	irr::scene::SMeshBuffer*    m_buffer = nullptr; // owned by the node's mesh

	irr::core::vector3df m_pos[kPoints];
	irr::core::vector3df m_prev[kPoints];
	bool  m_initialised = false;
	float m_width;
};
