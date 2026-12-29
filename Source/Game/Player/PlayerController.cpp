#include "PlayerController.h"
#include "CameraFX.h"

#include "Engine/Engine.h"
#include "Engine/World/WorldManager.h"

#include <fstream>
#include <cmath>
#include <algorithm>   // clamp in applyPlayerState

#include "Game/Item/ItemDatabase.h"
#include "Game/Physics/PhysicsSurfaces.h"   // per-surface impact sounds for the landing thump
#include "Game/Skill/SkillSystem.h"

#include "PlayerData.h"
#include "Game/Components/ItemComponent.h"
#include "Lockpicking.h"
#include "ThrownDynamite.h"
#include "Weapon/Weapon_Bow.h"

//#define DISPLAY_PLAYER_STATS

// g_PlayerController is DEFINED in IPlayerController.cpp — it is typed on the
// interface now, not on this class.
PlayerData g_PlayerData;
CameraFX g_CameraFX;

// Per-frame swim diagnostics to swim_trace.log, toggled by the swim_trace
// console command. A plain global rather than a cvar: cvars are cleared on
// scene load. TEMPORARY -- remove once the surfacing bounce is understood.
bool g_swimTrace = false;

// setpos console command. Queued here and consumed at the top of update():
// the controller owns both the capsule and the camera yaw, so the teleport has
// to land inside it rather than poking the transform from outside.
static bool  s_setPosPending = false;
static float s_setPosX = 0.0f, s_setPosY = 0.0f, s_setPosZ = 0.0f, s_setPosYaw = 0.0f;
void PlayerSetPos(float x, float y, float z, float yaw)
{
	s_setPosPending = true;
	s_setPosX = x; s_setPosY = y; s_setPosZ = z; s_setPosYaw = yaw;
}

// m_playerVelocity's X/Z are relative to the camera yaw. These are the same
// rotation the displacement step in update() applies, and its inverse.
static irr::core::vector3df viewToWorld(const irr::core::vector3df& v, float yawDegrees)
{
	const float s = sinf(yawDegrees * irr::core::DEGTORAD), c = cosf(yawDegrees * irr::core::DEGTORAD);
	return irr::core::vector3df(v.Z * s + v.X * c, v.Y, v.Z * c - v.X * s);
}

static irr::core::vector3df worldToView(const irr::core::vector3df& v, float yawDegrees)
{
	const float s = sinf(yawDegrees * irr::core::DEGTORAD), c = cosf(yawDegrees * irr::core::DEGTORAD);
	return irr::core::vector3df(v.X * c - v.Z * s, v.Y, v.X * s + v.Z * c);
}

// Where the player's hands hold a rope: about the top of the chest.
static irr::core::vector3df ropeGrip(physx::PxController& controller)
{
	const physx::PxExtendedVec3 p = controller.getPosition();
	return irr::core::vector3df(static_cast<float>(p.x), static_cast<float>(p.y) + 0.5f, static_cast<float>(p.z));
}

#define vec3_t PxVec3


using namespace irr::core;
using namespace physx;

const float
	g_sensitivity      = 0.09f,

	// How strongly mouse sensitivity follows the zoom while a sight is raised.
	// 1.0 = fully zoom-proportional: a given mouse movement sweeps the same
	// distance ACROSS THE SCREEN however far the view is magnified, which is what
	// makes a scope feel like the same mouse at a longer focal length rather than
	// like a twitchier one. 0.0 disables the scaling entirely; values between the
	// two leave scoped aim deliberately quicker than true proportionality.
	g_adsSensitivityCoeff = 1.0f,

	g_topAngle         = -89.5f,
	g_bottomAngle      =  89.5f,
	g_walkSpeed        =  6.5f,   // units/sec — normal ground speed
	g_sprintSpeed      =  8.5f,   // units/sec — sprint
	g_crouchSpeed      =  4.0f,   // units/sec — crouched
	g_jumpSpeed        =  9.0f,   // units/sec: initial upward velocity (apex ~1.76 u)
	g_gravity          = 23.0f,   // units/sec² — base downward acceleration (rising)
	g_fallGravityMult  =  1.5f,   // extra gravity while falling — snappier, less floaty arc
	g_climbSpeed       =  3.0f,   // units/sec — ladder climb rate (CONTENT_LADDER brushes)
	g_swimSpeed        =  5.5f,   // units/sec — swim drive ALONG THE LOOK VECTOR
	g_swimSprintMult   =  1.45f,  // sprint underwater. A swim that is always
	                              // slower than a walk reads as a punishment
	g_swimAccel        =  8.0f,   // sv_accelerate equivalent for the swim drive

	// Water drag, 1/sec. Applied to the WHOLE velocity vector while swimming —
	// horizontal included, which is what gives water its viscosity at any depth.
	// Exponential so it damps a high-speed entry hard without ever reversing the
	// sign at a long frame.
	g_swimFriction     =  2.6f,

	// Vertical drive (jump / crouch). These ACCELERATE toward a target rate.
	// The old code SET velocity.Y outright, which has no weight to it at all —
	// rising and sinking felt like riding a lift, not like swimming.
	g_swimVertAccel    = 16.0f,   // units/sec²
	g_swimVertSpeed    =  4.5f,   // units/sec — cap on the driven vertical rate

	// Buoyancy: a spring toward a rest height just above the waterline, faded
	// out with depth so DEEP water stays neutrally buoyant (you can hold a depth
	// and look around) while the SURFACE is a real top you bob against.
	//
	// Without this the water has no top whatsoever: you could swim upward
	// forever, and the instant the chest test dropped out you hung in mid-air.
	g_swimBuoyancy     = 14.0f,   // units/sec² per unit below the rest line
	g_swimFloatSpeed   =  2.2f,   // units/sec — cap on the buoyant rise alone
	g_swimSurfaceBand  =  1.6f,   // units below the rest line over which it fades
	g_swimEyeRest      =  0.12f,  // the eye floats this far ABOVE the waterline,
	                              // so floating idle keeps your head OUT of the
	                              // water and you must swim DOWN to submerge
	g_swimSurfacePull  = 10.0f,   // units/sec² pulling the eye back down once it
	                              // rises past the rest line — the surface tension
	                              // that stops a held jump walking you out of the
	                              // pool and into a mid-air hover
	g_swimSurfaceArrive =  4.0f,  // 1/sec — rising toward the rest line, upward
	                              // speed is capped at (distance left * this), so
	                              // the eye ARRIVES at the waterline instead of
	                              // overshooting it. The pull above is weaker than
	                              // the held-jump drive, so on its own it could
	                              // never stop a rise: the chest cleared the
	                              // water, the swim flag dropped, and gravity
	                              // dunked the player straight back under

	// Water jump: the hop that gets you out at a ledge. Without it the swim flag
	// simply drops at the lip, gravity returns, and the player bobs against the
	// edge with no input that helps.
	g_swimClimbSpeed   = 10.2f,   // units/sec — upward kick
	g_swimClimbPush    =  5.0f,   // units/sec — forward push over the lip

	// Diving in from height. The entry speed is clamped so a long plunge punches
	// in hard but does not carry the player to the bottom before drag bites.
	g_swimEntryClamp   = 14.0f,   // units/sec — max downward speed carried in

	// Wading: a grounded jump taken while chest-deep. Heavily damped, but the
	// alternative — what this used to do — is that jump does nothing at all in
	// water you are standing up in, which reads as the water being sticky.
	g_swimWadeJumpMult =  0.7f,
	g_groundAccel      = 10.0f,   // GoldSrc sv_accelerate equivalent
	g_groundFriction   =  8.0f,   // GoldSrc sv_friction equivalent (default, overridden per material)
	g_airAccel         = 16.0f,   // air acceleration — responsive air steering
	g_airSpeedCap      =  5.7f,   // max units/sec gainable per direction in air (bounded boomer-style)
	g_noclipSpeed      = 24.0f,   // units/sec: a debug fly speed, independent of the walk tuning
	g_noclipFastSpeed  = 30.0f,   // units/sec: the same with sprint held
	g_headBobFrequency = 10.0f,
	g_headBobAmplitude =  0.03f;

bool g_hasFallen = false;
bool g_isOnSurface = false;
bool g_used = false;

int g_lastJumpTime = 0;
int g_lastStepTime = 0;
 
float g_headBobTimer = 0.0f;
float g_lastHeadBobValue = 0.0f;

// Friction per E_MANAGED_MATERIAL (index matches enum order).
// MAT_GLASS covers ice textures — intentionally low for slick surfaces.
static const float g_materialFriction[] = {
	8.0f,   // MAT_INVALID  — fallback, same as stone
	8.0f,   // MAT_EARTH    — soil/grass, good grip
	8.0f,   // MAT_GRAVEL   — loose but grippy
	5.0f,   // MAT_WATER    — slippery
	8.0f,   // MAT_STONE    — concrete/brick, normal
	6.0f,   // MAT_METAL    — somewhat slippery
	1.0f,   // MAT_GLASS    — glass/ice, very slippery
	8.0f,   // MAT_CARPET   — high grip
	8.0f,   // MAT_WOOD     — normal
	7.0f,   // MAT_FLESH    — gore/organic, a little slick
};

// Indexed straight by the ground material, so one row per material or the
// lookup reads past the end. Adding a material without a row here must not
// compile (MAT_FLESH was missed once).
static_assert(sizeof(g_materialFriction) / sizeof(g_materialFriction[0]) ==
              std::tuple_size<decltype(g_managedMaterialName)>::value,
              "g_materialFriction needs one entry per E_MANAGED_MATERIAL (see g_managedMaterialName)");

// The ground surface is passed in rather than read back off g_PlayerController:
// that handle is typed on IPlayerController now, and the cached surface is this
// controller's own state anyway.
void DisplayPlayerStats(E_MANAGED_MATERIAL groundMaterial)
{
	{
		auto windowWidth = 320, windowHeight = 320;
		ImGui::SetNextWindowSize(ImVec2(static_cast<float>(windowWidth), static_cast<float>(windowHeight)));
		ImGui::SetNextWindowPos(ImVec2(0, 250));

		auto& ent_player = WorldManager::Get()->managerSystem()->getEntityByName("player");
		auto& transform = ent_player.getComponent<TransformComponent>();
		auto& camera = ent_player.getComponent<CameraComponent>();
		auto& physics = ent_player.getComponent<CCTComponent>();

		if (ImGui::Begin("PlayerInfo", reinterpret_cast<bool*>(1),
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
			ImGuiWindowFlags_NoResize))
		{
			ImGui::Text("NDE PX %f", transform.position.X);
			ImGui::Text("NDE PY %f", transform.position.Y);
			ImGui::Text("NDE PZ %f", transform.position.Z);

			ImGui::Spacing();

			ImGui::Text("CAM PX %f", camera.camera->getPosition().X);
			ImGui::Text("CAM PY %f", camera.camera->getPosition().Y);
			ImGui::Text("CAM PZ %f", camera.camera->getPosition().Z);

			ImGui::Spacing();

			ImGui::Text("CCT PX %f", physics.controller->getPosition().x);
			ImGui::Text("CCT PY %f", physics.controller->getPosition().y);
			ImGui::Text("CCT PZ %f", physics.controller->getPosition().z);

			ImGui::Spacing();

			// Reads the grounded branch's cached result rather than casting its own
			// ray, so the overlay shows exactly what movement and footsteps are using.
			ImGui::Text("MAT %s", Engine::Get()->getMaterialBuilder().getMaterialName(
				groundMaterial).c_str());



			ImGui::End();
		}
	}
}

void DisplayStaminaBar(float currentStamina, float maxStamina)
{
	// // Get screen dimensions for positioning
	// ImGuiIO& io = ImGui::GetIO();
	// float windowWidth = 250.0f;
	// float windowHeight = 60.0f;
	
	// // Position in bottom-left corner with some padding
	// ImGui::SetNextWindowPos(ImVec2(10, io.DisplaySize.y - windowHeight - 300));
	// ImGui::SetNextWindowSize(ImVec2(windowWidth, windowHeight));
	
	// // Create window with minimal decoration
	// if (ImGui::Begin("Stamina", nullptr, 
	// 	ImGuiWindowFlags_NoTitleBar | 
	// 	ImGuiWindowFlags_NoResize | 
	// 	ImGuiWindowFlags_NoMove | 
	// 	ImGuiWindowFlags_NoSavedSettings))
	// {
	// 	// Stamina label
	// 	ImGui::Text("Stamina");
		
	// 	// Calculate stamina percentage for progress bar
	// 	float staminaPercent = currentStamina / maxStamina;
		
	// 	// Color based on stamina level (green -> yellow -> red)
	// 	ImVec4 barColor;
	// 	if (staminaPercent > 0.6f) {
	// 		barColor = ImVec4(0.0f, 1.0f, 0.0f, 1.0f); // Green
	// 	} else if (staminaPercent > 0.3f) {
	// 		barColor = ImVec4(1.0f, 1.0f, 0.0f, 1.0f); // Yellow
	// 	} else {
	// 		barColor = ImVec4(1.0f, 0.0f, 0.0f, 1.0f); // Red
	// 	}
		
	// 	// Display numeric value
	// 	ImGui::PushStyleColor(ImGuiCol_Text, barColor);
	// 	ImGui::SameLine();
	// 	ImGui::Text("%.0f / %.0f", currentStamina, maxStamina);
	// 	ImGui::PopStyleColor();
		
	// 	ImGui::End();
	// }
}


void PlayerController::init()
{
#ifndef DISABLE_HUD_AND_INV
	m_hudController.init();
#endif

	m_interactionController.init();

#ifndef DISABLE_HUD_AND_INV
	m_inventoryController.init();
#endif

	m_weaponController.init();

	m_breath.reset();
}

vector3df PlayerController::Accelerate(vector3df& wishdir, vector3df& vel, float accel, float wishspeed, float dt)
{
	float currentspeed = vel.dotProduct(wishdir);
	float addspeed = wishspeed - currentspeed;
	if (addspeed <= 0.0f) return vel;
	float accelspeed = accel * wishspeed * dt;
	if (accelspeed > addspeed) accelspeed = addspeed;
	return vel + wishdir * accelspeed;
}

vector3df PlayerController::MoveGround(vector3df& wishdir, vector3df& vel, float friction, float accel, float wishspeed, float dt)
{
	float speed = vel.getLength();
	if (speed > 0.001f)
	{
		// GoldSrc-style: friction rate is at minimum wishspeed so stopping is always crisp
		float control = speed < wishspeed ? wishspeed : speed;
		float drop = control * friction * dt;
		float newspeed = std::max(speed - drop, 0.0f);
		vel *= newspeed / speed;
	}
	return Accelerate(wishdir, vel, accel, wishspeed, dt);
}

vector3df PlayerController::MoveAir(vector3df& wishdir, vector3df& vel, float accel, float airSpeedCap, float dt)
{
	// airSpeedCap limits speed gained per direction in air — allows steering
	// without accumulating Quake-style bunny-hop momentum.
	return Accelerate(wishdir, vel, accel, airSpeedCap, dt);
}

void PlayerController::update(float dt)
{
	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

	if (!player.isValid()) {
		return;
	}

	// setpos: foot position, not capsule centre, and through setFootPosition so
	// it is a teleport rather than a swept move -- see the scene-load path below.
	if (s_setPosPending && player.hasComponent<CCTComponent>() &&
		player.getComponent<CCTComponent>().controller)
	{
		s_setPosPending = false;
		letGoOfRope();
		m_mantle.cancel();
		player.getComponent<CCTComponent>().controller->setFootPosition(
			physx::PxExtendedVec3(s_setPosX, s_setPosY, s_setPosZ));
		m_cameraYaw   = s_setPosYaw;
		m_cameraPitch = 0.0f;
		m_playerVelocity.set(0.0f, 0.0f, 0.0f);
		m_waterCarry.set(0.0f, 0.0f, 0.0f);
		m_smoothedY = static_cast<float>(player.getComponent<CCTComponent>().controller->getPosition().y);
		spdlog::info("setpos: foot {} {} {} yaw {}", s_setPosX, s_setPosY, s_setPosZ, s_setPosYaw);
	}

	g_PlayerData.currentHealth = player.getComponent<DamageReceiverComponent>().health;

	auto currentTime = static_cast<int>(Engine::Get()->getCurrentTime());

	if (g_PlayerData.currentHealth <= 0 && !m_isDead)
	{
		m_isDead = true;
		m_deathTime = currentTime;
		lockPlayer(true);

		// Weapons stop being ticked while dead; let the one in hand drop what it
		// is running on its own (the gravity gun's held prop and hum).
		m_weaponController.onPlayerDeath();

		// A dead gunner lets go. The mount notices through mountOwner().
		if (m_mountOwner)
			dismount(m_mountOwner);

		m_climber.letGo();
		m_mantle.cancel();

		m_targetCrouchHeight = 0.2f;
		player.getComponent<SoundComponent>().play("die");
	}

	auto& transform = player.getComponent<TransformComponent>();
	auto& camera = player.getComponent<CameraComponent>();

	// The unzoomed reference FOV, taken once before anything has had a chance to
	// write one. Both the FX kick below and the zoom-proportional sensitivity
	// scaling measure against this, so it has to be captured before either.
	if (m_baseFov <= 0.0f)
		m_baseFov = camera.camera->getFOV();
	auto& cct = player.getComponent<CCTComponent>();
	auto& sound = player.getComponent<SoundComponent>();
	auto& damage = player.getComponent<DamageReceiverComponent>();

	transform.node->setRotation(vector3df(transform.node->getRotation().X, transform.node->getRotation().Y, 0.0f));

	static vector3df lastPlayerPosition = transform.position;

	float
		x_move = 0.0,
		z_move = 0.0,
		targetSpeed = g_walkSpeed;

	vector2df mouseDelta;

	// Seed clean pitch/yaw from the actual camera on very first frame only.
	// After that we own these values exclusively — camera node rotation is
	// never read back, so FX offsets cannot accumulate into the base aim.
	if (m_firstUpdate)
	{
		m_cameraPitch = camera.camera->getRotation().X;
		m_cameraYaw   = camera.camera->getRotation().Y;
		InputManager::Get()->centerMouse();

		// Seed CCT-position-derived tracking state from the live controller so
		// this fresh instance doesn't start from (0,0,0) and read a huge bogus
		// delta on its first frame.
		vector3df cctPos(
			static_cast<float>(cct.controller->getPosition().x),
			static_cast<float>(cct.controller->getPosition().y),
			static_cast<float>(cct.controller->getPosition().z));
		m_smoothedY = cctPos.Y;
		m_lastCCTPosition = cctPos;

		m_firstUpdate = false;
	}

	if (!isPlayerLocked() && !g_PlayerInventoryIsDisplaying)
	{
		mouseDelta = InputManager::Get()->getMouseDelta();

		// The weapon has claimed the mouse (gravity gun: USE held rotates the
		// held prop). Still read above — that call is what keeps mouse-look
		// engaged and the cursor locked — but it turns the prop, not the view.
		if (Lockpicking::active())
		{
			Lockpicking::feedMouse(mouseDelta);
			mouseDelta = vector2df(0.0f, 0.0f);
		}
		else if (m_weaponController.capturesMouseLook())
		{
			m_weaponController.feedMouseLook(mouseDelta);
			mouseDelta = vector2df(0.0f, 0.0f);
		}

		// Zoom-proportional sensitivity.
		//
		// Scaled by the ratio of the tangents, not of the angles: what should stay
		// constant is how far a mouse movement sweeps ACROSS THE SCREEN, and screen
		// extent goes as tan(fov/2), not as fov. Halving the FOV does not halve the
		// on-screen speed, so scaling linearly by the angle would leave a strong
		// scope still far too quick.
		//
		// Read from the SUSTAINED zoom channel only, never from the camera's live
		// FOV: that also carries fovKick, the transient punch a shot gives, and a
		// muzzle flash briefly widening the view must not briefly make the mouse
		// more sensitive. See CameraFX for why those two are separate channels.
		float sensScale = 1.0f;

		if (g_adsSensitivityCoeff > 0.0f && fabsf(g_CameraFX.fovZoom) > 0.001f)
		{
			const float baseHalf = baseFov() * 0.5f;
			const float zoomHalf = (baseFov() + g_CameraFX.fovZoom * irr::core::DEGTORAD) * 0.5f;

			// Guard the tangent: a zoom that drove the FOV to zero or past a
			// straight angle would blow up or flip sign.
			if (baseHalf > 0.001f && zoomHalf > 0.001f && zoomHalf < 1.55f)
			{
				const float ratio = tanf(zoomHalf) / tanf(baseHalf);
				sensScale = 1.0f + (ratio - 1.0f) * g_adsSensitivityCoeff;
			}
		}

		// Accumulate mouse delta into the clean base rotation only.
		m_cameraYaw   -= mouseDelta.X * g_sensitivity * sensScale;
		m_cameraPitch -= mouseDelta.Y * g_sensitivity * sensScale;

		if (m_cameraPitch > g_bottomAngle) m_cameraPitch = g_bottomAngle;
		if (m_cameraPitch < g_topAngle)    m_cameraPitch = g_topAngle;
	}

	// Outside the mouse-look gate so the settle into the arc still runs with
	// the inventory open.
	if (m_mountOwner)
		clampViewToMount(dt, currentTime);

	// Build final rotation starting from the clean base (no FX contamination).
	vector3df cameraRotation(m_cameraPitch, m_cameraYaw, 0.0f);

	if (m_isDead)
	{
		float deathDuration = 1000.0f;
		float t = (Engine::Get()->getCurrentTime() - m_deathTime) / deathDuration;
		if (t > 1.0f) t = 1.0f;
		t = t * t * (3.0f - 2.0f * t);
		cameraRotation.Z = -60.0f * t;
	}

	// --- Camera FX: recoil kick + screen shake ---
	// Applied as a pure additive overlay — never written back into
	// m_cameraPitch/m_cameraYaw, so recovery truly returns to aim point.
	float fxY = 0.0f;
	if (!m_isDead)
	{
		float fxPitch = 0.0f, fxYaw = 0.0f, fxRoll = 0.0f, fxFovDeg = 0.0f;
		g_CameraFX.tick(dt, fxPitch, fxYaw, fxRoll, fxY, fxFovDeg);
		cameraRotation.X += fxPitch;
		cameraRotation.Y += fxYaw;
		cameraRotation.Z += fxRoll;

		// FOV kick — fire punch widens, nearby explosions crunch in.
		// The unzoomed reference comes from baseFov(), which captures it once
		// before any kick or zoom is ever applied; nothing else in the engine
		// calls setFOV, so PlayerController owns it from here. Shared with the
		// sensitivity scaling above so both read one definition of "unzoomed".
		camera.camera->setFOV(baseFov() + fxFovDeg * irr::core::DEGTORAD);

		// --- Swim sway -------------------------------------------------------
		// A slow roll, with a half-period pitch nod under it, while in water.
		// The walk bob is a footfall cadence and reads completely wrong here;
		// this is the body rolling with the stroke. Amplitude follows speed, so
		// floating still is nearly calm but never dead.
		if (isSwimming())
		{
			const vector3df v(m_playerVelocity.X, m_playerVelocity.Y, m_playerVelocity.Z);
			const float drive = std::min(v.getLength() / g_swimSpeed, 1.0f);
			const float freq  = 1.1f + drive * 1.1f;          // Hz

			m_swimBobTimer += freq * 2.0f * __pi * (dt / 1000.0f);

			const float amp = 0.35f + drive * 1.05f;          // degrees
			cameraRotation.Z += sinf(m_swimBobTimer) * amp;
			cameraRotation.X += sinf(m_swimBobTimer * 2.0f) * amp * 0.35f;

			// Vertical float. Added to camera.offset.Y after the walk bob has had
			// its say, further down.
			m_swimBobOffset = sinf(m_swimBobTimer) * (0.020f + drive * 0.025f);
		}
		else
		{
			// Decay rather than snap, so leaving the water does not jerk the
			// camera by whatever the sway happened to be holding.
			m_swimBobOffset -= m_swimBobOffset * std::min(8.0f * (dt / 1000.0f), 1.0f);
			m_swimBobTimer   = 0.0f;
		}

		// Clamp after FX to prevent extremes.
		if (cameraRotation.X > g_bottomAngle) cameraRotation.X = g_bottomAngle;
		if (cameraRotation.X < g_topAngle)    cameraRotation.X = g_topAngle;
	}

	transform.setRotation(vector3df(cameraRotation.X, cameraRotation.Y, cameraRotation.Z));

	// Ground detection set from collision flags after CCT move (with buffering to prevent jitter)

	if (m_isCrouched)
	{
		targetSpeed = g_crouchSpeed;
	}
	else if (InputManager::Get()->isActionPressed("sprint"))
	{
		targetSpeed = g_sprintSpeed;
	}
	else
	{
		targetSpeed = g_walkSpeed;
	}

	// Not while mounted: the seat walks the player to its stand position itself.
	if (!isPlayerLocked() && !m_mountOwner)
	{
		if (InputManager::Get()->isActionPressed("forward") && !InputManager::Get()->isActionPressed("backward"))
		{
			z_move += 1.0f;
		}
		if (InputManager::Get()->isActionPressed("backward") && !InputManager::Get()->isActionPressed("forward"))
		{
			z_move -= 1.0f;
		}
		if (InputManager::Get()->isActionPressed("strafel") && !InputManager::Get()->isActionPressed("strafer"))
		{
			x_move -= 1.0f;
		}
		if (InputManager::Get()->isActionPressed("strafer") && !InputManager::Get()->isActionPressed("strafel"))
		{
			x_move += 1.0f;
		}
	}

	// The swim flag, minus the brief window after a water jump or a wade hop.
	// Those have to run as ordinary ballistic jumps: water drag would eat the hop
	// and the buoyancy spring would pull it straight back down before it ever
	// cleared the pool lip.
	//
	// The fall-damage and landing guards further down deliberately keep testing
	// the RAW isSwimming(), so touching the pool floor mid-hop still is not a
	// landing and still cannot charge fall damage.
	//
	// Not const: a water jump or wade hop that fires THIS frame clears it below.
	// Computed before the jump block, it would otherwise still be true on the
	// launch frame, and the swim branch would drag the kick and then clamp it to
	// g_swimFloatSpeed (no swimVertInput is set on that path) -- turning a 9.5
	// u/s hop into a 2.2 u/s twitch that the following ballistic window's
	// gravity dropped straight back into the water.
	bool swimming = isSwimming() && currentTime >= m_waterJumpUntil;

	// Vertical swim drive, collected from the jump/crouch keys below and applied
	// as an acceleration in the swim movement branch.
	float swimVertInput = 0.0f;

	// On a rope. It wins over water and ladders: the hands are on it, and the
	// rope may well hang down into a pool.
	if (m_climber.holding() && !HangingRopes::exists(m_climber.rope()))
		letGoOfRope();

	HangingRopes::setPrompt(nullptr);   // offered again below, if the player can act on it

	bool  onRope    = m_climber.holding();
	float ropeClimb = 0.0f;   // +1 up, -1 down

	if (onRope)
	{
		// Forward climbs and back lowers, as on a ladder; strafe leans.
		ropeClimb = z_move;
		z_move    = 0.0f;
		swimming  = false;

		m_playerVelocity   = worldToView(viewToWorld(m_playerVelocity, m_velocityYaw), m_cameraYaw);
		m_lastAirVelocityY = 0.0f;   // the fall ended when the rope was caught
	}

	// Ladder climbing (CONTENT_LADDER brush volumes, flag set per frame by
	// GameplaySystem).  Fixed-vertical controls: forward climbs up, backward
	// climbs down, strafe steps off sideways.  Water takes precedence, and
	// the jump-detach grace timer stops the volume from instantly re-grabbing.
	const bool onLadder = m_isOnLadder && !onRope && !isSwimming() && currentTime >= m_ladderIgnoreUntil;
	if (onLadder)
	{
		// Ladder movement is fully input-driven: set velocity directly and
		// consume the inputs so the accel paths are skipped — MoveAir has no
		// air friction, so momentum carried onto the ladder would otherwise
		// persist and the capsule drifts while hanging still.
		m_playerVelocity.Y = z_move * g_climbSpeed;
		m_playerVelocity.X = x_move * g_climbSpeed;   // sidestep off at climb rate
		m_playerVelocity.Z = 0.0f;                    // never drive into the wall
		x_move = 0.0f;
		z_move = 0.0f;
	}

	// True on any frame a jump fires — used to skip ground friction so horizontal
	// momentum carries into the jump (fluid chained re-jumps).
	bool jumpedThisFrame = false;

	// Track when player is grounded for coyote time
	if (g_isOnSurface)
	{
		m_lastGroundedTime = currentTime;
	}

	// Check for buffered jump when landing
	if (g_isOnSurface && g_hasFallen && !isSwimming())
	{
		g_hasFallen = false;
		//playJumpSound(player);

		// Execute buffered jump if jump was pressed recently
		if (!m_isCrouched && currentTime - m_lastJumpInputTime < m_jumpBufferTime)
		{
			// Start buffered jump
			m_playerVelocity.Y = g_jumpSpeed;

			m_isJumping = true;
			m_jumpConsumed = true;  // Mark input as consumed to prevent repeat jumps
			jumpedThisFrame = true;
			g_lastJumpTime = currentTime;
			m_lastJumpInputTime = -1000; // Clear buffer
		}
	}
	if (!g_isOnSurface)
	{
		g_hasFallen = true;
	}

	// Jump, crouch and USE. All three belong to the mount while seated — USE in
	// particular, which is how the player lets go of it.
	if (m_mantle.active())
	{
		// Both hands on the ledge. A key let go meanwhile still has to count as let go.
		if (InputManager::Get()->isActionReleased("jump")) m_jumpConsumed = false;
		if (InputManager::Get()->isActionReleased("use"))  g_used = false;
	}
	else if (!isPlayerLocked() && !m_mountOwner)
	{
		// Track jump input for buffering and reset consumed flag when button released
		if (InputManager::Get()->isActionPressed("jump"))
		{
			if (!m_jumpConsumed)
				m_lastJumpInputTime = currentTime;

			if (onRope)
			{
				if (!m_jumpConsumed)
				{
					letGoOfRope();
					hopOffRope(*cct.controller);
					onRope              = false;
					m_jumpConsumed      = true;
					m_lastJumpInputTime = -1000;   // spent; not a jump to buffer for the landing
					jumpedThisFrame     = true;
				}
			}
			else if (onLadder)
			{
				// Detach: hop off and ignore the ladder briefly so the volume
				// test doesn't re-grab us on the next frame
				if (!m_jumpConsumed)
				{
					m_playerVelocity.Y = g_jumpSpeed * 0.6f;

					m_isJumping = true;
					m_jumpConsumed = true;
					jumpedThisFrame = true;
					m_ladderIgnoreUntil = currentTime + 400;
				}
			}
			else if (!swimming)
			{
				// No cooldown: tap-to-rejump fires the instant we touch ground.
				// m_jumpConsumed (reset on button release) keeps it tap-based, not auto-bhop.
				bool canJump = (g_isOnSurface || currentTime - m_lastGroundedTime < m_coyoteTime) &&
				               !m_isCrouched &&
				               !m_jumpConsumed;

				if (canJump)
				{
					m_playerVelocity.Y = g_jumpSpeed;

					m_isJumping = true;
					m_jumpConsumed = true;
					jumpedThisFrame = true;
					g_lastJumpTime = currentTime;
				}
			}
			else
			{
				// In the water. Three cases, in priority order:
				//   1. a water jump, if there is a ledge in front to climb onto;
				//   2. a damped hop, if we are wading with feet on the bottom and
				//      our head already clear of the surface;
				//   3. otherwise swim up, applied as an acceleration below rather
				//      than by setting velocity.Y outright.
				const float eyeY = camera.camera->getAbsolutePosition().Y;

				if (!m_jumpConsumed && tryWaterJump(transform.getPosition(), eyeY, z_move, currentTime))
				{
					m_jumpConsumed  = true;
					jumpedThisFrame = true;
					swimming        = false;   // ballistic from this frame on
				}
				else if (!m_jumpConsumed && g_isOnSurface && eyeY > m_waterSurfaceY)
				{
					m_playerVelocity.Y = g_jumpSpeed * g_swimWadeJumpMult;
					m_isJumping        = true;
					m_jumpConsumed     = true;
					jumpedThisFrame    = true;
					g_lastJumpTime     = currentTime;

					// Same window the water jump uses: let it fly ballistically
					// instead of being damped straight back down by the swim branch.
					m_waterJumpUntil   = currentTime + 250;
					swimming           = false;
				}
				else
				{
					swimVertInput = 1.0f;
				}
			}
		}
		// Jump cut: reduce velocity when jump button released mid-jump
		else if (InputManager::Get()->isActionReleased("jump"))
		{
			// Reset consumed flag so next press can trigger jump
			m_jumpConsumed = false;
			
			// Apply jump cut if releasing during upward movement
			if (m_isJumping && m_playerVelocity.Y > 0)
			{
				m_playerVelocity.Y *= m_jumpCutMultiplier;
				m_isJumping = false;
			}
		}
		if (onRope)
		{
			const bool crouch = InputManager::Get()->isActionPressed("crouch");
			if (!crouch)
				m_ropeCrouchReady = true;
			else if (m_ropeCrouchReady)
			{
				letGoOfRope();
				onRope = false;
			}
		}

		if (InputManager::Get()->isActionPressed("crouch") && !onRope)
		{
			if (!swimming)
			{
				// Set target height for smooth lerp transition to crouched state
				m_targetCrouchHeight = 0.5f;
				m_isCrouched = true;
			}
			else
			{
				// Swim down. Accelerated in the swim movement branch, for the
				// same reason swimming up is.
				swimVertInput = -1.0f;
			}
		}
		else if (m_isCrouched && (!m_mantleCrouch || Mantle::hasRoom(*cct.controller, 2.0f * IRR_PHYSX_DIM_SCALAR)))
		{
			// Raycast in the center and at each edge of the controller to prevent standing up inside of geometry
			if (!PhysicsManager::Get()->raycast(transform.getPosition() + irr::core::vector3df(0.0f, 0.57f, 0.0f), irr::core::vector3df(0.0, 1.0, 0.0), 0.5).hit &&
				!PhysicsManager::Get()->raycast(transform.getPosition() + irr::core::vector3df(0.25f, 0.57f, 0.0f), irr::core::vector3df(0.0, 1.0, 0.0), 0.5).hit &&
				!PhysicsManager::Get()->raycast(transform.getPosition() + irr::core::vector3df(-0.25f, 0.57f, 0.0f), irr::core::vector3df(0.0, 1.0, 0.0), 0.5).hit &&
				!PhysicsManager::Get()->raycast(transform.getPosition() + irr::core::vector3df(0.0f, 0.57f, 0.25f), irr::core::vector3df(0.0, 1.0, 0.0), 0.5).hit &&
				!PhysicsManager::Get()->raycast(transform.getPosition() + irr::core::vector3df(0.0f, 0.57f, -0.25f), irr::core::vector3df(0.0, 1.0, 0.0), 0.5).hit)
			{
				// Set target height for smooth lerp transition to standing state
				m_targetCrouchHeight = 2.0f;
				m_isCrouched = false;
				m_mantleCrouch = false;
			}
		}

		// A rope in reach takes USE ahead of anything behind it: the bolt comes
		// back to the quiver and its rope with it, the rope itself is taken hold of.
		if (!m_inventoryController.isInventoryDisplaying() && !m_weaponController.capturesMouseLook())
		{
			const vector3df eye = camera.camera->getAbsolutePosition();
			vector3df look = camera.camera->getTarget() - eye;
			look.normalize();

			bool atBolt = false;
			const unsigned rope = HangingRopes::aimedAt(eye, look, 2.2f, atBolt);

			if (rope != 0 && (atBolt || !onRope))
			{
				HangingRopes::setPrompt(atBolt ? "Take rope" : "Climb");

				if (InputManager::Get()->isActionPressed("use") && !g_used)
				{
					g_used = true;

					if (atBolt)
					{
						if (rope == m_climber.rope())
						{
							letGoOfRope();
							onRope = false;
						}
						const int ammo = HangingRopes::ammoTypeOf(rope);
						HangingRopes::takeDown(rope);
						m_weaponController.addAmmo(ammo != AMMO_NONE ? static_cast<AMMO_TYPE>(ammo) : AMMO_BOLT, 1);
						SoundManager::Get()->sound()->playRandomized2D(
							"content/sound/weapon/insert_shell_shotgun", 0.06f, 1, -1.0f, "rope_taken");
					}
					else
						grabRope(rope, ropeGrip(*cct.controller));   // climbs from the next frame
				}
			}
			else if (const char* prompt = Weapon_Bow::takePrompt(eye, look, 2.2f))
			{
				HangingRopes::setPrompt(prompt);

				if (InputManager::Get()->isActionPressed("use") && !g_used)
				{
					g_used = true;
					Weapon_Bow::takeAimed(eye, look, 2.2f);
				}
			}
		}

		// Not while USE belongs to the weapon — rotating a held prop must not
		// also press whatever button is behind it. Nor while a panel is open, where
		// the same key uses the selected item. canProcessInput() does not cover
		// this: InputManager::update() re-arms it at the top of every tick, before
		// this runs.
		if (InputManager::Get()->isActionPressed("use") && !g_used
			&& !m_inventoryController.isInventoryDisplaying()
			&& !m_weaponController.capturesMouseLook())
		{
			auto raycast_data = RenderManager::Get()->raycastWorldPosition(
				RenderManager::Get()->sceneManager()->getActiveCamera()->getPosition(),
				RenderManager::Get()->sceneManager()->getActiveCamera()->getTarget(), true);

			if (raycast_data.hit)
			{
				// World geometry first: its nodes carry no entity id, so looking one
				// up would only log an invalid id.
				float reach = _player_interact_distance;
				if (!RenderManager::isWorldGeometryNode(raycast_data.node))
				{
					auto& aimed = WorldManager::Get()->managerSystem()->getEntityByID(raycast_data.node->getID());
					if (aimed.isValid() && aimed.hasComponent<ItemComponent>())
						reach = _player_item_interact_distance;
				}

				if (RenderManager::Get()->getRaycastLength(RenderManager::Get()->sceneManager()->getActiveCamera()->getPosition(), raycast_data) < reach)
				{
					// Props first: their nodes carry no entity id (IDs default to
					// 0), so node->getID() would resolve to whatever entity owns
					// id 0. requestInteract returns false for anything that is not
					// a prop with an onInteraction hook, and the entity path runs.
					if (!(PropManager::Get() && PropManager::Get()->requestInteract(raycast_data.node)))
						WorldManager::Get()->gameplaySystem()->interact(raycast_data.node->getID());

					g_used = true;
				}
			}
		}
		if (InputManager::Get()->isActionReleased("use"))
		{
			g_used = false;
		}

		// Double-tap dodge detection (Unreal-style)
		if (!isSwimming() && !onLadder)
		{
			bool lftPressed = InputManager::Get()->isActionPressed("strafel");
			bool rgtPressed = InputManager::Get()->isActionPressed("strafer");

			auto tryDodge = [&](bool pressed, bool& prevPressed, int& lastTapTime, float dvX, float dvZ)
			{
				if (pressed && !prevPressed)
				{
					if (g_isOnSurface && !m_isDodging && !m_isCrouched &&
						currentTime - m_lastDodgeTime >= m_dodgeCooldown)
					{
						if (currentTime - lastTapTime < m_dodgeDoubleTapWindow)
						{
							// Local space (X=strafe, Z=forward) — displacement step applies camera yaw.
							m_playerVelocity.X = dvX * m_dodgeSpeed;
							m_playerVelocity.Z = dvZ * m_dodgeSpeed;
							m_playerVelocity.Y = g_jumpSpeed * 0.4f;
							m_isDodging      = true;
							m_dodgeStartTime = currentTime;
							m_lastDodgeTime  = currentTime;
							sound.play("jump");
						}
						lastTapTime = currentTime;
					}
					else if (!m_isDodging)
					{
						lastTapTime = currentTime;
					}
				}
				prevPressed = pressed;
			};

			//tryDodge(lftPressed, m_prevLeftPressed,  m_lastLeftTapTime,  -1.0f, 0.0f);
			//tryDodge(rgtPressed, m_prevRightPressed, m_lastRightTapTime,  1.0f, 0.0f);
		}
	}

	// Clear dodge when duration expires or player lands
	if (m_isDodging)
	{
		if (currentTime - m_dodgeStartTime >= m_dodgeDuration ||
			(g_isOnSurface && m_playerVelocity.Y <= 0.0f))
		{
			m_isDodging = false;
		}
	}

	// --- Mantle ----------------------------------------------------------
	// Jump and forward held in the air with a ledge in reach: pull up onto it.
	// Not out of a fall that would hurt, or any drop could be cancelled at the
	// last ledge.
	bool mantleKey = InputManager::Get()->isActionPressed("jump");

	if (Mantle::g_testMs > 0.0f)
	{
		// "mantle test": the keys, held by the console instead of the player.
		mantleKey = true;
		z_move    = 1.0f;
		if (Mantle::g_testJump && g_isOnSurface)
		{
			Mantle::g_testJump = false;
			m_playerVelocity.Y = g_jumpSpeed;
			jumpedThisFrame    = true;
		}

		if (!m_mantle.active())
			Mantle::g_testMs -= dt;
		if (Mantle::g_testMs <= 0.0f)
		{
			const physx::PxExtendedVec3 foot = cct.controller->getFootPosition();
			spdlog::info("mantle test: no ledge taken, feet {:.2f} {:.2f} {:.2f}", foot.x, foot.y, foot.z);
		}
	}

	// g_isOnSurface alone is not enough: standing still it drops out for a frame
	// every few, because a grounded move() with no downward speed touches nothing.
	const bool airborne = !g_isOnSurface && currentTime - m_lastGroundedTime > 60;

	if (mantleKey && z_move > 0.0f && airborne && !m_mantle.active()
		&& !isSwimming() && !onRope && !onLadder && !m_noclip && !m_isDead && !isPlayerLocked() && !m_mountOwner
		&& m_playerVelocity.Y > -m_hardLandSpeed)
	{
		const float     yaw = deg2rad(m_cameraYaw);
		const vector3df look(sinf(yaw), 0.0f, cosf(yaw));

		if (m_mantle.tryStart(*cct.controller, look, m_playerVelocity.Y, g_gravity, currentTime))
		{
			if (Mantle::g_testMs > 0.0f)
				spdlog::info("mantle test: grabbed, feet at {:.2f}, vertical speed {:.1f}, health {}",
					static_cast<float>(cct.controller->getFootPosition().y), m_playerVelocity.Y, getCurrentHealth());

			m_isJumping         = false;   // or releasing jump would cut a speed that is gone
			m_isDodging         = false;
			m_lastJumpInputTime = -1000;   // spent; not a jump to buffer for the top

			if (m_mantle.needsCrouch())
			{
				m_targetCrouchHeight = 0.5f;
				m_isCrouched         = true;
				m_mantleCrouch       = true;
			}
		}
	}

	const bool mantling = m_mantle.active();
	if (mantling)
	{
		x_move   = 0.0f;
		z_move   = 0.0f;
		swimming = false;
		m_playerVelocity.set(0.0f, 0.0f, 0.0f);
		m_lastAirVelocityY = 0.0f;   // the fall ended at the ledge
	}

	// Apply gravity continuously (unless swimming or holding a ladder).
	// Falling uses stronger gravity for a snappier, less floaty arc.
	if (swimming)
	{
		// Nothing here. Vertical is handled as one piece with the rest of the
		// swim drive in the movement branch below: drag, the jump/crouch
		// acceleration and buoyancy all act on the same vector, and splitting
		// them across two places is what let the old code double-damp Y.
	}
	else if (!onLadder && !mantling)
	{
		// One gravity both ways on a rope. The heavier fall would put energy into
		// the sway: down at 34.5, back up against 23, wider each time.
		float gravity = (m_playerVelocity.Y < 0.0f && !onRope) ? g_gravity * g_fallGravityMult : g_gravity;
		m_playerVelocity.Y -= gravity * (dt / 1000.0f);
	}

	// Reset vertical velocity and jump state when landing
	// Touching the pool floor is not a landing: without the swim guard, diving
	// into deep water bottomed out against the ground branch below and charged
	// the player fall damage for it.
	//
	// The speed this landing arrived at, for the deferred sound further down.
	// Zero means "no landing this frame"; see the flush after the stick-to-slope
	// block, which is the first point at which m_groundMaterial names the
	// surface that was LANDED ON rather than the one jumped off.
	float landedAtSpeed = 0.0f;

	if (g_isOnSurface && m_playerVelocity.Y < 0 && !m_noclip && !isSwimming())
	{
		const float fallSpeed = -m_lastAirVelocityY;
		landedAtSpeed = fallSpeed;

		if (fallSpeed > m_hardLandSpeed)
		{
			// --- Hard landing ------------------------------------------------
			// Unreal 1997: past a certain drop the landing is not a bob, it is a
			// hit. The view buckles downward and springs back, the camera shakes
			// for a moment, and the FOV crunches in.
			//
			// The dip is handed over in world units rather than scaled off the
			// pitch (addLandingBob's ratio), because the pitch alone saturates
			// at its 4° cap well before the drop stops getting worse and every
			// long fall then reads identically. t is where this landing sits
			// between "that hurt" and "as bad as it gets".
			const float t = std::min((fallSpeed - m_hardLandSpeed) /
			                         (m_hardLandMaxSpeed - m_hardLandSpeed), 1.0f);

			g_CameraFX.addLandingImpact(4.0f + 6.0f * t,      // 4..10 degrees of pitch
			                            0.06f + 0.16f * t);   // 6..22 cm of eye drop
			g_CameraFX.addShake(0.35f + 0.55f * t, 150.0f + 120.0f * t);
			g_CameraFX.addFovKick(-(1.5f + 2.5f * t));        // negative = crunch in
		}
		else if (m_lastAirVelocityY < -4.0f)
		{
			// Power curve: grows slowly near jump speed, aggressively on high falls.
			// A full jump lands at ~11 u/s (~3.7 deg); caps at 4 deg just above that.
			float excess = -m_lastAirVelocityY - 4.0f;
			float magnitude = powf(excess, 1.5f) * 0.20f;
			g_CameraFX.addLandingBob(std::min(magnitude, 4.0f));
		}

		// Fall damage: linear falloff between min/max landing speed, instant
		// kill at/above max. Routed through damageEntity() (the same chokepoint
		// weapons use) so invulnerable/buddha and the hurt sound just work.
		if (!m_isDead)
		{
			auto& descriptor = player.getComponent<DescriptorComponent>();

			if (fallSpeed >= m_fallDamageMaxSpeed)
			{
				WorldManager::Get()->gameplaySystem()->damageEntity(descriptor.id, 9999, DAMAGE_TYPE::FALL);
			}
			else if (fallSpeed > m_fallDamageMinSpeed)
			{
				float t = (fallSpeed - m_fallDamageMinSpeed) / (m_fallDamageMaxSpeed - m_fallDamageMinSpeed);
				unsigned int fallDamage = static_cast<unsigned int>(m_fallDamageMax * t);
				if (fallDamage > 0)
					WorldManager::Get()->gameplaySystem()->damageEntity(descriptor.id, fallDamage, DAMAGE_TYPE::FALL);
			}
		}

		m_playerVelocity.Y = 0;
		m_isJumping = false;
		m_lastAirVelocityY = 0.0f;
	}

	// Prepare horizontal movement input
	vector3df horizontal_move = vector3df(x_move, 0, z_move);
	vector3df wishdir = horizontal_move;
	if (wishdir.getLength() > 0.001f) wishdir.normalize();

	// Apply ground or air movement to horizontal velocity only
	vector3df horizontal_velocity = vector3df(m_playerVelocity.X, 0, m_playerVelocity.Z);

	if (swimming)
	{
		// Water wins over both the ground and the air paths. Standing on the
		// bottom of a pool still counts as grounded, so without this branch the
		// swim was steered by whatever the pool floor's material friction was,
		// and swimming clear of the floor switched to MoveAir -- which has no
		// friction at all, so the player glided across the surface untouchable.
		const float dtSec = dt / 1000.0f;

		// --- Entry ----------------------------------------------------------
		// First frame in the water. m_lastAirVelocityY still holds the speed the
		// airborne branch latched on the way down, so it has to be read here,
		// before the reset at the bottom of this block clears it.
		if (!m_wasSwimming)
		{
			const float entrySpeed = std::max(-m_lastAirVelocityY, -m_playerVelocity.Y);

			// Clamp the plunge. A terminal-velocity dive that keeps its speed
			// crosses the whole pool before drag catches it, which reads as
			// falling THROUGH the water rather than INTO it.
			if (m_playerVelocity.Y < -g_swimEntryClamp)
				m_playerVelocity.Y = -g_swimEntryClamp;

			// Horizontal momentum is cut harder than vertical: you knife in, you
			// do not skim across.
			m_playerVelocity.X *= 0.55f;
			m_playerVelocity.Z *= 0.55f;

			if (entrySpeed > 3.0f)
			{
				// The same spring a landing uses, so hitting water reads as an
				// impact rather than as a state change with no event attached.
				g_CameraFX.addLandingBob(std::min(entrySpeed * 0.22f, 3.5f));
				g_CameraFX.addFovKick(-std::min(entrySpeed * 0.20f, 4.0f));
			}
		}

		// --- Drag -------------------------------------------------------------
		// ONE exponential, applied to the whole vector. This replaces a
		// MoveGround() call that only ever touched the horizontal plane and left
		// vertical damping to a separate term in the gravity block.
		const float drag = expf(-g_swimFriction * dtSec);
		vector3df vel(m_playerVelocity.X * drag,
		              m_playerVelocity.Y * drag,
		              m_playerVelocity.Z * drag);

		// --- Look-directed drive ----------------------------------------------
		// Forward swims where you LOOK, pitch included. This is the single
		// biggest difference from the old behaviour, which built its wish
		// direction as vector3df(x_move, 0, z_move): it could only ever move
		// horizontally, vertical was reachable only through the jump and crouch
		// keys, and so swimming was sliding around inside a box.
		//
		// Built in the controller's LOCAL (yaw-relative) space -- X right,
		// Z forward -- because that is the space the displacement step at the
		// bottom of update() rotates by the camera yaw. Same pitch convention as
		// the noclip fly vector.
		const float pitchRad = deg2rad(m_cameraPitch);
		vector3df swimWish(x_move,
		                   z_move * -sinf(pitchRad),
		                   z_move *  cosf(pitchRad));
		if (swimWish.getLength() > 0.001f) swimWish.normalize();

		const float swimTarget = g_swimSpeed *
			((!isPlayerLocked() && InputManager::Get()->isActionPressed("sprint")) ? g_swimSprintMult : 1.0f);

		vel = Accelerate(swimWish, vel, g_swimAccel, swimTarget, dtSec);

		// --- Vertical drive ---------------------------------------------------
		// Accelerated, not snapped, and capped separately from the swim drive so
		// holding jump cannot out-run the look-directed speed.
		if (swimVertInput != 0.0f)
		{
			vel.Y += swimVertInput * g_swimVertAccel * dtSec;
			if (swimVertInput > 0.0f && vel.Y >  g_swimVertSpeed) vel.Y =  g_swimVertSpeed;
			if (swimVertInput < 0.0f && vel.Y < -g_swimVertSpeed) vel.Y = -g_swimVertSpeed;
		}

		// --- Buoyancy / the waterline -----------------------------------------
		// The eye rests just ABOVE the surface, so floating idle leaves the head
		// out of the water and submerging is something you have to actively do.
		//
		// The pull fades out with depth (g_swimSurfaceBand), which is what keeps
		// deep water neutrally buoyant: you can hold a depth and look around
		// instead of being dragged to the top every time you stop swimming.
		{
			const float eyeY  = camera.camera->getAbsolutePosition().Y;
			const float restY = m_waterSurfaceY + g_swimEyeRest;
			const float below = restY - eyeY;            // > 0 while submerged

			if (below > 0.0f)
			{
				float fade = 1.0f - std::min(below / g_swimSurfaceBand, 1.0f);
				fade *= fade;
				vel.Y += below * g_swimBuoyancy * fade * dtSec;

				// Only the BUOYANT rise is capped. A deliberate swim up is not.
				if (swimVertInput <= 0.0f && vel.Y > g_swimFloatSpeed)
					vel.Y = g_swimFloatSpeed;

				// ...except by the distance left to the rest line. Any upward
				// speed still carried AT the waterline is what launches the
				// chest out of the water, and once the swim flag drops nothing
				// but gravity is left to answer it. Not while standing on the
				// bottom: wading out up a ramp must stay free to climb.
				if (!g_isOnSurface)
				{
					const float arriveCap = below * g_swimSurfaceArrive;
					if (vel.Y > arriveCap)
						vel.Y = arriveCap;
				}
			}
			else if (!g_isOnSurface && below > -2.0f)
			{
				// Above the rest line, with nothing underfoot: the surface pulls
				// back down. This is what stops a held jump from walking the
				// player up out of the pool and leaving them hovering in air the
				// instant the chest test drops out.
				//
				// The -2.0f floor keeps a stale or never-pushed waterline (a
				// console-forced swim, say) from applying this far from any
				// actual water.
				//
				// No upward speed survives up here either: the held-jump drive
				// (g_swimVertAccel) out-pulls g_swimSurfacePull, so a rise that
				// slipped past the rest line would otherwise keep climbing until
				// the chest test dropped out.
				if (vel.Y > 0.0f)
					vel.Y = 0.0f;
				vel.Y -= std::min(-below, 1.0f) * g_swimSurfacePull * dtSec;
			}
		}

		m_playerVelocity.Y  = vel.Y;
		horizontal_velocity = vector3df(vel.X, 0.0f, vel.Z);

		m_isSliding           = false;
		m_lastSlideWorldAccel = irr::core::vector3df(0.0f, 0.0f, 0.0f);
		m_lastSlopeNormal     = irr::core::vector3df(0.0f, 1.0f, 0.0f);

		// Water cancels the fall the player arrived with. The airborne branch is
		// the only other writer, so leaving this latched meant wading out of a
		// pool you had dived into replayed the dive's impact speed as fall
		// damage on the first step onto dry ground.
		m_lastAirVelocityY = 0.0f;
	}
	else if (g_isOnSurface && jumpedThisFrame)
	{
		// Jumping this frame: skip ground friction entirely so horizontal momentum
		// carries into the jump (fluid chained re-jumps). Still bounded by air
		// accel/cap, so this is momentum preservation, not exponential bhop gain.
		if (!m_isDodging)
			horizontal_velocity = MoveAir(wishdir, horizontal_velocity, g_airAccel, g_airSpeedCap, dt / 1000.0f);
	}
	else if (g_isOnSurface && !onRope)
	{
		// ONE downward raycast per grounded frame, feeding both the slope normal
		// (ice slide gravity + stick-to-slope) and the surface material (friction,
		// footsteps, jump sound, debug overlay). Each scene raycast walks the whole
		// graph and triangle-tests every selector it survives, so casting this same
		// ray four times a frame — which is what this used to do between here,
		// playFootStepSound, playJumpSound and the stats overlay — dominated the
		// cost of surface lookup entirely.
		//
		// Both the node and the triangle are kept: getNodeTriangleMaterial resolves
		// the material straight from the hit triangle, the way Weapon_Crossbow does,
		// instead of casting a second ray to rediscover it.
		//
		// Last valid result is cached so a missed frame doesn't lose the normal.
		{
			irr::core::triangle3df hitTriangle;
			irr::core::vector3df   hitPoint;
			irr::core::line3df     groundRay(
				transform.getPosition(),
				transform.getPosition() + irr::core::vector3df(0.0f, -2.0f, 0.0f));

			auto* collMgr = RenderManager::Get()->sceneManager()->getSceneCollisionManager();
			if (auto* hitNode = collMgr->getSceneNodeAndCollisionPointFromRay(groundRay, hitPoint, hitTriangle))
			{
				irr::core::vector3df n = hitTriangle.getNormal();
				n.normalize();
				if (n.Y < 0.0f) n = -n;
				m_lastSlopeNormal = n;

				if (!RenderManager::Get()->getNodeTriangleMaterial(hitNode, hitTriangle, m_groundMaterial))
					m_groundMaterial = MAT_INVALID;
			}
		}

		float surfaceFriction = g_materialFriction[static_cast<int>(m_groundMaterial)];

		m_isSliding = false;

		if (surfaceFriction < 3.0f)
		{
			// Ice: skip MoveGround friction (it would zero out slide velocity before it
			// builds, because control = max(speed, wishspeed) starts at walkSpeed even
			// when stationary). Allow minimal player steering via Accelerate only.
			horizontal_velocity = Accelerate(wishdir, horizontal_velocity, g_groundAccel * 0.15f, targetSpeed, dt / 1000.0f);

			irr::core::vector3df gravVec(0.0f, -g_gravity, 0.0f);
			m_lastSlideWorldAccel = gravVec - m_lastSlopeNormal * gravVec.dotProduct(m_lastSlopeNormal);

			float yawRad = deg2rad(m_cameraYaw);
			float localX = m_lastSlideWorldAccel.X * cosf(yawRad) - m_lastSlideWorldAccel.Z * sinf(yawRad);
			float localZ = m_lastSlideWorldAccel.X * sinf(yawRad) + m_lastSlideWorldAccel.Z * cosf(yawRad);

			horizontal_velocity.X += localX * (dt / 1000.0f);
			horizontal_velocity.Z += localZ * (dt / 1000.0f);

			float slideSpeed = horizontal_velocity.getLength();
			if (slideSpeed > targetSpeed * 1.5f)
				horizontal_velocity *= (targetSpeed * 1.5f) / slideSpeed;

			// Suppress footsteps only during passive sliding (no player input).
			// Walking against the slide (e.g. up-slope with W) still makes noise.
			m_isSliding = (m_lastSlideWorldAccel.getLength() > 0.5f) && (wishdir.getLength() < 0.01f);
		}
		else
		{
			m_lastSlideWorldAccel = irr::core::vector3df(0.0f, 0.0f, 0.0f);
			horizontal_velocity = MoveGround(wishdir, horizontal_velocity, surfaceFriction, g_groundAccel, targetSpeed, dt / 1000.0f);

			// Downward-raycast steep slope handling (catches moderate slopes).
			const float maxWalkSlopeY = 0.5f;
			if (m_lastSlopeNormal.Y < maxWalkSlopeY && m_lastSlopeNormal.Y > 0.1f)
			{
				float yawRad = deg2rad(m_cameraYaw);

				irr::core::vector3df slopeHN(m_lastSlopeNormal.X, 0.0f, m_lastSlopeNormal.Z);
				float slopeHNLen = slopeHN.getLength();
				if (slopeHNLen > 0.01f)
				{
					slopeHN /= slopeHNLen;
					float localNX = slopeHN.X * cosf(yawRad) - slopeHN.Z * sinf(yawRad);
					float localNZ = slopeHN.X * sinf(yawRad) + slopeHN.Z * cosf(yawRad);
					irr::core::vector3df slopeHN_local(localNX, 0.0f, localNZ);

					float penetration = -horizontal_velocity.dotProduct(slopeHN_local);
					if (penetration > 0.0f)
						horizontal_velocity += slopeHN_local * penetration;
				}

				irr::core::vector3df gravVec(0.0f, -g_gravity, 0.0f);
				m_lastSlideWorldAccel = gravVec - m_lastSlopeNormal * gravVec.dotProduct(m_lastSlopeNormal);

				float localX = m_lastSlideWorldAccel.X * cosf(yawRad) - m_lastSlideWorldAccel.Z * sinf(yawRad);
				float localZ = m_lastSlideWorldAccel.X * sinf(yawRad) + m_lastSlideWorldAccel.Z * cosf(yawRad);
				horizontal_velocity.X += localX * (dt / 1000.0f);
				horizontal_velocity.Z += localZ * (dt / 1000.0f);
			}
		}

		// Forward ray: catches near-vertical surfaces the downward ray misses entirely
		// because the ray hits the floor rather than the slope face. Cast in the
		// movement direction; if anything steep is within reach, cancel into it.
		{
			float yawRad = deg2rad(m_cameraYaw);

			// World-space direction of current horizontal movement (prefer wishdir so
			// we block the player before they reach the surface, not just after).
			irr::core::vector3df checkDir = wishdir.getLength() > 0.01f ? wishdir : horizontal_velocity;
			float worldDirX = checkDir.Z * sinf(yawRad) + checkDir.X * cosf(yawRad);
			float worldDirZ = checkDir.Z * cosf(yawRad) - checkDir.X * sinf(yawRad);
			irr::core::vector3df worldDir(worldDirX, 0.0f, worldDirZ);

			if (worldDir.getLength() > 0.01f)
			{
				worldDir.normalize();

				irr::core::triangle3df fwdTri;
				irr::core::vector3df   fwdHit;
				irr::core::line3df     fwdRay(
					transform.getPosition(),
					transform.getPosition() + worldDir * 0.75f);

				auto* collMgr = RenderManager::Get()->sceneManager()->getSceneCollisionManager();
				if (collMgr->getSceneNodeAndCollisionPointFromRay(fwdRay, fwdHit, fwdTri))
				{
					irr::core::vector3df wallN = fwdTri.getNormal();
					wallN.normalize();
					if (wallN.Y < 0.0f) wallN = -wallN;

					const float maxWalkSlopeY = 0.5f;
					if (wallN.Y < maxWalkSlopeY)
					{
						irr::core::vector3df wallHN(wallN.X, 0.0f, wallN.Z);
						float wallHNLen = wallHN.getLength();
						if (wallHNLen > 0.01f)
						{
							wallHN /= wallHNLen;
							float localNX = wallHN.X * cosf(yawRad) - wallHN.Z * sinf(yawRad);
							float localNZ = wallHN.X * sinf(yawRad) + wallHN.Z * cosf(yawRad);
							irr::core::vector3df wallHN_local(localNX, 0.0f, localNZ);

							float penetration = -horizontal_velocity.dotProduct(wallHN_local);
							if (penetration > 0.0f)
								horizontal_velocity += wallHN_local * penetration;
						}
					}
				}
			}
		}
	}
	else
	{
		m_isSliding = false;
		m_lastSlideWorldAccel = irr::core::vector3df(0.0f, 0.0f, 0.0f);
		m_lastSlopeNormal     = irr::core::vector3df(0.0f, 1.0f, 0.0f);
		m_lastAirVelocityY = m_playerVelocity.Y;
		if (onRope)
		{
			m_lastAirVelocityY = 0.0f;
			vector3df v(horizontal_velocity.X, m_playerVelocity.Y, horizontal_velocity.Z);
			RopeClimber::sway(v, wishdir, dt / 1000.0f);
			horizontal_velocity = vector3df(v.X, 0.0f, v.Z);
			m_playerVelocity.Y  = v.Y;
		}
		else if (!m_isDodging)
			horizontal_velocity = MoveAir(wishdir, horizontal_velocity, g_airAccel, g_airSpeedCap, dt / 1000.0f);
		// While dodging, preserve the impulse velocity — no steering input applied
	}

	// Update player velocity with new horizontal velocity
	m_playerVelocity.X = horizontal_velocity.X;
	m_playerVelocity.Z = horizontal_velocity.Z;

	// Stick-to-slope: when sliding on ice, override Y so the total displacement
	// is tangent to the slope surface. Without this, horizontal slide velocity
	// penetrates the slope geometry and the CCT deflects the player upward each
	// frame, causing a bounce. The required Y is derived by solving:
	//   dot(velocity_world, slopeNormal) = 0
	//   worldVelX*n.X + Y*n.Y + worldVelZ*n.Z = 0  →  Y = -(worldVelX*n.X + worldVelZ*n.Z) / n.Y
	float moveDirection = deg2rad(m_cameraYaw);
	// slopeNormal.Y < 0.999 means the surface is sloped enough to matter (~2.5°).
	// Flat ground has Y = 1.0 so this is a no-op there.
	if (g_isOnSurface && !jumpedThisFrame && m_lastSlopeNormal.Y < 0.999f && m_lastSlopeNormal.Y > 0.3f)
	{
		float worldVelX = m_playerVelocity.Z * sinf(moveDirection) + m_playerVelocity.X * sinf(moveDirection + __pi / 2.0f);
		float worldVelZ = m_playerVelocity.Z * cosf(moveDirection) + m_playerVelocity.X * cosf(moveDirection + __pi / 2.0f);
		float stickY = -(worldVelX * m_lastSlopeNormal.X + worldVelZ * m_lastSlopeNormal.Z) / m_lastSlopeNormal.Y;
		if (stickY < 0.0f)
			m_playerVelocity.Y = stickY;
	}

	// --- Landing sound ---------------------------------------------------
	// Deferred from the landing block at the top of this function. The ground
	// raycast in the grounded movement branch has run by now, so
	// m_groundMaterial names the surface that was landed ON; read any earlier
	// it still holds the one that was jumped off, and every drop onto a
	// different material made the wrong noise.
	if (landedAtSpeed >= m_landSoundMinSpeed)
		playLandSound(player, landedAtSpeed);

	// Configure collision filters to detect static geometry
	PxFilterData filterData;
	filterData.word0 = RHG_STATIC | RHG_DYNAMIC | RHG_CLIP_PLAYER;  // static, kinematic/dynamic, and playerclip brushes
	
	physx::PxControllerFilters filters(&filterData);
	filters.mFilterCallback = CharacterInteraction::moveFilter(); // walk through small debris

	float elapsedSeconds = dt / 1000.0f;

	cct.displacement = physx::PxVec3(
		(m_playerVelocity.Z * sinf(moveDirection) + m_playerVelocity.X * sinf(moveDirection + __pi / 2.0f)) * elapsedSeconds,
		m_playerVelocity.Y * elapsedSeconds,
		(m_playerVelocity.Z * cosf(moveDirection) + m_playerVelocity.X * cosf(moveDirection + __pi / 2.0f)) * elapsedSeconds);

	m_velocityYaw = m_cameraYaw;

	if (onRope)
	{
		vector3df step(cct.displacement.x, cct.displacement.y, cct.displacement.z);
		vector3df velocity = viewToWorld(m_playerVelocity, m_cameraYaw);

		m_climber.move(ropeGrip(*cct.controller), step, velocity, ropeClimb, elapsedSeconds);

		cct.displacement = PxVec3(step.X, step.Y, step.Z);
		m_playerVelocity = worldToView(velocity, m_cameraYaw);
	}

	// Seated: the horizontal move is replaced by a walk to the stand position.
	// Through move(), not a teleport, so a stand spot an inch inside a wall just
	// stops the player short of it rather than putting them in the wall.
	if (m_mountOwner)
	{
		m_playerVelocity.X = 0.0f;
		m_playerVelocity.Z = 0.0f;
		cct.displacement.x = 0.0f;
		cct.displacement.z = 0.0f;

		if (m_mount.hasStand)
		{
			const physx::PxExtendedVec3 foot = cct.controller->getFootPosition();
			const float dx = m_mount.standX - static_cast<float>(foot.x);
			const float dz = m_mount.standZ - static_cast<float>(foot.z);
			const float dist = sqrtf(dx * dx + dz * dz);

			// Walk pace, so a gun taken from beside it does not yank the view.
			const float step = g_walkSpeed * elapsedSeconds;
			if (dist > 0.005f)
			{
				const float k = (dist > step) ? (step / dist) : 1.0f;
				cct.displacement.x = dx * k;
				cct.displacement.z = dz * k;
			}
		}
	}

	if (mantling)
		cct.displacement = m_mantle.step(*cct.controller, elapsedSeconds);

	// Noclip overrides the whole velocity/gravity pipeline: fly along the camera
	// look vector (pitch included), with jump/crouch as world up/down. Same
	// pitch/yaw convention as Math::GetDirectionVector. The move() call below
	// becomes a collision-free setPosition().
	if (m_noclip)
	{
		const float pitchRad = deg2rad(m_cameraPitch);
		const float yawRad    = deg2rad(m_cameraYaw);

		const vector3df fwd(sinf(yawRad) * cosf(pitchRad), -sinf(pitchRad), cosf(yawRad) * cosf(pitchRad));
		const vector3df rgt(sinf(yawRad + __pi / 2.0f), 0.0f, cosf(yawRad + __pi / 2.0f));

		vector3df fly(0.0f, 0.0f, 0.0f);
		if (!isPlayerLocked() && !g_PlayerInventoryIsDisplaying)
		{
			auto* in = InputManager::Get();
			if (in->isActionPressed("forward"))  fly += fwd;
			if (in->isActionPressed("backward")) fly -= fwd;
			if (in->isActionPressed("strafer"))  fly += rgt;
			if (in->isActionPressed("strafel"))  fly -= rgt;
			if (in->isActionPressed("jump"))     fly.Y += 1.0f;
			if (in->isActionPressed("crouch"))   fly.Y -= 1.0f;
		}
		if (fly.getLengthSQ() > 0.0001f)
			fly.normalize();

		const float flySpeed = (InputManager::Get()->isActionPressed("sprint") ? g_noclipFastSpeed : g_noclipSpeed);

		cct.displacement = physx::PxVec3(fly.X, fly.Y, fly.Z) * (flySpeed * elapsedSeconds);

		m_playerVelocity.set(0.0f, 0.0f, 0.0f);
		g_isOnSurface = false;
	}

	// Simulated bodies: pushes, weight and the ride on a floating prop. Handed
	// the player's OWN motion, before the kinematic-mover delta below is added,
	// so an elevator's speed never counts as the player shoving.
	if (m_noclip)
		CharacterInteraction::reset(m_physicsBody);
	else
	{
		cct.displacement += CharacterInteraction::beforeMove(m_physicsBody, *cct.controller, cct.displacement, elapsedSeconds);

		// The river, after the player's own motion for the same reason.
		updateWaterCarry(swimming, onRope || onLadder || mantling || m_mountOwner, elapsedSeconds);
		cct.displacement += PxVec3(m_waterCarry.X, 0.0f, m_waterCarry.Z) * elapsedSeconds;
	}

	// Ride kinematic movers (elevators, doors): PhysX CCTs are not carried by
	// kinematic platforms, so track the actor under our feet and add its
	// per-frame pose delta to our displacement while grounded.
	{
		physx::PxRigidDynamic* mover = nullptr;
		if (g_isOnSurface)
		{
			const physx::PxExtendedVec3 foot = cct.controller->getFootPosition();
			auto ray = PhysicsManager::Get()->raycast(
				irr::core::vector3df(static_cast<float>(foot.x),
				                     static_cast<float>(foot.y) + 0.2f,
				                     static_cast<float>(foot.z)),
				irr::core::vector3df(0.0f, -1.0f, 0.0f), 0.6);
			if (ray.hit && ray.data.hasBlock && ray.data.block.actor)
			{
				auto* dyn = ray.data.block.actor->is<physx::PxRigidDynamic>();
				// The CCT's own capsule is also a kinematic dynamic — skip self
				if (dyn && dyn != cct.controller->getActor() &&
					(dyn->getRigidBodyFlags() & physx::PxRigidBodyFlag::eKINEMATIC))
					mover = dyn;
			}
		}

		if (mover)
		{
			const physx::PxVec3 pos = mover->getGlobalPose().p;
			if (mover == m_groundMover && !mantling)   // a mantle follows its own ledge
				cct.displacement += pos - physx::PxVec3(m_groundMoverLastPos.X, m_groundMoverLastPos.Y, m_groundMoverLastPos.Z);
			m_groundMoverLastPos = irr::core::vector3df(pos.x, pos.y, pos.z);
		}
		m_groundMover = mover;
	}

	PxControllerCollisionFlags collisionFlags;
	if (m_noclip)
	{
		// Hard teleport — PxController::setPosition ignores geometry, unlike ::move.
		const physx::PxExtendedVec3 pos = cct.controller->getPosition();
		cct.controller->setPosition(physx::PxExtendedVec3(
			pos.x + cct.displacement.x,
			pos.y + cct.displacement.y,
			pos.z + cct.displacement.z));
		m_smoothedY = static_cast<float>(cct.controller->getPosition().y); // no vertical smoothing lag while flying
	}
	else
	{
		const double traceYBefore = cct.controller->getPosition().y;
		const vector3df gripBefore = ropeGrip(*cct.controller);
		collisionFlags = cct.controller->move(cct.displacement, 0.001f, elapsedSeconds, filters);
		CharacterInteraction::afterMove(m_physicsBody, *cct.controller, isSwimming());

		if (onRope)
		{
			const vector3df grip = ropeGrip(*cct.controller);
			m_climber.settle(grip);

			// Swayed into something. Keep the speed that was really made, or the
			// wall stores the sway and gives it back at the corner.
			if (elapsedSeconds > 0.0f && (collisionFlags &
				(PxControllerCollisionFlag::eCOLLISION_SIDES | PxControllerCollisionFlag::eCOLLISION_UP)))
			{
				const vector3df made = (grip - gripBefore) / elapsedSeconds;
				if (made.getLengthSQ() < m_playerVelocity.getLengthSQ())
					m_playerVelocity = worldToView(made, m_cameraYaw);
			}

			// Climbed down to the floor.
			if (ropeClimb < 0.0f && (collisionFlags & PxControllerCollisionFlag::eCOLLISION_DOWN))
			{
				letGoOfRope();
				onRope = false;
			}
		}
		else if (mantling)
		{
			const Mantle::Result result = m_mantle.settle(*cct.controller, currentTime);

			// Step off the climb already moving, if that is what is being asked for.
			if (result == Mantle::MR_DONE && !isPlayerLocked() && InputManager::Get()->isActionPressed("forward"))
				m_playerVelocity.Z = 3.0f;

			if (result != Mantle::MR_CLIMBING && Mantle::g_testMs > 0.0f)
			{
				const physx::PxExtendedVec3 foot = cct.controller->getFootPosition();
				spdlog::info("mantle test: {}{}, feet {:.2f} {:.2f} {:.2f}",
					result == Mantle::MR_DONE ? "climbed" : "blocked",
					m_mantle.needsCrouch() ? " (crouched)" : "", foot.x, foot.y, foot.z);
				Mantle::g_testMs = 0.0f;
			}
		}
		else if (!m_climber.holding())
		{
			// Jumping or falling into a rope catches it.
			const vector3df grip  = ropeGrip(*cct.controller);
			const unsigned  rope  = HangingRopes::touching(grip);

			if (rope != m_ropeJustLeft || (g_isOnSurface && m_playerVelocity.Y <= 0.0f))
				m_ropeJustLeft = 0;

			if (rope != 0 && rope != m_ropeJustLeft && !g_isOnSurface && !isSwimming() && !onLadder
				&& !m_isDead && !isPlayerLocked() && !m_mountOwner)
				grabRope(rope, grip);
		}

		// --- swim_trace (TEMPORARY) ------------------------------------------
		// Logged while in or near water. wantDY vs gotDY is the tell for a
		// collision: the CCT was asked to move and something stopped it.
		static int s_traceTail = 0;
		if (isSwimming() || m_isHeadUnderWater || m_waterDepth > 0.0f)
			s_traceTail = 90;   // keep logging ~1.5 s after leaving the water
		if (g_swimTrace && s_traceTail > 0)
		{
			--s_traceTail;
			static std::ofstream s_trace;
			if (!s_trace.is_open())
			{
				s_trace.open("swim_trace.log", std::ios::out | std::ios::trunc);
				s_trace << "t dt cctY smY eyeY surf below velY wantDY gotDY "
				           "isSwim swimming headUnder onSurf flags(D/U/S) wjLeft jump jumpConsumed isJumping x z carryX carryZ depth\n";
			}
			const float eyeY  = camera.camera->getAbsolutePosition().Y;
			const double yNow = cct.controller->getPosition().y;
			char line[512];
			snprintf(line, sizeof(line),
				"%d %d %.3f %.3f %.3f %.3f %.3f %.3f %.4f %.4f %d %d %d %d %d%d%d %d %d %d %d %.3f %.3f %.3f %.3f %.2f\n",
				currentTime, static_cast<int>(dt),
				yNow, m_smoothedY, eyeY, m_waterSurfaceY,
				(m_waterSurfaceY + g_swimEyeRest) - eyeY, m_playerVelocity.Y,
				cct.displacement.y, static_cast<float>(yNow - traceYBefore),
				isSwimming() ? 1 : 0, swimming ? 1 : 0, m_isHeadUnderWater ? 1 : 0, g_isOnSurface ? 1 : 0,
				(collisionFlags & PxControllerCollisionFlag::eCOLLISION_DOWN)  ? 1 : 0,
				(collisionFlags & PxControllerCollisionFlag::eCOLLISION_UP)    ? 1 : 0,
				(collisionFlags & PxControllerCollisionFlag::eCOLLISION_SIDES) ? 1 : 0,
				m_waterJumpUntil - currentTime,
				InputManager::Get()->isActionPressed("jump") ? 1 : 0,
				m_jumpConsumed ? 1 : 0, m_isJumping ? 1 : 0,
				cct.controller->getPosition().x, cct.controller->getPosition().z,
				m_waterCarry.X, m_waterCarry.Z, m_waterDepth);
			s_trace << line;
			s_trace.flush();
		}
	}
	
	// Frame-based buffering to prevent collision flag flicker from causing head bob jitter
	// Requires multiple consecutive airborne frames before switching state
	const int requiredAirborneFrames = 3;  // Must be airborne for 3 frames to switch state
	
	bool hasGroundCollision = static_cast<bool>(collisionFlags & PxControllerCollisionFlag::eCOLLISION_DOWN);
	
	if (hasGroundCollision)
	{
		// Immediately set grounded when collision detected
		g_isOnSurface = true;
		m_airborneFrameCount = 0;
	}
	else
	{
		// Count consecutive airborne frames
		m_airborneFrameCount++;
		
		// Only switch to airborne after enough consecutive airborne frames
		if (m_airborneFrameCount >= requiredAirborneFrames)
		{
			g_isOnSurface = false;
		}
		// Otherwise stay grounded (ignores single-frame flickers)
	}

	// Position update: snap horizontal for instant, snappy response; smooth only
	// the vertical axis (framerate-independent) to absorb stair-step and PhysX
	// overlap-recovery jitter without dragging horizontal movement behind input.
	vector3df targetPosition = vector3df(
		static_cast<float>(cct.controller->getPosition().x),
		static_cast<float>(cct.controller->getPosition().y),
		static_cast<float>(cct.controller->getPosition().z));

	// Climbing, there are no steps to absorb, only lag to add.
	const float kVerticalSmoothRate = (onRope || mantling) ? 60.0f : 18.0f;  // higher = snappier, lower = smoother
	float yFactor = 1.0f - expf(-kVerticalSmoothRate * (dt / 1000.0f));
	m_smoothedY += (targetPosition.Y - m_smoothedY) * yFactor;

	vector3df smoothedPosition(targetPosition.X, m_smoothedY, targetPosition.Z);

	transform.setPosition(smoothedPosition);

	if (cct.hitboxNode)
	{
		auto* capsule  = static_cast<physx::PxCapsuleController*>(cct.controller);
		float h        = static_cast<float>(capsule->getHeight());
		float r        = static_cast<float>(capsule->getRadius());
		float diameter = 2.0f * r;
		// smoothedPosition is already the PhysX capsule centre (foot + r + h/2),
		// so no additional offset is needed — the cube origin is also at its centre.
		cct.hitboxNode->setPosition(smoothedPosition);
		cct.hitboxNode->setScale(vector3df(diameter, h + 2.0f * r, diameter));
	}

	// Smooth crouch transition using lerp
	if (abs(m_currentCrouchHeight - m_targetCrouchHeight) > 0.01f)
	{
		// Lerp current height towards target height
		float lerpAmount = m_crouchLerpSpeed * (dt / 1000.0f);
		m_currentCrouchHeight += (m_targetCrouchHeight - m_currentCrouchHeight) * lerpAmount;
		
		// Clamp to target if very close to avoid jittering
		if (abs(m_currentCrouchHeight - m_targetCrouchHeight) < 0.01f)
		{
			m_currentCrouchHeight = m_targetCrouchHeight;
		}
		
		// Apply the lerped height to the capsule controller
		cct.controller->resize(m_currentCrouchHeight * IRR_PHYSX_DIM_SCALAR);
	}

	// Movement detection for head bob - use actual CCT position, not interpolated transform
	vector3df currentCCTPosition = vector3df(
		static_cast<float>(cct.controller->getPosition().x),
		static_cast<float>(cct.controller->getPosition().y),
		static_cast<float>(cct.controller->getPosition().z));

	// Being carried by a current is not walking: without this, standing still in a
	// river bobs the head and plays footsteps.
	const bool onlyCarried = m_waterCarry.getLengthSQ() > 0.0f
		&& m_playerVelocity.X * m_playerVelocity.X + m_playerVelocity.Z * m_playerVelocity.Z < 0.01f;

	if (!onlyCarried &&
		(currentCCTPosition.X > m_lastCCTPosition.X || currentCCTPosition.Z > m_lastCCTPosition.Z ||
		 currentCCTPosition.X < m_lastCCTPosition.X || currentCCTPosition.Z < m_lastCCTPosition.Z))
	{
		m_isMoving = true;
		
		// Head bob runs whenever moving (not tied to ground state to avoid jitter)
		// Scale head bob frequency based on movement modifier
		// Base speed (1.0) + sprint (1.0) or crouch (-0.7)
		float speedMultiplier = targetSpeed / g_walkSpeed;
		float speedBasedFrequency = g_headBobFrequency * speedMultiplier;
		
		// Update head bob timer when moving (frequency scales with speed)
		g_headBobTimer += speedBasedFrequency * (dt / 1000.0f);
		
		// Calculate head bob value
		float bobValue = sin(g_headBobTimer);
		// The walk bob is a footfall cadence -- it has no business running while
		// swimming, where the swim sway up in the FX block is the whole motion.
		float bobOffset = (isSwimming() || onRope || mantling) ? 0.0f : bobValue * g_headBobAmplitude;
		
		// Calculate base camera offset based on current crouch height (lerped smoothly)
		// Map height from [0.5, 2.0] to camera offset [0.25, 0.8]
		float baseOffset = 0.25f + (m_currentCrouchHeight - 0.5f) * ((0.8f - 0.25f) / (2.0f - 0.5f));
		
		// Combine base offset + head bob + landing dip
		camera.offset.Y = baseOffset + bobOffset + fxY;
		
		// Play footstep when bob crosses zero going down (foot hits ground)
		// Use airborne frame count instead of g_isOnSurface for more reliable ground detection
		// m_airborneFrameCount < 3 means player is effectively on ground (even if PhysX collision flags flicker)
		if (!isSwimming() && !onLadder && !onRope && !m_isSliding && m_airborneFrameCount < 3)
		{
			// Only play if enough time has elapsed since last footstep
			if (/*g_lastHeadBobValue > 0.0f && bobValue <= 0.0f &&*/ currentTime - m_lastFootstepTime >= m_minFootstepInterval && !isSwimming())
			{
				playFootStepSound(player, currentTime, 0);

				m_lastFootstepTime = currentTime;
			}
		}
		
		g_lastHeadBobValue = bobValue;
	}
	else
	{
		m_isMoving = false;
		
		// Immediately snap camera to rest position when stopped
		float targetY = 0.25f + (m_currentCrouchHeight - 0.5f) * ((0.8f - 0.25f) / (2.0f - 0.5f));
		camera.offset.Y = targetY + fxY;
		
		// Reset head bob state
		g_headBobTimer = 0.0f;
		g_lastHeadBobValue = 0.0f;
	}

	// Swim float, on top of whatever the walk bob left behind. ADDED rather than
	// assigned so the not-moving branch's snap-to-rest still sets the base
	// height -- floating idle should still breathe.
	camera.offset.Y += m_swimBobOffset;

	// --- Water surface transitions ------------------------------------------
	// Edge-triggered off the flags the volume test pushes in. Breaking the
	// surface gets its own small punch: without one, going from underwater to
	// air is a silent overlay switch and the moment does not land.
	if (m_wasHeadUnderWater && !m_isHeadUnderWater && isSwimming())
		g_CameraFX.addLandingBob(0.9f);

	if (m_wasSwimming && !isSwimming())
		g_CameraFX.addFovKick(1.5f);          // out of the water, the view opens up

	m_wasSwimming       = isSwimming();
	m_wasHeadUnderWater = m_isHeadUnderWater;

	// --- Breath ---------------------------------------------------------------
	// After the transitions so it sees this frame's flags. Airless = the EYE is
	// under water (never the chest: swimming head-up must not drown) or inside a
	// CONTENT_NOAIR brush. The damage goes through the same chokepoint as fall
	// damage so god/buddha apply; DROWN skips the gore, which would otherwise
	// spray blood from the player's bounding box on every tick.
	{
		const bool airless = m_isHeadUnderWater || m_breath.inAirlessVolume();
		const PlayerBreath::TickResult breathTick = m_breath.tick(dt, airless, !m_isDead, m_noclip);

		if (breathTick.damage > 0)
		{
			WorldManager::Get()->gameplaySystem()->damageEntity(
				player.getComponent<DescriptorComponent>().id, breathTick.damage, DAMAGE_TYPE::DROWN);
		}

		// Assets may not exist yet -- a missing sound is logged at load and play()
		// on it is a no-op, so these are safe to fire regardless.
		if (breathTick.gasp)
		{
			sound.play("gasp");
			g_CameraFX.addFovKick(1.0f);
		}

		g_PlayerData.breathFraction = m_breath.fraction();
		g_PlayerData.breathHudAlpha = m_breath.hudAlpha();
		g_PlayerData.isDrowning     = m_breath.isDrowning();
	}

	m_lastCCTPosition = currentCCTPosition;
	lastPlayerPosition = transform.getPosition();

	// CRITICAL: Update weapon AFTER all camera/CCT updates complete
	// This ensures effects spawn with current frame's camera/player position

	if (!m_isDead)
	{
		m_weaponController.update();
	}

	// Ropes, after the weapons so one hung this frame starts to unroll in it. The
	// held one is drawn in front of the body as the camera sees it this frame
	// (CameraSystem posed it earlier this tick), or it would run through the eye.
	if (m_climber.holding())
	{
		const vector3df eye = camera.camera->getAbsolutePosition();
		HangingRopes::setHeld(m_climber.rope(), eye + m_ropeSide * 0.36f - vector3df(0.0f, 0.3f, 0.0f));
	}
	HangingRopes::update(dt / 1000.0f);

	// Dynamite: after the camera is final for the frame, so the stick leaves
	// from where the player is actually looking. Live sticks tick even after
	// the thrower dies -- a lit fuse does not care.
	updateGrenade(player, currentTime, dt);
	ThrownDynamite::update(dt);

	Lockpicking::update(dt);

#ifndef DISABLE_HUD_AND_INV
	// The old InventoryController::update() was never called from anywhere, which
	// is why Tab did nothing. Ticked here, after the weapon controller, so the
	// panel's input grab happens after weapon input has been read for the frame.
	//
	// The F2 tuner's cursor request is handed over rather than taken: this is
	// the only place that can see both controllers, and InventoryController is
	// the single writer of the cursor and input-lock flags.
	m_inventoryController.update(m_weaponController.isViewmodelDebugOpen() || m_weaponController.weaponWantsCursor(),
		Engine::Get()->isDebugConsoleVisible());
#endif

	// A .pak carrying a player.sav was loaded. Applied HERE, after the weapon
	// controller's update, for two reasons: the weapons are constructed in
	// init() but precache()d and init()ed on the controller's FIRST update, so
	// before that call weaponType() has not been set on any of them and the
	// restore would address nothing; and staging means this works identically
	// whether the load happened before PlayerController::init() (boot) or
	// without re-initing it at all (a mid-game checkpoint load).
	bool loadedSave  = false;   // resumed from a pak's player.sav
	bool carriedOver = false;   // walked in from another level

	if (WorldManager::Get()->hasPendingPlayerState())
	{
		PlayerSaveState state;
		bool            fromSaveFile = false;
		if (WorldManager::Get()->takePendingPlayerState(state, &fromSaveFile))
		{
			applyPlayerState(state, fromSaveFile);

			loadedSave  = fromSaveFile;
			carriedOver = !fromSaveFile;
		}
	}

	// The start marker's items. AFTER the block above, because applying a state
	// replaces the inventory outright. A save already holds whatever is left of
	// them, so it never gets them again; a carried player gets them again only if
	// the marker asks for it.
	//
	// Straight into the inventory, not through giveItem(): that would use up an
	// auto-use item on the spot, and these are meant to be in the pouch.
	if (!m_startItems.empty())
	{
		if (!loadedSave && (!carriedOver || m_startItemsOnTransition))
		{
			for (auto& stack : m_startItems)
			{
				const int added = m_inventoryController.inventory().add(stack.id, stack.count, stack.data);

				if (added > 0)
					spdlog::info("Start marker gave the player {}x '{}'", added, stack.id);
			}
		}
		else
		{
			spdlog::info("Start marker items not given: player state came from a {}",
			    loadedSave ? "save" : "level transition");
		}

		m_startItems.clear();
	}

	if (damage.didReceiveDamage() && !m_isDead)
	{
		// A drowning tick chokes rather than grunts.
		if (damage.lastReceivedType == DAMAGE_TYPE::DROWN)
			sound.play("drown" + std::to_string(rand() % 2 + 1));
		else
			sound.play("damage" + std::to_string(rand() % 2 + 1));
	}
#ifdef DISPLAY_PLAYER_STATS
	DisplayPlayerStats(m_groundMaterial);
#endif

	m_hudController.update(g_PlayerData, m_inventoryController.isInventoryDisplaying());
	m_interactionController.update(g_PlayerData);
}

// Once per RENDERED frame, from Engine's variable-timestep UI pass — unlike
// update(), which is inside the fixed-timestep loop and can run zero times in a
// frame. Every ImGui window the player sees has to be submitted from here, or it
// vanishes on the zero-step frames and reads as flicker.
void PlayerController::updateUI(float dt)
{
	m_weaponController.updateUI();
	Lockpicking::updateUI();

#ifndef DISABLE_HUD_AND_INV
	m_inventoryController.updateUI();
#endif
}

void PlayerController::destroy()
{
	Lockpicking::reset();
	m_climber.letGo();
	HangingRopes::clearAll();

#ifndef DISABLE_HUD_AND_INV
	m_hudController.destroy();
#endif

	m_interactionController.destroy();

#ifndef DISABLE_HUD_AND_INV
	m_inventoryController.destroy();
#endif

	m_weaponController.destroy();

	// Lit sticks are raw scene nodes with PhysX bodies; they must not outlive
	// the game session into the editor.
	ThrownDynamite::clearAll();
	m_grenadePrevValid = false;

	// Mid-throw: drop the sequence. The weapon controller's init() clears the
	// holster lock it was holding, so nothing needs releasing here.
	grenadeAnimStop();
	m_grenadeState  = GTS_IDLE;
	m_grenadeQueued = false;

	m_firstUpdate = true;

}

// The "grenade" action: throw a lit stick of dynamite.
//
// The weapon in hand is put away first (the holster lock the mounted gun uses,
// so its own unequip animation plays and no other switch can interfere), the
// throw plays, and releasing the lock draws the same weapon back. The stick
// only comes out of the pool at the release, so anything that aborts the
// sequence before then costs nothing.
void PlayerController::updateGrenade(anax::Entity& player, int currentTime, float dt)
{
	if (!player.hasComponent<CameraComponent>()) return;
	irr::scene::ICameraSceneNode* cam = player.getComponent<CameraComponent>().camera;
	if (!cam) return;

	const vector3df eye = cam->getAbsolutePosition();

	// Measured, not taken from m_playerVelocity (whose X/Z are local-frame).
	// Smoothed a little and clamped, so a teleport or a respawn cannot fire
	// the stick off at a thousand metres a second.
	if (m_grenadePrevValid && dt > 0.0f)
	{
		vector3df v = (eye - m_grenadePrevEye) / (dt / 1000.0f);
		if (v.getLength() > 20.0f) v.set(0.0f, 0.0f, 0.0f);
		m_grenadeEyeVel = m_grenadeEyeVel * 0.5f + v * 0.5f;
	}
	m_grenadePrevEye   = eye;
	m_grenadePrevValid = true;

	const bool keyDown = InputManager::Get()->isActionPressed("grenade")
		&& !m_inventoryController.isInventoryDisplaying();
	const bool pressed = keyDown && !m_grenadeKeyHeld;
	m_grenadeKeyHeld = keyDown;

	// Hands taken: dead, locked (cutscene / dialogue) or on a mounted gun. Any
	// of them mid-sequence calls the throw off. Under water is allowed -- the
	// water takes most of the throw's speed (ThrownDynamite) and the fuse burns
	// on regardless.
	const bool handsBusy = m_isDead || isPlayerLocked() || m_mountOwner || m_climber.holding();

	const bool haveStick   = m_weaponController.reserveAmmo(AMMO_DYNAMITE) > 0;
	const bool cooledDown  = (currentTime - m_lastGrenadeTime) >= m_grenadeCooldown;

	if (m_grenadeState != GTS_IDLE && handsBusy)
	{
		cancelGrenadeThrow();
		return;
	}

	// A tap anywhere in a throw already under way queues the next stick: it
	// goes as soon as this one is gone and the cooldown allows, without the
	// weapon coming back in between. Taken HERE, before the chain below, so
	// the press that starts a throw from IDLE cannot also queue a second one.
	if (m_grenadeState != GTS_IDLE && pressed && haveStick)
		m_grenadeQueued = true;

	// The states run as a fall-through chain rather than a switch, so a throw
	// that is already empty-handed (or whose timers are zero) moves through
	// more than one state in the same frame instead of losing a frame to each.

	if (m_grenadeState == GTS_IDLE)
	{
		if (!pressed || handsBusy || !cooledDown || !haveStick)
			return;

		m_weaponController.setHolstered(true);
		m_grenadeState     = GTS_HOLSTERING;
		m_grenadeStateTime = currentTime;
		m_grenadeQueued    = false;
	}

	if (m_grenadeState == GTS_HOLSTERING)
	{
		// The weapon's own put-away has played out. The timeout is a safety net
		// for a weapon whose unequip never reports finished; it throws with the
		// gun still on screen rather than holding the lock for ever.
		const bool empty   = m_weaponController.isHandsEmpty();
		const bool expired = (currentTime - m_grenadeStateTime) > m_grenadeHolsterTimeout;
		if (!empty && !expired)
			return;

		if (!empty)
			spdlog::warn("dynamite: weapon did not finish holstering in {} ms; throwing anyway",
				m_grenadeHolsterTimeout);

		grenadeAnimStart(currentTime);
		m_grenadeState     = GTS_WINDUP;
		m_grenadeStateTime = currentTime;
	}

	if (m_grenadeState == GTS_WINDUP)
	{
		if (!grenadeAnimReleased(currentTime))
			return;

		if (!releaseGrenade(cam, currentTime))
		{
			cancelGrenadeThrow();
			return;
		}

		m_grenadeState     = GTS_RECOVER;
		m_grenadeStateTime = currentTime;
		return;     // cooledDown was read before this release
	}

	if (m_grenadeState == GTS_RECOVER)
	{
		// Queued throw: straight into the next windup, hands still empty.
		if (m_grenadeQueued && haveStick && cooledDown)
		{
			m_grenadeQueued = false;
			grenadeAnimStart(currentTime);
			m_grenadeState     = GTS_WINDUP;
			m_grenadeStateTime = currentTime;
			return;
		}

		if (m_grenadeQueued && haveStick)
			return;     // waiting on the cooldown, hands stay empty

		if (!grenadeAnimFinished(currentTime))
			return;

		grenadeAnimStop();
		m_weaponController.setHolstered(false);     // draws the weapon held before
		m_grenadeState  = GTS_IDLE;
		m_grenadeQueued = false;
	}
}

// Spawns the stick, from the camera as it is at the release, and takes it out
// of the pool. False when it could not be thrown (no stick left, no aim, or
// ThrownDynamite refused it).
//
// With a real throw clip, the origin could come from the hand bone at the
// release frame instead of this fixed offset in front of the eye.
bool PlayerController::releaseGrenade(irr::scene::ICameraSceneNode* cam, int currentTime)
{
	if (!cam) return false;
	if (m_weaponController.reserveAmmo(AMMO_DYNAMITE) == 0) return false;

	const vector3df eye = cam->getAbsolutePosition();

	vector3df fwd = cam->getTarget() - eye;
	if (fwd.getLengthSQ() < 1.0e-6f) return false;
	fwd.normalize();

	vector3df flat(fwd.X, 0.0f, fwd.Z);
	if (flat.getLengthSQ() < 1.0e-6f) flat = vector3df(0.0f, 0.0f, 1.0f);
	flat.normalize();
	const vector3df right = vector3df(0.0f, 1.0f, 0.0f).crossProduct(flat).normalize();

	// From in front of the right shoulder. The HORIZONTAL push keeps the stick
	// clear of the player's own capsule even when looking straight down; the
	// look-vector push puts it where the aim is.
	vector3df origin = eye + flat * 0.55f + fwd * 0.2f + right * 0.15f - vector3df(0.0f, 0.15f, 0.0f);

	// Up against a wall: start it on the near side of the wall, not in it.
	{
		RaycastResultData hit = RenderManager::Get()->raycastWorldPosition(eye, origin, true);
		if (hit.hit)
		{
			vector3df back = eye - hit.point;
			const float len = back.getLength();
			origin = (len > 0.25f) ? hit.point + back * (0.2f / len) : eye;
		}
	}

	ThrownDynamite::Throw t;
	t.origin   = origin;
	t.velocity = fwd * ThrownDynamite::g_throwSpeed
	           + vector3df(0.0f, ThrownDynamite::g_throwLift, 0.0f)
	           + m_grenadeEyeVel;
	// End over end, about the throw's own right-hand axis, with some wobble.
	t.angularVelocity = right * -12.0f + vector3df(
		Engine::Get()->rng()->getFloat(-2.0f, 2.0f),
		Engine::Get()->rng()->getFloat(-2.0f, 2.0f),
		Engine::Get()->rng()->getFloat(-2.0f, 2.0f));
	t.fuseMs = ThrownDynamite::g_fuseMs;

	if (!ThrownDynamite::spawn(t))
		return false;

	m_weaponController.takeAmmo(AMMO_DYNAMITE, 1);
	m_lastGrenadeTime = currentTime;
	g_CameraFX.addShake(0.4f, 120.0f);
	return true;
}

// Abort whatever part of the throw is running. If the stick had not left the
// hand it was never taken from the pool. The weapon comes back unless a
// mounted gun has taken the hands: the mount then owns the holster lock, and
// its dismount draws the same weapon this throw put away.
void PlayerController::cancelGrenadeThrow()
{
	if (m_grenadeState == GTS_IDLE)
		return;

	grenadeAnimStop();

	if (!m_mountOwner)
		m_weaponController.setHolstered(false);

	m_grenadeState  = GTS_IDLE;
	m_grenadeQueued = false;
}

// ---- Throw animation (SKELETON) ---------------------------------------------
// Timers stand in for a first-person clip. To hook up a real one:
//
//   1. Build the arms-and-stick viewmodel once, hidden, the way a PlayerWeapon
//      builds its m_mesh in init(): an IAnimatedMeshSceneNode from e.g.
//      content/mesh/viewmodel/dynamite_throw.glb, parented to the camera.
//      Destroy it in PlayerController::destroy().
//   2. grenadeAnimStart(): setVisible(true), setAnimationSpeed(fps),
//      setLoopMode(false), setFrameLoop(windupFirst, throwLast). A cloth
//      whoosh here too. A lit-fuse psys on the stick's tip (ThrownDynamite's
//      fuse point) sells it as the same stick that flies away.
//   3. grenadeAnimReleased(): getFrameNr() >= releaseFrame. Hide the stick
//      in the hand (a separate mesh buffer, or a second node) on that frame.
//   4. grenadeAnimFinished(): getFrameNr() >= throwLast - 1. setFrameLoop
//      takes the end as an INDEX, so the last frame itself is never reached
//      (see Weapon_Melee's note on frame 122).
//   5. grenadeAnimStop(): setVisible(false); stop the fuse effect.
//
// Viewmodel animation rides Irrlicht's VIRTUAL timer, so slow motion slows
// the throw with it; the timers below use Engine time and do not.
//
// A chained throw (G during RECOVER) calls grenadeAnimStart() again without a
// Stop in between: restart the clip from the windup frame.

void PlayerController::grenadeAnimStart(int currentTime)
{
	m_grenadeAnimStartTime = currentTime;

	// TODO(throw anim): show the viewmodel and play the windup -> throw clip.
}

bool PlayerController::grenadeAnimReleased(int currentTime) const
{
	// TODO(throw anim): return m_throwNode->getFrameNr() >= kReleaseFrame;
	return (currentTime - m_grenadeAnimStartTime) >= static_cast<int>(ThrownDynamite::g_windupMs);
}

bool PlayerController::grenadeAnimFinished(int currentTime) const
{
	// TODO(throw anim): return m_throwNode->getFrameNr() >= kLastFrame - 1;
	return (currentTime - m_grenadeAnimStartTime)
		>= static_cast<int>(ThrownDynamite::g_windupMs + ThrownDynamite::g_recoverMs);
}

void PlayerController::grenadeAnimStop()
{
	// TODO(throw anim): hide the viewmodel and stop the clip.
}

void PlayerController::pause()
{

}

void PlayerController::resume()
{

}

void PlayerController::playFootStepSound(anax::Entity& player, int _time, int _delay)
{
    int n = rand() % 4 + 1;

    // Surface comes from the grounded movement branch's raycast (see m_groundMaterial).
    // Footsteps only fire while grounded, so it is always current here.
    std::string material = Engine::Get()->getMaterialBuilder().getMaterialName(m_groundMaterial);

	// Play a default sound if the material is invalid
    if (material == "invalid")
    {
		static int step = 2;

		step == 2 ? step = 1 : step = 2;

		SoundManager::Get()->sound()->play2D(std::string("content/sound/player/footstep/default" + std::to_string(step) + ".wav").c_str(), false, 0, 0.2f);

        return;
    }

    player.getComponent<SoundComponent>().play(material + std::to_string(n));
}

// ---------------------------------------------------------------------------
// Water jump
//
// Getting OUT of water is the part of swimming that fails silently. The swim
// flag drops the moment the chest clears the surface, gravity comes straight
// back, and the player falls into a loop of bobbing against the pool lip with
// no input that helps. Quake solved this with a short scripted hop; so does
// this. The caller suspends the swim movement branch for its duration (see
// m_waterJumpUntil) because water drag and the buoyancy spring would otherwise
// cancel the hop well before it cleared the lip.
//
// Every condition below is required:
//   - the player is pushing FORWARD, so you climb out of the edge you are
//     facing rather than whichever one you happen to be floating near;
//   - the eye is at or near the waterline -- you cannot climb out from the
//     bottom of a pool;
//   - something steep is directly in front, within arm's reach;
//   - and there is NOTHING in front at head height above the surface, i.e. it
//     is a lip to climb onto and not a sheer wall. Hopping at a cliff face just
//     drops the player straight back in, which feels worse than not trying.
//
// The probes go through the scene collision manager rather than PhysicsManager,
// for the same reason the slope and wall checks in update() do: this needs the
// triangle normal, and a physics ray would also have to be filtered against the
// player's own CCT capsule.
// ---------------------------------------------------------------------------
bool PlayerController::tryWaterJump(const irr::core::vector3df& position, float eyeY, float forwardInput, int currentTime)
{
	if (forwardInput <= 0.0f)
		return false;

	// Only from the surface. Half a unit of slack so a bob trough still counts.
	if (eyeY < m_waterSurfaceY - 0.5f)
		return false;

	auto* collMgr = RenderManager::Get()->sceneManager()->getSceneCollisionManager();
	if (!collMgr)
		return false;

	const float yawRad = deg2rad(m_cameraYaw);
	const vector3df fwd(sinf(yawRad), 0.0f, cosf(yawRad));

	// Probes are anchored to the WATERLINE, not to the capsule, so the same two
	// heights mean the same thing however deep the player is floating.
	auto probe = [&](float heightAboveSurface, float reach, vector3df& outNormal) -> bool
	{
		const vector3df origin(position.X, m_waterSurfaceY + heightAboveSurface, position.Z);

		irr::core::triangle3df tri;
		vector3df              point;
		irr::core::line3df     ray(origin, origin + fwd * reach);

		if (!collMgr->getSceneNodeAndCollisionPointFromRay(ray, point, tri))
			return false;

		outNormal = tri.getNormal();
		outNormal.normalize();
		if (outNormal.Y < 0.0f) outNormal = -outNormal;
		return true;
	};

	const float maxWalkSlopeY = 0.5f;   // same threshold the slope checks use

	// A wall just under the surface to push off.
	vector3df wallN;
	if (!probe(-0.35f, 0.9f, wallN))
		return false;
	if (wallN.Y >= maxWalkSlopeY)
		return false;                   // a ramp: just swim up it

	// ...and clear air above it.
	vector3df aboveN;
	if (probe(1.1f, 0.9f, aboveN))
		return false;

	m_playerVelocity.Y = g_swimClimbSpeed;
	m_playerVelocity.X = 0.0f;
	m_playerVelocity.Z = g_swimClimbPush;   // local space: +Z is forward

	m_waterJumpUntil = currentTime + 450;
	m_isJumping      = true;
	g_lastJumpTime   = currentTime;

	g_CameraFX.addLandingBob(0.8f);
	return true;
}

// Eases m_waterCarry toward what the water is doing to the player this frame.
// Swimming speed is already relative to the water, so this one vector is the whole
// effect: upstream is slow because the water is moving against you.
void PlayerController::updateWaterCarry(bool swimming, bool held, float seconds)
{
	if (held)
	{
		m_waterCarry.set(0.0f, 0.0f, 0.0f);
		return;
	}

	vector3df target(0.0f, 0.0f, 0.0f);
	float     rate;   // 1/sec

	if (swimming)
	{
		target = m_waterFlow;
		rate   = g_swimFriction;
	}
	else if (!g_isOnSurface)
	{
		// Out of the water with nothing to push against: a jump keeps its drift.
		rate = 0.5f;
	}
	else if (m_waterDepth > 0.0f && !m_physicsBody.ground)
	{
		// Feet down. Harder with depth, and a weak push does nothing, so a gentle
		// stream cannot slide someone who is standing still.
		const float t    = clamp((m_waterDepth - 0.25f) / 0.75f, 0.0f, 1.0f);
		const vector3df push = m_waterFlow * (t * t * (3.0f - 2.0f * t));
		if (push.getLength() >= 0.5f)
			target = push;
		rate = g_swimFriction;
	}
	else
	{
		// Dry ground, or a floating prop: the prop already carries its rider.
		rate = 8.0f;
	}

	m_waterCarry += (target - m_waterCarry) * (1.0f - expf(-rate * seconds));

	if (target.getLengthSQ() == 0.0f && m_waterCarry.getLengthSQ() < 0.0001f)
		m_waterCarry.set(0.0f, 0.0f, 0.0f);
}

void PlayerController::playJumpSound(anax::Entity& player)
{
    // The jump frame skips the grounded branch, so m_groundMaterial still holds the
    // surface being pushed off — which is the one that should make the noise.
    std::string material = Engine::Get()->getMaterialBuilder().getMaterialName(m_groundMaterial);

    if (material == "invalid")
        return;

    player.getComponent<SoundComponent>().play(material + "jump");
}

// ---------------------------------------------------------------------------
// Landing thump
//
// Two layers, because neither alone does the job:
//
//   1. The per-surface land sound already sitting in player.ent as
//      "<material>jump" (content/sound/player/footstep/FT*_J.wav -- Unreal's
//      own landing set, which is why these read right for this effect). Routed
//      through SoundComponent, so its volume is whatever the entity file says
//      and does NOT follow the drop: this is the tap that says "feet, ground".
//
//   2. On a hard landing only, the surface's HEAVY physics impact underneath
//      it, played straight through the engine so the volume and pitch can
//      follow the fall. This is the weight. PhysicsSurfaces keys its sound
//      sets off E_MANAGED_MATERIAL, the same vocabulary as the footsteps, so
//      concrete thuds and sheet metal bangs with no mapping table in between.
//
// A placeholder set, deliberately: swapping layer 2 for a single authored
// landing sound is a one-line change here.
// ---------------------------------------------------------------------------
void PlayerController::playLandSound(anax::Entity& player, float fallSpeed)
{
    // m_groundMaterial is current for THIS frame -- see the deferred call site.
    const std::string material = Engine::Get()->getMaterialBuilder().getMaterialName(m_groundMaterial);

    if (material != "invalid")
    {
        player.getComponent<SoundComponent>().play(material + "jump");
    }
    else
    {
        // Unclassified texture: the same fallback the footsteps use.
        SoundManager::Get()->sound()->play2D("content/sound/player/footstep/default1.wav",
                                             false, 0, 0.25f);
    }

    if (fallSpeed < m_hardLandSpeed)
        return;

    const std::vector<std::string>& files =
        PhysicsSurfaces::sounds(static_cast<uint16_t>(m_groundMaterial), true);
    if (files.empty())
        return;

    const float t = std::min((fallSpeed - m_hardLandSpeed) /
                             (m_hardLandMaxSpeed - m_hardLandSpeed), 1.0f);

    // Pitched DOWN as the fall gets worse: the same sample reads as a bigger
    // mass the lower it sits, which is cheaper than owning two sets of files.
    SoundManager::Get()->sound()->play2D(files[rand() % files.size()].c_str(),
                                         false, 2, 0.45f + 0.55f * t,
                                         "player_land", false, 0.92f - 0.12f * t);
}

// ---------------------------------------------------------------------------
// Save sidecar
//
// This replaces a savePlayerData()/loadPlayerData() pair that was never called
// from anywhere and could never have worked: the writer used cereal and the
// reader hand-rolled tinyxml2 over a different shape entirely.
// ---------------------------------------------------------------------------

bool PlayerController::capturePlayerState(PlayerSaveState& out) const
{
	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

	// No live player to read. Reported rather than written as zeroes, so a save
	// taken with no player loaded leaves the sidecar out and the pak stays a
	// plain map.
	if (!player.isValid() || !player.hasComponent<DamageReceiverComponent>())
		return false;

	auto* weapons = const_cast<WeaponController*>(&m_weaponController);

	out          = PlayerSaveState();
	out.version  = PlayerSaveState::CURRENT_VERSION;

	// Straight from the component, NOT from g_PlayerData: that field is a copy
	// refreshed once a frame, and reading it here would save whatever the value
	// was before this frame's damage landed.
	out.health = player.getComponent<DamageReceiverComponent>().health;

	out.reserve.reserve(AMMO_COUNT);
	for (auto i = 0U; i < AMMO_COUNT; ++i)
		out.reserve.emplace_back(static_cast<int>(weapons->reserveAmmo(static_cast<AMMO_TYPE>(i))));

	for (auto& weapon : weapons->m_player_weapon)
	{
		if (!weapon)
			continue;

		const PLAYER_WEAPON type = weapon->weaponType();

		if (weapons->hasWeapon(type))
			out.owned.emplace_back(static_cast<int>(type));

		// Recorded for every weapon, owned or not. A gun dropped and picked up
		// again should come back in the state it was left in, and the record is
		// three ints.
		WeaponMagState mag;
		weapon->saveMagState(mag);

		WeaponMagRecord record;
		record.weapon = static_cast<int>(type);
		record.slot0  = mag.slots[0];
		record.slot1  = mag.slots[1];
		record.slot2  = mag.slots[2];
		record.slot3  = mag.slots[3];
		record.charge = mag.charge;

		out.mags.emplace_back(record);
	}

	out.currentWeapon = static_cast<int>(weapons->currentWeaponType());

	for (auto& stack : m_inventoryController.inventory().stacks())
	{
		ItemStackRecord record;
		record.id    = stack.id;
		record.count = stack.count;
		record.data  = stack.data;

		out.items.emplace_back(std::move(record));
	}

	// Ranks only — the resolved stat and unlock caches are derived and are
	// rebuilt from these on load.
	std::vector<std::pair<std::string, int>> ranks;
	SkillSystem::Get()->captureRanks(ranks);

	out.skillPoints = SkillSystem::Get()->unspentPoints();

	for (auto& entry : ranks)
	{
		SkillRankRecord record;
		record.id   = entry.first;
		record.rank = entry.second;

		out.skills.emplace_back(std::move(record));
	}

	// Where to resume. FOOT position, not the entity transform: the transform
	// carries a vertically smoothed capsule centre (see m_smoothedY), so a save
	// taken mid-step would come back a few centimetres off the floor and the
	// error would compound over repeated save/load cycles.
	if (player.hasComponent<CCTComponent>() && player.getComponent<CCTComponent>().controller)
	{
		const physx::PxExtendedVec3 foot =
			player.getComponent<CCTComponent>().controller->getFootPosition();

		out.hasPosition = true;
		out.posX = static_cast<float>(foot.x);
		out.posY = static_cast<float>(foot.y);
		out.posZ = static_cast<float>(foot.z);
		out.yaw  = m_cameraYaw;
	}

	return true;
}

void PlayerController::applyPlayerState(const PlayerSaveState& in, bool restorePosition)
{
	// A sidecar from a newer build may mean a field this build reads differently
	// or an AMMO_TYPE it has never heard of. Refused rather than half-applied.
	if (in.version > PlayerSaveState::CURRENT_VERSION)
	{
		spdlog::warn("PlayerController::applyPlayerState(): sidecar version {} is newer than this build's {} — ignored",
		    in.version, PlayerSaveState::CURRENT_VERSION);
		return;
	}

	anax::Entity& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

	if (player.isValid() && player.hasComponent<DamageReceiverComponent>())
	{
		auto& damage = player.getComponent<DamageReceiverComponent>();

		// Through damageReceived, NOT health. GameplaySystem's damage pass
		// recomputes health as threshold - damageReceived every single frame,
		// so a direct write to health survives until the next tick and no
		// longer: this used to restore the saved health for one frame and then
		// silently snap back to full. damageReceived is the field that is
		// actually the state.
		//
		// Clamped to the entity's own threshold, which may differ from the one
		// the state was captured with, and kept above zero: health <= 0 marks
		// the entity not-alive, so a corrupt sidecar must not kill the player
		// on the frame they arrive.
		const int restored = (std::max)(1, (std::min)(in.health, damage.threshold));

		damage.damageReceived = damage.threshold - restored;
		damage.health         = restored;

		g_PlayerData.currentHealth = restored;
	}

	// Air is deliberately not in the sidecar: a load always starts with full
	// lungs, so a checkpoint saved mid-dive cannot become a drowning loop.
	m_breath.reset();
	m_waterCarry.set(0.0f, 0.0f, 0.0f);

	// Only the pools the sidecar actually mentions, so a save written before an
	// AMMO_TYPE was appended leaves the new pool alone instead of zeroing it.
	for (auto i = 0U; i < in.reserve.size() && i < AMMO_COUNT; ++i)
		m_weaponController.setAmmo(static_cast<AMMO_TYPE>(i), static_cast<unsigned int>(in.reserve[i] > 0 ? in.reserve[i] : 0));

	for (auto type : in.owned)
	{
		// autoEquip false: the weapon to raise is decided by currentWeapon below,
		// and letting each grant switch would leave the player holding whichever
		// one happened to be last in the list.
		m_weaponController.giveWeapon(static_cast<PLAYER_WEAPON>(type), false);
	}

	for (auto& record : in.mags)
	{
		WeaponMagState mag;
		mag.slots[0] = record.slot0;
		mag.slots[1] = record.slot1;
		mag.slots[2] = record.slot2;
		mag.slots[3] = record.slot3;
		mag.charge   = record.charge;

		m_weaponController.loadWeaponMagState(static_cast<PLAYER_WEAPON>(record.weapon), mag);
	}

	m_weaponController.switchWeapon(static_cast<PLAYER_WEAPON>(in.currentWeapon));

	// A v1 sidecar carries no items and leaves this empty, which correctly loads
	// as an empty pouch rather than as "do not touch the inventory".
	std::vector<ItemStack> items;
	items.reserve(in.items.size());

	for (auto& record : in.items)
	{
		ItemStack stack(record.id, record.count);
		stack.data = record.data;
		items.emplace_back(std::move(stack));
	}

	m_inventoryController.inventory().load(items);

	// Skills go in LAST, after every weapon has been granted. resolve() seeds
	// each weapon's starting capability bits from its defaultUnlocks(), so it
	// has to run once the weapons it asks are actually there — and applyRanks()
	// ends by resolving, which is what makes this ordering enough.
	//
	// A v1/v2 sidecar carries neither field, so this correctly clears the tree
	// rather than leaving a previous run's skills standing.
	std::vector<std::pair<std::string, int>> ranks;
	ranks.reserve(in.skills.size());

	for (auto& record : in.skills)
		ranks.emplace_back(record.id, record.rank);

	SkillSystem::Get()->applyRanks(ranks, in.skillPoints);

	// --- Resume point --------------------------------------------------------
	// Only for a state that came out of a pak's player.sav. A carry-over through
	// a level transition holds the position in the scene being LEFT, which the
	// destination's entry marker overrides by design, so restoring it there
	// would teleport the player to the previous level's coordinates.
	//
	// A v1-v3 sidecar has no position at all. Those saves resume through the
	// marker, which their scene.scn stores at the dragged spot -- see the
	// comment on PlayerSaveState::hasPosition.
	if (restorePosition && in.hasPosition && player.isValid()
		&& player.hasComponent<CCTComponent>())
	{
		auto& cct = player.getComponent<CCTComponent>();

		if (cct.controller)
		{
			m_mantle.cancel();

			// setFootPosition, not move(): this is a load, not a step, and the
			// spot is one the player already occupied, so geometry does not get
			// a vote. The capsule is placed where its feet were.
			cct.controller->setFootPosition(
				physx::PxExtendedVec3(in.posX, in.posY, in.posZ));

			// Read the CENTRE back rather than reusing the foot: the entity
			// transform and m_smoothedY both track getPosition(), the capsule
			// centre, and seeding them with a foot position would put the player
			// half a capsule into the floor for a frame -- long enough for a
			// trigger zone's overlap test, which reads the transform, to answer
			// on a point that was never where the player is.
			const physx::PxExtendedVec3 centre = cct.controller->getPosition();
			const irr::core::vector3df   centreIrr(
				static_cast<float>(centre.x),
				static_cast<float>(centre.y),
				static_cast<float>(centre.z));

			if (player.hasComponent<TransformComponent>())
				player.getComponent<TransformComponent>().setPosition(centreIrr);

			m_cameraYaw = in.yaw;

			// Kill the fall the spawn-to-marker frame may have started, so the
			// player does not arrive carrying downward velocity from a drop they
			// never took, and does not smooth down into the new spot from the
			// old one.
			m_playerVelocity.Y = 0.0f;
			m_smoothedY        = centreIrr.Y;
		}
	}
}

// --- Mounted weapon seat -----------------------------------------------------

bool PlayerController::mount(const PlayerMount& m, const void* owner)
{
	if (!owner)
		return false;

	// One seat at a time. The same owner calling again just refreshes the
	// limits, which is what lets a mount that is itself moving keep them current.
	if (m_mountOwner && m_mountOwner != owner)
		return false;

	// Nothing that already owns the player's movement can be interrupted by a
	// seat: the swim, ladder and noclip paths all drive the capsule themselves.
	if (m_isDead || m_noclip || m_isSwimming || m_isOnLadder)
		return false;

	m_climber.letGo();   // the seat keeps the weapon away from here on
	m_mantle.cancel();

	const bool fresh = (m_mountOwner == nullptr);

	m_mount      = m;
	m_mountOwner = owner;

	if (fresh)
	{
		m_mountSettleUntil = static_cast<int>(Engine::Get()->getCurrentTime()) + 400;

		// Momentum would carry the capsule past the stand position.
		m_playerVelocity.X = 0.0f;
		m_playerVelocity.Z = 0.0f;
		m_isDodging = false;

		m_weaponController.setHolstered(true);
	}

	return true;
}

void PlayerController::grabRope(unsigned rope, const vector3df& grip)
{
	cancelGrenadeThrow();                    // before the holster: it draws the weapon again
	m_weaponController.setHolstered(true);   // both hands

	m_climber.grab(rope, grip);
	m_ropeJustLeft    = 0;
	m_ropeCrouchReady = false;

	const float yaw = deg2rad(m_cameraYaw);
	m_ropeSide.set(sinf(yaw), 0.0f, cosf(yaw));

	// Most of a running jump goes into the grab; the rest starts the rope swaying.
	m_playerVelocity  *= 0.35f;
	m_playerVelocity.Y = 0.0f;
	m_lastAirVelocityY = 0.0f;
	m_isJumping        = false;   // or releasing jump would cut the speed again
	m_isDodging        = false;
	m_jumpConsumed     = true;    // a held jump key must not hop straight off

	SoundManager::Get()->sound()->playRandomized2D(
		"content/sound/weapon/crossbow_stretch", 0.08f, 1, 0.4f, "rope_grab");
}

void PlayerController::letGoOfRope()
{
	if (!m_climber.holding())
		return;

	m_ropeJustLeft = m_climber.rope();
	m_climber.letGo();
	m_weaponController.setHolstered(false);
}

void PlayerController::hopOffRope(physx::PxController& controller)
{
	const physx::PxExtendedVec3 foot = controller.getFootPosition();
	const vector3df feet(static_cast<float>(foot.x), static_cast<float>(foot.y), static_cast<float>(foot.z));
	const float     yaw = deg2rad(m_cameraYaw);
	const vector3df forward(sinf(yaw), 0.0f, cosf(yaw));
	const vector3df up(0.0f, 1.0f, 0.0f);

	const float kHighest  = 3.4f;    // above the feet: about as far as the arms could pull
	const float kStanding = 2.2f;    // clear height needed on top

	m_playerVelocity.set(0.0f, 5.5f, 5.0f);   // view space: +Z is forward

	for (float reach : { 0.6f, 1.0f })
	{
		// Down onto whatever is in front.
		const vector3df from = feet + forward * reach + up * (kHighest + 0.2f);
		const auto top = PhysicsManager::Get()->raycast(from, -up, kHighest, RHG_ANY_HIT, RHG_CHARACTER);
		if (!top.hit || !top.data.hasBlock || top.data.block.normal.y < 0.7f)
			continue;

		const float     height = top.data.block.position.y - feet.Y;
		const vector3df ledge(from.X, top.data.block.position.y + 0.1f, from.Z);

		// Room to stand there, and nothing overhead on the way up.
		if (height < 0.4f
			|| PhysicsManager::Get()->raycast(ledge, up, kStanding, RHG_ANY_HIT, RHG_CHARACTER).hit
			|| PhysicsManager::Get()->raycast(feet + up * 1.2f, up, height + 1.3f, RHG_ANY_HIT, RHG_CHARACTER).hit)
			continue;

		m_playerVelocity.Y = sqrtf(2.0f * g_gravity * (height + 0.35f));
		m_playerVelocity.Z = 3.5f;
		return;
	}
}

void PlayerController::dismount(const void* owner)
{
	if (!m_mountOwner || owner != m_mountOwner)
		return;

	m_mountOwner = nullptr;
	m_weaponController.setHolstered(false);
}

void PlayerController::clampViewToMount(float dt, int currentTime)
{
	// Yaw relative to the rest facing, wrapped into [-180, 180). m_cameraYaw is
	// an unbounded accumulator, so it is never compared raw.
	float rel = m_cameraYaw - m_mount.yawCenter;
	rel -= 360.0f * floorf((rel + 180.0f) / 360.0f);

	float relClamped = rel;
	if (m_mount.yawRange < 180.0f)
		relClamped = irr::core::clamp(rel, -m_mount.yawRange, m_mount.yawRange);

	const float pitchMin = std::max(g_topAngle,    m_mount.pitchCenter - m_mount.pitchUp);
	const float pitchMax = std::min(g_bottomAngle, m_mount.pitchCenter + m_mount.pitchDown);
	const float pitchClamped = irr::core::clamp(m_cameraPitch, pitchMin, pitchMax);

	// Past the limit: hard stop, except just after mounting, when the excess
	// decays instead so the head turns into the arc rather than snapping to it.
	float yawExcess   = rel - relClamped;
	float pitchExcess = m_cameraPitch - pitchClamped;

	if (currentTime < m_mountSettleUntil)
	{
		const float keep = expf(-12.0f * (dt / 1000.0f));
		yawExcess   *= keep;
		pitchExcess *= keep;
	}
	else
	{
		yawExcess   = 0.0f;
		pitchExcess = 0.0f;
	}

	// By the DIFFERENCE, never by rewriting the accumulator to a wrapped value:
	// anything reading the yaw frame-to-frame would see a 360-degree jump.
	m_cameraYaw  += (relClamped + yawExcess) - rel;
	m_cameraPitch = pitchClamped + pitchExcess;
}
