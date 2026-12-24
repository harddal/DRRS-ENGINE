#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <random>
#include <vector>

#include "Game/GameManager.h"
#include "Engine/Brush/BrushManager.h"
#include "Engine/Input/InputManager.h"
#include "Engine/Navigation/NavigationManager.h"
#include "Engine/Navigation/CrowdManager.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Prop/PropManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Script/ScriptManager.h"
#include "Engine/Sound/SoundManager.h"
#include "Engine/World/WorldManager.h"

#include "Engine/Resource/MaterialBuilder.h"

#include "EngineState.h"

#include "Engine/Interface/DebugConsole.h"
#include "Engine/Interface/GameConsole.h"

class Scene;

class Engine
{
protected:
    class StateManager
    {
    public:
        StateManager();
        ~StateManager();

        void update(irr::f32 dt);
        void updateUI(irr::f32 dt);

		std::string getStateInitArgs() { std::string temp = m_args; m_args = std::string(); return temp; }

		bool isNewState() { if (m_initNewState) { m_initNewState = false; return true; } return false; }
		
		void cycleNextState() { m_previous = m_current; m_current = m_next; m_next = ESID_INVALID; }

        ENGINE_STATE_ID current()  const { return static_cast<ENGINE_STATE_ID>(m_current);  }
		ENGINE_STATE_ID next()     const { return static_cast<ENGINE_STATE_ID>(m_next);     }
		ENGINE_STATE_ID previous() const { return static_cast<ENGINE_STATE_ID>(m_previous); }

        ENGINE_STATE_ID setState(ENGINE_STATE_ID state, const std::string& args = "");

    	// Both states must already be initialized
        ENGINE_STATE_ID setStatePauseResume(ENGINE_STATE_ID state, const std::string& args = "");

    	// Hard inits state, ignoring the queue
        ENGINE_STATE_ID initState(ENGINE_STATE_ID state, const std::string& args = "");
        ENGINE_STATE_ID destroyState(ENGINE_STATE_ID state);

        ENGINE_STATE_ID pauseState(ENGINE_STATE_ID state);
        ENGINE_STATE_ID resumeState(ENGINE_STATE_ID state);

        std::vector<std::unique_ptr<EngineState>> m_states;

        irr::u32 m_current, m_next, m_previous;

		bool m_initNewState;

		std::string m_args;
    };

	class RNG
	{
	public:
		RNG() : m_device()
		{
			std::generate_n(m_seed.data(), m_seed.size(), std::ref(m_device));
			m_sequence.generate(std::begin(m_seed), std::end(m_seed));
			m_mt19937.seed(m_sequence);
		}

		// Get a random integer from inclusive begin to end
		int getInt(int begin, int end)
		{
			std::uniform_int_distribution<int> number(begin, end);

			return number(m_mt19937);
		}

		// Get a random unsigned integer from inclusive begin to end
		unsigned int getIntUnsigned(unsigned int begin, unsigned int end)
		{
			std::uniform_int_distribution<unsigned int> number(begin, end);

			return number(m_mt19937);
		}

		// Get a random float from inclusive begin to end
		float getFloat(float begin, float end)
		{
			std::uniform_real_distribution<float> number(begin, end);

			return number(m_mt19937);
		}

		// Get a random double from inclusive begin to end
		double getDouble(double begin, double end)
		{
			std::uniform_real_distribution<double> number(begin, end);

			return number(m_mt19937);
		}

	private:
		std::mt19937 m_mt19937;
		std::random_device m_device;
		std::array<unsigned int, std::mt19937::state_size> m_seed;
		std::seed_seq m_sequence;

	};

public:
    Engine& operator =(const Engine&) = delete;

    Engine(const std::string& name = std::string(), const std::string& args = std::string());
    ~Engine();

	static void destroy() {
		delete s_Instance;
		s_Instance = nullptr;
	}

	void init();
	
    void update();

	// Unconditional shutdown — the run loop ends after the current frame.
	void exit() { m_exit = true; }

	// ------------------------------------------------------------------
	// Quit requests
	//
	// Everything the *user* can trigger (title-bar X, ALT+F4, File > Quit)
	// goes through requestQuit() rather than exit(), so a front-end can
	// interpose. The handler returns true to let the quit proceed, or false to
	// veto it — in which case the handler owns the follow-up (e.g. the editor
	// raises a "save changes?" modal and calls exit() once it is answered).
	//
	// With no handler installed (the shipping game) a quit request just quits.
	// ------------------------------------------------------------------
	void setQuitRequestHandler(std::function<bool()> handler) { m_quitRequestHandler = std::move(handler); }

	void requestQuit()
	{
		if (!m_quitRequestHandler || m_quitRequestHandler())
			m_exit = true;
	}

	std::string getCmdLineArgs() { return m_cmdLineArgs; }
	
	double GetCounter();

    irr::u32 getCurrentTime() const { return static_cast<irr::u32>(m_simulationTime); }
    irr::f32 getDeltaTime() const { return m_deltaTime; }

	// ------------------------------------------------------------------
	// Time scale — scales the SIZE of each fixed step, not how often we step,
	// slowing the whole simulation coherently (logic, PhysX, particles,
	// getCurrentTime()) while rendering, input sampling and audio run at real
	// time. The loop still takes ~60 steps per real second at every scale, so
	// every rendered frame gets a fresh world state and slow motion is smooth
	// rather than juddery. Above 1.0 the step is split into substeps so no
	// single step ever exceeds the 16.67ms baseline (see Engine::update).
	//
	// setTimeScale : persistent world speed (bullet time). Clamped to
	//                [0.1, 2.0] — a persistent scale of 0 would freeze the
	//                world with no way to act your way out of it.
	// requestHitStop : temporary near-freeze layered on top; effective scale
	//                is min(hitStopScale, timeScale) while active. Counts
	//                down on the REAL clock, so it always recovers even at
	//                scale ~0. Extends (never shortens) an active stop.
	// ------------------------------------------------------------------
	void setTimeScale(float scale)
	{
		m_timeScale = scale < 0.1f ? 0.1f : (scale > 2.0f ? 2.0f : scale);
	}
	float getTimeScale() const { return m_timeScale; }

	void requestHitStop(float durationMs, float scale = 0.05f)
	{
		if (durationMs > m_hitStopRemainingMs)
			m_hitStopRemainingMs = durationMs;
		m_hitStopScale = scale;
	}

    bool isGameMode() const { return m_isGameMode; }
    void setGameMode(bool mode = true) { m_isGameMode = mode; }

	bool isEditorMode() const { return m_isEditorMode; }
	void setEditorMode(bool mode = true) { m_isEditorMode = mode; }

	bool isDebugConsoleVisible() const { return m_drawConsole; }

	// The one console instance. Game mode drives it from update() (tilde +
	// m_drawConsole); the editor drives the same object from
	// EditorInterface::draw_window_console(), so both modes share one command
	// table, one scrollback and one history.
	GameConsole& gameConsole() { return m_gameConsole; }

	bool isDefaultStatsDrawingEnabled() const { return m_EnableDefaultStatsDrawing; }
	bool isDebugConsoleEnabled() const { return m_EnableDebugConsole; }
	bool isGameDebugFeaturesEnabled() const { return m_EnableGameDebugFeatures; }
	void setDefaultStatsDrawingEnabled(bool enabled = true) { m_EnableDefaultStatsDrawing = enabled; }
	void setDebugConsoleEnabled(bool enabled = true) { m_EnableDebugConsole = enabled; }
	void setGameDebugFeaturesEnabled(bool enabled = true) { m_EnableGameDebugFeatures = enabled; }

    StateManager*      stateManager()      { return &m_stateManager; }
    NavigationManager* navigationManager() { return &m_navigationManager; }
    CrowdManager*      crowdManager()      { return &m_crowdManager; }
	RNG*		       rng()               { return &m_rng; }

    const MaterialBuilder& getMaterialBuilder() { return m_materialBuilder; }

	irr::f32 getPhysicsTime() { return m_physicsTime; }
	irr::f32 getRenderTime() { return m_renderTime; }

	// The loaded level. openScene() tears down whatever is loaded and starts an
	// empty one; closeScene() leaves none, and is safe to call when there is none.
	void openScene();
	void closeScene();
	bool hasScene() const { return m_scene != nullptr; }

    static Engine* Get() { return s_Instance; }

protected:
	void StartCounter();

private:
    static Engine* s_Instance;
	
    MaterialBuilder m_materialBuilder;

    bool
		m_exit, m_isGameMode, m_isEditorMode, m_drawConsole,
		m_EnableDefaultStatsDrawing, m_EnableDebugConsole, m_EnableGameDebugFeatures;

	std::function<bool()> m_quitRequestHandler;

	double PCFreq = 0.0;
	__int64 CounterStart = 0;

	// Absolute timestamps, in milliseconds since process start. These MUST be
	// double: GetCounter() returns double, and a 32-bit float only has a 24-bit
	// mantissa, so an absolute ms value quantizes as uptime grows (0.0625ms at
	// 10 minutes, 0.25ms at 35 minutes). frameTime is a difference of two of
	// these, so that quantization landed straight in the accumulator below and
	// showed up as frame-time jitter that got worse the longer the game ran.
	double m_currentTick = 0.0, m_lastTick = 0.0;

	irr::f32 m_deltaTime;                        // Frame DURATION in ms — float is fine

	// Fixed timestep variables (Gaffer on Games approach)
	const double m_fixedTimeStep = 1.0 / 60.0;   // exactly 60Hz. Was 0.01667 (= 59.988Hz),
	                                             // which beat against the real frame rate and
	                                             // produced periodic 0-step / 2-step frames.
	double m_accumulator = 0.0;                  // Time accumulator for fixed updates
	float m_interpolationAlpha = 0.0f;           // Render interpolation (0-1) — NOT YET CONSUMED.
	                                             // Plan: "To Do Lists/render_interpolation_plan.md"
	const double m_maxFrameTime = 0.25;          // Spiral of death protection (250ms max)
	double m_simulationTime = 0.0;               // Actual simulation time in milliseconds (increments each fixed step)

	// Time scale state (see setTimeScale/requestHitStop)
	float m_timeScale = 1.0f;                    // Persistent world speed (bullet time)
	float m_hitStopRemainingMs = 0.0f;           // Real-time countdown of the active hit-stop
	float m_hitStopScale = 0.05f;                // Scale used while a hit-stop is active
	float m_appliedTimerSpeed = 1.0f;            // Last value pushed to Irrlicht's virtual timer.
	                                             // Guards against re-rebasing it every frame — see
	                                             // the setSpeed() comment in Engine::update().

	// Same rule as above: the *Tick members hold absolute times (double), the
	// *Time members hold durations (float is fine, and the getters return f32).
	double m_currentPhysicsTick = 0.0; irr::f32 m_physicsTime = 0.0f;
	double m_currentRenderTick  = 0.0; irr::f32 m_renderTime  = 0.0f;

    std::string m_cmdLineArgs;

	GameManager m_gameManager;
    InputManager m_inputManager;
    RenderManager m_renderManager;
    PhysicsManager m_physicsManager;
    SoundManager m_soundManager;
    ScriptManager m_scriptManager;
	WorldManager m_worldManager;
    ParticleManager m_particleManager;
    PropManager m_propManager;
    BrushManager m_brushManager;
    NavigationManager m_navigationManager;

    // AFTER NavigationManager on purpose. Members destruct in reverse declaration
    // order, so the crowd is released before ~NavigationManager runs
    // destroyNavMesh() -- which calls CrowdManager::Get(), and gets a null
    // s_Instance by then. Declared the other way round it would be a
    // use-after-free at shutdown.
    CrowdManager      m_crowdManager;

	RNG m_rng;

    DebugConsole m_debugConsole; // stats overlay only — console UI replaced by GameConsole
    GameConsole  m_gameConsole;

    // AFTER every manager, so a level still open at exit is torn down while
    // PhysX and Irrlicht are alive. BEFORE the states, whose destroy() calls
    // closeScene().
    std::unique_ptr<Scene> m_scene;

    StateManager m_stateManager;
};
