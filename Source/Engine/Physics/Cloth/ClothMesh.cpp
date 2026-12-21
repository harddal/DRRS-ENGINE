#include "ClothMesh.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

#include <spdlog/spdlog.h>

#include "ClothDamageMask.h"
#include "ClothInstance.h"
#include "Engine/Renderer/RenderManager.h"

using namespace irr;

namespace
{
	u32 to255(float f)
	{
		if (!(f > 0.0f)) return 0;
		if (f >= 1.0f)   return 255;
		return static_cast<u32>(f * 255.0f + 0.5f);
	}

	// A plain-weave fabric texture tinted by the def's colour, generated once
	// per colour and cached by name in the driver. phong_perpixel takes albedo
	// only from tDiffuse (vertex colour is ignored), so a coloured cloth with
	// no authored texture still needs one.
	const u32 kFabricSize = 64;

	// The weave, as ARGB pixels (kFabricSize square).
	void fabricPixels(u32 R, u32 G, u32 B, u32* px)
	{
		for (u32 y = 0; y < kFabricSize; ++y)
		{
			for (u32 x = 0; x < kFabricSize; ++x)
			{
				// 4-pixel threads; warp over weft on a checker of thread
				// crossings, each thread shaded across its width so it
				// reads as round.
				const u32 tx = x / 4, ty = y / 4;
				const bool warpOver = ((tx + ty) & 1) == 0;
				const u32 across = warpOver ? (x % 4) : (y % 4);
				float shade = (across == 0 || across == 3) ? 0.80f : 1.0f;
				if (!warpOver) shade *= 0.92f;
				// A little per-thread variation so it is not a perfect grid.
				const u32 h = (tx * 73856093u) ^ (ty * 19349663u);
				shade *= 0.94f + 0.06f * static_cast<float>(h % 97u) / 96.0f;

				px[y * kFabricSize + x] = video::SColor(255,
					static_cast<u32>(R * shade), static_cast<u32>(G * shade),
					static_cast<u32>(B * shade)).color;
			}
		}
	}

	video::ITexture* fabricTexture(float r, float g, float b)
	{
		auto* rm = RenderManager::Get();
		if (!rm || !rm->driver())
			return nullptr;
		video::IVideoDriver* drv = rm->driver();

		const u32 R = to255(r), G = to255(g), B = to255(b);
		char name[48];
		snprintf(name, sizeof(name), "cloth_fabric_%02X%02X%02X", R, G, B);
		if (video::ITexture* tex = drv->findTexture(name))
			return tex;

		const core::dimension2du size(kFabricSize, kFabricSize);
		video::ITexture* tex = drv->addTexture(size, name, video::ECF_A8R8G8B8);
		if (!tex)
			return nullptr;

		if (auto* px = static_cast<u32*>(tex->lock()))
		{
			fabricPixels(R, G, B, px);
			tex->unlock();
			tex->regenerateMipMapLevels();
		}
		return tex;
	}

	// The generated weave repeats this often per world unit, whatever the
	// sheet's size, so threads stay ~2 cm wide. An authored texture is mapped
	// per SHEET instead (a banner's emblem should fit the banner).
	const float kFabricRepeatsPerUnit = 3.0f;

	void effectiveTiling(const ClothDef& look, float& u, float& v)
	{
		u = look.uvTilingU;
		v = look.uvTilingV;
		if (look.texture.empty())
		{
			u *= look.width  * kFabricRepeatsPerUnit;
			v *= look.height * kFabricRepeatsPerUnit;
		}
	}

	video::ITexture* lookTexture(const ClothDef& look)
	{
		auto* rm = RenderManager::Get();
		if (!look.texture.empty() && rm && rm->driver())
		{
			// Checked through the filesystem first: a getTexture() miss logs
			// an error on every call.
			if (rm->device() && rm->device()->getFileSystem()->existFile(look.texture.c_str()))
			{
				if (video::ITexture* tex = rm->driver()->getTexture(look.texture.c_str()))
					return tex;
			}
			spdlog::warn("ClothMesh: texture '{}' not found; using the generated fabric", look.texture);
		}
		return fabricTexture(look.colorR, look.colorG, look.colorB);
	}

	// The look's pixels as a CPU image (ARGB): the authored texture decoded
	// from its file, else the generated weave. CACHED per look for the
	// session (the cache holds one reference; callers grab their own): a
	// 2k PNG decode is tens of ms, and it must never land on the frame a
	// cloth takes its first hole -- ClothMesh::build pre-loads it for any
	// tearable cloth. Null on failure.
	video::IImage* lookImage(const ClothDef& look)
	{
		auto* rm = RenderManager::Get();
		if (!rm || !rm->driver())
			return nullptr;

		char key[64];
		const bool file = !look.texture.empty() && rm->device() &&
		                  rm->device()->getFileSystem()->existFile(look.texture.c_str());
		if (!file)
			snprintf(key, sizeof(key), "#fabric_%02X%02X%02X", to255(look.colorR), to255(look.colorG), to255(look.colorB));
		const std::string name = file ? look.texture : std::string(key);

		static std::map<std::string, video::IImage*> s_cache;   // never freed: a handful of looks
		auto it = s_cache.find(name);
		if (it != s_cache.end())
			return it->second;

		video::IVideoDriver* drv = rm->driver();
		video::IImage* out = nullptr;
		if (file)
		{
			if (video::IImage* img = drv->createImageFromFile(look.texture.c_str()))
			{
				out = drv->createImage(video::ECF_A8R8G8B8, img->getDimension());
				if (out)
					img->copyTo(out);
				img->drop();
			}
		}
		if (!out)
		{
			out = drv->createImage(video::ECF_A8R8G8B8, core::dimension2du(kFabricSize, kFabricSize));
			if (out)
			{
				fabricPixels(to255(look.colorR), to255(look.colorG), to255(look.colorB), static_cast<u32*>(out->lock()));
				out->unlock();
			}
		}
		if (out)
			s_cache[name] = out;
		return out;
	}
}

// One damaged sheet's texture: the look, tiled out over the sheet, with the
// damage mask as alpha and its scorch darkening the rim. Shared by every mesh
// drawing that mask (the sheet and its pieces).
struct ClothComposite
{
	std::shared_ptr<ClothDamageMask> mask;
	video::ITexture* tex = nullptr;       // grabbed
	video::IImage*   src = nullptr;       // the look, ARGB
	float            tileU = 1.0f, tileV = 1.0f;
	u32              w = 0, h = 0;
	std::vector<u32> pixels;              // what was last uploaded

	~ClothComposite()
	{
		if (src)
			src->drop();
		if (tex)
		{
			auto* rm = RenderManager::Get();
			if (rm && rm->driver())
				rm->driver()->removeTexture(tex);   // the driver's reference
			tex->drop();                             // ours
		}
	}

	// Which source texel each composite column / row shows (the tiling,
	// nearest), built once.
	std::vector<u32> colSrc, rowSrc;

	void buildLookup()
	{
		const core::dimension2du sd = src->getDimension();
		colSrc.resize(w);
		rowSrc.resize(h);
		for (u32 x = 0; x < w; ++x)
		{
			float fu = (x + 0.5f) / w * tileU;
			fu -= std::floor(fu);
			colSrc[x] = static_cast<u32>(fu * sd.Width) % sd.Width;
		}
		for (u32 y = 0; y < h; ++y)
		{
			float fv = (y + 0.5f) / h * tileV;
			fv -= std::floor(fv);
			rowSrc[y] = static_cast<u32>(fv * sd.Height) % sd.Height;
		}
	}

	// The whole sheet as undamaged cloth: the look, tiled, opaque. No mask
	// sampling -- this is the FIRST-HOLE cost, and a mask lookup per pixel
	// made it 9 ms for a 2 m sheet (several cloths taking their first hole
	// from one shot added up to a 44 ms frame). paint() then does only the
	// part the mask has changed.
	void fill()
	{
		const core::dimension2du sd = src->getDimension();
		const u32* sp = static_cast<const u32*>(src->lock());
		for (u32 y = 0; y < h; ++y)
		{
			const u32* srow = sp + static_cast<size_t>(rowSrc[y]) * sd.Width;
			u32* drow = pixels.data() + static_cast<size_t>(y) * w;
			for (u32 x = 0; x < w; ++x)
				drow[x] = srow[colSrc[x]] | 0xFF000000u;
		}
		src->unlock();
	}

	// Composite pixels [x0, x1) x [y0, y1) with the mask applied.
	void paint(u32 x0, u32 y0, u32 x1, u32 y1)
	{
		const core::dimension2du sd = src->getDimension();
		const u32* sp = static_cast<const u32*>(src->lock());
		for (u32 y = y0; y < y1; ++y)
		{
			const float v = (y + 0.5f) / h;
			const u32* srow = sp + static_cast<size_t>(rowSrc[y]) * sd.Width;
			for (u32 x = x0; x < x1; ++x)
			{
				const float u = (x + 0.5f) / w;
				const video::SColor c(srow[colSrc[x]]);
				float cover, burn;
				mask->sample(u, v, cover, burn);
				burn *= 0.9f;
				// Burnt towards a dark brown char, not pure black.
				const u32 r = static_cast<u32>(c.getRed()   * (1.0f - burn) + 22.0f * burn);
				const u32 g = static_cast<u32>(c.getGreen() * (1.0f - burn) + 15.0f * burn);
				const u32 b = static_cast<u32>(c.getBlue()  * (1.0f - burn) + 10.0f * burn);
				// Alpha from the mask ONLY: the undamaged sheet ignores the
				// texture's own alpha, and a hole must not open where an
				// authored texture happens to be transparent.
				pixels[static_cast<size_t>(y) * w + x] = video::SColor(to255(cover), r, g, b).color;
			}
		}
		src->unlock();
	}

	void upload()
	{
		// Write-only: every byte is replaced, so never read the old texels
		// back from the GPU (the default lock mode would, when Irrlicht keeps
		// no CPU copy).
		if (void* dst = tex->lock(video::ETLM_WRITE_ONLY))
		{
			memcpy(dst, pixels.data(), pixels.size() * sizeof(u32));
			tex->unlock();
			tex->regenerateMipMapLevels();
		}
	}

	// Mask texels [x0, x1) x [y0, y1) -> composite pixels, padded for the
	// bilinear footprint, painted.
	void paintMaskRect(int x0, int y0, int x1, int y1)
	{
		const float sx = static_cast<float>(w) / mask->width(), sy = static_cast<float>(h) / mask->height();
		auto clampu = [](float v, u32 hi) { return v < 0.0f ? 0u : (v > hi ? hi : static_cast<u32>(v)); };
		paint(clampu(std::floor((x0 - 1) * sx), w), clampu(std::floor((y0 - 1) * sy), h),
		      clampu(std::ceil((x1 + 1) * sx), w), clampu(std::ceil((y1 + 1) * sy), h));
	}

	// Picks up whatever was painted since the last sync.
	void sync()
	{
		int x0, y0, x1, y1;
		if (!mask->takeDirty(x0, y0, x1, y1))
			return;
		paintMaskRect(x0, y0, x1, y1);
		upload();
	}

	// weak: a composite lives as long as some mesh draws with it.
	static std::map<const ClothDamageMask*, std::weak_ptr<ClothComposite>>& live()
	{
		static std::map<const ClothDamageMask*, std::weak_ptr<ClothComposite>> s_live;
		return s_live;
	}

	static bool exists(const ClothDamageMask* mask)
	{
		auto it = live().find(mask);
		return it != live().end() && !it->second.expired();
	}

	static std::shared_ptr<ClothComposite> acquire(const std::shared_ptr<ClothDamageMask>& mask, const ClothDef& look)
	{
		auto& s_live = live();
		for (auto it = s_live.begin(); it != s_live.end(); )
			it = it->second.expired() ? s_live.erase(it) : std::next(it);
		auto found = s_live.find(mask.get());
		if (found != s_live.end())
			return found->second.lock();

		auto* rm = RenderManager::Get();
		if (!mask || !rm || !rm->driver())
			return nullptr;
		auto c = std::make_shared<ClothComposite>();
		c->mask = mask;
		c->src  = lookImage(look);
		if (!c->src)
			return nullptr;
		c->src->grab();   // the cache keeps its own
		effectiveTiling(look, c->tileU, c->tileV);

		// At least the source's own resolution per tile and the mask's, at
		// most 1024: the look stays as sharp as it was on any sane sheet, and
		// a full upload stays ~1 ms (2048^2 is 16 MB a hit).
		const core::dimension2du sd = c->src->getDimension();
		auto side = [](float want, int maskSide)
		{
			float v = want > maskSide ? want : static_cast<float>(maskSide);
			return static_cast<u32>(v < 64.0f ? 64.0f : (v > 1024.0f ? 1024.0f : v));
		};
		c->w = side(sd.Width * c->tileU, mask->width());
		c->h = side(sd.Height * c->tileV, mask->height());

		static u32 s_serial = 0;
		char name[48];
		snprintf(name, sizeof(name), "cloth_composite_%u", ++s_serial);
		// upload() memcpy's c->w * c->h pixels into whatever lock() returns, so
		// the texture-quality cap must not shrink this one: a 1024 composite
		// under a 512 cap would be written past its end.
		{
			RenderManager::ScopedUncappedTextures uncapped;
			c->tex = rm->driver()->addTexture(core::dimension2du(c->w, c->h), name, video::ECF_A8R8G8B8);
		}
		if (!c->tex)
			return nullptr;
		c->tex->grab();

		c->pixels.assign(static_cast<size_t>(c->w) * c->h, 0);
		c->buildLookup();
		c->fill();
		// Only where the mask has been painted. A sheet whose mask was
		// painted before any mesh drew it (a piece's shared mask, a rebuilt
		// mesh) has no dirty rect left: paint all of it then.
		int x0, y0, x1, y1;
		if (mask->takeDirty(x0, y0, x1, y1))
			c->paintMaskRect(x0, y0, x1, y1);
		else
			c->paint(0, 0, c->w, c->h);
		c->upload();
		s_live[mask.get()] = c;
		return c;
	}
};

int ClothMesh::s_buildsLeft = 1;

ClothMesh::~ClothMesh()
{
	destroy();
}

void ClothMesh::destroy()
{
	if (m_node)
	{
		m_node->remove();   // no-op if a scene clear already detached it
		m_node->drop();
		m_node = nullptr;
	}
	m_buffer    = nullptr;
	m_particles = 0;
	m_composite.reset();
}

bool ClothMesh::valid() const
{
	return m_node && m_buffer && m_node->getParent() != nullptr;
}

bool ClothMesh::build(const ClothInstance& inst, const ClothDef& look)
{
	destroy();

	auto* rm = RenderManager::Get();
	if (!rm || !rm->sceneManager())
		return false;

	const u32 n = static_cast<u32>(inst.solver().particleCount());
	if (n == 0 || inst.triangles().empty())
		return false;   // nothing to draw (shredded); not an error
	if (2u * n > 65535u)
	{
		spdlog::warn("ClothMesh: {} particles cannot be drawn with 16-bit indices", n);
		return false;
	}

	m_buffer = new scene::SMeshBuffer();
	fillTopology(inst);

	scene::SMesh* mesh = new scene::SMesh();
	mesh->addMeshBuffer(m_buffer);
	m_buffer->drop();   // the mesh holds it now

	m_node = rm->sceneManager()->addMeshSceneNode(mesh);
	mesh->drop();
	if (!m_node)
	{
		m_buffer    = nullptr;
		m_particles = 0;
		return false;
	}
	m_node->grab();

	video::SMaterial& mat = m_node->getMaterial(0);
	const auto perpixel = ShaderMaterialManager::get("phong_perpixel");
	if (perpixel != video::EMT_SOLID)
		mat.MaterialType = perpixel;
	mat.Lighting        = true;
	mat.BackfaceCulling = true;   // see the header: the back is its own geometry

	// phong_perpixel reads metallic from SpecularColor's ALPHA, which Irrlicht
	// defaults to 255 -- a raw node left alone renders black. Cloth is a matte
	// dielectric.
	mat.Shininess = 0.0f;
	mat.SpecularColor.setAlpha(0);
	mat.DiffuseColor.setAlpha(255);

	m_look = look;
	if (look.tearable)
		lookImage(look);   // pre-load (cached): never decode on the first-hole frame
	effectiveTiling(look, m_tileU, m_tileV);
	m_node->getMaterial(0).setTexture(0, lookTexture(look));
	applyUVs(inst);
	update(inst);
	return true;
}

void ClothMesh::fillTopology(const ClothInstance& inst)
{
	const auto& tris = inst.triangles();
	const u32 n = static_cast<u32>(inst.solver().particleCount());
	m_particles = n;
	m_version   = inst.topologyVersion();
	m_motion    = 0xFFFFFFFFu;   // new buffers: positions must be written

	m_buffer->Vertices.set_used(2 * n);
	for (u32 i = 0; i < 2 * n; ++i)
		m_buffer->Vertices[i] = video::S3DVertex(core::vector3df(0.0f), core::vector3df(0.0f, 0.0f, 1.0f),
		                                         video::SColor(255, 255, 255, 255), core::vector2df(0.0f));

	// Front: the triangles as the instance winds them. Back: the same
	// triangles on the duplicated vertices, wound the other way.
	m_buffer->Indices.set_used(static_cast<u32>(tris.size() * 2));
	u32 k = 0;
	for (size_t t = 0; t + 2 < tris.size(); t += 3)
	{
		m_buffer->Indices[k++] = static_cast<u16>(tris[t]);
		m_buffer->Indices[k++] = static_cast<u16>(tris[t + 1]);
		m_buffer->Indices[k++] = static_cast<u16>(tris[t + 2]);
	}
	for (size_t t = 0; t + 2 < tris.size(); t += 3)
	{
		m_buffer->Indices[k++] = static_cast<u16>(n + tris[t]);
		m_buffer->Indices[k++] = static_cast<u16>(n + tris[t + 2]);
		m_buffer->Indices[k++] = static_cast<u16>(n + tris[t + 1]);
	}
	m_buffer->setDirty(scene::EBT_VERTEX_AND_INDEX);
}

bool ClothMesh::refreshTopology(const ClothInstance& inst)
{
	if (!m_node || !m_buffer)
		return false;
	if (inst.solver().particleCount() == 0 || inst.triangles().empty())
		return false;
	// Cuts and carving ADD particles (ClothInstance caps them well below
	// this, but never trust a cap across files): 16-bit indices, two copies.
	if (2u * inst.solver().particleCount() > 65535u)
		return false;
	fillTopology(inst);
	applyUVs(inst);
	update(inst);
	return true;
}

void ClothMesh::applyUVs(const ClothInstance& inst)
{
	if (!m_buffer)
		return;
	const auto& uv = inst.uvs();
	for (u32 i = 0; i < m_particles && i < uv.size(); ++i)
	{
		const core::vector2df t(uv[i].X * m_tileU, uv[i].Y * m_tileV);
		m_buffer->Vertices[i].TCoords             = t;
		m_buffer->Vertices[m_particles + i].TCoords = t;
	}
	m_buffer->setDirty(scene::EBT_VERTEX);
}

void ClothMesh::setLook(const ClothInstance& inst, const ClothDef& look)
{
	if (!m_node)
		return;

	// Size matters too: the generated weave's tiling follows it.
	const bool changed = !(look.sameLook(m_look) && look.width == m_look.width && look.height == m_look.height);
	m_look = look;
	if (m_composite)
	{
		// The composite has the old look baked in: rebuild it from the new
		// one (dropping ours first so acquire() makes a fresh one).
		if (changed)
		{
			m_composite.reset();
			syncHoles(inst);
		}
		return;
	}

	m_node->getMaterial(0).setTexture(0, lookTexture(look));

	float u, v;
	effectiveTiling(look, u, v);
	if (u != m_tileU || v != m_tileV)
	{
		m_tileU = u;
		m_tileV = v;
		applyUVs(inst);
	}
}

void ClothMesh::update(const ClothInstance& inst)
{
	if (!m_node || !m_buffer)
		return;

	syncHoles(inst);

	const auto& x    = inst.solver().positions();
	const auto& tris = inst.triangles();
	const u32 n = m_particles;
	if (x.size() != n)
		return;   // topology changed under us; the owner rebuilds

	// Nothing moved (a sleeping cloth): nothing to recompute or upload.
	if (inst.motionVersion() == m_motion)
		return;
	m_motion = inst.motionVersion();

	// Area-weighted vertex normals: the un-normalised face cross product is
	// twice the triangle's area, so big faces count for more.
	m_normals.assign(n, core::vector3df(0.0f));
	for (size_t t = 0; t + 2 < tris.size(); t += 3)
	{
		const u32 a = tris[t], b = tris[t + 1], c = tris[t + 2];
		const core::vector3df pa(x[a].x, x[a].y, x[a].z);
		const core::vector3df pb(x[b].x, x[b].y, x[b].z);
		const core::vector3df pc(x[c].x, x[c].y, x[c].z);
		const core::vector3df fn = (pb - pa).crossProduct(pc - pa);
		m_normals[a] += fn;
		m_normals[b] += fn;
		m_normals[c] += fn;
	}

	for (u32 i = 0; i < n; ++i)
	{
		core::vector3df nrm = m_normals[i];
		if (nrm.getLengthSQ() > 1e-20f)
			nrm.normalize();
		else
			nrm.set(0.0f, 1.0f, 0.0f);

		const core::vector3df p(x[i].x, x[i].y, x[i].z);
		m_buffer->Vertices[i].Pos        = p;
		m_buffer->Vertices[i].Normal     = nrm;
		m_buffer->Vertices[n + i].Pos    = p;
		m_buffer->Vertices[n + i].Normal = -nrm;
	}

	m_buffer->recalculateBoundingBox();
	m_buffer->setDirty(scene::EBT_VERTEX);
	if (scene::IMesh* mesh = m_node->getMesh())
		static_cast<scene::SMesh*>(mesh)->recalculateBoundingBox();

	m_node->setPosition(inst.origin());
	m_node->updateAbsolutePosition();
}

void ClothMesh::setVisible(bool visible)
{
	if (m_node)
		m_node->setVisible(visible);
}

void ClothMesh::applyPlainLook(const ClothInstance& inst)
{
	video::SMaterial& mat = m_node->getMaterial(0);
	const auto perpixel = ShaderMaterialManager::get("phong_perpixel");
	mat.MaterialType = perpixel != video::EMT_SOLID ? perpixel : video::EMT_SOLID;
	mat.TextureLayer[0].TextureWrapU = video::ETC_REPEAT;
	mat.TextureLayer[0].TextureWrapV = video::ETC_REPEAT;
	mat.setTexture(0, lookTexture(m_look));
	effectiveTiling(m_look, m_tileU, m_tileV);
	applyUVs(inst);
}

void ClothMesh::syncHoles(const ClothInstance& inst)
{
	if (!m_node)
		return;
	const ClothDamageMask* mask = inst.mask();

	// The instance was rebuilt (new mask, or none): back to the plain look.
	if (m_composite && m_composite->mask.get() != mask)
	{
		m_composite.reset();
		applyPlainLook(inst);
	}
	if (!mask || !mask->damaged())
		return;

	const auto t0 = std::chrono::steady_clock::now();
	const bool created = !m_composite;
	// Slow hole-texture work shows in the log (debug): it is a frame hitch.
	struct SlowLog
	{
		std::chrono::steady_clock::time_point t0;
		const bool& created;
		const std::shared_ptr<ClothComposite>& c;
		~SlowLog()
		{
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			if (ms > 2.0 && c)
				spdlog::debug("ClothMesh: hole texture {} {}x{} took {:.2f} ms", created ? "built" : "updated", c->w, c->h, ms);
		}
	} slowLog{ t0, created, m_composite };

	if (!m_composite)
	{
		// One build per frame (beginFrame). A shared composite that already
		// exists (a piece of an already-holed sheet) is free to pick up.
		const bool fresh = !ClothComposite::exists(mask);
		if (fresh && s_buildsLeft <= 0)
			return;
		m_composite = ClothComposite::acquire(inst.sharedMask(), m_look);
		if (!m_composite)
			return;   // no driver / no image: holes are geometry-only
		if (fresh)
			--s_buildsLeft;

		video::SMaterial& mat = m_node->getMaterial(0);
		const auto masked = ShaderMaterialManager::get("phong_perpixel_masked");
		mat.MaterialType = masked != video::EMT_SOLID ? masked : video::EMT_TRANSPARENT_ALPHA_CHANNEL_REF;
		mat.setTexture(0, m_composite->tex);
		// The composite already holds the tiling: plain sheet UVs, clamped
		// (a repeat would bleed the far edge's holes into this one).
		mat.TextureLayer[0].TextureWrapU = video::ETC_CLAMP_TO_EDGE;
		mat.TextureLayer[0].TextureWrapV = video::ETC_CLAMP_TO_EDGE;
		m_tileU = m_tileV = 1.0f;
		applyUVs(inst);
	}
	m_composite->sync();
}
