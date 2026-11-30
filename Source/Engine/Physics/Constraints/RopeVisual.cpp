#include "RopeVisual.h"

#include <algorithm>
#include <cmath>

#include "Engine/Renderer/RenderManager.h"

#undef min
#undef max

using namespace irr;

namespace
{
	// Authored rope texture. Square and tileable: U wraps once around the
	// rope, V repeats along it every circumference (pi * width), so a square
	// texture is never stretched whatever the rope's thickness.
	const char* const kRopeTexture = "content/texture/rope/rope.png";
	const char* const kFallbackTex = "rope_fallback";

	// The sag is a picture, so this only sets how fast a rope settles, not the
	// shape it settles to (a catenary does not depend on g).
	const core::vector3df kGravity(0.0f, -20.0f, 0.0f);
	constexpr float kDamping    = 0.96f;
	constexpr int   kIterations = 20;

	video::ITexture* ropeTexture()
	{
		auto* rm = RenderManager::Get();
		if (!rm || !rm->driver())
			return nullptr;

		video::IVideoDriver* drv = rm->driver();

		// Checked through the filesystem first: a getTexture() miss logs an
		// error every call, and this runs once per rope.
		if (rm->device() && rm->device()->getFileSystem()->existFile(kRopeTexture))
		{
			if (video::ITexture* tex = drv->getTexture(kRopeTexture))
				return tex;
		}

		if (video::ITexture* tex = drv->findTexture(kFallbackTex))
			return tex;

		// phong_perpixel takes albedo only from tDiffuse and ignores vertex
		// colour, so a tint has to arrive as a texture. Hemp brown with a faint
		// diagonal twist so it is not a flat smear.
		const core::dimension2du size(16, 16);
		video::ITexture* tex = drv->addTexture(size, kFallbackTex, video::ECF_A8R8G8B8);
		if (!tex)
			return nullptr;

		if (auto* px = static_cast<u32*>(tex->lock()))
		{
			for (u32 y = 0; y < size.Height; ++y)
			{
				for (u32 x = 0; x < size.Width; ++x)
				{
					const bool strand = ((x + y) % 8) < 4;
					const u32 r = strand ? 150 : 120;
					const u32 g = strand ? 118 : 92;
					const u32 b = strand ? 78  : 58;
					px[y * size.Width + x] = video::SColor(255, r, g, b).color;
				}
			}
			tex->unlock();
			tex->regenerateMipMapLevels();
		}

		return tex;
	}
}

RopeVisual::RopeVisual(float width)
	: m_width(width)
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

	mat.setTexture(0, ropeTexture());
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
	}
	else
	{
		simulate(a, b, length, core::clamp(dt, 0.0f, 1.0f / 30.0f));
	}

	rebuildMesh();
	m_node->setVisible(true);
}

void RopeVisual::simulate(const core::vector3df& a, const core::vector3df& b, float length, float dt)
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
}

void RopeVisual::rebuildMesh()
{
	const float radius = m_width * 0.5f;
	const float vPeriod = std::max(1e-4f, core::PI * m_width);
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
