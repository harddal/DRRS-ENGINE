#pragma once

#include <chrono>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Where a frame's main-thread time goes, measured over a window on request
// (console: perf [seconds]). Engine::update() brackets each stage; nothing is
// recorded unless a capture is running, so it costs two clock reads per stage.
//
// Tick stages (world, state, physics, cloth) run 0, 1 or more times per
// rendered frame (the fixed 60 Hz step); they are summed per frame AND
// reported per tick. DRAW includes waiting on the GPU / vsync / present, so it
// is an upper bound on the CPU cost of rendering, not the cost itself.
//
// A separate module on purpose: no Engine layout change (Engine.h is included
// everywhere and a layout change means stale objects -- see the build notes).
// ---------------------------------------------------------------------------
namespace FrameProfiler
{
	enum Stage
	{
		WORLD = 0,     // WorldManager::update (ECS systems, NPC behaviours, scripts)
		STATE,         // StateManager::update (player, weapons, game state)
		PHYSICS,       // PhysicsManager::update (PhysX simulate + fetch)
		CLOTH,         // ClothManager::update (solver, collision gather, tearing)
		CLOTH_FRAME,   // ClothManager::frame (meshes, normals, hole textures)
		UI,            // StateManager::updateUI
		ANIMATION,     // WorldManager::updateAnimation (CPU skinning)
		DRAW,          // RenderManager::draw, INCLUDING present / vsync wait
		// Breakdown of DRAW (RenderManager). CPU = main-thread submission time
		// (GL calls return before the GPU runs them); GPU = timestamp queries
		// around the same passes, read back a few frames late.
		CPU_SHADOW,    // drawShadowPass()
		CPU_SCENE,     // m_sceneManager->drawAll() (animate, cull, opaque draw)
		CPU_PREPASS,   // drawPrePass()
		GPU_SHADOW,
		GPU_SCENE,
		GPU_PREPASS,
		GPU_FRAME,     // shadow pass start -> just before endScene/present
		PREPASS_DRAWS, // a COUNT, not ms: draw calls drawPrePass() issued
		CPU_OCCLUSION, // SceneOcclusion drawing the walls; part of CPU_SCENE
		STAGE_COUNT
	};

	// Starts a capture of 'seconds' of frames (replaces one in progress).
	void start(float seconds);
	bool capturing();

	void add(Stage s, double ms);
	void addTick();   // one fixed step ran this frame
	// Closes the frame; 'frameMs' = the whole loop iteration (before any
	// frame-limiter spin). Writes the report to the log when the window ends.
	void endFrame(double frameMs);

	// The last finished report, one line per entry.
	const std::vector<std::string>& lastReport();

	class Scope
	{
	public:
		explicit Scope(Stage s) : m_stage(s), m_on(capturing())
		{
			if (m_on) m_t0 = std::chrono::steady_clock::now();
		}
		~Scope()
		{
			if (m_on)
				add(m_stage, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_t0).count());
		}
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;
	private:
		Stage m_stage;
		bool  m_on;
		std::chrono::steady_clock::time_point m_t0;
	};
}
