#include "LockpickView.h"

#include <algorithm>
#include <cmath>
#include <string>

#include <IMGUI/imgui.h>
#include <irrlicht/source/Irrlicht/COpenGLTexture.h>
#include <spdlog/spdlog.h>

#include "Engine/Renderer/RenderManager.h"

#undef min
#undef max

using namespace irr;
using core::vector3df;

namespace LockpickView
{
	float g_size = 1.0f;
}

namespace
{
	using LockpickView::State;
	using Lockpicking::MAX_PINS;

	// --- Shared with Tools/make_lockpick_meshes.py. 1 = the distance between pins.
	const float kRest       = 1.00f;    // the tip of a resting key pin, below the shear line
	const float kPlugAxis   = -1.15f;
	const float kDriverLen  = 0.50f;
	const float kChamberTop = 1.45f;
	const float kSpringLen  = 1.0f;     // as modelled
	const float kKeyPinLen  = 1.0f;

	const float kPickReach  = 4.0f;     // how much longer the pick is than a six-pin lock needs

	const float kTravel     = 0.75f;    // how far one full unit of lift moves a pin

	// --- Material: SMaterial fields put to our own use, see the callback.
	const int P_STRETCH = 0, P_ROUGH = 1, P_METAL = 2, P_BODY = 3;

	struct Metal { video::SColor colour; float rough; float metal; };

	const Metal kSteel  = { video::SColor(255, 150, 155, 163), 0.40f, 1.0f };
	const Metal kBrass  = { video::SColor(255, 206, 172, 108), 0.36f, 1.0f };
	const Metal kPin    = { video::SColor(255, 236, 178,  92), 0.22f, 1.0f };
	const Metal kDriver = { video::SColor(255, 196, 202, 208), 0.22f, 1.0f };
	const Metal kWire   = { video::SColor(255, 160, 166, 174), 0.30f, 1.0f };
	const Metal kTool   = { video::SColor(255, 206, 212, 218), 0.20f, 1.0f };
	// Trick pins. A security pin is red because it is the one never to touch; a
	// false one is only paler, for whoever looks before they push.
	const Metal kFalsePin       = { video::SColor(255, 178, 172, 152), 0.38f, 1.0f };
	const Metal kFalseDriver    = { video::SColor(255, 150, 150, 146), 0.38f, 1.0f };
	const Metal kSecurityPin    = { video::SColor(255, 214,  34,  24), 0.26f, 1.0f };
	const Metal kSecurityDriver = { video::SColor(255, 214,  34,  24), 0.26f, 1.0f };
	const Metal kHandle = { video::SColor(255,  92,  10,  10), 0.34f, 0.0f };

	class Shader : public video::IShaderConstantSetCallBack
	{
	public:
		vector3df right, up, forward;
		video::SColorf shear;
		float width = 1.0f, height = 1.0f;
		float distance = 1.0f;       // from the camera to the middle of the lock
		vector3df pick;              // where the tip is, and in Z its lean in radians

		void OnSetMaterial(const video::SMaterial& material) override { m_material = material; }

		void OnSetConstants(video::IMaterialRendererServices* services, s32) override
		{
			const auto set3 = [&](const char* name, float a, float b, float c)
			{
				const float v[3] = { a, b, c };
				services->setPixelShaderConstant(name, v, 3);
			};
			const auto linear = [](u32 c) { return powf(c / 255.0f, 2.2f); };

			const video::SColor& base = m_material.DiffuseColor;
			const video::SColor& glow = m_material.EmissiveColor;
			set3("uBase", linear(base.getRed()), linear(base.getGreen()), linear(base.getBlue()));
			set3("uGlow", linear(glow.getRed()), linear(glow.getGreen()), linear(glow.getBlue()));
			set3("uShear", shear.r, shear.g, shear.b);
			set3("uCamRight",   right.X,   right.Y,   right.Z);
			set3("uCamUp",      up.X,      up.Y,      up.Z);
			set3("uCamForward", forward.X, forward.Y, forward.Z);

			set3("uPick", pick.X, pick.Y, pick.Z);
			services->setPixelShaderConstant("uDistance", &distance, 1);

			services->setVertexShaderConstant("uStretch", &m_material.MaterialTypeParams[P_STRETCH], 1);
			services->setPixelShaderConstant("uRough", &m_material.MaterialTypeParams[P_ROUGH], 1);
			services->setPixelShaderConstant("uMetal", &m_material.MaterialTypeParams[P_METAL], 1);
			services->setPixelShaderConstant("uBody",  &m_material.MaterialTypeParams[P_BODY],  1);

			const float size[2] = { width, height };
			services->setPixelShaderConstant("uTargetSize", size, 2);
			const int slot = 0;
			services->setPixelShaderConstant("tDetail", &slot, 1);
		}

	private:
		video::SMaterial m_material;
	};

	// The driver never lets go of a shader, so this outlives the scene. -1 is
	// "failed to build", -2 "not tried yet".
	s32     s_shader   = -2;
	Shader* s_callback = nullptr;

	struct Scene
	{
		scene::ISceneManager*    sm     = nullptr;
		scene::ICameraSceneNode* camera = nullptr;
		video::ITexture*         target = nullptr;

		scene::IMeshSceneNode* shell = nullptr;
		scene::ISceneNode*     pivot = nullptr;    // on the plug's axis: turns with it
		scene::IMeshSceneNode* plug  = nullptr;
		scene::IMeshSceneNode* cap[MAX_PINS]    = {};
		scene::IMeshSceneNode* keyPin[MAX_PINS] = {};
		scene::IMeshSceneNode* driver[MAX_PINS] = {};
		scene::IMeshSceneNode* spring[MAX_PINS] = {};
		scene::ISceneNode*     pick   = nullptr;   // the tip of it
		scene::IMeshSceneNode* handle = nullptr;
		scene::IMeshSceneNode* wrench = nullptr;

		int pins = 0;
		Lockpicking::PinKind kind[MAX_PINS] = {};
	};

	Scene s_scene;
	bool  s_failed = false;       // reported once; do not try again every frame

	// What is on screen now, following what the lock says.
	struct Motion
	{
		float alpha   = 0.0f;
		float pickX   = 0.0f;
		float pickY   = 0.0f;
		float focusX  = 0.0f;
		float turn    = 0.0f;     // of the plug, degrees
		float glow[MAX_PINS] = {};
		float opened  = 0.0f;     // 0 to 1
		float decoy[MAX_PINS] = {};   // 0 to 1: a false pin pushed clear of the turning plug
		float trouble = 0.0f;     // 0 to 1, the red of a slip or a dead lock
		float time    = 0.0f;
	};

	Motion s_motion;

	// Moves towards 'to', covering 63% of the way every 'tau' seconds.
	void follow(float& value, float to, float tau, float dt)
	{
		value += (to - value) * (1.0f - expf(-dt / tau));
	}

	float smooth(float a, float b, float x)
	{
		const float t = core::clamp((x - a) / (b - a), 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	std::string meshPath(const std::string& name) { return "content/mesh/lockpick/" + name + ".glb"; }

	scene::IMesh* loadPart(const std::string& name)
	{
		scene::IAnimatedMesh* mesh = RenderManager::Get()->loadMesh(meshPath(name));
		if (!mesh || mesh->getMeshBufferCount() == 0)
		{
			spdlog::error("LockpickView: cannot load '{}' (Tools/make_lockpick_meshes.py makes it)", meshPath(name));
			return nullptr;
		}
		mesh->setHardwareMappingHint(scene::EHM_STATIC);
		return mesh->getMesh(0);
	}

	void paint(scene::ISceneNode* node, const Metal& metal, bool body)
	{
		video::ITexture* detail = RenderManager::Get()->driver()->getTexture("content/texture/ui/lockpick/metal_detail.png");

		for (u32 i = 0; i < node->getMaterialCount(); ++i)
		{
			video::SMaterial& m = node->getMaterial(i);
			m = video::SMaterial();
			m.MaterialType  = static_cast<video::E_MATERIAL_TYPE>(s_shader);
			m.Lighting      = false;
			m.DiffuseColor  = metal.colour;
			m.EmissiveColor = video::SColor(255, 0, 0, 0);
			m.MaterialTypeParams[P_ROUGH] = metal.rough;
			m.MaterialTypeParams[P_METAL] = metal.metal;
			m.MaterialTypeParams[P_BODY]  = body ? 1.0f : 0.0f;
			m.setTexture(0, detail);
			m.TextureLayer[0].TrilinearFilter   = true;
			m.TextureLayer[0].AnisotropicFilter = 8;
		}
	}

	scene::IMeshSceneNode* addPart(const std::string& name, const Metal& metal, scene::ISceneNode* parent = nullptr,
	                               bool body = false)
	{
		scene::IMesh* mesh = loadPart(name);
		if (!mesh) return nullptr;

		scene::IMeshSceneNode* node = s_scene.sm->addMeshSceneNode(mesh, parent);
		if (!node) return nullptr;

		// Stretched in the vertex shader, so its box is not where it is drawn.
		node->setAutomaticCulling(scene::EAC_OFF);
		paint(node, metal, body);
		return node;
	}

	void setParam(scene::ISceneNode* node, int param, float value)
	{
		for (u32 i = 0; i < node->getMaterialCount(); ++i)
			node->getMaterial(i).MaterialTypeParams[param] = value;
	}

	void setGlow(scene::ISceneNode* node, float r, float g, float b)
	{
		const auto byte = [](float v) { return static_cast<u32>(core::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
		for (u32 i = 0; i < node->getMaterialCount(); ++i)
			node->getMaterial(i).EmissiveColor = video::SColor(255, byte(r), byte(g), byte(b));
	}

	bool build()
	{
		if (s_scene.sm) return true;
		if (s_failed)   return false;

		RenderManager* rm = RenderManager::Get();
		if (!rm || !rm->driver() || !rm->sceneManager()) return false;

		s_failed = true;          // until proven otherwise

		if (s_shader == -2)
		{
			s_callback = new Shader();
			s_shader = rm->gpu()->addHighLevelShaderMaterialFromFiles(
				"content/shader/lockpick.vert", "main", video::EVST_VS_2_0,
				"content/shader/lockpick.frag", "main", video::EPST_PS_2_0,
				s_callback, video::EMT_SOLID, 0, video::EGSL_DEFAULT);
			if (s_shader < 0)
				spdlog::error("LockpickView: lockpick.vert/.frag failed to build");
		}
		if (s_shader < 0) return false;

		s_scene.sm = rm->sceneManager()->createNewSceneManager(false);
		if (!s_scene.sm) return false;

		s_scene.camera = s_scene.sm->addCameraSceneNode();
		s_scene.pivot  = s_scene.sm->addEmptySceneNode();
		s_scene.pivot->setPosition(vector3df(0.0f, kPlugAxis, 0.0f));

		bool ok = true;
		for (int i = 0; i < MAX_PINS; ++i)
		{
			s_scene.cap[i]    = addPart("cap", kBrass);
			s_scene.driver[i] = addPart("driver", kDriver);
			s_scene.spring[i] = addPart("spring", kWire);
			s_scene.keyPin[i] = addPart("keypin", kPin, s_scene.pivot);
			ok = ok && s_scene.cap[i] && s_scene.driver[i] && s_scene.spring[i] && s_scene.keyPin[i];
		}

		s_scene.pick   = addPart("pick", kTool);
		s_scene.wrench = addPart("wrench", kTool, s_scene.pivot);
		s_scene.handle = addPart("handle", kHandle, s_scene.pick);
		ok = ok && s_scene.pick && s_scene.wrench && s_scene.handle;

		for (const char* name : { "keypin_false", "driver_false", "keypin_security", "driver_security" })
			ok = loadPart(name) && ok;

		// Every size of lock now: the next one may need any of them.
		for (int n = 1; n <= MAX_PINS; ++n)
			ok = loadPart("shell_" + std::to_string(n)) && loadPart("plug_" + std::to_string(n)) && ok;

		if (!ok)
		{
			LockpickView::destroy();
			return false;
		}

		s_failed = false;
		return true;
	}

	void setKind(int pin, Lockpicking::PinKind kind)
	{
		if (s_scene.kind[pin] == kind) return;
		s_scene.kind[pin] = kind;

		const char* suffix = kind == Lockpicking::PIN_FALSE ? "_false" : kind == Lockpicking::PIN_SECURITY ? "_security" : "";
		const auto dress = [&](scene::IMeshSceneNode* node, const char* name, const Metal& metal)
		{
			scene::IMesh* mesh = loadPart(std::string(name) + suffix);
			if (!mesh) return;             // build() has loaded them all once
			node->setMesh(mesh);
			paint(node, metal, false);     // setMesh() brings the file's own material
		};
		dress(s_scene.keyPin[pin], "keypin",
			kind == Lockpicking::PIN_FALSE ? kFalsePin : kind == Lockpicking::PIN_SECURITY ? kSecurityPin : kPin);
		dress(s_scene.driver[pin], "driver",
			kind == Lockpicking::PIN_FALSE ? kFalseDriver : kind == Lockpicking::PIN_SECURITY ? kSecurityDriver : kDriver);
	}

	bool setPins(int pins)
	{
		if (s_scene.pins == pins) return true;

		if (s_scene.shell) s_scene.shell->remove();
		if (s_scene.plug)  s_scene.plug->remove();
		s_scene.shell = addPart("shell_" + std::to_string(pins), kSteel, nullptr, true);
		s_scene.plug  = addPart("plug_"  + std::to_string(pins), kBrass, s_scene.pivot, true);
		if (!s_scene.shell || !s_scene.plug) return false;

		s_scene.plug->setPosition(vector3df(0.0f, -kPlugAxis, 0.0f));   // modelled about the shear line

		// Up the pick, so that its handle stays out of the picture's middle.
		s_scene.handle->setPosition(vector3df(std::min(kPickReach, static_cast<float>(MAX_PINS - pins)), 0.0f, 0.0f));

		for (int i = 0; i < MAX_PINS; ++i)
			for (scene::ISceneNode* node : { s_scene.cap[i], s_scene.driver[i], s_scene.spring[i], s_scene.keyPin[i] })
				node->setVisible(i < pins);

		s_scene.pins = pins;
		return true;
	}

	bool setTarget(u32 width, u32 height)
	{
		if (s_scene.target && s_scene.target->getSize() == core::dimension2du(width, height)) return true;

		video::IVideoDriver* driver = RenderManager::Get()->driver();
		if (s_scene.target)
		{
			RenderManager::Get()->clearOverlayScene();
			driver->removeTexture(s_scene.target);
		}
		s_scene.target   = driver->addRenderTargetTexture(core::dimension2du(width, height), "lockpick_view",
		                                                  video::ECF_A8R8G8B8);
		if (!s_scene.target)
			spdlog::error("LockpickView: no {}x{} render target", width, height);
		return s_scene.target != nullptr;
	}

	void pose(const State& state, float dt)
	{
		Motion& at = s_motion;
		at.time += dt;

		// --- The pick. Its tip rides under the pin it lifts, and drops to pass
		// from one to the next. Under a pin that is already set it stays down.
		const float x = state.selected + state.lean * 0.3f;
		follow(at.pickX, x, 0.030f, dt);

		const float rest   = -kRest - 0.02f;
		const float under  = state.set[state.selected] || state.open
			? rest : -kRest + state.lift[state.selected] * kTravel;
		const float onPin  = 1.0f - smooth(0.10f, 0.40f, fabsf(at.pickX - state.selected));
		const float height = rest + (under - rest) * onPin;
		// Up at once, or it would sink into the pin; down with a little weight.
		if (height > at.pickY) at.pickY = height;
		else                   follow(at.pickY, height, 0.030f, dt);

		s_scene.pick->setPosition(vector3df(at.pickX, at.pickY, 0.0f));
		// The hand pivots on the mouth of the keyway: as the tip rises the handle sinks.
		const float tilt = (at.pickY - rest) * 5.0f + state.lean * 1.2f;
		s_scene.pick->setRotation(vector3df(0.0f, 0.0f, tilt));
		s_callback->pick.set(at.pickX, state.open ? -100.0f : at.pickY, tilt * core::DEGTORAD);

		// --- The plug. The wrench keeps it wound up, so every pin that sets lets
		// it give a hair; the last one lets it go.
		int set = 0;
		for (int i = 0; i < state.pins; ++i) set += state.set[i] ? 1 : 0;

		at.opened = state.open ? std::min(1.0f, at.opened + dt / 0.42f) : 0.0f;
		const float ease = 1.0f - powf(1.0f - at.opened, 3.0f);
		follow(at.turn, state.open ? 0.0f : 0.5f * set, 0.035f, dt);
		s_scene.pivot->setRotation(vector3df(at.turn + 46.0f * ease, 0.0f, 0.0f));

		s_scene.pick->setVisible(!state.open || at.opened < 0.05f);

		// --- The pins.
		follow(at.trouble, state.dead ? 1.0f : state.shake, 0.040f, dt);

		for (int i = 0; i < state.pins; ++i)
		{
			// Nothing holds a false pin at the shear line, so the plug pushes its
			// driver up out of the way as it starts to turn.
			const bool decoy = state.open && state.kind[i] == Lockpicking::PIN_FALSE;
			follow(at.decoy[i], decoy ? 1.0f : 0.0f, 0.020f, dt);
			const float lift = state.lift[i] + (state.center[i] - state.lift[i]) * at.decoy[i];

			const float meet   = (lift - state.center[i]) * kTravel;    // key pin against driver
			const float length = kRest - state.center[i] * kTravel;
			const float top    = meet + kDriverLen;

			setKind(i, state.kind[i]);
			s_scene.cap[i]->setPosition(vector3df(static_cast<float>(i), 0.0f, 0.0f));
			s_scene.driver[i]->setPosition(vector3df(static_cast<float>(i), meet + 0.004f, 0.0f));
			s_scene.spring[i]->setPosition(vector3df(static_cast<float>(i), top + 0.03f, 0.0f));
			setParam(s_scene.spring[i], P_STRETCH, (kChamberTop - 0.03f) - (top + 0.03f) - kSpringLen);

			s_scene.keyPin[i]->setPosition(vector3df(static_cast<float>(i), meet - 0.004f - kPlugAxis, 0.0f));
			setParam(s_scene.keyPin[i], P_STRETCH, kKeyPinLen - length);

			// A set pin turns green, with a flash as it goes.
			follow(at.glow[i], state.set[i] ? 1.0f : 0.0f, 0.090f, dt);
			const float flash = state.set[i] ? 1.0f - at.glow[i] : 0.0f;
			setGlow(s_scene.keyPin[i],
				0.10f * at.glow[i] + 0.40f * flash + 0.55f * at.trouble,
				0.52f * at.glow[i] + 0.60f * flash,
				0.36f * at.glow[i] + 0.45f * flash);
		}

		for (scene::ISceneNode* node : { static_cast<scene::ISceneNode*>(s_scene.pick),
		                                 static_cast<scene::ISceneNode*>(s_scene.wrench) })
			setGlow(node, 0.55f * at.trouble, 0.0f, 0.0f);

		const float open = at.opened;
		s_callback->shear = video::SColorf(0.55f * (1.0f - open) + 0.10f * open + 0.9f * at.trouble,
		                                   0.52f * (1.0f - open) + 1.10f * open,
		                                   0.44f * (1.0f - open) + 0.70f * open);

		// --- The camera leans towards the pin in hand, and comes in as it opens.
		const float middle = 0.5f * (state.pins - 1);
		follow(at.focusX, at.pickX - middle, 0.16f, dt);

		const float shake = state.shake * sinf(at.time * 95.0f) * 0.09f;
		const vector3df look(middle + at.focusX * 0.05f + shake, -0.52f, 0.0f);

		const float yaw      = (-17.0f + at.focusX * 6.5f / std::max(2.5f, middle)) * core::DEGTORAD;
		const float pitch    = 11.0f * core::DEGTORAD;
		const float fov      = 24.0f * core::DEGTORAD;
		const float distance = 2.95f / tanf(fov * 0.5f) * (1.0f + 0.10f * (1.0f - at.alpha));

		scene::ICameraSceneNode* camera = s_scene.camera;
		camera->setFOV(fov);
		camera->setNearValue(4.0f);
		camera->setFarValue(40.0f);
		camera->setPosition(look + vector3df(sinf(yaw) * cosf(pitch), sinf(pitch), -cosf(yaw) * cosf(pitch)) * distance);
		camera->setTarget(look);

		s_callback->distance = distance;
		s_callback->forward = (look - camera->getPosition()).normalize();
		s_callback->right   = vector3df(0.0f, 1.0f, 0.0f).crossProduct(s_callback->forward).normalize();
		s_callback->up      = s_callback->forward.crossProduct(s_callback->right).normalize();
	}
}

namespace LockpickView
{
	void preload() { build(); }

	Layout draw(const State& state, bool visible)
	{
		Layout layout;
		Motion& at = s_motion;

		if (!visible && at.alpha <= 0.0f) return layout;
		if (state.pins < 1 || state.pins > MAX_PINS || !build()) return layout;

		// A lock just taken up: nothing to move from.
		if (at.alpha <= 0.0f)
		{
			at         = Motion();
			at.pickX   = static_cast<float>(state.selected);
			at.pickY   = -kRest - 0.02f;
			at.focusX  = at.pickX - 0.5f * (state.pins - 1);
		}

		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		const float dt = std::min(ImGui::GetIO().DeltaTime, 0.1f);

		at.alpha = core::clamp(at.alpha + (visible ? dt / 0.14f : -dt / 0.20f), 0.0f, 1.0f);
		if (at.alpha <= 0.0f)
		{
			RenderManager::Get()->clearOverlayScene();
			return layout;
		}

		// Wide enough for six pins and the hand that comes in from the left. A
		// longer lock gets a wider picture, partly by being drawn smaller.
		const float extra  = static_cast<float>(std::max(0, state.pins - 6));
		const float aspect = 2.05f + 0.17f * extra;
		const float height = std::floor(std::min(viewport->Size.y * 0.60f * core::clamp(g_size, 0.3f, 1.6f) * (1.0f - 0.045f * extra),
		                                         viewport->Size.x / aspect));
		const float width  = std::floor(height * aspect);
		if (width < 16.0f || height < 16.0f) return layout;

		// Twice as fine as the screen is the antialiasing. Capped, because at 4K
		// that would be a lot of memory for edges nobody could see.
		const float fine = std::min(2.0f, sqrtf(4200000.0f / (width * height)));
		const u32   w    = static_cast<u32>(width * fine) & ~1u;
		const u32   h    = static_cast<u32>(height * fine) & ~1u;

		if (!setPins(state.pins) || !setTarget(w, h))
		{
			// Not again next frame, and not a picture of half a lock.
			s_failed = true;
			destroy();
			return layout;
		}

		s_scene.camera->setAspectRatio(width / height);
		s_callback->width  = static_cast<float>(w);
		s_callback->height = static_cast<float>(h);
		pose(state, dt);

		// Drawn at the start of this same frame, ImGui's lists at its end: the
		// picture is never a frame old, nor empty on the first one.
		RenderManager::Get()->setOverlayScene(s_scene.sm, s_scene.target);

		const ImVec2 centre(viewport->Pos.x + viewport->Size.x * 0.5f, viewport->Pos.y + viewport->Size.y * 0.5f);
		const ImVec2 min(std::floor(centre.x - width * 0.5f), std::floor(centre.y - height * 0.5f));
		const ImVec2 max(min.x + width, min.y + height);

		// Render targets are upside down.
		const auto name = static_cast<video::COpenGLTexture*>(s_scene.target)->getOpenGLTextureName();
		ImGui::GetForegroundDrawList(const_cast<ImGuiViewport*>(viewport))->AddImage(
			ImTextureRef(static_cast<ImTextureID>(name)), min, max, ImVec2(0.0f, 1.0f), ImVec2(1.0f, 0.0f),
			IM_COL32(255, 255, 255, static_cast<int>(at.alpha * 255.0f + 0.5f)));

		layout.alpha   = at.alpha;
		layout.centreX = centre.x;
		layout.bottom  = min.y + height * 0.93f;
		return layout;
	}

	void destroy()
	{
		if (RenderManager* rm = RenderManager::Get())
		{
			rm->clearOverlayScene();
			if (s_scene.target && rm->driver())
				rm->driver()->removeTexture(s_scene.target);
		}
		if (s_scene.sm) s_scene.sm->drop();

		s_scene  = Scene();
		s_motion = Motion();
	}
}
