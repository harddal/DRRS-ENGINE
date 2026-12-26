#include "RopeVisual.h"

#include <algorithm>
#include <cmath>

#include "Engine/Renderer/RenderManager.h"

#undef min
#undef max

using namespace irr;

namespace
{
	// Authored textures, one per ROPE_STYLE. Square and tileable: U wraps once
	// around the rope, V repeats along it every circumference (pi * width), so a
	// square texture is never stretched whatever the rope's thickness.
	//
	// 'strand' / 'gap' are the generated stand-in's two colours, used only when
	// the file is missing, and 'repeat' how many times the texture tiles per
	// circumference along V. The generated textures lay one full turn of strand
	// per tile, so 'repeat' IS the lay in turns per circumference: real wire and
	// cable twist about once every 8-12 diameters, hence 0.4, while hemp rope's
	// lay is much shorter. Rope stays at 1 — its texture is authored art and
	// every rope in every level is already tuned to it.
	struct Style
	{
		const char* file;
		const char* fallbackName;
		irr::video::SColor strand;
		irr::video::SColor gap;
		float repeat;
	};

	// phong_perpixel takes albedo only from tDiffuse and ignores vertex colour,
	// so a tint has to arrive as a texture.
	const Style kStyles[RS_COUNT] =
	{
		// Hemp brown with a faint diagonal twist so it is not a flat smear.
		{ "content/texture/rope/rope.png",  "rope_fallback",
		  video::SColor(255, 150, 118, 78), video::SColor(255, 120,  92,  58), 1.0f },

		// Power wire: dark weathered grey, a soft strand lay and nothing else.
		{ "content/texture/rope/wire.png",  "rope_fallback_wire",
		  video::SColor(255,  54,  52,  50), video::SColor(255,  38,  36,  35), 0.4f },

		// Steel cable: galvanised grey braid, coarser than the wire.
		{ "content/texture/rope/cable.png", "rope_fallback_cable",
		  video::SColor(255, 158, 160, 164), video::SColor(255, 104, 106, 110), 0.4f },
	};

	const Style& styleOf(int style)
	{
		return kStyles[(style >= 0 && style < RS_COUNT) ? style : RS_ROPE];
	}

	// The sag is a picture, so this only sets how fast a rope settles, not the
	// shape it settles to (a catenary does not depend on g).
	const core::vector3df kGravity(0.0f, -20.0f, 0.0f);
	constexpr float kDamping    = 0.96f;
	constexpr int   kIterations = 20;

	video::ITexture* ropeTexture(int style)
	{
		auto* rm = RenderManager::Get();
		if (!rm || !rm->driver())
			return nullptr;

		video::IVideoDriver* drv = rm->driver();
		const Style& s = styleOf(style);

		// Checked through the filesystem first: a getTexture() miss logs an
		// error every call, and this runs once per rope.
		if (rm->device() && rm->device()->getFileSystem()->existFile(s.file))
		{
			if (video::ITexture* tex = drv->getTexture(s.file))
				return tex;
		}

		if (video::ITexture* tex = drv->findTexture(s.fallbackName))
			return tex;

		const core::dimension2du size(16, 16);
		video::ITexture* tex = drv->addTexture(size, s.fallbackName, video::ECF_A8R8G8B8);
		if (!tex)
			return nullptr;

		if (auto* px = static_cast<u32*>(tex->lock()))
		{
			for (u32 y = 0; y < size.Height; ++y)
				for (u32 x = 0; x < size.Width; ++x)
					px[y * size.Width + x] = (((x + y) % 8) < 4 ? s.strand : s.gap).color;

			tex->unlock();
			tex->regenerateMipMapLevels();
		}

		return tex;
	}
}

RopeVisual::RopeVisual(float width, int style)
	: m_width(width)
	, m_style(style)
{
	auto* rm = RenderManager::Get();
	if (!rm || !rm->sceneManager())
		return;

	m_buffer = new scene::SMeshBuffer();

	const u32 ring = kSides + 1; // seam duplicated so U can run 0..1
	m_buffer->Vertices.set_used(kPoints * ring);
	for (u32 i = 0; i < m_buffer->Vertices.size(); ++i)
		m_buffer->Vertices[i] = video::S3DVertex(core::vector3df(0.0f), core::vector3df(0.0f, 1.0f, 0.0f),
		                                         video::SColor(255, 255, 255, 255), core::vector2df(0.0f, 0.0f));

	m_buffer->Indices.set_used((kPoints - 1) * kSides * 6);
	u32 n = 0;
	for (int i = 0; i < kPoints - 1; ++i)
	{
		for (int k = 0; k < kSides; ++k)
		{
			const u16 a = static_cast<u16>(i * ring + k);
			const u16 b = static_cast<u16>(i * ring + k + 1);
			const u16 c = static_cast<u16>((i + 1) * ring + k);
			const u16 d = static_cast<u16>((i + 1) * ring + k + 1);

			// Front face = (v1-v0) x (v2-v0) pointing OUT of the tube, the
			// same convention as Irrlicht's createCubeMesh.
			m_buffer->Indices[n++] = a;
			m_buffer->Indices[n++] = b;
			m_buffer->Indices[n++] = c;
			m_buffer->Indices[n++] = b;
			m_buffer->Indices[n++] = d;
			m_buffer->Indices[n++] = c;
		}
	}

	scene::SMesh* mesh = new scene::SMesh();
	mesh->addMeshBuffer(m_buffer);
	m_buffer->drop(); // the mesh holds it now
	mesh->recalculateBoundingBox();

	m_node = rm->sceneManager()->addMeshSceneNode(mesh);
	mesh->drop();

	if (!m_node)
	{
		m_buffer = nullptr;
		return;
	}

	video::SMaterial& mat = m_node->getMaterial(0);

	const auto perpixel = ShaderMaterialManager::get("phong_perpixel");
	if (perpixel != video::EMT_SOLID)
		mat.MaterialType = perpixel;

	mat.setTexture(0, ropeTexture(m_style));
	mat.Lighting = true;
	mat.BackfaceCulling = true;

	// phong_perpixel reads metallic from SpecularColor's ALPHA, which Irrlicht
	// defaults to 255 — a raw node left alone renders black. Rope is a matte
	// dielectric.
	mat.Shininess = 0.0f;
	mat.SpecularColor.setAlpha(0);
	mat.DiffuseColor.setAlpha(255);

	m_node->setVisible(false);
}

RopeVisual::~RopeVisual()
{
	if (m_node)
	{
		m_node->remove();
		m_node = nullptr;
	}
}

void RopeVisual::setVisible(bool visible)
{
	if (m_node)
		m_node->setVisible(visible);
}

void RopeVisual::update(const core::vector3df& a, const core::vector3df& b,
                        float length, bool straight, float dt)
{
	if (!m_node || !m_buffer)
		return;

	const float span = a.getDistanceFrom(b);

	// Nothing about the rope changed and it has stopped swinging: the vertices
	// already on the GPU are the answer. A level's decorative wiring reaches
	// this within a second of appearing and then costs only its draw.
	const bool sameInput = m_initialised
		&& a.equals(m_endA) && b.equals(m_endB)
		&& straight == m_lastStraight
		&& core::equals(length, m_lastLength);

	if (sameInput && m_settled)
	{
		m_node->setVisible(true);
		return;
	}

	if (!sameInput)
		m_settled = false;

	m_endA         = a;
	m_endB         = b;
	m_lastLength   = length;
	m_lastStraight = straight;

	// A rope at (or past) its length cannot sag, and a rod never does. Laying
	// the points out also resets the simulation, so a rope that goes slack
	// again starts from straight rather than from wherever it last was.
	if (straight || !m_initialised || span >= length * 0.999f)
	{
		for (int i = 0; i < kPoints; ++i)
		{
			const float t = static_cast<float>(i) / static_cast<float>(kPoints - 1);
			m_pos[i]  = a + (b - a) * t;
			m_prev[i] = m_pos[i];
		}
		m_initialised = true;

		// Laid out exactly, not solved towards: it is already at rest.
		m_settled = true;
	}
	else
	{
		// Settled when no point moved by a hundredth of the rope's own width in
		// a frame. Deliberately not tighter: the verlet converges ON a catenary
		// rather than reaching it exactly, and a residual of 0.2 mm a frame on a
		// 2 cm wire is both invisible and reliably reached.
		const float moved = simulate(a, b, length, core::clamp(dt, 0.0f, 1.0f / 30.0f));
		m_settled = moved < std::max(1e-4f, m_width * 0.01f);
	}

	rebuildMesh();
	m_node->setVisible(true);
}

void RopeVisual::updateLoose(const core::vector3df& a, float length, const core::vector3df* held, float dt)
{
	if (!m_node || !m_buffer)
		return;

	const bool sameInput = m_initialised && !held && !m_wasHeld
		&& a.equals(m_endA) && core::equals(length, m_lastLength);

	if (sameInput && m_settled)
	{
		m_node->setVisible(true);
		return;
	}

	m_endA       = a;
	m_lastLength = length;
	m_wasHeld    = held != nullptr;

	// Starts bunched at the top, a hair apart so every segment has a direction.
	if (!m_initialised)
	{
		for (int i = 0; i < kPoints; ++i)
			m_pos[i] = m_prev[i] = a - core::vector3df(0.0f, 0.01f * i, 0.0f);
		m_initialised = true;
	}

	dt = core::clamp(dt, 0.0f, 1.0f / 30.0f);

	// The last point that is not free: the anchor, or the one in the hands.
	int   pinned  = 0;
	float hanging = length;
	m_pos[0] = m_prev[0] = a;

	if (held)
	{
		const float above = a.getDistanceFrom(*held);
		hanging = std::max(length - above, 0.0f);
		pinned  = core::clamp(core::round32(above / std::max(length, 0.01f) * (kPoints - 1)),
			1, hanging > 0.05f ? kPoints - 2 : kPoints - 1);

		for (int i = 1; i <= pinned; ++i)
			m_pos[i] = m_prev[i] = a + (*held - a) * (static_cast<float>(i) / pinned);
	}

	const float segment = pinned < kPoints - 1 ? hanging / (kPoints - 1 - pinned) : 0.0f;

	for (int i = pinned + 1; i < kPoints; ++i)
	{
		const core::vector3df velocity = (m_pos[i] - m_prev[i]) * kDamping;
		m_prev[i] = m_pos[i];
		m_pos[i] += velocity + kGravity * (dt * dt);
	}

	for (int it = 0; it < kIterations; ++it)
	{
		for (int i = pinned; i < kPoints - 1; ++i)
		{
			// Pulls, never pushes. Pushing neighbours apart in a rope that is
			// hanging dead straight sends some of them the wrong way, and it comes
			// to rest folded up on itself.
			const core::vector3df d = m_pos[i + 1] - m_pos[i];
			const float len = d.getLength();
			if (len <= segment || len < 1e-6f)
				continue;

			const core::vector3df fix = d * ((len - segment) / len);
			if (i == pinned)
				m_pos[i + 1] -= fix;
			else
			{
				m_pos[i]     += fix * 0.5f;
				m_pos[i + 1] -= fix * 0.5f;
			}
		}
	}

	// With nothing holding the far end the passes above leave the rope a little
	// long. One pass down from the top takes that back.
	for (int i = pinned; i < kPoints - 1; ++i)
	{
		core::vector3df d = m_pos[i + 1] - m_pos[i];
		if (d.getLengthSQ() > segment * segment && d.getLengthSQ() > 1e-12f)
			m_pos[i + 1] = m_pos[i] + d.normalize() * segment;
	}

	float moved = 0.0f;
	for (int i = pinned + 1; i < kPoints; ++i)
		moved = std::max(moved, m_pos[i].getDistanceFrom(m_prev[i]));
	m_settled = sameInput && moved < std::max(1e-4f, m_width * 0.01f);

	rebuildMesh();
	m_node->setVisible(true);
}

float RopeVisual::simulate(const core::vector3df& a, const core::vector3df& b, float length, float dt)
{
	const float segment = length / static_cast<float>(kPoints - 1);

	for (int i = 1; i < kPoints - 1; ++i)
	{
		const core::vector3df velocity = (m_pos[i] - m_prev[i]) * kDamping;
		m_prev[i] = m_pos[i];
		m_pos[i] += velocity + kGravity * (dt * dt);
	}

	m_pos[0]           = a;
	m_pos[kPoints - 1] = b;

	for (int it = 0; it < kIterations; ++it)
	{
		for (int i = 0; i < kPoints - 1; ++i)
		{
			core::vector3df d = m_pos[i + 1] - m_pos[i];
			const float len = d.getLength();
			if (len < 1e-6f)
				continue;

			const core::vector3df fix = d * ((len - segment) / len);

			// Pinned ends take none of the correction.
			const bool pinA = (i == 0);
			const bool pinB = (i + 1 == kPoints - 1);

			if (pinA && !pinB)      m_pos[i + 1] -= fix;
			else if (pinB && !pinA) m_pos[i]     += fix;
			else if (!pinA && !pinB)
			{
				m_pos[i]     += fix * 0.5f;
				m_pos[i + 1] -= fix * 0.5f;
			}
		}
	}

	// How far the curve travelled this frame. Measured against m_prev, which
	// the integration above left holding each point's previous position.
	float moved = 0.0f;
	for (int i = 1; i < kPoints - 1; ++i)
		moved = std::max(moved, m_pos[i].getDistanceFrom(m_prev[i]));

	return moved;
}

void RopeVisual::rebuildMesh()
{
	const float radius = m_width * 0.5f;
	const float vPeriod = std::max(1e-4f, core::PI * m_width / styleOf(m_style).repeat);
	const u32   ring = kSides + 1;

	// A ring frame carried along the curve (projected from the previous one),
	// so the tube does not twist where the tangent swings past a fixed axis.
	core::vector3df normal;
	float arc = 0.0f;

	for (int i = 0; i < kPoints; ++i)
	{
		core::vector3df tangent;
		if (i == 0)                tangent = m_pos[1] - m_pos[0];
		else if (i == kPoints - 1) tangent = m_pos[i] - m_pos[i - 1];
		else                       tangent = m_pos[i + 1] - m_pos[i - 1];

		if (tangent.getLengthSQ() < 1e-12f)
			tangent = core::vector3df(0.0f, 1.0f, 0.0f);
		tangent.normalize();

		if (i == 0)
		{
			normal = tangent.crossProduct(core::vector3df(0.0f, 1.0f, 0.0f));
			if (normal.getLengthSQ() < 1e-6f)
				normal = tangent.crossProduct(core::vector3df(1.0f, 0.0f, 0.0f));
		}
		else
		{
			arc += m_pos[i].getDistanceFrom(m_pos[i - 1]);
			normal -= tangent * tangent.dotProduct(normal);
			if (normal.getLengthSQ() < 1e-6f)
				normal = tangent.crossProduct(core::vector3df(1.0f, 0.0f, 0.0f));
		}
		normal.normalize();

		const core::vector3df binormal = tangent.crossProduct(normal).normalize();

		for (u32 k = 0; k < ring; ++k)
		{
			const float theta = core::PI * 2.0f * static_cast<float>(k) / static_cast<float>(kSides);
			const core::vector3df out = normal * cosf(theta) + binormal * sinf(theta);

			video::S3DVertex& v = m_buffer->Vertices[i * ring + k];
			v.Pos    = m_pos[i] + out * radius;
			v.Normal = out;
			v.TCoords.set(static_cast<float>(k) / static_cast<float>(kSides), arc / vPeriod);
		}
	}

	m_buffer->recalculateBoundingBox();
	m_buffer->setDirty(scene::EBT_VERTEX);

	if (scene::IMesh* mesh = m_node->getMesh())
		static_cast<scene::SMesh*>(mesh)->recalculateBoundingBox();
}
