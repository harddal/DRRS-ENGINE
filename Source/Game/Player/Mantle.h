#pragma once

#include <irrlicht.h>
#include <PxPhysicsAPI.h>

// Pulling up onto a ledge: hold jump and forward in the air with a ledge in reach.
//
// Finds the ledge and says where the feet should be each frame; PlayerController
// owns the capsule, moves it with a normal collided move() and drops everything
// else that would drive it (gravity, input, ropes) while active() is true.
class Mantle
{
public:
	enum Result
	{
		MR_CLIMBING,
		MR_DONE,      // feet on the ledge
		MR_BLOCKED    // something was in the way, or the ledge went; the player falls
	};

	// 'forward' is the level look direction, unit length. 'velocityY' and
	// 'gravity' tell a ledge the jump clears by itself, which is left to the jump.
	bool tryStart(physx::PxController& controller, const irr::core::vector3df& forward,
	              float velocityY, float gravity, int currentTime);

	bool active() const { return m_active; }
	void cancel()       { m_active = false; }

	// Only a crouched player fits up there. Set by tryStart().
	bool needsCrouch() const { return m_needsCrouch; }

	// The displacement to move the capsule by this frame.
	physx::PxVec3 step(physx::PxController& controller, float seconds);

	// After that move: did the capsule get there?
	Result settle(physx::PxController& controller, int currentTime);

	// Would a capsule this tall (between the hemisphere centres) fit where the
	// controller's feet are now?
	static bool hasRoom(physx::PxController& controller, float height);

	static bool  g_enabled;
	static float g_reach;     // highest ledge that can be grabbed, above the FEET

	// "mantle test" console command: hold jump and forward for this long, ms.
	// Counted down by PlayerController, which logs how it ended.
	static float g_testMs;
	static bool  g_testJump;  // the jump of that test is still to come

private:
	struct Ledge
	{
		irr::core::vector3df  stand;             // feet, on top
		float                 height = 0.0f;     // above the feet now
		bool                  crouch = false;
		physx::PxRigidActor*  mover  = nullptr;  // kinematic it belongs to, if any
	};
	bool findLedge(physx::PxController& controller, const irr::core::vector3df& forward,
	               float jumpRise, Ledge& out) const;

	// Carries the path along with a moving ledge. False when the ledge is gone.
	bool followMover();

	bool  m_active      = false;
	bool  m_needsCrouch = false;
	int   m_retryAt     = 0;      // after a blocked climb, so it does not stick to the wall

	float m_time        = 0.0f;   // seconds into the climb
	float m_upTime      = 0.0f;
	irr::core::vector3df m_start, m_end, m_target;

	// COMPARED ONLY, never dereferenced: it can be released mid-climb. The pose
	// comes from a fresh raycast that has to hit this same actor.
	const physx::PxRigidActor* m_mover = nullptr;
	physx::PxVec3              m_moverLocal = physx::PxVec3(0.0f);  // m_end in its space
};
