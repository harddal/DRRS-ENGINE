#include "Editor/EditorCamera.h"

#include "Engine/Engine.h"

#include "Editor/EditorViewport.h"
#include "Editor/SpawnDragDrop.h"

EditorCamera::EditorCamera() : 
    m_offset(irr::core::vector3df(0.0f, 0.0f, 0.0f)),
    m_target(irr::core::vector3df(0.0f, 0.0f, 100.0f)),
    m_lookat(irr::core::vector3df(0.0f, 0.0f, 0.0f)),
    m_camera(nullptr), m_targetNode(nullptr) {}

void EditorCamera::init()
{
    m_camera = RenderManager::Get()->sceneManager()->addCameraSceneNode();
    RenderManager::Get()->sceneManager()->setActiveCamera(m_camera);

    m_camera->setNearValue(0.01f);
    m_camera->setFarValue(1000.0f);

    m_camera->setPosition(irr::core::vector3df(0.0f, 0.0f, 0.0f));
    m_camera->setRotation(irr::core::vector3df(0.0f, 0.0f, 0.0f));

    m_targetNode = RenderManager::Get()->sceneManager()->addEmptySceneNode();
    m_targetNode->setPosition(m_target);
    m_targetNode->setParent(m_camera);

    m_camera->setPosition(
        irr::core::vector3df(0.0f, 0.0f, 0.0f) + m_offset);
    m_camera->setRotation(irr::core::vector3df(0.0f, 0.0f, 0.0f));
}

namespace
{
	// Centre of the viewport panel in DESKTOP pixels.
	//
	// With multi-viewport enabled ImGui coordinates ARE desktop coordinates, so the
	// pane origin needs no conversion — and that is already the space InputManager
	// warps in (SetCursorPos). This used to derive a client->desktop offset from the
	// cursor and add it; doing so now would double-count the window origin, and since
	// this value is also the warp target the cursor would walk further off-screen
	// every frame of a look drag.
	irr::core::vector2df viewportCenterDesktop()
	{
		const auto& pane = EditorViewport::frozen();

		const auto center = irr::core::vector2df(
			pane.pos.x + pane.size.x * 0.5f,
			pane.pos.y + pane.size.y * 0.5f);

		// Round to a whole desktop pixel. setMousePosition() ultimately hands this to
		// SetCursorPos, which only accepts integers — leaving it fractional meant the
		// per-frame delta below (warpTarget - actual cursor pos) never reached zero: the
		// panel rect is static across a drag, so the same fractional remainder got
		// truncated away and re-appeared identically every frame, applying as a constant
		// one-directional rotation each tick instead of settling once the mouse stops.
		return irr::core::vector2df(
			static_cast<float>(irr::core::round32(center.X)),
			static_cast<float>(irr::core::round32(center.Y)));
	}
}

void EditorCamera::update()
{
    const float
        pi = 3.141592741f,
        pi_180 = 0.017453293f,
        sensitivity = 0.25f,
        maxXAngle = 82.0f,
        minXAngle = -82.0f,
        strafeOffset = 1.570796370f;

	float moveSpeed = 0.15f;

    auto cameraRotation = m_camera->getRotation();

	static bool center = false, right_mouse_release = false;
	static auto old_cursor_pos = irr::core::vector2df(0.0f, 0.0f);

	// A look drag may only BEGIN over the viewport panel, but once begun it runs until
	// the button is released. The warp below deliberately parks the cursor at the panel
	// centre every frame, so testing "is the cursor over the panel" mid-drag would be
	// unreliable — and the cursor is hidden anyway.
	bool lookHeld = InputManager::Get()->isMouseButtonPressed(1, true);
	if (lookHeld && !center && !EditorViewport::acceptsSceneInput())
		lookHeld = false;

    if (lookHeld)
    {
		// ImGui's Win32 backend re-applies the OS cursor from GetMouseCursor() every
		// frame — which is what gives dock splitters their resize cursors — so hiding
		// via Irrlicht alone is not enough to keep it hidden during a look drag.
		ImGui::SetMouseCursor(ImGuiMouseCursor_None);

    	if (!center)
    	{
			center = true;

			RenderManager::Get()->device()->getCursorControl()->setVisible(false);

			old_cursor_pos = InputManager::Get()->getMousePosition();

			InputManager::Get()->setMousePosition(viewportCenterDesktop());
    	}
		else
		{
			// Raw (WM_INPUT) motion, with the cursor pinned to the viewport centre for
			// the duration of the drag rather than the window centre — once the
			// viewport is a docked panel the window centre is usually outside it.
			//
			// This replaces a per-frame warp-and-measure, which was correct for a local
			// mouse but broke under any input source that asserts an absolute cursor
			// position (a Sunshine/Moonlight stream in remote-desktop mouse mode, RDP,
			// a tablet): those re-place the cursor faster than we could re-centre it,
			// leaving a constant bias that spun the camera. See InputManager.cpp.
			//
			// ignore_process_flag: the editor camera must keep turning even while an
			// ImGui text field holds focus and general input processing is off.
			InputManager::Get()->setMouseLookAnchor(viewportCenterDesktop());
			const auto mouseDelta = InputManager::Get()->getMouseDelta(true);

			cameraRotation.Y -= mouseDelta.X * sensitivity;
			cameraRotation.X -= mouseDelta.Y * sensitivity;

			if (cameraRotation.X > maxXAngle)
				cameraRotation.X = maxXAngle;
			else
				if (cameraRotation.X < minXAngle)
					cameraRotation.X = minXAngle;

			m_camera->setRotation(cameraRotation);
		}
    }
	else
	{
		center = false;
	}
	if (InputManager::Get()->getMouseRelease(1, &right_mouse_release, true))
	{
		// Unpin before restoring: the look is still engaged for one more step (it is
		// only torn down when the next update() sees no delta request), and while the
		// pin is up SetCursorPos is clamped into it, which would drop the restore.
		InputManager::Get()->releaseMouseLook();
		InputManager::Get()->setMousePosition(old_cursor_pos);
		RenderManager::Get()->device()->getCursorControl()->setVisible(true);
	}

	// Movement follows the same rule as look: allowed while the cursor is over the 3D
	// view, or unconditionally once a look drag has the mouse captured. Without this,
	// WASD would keep flying the camera while the user works in a docked panel.
	//
	// The spawn drag is the one case acceptsSceneInput() gets wrong for movement. It
	// is false for the whole press because ImGui pins ActiveId to the spawn-menu
	// widget being dragged (that is what keeps the brush tools and painters out of
	// the way, and is correct for them), but a drag is exactly when you want to fly
	// to the far side of the room still holding the asset. Scoped to the cursor
	// actually being over the pane, so a drag that wanders over a docked panel
	// stops the camera like any other hover does.
	const bool acceptMovement = lookHeld || EditorViewport::acceptsSceneInput()
	                            || SpawnDragDrop::draggingOverViewport();

	// Ctrl is the editor's shortcut modifier (CTRL+S save, CTRL+Z undo, CTRL+T
	// texture browser, ...). EditorInterface::detectKeyShortcuts() reads the letter
	// but never consumes it, and the movement bindings are plain letters -- so
	// CTRL+S used to save the map AND fly the camera backwards as if S were alone.
	//
	// Each movement key is latched off for as long as it stays physically down after
	// being seen with Ctrl, not merely while Ctrl itself is held: combos are usually
	// released modifier-first, and a bare "while Ctrl is down" gate would still kick
	// the camera for the tail of every one of them. ignore_process_flag, because the
	// modifier has to be seen even while an ImGui field holds keyboard focus.
	const bool ctrlHeld =
		InputManager::Get()->isKeyPressed(KEYBOARD_KEY::KEY_LCONTROL, true) ||
		InputManager::Get()->isKeyPressed(KEYBOARD_KEY::KEY_RCONTROL, true);

	enum MoveAction
	{
		MA_SPRINT, MA_FORWARD, MA_BACKWARD, MA_STRAFEL, MA_STRAFER, MA_JUMP, MA_CROUCH,
		MA_COUNT
	};
	static const char* const moveActionName[MA_COUNT] =
		{ "sprint", "forward", "backward", "strafel", "strafer", "jump", "crouch" };
	static bool moveLatchedOff[MA_COUNT] = { false };

	bool moveDown[MA_COUNT];
	for (int i = 0; i < MA_COUNT; ++i)
	{
		const bool down = InputManager::Get()->isActionPressed(moveActionName[i]);

		if (!down)
			moveLatchedOff[i] = false;
		else if (ctrlHeld)
			moveLatchedOff[i] = true;

		moveDown[i] = down && !moveLatchedOff[i];
	}

    float
        move = 0.0f,
        strafe = 0.0f;

	if (acceptMovement)
	{
		if (moveDown[MA_SPRINT])
			moveSpeed *= 2;

		if (moveDown[MA_FORWARD])
			move += moveSpeed;
		if (moveDown[MA_BACKWARD])
			move -= moveSpeed;
		if (moveDown[MA_STRAFEL])
			strafe -= moveSpeed;
		if (moveDown[MA_STRAFER])
			strafe += moveSpeed;

		if (moveDown[MA_JUMP])
			m_camera->setPosition(m_camera->getAbsolutePosition() + irr::core::vector3df(0.0f, 0.35f, 0.0f));

		if (moveDown[MA_CROUCH])
			m_camera->setPosition(m_camera->getAbsolutePosition() + irr::core::vector3df(0.0f, -0.35f, 0.0f));
	}

    auto moveDirection = cameraRotation.Y * pi_180;

    m_camera->setPosition(m_camera->getAbsolutePosition() + irr::core::vector3df(
        move * sin(moveDirection) + strafe * sin(moveDirection + strafeOffset),
        move * -sin(cameraRotation.X * pi_180),
        move * cos(moveDirection) + strafe * cos(moveDirection + strafeOffset)));

    m_camera->updateAbsolutePosition();
    m_targetNode->updateAbsolutePosition();

    m_camera->setTarget(m_targetNode->getAbsolutePosition());

    m_lookat = irr::core::vector3df(
        sin(deg2rad(cameraRotation.Y)) * cos(deg2rad(cameraRotation.X)),
        -sin(deg2rad(cameraRotation.X)),
        cos(deg2rad(cameraRotation.Y)) * cos(deg2rad(cameraRotation.X)));
}

void EditorCamera::destroy()
{
    RenderManager::Get()->sceneManager()->addToDeletionQueue(m_camera);
    RenderManager::Get()->sceneManager()->addToDeletionQueue(m_targetNode);
}

void EditorCamera::reset()
{
    RenderManager::Get()->sceneManager()->setActiveCamera(m_camera);
}

irr::core::vector3df EditorCamera::getLookAt() const
{
    return m_lookat;
}
irr::core::vector3df EditorCamera::getLookAtNormalized() const
{
    auto lan = m_lookat;
    return lan.normalize();
}