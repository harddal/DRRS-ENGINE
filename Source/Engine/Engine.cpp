#include "Engine/Engine.h"
#include "Editor/PropIconCache.h"
#include "Game/AI/AICoordinator.h"

#include <IMGUI/imgui.h>

#include "Debug/DebugState.h"
#include "Engine/Renderer/DecalManager.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Engine/Physics/Cloth/ClothManager.h"
#include "Engine/Physics/ImpactEvents.h"
#include "Engine/Debug/FrameProfiler.h"
#include "Engine/Physics/Cloth/ClothTests.h"
#include "Game/ConstraintTests.h"
#include "Game/ImpactTests.h"
#include "Game/Gore/GoreManager.h"
#include "Game/Gore/FractureManager.h"
#include "Game/Behavior/HeldProp.h"
#include "Game/Player/ThrownDynamite.h"
#include "Editor/EditorState.h"
#include "Editor/EditorGameState.h"
#include "Game/IntroState.h"
#include "Game/MenuState.h"
#include "Game/GameState.h"
#include "Game/EndGameState.h"
#include "Resource/FilePaths.h"
#include "Resource/MaterialLibrary.h"

#include "Utility/Utility.h"

#include "Game/DialogManager.h"


#include <windows.h>
#include <algorithm>
#include <fstream>
#include <vector>

Engine* Engine::s_Instance = nullptr;

Engine::Engine(const std::string& name, const std::string& args) :
	m_exit(false), m_isGameMode(false), m_isEditorMode(false), m_drawConsole(false),
	m_EnableDefaultStatsDrawing(false), m_EnableDebugConsole(false), m_EnableGameDebugFeatures(false),
	m_currentTick(0), m_lastTick(0), m_deltaTime(0.0f), m_renderManager(name, args)
{
    m_cmdLineArgs = args;

	setEditorMode(Utility::GetCmdlOptionExists(m_cmdLineArgs, "editor"));

	if (!isEditorMode())
	{
		if (Utility::GetCmdlOptionExists(m_cmdLineArgs, "console"))
		{
			m_EnableDebugConsole = true;
		}
		if (Utility::GetCmdlOptionExists(m_cmdLineArgs, "debug"))
		{
			m_EnableDefaultStatsDrawing = true;
			m_EnableDebugConsole = true;
			m_EnableGameDebugFeatures = true;
		}
	}
	else
	{
		// The editor is a dev environment — the in-game debug console (tilde)
		// is always available when playtesting via EditorGameState. Input
		// blocking while it is open is handled in update() (consoleBlocking).
		m_EnableDebugConsole = true;
	}

    if (s_Instance)
    {
        Utility::Error("Pointer to class \'Engine\' is invalid");
    }
    s_Instance = this;
	
    m_materialBuilder.buildMaterialTable();

	DialogManager::LoadDialogs();

	StartCounter();
}
Engine::~Engine()
{
    // BUG: Causes stack overflow on exit
    //delete s_Instance;
}

void Engine::init()
{
#ifndef NDEBUG
	setGameDebugFeaturesEnabled(true);
#endif

	if (isEditorMode())
	{
		m_stateManager.setState(ESID_EDITOR);
	}
	else
	{
		if (Utility::GetCmdlOptionExists(m_cmdLineArgs, "debug"))
		{
			m_stateManager.setState(ESID_DEBUG);
		}
		// Bypass intro
		else if (Utility::GetCmdlOptionExists(m_cmdLineArgs, "nointro"))
		{
			m_stateManager.setState(ESID_MENU);
		}
		// Normal startup
		else
		{
			m_stateManager.setState(ESID_INTRO);
		}
	}
}

void Engine::update()
{
    while (m_renderManager.device()->run() && !m_exit)
    {
		// Title-bar X / ALT+F4 arrive here as a vetoable request (RenderManager
		// swallows the WM_CLOSE) so the editor can prompt about unsaved work.
		if (m_renderManager.consumeWindowCloseRequest())
			requestQuit();

		m_currentTick = GetCounter();

		// Calculate raw frame time in seconds (double — see m_currentTick in Engine.h)
		double frameTime = (m_currentTick - m_lastTick) / 1000.0;

		// Spiral of death protection: cap maximum frame time
		if (frameTime > m_maxFrameTime) {
			frameTime = m_maxFrameTime;
		}

		m_lastTick = m_currentTick;

		// Store variable frame time for UI updates (used after fixed loop)
		const float variableDeltaMs = static_cast<float>(frameTime * 1000.0);

		// --- Time scale ---------------------------------------------------
		// The hit-stop countdown runs on REAL frame time (outside the scaled
		// world clock) so a near-zero freeze always recovers on schedule.
		float effectiveScale = m_timeScale;
		if (m_hitStopRemainingMs > 0.0f)
		{
			m_hitStopRemainingMs -= static_cast<float>(frameTime * 1000.0);
			effectiveScale = m_hitStopScale < m_timeScale ? m_hitStopScale : m_timeScale;
		}

		// Skeletal animation rides Irrlicht's VIRTUAL timer, not our clock:
		// CSceneManager::drawAll() calls OnAnimate(os::Timer::getTime()), and
		// CAnimatedMeshSceneNode::OnAnimate advances the frame by the delta
		// between successive values. Left alone that is the real wall clock,
		// so every Irrlicht-driven animation kept playing at 100% speed while
		// the world crawled. Scaling the virtual timer slows them coherently.
		//
		// ONLY on change. setSpeed() rebases via setTime(getTime()), and the
		// virtual time it recomputes is truncated to whole u32 milliseconds —
		// rebasing every frame would discard the sub-millisecond remainder 60
		// times a second. At scale 0.1 a frame is worth 1.67ms of virtual
		// time, so that truncation would lose ~40% of it on every frame and
		// animation would run far slower than the world. Rebased once, the
		// multiply happens against a large accumulated real delta and the
		// error stays bounded at a single millisecond.
		if (effectiveScale != m_appliedTimerSpeed)
		{
			m_renderManager.device()->getTimer()->setSpeed(effectiveScale);
			m_appliedTimerSpeed = effectiveScale;
		}

		// Accumulate RAW real time — the scale is applied to the SIZE of each
		// step below, not to how often we step.
		//
		// This used to be `frameTime * effectiveScale`, which slowed the world
		// by running fewer 16.67ms steps per real second: at scale 0.25 logic
		// advanced 15 times a second while draw() kept presenting 60, so the
		// same world state was re-presented four times and then snapped. That
		// read as an artificially lowered framerate, not as slow motion.
		// Feeding real time keeps ~60 steps per real second at every scale, so
		// every rendered frame gets a fresh state.
		m_accumulator += frameTime;
		
		// Initialization queue for new states
		if (m_stateManager.isNewState())
		{
			if (m_stateManager.next() != ESID_INVALID)
			{
				if (m_stateManager.current() != ESID_INVALID)
					m_stateManager.pauseState(m_stateManager.current());
				m_stateManager.initState(m_stateManager.next(), m_stateManager.getStateInitArgs());
				m_stateManager.cycleNextState();
			}
		}

		// -runtests: run the in-engine self-tests once the editor has loaded its
		// scene, for automated build-and-test runs; -exitaftertests then quits.
		// Function-local state on purpose: no Engine layout change for a test hook.
		{
			static bool testsDone  = false;
			static int  testFrames = 0;
			if (!testsDone && isEditorMode() && m_stateManager.current() == ESID_EDITOR
				&& Utility::GetCmdlOptionExists(m_cmdLineArgs, "runtests") && ++testFrames > 30)
			{
				testsDone = true;
				ConstraintTests::run(Utility::GetCmdlOptionExists(m_cmdLineArgs, "testscenes"));
				ClothTests::run();         // headless; scene state irrelevant
				ClothTests::runEngine();   // spawns + removes one cloth entity
				ImpactTests::run();        // clears the scene again; own floor + cubes
				if (Utility::GetCmdlOptionExists(m_cmdLineArgs, "exitaftertests"))
					exit();
			}
		}

		// -diagexec: run each line of config/diag_exec.cfg as a console command once
		// the scene has had 120 frames to load. For automated renderer bisects
		// (present flicker investigation); '#' lines are comments. "wait <frames>"
		// pauses the script, so a command can act on a scene loaded by an earlier
		// line. Function-local state on purpose: no Engine layout change.
		{
			static bool                    execLoaded = false;
			static int                     execFrames = 0;
			static int                     execWait   = 0;
			static size_t                  execNext   = 0;
			static double                  execSleepUntil = 0.0;   // "sleep <seconds>": wall clock, ms
			static std::vector<std::string> execLines;
			if (!execLoaded && ++execFrames > 120 && Utility::GetCmdlOptionExists(m_cmdLineArgs, "diagexec"))
			{
				execLoaded = true;
				std::ifstream in("config/diag_exec.cfg");
				std::string line;
				while (std::getline(in, line))
				{
					if (!line.empty() && line.back() == '\r') line.pop_back();
					if (line.empty() || line[0] == '#') continue;
					execLines.push_back(line);
				}
			}
			if (execWait > 0)
				--execWait;
			// "sleep <seconds>" waits WALL time: frame counts mean nothing once
			// vsync is off (perf measurements).
			while (execWait == 0 && GetCounter() >= execSleepUntil && execNext < execLines.size())
			{
				const std::string& cmd = execLines[execNext++];
				spdlog::info("diagexec: {}", cmd);
				if (cmd.compare(0, 5, "wait ") == 0)
					execWait = (std::max)(1, atoi(cmd.c_str() + 5));
				else if (cmd.compare(0, 6, "sleep ") == 0)
					execSleepUntil = GetCounter() + atof(cmd.c_str() + 6) * 1000.0;
				else
					m_gameConsole.executeCommand(cmd);
			}
		}

		WorldManager::Get()->scriptSystem()->updateHotReloadWatch();

		// Frees the textures a material edit replaced, a few frames after the
		// swap.  No-op unless the material editor has been used.
		MaterialLibrary::Get().collectRetired();

        // Prop icon bake: read back the icon the renderer drew since the last
        // frame and arm the next one. Before any UI is built, so a panel asking
        // for an icon this frame sees the result of the previous bake; and in
        // the engine loop rather than the editor's, so a queued batch keeps
        // draining with the spawn menu closed. A no-op when nothing is queued.
        PropIconCache::update();

        m_renderManager.beginImGui();
        {
            if (m_isGameMode)
            {
				if (m_EnableDebugConsole)
				{
					static auto tilde_released = false;
					if (m_inputManager.getKeyRelease(KEY_TILDE, &tilde_released, true))
					{
						m_drawConsole = !m_drawConsole;

						InputManager::Get()->centerMouse();

						// Software cursor while the console is open (scrollback wheel/drag)
						ImGui::GetIO().MouseDrawCursor = m_drawConsole;

						m_gameConsole.clearInputBuffer();
					}
				}

				// Draw every frame (not just while open) so the slide-out
				// animation can finish after the console is toggled closed
				m_gameConsole.setOpen(m_drawConsole);
				m_gameConsole.draw(m_deltaTime);

				// 'ragdoll_panel'. After the console so it sits on top; usable
				// while the console is open, which is when there is a cursor.
				m_worldManager.ragdollSystem()->drawPanel();

				if (!m_drawConsole)
				{
					m_debugConsole.draw_stats();
				}
            }
			else if (m_drawConsole)
			{
				// Left game mode (e.g. ESC back to the editor) with the console
				// open — close it so its state and cursor don't leak into the editor
				m_drawConsole = false;
				m_gameConsole.setOpen(false);
				ImGui::GetIO().MouseDrawCursor = false;
			}
        }

		// Prepare write buffer for this frame's logic updates
		m_renderManager.clearGameWriteBuffer();
		bool logicUpdated = false;
		
		// Fixed timestep loop for physics and game logic
		const float fixedDeltaMs = static_cast<float>(m_fixedTimeStep * 1000.0);

		// Never let one simulation step advance more than the 60Hz baseline.
		// Below 1.0 the step just shrinks (that IS the slow motion). Above it,
		// a single step would be up to 33ms, which halves solver accuracy and
		// invites tunnelling — so we run extra substeps at <=16.67ms instead.
		// The loop is a cheap integer ceil(effectiveScale); the 8 is a guard,
		// setTimeScale clamps to 2.0 so it never bites.
		int substeps = 1;
		while (effectiveScale > static_cast<float>(substeps) && substeps < 8)
			++substeps;

		const float subDeltaMs = fixedDeltaMs * effectiveScale / static_cast<float>(substeps);

		while (m_accumulator >= m_fixedTimeStep)
		{
			logicUpdated = true;

			// Input is sampled once per REAL tick and is NOT scaled — mouse
			// look and key edges stay responsive at 60Hz however slow the
			// world clock is running. (Polling it per substep would re-read
			// the same OS state and double-consume press/release edges.)
			// Block keyboard input when ImGui has a text widget focused or console is open
			bool consoleBlocking = m_isGameMode && m_drawConsole;
			m_inputManager.update(!ImGui::GetIO().WantTextInput && !consoleBlocking);

			irr::f32 physicsMs = 0.0f;

			for (int s = 0; s < substeps; ++s)
			{
				// Scaled step size: all game logic (weapons, scripts, etc.)
				// gets it via getDeltaTime(). Uniform while the scale holds,
				// so the fixed-step guarantee still stands.
				m_deltaTime = subDeltaMs;

				// Increment simulation time for this step
				m_simulationTime += subDeltaMs;

				// Latest step's HUD wins; see clearGame2DWriteBuffer().
				m_renderManager.clearGame2DWriteBuffer();

				// Update world and game logic
				{
					FrameProfiler::Scope prof(FrameProfiler::WORLD);
					m_worldManager.update(subDeltaMs);
				}
				{
					FrameProfiler::Scope prof(FrameProfiler::STATE);
					m_stateManager.update(subDeltaMs);
				}

				// Physics update
				if (m_isGameMode)
				{
					m_currentPhysicsTick = GetCounter();
					{
						FrameProfiler::Scope prof(FrameProfiler::PHYSICS);
						m_physicsManager.update(subDeltaMs);
					}
					physicsMs += static_cast<irr::f32>(GetCounter() - m_currentPhysicsTick);

					// Contacts queued during this step's fetchResults (every PhysX
					// substep, merged per shape pair) go to their listeners now,
					// outside the callback, where gameplay may touch the scene.
					ImpactEvents::dispatch(subDeltaMs);

					// Cloth AFTER PhysX: it reads the poses just produced and
					// (Phase 3) queues forces for the next simulate(). Timed
					// separately - see cloth_stats - so it doesn't inflate the
					// physics figure.
					FrameProfiler::Scope prof(FrameProfiler::CLOTH);
					ClothManager::get().update(subDeltaMs);
				}
			}

			if (m_isGameMode)
				m_physicsTime = physicsMs;

			m_accumulator -= m_fixedTimeStep;
			FrameProfiler::addTick();
		}

		// A scene transition asked for from inside the simulation — a trigger
		// zone's script, an entity behaviour, a contact event — happens HERE,
		// with the substep loop closed.
		//
		// It cannot happen where it is asked for. WorldManager::loadScene() runs
		// killAllEntities() and PhysicsManager::destroyScene(); a script calling
		// it from update() is being run by ScriptSystem mid-iteration and
		// destroys the ScriptComponent whose AngelScript context is on the
		// stack. Even from a behaviour, the substep's PhysicsManager::update()
		// would then step a scene that had just been replaced.
		//
		// Before swapGameBuffers() below, so the frame that loads presents the
		// new scene rather than one more frame of the old one's HUD.
		if (m_worldManager.hasPendingSceneLoad())
			m_worldManager.runPendingSceneLoad();

		// Only swap the render buffer when logic actually produced new content
		if (logicUpdated)
		{
			m_renderManager.swapGameBuffers();
		}
		
		// Calculate interpolation alpha for smooth rendering.
		//
		// STILL NOT CONSUMED by anything. Since the accumulator now holds real
		// time, this is the fraction of a real 60Hz tick elapsed — the correct
		// factor to lerp render transforms by, whatever the time scale.
		// Wiring it up matters on high-refresh displays: at timescale 1.0 on a
		// 144Hz monitor the sim still produces only 60 distinct states/second,
		// so two frames in three re-present the previous one. Design notes,
		// traps and a suggested order in "To Do Lists/render_interpolation_plan.md".
		m_interpolationAlpha = static_cast<float>(m_accumulator / m_fixedTimeStep);
		
		// Restore variable frame time for UI updates and rendering
		m_deltaTime = variableDeltaMs;
		
		// Update UI with variable timestep (for smooth UI interactions)
		{
			FrameProfiler::Scope prof(FrameProfiler::UI);
			m_stateManager.updateUI(m_deltaTime);
		}

		// Cloth, once per RENDERED frame like updateUI: reconcile entity cloth,
		// step the editor preview, push positions into the meshes, debug lines
		// (overlay lines are consumed and cleared by this frame's draw()).
		{
			FrameProfiler::Scope prof(FrameProfiler::CLOTH_FRAME);
			ClothManager::get().frame(m_deltaTime, m_isGameMode);
		}

		// Render unconditionally.
		//
		// This used to skip draw() when VSync was on and no fixed step had run.
		// endScene()/SwapBuffers lives at the end of draw(), so skipping it removed
		// the only blocking call in the loop: a zero-step frame (see the accumulator
		// beat — m_fixedTimeStep vs. real frame time) let the loop free-run at kHz
		// for a full frame's worth of wall time, rebuilding the entire ImGui frame
		// thousands of times before the accumulator refilled. ImGui::Render() also
		// lives in draw(), so every one of those frames was begun and never ended.
		// That was the "mega-stutter then crash" whenever VSync was enabled.
		//
		// Re-presenting unchanged content is correct and cheap; with VSync on the
		// present IS the frame pacing.
		// Skeletal animation for migrated characters, ONCE PER RENDERED FRAME.
		//
		// Not in the fixed-step loop above: m_stateManager.update/
		// m_worldManager.update run 0, 1 or 2+ times per rendered frame, so a
		// pose evaluated there advances twice on some frames and not at all on
		// others - the same class of artifact as the ImGui strobe
		// (project_imgui_fixed_step_flicker).
		//
		// TIME-SCALED HERE, not by ITimer::setSpeed(). A node driven through
		// engine fork #6 (setExternalPose) no longer samples at getFrameNr(), so
		// Irrlicht's virtual timer never reaches it; its cursor advances on this
		// delta instead. m_deltaTime is back to real frame time at this point,
		// hence the explicit multiply - and everything NOT yet migrated keeps
		// riding setSpeed(), which is why both mechanisms have to agree.
		{
			FrameProfiler::Scope prof(FrameProfiler::ANIMATION);
			m_worldManager.updateAnimation(m_deltaTime * effectiveScale);
		}

		m_currentRenderTick = GetCounter();
		{
			FrameProfiler::Scope prof(FrameProfiler::DRAW);
			m_renderManager.draw(m_deltaTime);
		}
		m_renderTime = static_cast<irr::f32>(GetCounter() - m_currentRenderTick);
		FrameProfiler::endFrame(GetCounter() - m_currentTick);   // before any frame-limiter spin

		// Frame rate limiting (spin-wait using high-performance counter)
		int frameLimit = m_renderManager.Get()->getConfiguration().frameLimit;
		if (!m_renderManager.Get()->getConfiguration().vSync && frameLimit > 0)
		{
			double targetFrameTimeMs = 1000.0 / static_cast<double>(frameLimit);
			const double frameStartMs = m_currentTick;   // already double — no precision loss

			while ((GetCounter() - frameStartMs) < targetFrameTimeMs)
			{
				// Spin until target frame time reached
			}
		}
    }
}

Engine::StateManager::StateManager() : m_current(ESID_INVALID), m_next(ESID_INVALID), m_previous(ESID_INVALID), m_initNewState(false)
{
    m_states.push_back(std::make_unique<DebugState>(ESID_DEBUG));
    m_states.push_back(std::make_unique<IntroState>(ESID_INTRO));
    m_states.push_back(std::make_unique<MenuState>(ESID_MENU));
    m_states.push_back(std::make_unique<GameState>(ESID_GAME));
    m_states.push_back(std::make_unique<EndGameState>(ESID_ENDGAME));
    m_states.push_back(std::make_unique<EditorState>(ESID_EDITOR));
    m_states.push_back(std::make_unique<EditorGameState>(ESID_EDITORGAME));
}

Engine::StateManager::~StateManager()
{
    for (auto i = 0U; i < m_states.size(); i++) 
	{
        m_states[i]->destroy();
    }

    m_states.clear();
    std::vector<std::unique_ptr<EngineState>>().swap(m_states);
}

void Engine::StateManager::update(irr::f32 dt)
{
    if (m_current < ESID_INVALID) 
	{
        if (m_states[m_current]->hasInitialized()) 
		{
            m_states[m_current]->update(dt);
        }
    }
}

void Engine::StateManager::updateUI(irr::f32 dt)
{
    if (m_current < ESID_INVALID) 
	{
        if (m_states[m_current]->hasInitialized()) 
		{
            m_states[m_current]->updateUI(dt);
        }
    }
}

ENGINE_STATE_ID Engine::StateManager::setState(ENGINE_STATE_ID state, const std::string& args)
{
    if (state != ESID_INVALID)
	{
        if (m_states[state]->hasInitialized() &&
            static_cast<unsigned int>(state) != m_current)
        {
            destroyState(state);
        }

        m_initNewState = true;
		m_next = static_cast<unsigned int>(state);
		m_args = args;
    }

    return state;
}

ENGINE_STATE_ID Engine::StateManager::setStatePauseResume(ENGINE_STATE_ID state, const std::string& args)
{
    if (state != ESID_INVALID) 
	{
		if (!m_states[m_current]->hasInitialized())
		{
			spdlog::error("Current active state \'{0}\' is not initialized in StateManager::setStatePauseResume()", m_current);
			return ESID_INVALID;
		}
		if (!m_states[state]->hasInitialized())
		{
			spdlog::error("Next state \'{0}\' is not initialized in StateManager::setStatePauseResume()", static_cast<irr::u32>(state));
			return ESID_INVALID;
		}
    	
        m_states[m_current]->pause();
		m_states[m_current]->setPaused();

		m_states[state]->setPaused(false);
        m_states[state]->resume();

		m_current = static_cast<unsigned int>(state);

		m_args = args;
    }
	
    return state;
}

ENGINE_STATE_ID Engine::StateManager::initState(ENGINE_STATE_ID state, const std::string& args)
{
    if (state != ESID_INVALID) 
	{
        if (!m_states[state]->hasInitialized()) 
		{
            m_states[state]->init(args);
            m_states[state]->setInitialized();
        }
    }
    return state;
}

ENGINE_STATE_ID Engine::StateManager::destroyState(ENGINE_STATE_ID state)
{
    if (state != ESID_INVALID && m_states[state]->hasInitialized()) 
	{
    	if (m_states[state]->getID() == m_current)
    	{
			spdlog::error("StateManager: Cannot destroy currently active state");
			return state;
    	}
    	
        m_states[state]->setInitialized(false);
        m_states[state]->destroy();

		if (m_next == state)
		{
			m_next = ESID_INVALID;
		}
    	if (m_previous == state)
    	{
			m_previous = ESID_INVALID;
    	}
    }
    return state;
}

ENGINE_STATE_ID Engine::StateManager::pauseState(ENGINE_STATE_ID state)
{
    if (state != ESID_INVALID) 
	{
        m_states[state]->pause();
		m_states[state]->setPaused();
    }
    return state;
}

ENGINE_STATE_ID Engine::StateManager::resumeState(ENGINE_STATE_ID state)
{
    if (state != ESID_INVALID) 
	{
        m_states[state]->resume();
		m_states[state]->setPaused(false);
    }
    return state;
}

void Engine::StartCounter()
{
	LARGE_INTEGER li;
	if (!QueryPerformanceFrequency(&li))
		std::cout << "QueryPerformanceFrequency failed!\n";

	PCFreq = double(li.QuadPart) / 1000.0;

	QueryPerformanceCounter(&li);
	CounterStart = li.QuadPart;
}

double Engine::GetCounter()
{
	LARGE_INTEGER li;
	QueryPerformanceCounter(&li);
	return double(li.QuadPart - CounterStart) / PCFreq;
}

void Engine::clearScene()
{
	ParticleManager::Get()->clear();

	if (RenderManager::Get()->decals())
		RenderManager::Get()->decals()->clear();

	// Gibs are raw scene nodes owned by no entity, so killAllEntities() below
	// leaves them hanging in space across a scene load or a mode switch.
	if (GoreManager::Get())
		GoreManager::Get()->clearScene();

	// Fracture shards are raw nodes for the same reason, and need retiring for
	// the same reason.
	if (FractureManager::Get())
		FractureManager::Get()->clearScene();

	// Cloth instances own no scene nodes yet (Phase 0), but they belong to the
	// level being torn down, and from Phase 3 they hold PhysX actor pointers.
	ClothManager::get().clear();

	// Squads hold anax handles into the scene being torn down. They would prune
	// themselves as members stopped asking, but there is no reason to carry a
	// level's worth of them across a mode switch.
	AICoordinator::Get()->clear();

	// Ragdoll articulations live in the PhysX scene destroyed at the bottom of
	// this function, and hold handles to the entities killed just below.
	WorldManager::Get()->ragdollSystem()->clear();

	// Joints, rope nodes and the player-frozen list. Before the entities die,
	// while every joint's actors are still alive to release it against.
	ConstraintManager::get().clear();

	WorldManager::Get()->killAllEntities();

	// Rifles and dynamite dropped by dead NPCs: raw root nodes owned by no
	// entity, like gibs. After the entities die (a carrier dying in teardown
	// can still drop one), before the PhysX scene goes (their bodies are
	// released against it).
	HeldProp::clearDropped();

	// Lit sticks the player threw: same kind of raw node + PhysX body, same
	// ordering rule (before the scene they were added to goes).
	ThrownDynamite::clearAll();

	// Safety net: any viewmodel/LDR-effect registration still alive here points
	// at a node deleted with the scene — drop them before the next render pass.
	RenderManager::Get()->clearEffectNodeRegistrations();
	RenderManager::clearTriangleTextureCache();

	// Mode-switch safety: never carry bullet time or an active hit-stop across scenes
	m_timeScale = 1.0f;
	m_hitStopRemainingMs = 0.0f;

	WorldManager::Get()->clearCVars();

	// stopAllVoices, never soloud().stopAll(): the raw call also kills the world
	// reverb bus and nothing would restart it. This also resets underwater/reverb.
	SoundManager::Get()->sound()->stopAllVoices();

	PhysicsManager::Get()->destroyScene();
}