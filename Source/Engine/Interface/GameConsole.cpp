#include "Engine/Interface/GameConsole.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sstream>

#include "Engine/Brush/BrushGeometry.h"
#include "Engine/Engine.h"
#include "Engine/Navigation/CrowdManager.h"
#include "Engine/Physics/Buoyancy.h"
#include "Engine/Physics/CharacterInteraction.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Script/ScriptManager.h"
#include "Engine/Sound/ReverbPresets.h"
#include "Engine/Sound/SoundManager.h"
#include "Editor/ImGuiLogSink.h"

#include "Game/AI/AICoordinator.h"
#include "Game/Components.h"
#include "Game/Components/RagdollHitFromDamage.h"
#include "Game/Player/PlayerController.h"
#include "Game/Player/Weapon/WaterBallistics.h"
#include "Game/Player/Weapon/Weapon_GravityGun.h"
#include "Game/Player/Weapon/Weapon_ToolGun.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Game/Player/Weapon/WeaponEffects.h"
#include "Game/Gore/FractureManager.h"
#include "Game/Gore/FractureGeometry.h"
#include "Game/Gore/GoreManager.h"
#include "Game/Skill/SkillSystem.h"
#include "Game/ConstraintTests.h"

#include "angelscript.h"
#include "angelscript/sdk/add_on/scripthelper/scripthelper.h"

// Line colors
static const ImVec4 kColEcho    (0.55f, 0.55f, 0.55f, 1.0f); // "]command" echo
static const ImVec4 kColOutput  (0.90f, 0.90f, 0.90f, 1.0f); // command output
static const ImVec4 kColWarn    (1.00f, 0.85f, 0.30f, 1.0f); // spdlog warn
static const ImVec4 kColError   (1.00f, 0.35f, 0.35f, 1.0f); // spdlog err / script errors
static const ImVec4 kColLogDim  (0.50f, 0.58f, 0.65f, 1.0f); // spdlog info/debug/trace
static const ImVec4 kColCVar    (0.40f, 0.85f, 0.90f, 1.0f); // cvar prints
static const ImVec4 kColAccent  (0.35f, 0.55f, 0.95f, 1.0f); // bottom edge / prompt

// The entity under the crosshair, by the same triangle-selector raycast the
// hitscan weapons use (so an NPC is found by its bounding box, as a bullet
// would find it). Aims along camera -> target rather than the camera's Euler
// rotation, which is not the view direction on every camera. Returns an invalid
// entity, and fills 'ray' with the hit, as far as it got.
static anax::Entity pickEntityUnderCrosshair(RaycastResultData& ray, irr::core::vector3df& dir)
{
	auto* cam = RenderManager::Get()->sceneManager()->getActiveCamera();
	if (!cam)
		return anax::Entity();

	const irr::core::vector3df start = cam->getAbsolutePosition();
	dir = cam->getTarget() - start;
	if (dir.getLengthSQ() < 1e-8f)
		dir = Math::GetDirectionVector(cam->getRotation(), true);
	dir.normalize();

	ray = RenderManager::Get()->raycastWorldPosition(start, start + dir * 500.0f, true);
	if (!ray.hit || !ray.node)
		return anax::Entity();

	return WorldManager::Get()->managerSystem()->getEntityByID(ray.node->getID());
}

static std::string trim(const std::string& s)
{
	size_t a = s.find_first_not_of(" \t\r\n");
	if (a == std::string::npos) return std::string();
	size_t b = s.find_last_not_of(" \t\r\n");
	return s.substr(a, b - a + 1);
}

// Typed or pasted text headed for the input line by a route that skips the
// InputText's own char filter (typing redirected from the scrollback, the
// right-click Paste). Same rules: printable only, and never the toggle key.
static bool acceptInputChar(unsigned int c)
{
	return c >= 32 && c != 127 && c != '`' && c != '~';
}

static void appendUtf8(std::string& out, unsigned int c)
{
	if (c < 0x80)
		out += static_cast<char>(c);
	else if (c < 0x800)
	{
		out += static_cast<char>(0xC0 | (c >> 6));
		out += static_cast<char>(0x80 | (c & 0x3F));
	}
	else if (c < 0x10000)
	{
		out += static_cast<char>(0xE0 | (c >> 12));
		out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (c & 0x3F));
	}
	else
	{
		out += static_cast<char>(0xF0 | (c >> 18));
		out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
		out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
		out += static_cast<char>(0x80 | (c & 0x3F));
	}
}

GameConsole::GameConsole()
{
	// Selection is stored by Line::id, not deque index: the scrollback is a
	// bounded deque, so every line pushed past k_maxLines shifts every index
	// down by one and an index-keyed selection would crawl up the screen.
	m_selection.UserData = this;
	m_selection.AdapterIndexToStorageId = [](ImGuiSelectionBasicStorage* self, int idx)
	{
		return static_cast<GameConsole*>(self->UserData)->m_lines[idx].id;
	};

	clearInputBuffer();
	registerBuiltins();
}

GameConsole::~GameConsole()
{
	if (m_scriptCtx)
	{
		m_scriptCtx->Release();
		m_scriptCtx = nullptr;
	}
}

void GameConsole::setOpen(bool open)
{
	if (open && !m_open)
	{
		m_focusInput = true;
		m_scrollToBottom = true;
		m_selection.Clear();
		m_typedAhead.clear();
	}
	m_open = open;
}

void GameConsole::clearInputBuffer()
{
	std::fill(m_inputBuffer, m_inputBuffer + sizeof m_inputBuffer, '\0');
}

void GameConsole::printLine(const ImVec4& color, const std::string& text)
{
	// One row per line of text. Script errors and some log entries carry
	// embedded newlines; split here so every row is one text line tall (the
	// list clipper needs uniform rows) and selects/copies as its own line.
	size_t start = 0;
	for (;;)
	{
		const size_t end = text.find('\n', start);
		std::string row = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
		if (!row.empty() && row.back() == '\r')
			row.pop_back();

		while (m_lines.size() >= k_maxLines)
		{
			m_selection.SetItemSelected(m_lines.front().id, false);
			m_lines.pop_front();
		}
		m_lines.push_back({ color, std::move(row), m_nextLineId++ });

		if (end == std::string::npos)
			break;
		start = end + 1;
	}
}

void GameConsole::copyLines(bool selectedOnly)
{
	std::string out;
	for (const auto& line : m_lines)
	{
		if (selectedOnly && !m_selection.Contains(line.id))
			continue;
		out += line.text;
		out += '\n';
	}

	if (!out.empty())
		ImGui::SetClipboardText(out.c_str());
}

void GameConsole::print(const std::string& text)
{
	printLine(kColOutput, text);
}

void GameConsole::registerCommand(const std::string& name, const std::string& help,
	std::function<void(const std::vector<std::string>&, const std::string&)> handler)
{
	m_commands[name] = { help, std::move(handler) };
}

// --- Engine log mirroring ----------------------------------------------------

void GameConsole::drainEngineLog()
{
	std::vector<ImGuiLogEntry> fresh;
	m_logSeq = ImGuiLogSink::instance()->entriesSince(m_logSeq, fresh);

	for (auto& entry : fresh)
	{
		// The spdlog formatter appends a newline — strip it
		std::string text = entry.text;
		while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
			text.pop_back();

		ImVec4 color = kColLogDim;
		if (entry.level == spdlog::level::warn)
			color = kColWarn;
		else if (entry.level >= spdlog::level::err)
			color = kColError;

		printLine(color, text);
	}
}

// --- Command execution ---------------------------------------------------------

void GameConsole::executeCommand(const std::string& rawLine)
{
	std::string line = trim(rawLine);
	if (line.empty())
		return;

	printLine(kColEcho, "]" + line);
	m_scrollToBottom = true;

	// Session history (skip consecutive duplicates)
	if (m_history.empty() || m_history.back() != line)
		m_history.push_back(line);
	m_historyPos = -1;

	// Script shorthand: >engine::setTimeScale(0.5);
	if (line[0] == '>')
	{
		runScript(trim(line.substr(1)));
		return;
	}

	// Split into tokens; also keep the raw remainder after the command name
	std::istringstream buffer(line);
	std::vector<std::string> tokens((std::istream_iterator<std::string>(buffer)),
	                                 std::istream_iterator<std::string>());
	if (tokens.empty())
		return;

	const std::string& cmd = tokens[0];
	std::vector<std::string> args(tokens.begin() + 1, tokens.end());

	std::string rawArgs;
	{
		size_t afterCmd = line.find_first_of(" \t");
		if (afterCmd != std::string::npos)
			rawArgs = trim(line.substr(afterCmd));
	}

	auto it = m_commands.find(cmd);
	if (it != m_commands.end())
	{
		it->second.handler(args, rawArgs);
		return;
	}

	// CVar fallback (Quake semantics): bare name prints, "name value" sets
	if (WorldManager::Get()->getCVarExists(cmd))
	{
		if (!rawArgs.empty())
		{
			WorldManager::Get()->setCVar(cmd, rawArgs);
			printLine(kColCVar, "\"" + cmd + "\" set to \"" + rawArgs + "\"");
		}
		else
		{
			printLine(kColCVar, "\"" + cmd + "\" is: \"" + WorldManager::Get()->getCVarValue(cmd) + "\"");
		}
		return;
	}

	printLine(kColError, "Unknown command \"" + cmd + "\"");
}

// --- AngelScript execution ------------------------------------------------------

void GameConsole::runScript(const std::string& code)
{
	if (code.empty())
		return;

	if (!ScriptManager::Get() || !ScriptManager::Get()->getEngine())
	{
		printLine(kColError, "Script engine not available");
		return;
	}

	asIScriptEngine* engine = ScriptManager::Get()->getEngine();

	if (!m_scriptCtx)
		m_scriptCtx = engine->CreateContext();

	// Compile errors go through the engine's message callback -> spdlog ->
	// ImGuiLogSink -> mirrored into this scrollback in red on the next draw.
	int r = ExecuteString(engine, code.c_str(), nullptr, m_scriptCtx);

	if (r == asEXECUTION_EXCEPTION)
	{
		printLine(kColError, std::string("Script exception: ") + m_scriptCtx->GetExceptionString()
			+ " (line " + std::to_string(m_scriptCtx->GetExceptionLineNumber()) + ")");
	}
	else if (r < 0)
	{
		printLine(kColError, "Script compile error");
	}
}

// --- Built-in commands ------------------------------------------------------------

void GameConsole::registerBuiltins()
{
	registerCommand("help", "list all commands",
		[this](const std::vector<std::string>&, const std::string&)
	{
		for (auto& pair : m_commands)
			print("  " + pair.first + " - " + pair.second.help);
		print("Any registered cvar: <name> prints, <name> <value> sets");
		print("AngelScript: script <code>, or prefix a line with >");
	});
	m_commands["cmdlist"] = m_commands["help"];

	registerCommand("clear", "clear the scrollback",
		[this](const std::vector<std::string>&, const std::string&)
	{
		m_lines.clear();
		m_selection.Clear();
	});
	m_commands["cls"] = m_commands["clear"];

	registerCommand("echo", "print text",
		[this](const std::vector<std::string>&, const std::string& raw)
	{
		print(raw);
	});

	registerCommand("quit", "exit the game",
		[](const std::vector<std::string>&, const std::string&)
	{
		Engine::Get()->exit();
	});

	registerCommand("cvarlist", "list all cvars",
		[this](const std::vector<std::string>&, const std::string&)
	{
		const auto& cvars = WorldManager::Get()->getCVars();
		if (cvars.empty())
		{
			print("no cvars set");
			return;
		}
		for (const auto& cvar : cvars)
			printLine(kColCVar, "  " + cvar.name + " = \"" + cvar.value + "\"");
	});

	registerCommand("timescale", "[0.1-2.0] set world speed (bullet time); no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Engine::Get()->setTimeScale(static_cast<float>(atof(args[0].c_str())));
		print("Time scale: " + std::to_string(Engine::Get()->getTimeScale()));
	});

	registerCommand("hitstop", "<ms> freeze the world briefly (real-time recovery)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (args.empty())
		{
			printLine(kColError, "usage: hitstop <ms>");
			return;
		}
		Engine::Get()->requestHitStop(static_cast<float>(atof(args[0].c_str())));
	});

	// --- Water ballistics ---------------------------------------------------
	// Both depths are world units of water a shot crosses before it is spent;
	// damage falls off linearly to zero over that distance. ZERO is the off
	// switch -- water then charges nothing and stops nothing, though shots still
	// pass through it and still splash.
	registerCommand("water_penetration", "<units> how far a BULLET carries through water; 0 = no falloff",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WaterBallistics::setPenetrationDepth(static_cast<float>(atof(args[0].c_str())));

		print("water_penetration: " + std::to_string(WaterBallistics::penetrationDepth()) + " units");
	});

	registerCommand("water_projectile_penetration", "<units> how far a PROJECTILE carries through water; 0 = no falloff",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WaterBallistics::setProjectilePenetrationDepth(static_cast<float>(atof(args[0].c_str())));

		print("water_projectile_penetration: " +
		      std::to_string(WaterBallistics::projectilePenetrationDepth()) + " units");
	});

	// The "is the falloff even running" switch. Prints, per shot, how much water
	// was crossed and what it cost. Reach for this before retuning the depths:
	// a shot that crosses MORE than the depth is absorbed and reported as a
	// MISS, so in a pool deeper than the setting every shot into the water looks
	// identical (nothing happens) at ANY depth. Only a target within
	// 'water_penetration' units of the surface shows partial damage at all.
	registerCommand("water_debug", "[0|1] log water crossing and damage scale; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WaterBallistics::setDebugEnabled(atoi(args[0].c_str()) != 0);

		print(std::string("water_debug: ") + (WaterBallistics::debugEnabled() ? "on" : "off"));
	});

	// --- Underwater bubble trails ----------------------------------------------
	// The trail every shot (and projectile wake) leaves through water. Spacing is
	// at density 1.0; weapons scale it through underwaterBubbleDensity(), and no
	// trail ever exceeds its per-trail cap however small the spacing is set.
	registerCommand("water_bubbles", "[0|1] bubble trails along shots underwater; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WaterBallistics::setBubblesEnabled(atoi(args[0].c_str()) != 0);

		print(std::string("water_bubbles: ") + (WaterBallistics::bubblesEnabled() ? "on" : "off"));
	});

	registerCommand("water_bubble_spacing", "<units> distance between trail bubbles at density 1; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WaterBallistics::setBubbleSpacing(static_cast<float>(atof(args[0].c_str())));

		print("water_bubble_spacing: " + std::to_string(WaterBallistics::bubbleSpacing()) + " units");
	});

	// --- Gib gate ---------------------------------------------------------------
	// Fractions of the target's health pool that ONE hit (a shotgun volley
	// counts as one) must reach. Never the running total. Session-only: they
	// reset to GoreManager's defaults on restart.
	auto goreRatioCommand = [this](const char* name, const char* help, float GoreManager::* field)
	{
		registerCommand(name, help,
			[this, name, field](const std::vector<std::string>& args, const std::string&)
		{
			GoreManager* gore = GoreManager::Get();
			if (!gore)
			{
				printLine(kColError, std::string(name) + ": gore is not running");
				return;
			}

			if (!args.empty())
				gore->*field = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));

			print(std::string(name) + ": " + std::to_string(gore->*field) + " x health");
		});
	};

	goreRatioCommand("gore_gib_ratio",
		"<ratio> one hit must deal this x the target's health to gib it (default 0.8); no arg prints",
		&GoreManager::gibRatio);
	goreRatioCommand("gore_gib_explosive_ratio",
		"<ratio> gib threshold when the hit was a blast (default 0.5); no arg prints",
		&GoreManager::gibExplosiveRatio);
	goreRatioCommand("gore_messy_ratio",
		"<ratio> one hit at this x health kills messily, throwing partial gibs (default 0.5); no arg prints",
		&GoreManager::messyRatio);
	goreRatioCommand("gore_messy_explosive_ratio",
		"<ratio> messy-kill threshold when the hit was a blast (default 0.3); no arg prints",
		&GoreManager::messyExplosiveRatio);

	registerCommand("gore_debug", "[0|1] log each kill/corpse hit's burst damage, gib threshold and tier; no arg toggles",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		GoreManager* gore = GoreManager::Get();
		if (!gore)
		{
			printLine(kColError, "gore_debug: gore is not running");
			return;
		}

		gore->debugLog = args.empty() ? !gore->debugLog : (atoi(args[0].c_str()) != 0);
		print(std::string("gore_debug: ") + (gore->debugLog ? "on" : "off"));
	});

	// --- Underwater shell casings ---------------------------------------------
	// Global across every weapon's casings; only applied while a casing is inside
	// a water volume. Sink speed is 9.81 * gravity / drag, so shell_water_gravity 1
	// + shell_water_drag 0 is the old (dry) behaviour underwater.
	registerCommand("shell_water_gravity", "<scale> casing gravity multiplier underwater; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WeaponEffects::setShellWaterGravityScale(static_cast<float>(atof(args[0].c_str())));

		print("shell_water_gravity: " + std::to_string(WeaponEffects::shellWaterGravityScale()));
	});

	registerCommand("shell_water_drag", "<per-second> casing velocity drag underwater; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WeaponEffects::setShellWaterDrag(static_cast<float>(atof(args[0].c_str())));

		print("shell_water_drag: " + std::to_string(WeaponEffects::shellWaterDrag()) + " /s");
	});

	registerCommand("shell_water_spin_drag", "<per-second> casing tumble drag underwater; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WeaponEffects::setShellWaterAngularDrag(static_cast<float>(atof(args[0].c_str())));

		print("shell_water_spin_drag: " + std::to_string(WeaponEffects::shellWaterAngularDrag()) + " /s");
	});

	// --- PhysX buoyancy ----------------------------------------------------------
	// Global across every water zone. Density is in PhysicsComponent::density
	// units: a body floats when its density is below this, riding with
	// density / water density of itself under. See Engine/Physics/Buoyancy.h.
	registerCommand("phys_water_density", "<density> water density for PhysX buoyancy; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Buoyancy::setWaterDensity(static_cast<float>(atof(args[0].c_str())));

		print("phys_water_density: " + std::to_string(Buoyancy::waterDensity()));
	});

	registerCommand("phys_water_drag", "<per-second> PhysX body drag in water, all axes; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Buoyancy::setLinearDrag(static_cast<float>(atof(args[0].c_str())));

		print("phys_water_drag: " + std::to_string(Buoyancy::linearDrag()) + " /s");
	});

	registerCommand("phys_water_heave_drag", "<per-second> extra vertical drag that settles bobbing; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Buoyancy::setHeaveDrag(static_cast<float>(atof(args[0].c_str())));

		print("phys_water_heave_drag: " + std::to_string(Buoyancy::heaveDrag()) + " /s");
	});

	registerCommand("phys_water_spin_drag", "<per-second> PhysX body spin drag in water; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Buoyancy::setAngularDrag(static_cast<float>(atof(args[0].c_str())));

		print("phys_water_spin_drag: " + std::to_string(Buoyancy::angularDrag()) + " /s");
	});

	// Physics-only swell: the water mesh is flat, so keep the height to a few
	// centimetres or floaters visibly rise and sink through a still surface.
	registerCommand("phys_water_wave_height", "<units> main swell wave height, 0 = off; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Buoyancy::setWaveHeight(static_cast<float>(atof(args[0].c_str())));

		print("phys_water_wave_height: " + std::to_string(Buoyancy::waveHeight()) + " units");
	});

	registerCommand("phys_water_wave_length", "<units> main swell wavelength; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Buoyancy::setWaveLength(static_cast<float>(atof(args[0].c_str())));

		print("phys_water_wave_length: " + std::to_string(Buoyancy::waveLength()) + " units");
	});

	registerCommand("phys_water_wave_speed", "<units/sec> main swell travel speed; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Buoyancy::setWaveSpeed(static_cast<float>(atof(args[0].c_str())));

		print("phys_water_wave_speed: " + std::to_string(Buoyancy::waveSpeed()) + " units/s");
	});

	registerCommand("phys_water_drift", "<units/sec> wandering surface drift speed, 0 = off; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Buoyancy::setDriftSpeed(static_cast<float>(atof(args[0].c_str())));

		print("phys_water_drift: " + std::to_string(Buoyancy::driftSpeed()) + " units/s");
	});

	registerCommand("phys_water_splash_speed", "<units/sec> slowest entry that splashes; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Buoyancy::setSplashSpeed(static_cast<float>(atof(args[0].c_str())));

		print("phys_water_splash_speed: " + std::to_string(Buoyancy::splashSpeed()) + " units/s");
	});

	// --- Player vs PhysX props -----------------------------------------------------
	// Player mass = density x standing capsule volume, in the same units as prop
	// and water density: a float holds the player when
	// (water density - prop density) x prop volume >= player mass.
	// See Engine/Physics/CharacterInteraction.h.
	registerCommand("phys_player_density", "<density> player density for pushing/weighing props; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			CharacterInteraction::setPlayerDensity(static_cast<float>(atof(args[0].c_str())));

		print("phys_player_density: " + std::to_string(CharacterInteraction::playerDensity()));
	});

	registerCommand("phys_player_push", "<multiple of weight> hardest shove the player gives a prop, 0 = off; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			CharacterInteraction::setPushStrength(static_cast<float>(atof(args[0].c_str())));

		print("phys_player_push: " + std::to_string(CharacterInteraction::pushStrength()) + " x weight");
	});

	registerCommand("phys_player_push_spin", "<0..1> how much an off-centre push twists a prop, 0 = straight; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			CharacterInteraction::setPushSpin(static_cast<float>(atof(args[0].c_str())));

		print("phys_player_push_spin: " + std::to_string(CharacterInteraction::pushSpin()));
	});

	// Small AND light props are debris: walked through and kicked aside, never
	// stood on or pushed like a crate.
	registerCommand("phys_player_debris_size", "<units> longest side of a prop the player walks through, 0 = off; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			CharacterInteraction::setDebrisSize(static_cast<float>(atof(args[0].c_str())));

		print("phys_player_debris_size: " + std::to_string(CharacterInteraction::debrisSize()) + " units");
	});

	registerCommand("phys_player_debris_mass", "<mass> heaviest prop the player walks through (player ~1.2); no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			CharacterInteraction::setDebrisMass(static_cast<float>(atof(args[0].c_str())));

		print("phys_player_debris_mass: " + std::to_string(CharacterInteraction::debrisMass()));
	});

	registerCommand("phys_player_weight", "<scale> player weight on props stood on, 0 = weightless; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			CharacterInteraction::setWeightScale(static_cast<float>(atof(args[0].c_str())));

		print("phys_player_weight: " + std::to_string(CharacterInteraction::weightScale()));
	});

	// --- Ragdolls (Engine/World/Systems/RagdollSystem.h) ------------------------
	registerCommand("ragdoll", "[0|1] death ragdolls; 0 = every NPC plays its die clip. No arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			RagdollSystem::enabled = atoi(args[0].c_str()) != 0;

		auto* rs = WorldManager::Get()->ragdollSystem();
		print(std::string("ragdoll: ") + (RagdollSystem::enabled ? "1" : "0") +
			"  (" + std::to_string(rs->activeCount()) + " active, " +
			std::to_string(rs->frozenCount()) + " frozen)");
	});

	registerCommand("ragdoll_debug", "[0|1] draw ragdoll capsules and joint frames (red parent, green child)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		RagdollSystem::debugDraw = args.empty() ? !RagdollSystem::debugDraw : (atoi(args[0].c_str()) != 0);
		print(std::string("ragdoll_debug: ") + (RagdollSystem::debugDraw ? "1" : "0"));
	});

	registerCommand("ragdoll_test", "[impulse] kill whatever is under the crosshair with a shot along the view and ragdoll it; a corpse is pushed",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		RaycastResultData ray;
		irr::core::vector3df dir;
		anax::Entity e = pickEntityUnderCrosshair(ray, dir);

		if (!e.isValid() || !e.hasComponent<DescriptorComponent>() || !e.hasComponent<DamageReceiverComponent>())
		{
			printLine(kColError, "ragdoll_test: nothing damageable under the crosshair");
			return;
		}

		auto& desc = e.getComponent<DescriptorComponent>();
		auto& drc  = e.getComponent<DamageReceiverComponent>();

		// Exactly enough to kill: a bigger hit could reach GoreManager's gib
		// threshold, and the body would be removed instead of ragdolled.
		const int remaining = std::max(1, drc.threshold - drc.damageReceived);

		WorldManager::Get()->gameplaySystem()->damageEntity(desc.id, static_cast<unsigned int>(remaining),
			DAMAGE_TYPE::DEFAULT, DamageContext::fromImpact(ray.point, ray.normal, dir));

		// The ragdoll is thrown by lastHitAmount x ragdoll_impulse; set the latch
		// so it comes out at the impulse asked for.
		if (!args.empty() && RagdollSystem::hitImpulseScale > 1e-4f)
			drc.lastHitAmount = static_cast<float>(atof(args[0].c_str())) / RagdollSystem::hitImpulseScale;

		// Go limp NOW rather than waiting for a behaviour's handleDeath - which
		// a monster test prop does not have. An NPC's own death call a step
		// later finds the ragdoll already active and only marks itself limp.
		if (!drc.gibbed)
		{
			const RagdollHit hit = ragdollHitFromDamage(drc.lastHit, drc.lastHitAmount);
			if (!WorldManager::Get()->ragdollSystem()->activate(e, hit.valid ? &hit : nullptr))
				printLine(kColWarn, "ragdoll_test: no ragdoll for this entity (profile? 'ragdoll 0'?) - see the log");
		}

		print("ragdoll_test: entity " + std::to_string(desc.id) + " hit for " + std::to_string(remaining) +
			", impulse " + std::to_string(drc.lastHitAmount * RagdollSystem::hitImpulseScale));
	});

	registerCommand("ragdoll_roundtrip", "transform round-trip test on the NPC under the crosshair (must read ~0)",
		[this](const std::vector<std::string>&, const std::string&)
	{
		RaycastResultData ray;
		irr::core::vector3df dir;
		anax::Entity e = pickEntityUnderCrosshair(ray, dir);

		if (!e.isValid())
		{
			printLine(kColError, "ragdoll_roundtrip: nothing under the crosshair");
			return;
		}

		std::stringstream report(WorldManager::Get()->ragdollSystem()->roundtrip(e));
		std::string line;
		while (std::getline(report, line))
			print(line);
	});

	registerCommand("ragdoll_reload", "re-read every .ragdoll profile (live ragdolls are frozen first)",
		[this](const std::vector<std::string>&, const std::string&)
	{
		WorldManager::Get()->ragdollSystem()->reloadProfiles();
		print("ragdoll_reload: profiles dropped; each is re-read on its next use");
	});

	registerCommand("ragdoll_generate", "['use'|'write'] generate a ragdoll for the NPC under the crosshair; 'use' tries it in memory, 'write' saves it",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		RaycastResultData ray;
		irr::core::vector3df dir;
		anax::Entity e = pickEntityUnderCrosshair(ray, dir);

		if (!e.isValid())
		{
			printLine(kColError, "ragdoll_generate: nothing under the crosshair");
			return;
		}

		const std::string mode = args.empty() ? std::string() : args[0];

		std::stringstream report(WorldManager::Get()->ragdollSystem()->generate(e, mode));
		std::string line;
		while (std::getline(report, line))
			print(line);
	});

	registerCommand("ragdoll_autogen", "[0|1] generate a ragdoll in memory for meshes with no .ragdoll file; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
		{
			RagdollSystem::autoGenerate = atoi(args[0].c_str()) != 0;
			WorldManager::Get()->ragdollSystem()->reloadProfiles();   // forget cached "no profile" answers
		}

		print(std::string("ragdoll_autogen: ") + (RagdollSystem::autoGenerate ? "1" : "0"));
	});

	registerCommand("ragdoll_panel", "[0|1] the ragdoll tuning panel (use it with the console open); no arg flips it",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		RagdollSystem::panelOpen = args.empty() ? !RagdollSystem::panelOpen : (atoi(args[0].c_str()) != 0);
		print(std::string("ragdoll_panel: ") + (RagdollSystem::panelOpen ? "1" : "0"));
	});

	registerCommand("ragdoll_float", "<ratio> corpse density / water density: below 1 floats, 0 = no buoyancy; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			RagdollSystem::floatRatio = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));

		print("ragdoll_float: " + std::to_string(RagdollSystem::floatRatio));
	});

	registerCommand("ragdoll_max_active", "<n> simulating ragdolls before the oldest is frozen; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			RagdollSystem::maxActive = std::max(1, atoi(args[0].c_str()));

		print("ragdoll_max_active: " + std::to_string(RagdollSystem::maxActive));
	});

	registerCommand("ragdoll_max_time", "<ms> freeze a ragdoll after this long even if it is still moving; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			RagdollSystem::maxTimeMs = std::max(100.0f, static_cast<float>(atof(args[0].c_str())));

		print("ragdoll_max_time: " + std::to_string(RagdollSystem::maxTimeMs) + " ms");
	});

	registerCommand("ragdoll_bake", "[0|1] frozen corpses render from a static copy instead of re-skinning every pass; no arg prints counts",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		RagdollSystem* rs = WorldManager::Get()->ragdollSystem();
		if (!args.empty())
		{
			RagdollSystem::bakeFrozen = (args[0] != "0");
			rs->applyBakeSetting();
		}

		print("ragdoll_bake: " + std::string(RagdollSystem::bakeFrozen ? "1" : "0") +
			"  (active " + std::to_string(rs->activeCount()) +
			", frozen " + std::to_string(rs->frozenCount()) +
			", baked " + std::to_string(rs->bakedCount()) + ")");
	});

	registerCommand("ragdoll_gravity_scale", "<x> ragdoll gravity as a multiple of the scene's (applies to new ragdolls); no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			RagdollSystem::gravityScale = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));

		print("ragdoll_gravity_scale: " + std::to_string(RagdollSystem::gravityScale));
	});

	registerCommand("ragdoll_impulse", "<x> shot impulse per point of damage; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			RagdollSystem::hitImpulseScale = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));

		print("ragdoll_impulse: " + std::to_string(RagdollSystem::hitImpulseScale));
	});

	registerCommand("ragdoll_blast_impulse", "<x> explosion impulse per point of damage; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			RagdollSystem::blastImpulseScale = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));

		print("ragdoll_blast_impulse: " + std::to_string(RagdollSystem::blastImpulseScale));
	});

	registerCommand("ragdoll_damping", "[linear angular joint] link and joint damping for new ragdolls; no args prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		RagdollTuning& t = RagdollSystem::tuning;
		if (args.size() >= 1) t.linearDamping  = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));
		if (args.size() >= 2) t.angularDamping = std::max(0.0f, static_cast<float>(atof(args[1].c_str())));
		if (args.size() >= 3) t.jointDamping   = std::max(0.0f, static_cast<float>(atof(args[2].c_str())));

		print("ragdoll_damping: linear " + std::to_string(t.linearDamping) +
			", angular " + std::to_string(t.angularDamping) +
			", joint " + std::to_string(t.jointDamping));
	});

	// --- Gravity gun (Game/Player/Weapon/Weapon_GravityGun.h) ------------------
	registerCommand("physgun_range", "<units> how far the gravity gun's beam reaches; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Weapon_GravityGun::setRange(static_cast<float>(atof(args[0].c_str())));

		print("physgun_range: " + std::to_string(Weapon_GravityGun::range()) + " units");
	});

	registerCommand("physgun_stiffness", "<1/sec> how hard a held prop chases the crosshair; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Weapon_GravityGun::setStiffness(static_cast<float>(atof(args[0].c_str())));

		print("physgun_stiffness: " + std::to_string(Weapon_GravityGun::stiffness()) + " /s");
	});

	registerCommand("physgun_max_speed", "<units/sec> fastest a held prop moves, and so the hardest throw; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Weapon_GravityGun::setMaxSpeed(static_cast<float>(atof(args[0].c_str())));

		print("physgun_max_speed: " + std::to_string(Weapon_GravityGun::maxSpeed()) + " units/s");
	});

	registerCommand("physgun_rotate_speed", "<degrees per mouse count> USE+mouse rotation rate; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Weapon_GravityGun::setRotateSpeed(static_cast<float>(atof(args[0].c_str())));

		print("physgun_rotate_speed: " + std::to_string(Weapon_GravityGun::rotateSpeed()) + " deg/count");
	});

	// --- Constraints + tool gun (Engine/Physics/Constraints, Weapon_ToolGun) ---
	registerCommand("constraint_list", "every live constraint: type, ends, load / break force",
		[this](const std::vector<std::string>&, const std::string&)
	{
		std::vector<std::string> lines;
		ConstraintManager::get().describe(lines);
		for (const auto& line : lines)
			print(line);
		print(std::to_string(lines.size()) + " constraint(s)");
	});

	registerCommand("constraint_test", "confirm: run the constraint self-tests in an EMPTY scene (clears the current scene; reload it after)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (args.empty() || args[0] != "confirm")
		{
			print("constraint_test clears the current scene and does not restore it. Run: constraint_test confirm");
			return;
		}
		const int failures = ConstraintTests::run();
		print(failures == 0 ? std::string("constraint_test: all passed")
		                    : "constraint_test: " + std::to_string(failures) + " FAILED - see the log ([constraint_test] FAIL lines)");
	});

	registerCommand("constraint_clear", "remove every constraint in the world",
		[this](const std::vector<std::string>&, const std::string&)
	{
		const int n = ConstraintManager::get().removeAll();
		print("constraint_clear: removed " + std::to_string(n));
	});

	registerCommand("constraint_debug", "[0|1] draw constraint frames, axes and load (green -> red near breaking)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			ConstraintManager::debugDraw = atoi(args[0].c_str()) != 0;
		else
			ConstraintManager::debugDraw = !ConstraintManager::debugDraw;

		print(std::string("constraint_debug: ") + (ConstraintManager::debugDraw ? "1" : "0"));
	});

	registerCommand("constraint_iters", "[position velocity] solver iteration floor for constrained bodies (new constraints); no args prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (args.size() >= 1) ConstraintManager::solverPosIters = std::max(1, atoi(args[0].c_str()));
		if (args.size() >= 2) ConstraintManager::solverVelIters = std::max(1, atoi(args[1].c_str()));

		print("constraint_iters: position " + std::to_string(ConstraintManager::solverPosIters) +
			", velocity " + std::to_string(ConstraintManager::solverVelIters));
	});

	registerCommand("constraint_mass_ratio", "[ratio] the heaviest:lightest ratio a new constraint lets the solver see (0 = off); no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			ConstraintManager::maxMassRatio = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));

		print("constraint_mass_ratio: " + std::to_string(ConstraintManager::maxMassRatio));
	});

	registerCommand("constraint_damping", "[linear angular] damping floor (1/s) for constrained bodies (new constraints); no args prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (args.size() >= 1) ConstraintManager::linearDamping  = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));
		if (args.size() >= 2) ConstraintManager::angularDamping = std::max(0.0f, static_cast<float>(atof(args[1].c_str())));

		print("constraint_damping: linear " + std::to_string(ConstraintManager::linearDamping) +
			", angular " + std::to_string(ConstraintManager::angularDamping));
	});

	registerCommand("toolgun_range", "<units> how far the tool gun reaches; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			Weapon_ToolGun::setRange(static_cast<float>(atof(args[0].c_str())));

		print("toolgun_range: " + std::to_string(Weapon_ToolGun::range()) + " units");
	});

	registerCommand("toolgun_mode", "<number> select a tool gun mode without the menu; no arg lists them",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty() && Weapon_ToolGun::setMode(atoi(args[0].c_str())))
		{
			print(std::string("toolgun_mode: ") + constraintTypeName(Weapon_ToolGun::mode()));
			return;
		}

		for (int t = 0; t < CT_COUNT; ++t)
			print(std::to_string(t) + "  " + constraintTypeName(t) + (t == Weapon_ToolGun::mode() ? "  <" : ""));
	});

	registerCommand("shell_water_bounce", "<0..1> casing bounce energy kept underwater; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WeaponEffects::setShellWaterRestitution(static_cast<float>(atof(args[0].c_str())));

		print("shell_water_bounce: " + std::to_string(WeaponEffects::shellWaterRestitution()));
	});

	registerCommand("shell_water_lifetime", "<ms> casing lifetime once it has entered water; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WeaponEffects::setShellWaterLifetime(static_cast<float>(atof(args[0].c_str())));

		print("shell_water_lifetime: " + std::to_string(WeaponEffects::shellWaterLifetime()) + " ms");
	});

	registerCommand("shell_water_entry_damp", "<0..1> speed a casing KEEPS dropping into water; 1 = off; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			WeaponEffects::setShellWaterEntryDamp(static_cast<float>(atof(args[0].c_str())));

		print("shell_water_entry_damp: " + std::to_string(WeaponEffects::shellWaterEntryDamp()));
	});

	// --- NPC AI ------------------------------------------------------------
	// The bisect switch. Crowd steering off sends every NPC back through the
	// original waypoint walker, so "is this the crowd or the behaviour" is one
	// command away.
	registerCommand("ai_crowd", "[0|1] dtCrowd steering for NPCs; no arg prints",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!CrowdManager::Get())
		{
			printLine(kColError, "no CrowdManager");
			return;
		}

		if (!args.empty())
			CrowdManager::Get()->setEnabled(atoi(args[0].c_str()) != 0);

		print(std::string("ai_crowd: ") +
		      (CrowdManager::Get()->isEnabled() ? "on" : "off") +
		      "  (agents: " + std::to_string(CrowdManager::Get()->agentCount()) +
		      ", ready: " + (CrowdManager::Get()->isReady() ? "yes" : "no") + ")");
	});

	registerCommand("ai_topo", "[0|1] dtCrowd path-TOPOLOGY re-planning; off by default (see CrowdManager.h)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!CrowdManager::Get())
		{
			printLine(kColError, "no CrowdManager");
			return;
		}

		if (!args.empty())
			CrowdManager::Get()->setOptimizeTopology(atoi(args[0].c_str()) != 0);

		print(std::string("ai_topo: ") +
		      (CrowdManager::Get()->optimizeTopology() ? "1" : "0"));
	});

	registerCommand("ai_tokens", "<n> override every squad's attack-token cap; -1 restores per-NPC values",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			AICoordinator::Get()->setTokenOverride(atoi(args[0].c_str()));

		const int n = AICoordinator::Get()->tokenOverride();
		print("ai_tokens: " + (n < 0 ? std::string("per-NPC") : std::to_string(n)) +
		      "  (squads: " + std::to_string(AICoordinator::Get()->squadCount()) + ")");
	});

	registerCommand("ai_debug", "[0-3] draw squad slots/tokens; 2 adds LOS rays; 3 adds crowd corridors + nvel",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			AICoordinator::Get()->setDebugLevel(atoi(args[0].c_str()));

		print("ai_debug: " + std::to_string(AICoordinator::Get()->debugLevel()));
	});

	registerCommand("give", "<weapon|all> arm the player; 'ammo' fills every pool",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!g_PlayerController)
		{
			printLine(kColError, "no player");
			return;
		}

		auto* weapons = g_PlayerController->weaponController();
		if (!weapons)
		{
			printLine(kColError, "no weapon controller");
			return;
		}

		if (args.empty())
		{
			printLine(kColError, "usage: give <1-" + std::to_string(WEAP_COUNT - 1) + "|all|ammo>");
			return;
		}

		if (args[0] == "all")
		{
			weapons->giveAllWeapons();
			weapons->giveAllAmmo();
			print("Armed with everything.");
			return;
		}

		if (args[0] == "ammo")
		{
			weapons->giveAllAmmo();
			print("Every ammunition pool filled.");
			return;
		}

		const int slot = atoi(args[0].c_str());
		if (slot <= WEAP_NONE || slot >= WEAP_COUNT)
		{
			printLine(kColError, "give: weapon must be 1.." + std::to_string(WEAP_COUNT - 1));
			return;
		}

		const auto weapon = static_cast<PLAYER_WEAPON>(slot);

		weapons->giveWeapon(weapon, true);
		weapons->addAmmo(weaponAmmoType(weapon),
		                 static_cast<unsigned int>(weaponPickupAmmo(weapon)));

		print("Given weapon " + std::to_string(slot) + ".");
	});

	// --- Skills -------------------------------------------------------------
	//
	// skill_stats and skill_unlocks are the ACCEPTANCE TEST for this system, not
	// a convenience. A skill row that compiles and shows up in a menu is not
	// evidence the modifier reaches the gun; the dump before and after a
	// skill_unlock, followed by actually firing the weapon, is.

	registerCommand("skill_list", "[tree] list skills, their ranks and their cost",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		SkillSystem* skills = SkillSystem::Get();

		const std::string filter = args.empty() ? "" : args[0];

		print("points: " + std::to_string(skills->unspentPoints()) + " unspent, " +
		      std::to_string(skills->spentPoints()) + " spent");

		SKILL_TREE lastTree = STREE_COUNT;

		for (int i = 0; i < SkillSystem::defCount(); ++i)
		{
			const SkillDef& def = SkillSystem::defs()[i];

			if (!filter.empty() && filter != skillTreeName(def.tree))
				continue;

			if (def.tree != lastTree)
			{
				lastTree = def.tree;
				printLine(kColAccent, std::string("[") + skillTreeName(def.tree) +
				          "]  " + std::to_string(skills->spentInTree(def.tree)) +
				          " points spent");
			}

			const int have = skills->rank(def.id);

			std::string line = "  " + std::string(def.id) +
			                   "  t" + std::to_string(def.tier) +
			                   "  " + std::to_string(have) + "/" + std::to_string(def.maxRank) +
			                   "  " + std::to_string(def.costPerRank) + "pt";

			std::string why;
			if (have >= def.maxRank)
				line += "  (max)";
			else if (!skills->canBuy(def.id, &why))
				line += "  (" + why + ")";

			printLine(have > 0 ? kColCVar : kColOutput, line);
		}
	});

	registerCommand("skill_give", "<n> award skill points",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (args.empty())
		{
			printLine(kColError, "usage: skill_give <n>");
			return;
		}

		const int n = atoi(args[0].c_str());
		SkillSystem::Get()->awardPoints(n);

		print("Awarded " + std::to_string(n) + " point(s); " +
		      std::to_string(SkillSystem::Get()->unspentPoints()) + " unspent.");
	});

	registerCommand("skill_unlock", "<id> [rank] buy a skill, or set its rank outright",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (args.empty())
		{
			printLine(kColError, "usage: skill_unlock <id> [rank]   (skill_list for ids)");
			return;
		}

		SkillSystem* skills = SkillSystem::Get();

		if (!skills->findDef(args[0].c_str()))
		{
			printLine(kColError, "no such skill: " + args[0]);
			return;
		}

		// With an explicit rank this bypasses cost and prerequisites — it is the
		// debug path, for putting the weapon into a state to test without
		// grinding the points for it first.
		if (args.size() >= 2)
		{
			const int want = atoi(args[1].c_str());
			skills->setRank(args[0].c_str(), want);
			print(args[0] + " set to rank " + std::to_string(skills->rank(args[0].c_str())) + ".");
			return;
		}

		std::string why;
		if (!skills->canBuy(args[0].c_str(), &why))
		{
			printLine(kColError, "cannot buy " + args[0] + ": " + why);
			return;
		}

		skills->buy(args[0].c_str());
		print(args[0] + " -> rank " + std::to_string(skills->rank(args[0].c_str())) + ".");
	});

	registerCommand("skill_reset", "clear every rank and every point",
		[this](const std::vector<std::string>&, const std::string&)
	{
		SkillSystem::Get()->resetAll(true);
		print("Skills cleared.");
	});

	registerCommand("skill_stats", "[weapon] dump base -> effective for every stat",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!g_PlayerController || !g_PlayerController->weaponController())
		{
			printLine(kColError, "no player");
			return;
		}

		auto* weapons = g_PlayerController->weaponController();

		const PLAYER_WEAPON type = args.empty()
			? weapons->currentWeaponType()
			: static_cast<PLAYER_WEAPON>(atoi(args[0].c_str()));

		if (type <= WEAP_NONE || type >= WEAP_COUNT)
		{
			printLine(kColError, "skill_stats: weapon must be 1.." + std::to_string(WEAP_COUNT - 1));
			return;
		}

		PlayerWeapon* weapon = weapons->weapon(type);
		if (!weapon)
		{
			printLine(kColError, "that weapon is not registered in this build");
			return;
		}

		SkillSystem* skills = SkillSystem::Get();

		printLine(kColAccent, std::string(weaponDisplayName(type)) + "  [tree: " +
		          skillTreeName(weaponSkillTree(type)) + "]");

		const unsigned int supported = weapon->supportedStats();

		if (supported == 0)
		{
			print("  reads no stats through the skill system (not converted yet)");
			return;
		}

		for (int i = 0; i < WSTAT_COUNT; ++i)
		{
			const WEAPON_STAT stat = static_cast<WEAPON_STAT>(i);

			if ((supported & WSTAT_BIT(stat)) == 0)
				continue;

			const float mul = skills->statMul(type, stat);
			const float add = skills->statAdd(type, stat);

			// Shown as the transform rather than as a concrete number: the base
			// lives in the weapon's own member and is not reachable from here.
			// x1.00 +0 means no skill is touching it.
			char buf[160];
			snprintf(buf, sizeof(buf), "  %-18s  x%.3f  %+.2f%s",
			         weaponStatName(stat), mul, add,
			         (mul != 1.0f || add != 0.0f) ? "   <-- modified" : "");

			printLine((mul != 1.0f || add != 0.0f) ? kColCVar : kColOutput, buf);
		}
	});

	registerCommand("skill_unlocks", "[weapon] list a weapon's capability bits and their state",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!g_PlayerController || !g_PlayerController->weaponController())
		{
			printLine(kColError, "no player");
			return;
		}

		auto* weapons = g_PlayerController->weaponController();

		const PLAYER_WEAPON type = args.empty()
			? weapons->currentWeaponType()
			: static_cast<PLAYER_WEAPON>(atoi(args[0].c_str()));

		PlayerWeapon* weapon = (type > WEAP_NONE && type < WEAP_COUNT)
			? weapons->weapon(type) : nullptr;

		if (!weapon)
		{
			printLine(kColError, "skill_unlocks: no such registered weapon");
			return;
		}

		printLine(kColAccent, std::string(weaponDisplayName(type)) + " capabilities:");

		bool any = false;

		for (int bit = 0; bit < 32; ++bit)
		{
			const char* name = weapon->unlockName(bit);
			if (!name)
				continue;

			any = true;

			const bool on = SkillSystem::Get()->hasUnlock(type, bit);

			printLine(on ? kColCVar : kColOutput,
			          std::string("  bit ") + std::to_string(bit) + "  " +
			          (on ? "[UNLOCKED] " : "[  locked ] ") + name);
		}

		if (!any)
			print("  this weapon names no capability bits");
	});

	registerCommand("skill_validate", "flag skill rows that can never do anything",
		[this](const std::vector<std::string>&, const std::string&)
	{
		std::vector<std::string> problems;
		const int count = SkillSystem::Get()->validate(problems);

		if (count == 0)
		{
			print("All " + std::to_string(SkillSystem::defCount()) + " skill rows check out.");
			return;
		}

		for (auto& problem : problems)
			printLine(kColWarn, "  " + problem);

		printLine(kColError, std::to_string(count) + " problem(s).");
	});

	registerCommand("ammo", "[type] [n] set a reserve pool; no args lists them",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!g_PlayerController || !g_PlayerController->weaponController())
		{
			printLine(kColError, "no player");
			return;
		}

		auto* weapons = g_PlayerController->weaponController();

		static const char* kNames[AMMO_COUNT] = {
			"none", "light", "heavy", "magnum", "shell",
			"match", "bolt", "grenade", "energy", "rocket"
		};

		if (args.empty())
		{
			for (int i = 1; i < AMMO_COUNT; ++i)
			{
				const auto type = static_cast<AMMO_TYPE>(i);
				print("  " + std::string(kNames[i]) + ": "
				      + std::to_string(weapons->reserveAmmo(type)) + " / "
				      + std::to_string(ammoReserveMax(type)));
			}
			return;
		}

		int found = -1;
		for (int i = 1; i < AMMO_COUNT; ++i)
			if (args[0] == kNames[i]) { found = i; break; }

		if (found < 0)
		{
			printLine(kColError, "ammo: unknown pool '" + args[0] + "'");
			return;
		}

		const auto type = static_cast<AMMO_TYPE>(found);

		if (args.size() >= 2)
			weapons->setAmmo(type, static_cast<unsigned int>(atoi(args[1].c_str())));

		print(std::string(kNames[found]) + ": " + std::to_string(weapons->reserveAmmo(type))
		      + " / " + std::to_string(ammoReserveMax(type)));
	});

	registerCommand("script", "<code> execute AngelScript (also: prefix line with >)",
		[this](const std::vector<std::string>&, const std::string& raw)
	{
		runScript(raw);
	});

	// --- Render-pass bisect ---------------------------------------------------
	// Turn passes off one at a time to attribute a visual artifact to a pass
	// without rebuilding. Nothing here persists to the scene descriptor.

	registerCommand("r_pass", "[name] [0|1] toggle a post-process pass; no args lists them",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* rm = RenderManager::Get();
		if (args.empty())
		{
			for (const auto& pass : rm->postProcessPasses())
				printLine(pass.enabled ? kColCVar : kColLogDim,
					"  " + pass.name + " = " + (pass.enabled ? "1" : "0"));
			return;
		}
		if (args.size() < 2)
		{
			printLine(kColError, "usage: r_pass <name> <0|1>");
			return;
		}
		bool found = false;
		for (const auto& pass : rm->postProcessPasses())
			if (pass.name == args[0]) { found = true; break; }
		if (!found)
		{
			printLine(kColError, "no such pass: " + args[0]);
			return;
		}
		const bool on = (args[1] != "0");
		rm->setPostProcessPassEnabled(args[0], on);
		print(args[0] + " = " + (on ? "1" : "0"));
	});

	registerCommand("fx_fracture", "[0|1] toggle prop fracture (off falls back to the gore path)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* fm = FractureManager::Get();
		if (!fm) { print("fracture system not running"); return; }

		if (!args.empty())
			fm->enabled = (args[0] != "0");

		print(std::string("fx_fracture = ") + (fm->enabled ? "1" : "0"));
	});

	registerCommand("fx_fracture_cells", "[n] override shard count for every prop; 0 = use each entity's own",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* fm = FractureManager::Get();
		if (!fm) { print("fracture system not running"); return; }

		if (!args.empty())
			fm->cellOverride = atoi(args[0].c_str());

		print("fx_fracture_cells = " + std::to_string(fm->cellOverride) +
			(fm->cellOverride > 0 ? "" : " (per-entity)"));
	});

	registerCommand("fracture", "<entity name> break a prop now, without damaging it",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* fm = FractureManager::Get();
		if (!fm) { print("fracture system not running"); return; }

		if (args.empty()) { print("usage: fracture <entity name>"); return; }

		const int id = WorldManager::Get()->managerSystem()->getIDByName(args[0]);
		if (id < 0) { print("no entity named '" + args[0] + "'"); return; }

		auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);
		if (!entity.isValid()) { print("entity '" + args[0] + "' is not valid"); return; }

		// A default DamageContext means "no idea where it was hit", which makes
		// the shards slump apart rather than blow downrange — the right look for
		// a console trigger with no shot behind it.
		if (fm->fracture(entity, DamageContext()))
			print("fractured '" + args[0] + "'");
		else
			print("'" + args[0] + "' cannot fracture (skinned mesh, no node, or degenerate bounds)");
	});

	registerCommand("fracture_test", "[cells] self-test: verify voronoi cells partition their box",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		// Guards the property that actually matters and that "it produced
		// geometry" would never catch: the cells must TILE the volume. A point
		// inside the box has to fall in exactly one cell — zero means a gap
		// (shards with holes between them), two means an overlap (shards
		// intersecting in flight).
		const int cellCount = args.empty() ? 16 : atoi(args[0].c_str());
		const int samples   = 4000;

		const irr::core::aabbox3df box(-0.5f, -0.5f, -0.5f, 0.5f, 0.5f, 0.5f);

		std::vector<irr::core::vector3df> seeds;
		FractureGeometry::scatterSeeds(box, cellCount, seeds);

		std::vector<std::vector<FractureGeometry::Plane>> cells(seeds.size());
		for (size_t i = 0; i < seeds.size(); ++i)
			FractureGeometry::buildCellPlanes(seeds, i, box, cells[i]);

		auto* rng = Engine::Get()->rng();

		int gaps = 0, overlaps = 0;

		for (int s = 0; s < samples; ++s)
		{
			const irr::core::vector3df p(
				rng->getFloat(box.MinEdge.X, box.MaxEdge.X),
				rng->getFloat(box.MinEdge.Y, box.MaxEdge.Y),
				rng->getFloat(box.MinEdge.Z, box.MaxEdge.Z));

			int hits = 0;

			for (const auto& planes : cells)
			{
				bool inside = true;

				for (const auto& pl : planes)
				{
					if (pl.distance(p) > 1.0e-5f) { inside = false; break; }
				}

				if (inside)
					++hits;
			}

			if (hits == 0)      ++gaps;
			else if (hits > 1)  ++overlaps;
		}

		print("fracture_test: " + std::to_string(seeds.size()) + " cells, " +
			std::to_string(samples) + " samples");

		if (gaps == 0 && overlaps == 0)
			print("  PASS - cells partition the box exactly");
		else
			printLine(ImVec4(1.0f, 0.4f, 0.4f, 1.0f),
				"  FAIL - " + std::to_string(gaps) + " gaps, " +
				std::to_string(overlaps) + " overlaps");
	});

	registerCommand("snd_underwater", "[cutoffHz] [resonance] tune the underwater muffle; no args prints current",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!SoundManager::Get())
		{
			print("snd_underwater: no sound engine");
			return;
		}
		auto* snd = SoundManager::Get()->sound();

		if (!args.empty())
		{
			const float hz = (float)atof(args[0].c_str());
			const float q  = args.size() > 1 ? (float)atof(args[1].c_str())
			                                 : snd->underwaterResonance();
			snd->setUnderwaterParams(hz, q);
		}

		char buf[128];
		// Tune this while floating in a pool -- the filter is only audible while
		// submerged, and the wet mix is driven by the eye probe, not by this.
		snprintf(buf, sizeof(buf), "snd_underwater: cutoff %.0f Hz, resonance %.2f, currently %s",
			snd->underwaterCutoff(), snd->underwaterResonance(),
			snd->isUnderwater() ? "WET" : "dry");
		print(buf);
	});

	// --- Reverb zones ------------------------------------------------------
	// Presets live in content/sound/reverb/*.rvb. In game mode the zone the
	// listener stands in picks the preset every frame (GameplaySystem); a forced
	// preset from here overrides every zone until 'snd_reverb auto'.

	auto printReverb = [this](SoundEngine* snd)
	{
		const ReverbParams& c = snd->reverbCurrent();
		char buf[384];
		snprintf(buf, sizeof(buf),
			"reverb: '%s'%s%s -- room %.2f damp %.2f width %.2f wet %.2f | echo wet %.2f delay %.3f decay %.2f filter %.2f | lowpass %.0f Hz highpass %.0f Hz",
			snd->reverbName().c_str(),
			ReverbPresets::forced().empty() ? " (zones)" : " (FORCED)",
			snd->isReverbMorphing() ? " morphing" : "",
			c.roomSize, c.damp, c.width, c.wet,
			c.echoWet, c.echoDelay, c.echoDecay, c.echoFilter, c.lowpassHz, c.highpassHz);
		print(buf);
	};

	registerCommand("snd_reverb", "[preset|auto|list] [fadeSeconds] force a reverb preset; 'auto' hands back to zones; no args prints current",
		[this, printReverb](const std::vector<std::string>& args, const std::string&)
	{
		if (!SoundManager::Get())
		{
			print("snd_reverb: no sound engine");
			return;
		}
		auto* snd = SoundManager::Get()->sound();

		if (!args.empty())
		{
			if (args[0] == "list")
			{
				std::string line = "presets:";
				for (auto& n : ReverbPresets::names())
					line += " " + n;
				print(line);
				return;
			}

			if (args[0] == "auto")
			{
				// Zones take over again on the next game-mode frame.
				ReverbPresets::setForced("");
			}
			else
			{
				const ReverbParams* p = ReverbPresets::find(args[0]);
				if (!p)
				{
					print("snd_reverb: unknown preset '" + args[0] + "' (try 'snd_reverb list')");
					return;
				}
				const float fade = args.size() > 1 ? (float)atof(args[1].c_str()) : 0.5f;
				ReverbPresets::setForced(args[0]);
				// Applied here as well as by the zone driver, so it also works
				// outside game mode -- where nothing ticks the morph, so use
				// 'snd_reverb <preset> 0' there.
				snd->setReverb(args[0], *p, fade);
			}
		}

		printReverb(snd);
	});

	registerCommand("snd_reverb_reload", "re-read content/sound/reverb/*.rvb (discards snd_reverb_set edits)",
		[this, printReverb](const std::vector<std::string>&, const std::string&)
	{
		ReverbPresets::reload();
		print("snd_reverb_reload: " + std::to_string(ReverbPresets::names().size()) + " preset(s) incl. dry");

		if (!SoundManager::Get())
			return;
		auto* snd = SoundManager::Get()->sound();

		// Re-push the active preset; the params changed, so the edge guard lets
		// it through and it morphs to the reloaded values.
		if (const ReverbParams* p = ReverbPresets::find(snd->reverbName()))
			snd->setReverb(snd->reverbName(), *p, 0.25f);
		printReverb(snd);
	});

	registerCommand("snd_reverb_set", "<room|damp|width|wet|echo_wet|echo_delay|echo_decay|echo_filter|lowpass_hz|highpass_hz> <value> tune the ACTIVE preset live",
		[this, printReverb](const std::vector<std::string>& args, const std::string&)
	{
		if (!SoundManager::Get())
		{
			print("snd_reverb_set: no sound engine");
			return;
		}
		auto* snd = SoundManager::Get()->sound();
		const std::string name = snd->reverbName();

		if (name == ReverbPresets::k_dry)
		{
			print("snd_reverb_set: the active preset is 'dry', which is not tunable -- stand in a zone or 'snd_reverb <preset>' first");
			return;
		}

		ReverbParams* p = ReverbPresets::findMutable(name);
		if (!p)
		{
			print("snd_reverb_set: active preset '" + name + "' is not loaded");
			return;
		}

		if (args.size() >= 2)
		{
			const std::string& key = args[0];
			const float v = (float)atof(args[1].c_str());

			if      (key == "room")        p->roomSize   = v;
			else if (key == "damp")        p->damp       = v;
			else if (key == "width")       p->width      = v;
			else if (key == "wet")         p->wet        = v;
			else if (key == "echo_wet")    p->echoWet    = v;
			else if (key == "echo_delay")  p->echoDelay  = v;
			else if (key == "echo_decay")  p->echoDecay  = v;
			else if (key == "echo_filter") p->echoFilter = v;
			else if (key == "lowpass_hz")  p->lowpassHz  = v;
			else if (key == "highpass_hz") p->highpassHz = v;
			else
			{
				print("snd_reverb_set: unknown param '" + key + "'");
				return;
			}

			*p = p->clamped();
			snd->setReverb(name, *p, 0.1f);
		}

		printReverb(snd);

		// Paste-ready: live edits are never written to disk.
		print("--- content/sound/reverb/" + name + ".rvb ---");
		std::istringstream lines(ReverbPresets::toIni(*p));
		for (std::string line; std::getline(lines, line); )
			print(line);
	});

	registerCommand("r_prepass", "[0|1] toggle the depth/normal pre-pass (SSAO, decals, soft particles)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* rm = RenderManager::Get();
		if (!args.empty())
			rm->setPrePassEnabled(args[0] != "0");
		print(std::string("r_prepass = ") + (rm->isPrePassEnabled() ? "1" : "0"));
	});

	registerCommand("r_showprepass", "[0|1] blit the depth/normal pre-pass over the frame",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* rm = RenderManager::Get();
		if (!args.empty())
			rm->setShowPrePass(args[0] != "0");
		print(std::string("r_showprepass = ") + (rm->isShowPrePass() ? "1" : "0"));
	});

	registerCommand("r_haircoreoff", "[0|1] 1 = draw ONLY the blended hair fringe (the core discards everything)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		const bool on = args.empty() ? true : (args[0] != "0");
		HairShaderCallback::setCoreOff(on);
		print(std::string("r_haircoreoff = ") + (on ? "1" : "0"));
		print("Hair still visible = the fringe pass works. Bald = it draws nothing.");
	});

	registerCommand("r_hairdebugmode", "[0|1|2] 1 = draw the hair fringe pass with a plain material, no depth test; 2 = with depth test",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			RenderManager::Get()->setHairDebugMode(atoi(args[0].c_str()));
		print("r_hairdebugmode = " + std::to_string(RenderManager::Get()->hairDebugMode()));
		print("1: solid untextured hair cards = the pass draws, fault is in hair.frag.");
		print("   Nothing at all = the draw itself never lands.");
		print("2: same with depth on - if 1 shows and 2 does not, depth is rejecting it.");
		print("3: the real hair shader with NO depth test (pair with r_hairgain 50).");
	});

	registerCommand("r_haircutoff", "[0..1] hair CORE alpha cutoff (0 = use the entity's own value)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			HairShaderCallback::setCoreCutoff((float)atof(args[0].c_str()));
		print("r_haircutoff = " + std::to_string(HairShaderCallback::coreCutoff()));
		print("Higher = less of the card is opaque and more is left to the blended fringe.");
	});

	registerCommand("r_hairgain", "[x] multiplier on the blended fringe's alpha (1 = the texture's own)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty())
			HairShaderCallback::setFringeGain((float)atof(args[0].c_str()));
		print("r_hairgain = " + std::to_string(HairShaderCallback::fringeGain()));
	});

	registerCommand("r_charshaderdebug", "[0|1] flat-colour the character shaders: skin green, hair magenta",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		const bool on = args.empty() ? true : (args[0] != "0");
		auto* rm = RenderManager::Get();
		if (rm->skinCallback()) rm->skinCallback()->setDebugTint(on);
		if (rm->hairCallback()) rm->hairCallback()->setDebugTint(on);
		if (rm->hairBlendCallback()) rm->hairBlendCallback()->setDebugTint(on);
		print(std::string("r_charshaderdebug = ") + (on ? "1" : "0"));
		print("Green face/arms = the skin shader is bound. Magenta hair = the hair");
		print("shader is bound. No colour change = neither is, and tuning is pointless.");
	});

	registerCommand("r_dumpshadowatlas", "read the shadow atlas back and report depth vs colour",
		[this](const std::vector<std::string>&, const std::string&)
	{
		RenderManager::Get()->dumpShadowAtlas();
		print("Wrote shadow_atlas_dump.png; see the log for the numbers.");
	});

	registerCommand("r_showshadowatlas", "[0|1] blit the shadow atlas into the corner",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* rm = RenderManager::Get();
		if (!args.empty())
			rm->setShowShadowAtlas(args[0] != "0");
		print(std::string("r_showshadowatlas = ") + (rm->isShowShadowAtlas() ? "1" : "0"));
		print("Expect a grey depth ramp. Recognisable scene COLOUR means the depth");
		print("shader override is not landing - see drawShadowAtlasDebugOverlay().");
	});

	registerCommand("r_decals", "[0|1] toggle screen-space decal rendering",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* rm = RenderManager::Get();
		if (!args.empty())
			rm->setDecalsEnabled(args[0] != "0");
		print(std::string("r_decals = ") + (rm->isDecalsEnabled() ? "1" : "0"));
	});

	registerCommand("r_transparent", "[0|1] toggle the sorted transparent pass",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* rm = RenderManager::Get();
		if (!args.empty())
			rm->setTransparentEnabled(args[0] != "0");
		print(std::string("r_transparent = ") + (rm->isTransparentEnabled() ? "1" : "0"));
	});

	registerCommand("r_water_refract", "[0|1] toggle the water refraction scene copy (0 = alpha-blended water)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* rm = RenderManager::Get();
		if (!args.empty())
			rm->setWaterRefractEnabled(args[0] != "0");
		print(std::string("r_water_refract = ") + (rm->isWaterRefractEnabled() ? "1" : "0"));
	});

	registerCommand("r_underwater", "[0|1] toggle the underwater camera pass (prints whether the camera is in water)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* rm = RenderManager::Get();
		if (!args.empty())
			rm->setUnderwaterEnabled(args[0] != "0");
		print(std::string("r_underwater = ") + (rm->isUnderwaterEnabled() ? "1" : "0")
			+ (rm->isCameraUnderwater() ? " (camera in water)" : " (camera dry)"));
	});

	registerCommand("r_underwater_absorb", "[float] underwater colour loss, relative to the pool's fogEnd (0 = off, default 1)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* cb = RenderManager::Get()->underwaterCallback();
		if (!cb) { printLine(kColError, "underwater pass not available"); return; }
		if (!args.empty())
			cb->absorb = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));
		print("r_underwater_absorb = " + std::to_string(cb->absorb));
	});

	registerCommand("r_underwater_distort", "[float] underwater wobble amplitude, fraction of the screen (0 = off, default 0.0025)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* cb = RenderManager::Get()->underwaterCallback();
		if (!cb) { printLine(kColError, "underwater pass not available"); return; }
		if (!args.empty())
			cb->distortion = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));
		print("r_underwater_distort = " + std::to_string(cb->distortion));
	});

	registerCommand("r_underwater_ripple", "[float] waterline ripple, fraction of screen height (0 = flat, default 0.02)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* cb = RenderManager::Get()->underwaterCallback();
		if (!cb) { printLine(kColError, "underwater pass not available"); return; }
		if (!args.empty())
			cb->ripple = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));
		print("r_underwater_ripple = " + std::to_string(cb->ripple));
	});

	registerCommand("r_underwater_mindist", "[float] fog distance floor in world units, so the viewmodel gets murked (0 = true distance, default 3)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* cb = RenderManager::Get()->underwaterCallback();
		if (!cb) { printLine(kColError, "underwater pass not available"); return; }
		if (!args.empty())
			cb->minDist = std::max(0.0f, static_cast<float>(atof(args[0].c_str())));
		print("r_underwater_mindist = " + std::to_string(cb->minDist));
	});

	registerCommand("r_ssao", "[0|1] toggle SSAO (pre-pass consumption + apply pass)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* rm = RenderManager::Get();
		if (!args.empty())
			rm->setSSAOEnabled(args[0] != "0");
		print(std::string("r_ssao = ") + (rm->isSSAOEnabled() ? "1" : "0"));
	});

	registerCommand("r_sky3d", "[0|1] toggle the 3D-skybox miniature pass",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* rm = RenderManager::Get();
		if (!args.empty())
			rm->setSkyCamera(rm->skyAnchor(), rm->skyScale(), args[0] != "0");
		print(std::string("r_sky3d = ") + (rm->isSky3dEnabled() ? "1" : "0"));
	});

	registerCommand("surfacelookup_stats", "triangle -> surface material lookup counters ('reset' to zero them)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!args.empty() && args[0] == "reset")
		{
			RenderManager::resetTriangleLookupStats();
			print("surface lookup stats reset");
			return;
		}
		print(RenderManager::getTriangleLookupStats());
	});

	registerCommand("brush_test", "run the CSG brush geometry self-tests",
		[this](const std::vector<std::string>&, const std::string&)
	{
		const int failures = BrushGeometry::runSelfTests();
		if (failures == 0)
			print("BrushGeometry self-tests: all passed");
		else
			printLine(kColError, "BrushGeometry self-tests: " + std::to_string(failures) + " failure(s) — see log");
	});

	registerCommand("brush_add", "[size] add a test CSG box brush at the crosshair",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		auto* cam = RenderManager::Get()->sceneManager()->getActiveCamera();
		if (!cam || !BrushManager::Get())
		{
			printLine(kColError, "no active camera / brush manager");
			return;
		}

		irr::core::vector3df target = cam->getAbsolutePosition() +
			Math::GetDirectionVector(cam->getRotation(), true) * 10.0f;
		auto rdata = PhysicsManager::Get()->raycast(
			cam->getAbsolutePosition(),
			Math::GetDirectionVector(cam->getRotation(), true),
			100.0);
		if (rdata.hit)
			target = Utility::PxVec3_To_IrrVec3(rdata.data.getAnyHit(0).position);

		const float size = args.empty() ? 2.0f : std::max(0.25f, static_cast<float>(atof(args[0].c_str())));
		const irr::core::vector3df half(size * 0.5f, size * 0.5f, size * 0.5f);
		Brush box = BrushGeometry::makeBox(irr::core::aabbox3df(target - half, target + half));

		const uint32_t id = BrushManager::Get()->addBrush(box);
		if (id == 0)
			printLine(kColError, "brush_add: invalid plane set");
		else
			print("added brush " + std::to_string(id) + " (" + std::to_string(size) + " units)");
	});

	registerCommand("brush_stats", "print CSG brush and chunk counts",
		[this](const std::vector<std::string>&, const std::string&)
	{
		if (!BrushManager::Get())
			return;
		print("brushes: " + std::to_string(BrushManager::Get()->getAllBrushes().size()));
	});

	registerCommand("brush_clear", "remove all CSG brushes",
		[this](const std::vector<std::string>&, const std::string&)
	{
		if (!BrushManager::Get())
			return;
		BrushManager::Get()->clearAll();
		print("brushes cleared");
	});

	registerCommand("stats", "toggle the stats overlay",
		[](const std::vector<std::string>&, const std::string&)
	{
		Engine::Get()->setDefaultStatsDrawingEnabled(!Engine::Get()->isDefaultStatsDrawingEnabled());
	});

	registerCommand("debug", "toggle game debug features",
		[](const std::vector<std::string>&, const std::string&)
	{
		Engine::Get()->setGameDebugFeaturesEnabled(!Engine::Get()->isGameDebugFeaturesEnabled());
	});

	registerCommand("scene", "<name> load a scene as a fresh game state",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (args.empty())
		{
			printLine(kColError, "usage: scene <name>");
			return;
		}
		Engine::Get()->stateManager()->destroyState(ENGINE_STATE_ID::ESID_GAME);
		Engine::Get()->stateManager()->initState(ENGINE_STATE_ID::ESID_GAME, _asset_scn(args[0]));
	});

	registerCommand("spawn", "<entity> [count] spawn entity file at the crosshair",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (args.empty())
		{
			printLine(kColError, "usage: spawn <entity> [count]");
			return;
		}

		auto rdata = PhysicsManager::Get()->raycast(
			RenderManager::Get()->sceneManager()->getActiveCamera()->getAbsolutePosition(),
			Math::GetDirectionVector(RenderManager::Get()->sceneManager()->getActiveCamera()->getRotation(), true),
			100.0);

		irr::core::vector3df target;
		if (rdata.hit)
			target = Utility::PxVec3_To_IrrVec3(rdata.data.getAnyHit(0).position);

		int count = args.size() >= 2 ? std::max(1, atoi(args[1].c_str())) : 1;
		for (int i = 0; i < count; i++)
		{
			if (!WorldManager::Get()->spawnEntity(_asset_ent(args[0]), "", false, target))
			{
				printLine(kColError, "Entity '" + args[0] + "' not found");
				return;
			}
		}
		print("spawned " + std::to_string(count) + "x " + args[0]);
	});

	registerCommand("damage", "<entity-name> <amount> damage an entity",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (args.size() < 2)
		{
			printLine(kColError, "usage: damage <entity-name> <amount>");
			return;
		}
		anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByName(args[0]);
		if (!entity.isValid() || !entity.hasComponent<DescriptorComponent>())
		{
			printLine(kColError, "Entity '" + args[0] + "' not found");
			return;
		}
		WorldManager::Get()->gameplaySystem()->damageEntity(
			entity.getComponent<DescriptorComponent>().id,
			static_cast<unsigned int>(atoi(args[1].c_str())));
		print("damaged '" + args[0] + "' for " + args[1]);
	});

	registerCommand("heal", "<entity-name> <amount> heal an entity",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (args.size() < 2)
		{
			printLine(kColError, "usage: heal <entity-name> <amount>");
			return;
		}
		anax::Entity& entity = WorldManager::Get()->managerSystem()->getEntityByName(args[0]);
		if (!entity.isValid() || !entity.hasComponent<DescriptorComponent>())
		{
			printLine(kColError, "Entity '" + args[0] + "' not found");
			return;
		}
		WorldManager::Get()->gameplaySystem()->healEntity(
			entity.getComponent<DescriptorComponent>().id,
			static_cast<unsigned int>(atoi(args[1].c_str())));
		print("healed '" + args[0] + "' for " + args[1]);
	});

	registerCommand("god", "[0|1|on|off] toggle player invulnerability; no arg flips it",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
		if (!player.isValid() || !player.hasComponent<DescriptorComponent>() ||
			!player.hasComponent<DamageReceiverComponent>())
		{
			printLine(kColError, "no player");
			return;
		}

		auto& dcomp = player.getComponent<DamageReceiverComponent>();

		bool on = !dcomp.invulnerable;
		if (!args.empty())
			on = (args[0] != "0" && args[0] != "off" && args[0] != "false");

		WorldManager::Get()->gameplaySystem()->setInvulnerable(
			player.getComponent<DescriptorComponent>().id, on);

		print(std::string("god mode ") + (on ? "on" : "off"));
	});

	registerCommand("noclip", "[0|1|on|off] free-fly through geometry; no arg flips it",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		if (!g_PlayerController)
		{
			printLine(kColError, "no player");
			return;
		}

		bool on = !g_PlayerController->isNoclip();
		if (!args.empty())
			on = (args[0] != "0" && args[0] != "off" && args[0] != "false");

		g_PlayerController->setNoclip(on);
		print(std::string("noclip ") + (on ? "on" : "off"));
	});

	// TEMPORARY: per-frame swim diagnostics to swim_trace.log (see
	// PlayerController.cpp). Remove with the trace once the surfacing bounce
	// is fixed.
	registerCommand("swim_trace", "[0|1] log per-frame swim state to swim_trace.log; no arg flips it",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		extern bool g_swimTrace;
		bool on = !g_swimTrace;
		if (!args.empty())
			on = (args[0] != "0" && args[0] != "off" && args[0] != "false");
		g_swimTrace = on;
		print(std::string("swim_trace ") + (on ? "on -> swim_trace.log" : "off"));
	});

	// --- Breath / drowning ---------------------------------------------------
	// The enable flag is session-wide (PlayerBreath::s_enabled), so it holds
	// across scene loads and works with no player spawned. Off = full air and
	// no HUD bar; nothing drains or drowns.
	registerCommand("breath", "[0|1|on|off] toggle the player breath/drowning system; no arg flips it",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		bool on = !PlayerBreath::enabled();
		if (!args.empty())
			on = (args[0] != "0" && args[0] != "off" && args[0] != "false");

		PlayerBreath::setEnabled(on);
		if (g_PlayerController && g_PlayerController->breath())
			g_PlayerController->breath()->reset();

		print(std::string("breath ") + (on ? "on" : "off"));
	});

	registerCommand("breath_status", "print the player's air, what is starving it, and drowning state",
		[this](const std::vector<std::string>&, const std::string&)
	{
		PlayerBreath* breath = g_PlayerController ? g_PlayerController->breath() : nullptr;
		if (!breath)
		{
			printLine(kColError, "no player breath (no player, or a controller without one)");
			return;
		}

		const bool water = g_PlayerController->isHeadUnderWater();
		const bool zone  = breath->inAirlessVolume();

		char buf[256];
		snprintf(buf, sizeof(buf),
			"breath %s: air %.1f / %.1f s (%.0f%%), source %s%s%s, %s, drowned %u hp this life",
			PlayerBreath::enabled() ? "on" : "off",
			breath->air(), breath->maxAirSec, breath->fraction() * 100.0f,
			water ? "water" : "", (water && zone) ? "+" : "", zone ? "no-air zone" : ((water || zone) ? "" : "none"),
			breath->isDrowning() ? "DROWNING" : (breath->isAirless() ? "holding breath" : "breathing"),
			breath->drownedDamage());
		print(buf);
	});

	registerCommand("breath_set", "<seconds> set the player's current air (e.g. 'breath_set 1' to test drowning)",
		[this](const std::vector<std::string>& args, const std::string&)
	{
		PlayerBreath* breath = g_PlayerController ? g_PlayerController->breath() : nullptr;
		if (!breath)
		{
			printLine(kColError, "no player breath (no player, or a controller without one)");
			return;
		}
		if (args.empty())
		{
			printLine(kColError, "usage: breath_set <seconds>");
			return;
		}

		breath->setAir(static_cast<float>(atof(args[0].c_str())));

		char buf[96];
		snprintf(buf, sizeof(buf), "air set to %.1f / %.1f s", breath->air(), breath->maxAirSec);
		print(buf);
	});
}

// --- Input line callbacks (history + tab completion + char filter) ---------------

int GameConsole::textEditCallbackStub(ImGuiInputTextCallbackData* data)
{
	return static_cast<GameConsole*>(data->UserData)->textEditCallback(data);
}

int GameConsole::textEditCallback(ImGuiInputTextCallbackData* data)
{
	switch (data->EventFlag)
	{
	case ImGuiInputTextFlags_CallbackAlways:
		// Text typed while the scrollback had focus (see drawScrollback). It
		// goes on the END of the line, not at the recycled caret.
		if (!m_typedAhead.empty())
		{
			data->InsertChars(data->BufTextLen, m_typedAhead.c_str());
			data->CursorPos = data->SelectionStart = data->SelectionEnd = data->BufTextLen;
			m_typedAhead.clear();
		}
		return 0;

	case ImGuiInputTextFlags_CallbackCharFilter:
		// The toggle key must never land in the buffer
		if (data->EventChar == '`' || data->EventChar == '~')
			return 1;
		return 0;

	case ImGuiInputTextFlags_CallbackHistory:
	{
		const int prevPos = m_historyPos;
		if (data->EventKey == ImGuiKey_UpArrow)
		{
			if (m_historyPos == -1)
				m_historyPos = static_cast<int>(m_history.size()) - 1;
			else if (m_historyPos > 0)
				m_historyPos--;
		}
		else if (data->EventKey == ImGuiKey_DownArrow)
		{
			if (m_historyPos != -1 && ++m_historyPos >= static_cast<int>(m_history.size()))
				m_historyPos = -1;
		}

		if (prevPos != m_historyPos)
		{
			const char* text = (m_historyPos >= 0) ? m_history[m_historyPos].c_str() : "";
			data->DeleteChars(0, data->BufTextLen);
			data->InsertChars(0, text);
		}
		return 0;
	}

	case ImGuiInputTextFlags_CallbackCompletion:
	{
		// Locate the start of the word being completed
		const char* wordEnd = data->Buf + data->CursorPos;
		const char* wordStart = wordEnd;
		while (wordStart > data->Buf)
		{
			const char c = wordStart[-1];
			if (c == ' ' || c == '\t' || c == '>')
				break;
			wordStart--;
		}
		std::string word(wordStart, wordEnd);
		if (word.empty())
			return 0;

		// Candidates: command names + cvar names
		std::vector<std::string> candidates;
		for (auto& pair : m_commands)
			if (pair.first.compare(0, word.size(), word) == 0)
				candidates.push_back(pair.first);
		for (const auto& cvar : WorldManager::Get()->getCVars())
			if (cvar.name.compare(0, word.size(), word) == 0)
				candidates.push_back(cvar.name);

		if (candidates.empty())
		{
			printLine(kColEcho, "No match for \"" + word + "\"");
			return 0;
		}

		if (candidates.size() == 1)
		{
			data->DeleteChars(static_cast<int>(wordStart - data->Buf), static_cast<int>(word.size()));
			data->InsertChars(data->CursorPos, candidates[0].c_str());
			data->InsertChars(data->CursorPos, " ");
			return 0;
		}

		// Multiple matches: complete to the longest common prefix, list candidates
		std::string prefix = candidates[0];
		for (size_t i = 1; i < candidates.size(); i++)
		{
			size_t j = 0;
			while (j < prefix.size() && j < candidates[i].size() && prefix[j] == candidates[i][j])
				j++;
			prefix.resize(j);
		}

		if (prefix.size() > word.size())
		{
			data->DeleteChars(static_cast<int>(wordStart - data->Buf), static_cast<int>(word.size()));
			data->InsertChars(data->CursorPos, prefix.c_str());
		}

		std::string list;
		for (auto& candidate : candidates)
			list += candidate + "  ";
		printLine(kColEcho, list);
		m_scrollToBottom = true;
		return 0;
	}
	}

	return 0;
}

// --- Drawing ------------------------------------------------------------------------

void GameConsole::drawScrollback()
{
	if (ImGui::BeginChild("##scrollback", ImVec2(0, -ImGui::GetFrameHeightWithSpacing()), false))
	{
		ImGuiIO& io = ImGui::GetIO();
		const bool focused = ImGui::IsWindowFocused();

		// Clicking a line takes keyboard focus off the input. Typing should
		// still type, so printable characters arriving while the scrollback
		// holds focus are taken from ImGui's queue and handed to the input
		// line, which is told to take focus back. Keeps stealing until the
		// input has inserted them, so nothing typed in between lands at the
		// recycled caret either. Ctrl chords are left alone (Ctrl+C/A below).
		if (m_open && (focused || !m_typedAhead.empty()) && !io.KeyCtrl && !io.InputQueueCharacters.empty())
		{
			bool any = false;
			for (const ImWchar c : io.InputQueueCharacters)
			{
				if (acceptInputChar(c))
				{
					appendUtf8(m_typedAhead, c);
					any = true;
				}
			}
			if (any)
			{
				io.InputQueueCharacters.resize(0);
				m_focusInput = true;
			}
		}

		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4, 1));
		ImGui::PushStyleColor(ImGuiCol_Header,        ImVec4(kColAccent.x, kColAccent.y, kColAccent.z, 0.35f));
		ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(kColAccent.x, kColAccent.y, kColAccent.z, 0.12f));
		ImGui::PushStyleColor(ImGuiCol_HeaderActive,  ImVec4(kColAccent.x, kColAccent.y, kColAccent.z, 0.45f));

		// Whole-line multi-select: click, shift/ctrl-click, drag a box from
		// empty space or from a line, Ctrl+A, Escape or a click in the void
		// to clear.
		const int count = static_cast<int>(m_lines.size());
		ImGuiMultiSelectIO* ms = ImGui::BeginMultiSelect(
			ImGuiMultiSelectFlags_BoxSelect1d | ImGuiMultiSelectFlags_ClearOnEscape |
			ImGuiMultiSelectFlags_ClearOnClickVoid, m_selection.Size, count);
		m_selection.ApplyRequests(ms);

		const float rowH = ImGui::GetTextLineHeight();

		// printLine() keeps every row one text line tall, so rows are uniform
		// and the clipper can skip the off-screen ones.
		ImGuiListClipper clipper;
		clipper.Begin(count);
		if (ms->RangeSrcItem != -1)
			clipper.IncludeItemByIndex(static_cast<int>(ms->RangeSrcItem));

		while (clipper.Step())
		{
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
			{
				const Line& line = m_lines[i];
				const ImVec2 textPos = ImGui::GetCursorScreenPos();

				// The label is drawn separately so its text can never be read
				// as an ImGui ID ("##" is common enough in log output).
				ImGui::PushID(static_cast<int>(line.id));
				ImGui::SetNextItemSelectionUserData(i);
				ImGui::Selectable("##row", m_selection.Contains(line.id), ImGuiSelectableFlags_None, ImVec2(0, rowH));
				ImGui::PopID();

				ImGui::GetWindowDrawList()->AddText(textPos, ImGui::GetColorU32(line.color),
					line.text.c_str(), line.text.c_str() + line.text.size());
			}
		}

		ms = ImGui::EndMultiSelect();
		m_selection.ApplyRequests(ms);

		// Ctrl+C while the scrollback has focus. Routed to this window, so it
		// never competes with the input line's own Ctrl+C.
		if (ImGui::Shortcut(ImGuiMod_Ctrl | ImGuiKey_C))
			copyLines(true);

		if (ImGui::BeginPopupContextWindow("##scrollback_ctx"))
		{
			if (ImGui::MenuItem("Copy", "Ctrl+C", false, m_selection.Size > 0))
				copyLines(true);
			if (ImGui::MenuItem("Copy all"))
				copyLines(false);
			ImGui::Separator();
			if (ImGui::MenuItem("Select all", "Ctrl+A"))
				for (const auto& line : m_lines)
					m_selection.SetItemSelected(line.id, true);
			if (ImGui::MenuItem("Clear selection", "Esc", false, m_selection.Size > 0))
				m_selection.Clear();
			ImGui::Separator();
			if (ImGui::MenuItem("Clear console"))
			{
				m_lines.clear();
				m_selection.Clear();
			}
			ImGui::EndPopup();
		}

		// PageUp/PageDown while typing. When the scrollback itself has focus,
		// ImGui's keyboard nav already pages it (moving the nav cursor too).
		bool pagedThisFrame = false;
		if (!focused)
		{
			const float page = std::max(rowH, ImGui::GetWindowHeight() - rowH * 2.0f);
			if (ImGui::IsKeyPressed(ImGuiKey_PageUp))
			{
				ImGui::SetScrollY(ImGui::GetScrollY() - page);
				pagedThisFrame = true;
			}
			else if (ImGui::IsKeyPressed(ImGuiKey_PageDown))
			{
				ImGui::SetScrollY(ImGui::GetScrollY() + page);
				pagedThisFrame = true;
			}
		}

		// Pin to bottom while the user hasn't scrolled up; force on command.
		// Not on a paging frame: SetScrollY lands next frame, so the scroll
		// position read here still says "at the bottom" and would undo it.
		if (m_scrollToBottom || (!pagedThisFrame && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f))
			ImGui::SetScrollHereY(1.0f);
		m_scrollToBottom = false;

		ImGui::PopStyleColor(3);
		ImGui::PopStyleVar();
	}
	ImGui::EndChild();
}

void GameConsole::draw(float dtMs)
{
	// Slide runs on REAL frame time so the animation is identical during
	// hit-stop / bullet time
	const float slideDurationMs = 150.0f;
	float target = m_open ? 1.0f : 0.0f;
	if (m_slide < target)
		m_slide = std::min(target, m_slide + dtMs / slideDurationMs);
	else if (m_slide > target)
		m_slide = std::max(target, m_slide - dtMs / slideDurationMs);

	if (m_slide <= 0.001f)
		return;

	drainEngineLog();

	const float screenW = static_cast<float>(RenderManager::Get()->getConfiguration().width);
	const float screenH = static_cast<float>(RenderManager::Get()->getConfiguration().height);
	const float height = screenH * 0.45f;

	ImGui::SetNextWindowPos(ImVec2(0.0f, -height * (1.0f - m_slide)));
	ImGui::SetNextWindowSize(ImVec2(screenW, height));

	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.04f, 0.05f, 0.08f, 0.92f));
	ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.02f, 0.03f, 0.05f, 0.90f));
	ImGui::PushStyleColor(ImGuiCol_Separator, kColAccent);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

	if (ImGui::Begin("##GameConsole", nullptr,
		ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar))
	{
		drawScrollback();

		ImGui::Separator();

		// Input line
		ImGui::PushStyleColor(ImGuiCol_Text, kColAccent);
		ImGui::TextUnformatted("]");
		ImGui::PopStyleColor();
		ImGui::SameLine();

		if (m_focusInput)
		{
			ImGui::SetKeyboardFocusHere();
			m_focusInput = false;
		}

		ImGui::PushItemWidth(-1.0f);
		const ImGuiInputTextFlags flags =
			ImGuiInputTextFlags_EnterReturnsTrue |
			ImGuiInputTextFlags_CallbackAlways |
			ImGuiInputTextFlags_CallbackCompletion |
			ImGuiInputTextFlags_CallbackHistory |
			ImGuiInputTextFlags_CallbackCharFilter;

		if (ImGui::InputText("##consoleinput", m_inputBuffer,
			sizeof m_inputBuffer / sizeof *m_inputBuffer, flags, &textEditCallbackStub, this))
		{
			executeCommand(m_inputBuffer);
			clearInputBuffer();
			m_focusInput = true;
		}

		// ImGui's InputText has no menu of its own; Ctrl+V already pastes.
		// Pasted text goes on the END of the line (through m_typedAhead).
		if (ImGui::BeginPopupContextItem("##input_ctx"))
		{
			const char* clip = ImGui::GetClipboardText();
			if (ImGui::MenuItem("Paste", "Ctrl+V", false, clip && *clip))
			{
				// A multi-line clipboard becomes one line; a single-line
				// InputText would otherwise just drop the newlines and glue
				// the lines together.
				for (const char* c = clip; *c; ++c)
				{
					const unsigned char uc = static_cast<unsigned char>(*c);
					if (uc == '\n' || uc == '\t')
						m_typedAhead += ' ';
					else if (uc >= 0x80 || acceptInputChar(uc))
						m_typedAhead += *c;
				}
				m_focusInput = true;
			}
			if (ImGui::MenuItem("Clear line"))
			{
				clearInputBuffer();
				m_focusInput = true;
			}
			ImGui::EndPopup();
		}
		ImGui::PopItemWidth();
	}
	ImGui::End();

	ImGui::PopStyleVar(2);
	ImGui::PopStyleColor(3);
}
