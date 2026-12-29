#include "Lockpicking.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>

#include <IMGUI/imgui.h>
#include <spdlog/spdlog.h>

#include "Engine/Engine.h"
#include "Engine/Input/InputManager.h"
#include "Engine/Sound/SoundManager.h"
#include "Engine/World/WorldManager.h"

#include "Game/Components.h"
#include "Game/IPlayerController.h"

#include "InventoryController.h"
#include "LockpickView.h"
#include "PlayerData.h"

namespace Lockpicking
{
	const char* const PICK_ITEM = "lockpick";

	int g_autoPlay = 0;

	float g_pixelsPerPin = 55.0f;
	float g_looseGain    = 0.0075f;
	float g_bindGain     = 0.0027f;
	float g_bindMaxSpeed = 0.9f;
	float g_windowEasy   = 0.20f;
	float g_windowHard   = 0.09f;
	float g_crossEasy    = 700.0f;
	float g_crossHard    = 500.0f;
	float g_settleMs     = 110.0f;
	float g_slipWear     = 34.0f;
	float g_tripLift     = 0.30f;
}

namespace
{
	using namespace Lockpicking;

	enum LockEvent
	{
		EV_SELECT = 1 << 0,   // the pick moved to another pin
		EV_LIFT   = 1 << 1,   // a pin ground upwards. Never says whether it binds
		EV_GATE   = 1 << 2,   // the binding pin reached its window
		EV_SET    = 1 << 3,
		EV_SLIP   = 1 << 4,   // pushed past the window
		EV_OPEN   = 1 << 5,
		EV_BROKE  = 1 << 6,   // one slip too many
		EV_FALSE  = 1 << 7,   // a false pin let go
		EV_TRIP   = 1 << 8    // a security pin was raised
	};

	// The lock, and nothing about players, sound or drawing: selfTest() runs it
	// bare. Input is in pixels, right and up positive.
	struct LockSim
	{
		int   pins     = 3;
		int   setCount = 0;
		int   selected = 0;
		float half     = 0.1f;            // half the height of the set window
		float crossMs  = 500.0f;          // the least time a pin takes to go through it

		float lift[MAX_PINS]   = {};
		float center[MAX_PINS] = {};      // the lift at which each pin sets
		int   order[MAX_PINS]  = {};      // order[setCount] is the pin that binds

		// The trick pins are the ones 'order' has at its end, past the real ones.
		int      real           = 3;
		PinKind  kind[MAX_PINS] = {};
		unsigned exposed        = 0;      // false pins that have let go once: a bit each

		float lateral   = 0.0f;           // sideways travel not yet a whole pin
		float idleMs    = 0.0f;           // since the pin was last pushed
		float settledMs = 0.0f;
		float lockoutMs = 0.0f;           // the hand recovering after a slip
		bool  inGate    = false;

		float wear           = 0.0f;      // of 100; the lock breaks when it gets there
		bool  indestructible = false;
		bool  impossible     = false;     // the last real pin never sets
		bool  jammed         = false;

		void build(int pinCount, float difficulty, int seed, int alreadySet,
		           float alreadyWorn = 0.0f, bool neverBreaks = false, bool neverOpens = false)
		{
			*this = LockSim();

			wear           = std::max(0.0f, alreadyWorn);
			indestructible = neverBreaks;
			impossible     = neverOpens;
			if (impossible) difficulty = 1.0f;

			pins = irr::core::clamp(pinCount, MIN_PINS, MAX_PINS);
			difficulty = irr::core::clamp(difficulty, 0.0f, 1.0f);
			half = 0.5f * (g_windowEasy + (g_windowHard - g_windowEasy) * difficulty);
			crossMs = std::max(1.0f, g_crossEasy + (g_crossHard - g_crossEasy) * difficulty);

			// The engine's own arithmetic on raw mt19937 output, never a std::
			// distribution: those are not specified to give the same numbers from
			// one library to the next, and this seed lives in save files.
			std::mt19937 rng(static_cast<unsigned int>(seed));

			for (int i = 0; i < pins; ++i)
			{
				center[i] = 0.45f + 0.35f * static_cast<float>(rng() % 1000u) / 999.0f;
				order[i]  = i;
			}
			for (int i = pins - 1; i > 0; --i)
				std::swap(order[i], order[rng() % static_cast<unsigned int>(i + 1)]);

			// Always two real pins or more, so there is still an order to find. A
			// security pin rests with its top at the shear line: it is home already.
			real = pins;
			if (difficulty > TRICK_DIFFICULTY)
			{
				const int security = pins >= 8 ? 2 : pins >= 3 ? 1 : 0;
				const int decoys   = pins >= 8 ? 2 : pins >= 4 ? 1 : 0;

				for (int i = 0; i < security; ++i)
				{
					const int pin = order[--real];
					kind[pin]   = PIN_SECURITY;
					center[pin] = 0.0f;
				}
				for (int i = 0; i < decoys; ++i)
					kind[order[--real]] = PIN_FALSE;
			}

			// Never start under a pin that must not be touched.
			while (kind[selected] == PIN_SECURITY) ++selected;

			// At least one left to do, or there would be nothing to open it with.
			setCount = irr::core::clamp(alreadySet, 0, real - 1);
			for (int i = 0; i < setCount; ++i)
				lift[order[i]] = center[order[i]];
		}

		bool isOpen() const { return setCount >= real; }
		bool isBroken() const { return !indestructible && wear >= 100.0f; }
		bool isOver() const { return isOpen() || isBroken() || jammed; }
		int  binding() const { return isOpen() ? -1 : order[setCount]; }

		bool isSet(int pin) const
		{
			for (int i = 0; i < setCount; ++i)
				if (order[i] == pin) return true;
			return false;
		}

		unsigned step(float right, float up, float dtMs)
		{
			if (isOver()) return 0;

			unsigned    events = 0;
			const float dt     = dtMs / 1000.0f;

			if (lockoutMs > 0.0f)
			{
				lockoutMs -= dtMs;
				right = up = 0.0f;
			}

			// Sideways only counts when it is clearly meant: a push upwards is
			// never perfectly vertical, and drifting off a pin that is almost set
			// would feel like the game's mistake.
			if (fabsf(right) > fabsf(up) * 1.5f)
				lateral += right;
			else if (up != 0.0f)
				lateral *= 0.8f;

			while (fabsf(lateral) >= g_pixelsPerPin)
			{
				const int dir = lateral > 0.0f ? 1 : -1;
				lateral -= dir * g_pixelsPerPin;

				const int next = irr::core::clamp(selected + dir, 0, pins - 1);
				if (next == selected)
				{
					lateral = 0.0f;       // against the end of the keyway
					break;
				}
				selected  = next;
				inGate    = false;
				settledMs = 0.0f;
				idleMs    = 0.0f;
				events   |= EV_SELECT;
			}

			// Everything the pick is not holding falls back.
			for (int i = 0; i < pins; ++i)
				if (i != selected && !isSet(i))
					lift[i] = std::max(0.0f, lift[i] - 6.0f * dt);

			if (isSet(selected))
				return events;

			if (kind[selected] == PIN_SECURITY)
				return events | stepSecurity(right, up, dtMs);

			// A false pin is as stiff as the binding one, which is the trick of it.
			const bool  decoy  = kind[selected] == PIN_FALSE;
			const bool  binds  = decoy || selected == binding();
			const float before = lift[selected];

			float move = up * (binds ? g_bindGain : g_looseGain);
			if (binds)
				move = std::min(move, g_bindMaxSpeed * dt);

			// It drags at the shear line. Without this an ordinary push is through
			// the window sooner than anyone can react to the click.
			if (binds && inGate)
				move = std::min(move, 2.0f * half * dtMs / crossMs);

			idleMs = move > 0.0f ? 0.0f : idleMs + dtMs;

			// Friction holds a binding pin where it was left, for long enough to
			// settle or to think; a loose one has nothing holding it.
			if (!binds)
			{
				if (idleMs > 40.0f) move -= 5.0f * dt;
			}
			else if (idleMs > 450.0f)
				move -= 1.5f * dt;

			float now = irr::core::clamp(before + move, 0.0f, 1.0f);
			lift[selected] = now;

			// One sound per notch climbed.
			const float notch = 0.07f;
			if (floorf(now / notch) > floorf(before / notch))
				events |= EV_LIFT;

			if (!binds)
				return events;

			const float low  = center[selected] - half;
			const float high = center[selected] + half;

			if (decoy && now > high)
				return events | letGo();

			if (now > high)
			{
				// Slipped. The pin drops, and takes the last one set with it.
				lift[selected] = 0.0f;
				if (setCount > 0) --setCount;
				lockoutMs = 350.0f;
				inGate    = false;
				settledMs = 0.0f;
				lateral   = 0.0f;

				if (!indestructible) wear += g_slipWear;
				return events | EV_SLIP | (isBroken() ? EV_BROKE : 0);
			}

			const bool gate = now >= low;
			if (gate && !inGate) events |= EV_GATE;
			inGate = gate;

			// Setting needs the pushing to stop. A tremor only holds it up a little:
			// one stray count of the mouse must not start the wait again.
			if (!gate)
				settledMs = 0.0f;
			else if (now - before < 0.15f * dt)
				settledMs += dtMs;
			else
				settledMs = std::max(0.0f, settledMs - dtMs);

			if (settledMs >= g_settleMs && (decoy || (impossible && setCount == real - 1)))
				return events | letGo();

			if (settledMs >= g_settleMs)
			{
				lift[selected] = center[selected];
				++setCount;
				inGate    = false;
				settledMs = 0.0f;
				events   |= EV_SET;
				if (isOpen()) events |= EV_OPEN;
			}

			return events;
		}

		// It clicked, and it seemed to hold.
		unsigned letGo()
		{
			lift[selected] = 0.0f;
			exposed  |= 1u << selected;
			lockoutMs = 220.0f;
			inGate    = false;
			settledMs = 0.0f;
			return EV_FALSE;
		}

		unsigned stepSecurity(float right, float up, float dtMs)
		{
			// Passing under it with a hand that is not quite level is not raising it.
			if (fabsf(right) > fabsf(up) * 1.5f) up = 0.0f;

			float move = up * g_looseGain;
			idleMs = move > 0.0f ? 0.0f : idleMs + dtMs;
			if (idleMs > 40.0f) move -= 5.0f * dtMs / 1000.0f;

			lift[selected] = irr::core::clamp(lift[selected] + move, 0.0f, g_tripLift);
			if (lift[selected] < g_tripLift) return 0;

			// Every pin drops. On a lock that must stay pickable that is the whole of it.
			setCount = 0;
			lateral  = 0.0f;
			if (indestructible)
			{
				lift[selected] = 0.0f;
				lockoutMs      = 500.0f;
			}
			else
				jammed = true;

			return EV_TRIP;
		}
	};

	// A hand on the mouse. Knows only what a player can tell: whether the pin it
	// is lifting feels stiff, that it has clicked, some reaction time ago, and which
	// pins are security pins, from the look of them.
	struct Hand
	{
		bool     careful    = true;    // stops at the click, if not at once
		bool     looks      = true;    // leaves security pins alone
		unsigned loose    = 0;         // pins felt and found loose
		int      lastSet  = -1;
		float    gateMs   = 0.0f;

		void play(const LockSim& s, float dtMs, float& right, float& up)
		{
			right = up = 0.0f;
			const float dt = dtMs / 1000.0f;

			if (s.setCount != lastSet)     // a new pin binds: all bets off
			{
				lastSet = s.setCount;
				loose   = 0;
			}
			if (s.lockoutMs > 0.0f || s.isOver()) return;

			const int pin = s.selected;

			if (!s.isSet(pin) && pin != s.binding() && s.kind[pin] != PIN_FALSE && s.lift[pin] > (looks ? 0.12f : 0.5f))
				loose |= 1u << pin;

			loose |= s.exposed;            // caught once, never tried again
			if (looks)
				for (int i = 0; i < s.pins; ++i)
					if (s.kind[i] == PIN_SECURITY) loose |= 1u << i;

			if (s.isSet(pin) || (loose & (1u << pin)))
			{
				// The nearest pin not yet ruled out.
				int best = -1;
				for (int i = 0; i < s.pins; ++i)
				{
					if (s.isSet(i) || (loose & (1u << i))) continue;
					if (best < 0 || std::abs(i - pin) < std::abs(best - pin)) best = i;
				}
				if (best >= 0) right = (best > pin ? 700.0f : -700.0f) * dt;
				gateMs = 0.0f;
				return;
			}

			gateMs = s.inGate ? gateMs + dtMs : 0.0f;

			// It must not use where the pin sets: the lock would pass its test and
			// still be beyond a player. A rough hand hears the click too late.
			if (gateMs > (careful ? 300.0f : 800.0f)) return;
			up = (careful ? 300.0f : 500.0f) * dt;
		}
	};

	// --- The session -------------------------------------------------------------

	struct Session
	{
		bool     active   = false;
		bool     practice = false;
		entityid lock     = 0;
		LockSim  sim;
		Hand     hand;

		irr::core::vector2df mouse;        // accumulated since the last step
		irr::core::vector3df stoodAt;

		int   health     = 0;
		bool  keysReady  = false;          // the keys held on the way in were let go
		float endMs      = -1.0f;          // counting down once open, broken or jammed, < 0 before
		float liftMs     = 0.0f;           // until the next lift sound may play
		float shakeMs    = 0.0f;
		float totalMs    = 0.0f;
		int   slips      = 0;
	};

	Session s_session;

	// What the seat is owned by; only its address matters.
	char s_owner = 0;

	const char* const kTick   = "content/sound/effect/lockpick/tick.wav";
	const char* const kLift   = "content/sound/effect/lockpick/scrape.wav";
	const char* const kGate   = "content/sound/effect/lockpick/gate.wav";
	const char* const kSet    = "content/sound/effect/lockpick/set.wav";
	const char* const kSlip   = "content/sound/effect/lockpick/slip.wav";
	const char* const kBreak  = "content/sound/effect/lockpick/snap.wav";
	const char* const kOpen   = "content/sound/effect/lockpick/open.wav";
	const char* const kFalse  = "content/sound/effect/lockpick/false.wav";
	const char* const kJam    = "content/sound/effect/lockpick/jam.wav";

	void play(const char* file, float volume, float speed = 1.0f)
	{
		if (SoundManager::Get())
			SoundManager::Get()->sound()->play2D(file, false, 0, volume, nullptr, false, speed);
	}

	void precache()
	{
		if (!SoundManager::Get()) return;

		for (const char* file : { kTick, kLift, kGate, kSet, kSlip, kBreak, kOpen, kFalse, kJam })
			SoundManager::Get()->sound()->getSoundSource(file, true);
	}

	InventoryController* inventory()
	{
		return g_PlayerController ? g_PlayerController->inventoryController() : nullptr;
	}

	bool hasPick()
	{
		auto* inv = inventory();
		return inv && inv->itemCount(PICK_ITEM) > 0;
	}

	bool playerPosition(irr::core::vector3df& out)
	{
		auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
		if (!player.isValid() || !player.hasComponent<TransformComponent>()) return false;

		out = player.getComponent<TransformComponent>().getPosition();
		return true;
	}

	// Null when the lock has gone, or never had a script.
	ScriptComponent* lockScript(entityid id)
	{
		auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);
		if (!entity.isValid() || !entity.hasComponent<ScriptComponent>()) return nullptr;

		return &entity.getComponent<ScriptComponent>();
	}

	void report()
	{
		if (s_session.practice) return;

		auto* script = lockScript(s_session.lock);
		if (!script) return;

		script->vars["lock_set"] = encodeScriptValue(AS_DATA_TYPE::INT, &s_session.sim.setCount);
		script->vars["lock_wear"] = encodeScriptValue(AS_DATA_TYPE::FLOAT, &s_session.sim.wear);

		const bool yes = true;
		if (s_session.sim.isOpen())
			script->vars["lock_picked"] = encodeScriptValue(AS_DATA_TYPE::BOOL, &yes);
		if (s_session.sim.isBroken())
			script->vars["lock_broken"] = encodeScriptValue(AS_DATA_TYPE::BOOL, &yes);
		if (s_session.sim.jammed)
			script->vars["lock_jammed"] = encodeScriptValue(AS_DATA_TYPE::BOOL, &yes);
	}

	bool start(bool practice, entityid lock, int pins, float difficulty, int seed, int setPins,
	           float wear, bool indestructible, bool impossible)
	{
		if (s_session.active || !g_PlayerController) return false;

		// Hold the view exactly where it is: the arcs stay wide open and the mouse
		// is ours, so nothing turns it.
		PlayerMount seat;
		if (!g_PlayerController->mount(seat, &s_owner)) return false;

		s_session          = Session();
		s_session.active   = true;
		s_session.practice = practice;
		s_session.lock     = lock;
		s_session.health   = g_PlayerData.currentHealth;
		s_session.sim.build(pins, difficulty, seed, setPins, wear, indestructible, impossible);
		playerPosition(s_session.stoodAt);

		precache();
		LockpickView::preload();
		play(kGate, 0.5f, 0.8f);

		spdlog::info("lockpick: begin{} pins={} ({} real) difficulty={:.2f} seed={} set={} wear={:.0f}{}{}",
			practice ? " (practice)" : "", s_session.sim.pins, s_session.sim.real, impossible ? 1.0f : difficulty, seed, s_session.sim.setCount,
			s_session.sim.wear, indestructible ? " indestructible" : "", impossible ? " impossible" : "");
		return true;
	}

	void finish(const char* why)
	{
		if (!s_session.active) return;

		spdlog::info("lockpick: {} after {:.1f}s, {}/{} pins set, {} slips, wear {:.0f}", why,
			s_session.totalMs / 1000.0f, s_session.sim.setCount, s_session.sim.real, s_session.slips,
			s_session.sim.wear);

		s_session.active = false;

		if (g_PlayerController)
			g_PlayerController->dismount(&s_owner);   // no-op if the seat already went
	}

	// Anything that means "I need my legs": it must never take a second key press
	// to get away from a lock.
	bool wantsOut()
	{
		auto* input = InputManager::Get();

		bool held = false;
		for (const char* action : { "use", "forward", "backward", "strafel", "strafer", "jump" })
			held = held || input->isActionPressed(action);

		// The keys that brought the player here are probably still down.
		if (!held) s_session.keysReady = true;

		return held && s_session.keysReady;
	}
}

namespace Lockpicking
{
	bool active() { return s_session.active; }

	bool begin(entityid lock, int pins, float difficulty, int seed, int setPins,
	           float wear, bool indestructible, bool impossible)
	{
		if (isPropHandle(lock) || !lockScript(lock)) return false;
		if (!hasPick()) return false;
		if (!indestructible && wear >= 100.0f) return false;

		return start(false, lock, pins, difficulty, seed, setPins, wear, indestructible, impossible);
	}

	bool beginPractice(int pins, float difficulty, bool impossible)
	{
		return start(true, 0, pins, difficulty, static_cast<int>(std::random_device{}() & 0x7fffffff), 0,
		             0.0f, false, impossible);
	}

	void cancel(const char* why) { finish(why); }

	void reset()
	{
		finish("reset");
		LockpickView::destroy();
	}

	void feedMouse(const irr::core::vector2df& delta)
	{
		s_session.mouse += delta;
	}

	void update(float dtMs)
	{
		if (!s_session.active) return;

		// Death and noclip end the seat from the player's side.
		if (!g_PlayerController || g_PlayerController->mountOwner() != &s_owner)
		{
			finish("lost the seat");
			return;
		}

		if (!s_session.practice && !lockScript(s_session.lock))
		{
			finish("lock is gone");
			return;
		}

		// Blown away from the lock, carried off by a lift, or in another level.
		irr::core::vector3df position;
		if (!playerPosition(position) || position.getDistanceFrom(s_session.stoodAt) > 1.0f)
		{
			finish("moved away");
			return;
		}

		if (g_PlayerData.currentHealth < s_session.health)
		{
			play(kSlip, 0.5f);
			finish("hurt");
			return;
		}
		s_session.health = g_PlayerData.currentHealth;

		s_session.shakeMs = std::max(0.0f, s_session.shakeMs - dtMs);

		const irr::core::vector2df mouse = s_session.mouse;
		s_session.mouse.set(0.0f, 0.0f);

		// Open, broken or jammed: a beat to see it, then the hands are free.
		if (s_session.endMs >= 0.0f)
		{
			s_session.endMs -= dtMs;
			if (s_session.endMs < 0.0f) finish(s_session.sim.isOpen() ? "opened" : s_session.sim.jammed ? "lock jammed" : "lock broke");
			return;
		}

		s_session.totalMs += dtMs;

		if (inventory() && inventory()->isInventoryDisplaying())
		{
			finish("panel opened");
			return;
		}

		// Typing in the console is not running away.
		if (!Engine::Get()->isDebugConsoleVisible() && wantsOut())
		{
			finish("backed out");
			return;
		}

		float right = -mouse.X, up = mouse.Y;
		s_session.hand.looks = g_autoPlay != 2;
		if (g_autoPlay != 0)
			s_session.hand.play(s_session.sim, dtMs, right, up);

		LockSim&       sim    = s_session.sim;
		const unsigned events = sim.step(right, up, dtMs);

		if (events & EV_SELECT) play(kTick, 0.25f, 0.7f);

		// The same for every pin, or the ear would find the binding one without
		// trying. Rises towards the line, to tell how close it is. Spaced out
		// because a loose pin climbs its notches much faster, and the pile-up of
		// sounds would give it away.
		s_session.liftMs = std::max(0.0f, s_session.liftMs - dtMs);
		if ((events & EV_LIFT) && s_session.liftMs <= 0.0f)
		{
			play(kLift, 0.6f, 0.75f + 0.55f * std::min(1.0f, sim.lift[sim.selected] / std::max(sim.center[sim.selected], 0.45f)));
			s_session.liftMs = 75.0f;
		}

		if (events & EV_GATE)   play(kGate, 0.8f);
		if (events & EV_SET)    play(kSet, 0.9f);

		if (events & EV_FALSE)  play(kFalse, 0.9f);

		if (events & (EV_SET | EV_SLIP | EV_TRIP))
			report();

		if (events & EV_OPEN)
		{
			play(kOpen, 0.9f);
			s_session.endMs = 350.0f;
			return;
		}

		if (events & EV_SLIP)
		{
			play(kSlip, 0.9f);
			s_session.shakeMs = 220.0f;
			++s_session.slips;
		}

		if (events & EV_TRIP)
		{
			play(kJam, 1.0f);
			spdlog::info("lockpick: security pin {} raised", sim.selected + 1);
			s_session.shakeMs = 220.0f;
			if (sim.jammed) s_session.endMs = 700.0f;   // long enough to see which pin did it
		}

		if (events & EV_BROKE)
		{
			play(kBreak, 1.0f);
			s_session.endMs = 350.0f;
		}
	}

	// --- Drawing -----------------------------------------------------------------
	// The lock itself is LockpickView's. In the middle of the screen, but with no
	// dimming and nothing behind it: the player must still be able to see the room.

	void updateUI()
	{
		const LockSim& sim = s_session.sim;

		LockpickView::State state;
		state.pins     = sim.pins;
		state.selected = sim.selected;
		state.lean     = irr::core::clamp(sim.lateral / g_pixelsPerPin, -1.0f, 1.0f);
		state.open     = sim.isOpen();
		state.dead     = sim.isBroken() || sim.jammed;
		state.shake    = s_session.shakeMs / 220.0f;
		for (int i = 0; i < sim.pins; ++i)
		{
			state.lift[i]   = sim.lift[i];
			state.center[i] = sim.center[i];
			state.set[i]    = sim.isSet(i);
			state.kind[i]   = sim.kind[i];
		}

		// Called when nothing is being picked too, for the last lock to fade out.
		const LockpickView::Layout at = LockpickView::draw(state, s_session.active);
		if (at.alpha <= 0.0f) return;

		// Under it: what the lock has left, and how to leave.
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		ImDrawList* dl   = ImGui::GetForegroundDrawList(const_cast<ImGuiViewport*>(viewport));
		ImFont*     font = ImGui::GetFont();

		const float s     = viewport->Size.y / 1080.0f;
		const auto  shade = [&](int r, int g, int b, float a = 1.0f)
		{
			return IM_COL32(r, g, b, static_cast<int>(255.0f * a * at.alpha + 0.5f));
		};
		const auto text = [&](const char* line, float y, ImU32 colour)
		{
			const float fs = 18.0f * s;
			const float x  = at.centreX - font->CalcTextSizeA(fs, FLT_MAX, 0.0f, line).x * 0.5f;
			dl->AddText(font, fs, ImVec2(x + 1.5f * s, y + 1.5f * s), shade(0, 0, 0, 0.8f), line);
			dl->AddText(font, fs, ImVec2(x, y), colour, line);
		};

		if (!sim.indestructible)
		{
			const float w = 150.0f * s, h = 6.0f * s;
			const float left = irr::core::clamp(1.0f - sim.wear / 100.0f, 0.0f, 1.0f);
			const ImVec2 from(at.centreX - w * 0.5f, at.bottom);
			dl->AddRectFilled(ImVec2(from.x - 2.0f * s, from.y - 2.0f * s),
			                  ImVec2(from.x + w + 2.0f * s, from.y + h + 2.0f * s), shade(0, 0, 0, 0.7f), 2.0f * s);
			dl->AddRectFilled(from, ImVec2(from.x + w * left, from.y + h),
			                  left < 0.4f ? shade(214, 92, 70) : shade(170, 184, 184), 1.0f * s);
		}

		text(state.open ? "OPEN" : sim.jammed ? "LOCK JAMMED" : state.dead ? "LOCK BROKEN"
		     : s_session.practice ? "PRACTICE - MOVE TO BACK OUT" : "MOVE TO BACK OUT",
		     at.bottom + 14.0f * s,
		     state.open ? shade(77, 196, 154) : state.dead ? shade(214, 92, 70) : shade(196, 208, 208));
	}

	// --- Self test ---------------------------------------------------------------

	std::string selfTest()
	{
		const float dt    = 1000.0f / 60.0f;
		const int   locks = 500;

		std::string out;
		bool        pass = true;

		auto run = [&](bool careful, bool indestructible, int pins, float difficulty,
		               int& opened, int& broken, float& seconds, float& slips)
		{
			opened = broken = 0;
			float totalMs = 0.0f;
			int   totalSlips = 0;

			for (int seed = 1; seed <= locks; ++seed)
			{
				LockSim sim;
				Hand    hand;
				hand.careful = careful;
				sim.build(pins, difficulty, seed, 0, 0.0f, indestructible);

				float ms = 0.0f;
				while (!sim.isOver() && ms < 60000.0f)
				{
					float right, up;
					hand.play(sim, dt, right, up);
					if (sim.step(right, up, dt) & EV_SLIP) ++totalSlips;
					ms += dt;
				}
				if (sim.isOpen()) { ++opened; totalMs += ms; }
				if (sim.isBroken()) ++broken;
			}
			seconds = opened ? totalMs / opened / 1000.0f : 0.0f;
			slips   = static_cast<float>(totalSlips) / locks;
		};

		const struct { int pins; float difficulty; } cases[] =
			{ {2, 0.0f}, {3, 0.3f}, {4, 0.6f}, {5, 1.0f}, {10, 0.5f}, {10, 0.6f}, {10, 1.0f} };

		for (const auto& c : cases)
		{
			int opened, broken; float seconds, slips;
			char line[160];

			run(true, false, c.pins, c.difficulty, opened, broken, seconds, slips);
			pass = pass && opened == locks && slips == 0.0f;
			snprintf(line, sizeof(line), "%d pins d%.1f: careful %d/%d open, %.1fs, %.2f slips",
			         c.pins, c.difficulty, opened, locks, seconds, slips);
			out += line;

			run(false, false, c.pins, c.difficulty, opened, broken, seconds, slips);
			pass = pass && slips > 0.0f;
			snprintf(line, sizeof(line), " | rough %d open, %d broke, %.2f slips", opened, broken, slips);
			out += line;

			run(false, true, c.pins, c.difficulty, opened, broken, seconds, slips);
			pass = pass && broken == 0;
			snprintf(line, sizeof(line), " | indestructible %d open, %d broke\n", opened, broken);
			out += line;
		}

		// A half-picked lock rebuilt from (seed, set) must be the same lock.
		for (int seed = 1; seed <= locks; ++seed)
		{
			LockSim a, b;
			a.build(5, 0.5f, seed, 0);
			b.build(5, 0.5f, seed, 3);
			for (int i = 0; i < 5; ++i)
				pass = pass && a.order[i] == b.order[i] && a.center[i] == b.center[i];
			pass = pass && b.setCount == 3 && b.isSet(a.order[2]) && b.binding() == a.order[3];
		}

		// Trick pins: which locks have them, and what each does.
		int jams = 0, relocks = 0, swept = 0, letGo = 0;
		for (int seed = 1; seed <= locks; ++seed)
		{
			for (int pins = MIN_PINS; pins <= MAX_PINS; ++pins)
			{
				LockSim plain, tricky;
				plain.build(pins, TRICK_DIFFICULTY, seed, 0);
				tricky.build(pins, 0.8f, seed, 99);
				pass = pass && plain.real == pins && tricky.real >= std::min(pins, 2) && !tricky.isOpen()
				    && (pins < 3 || tricky.real < pins) && tricky.kind[tricky.selected] != PIN_SECURITY;
				for (int i = 0; i < pins; ++i)
					pass = pass && plain.kind[i] == PIN_NORMAL && (tricky.kind[i] == PIN_NORMAL || !tricky.isSet(i));
			}

			// Raised on purpose, with pins already set: jams, or only drops them.
			for (bool indestructible : { false, true })
			{
				LockSim sim;
				sim.build(10, 0.8f, seed, 4, 0.0f, indestructible);
				sim.selected = sim.order[9];
				unsigned seen = 0;
				for (int i = 0; i < 60 && !(seen & EV_TRIP); ++i) seen |= sim.step(0.0f, 4.0f, dt);
				pass = pass && (seen & EV_TRIP) && sim.setCount == 0 && sim.wear == 0.0f && sim.jammed == !indestructible;
				(indestructible ? relocks : jams) += (seen & EV_TRIP) ? 1 : 0;
			}

			// The pick drawn from end to end by a hand that also drifts up.
			LockSim sweep;
			sweep.build(10, 0.8f, seed, 0);
			unsigned seen = 0;
			for (int i = 0; i < 120; ++i) seen |= sweep.step(i < 60 ? 12.0f : -12.0f, 5.0f, dt);
			pass = pass && !(seen & EV_TRIP);
			swept += (seen & EV_TRIP) ? 0 : 1;

			// A false pin, held still at its click like a real one.
			LockSim decoy;
			decoy.build(10, 0.8f, seed, 2);
			const int pin = decoy.selected = decoy.order[7];
			seen = 0;
			for (int i = 0; i < 600 && !(seen & EV_FALSE); ++i) seen |= decoy.step(0.0f, decoy.inGate ? 0.0f : 1.5f, dt);
			pass = pass && decoy.kind[pin] == PIN_FALSE && (seen & EV_GATE) && (seen & EV_FALSE) && !(seen & (EV_SET | EV_SLIP))
			    && decoy.setCount == 2 && decoy.wear == 0.0f && !decoy.isSet(pin);
			letGo += (seen & EV_FALSE) ? 1 : 0;
		}

		// An impossible lock, worked by a hand that knows where the pins are and makes
		// no mistakes: it gets to the last pin, over and over, and never past it.
		int refused = 0, opened = 0;
		for (int seed = 1; seed <= locks; ++seed)
		{
			const int pins = MIN_PINS + seed % MAX_PINS;

			LockSim sim, hardest;
			sim.build(pins, 0.0f, seed, 99, 0.0f, true, true);
			hardest.build(pins, 1.0f, seed, 0);
			pass = pass && sim.setCount == sim.real - 1 && sim.real == hardest.real && sim.half == hardest.half;

			sim.build(pins, 0.0f, seed, 0, 0.0f, true, true);
			int drops = 0;
			for (int i = 0; i < 3600 && !sim.isOver(); ++i)
			{
				sim.selected = sim.binding();
				const unsigned seen = sim.step(0.0f, sim.inGate ? 0.0f : 6.0f, dt);
				if ((seen & EV_FALSE) && sim.setCount == sim.real - 1) ++drops;
			}
			refused += drops > 1 ? 1 : 0;
			opened  += sim.isOpen() ? 1 : 0;
		}
		pass = pass && refused == locks && opened == 0;

		char line[160];
		snprintf(line, sizeof(line), "impossible, of %d: %d refused at the last pin, %d opened\n", locks, refused, opened);
		out += line;

		snprintf(line, sizeof(line), "trick pins, of %d: %d jammed, %d indestructible relocked, %d swept past safely, %d false let go\n",
		         locks, jams, relocks, swept, letGo);
		out += line;

		return out + (pass ? "PASS" : "FAIL");
	}
}
