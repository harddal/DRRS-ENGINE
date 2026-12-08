#pragma once

#include <anax/anax.hpp>
#include <irrlicht.h>

#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Engine/World/Components/ParticleComponent.h"

// Drives every entity with a ParticleComponent. Spawning is NOT done in
// onEntityAdded: update() runs a reconcile pass each frame that compares what
// the component wants with what ParticleManager actually holds, and fixes the
// difference -- spawn, respawn after the path/mode changed, re-fire a repeating
// one-shot, heal a handle killed by ParticleManager::clear(), follow the
// transform (position AND rotation), and push the per-entity scale.
class ParticleSystem : public anax::System<anax::Requires<
    DescriptorComponent,
    TransformComponent,
    ParticleComponent>>
{
public:
    void onEntityAdded(anax::Entity& entity) override;
    void onEntityRemoved(anax::Entity& entity) override;

    // dt in ms. 'gameMode' = the game is running; otherwise this is the
    // editor preview, which plays the AUTHORED state (startActive) and stops
    // everything when editor preview is off.
    void update(irr::f32 dt, bool gameMode);

    // ---- Signals / script control (game mode) --------------------------------
    // Apply the entity's onSignal behaviour (Toggle / Fire / Start / Stop).
    static void onLogicSignal(anax::Entity& entity);
    static void setActive(anax::Entity& entity, bool active);
    // Activate and restart the effect from the beginning on the next update.
    static void fire(anax::Entity& entity);

    // Editor preview switch. A plain static rather than a cvar: cvars are
    // cleared on scene changes. Mirrored from EditorConfiguration and the
    // `fx_editor_preview` console command.
    static void setEditorPreview(bool enabled) { s_editorPreview = enabled; }
    static bool editorPreview()                { return s_editorPreview; }

    // The ParticleManager cache key an entity's effect is precached under:
    // effectName if set, otherwise the normalised effectPath (NOT the basename,
    // so a/fire.psys and b/fire.psys do not collide).
    static std::string effectKey(const ParticleComponent& pc);

private:
    static void stopInstance(ParticleComponent& pc, bool graceful);

    static bool s_editorPreview;
};
