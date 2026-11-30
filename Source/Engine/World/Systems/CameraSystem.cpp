#include "CameraSystem.h"

#include "Engine/Engine.h"
#include "Utility/Utility.h"


using namespace anax;
using namespace irr;
using namespace core;

void CameraSystem::onEntityAdded(Entity& entity)
{
    auto& cameraComponent = entity.getComponent<CameraComponent>();
    auto& transformComponent = entity.getComponent<TransformComponent>();

	// Pass makeActive=false so Irrlicht does not auto-switch the active camera.
	// onEntityAdded fires after cereal writes all component values (entity.activate()
	// is called post-archive), so isWorldCamera is reliable here.
    cameraComponent.camera = RenderManager::Get()->sceneManager()->addCameraSceneNode(
        nullptr, vector3df(0, 0, 0), vector3df(0, 0, 100), -1, false);
	cameraComponent.camera->setID(entity.getComponent<DescriptorComponent>().id);

    cameraComponent.camera->setAspectRatio(static_cast<float>(RenderManager::Get()->getConfiguration().width) / static_cast<float>(RenderManager::Get()->getConfiguration().height));

    cameraComponent.camera->setNearValue(CAMERA_NEAR);
    cameraComponent.camera->setFarValue(CAMERA_FAR);

    cameraComponent.camera->setPosition(vector3df(0, 0, 0));
    cameraComponent.camera->setRotation(vector3df(0, 0, 0));

    cameraComponent.targetNode = RenderManager::Get()->sceneManager()->addEmptySceneNode();
    cameraComponent.targetNode->setPosition(cameraComponent.target);
    cameraComponent.targetNode->setParent(cameraComponent.camera);

    cameraComponent.nearTargetNode = RenderManager::Get()->sceneManager()->addEmptySceneNode();
    cameraComponent.nearTargetNode->setPosition(cameraComponent.neartarget);
    cameraComponent.nearTargetNode->setParent(cameraComponent.camera);

    cameraComponent.camera->setPosition(transformComponent.position);
    cameraComponent.camera->setRotation(transformComponent.rotation);

	// Activate only the player camera in game mode; world cameras are activated
	// explicitly via switchToCamera(). Editor mode never touches the active camera.
	if (!Engine::Get()->isEditorMode() && !cameraComponent.isWorldCamera)
		RenderManager::Get()->sceneManager()->setActiveCamera(cameraComponent.camera);

	cameraComponent.camera->updateAbsolutePosition();
}

void CameraSystem::onEntityRemoved(Entity& entity)
{
    auto& cameraComponent = entity.getComponent<CameraComponent>();

    RenderManager::Get()->sceneManager()->addToDeletionQueue(cameraComponent.camera);
    RenderManager::Get()->sceneManager()->addToDeletionQueue(cameraComponent.targetNode);
    RenderManager::Get()->sceneManager()->addToDeletionQueue(cameraComponent.nearTargetNode);
}

void CameraSystem::update()
{
    auto& entities = getEntities();

    for (auto& entity : entities) {
        auto& cameraComponent = entity.getComponent<CameraComponent>();
        auto& transformComponent = entity.getComponent<TransformComponent>();

        auto& camera = cameraComponent.camera;
        auto& target = cameraComponent.targetNode;
        auto& nearTarget = cameraComponent.nearTargetNode;

        // The rigid first-person mount. A controllerDriven camera has already
        // been posed by its controller, so writing the body transform over it
        // would undo that every frame — but only THESE TWO LINES are skipped:
        // the target/lookat resolution below still runs, off whatever pose the
        // controller left behind.
        if (!cameraComponent.controllerDriven)
        {
            camera->setPosition(
                transformComponent.position + cameraComponent.offset);
            camera->setRotation(transformComponent.rotation);
        }

        camera->updateAbsolutePosition();
        target->updateAbsolutePosition();
        nearTarget->updateAbsolutePosition();

        // Rotation Z means ROLL ABOUT THE VIEW AXIS (death tilt, shake, swim
        // sway), but Irrlicht's Euler matrix applies Z last, as a turn about the
        // WORLD Z axis. Resolved through the target node, that swings the look
        // direction instead of rolling the screen, and near straight up/down it
        // drags the look vector across the pole, so the fixed world-up lookAt
        // spins the view back and forth. With roll, aim off pitch/yaw alone and
        // apply the roll as the up vector.
        const vector3df rot = camera->getRotation();

        if (fabsf(rot.Z) < 0.0001f)
        {
            camera->setTarget(target->getAbsolutePosition());
            camera->setUpVector(vector3df(0.0f, 1.0f, 0.0f));
        }
        else
        {
            matrix4 aim;
            aim.setRotationDegrees(vector3df(rot.X, rot.Y, 0.0f));

            vector3df toTarget = cameraComponent.target;
            aim.rotateVect(toTarget);
            camera->setTarget(camera->getAbsolutePosition() + toTarget);

            // Roll in camera-local space first, then pitch/yaw: same sign as
            // Irrlicht's Z when looking down +Z, but about the view axis.
            matrix4 roll;
            roll.setRotationDegrees(vector3df(0.0f, 0.0f, rot.Z));
            vector3df up(0.0f, 1.0f, 0.0f);
            roll.rotateVect(up);
            aim.rotateVect(up);
            camera->setUpVector(up);
        }

        cameraComponent.lookat = Math::GetDirectionVector(camera->getRotation());
    }

	// If a world camera override is active, re-assert it each frame to prevent
	// other code from inadvertently changing the active camera.
	// Skip in editor mode so the editor freecam is not displaced when returning from game mode.
	if (!Engine::Get()->isEditorMode() && m_overrideCameraID != _entity_null_value)
	{
		auto& overrideEntity = WorldManager::Get()->managerSystem()->getEntityByID(m_overrideCameraID);
		if (overrideEntity.isValid() && overrideEntity.hasComponent<CameraComponent>())
			RenderManager::Get()->sceneManager()->setActiveCamera(
				overrideEntity.getComponent<CameraComponent>().camera);
		else
			m_overrideCameraID = _entity_null_value; // Entity was removed; clear the override
	}
}

void CameraSystem::switchToCamera(entityid id)
{
	auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(id);
	if (!entity.isValid() || !entity.hasComponent<CameraComponent>())
		return;

	m_overrideCameraID = id;
	RenderManager::Get()->sceneManager()->setActiveCamera(
		entity.getComponent<CameraComponent>().camera);
}

void CameraSystem::switchToPlayerCamera()
{
	m_overrideCameraID = _entity_null_value;

	// Restore player camera; fall back to freecamera if no player is present
	auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
	anax::Entity* camEntity = player.isValid() ? &player : nullptr;

	if (!camEntity)
	{
		auto& fc = WorldManager::Get()->managerSystem()->getEntityByName("freecamera");
		if (fc.isValid()) camEntity = &fc;
	}

	if (camEntity && camEntity->hasComponent<CameraComponent>())
		RenderManager::Get()->sceneManager()->setActiveCamera(
			camEntity->getComponent<CameraComponent>().camera);
}
