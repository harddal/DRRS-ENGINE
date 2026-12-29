#include "GameplaySystem.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>

#include <spdlog/spdlog.h>

#include "Engine/Engine.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Resource/MaterialBuilder.h"
#include "Engine/World/WorldManager.h"
#include "Engine/Brush/BrushGeometry.h"
#include "Engine/Brush/BrushManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/DecalManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Game/Components.h"
#include "Editor/EditorState.h"
#include "Editor/SceneInteractionManager.h"
#include "Game/EntityRefs.h"
#include "Game/LogicLinks.h"
// PlayerController.h is no longer needed for the spawn: the profile table
// resolves the controller class, and PLAYER_HEIGHT moved onto it.
#include "Game/PlayerProfile.h"
#include "Game/IPlayerController.h"
#include "Game/Player/HUDController.h"   // hudController()->hide()
#include "Game/Player/PlayerBreath.h"    // breath()->setInAirlessVolume()
#include "Game/Player/WeaponController.h" // weaponController()->blockHit()

#include "Utility/Utility.h"

#include "Game/Item/ItemDatabase.h"
#include "Game/Gore/GoreManager.h"
#include "Game/Gore/FractureManager.h"
#include "Game/Physics/ImpactDamage.h"
#include "Game/Physics/ImpactScript.h"
#include "Game/Physics/ImpactSounds.h"
#include "Game/Physics/PhysicsSurfaces.h"
#include "Game/Components/RagdollHitFromDamage.h"
#include "Game/Player/Weapon/WaterBallistics.h"
#include "Engine/Sound/ReverbPresets.h"
#include "Engine/Sound/SoundManager.h"
#include "Engine/Sound/GeigerEffect.h"
#include "Engine/Script/Bindings.h"

#include "DialogManager.h"

namespace
{
	// --- Non-flesh impact FX -------------------------------------------------
	// A hit that neither bleeds (GoreManager) nor shatters the prop
	// (FractureManager) still needs to read on screen. One row per IMPACT_SURFACE
	// value; FLESH and NONE are handled before the table is ever indexed.
	//
	// STUB: only spark.psys and bullet_hole.png exist today, so every row points
	// at them. Swap the names here once dedicated wood/stone/glass/dirt effects
	// are authored — nothing else changes.
	struct SurfaceImpactFx
	{
		const char* particle;   // ParticleManager effect key, precached in init()
		const char* decal;      // decal texture, nullptr to skip
		float       decalSize;
	};

	const SurfaceImpactFx k_surfaceImpactFx[IMPACT_SURFACE_COUNT] = {
		/* IMPACT_AUTO  */ { "spark", "content/texture/fx/bullet_hole.png", 0.18f },
		/* IMPACT_FLESH */ { nullptr, nullptr,                              0.0f  },
		/* IMPACT_WOOD  */ { "spark", "content/texture/fx/bullet_hole.png", 0.20f },
		/* IMPACT_METAL */ { "spark", "content/texture/fx/bullet_hole.png", 0.16f },
		/* IMPACT_STONE */ { "spark", "content/texture/fx/bullet_hole.png", 0.22f },
		/* IMPACT_GLASS */ { "spark", "content/texture/fx/bullet_hole.png", 0.18f },
		/* IMPACT_DIRT  */ { "spark", "content/texture/fx/bullet_hole.png", 0.24f },
		/* IMPACT_NONE  */ { nullptr, nullptr,                              0.0f  },
	};

	// Map the texture-name classifier's output onto an impact surface.
	IMPACT_SURFACE impactSurfaceFromManaged(E_MANAGED_MATERIAL m)
	{
		switch (m)
		{
		case MAT_WOOD:                return IMPACT_WOOD;
		case MAT_METAL:               return IMPACT_METAL;
		case MAT_STONE:               return IMPACT_STONE;
		case MAT_GLASS:               return IMPACT_GLASS;
		case MAT_EARTH:
		case MAT_GRAVEL:
		case MAT_CARPET:
		case MAT_WATER:               return IMPACT_DIRT;
		case MAT_INVALID:
		default:                      return IMPACT_AUTO;   // generic debris row
		}
	}

	// Resolve the effective surface for an entity. 'stored' is the component's
	// serialized override (IMPACT_SURFACE as int).
	// Whether a gib-sized hit should break this body into its own mesh pieces
	// (GoreManager::shatter) -- the behaviour decides, like bloodType().
	bool shattersIntoParts(const anax::Entity& entity)
	{
		if (!entity.hasComponent<BehaviorComponent>())
			return false;
		const auto& bc = entity.getComponent<BehaviorComponent>();
		return bc.behavior && bc.behavior->shattersIntoParts();
	}

	IMPACT_SURFACE resolveImpactSurface(const anax::Entity& entity, int stored)
	{
		if (stored > IMPACT_AUTO && stored < IMPACT_SURFACE_COUNT)
			return static_cast<IMPACT_SURFACE>(stored);

		// AUTO: the entity's behaviour gets first say. NPCComponent is now an
		// identity/faction tag and says nothing about what a creature is made
		// of — CharacterBehavior::bloodType() and its overrides do. A behaviour
		// returning IMPACT_AUTO has no opinion.
		if (entity.hasComponent<BehaviorComponent>())
		{
			const auto& bc = entity.getComponent<BehaviorComponent>();
			if (bc.behavior)
			{
				const IMPACT_SURFACE bt = bc.behavior->bloodType();
				if (bt > IMPACT_AUTO && bt < IMPACT_SURFACE_COUNT)
					return bt;
			}
		}

		// Otherwise classify the first diffuse texture through MaterialBuilder,
		// the same path Weapon_Crossbow uses to decide stick-vs-shatter.
		if (entity.hasComponent<MeshComponent>())
		{
			const auto& mc = entity.getComponent<MeshComponent>();
			if (!mc.textures.empty() && !mc.textures[0].empty())
			{
				const E_MANAGED_MATERIAL m = Engine::Get()->getMaterialBuilder()
					.getMaterialFromTexture(Utility::FilenameFromPath(mc.textures[0]));

				return impactSurfaceFromManaged(m);
			}
		}

		return IMPACT_AUTO; // generic debris
	}

	// Spawn the particle + decal for a resolved non-flesh surface. 'lethal'
	// bumps the scale so a killing blow reads heavier than a graze.
	void playSurfaceImpact(IMPACT_SURFACE surf, const DamageContext& ctx, bool lethal)
	{
		if (surf == IMPACT_FLESH || surf == IMPACT_NONE || !ctx.valid)
			return;

		const SurfaceImpactFx& fx = k_surfaceImpactFx[surf];

		irr::core::vector3df n = ctx.normal;
		if (n.getLengthSQ() < 0.0001f)
			n.set(0.0f, 1.0f, 0.0f);
		n.normalize();

		const float scale = lethal ? 1.6f : 1.0f;

		if (fx.particle)
		{
			if (auto* pm = ParticleManager::Get())
			{
				const uint32_t handle = pm->spawn(
					fx.particle, SPK::Vector3D(ctx.point.X, ctx.point.Y, ctx.point.Z));

				if (handle)
				{
					pm->setEmitterDirection(handle, n);
					if (scale != 1.0f)
						pm->setScale(handle, scale);
				}
			}
		}

		if (fx.decal)
		{
			if (auto* rm = RenderManager::Get())
				if (rm->decals())
					rm->decals()->spawn(ctx.point, n, fx.decalSize * scale, fx.decal);
		}
	}
} // namespace

void GameplaySystem::onEntityAdded(anax::Entity& entity)
{
	if (entity.hasComponent<AutoKillComponent>()) 
	{
		entity.getComponent<AutoKillComponent>().spawn_encoded = Engine::Get()->getCurrentTime();
	}

}

void GameplaySystem::onEntityRemoved(anax::Entity& entity)
{
    
}

void GameplaySystem::init()
{
	GoreManager::create();
	GoreManager::Get()->precache();

	FractureManager::create();

	// Physics impacts: surface table + sound sets (content/physics/surfaces.xml,
	// content/sound/physics/), the entity surface resolver, and the sound
	// listener. load() is re-runnable (phys_surfaces_reload); init() subscribes once.
	PhysicsSurfaces::load();
	ImpactSounds::init();   // sounds + hard-impact particles
	ImpactDamage::init();   // CRUSH damage (phase 3)
	ImpactScript::init();   // onImpact(int) script hook

	// Particle effects are NOT registered here -- ParticleManager does not exist
	// yet at this point (see ensureEffects). update() drives that instead.
	ensureEffects();
}

void GameplaySystem::ensureEffects()
{
	if (m_effectsUnavailable)
		return;

	auto* pm = ParticleManager::Get();
	if (!pm)
		return;

	bool ok = true;

	// Non-flesh impact FX (crates, barrels, props). STUB: all surfaces reuse the
	// weapon spark effect until dedicated debris effects are authored.
	if (!pm->precache("spark", _asset_psys("spark")))
	{
		spdlog::warn("GameplaySystem: spark.psys failed to load; prop impacts lose their sparks");
		ok = false;
	}

	// Bullets breaking a water surface. Registered here rather than per weapon
	// because every hitscan weapon can produce one and none of them owns it.
	if (!pm->precache("water_splash", _asset_psys("water_splash")))
	{
		spdlog::warn("GameplaySystem: water_splash.psys failed to load; shots into water will not splash");
		ok = false;
	}

	// A PhysX body (crate, barrel) falling into water -- Buoyancy reports the
	// entry and PhysicsSystem spawns it. Small bodies reuse water_splash.
	if (!pm->precache("water_splash_body", _asset_psys("water_splash_body")))
	{
		spdlog::warn("GameplaySystem: water_splash_body.psys failed to load; props falling into water will not splash");
		ok = false;
	}

	// The bubble trail a shot leaves underwater. Same ownership as the splash;
	// WaterBallistics keeps one persistent instance of it and re-spawns that
	// after every clear().
	if (!pm->precache("water_bubbles", _asset_psys("water_bubbles")))
	{
		spdlog::warn("GameplaySystem: water_bubbles.psys failed to load; shots underwater leave no trail");
		ok = false;
	}

	// Any blast inside a water volume -- Explosion::blast() picks it over
	// "explosion" and hands it to WaterBallistics to keep under the surface.
	if (!pm->precache("explosion_underwater", _asset_psys("explosion_underwater")))
	{
		spdlog::warn("GameplaySystem: explosion_underwater.psys failed to load; underwater blasts show no burst");
		ok = false;
	}

	m_effectsUnavailable = !ok;
}

// What everything that does not call logic::send() sends.
static LogicSignal plainSignal(entityid source)
{
    LogicSignal signal;
    if (source < _entity_null_value)
        signal.sender = static_cast<int>(source);
    return signal;
}

static void traceSignal(const LogicSignal& signal, const anax::Entity& to, const char* what)
{
    if (!LogicSignals::trace())
        return;

    std::string from = "nobody";
    if (signal.sender >= 0)
    {
        from = std::to_string(signal.sender);
        for (auto& entity : WorldManager::Get()->managerSystem()->getEntities())
            if (entity.isValid() && entity.getComponent<DescriptorComponent>().id == static_cast<entityid>(signal.sender))
                from = entity.getComponent<DescriptorComponent>().name;
    }

    spdlog::info("logic: {} -> {}: '{}' {} ({})", from, to.getComponent<DescriptorComponent>().name,
                 signal.message, signal.value, what);
}

void GameplaySystem::deliverSignals(const std::vector<LogicSignal>& signals, const std::string& receivers, VisitedSet& visited)
{
    if (signals.empty()) return;

    auto* ms = WorldManager::Get()->managerSystem();
    const auto names = LogicLinks::splitNameList(receivers);
    const VisitedSet before = visited;

    for (const auto& queued : signals)
    {
        LogicSignal signal = queued;
        signal.target = -1;

        VisitedSet heard = before;

        if (queued.target >= 0)
            propagateLogicSignal(ms->getEntityByID(static_cast<entityid>(queued.target)), heard, signal);
        else
            for (auto& name : names)
                for (auto* next : ms->getEntitiesByName(name))
                    propagateLogicSignal(*next, heard, signal);

        visited.insert(heard.begin(), heard.end());
    }
}

void GameplaySystem::signalScripts(anax::Entity& entity, VisitedSet& visited, const LogicSignal& signal, bool passWithoutHook)
{
    auto& logic  = entity.getComponent<LogicComponent>();
    auto& script = entity.getComponent<ScriptComponent>();

    // Sent from this tick's update() and not delivered yet. Those are signals of
    // their own, so they are put aside while the hooks run.
    std::vector<LogicSignal> sent;
    sent.swap(logic.outbox);

    // Reset ONCE, then every script gets its say; any may set it true and
    // the last write wins (see entity.asc).
    logic.isActivated = passWithoutHook && !script.has(ScriptHook::LogicEvent);
    {
        LogicSignals::Scope scope(signal);
        ScriptManager::Get()->dispatch(script, ScriptHook::LogicEvent, entity.getComponent<DescriptorComponent>().id);
    }

    sent.swap(logic.outbox);

    const bool passOn = logic.isActivated;
    if (passOn)
        sent.insert(sent.begin(), signal);

    deliverSignals(sent, logic.receiver, visited);

    if (passOn)
        logic.isActivated = false;
}

void GameplaySystem::propagateLogicSignal(anax::Entity& entity, VisitedSet& visited, const LogicSignal& signal)
{
    if (!entity.isValid()) return;

    // A cycle (A -> B -> A) stops here instead of recursing until the stack
    // runs out.
    if (!visited.insert(entity.getComponent<DescriptorComponent>().id).second)
    {
        traceSignal(signal, entity, "not delivered: already reached by this signal");
        return;
    }

    const bool hasLogic = entity.hasComponent<LogicComponent>();

    if (hasLogic && entity.hasComponent<ScriptComponent>())
    {
        traceSignal(signal, entity, "script");
        signalScripts(entity, visited, signal, true);
        return;
    }

    traceSignal(signal, entity, "no script");
    LogicSignals::Scope scope(signal);

    // --- No script on this entity ---------------------------------------
    // Whichever component answers does its own thing below, and then the signal
    // is passed along at the bottom. A script is the ONE thing that can stop it:
    // the branch above only forwards when the LogicEvent hook leaves isActivated
    // true, which is how a gate (and_gate, counter, sound2d's g_passSignal) says
    // "swallow this one".

    // Read the list BEFORE the handler runs: a behavior's onLogicSignal is
    // virtual and may kill its own entity (a one-shot trap, a charge that blows
    // up), which would leave the component reference below dangling.
    const std::string receivers = hasLogic ? entity.getComponent<LogicComponent>().receiver
                                           : std::string();

    // Before the others, so a script on the constraint entity takes the signal
    // instead, as everywhere else. onSignal fires the constraint's OWN receiver
    // list (ConstraintComponent::receiver); that is a separate field from the
    // Logic one forwarded below, so the two only overlap if a map names the
    // same entity in both -- and then `visited` still lets it fire only once
    // per signal within each walk.
    if (entity.hasComponent<ConstraintComponent>())
    {
        WorldManager::Get()->constraintAuthoringSystem()->onSignal(entity);
    }
    else if (entity.hasComponent<BehaviorComponent>())
    {
        auto& bc = entity.getComponent<BehaviorComponent>();
        if (bc.behavior)
            bc.behavior->onLogicSignal(entity);
    }
    // Particle and light both answer, so a torch (light + fire on one entity)
    // goes out as a whole.
    else if (entity.hasComponent<ParticleComponent>() || entity.hasComponent<LightComponent>())
    {
        if (entity.hasComponent<ParticleComponent>())
            ParticleSystem::onLogicSignal(entity);

        if (entity.hasComponent<LightComponent>() && entity.hasComponent<RenderComponent>())
            entity.getComponent<RenderComponent>().isVisible =
                !entity.getComponent<RenderComponent>().isVisible;
    }

    // A Logic component without a script used to be a dead end -- the light
    // toggled, the emitter fired, and the chain stopped there. Any entity
    // carrying one now passes the signal on, so a light, a particle emitter or
    // a sound entity can sit mid-chain and not just at the end of one.
    // Empty receiver (the default in every .ent) = nothing to do.
    if (!receivers.empty())
        deliverSignals({ signal }, receivers, visited);
}

void GameplaySystem::fireReceivers(entityid source, const std::string& csv)
{
    VisitedSet visited;
    if (source < _entity_null_value)
        visited.insert(source);

    deliverSignals({ plainSignal(source) }, csv, visited);
}

void GameplaySystem::fireReceiverList(const std::string& csv)
{
    fireReceivers(_entity_null_value, csv);
}

void GameplaySystem::sendSignal(anax::Entity& target, const LogicSignal& signal)
{
    VisitedSet visited;
    if (signal.sender >= 0)
        visited.insert(static_cast<entityid>(signal.sender));

    propagateLogicSignal(target, visited, signal);
}

void GameplaySystem::flushLogicComponent(const anax::Entity& entity)
{
    auto& logic = entity.getComponent<LogicComponent>();
    const bool activated = logic.isActivated && entity.hasComponent<ScriptComponent>();

    if (!activated && logic.outbox.empty())
        return;

    const entityid    id        = entity.getComponent<DescriptorComponent>().id;
    const std::string receivers = logic.receiver;

    // Taken out first: whatever is sent while these are delivered waits for the
    // next tick, so two entities answering each other cannot spin here.
    std::vector<LogicSignal> sent;
    sent.swap(logic.outbox);

    if (activated)
    {
        fireReceivers(id, receivers);
        logic.isActivated = false;
    }

    // Each one is a signal of its own, with its own visited set.
    for (const auto& signal : sent)
    {
        VisitedSet visited{ id };
        deliverSignals({ signal }, receivers, visited);
    }
}

void GameplaySystem::updateBrushVolumes()
{
    if (!BrushManager::Get())
    {
        applyRadiationExposure(0.0f);
        return;
    }

    auto* ms = WorldManager::Get()->managerSystem();
    if (!ms->doesEntityExist("player"))
    {
        applyRadiationExposure(0.0f);
        return;
    }
    auto& player = ms->getEntityByName("player");
    if (!player.isValid() || !player.hasComponent<TransformComponent>()
        || !player.hasComponent<DescriptorComponent>())
    {
        applyRadiationExposure(0.0f);
        return;
    }

    const irr::core::vector3df p = player.getComponent<TransformComponent>().position;

    // Body test points: feet and chest.  Two points make ladder topping-out
    // smooth (you stay climbable until your feet clear the volume) and let a
    // shallow hurt volume — lava, a slime pool — catch the player by the feet.
    const irr::core::vector3df bodyFeet  = p + irr::core::vector3df(0.0f, 0.3f, 0.0f);
    const irr::core::vector3df bodyChest = p + irr::core::vector3df(0.0f, 1.3f, 0.0f);
    bool onLadder = false;

    // No-air volumes are judged at the EYE, the same rule the water test uses
    // for drowning: crouching under a gas layer should keep you breathing.
    // Falls back to the chest point if the player somehow has no camera.
    irr::core::vector3df eye = bodyChest;
    if (player.hasComponent<CameraComponent>() && player.getComponent<CameraComponent>().camera)
        eye = player.getComponent<CameraComponent>().camera->getAbsolutePosition();
    bool inNoAir = false;

    // Noclip skips the ladder grab and the hurt-volume tick (water/swim is
    // handled the same way in update()). Triggers still fire — flying through a
    // level to test its scripting is a legitimate use.
    const bool noclip = g_PlayerController && g_PlayerController->isNoclip();

    auto touchesBody = [&](const Brush& b)
    {
        return (b.bounds.isPointInside(bodyFeet)  && BrushGeometry::containsPoint(b, bodyFeet)) ||
               (b.bounds.isPointInside(bodyChest) && BrushGeometry::containsPoint(b, bodyChest));
    };

    // Damage is authored per second but dealt in whole points, so each hurt
    // brush carries its own fractional remainder across frames.  Overlapping
    // hurt volumes stack (Quake-style) rather than taking the max.
    const auto& playerDesc = player.getComponent<DescriptorComponent>();
    const float dtSeconds  = Engine::Get()->getDeltaTime() / 1000.0f;

    // Radiation zones combine by MAX, matching the script accumulators, so a
    // core zone nested in a wider low-level zone reads as the core.
    float radiation    = 0.0f;
    float radiationDps = 0.0f;

    for (auto& brush : BrushManager::Get()->getAllBrushesMutable())
    {
        if (!brush.geometryValid || brush.isMoverBrush())
            continue;

        if ((brush.contentFlags & CONTENT_LADDER) && !onLadder && !noclip)
            onLadder = touchesBody(brush);

        if ((brush.contentFlags & CONTENT_NOAIR) && !inNoAir && !noclip)
            inNoAir = brush.bounds.isPointInside(eye) && BrushGeometry::containsPoint(brush, eye);

        if ((brush.contentFlags & CONTENT_HURT) && brush.hurtDamagePerSecond > 0.0f)
        {
            if (playerDesc.isAlive && !noclip && touchesBody(brush))
            {
                brush.hurtAccum += brush.hurtDamagePerSecond * dtSeconds;
                if (brush.hurtAccum >= 1.0f)
                {
                    const unsigned int points = static_cast<unsigned int>(brush.hurtAccum);
                    brush.hurtAccum -= static_cast<float>(points);
                    damageEntity(playerDesc.id, points);
                }
            }
            else
            {
                // Drop the remainder on exit so brief re-entries can't bank
                // damage and land it all in one tick
                brush.hurtAccum = 0.0f;
            }
        }

        // Depth-ramped like radiation_source.asc's distance falloff, but
        // inward: 0 at the surface, full strength radiationFalloff deep.
        // Taken at the deeper of the two body points.
        if ((brush.contentFlags & CONTENT_RADIATION) && brush.radiationIntensity > 0.0f
            && (brush.bounds.isPointInside(bodyFeet) || brush.bounds.isPointInside(bodyChest)))
        {
            const float depth = -(std::min)(BrushGeometry::signedDistance(brush, bodyFeet),
                                            BrushGeometry::signedDistance(brush, bodyChest));
            if (depth > 0.0f)
            {
                const float t = brush.radiationFalloff > 0.0f
                    ? (std::min)(depth / brush.radiationFalloff, 1.0f) : 1.0f;
                const float intensity = brush.radiationIntensity
                    * std::pow(t, (std::max)(brush.radiationFalloffPower, 0.01f));

                radiation = (std::max)(radiation, intensity);

                // The script's rule: only the hotter half of the ramp hurts,
                // so the soft edge is a Geiger-only warning band.
                if (intensity > 0.5f)
                    radiationDps = (std::max)(radiationDps, brush.radiationDamagePerSecond * intensity);
            }
        }

        if (!(brush.contentFlags & CONTENT_TRIGGER))
            continue;
        if ((brush.contentFlags & CONTENT_TRIGGER_ONCE) && brush.triggerFired)
            continue;

        const bool inside = brush.bounds.isPointInside(p) && BrushGeometry::containsPoint(brush, p);
        if (inside && !brush.triggerInside)
        {
            brush.triggerFired = true;
            if (!brush.receiver.empty())
                fireReceiverList(brush.receiver);
        }
        brush.triggerInside = inside;
    }

    // Noclip keeps the screen effect and Geiger (flying through a level is how
    // you check where the zones are) but, like hurt volumes, deals no damage.
    applyRadiationExposure(radiation);
    if (radiationDps > 0.0f && playerDesc.isAlive && !noclip)
    {
        m_radiationDamageAccum += radiationDps * dtSeconds;
        if (m_radiationDamageAccum >= 1.0f)
        {
            const unsigned int points = static_cast<unsigned int>(m_radiationDamageAccum);
            m_radiationDamageAccum -= static_cast<float>(points);
            damageEntity(playerDesc.id, points, DAMAGE_TYPE::RADIATION);
        }
    }
    else
    {
        m_radiationDamageAccum = 0.0f;
    }

    if (g_PlayerController)
    {
        g_PlayerController->setOnLadder(onLadder);

        if (auto* breath = g_PlayerController->breath())
            breath->setInAirlessVolume(inNoAir);
    }

    // Fog is no longer resolved here: the global scene fog stays as WorldManager
    // set it at scene load, and per-zone fog is rendered per-view-ray from the
    // CONTENT_FOG volume array gathered in RenderManager::updatePerFrameUBO.
}

void GameplaySystem::applyRadiationExposure(float intensity)
{
    if (intensity > 0.0f)
    {
        ScriptBindings::ContributeRadiationIntensity(intensity);
        ScriptBindings::ContributeFilmGrainStrength(intensity * 0.1f);  // the script's ratio
    }

    if (!SoundManager::Get())
        return;
    auto* geiger = GeigerEffect::Get();

    // A scene reset (killAllEntities) zeroes the refcount under us: our
    // reference no longer exists, and releasing it would drop a script's.
    if (m_radiationGeigerHeld && geiger->session() != m_radiationGeigerSession)
        m_radiationGeigerHeld = false;

    if (intensity > 0.0f && !m_radiationGeigerHeld)
    {
        // First enabler sets the gain; otherwise a radiation entity's
        // setGeigerGain() already has.  0.3 is the script's value.
        const bool first = !geiger->enabled;
        geiger->setEnabled(true);
        if (first)
            geiger->setGain(0.3f);
        m_radiationGeigerHeld    = true;
        m_radiationGeigerSession = geiger->session();
    }
    else if (intensity <= 0.0f && m_radiationGeigerHeld)
    {
        geiger->setEnabled(false);
        m_radiationGeigerHeld = false;
    }

    if (intensity > 0.0f)
        ScriptBindings::ContributeGeigerStrength(intensity);
}

// headAt: where along the line the head sits, 0..1.
static void s_drawLinkArrow(const irr::core::vector3df& from, const irr::core::vector3df& to,
	const irr::video::SColor& color, float headAt = 0.5f)
{
	auto* rm = RenderManager::Get();

	irr::core::vector3df dir = to - from;
	if (dir.getLengthSQ() < 0.01f)
	{
		// Self-link: a short vertical tick so it stays visible
		rm->renderLine3D(Line3D(irr::core::line3df(from, from + irr::core::vector3df(0, 0.5f, 0)), color));
		return;
	}

	rm->renderLine3D(Line3D(irr::core::line3df(from, to), color));

	irr::core::vector3df ndir = dir;
	ndir.normalize();

	irr::core::vector3df side = ndir.crossProduct(irr::core::vector3df(0, 1, 0));
	if (side.getLengthSQ() < 0.001f)
		side = ndir.crossProduct(irr::core::vector3df(1, 0, 0));
	side.normalize();
	irr::core::vector3df up = ndir.crossProduct(side);

	const float headLen = 0.4f;
	const float headWidth = 0.18f;

	// Head sits at the line midpoint by default (target ends are usually inside
	// mesh geometry). One global head color for every link kind: white — contrasts
	// with all line hues and can't be mistaken for the red error markers.
	const irr::video::SColor headColor(color.getAlpha(), 255, 255, 255);

	irr::core::vector3df tip = from + dir * headAt;
	irr::core::vector3df base = tip - ndir * headLen;

	rm->renderLine3D(Line3D(irr::core::line3df(tip, base + side * headWidth), headColor));
	rm->renderLine3D(Line3D(irr::core::line3df(tip, base - side * headWidth), headColor));
	rm->renderLine3D(Line3D(irr::core::line3df(tip, base + up * headWidth), headColor));
	rm->renderLine3D(Line3D(irr::core::line3df(tip, base - up * headWidth), headColor));
}

static void s_drawBrokenLinkMarker(const irr::core::vector3df& at, const irr::video::SColor& color)
{
	auto* rm = RenderManager::Get();

	// Vertical stem with an X on top: a link target name that resolves to nothing
	irr::core::vector3df top = at + irr::core::vector3df(0, 1.0f, 0);
	rm->renderLine3D(Line3D(irr::core::line3df(at, top), color));

	const float s = 0.25f;
	rm->renderLine3D(Line3D(irr::core::line3df(top + irr::core::vector3df(-s, 0.0f, 0), top + irr::core::vector3df(s, 2.0f * s, 0)), color));
	rm->renderLine3D(Line3D(irr::core::line3df(top + irr::core::vector3df(-s, 2.0f * s, 0), top + irr::core::vector3df(s, 0.0f, 0)), color));
}

// An arrow on the surface of one water entity, pointing the way its current
// runs. Nothing for still water. Defined below zoneWorldBounds, which it needs.
static void s_drawWaterCurrent(const anax::Entity& entity);

void GameplaySystem::drawEntityLinkDebug()
{
	static bool f8 = false;
	if (InputManager::Get()->getKeyPressOnce(KEYBOARD_KEY::KEY_F8, &f8))
	{
		m_showEntityLinks = !m_showEntityLinks;
	}

	const bool editor = Engine::Get()->isEditorMode();

	if (!m_showEntityLinks)
	{
		// Water being edited shows its current either way, or there would be
		// nothing to aim Current Direction by.
		const auto& selected = g_sceneInteractor.getSelectedEntities();
		if (editor && !selected.empty())
		{
			// Not getEntityByID: that logs a warning on a stale id, every tick
			for (const auto& entity : WorldManager::Get()->world()->getEntities())
			{
				if (entity.hasComponent<WaterComponent>() && entity.hasComponent<DescriptorComponent>()
					&& std::find(selected.begin(), selected.end(), entity.getComponent<DescriptorComponent>().id) != selected.end())
					s_drawWaterCurrent(entity);
			}
		}
		return;
	}

	// Same designer-debug gate as the waypoint lines below
	if (!editor && !WorldManager::Get()->renderSystem()->isDebugSpriteVisible())
		return;

	for (const auto& entity : WorldManager::Get()->world()->getEntities())
		s_drawWaterCurrent(entity);

	std::unordered_map<std::string, std::vector<irr::core::vector3df>> nameToPositions;
	std::vector<EntityLinkSource> sources;
	collectEntityLinkSources(sources, &nameToPositions);

	for (auto& src : sources)
	{
		for (auto& token : src.tokens)
		{
			auto it = nameToPositions.find(token);
			if (it == nameToPositions.end())
			{
				s_drawBrokenLinkMarker(src.pos, EntityLinkColors::broken);
				continue;
			}

			// Duplicate names fan out at runtime, so draw an arrow to every match
			for (auto& target : it->second)
				s_drawLinkArrow(src.pos, target, src.color);
		}
	}
}

void GameplaySystem::collectEntityLinkSources(std::vector<EntityLinkSource>& sources,
                                              std::unordered_map<std::string, std::vector<irr::core::vector3df>>* nameToPositions)
{
	// Single pass over all entities: name lookup map + link sources
	for (auto entity : WorldManager::Get()->world()->getEntities())
	{
		if (!entity.hasComponent<TransformComponent>() || !entity.hasComponent<DescriptorComponent>())
			continue;

		auto pos = entity.getComponent<TransformComponent>().getPosition();

		if (nameToPositions)
			(*nameToPositions)[entity.getComponent<DescriptorComponent>().name].push_back(pos);

		// Field list comes from EntityRefs. Constraint ends and cloth anchors are
		// deliberately not arrowed: both already draw their own rope/anchor visuals.
		EntityRefs::forEachRef(entity, [&](EntityRefs::Ref& ref)
		{
			const irr::video::SColor* color = nullptr;
			switch (ref.category)
			{
			case EntityRefs::Category::LOGIC_RECEIVER: color = &EntityLinkColors::logic;     break;
			case EntityRefs::Category::ZONE_TRIGGERED: color = &EntityLinkColors::triggered; break;
			case EntityRefs::Category::ZONE_DETECT:    color = &EntityLinkColors::detect;    break;
			case EntityRefs::Category::BEHAVIOR:       color = &EntityLinkColors::behavior;  break;
			default: return;
			}

			auto tokens = EntityRefs::targets(ref);
			if (!tokens.empty())
				sources.push_back({ pos, std::move(tokens), *color });
		});
	}

	// Trigger brushes fire into entities the same way — arrows from the
	// brush volume's center
	if (BrushManager::Get())
	{
		for (auto& brush : BrushManager::Get()->getAllBrushesMutable())
		{
			if (!(brush.contentFlags & CONTENT_TRIGGER) || !brush.geometryValid)
				continue;

			const auto center = brush.bounds.getCenter();
			EntityRefs::forEachBrushRef(brush, [&](EntityRefs::Ref& ref)
			{
				if (ref.category != EntityRefs::Category::BRUSH_RECEIVER)
					return;
				auto tokens = EntityRefs::targets(ref);
				if (!tokens.empty())
					sources.push_back({ center, std::move(tokens), EntityLinkColors::brush });
			});
		}
	}
}

namespace
{
	// World-space AABB of a zone-style entity.
	//
	// Zone volumes are authored as a scaled "_primitive_cube", which resolves to
	// cube.obj -- and cube.obj spans -1..+1, so it is TWO units across and the
	// entity's scale is a HALF-EXTENT, not a size. Every zone test in this file
	// used to rebuild the box by hand as position +/- scale*0.5, which is HALF the
	// volume the level designer can see. At scale 1 the 0.5u error passes for
	// tuning slop, but it grows with the zone -- so scaling a zone UP was what made
	// it visibly stop firing where it looked like it should.
	//
	// Reading the node's own transformed box fixes the factor, picks up rotation,
	// and keeps working for an entity given some other mesh entirely (a scripted
	// prop's collide box was never a unit cube in the first place). Same source
	// PhysicsSystem builds its colliders from.
	//
	// Trigger/checkpoint zones carry their cube on DebugMeshComponent; only water
	// has a real renderable. Both are checked, mesh first.
	// Is there an MT_PLAYER_START with this name?
	//
	// Asked instead of a plain doesEntityExist() because a transition naming
	// something that is NOT a start marker -- a typo that happens to match a
	// crate, a door, a light -- used to veto every marker in the scene: each one
	// answers "not me", nothing spawns, and the level comes up with no player
	// and nothing in the log. A name that is not a usable door now falls back to
	// the default start with a warning, which is the same treatment a name that
	// is not in the scene at all gets.
	bool playerStartExists(const std::string& name)
	{
		if (name.empty())
			return false;

		auto& entities = WorldManager::Get()->managerSystem()->getEntities();

		for (auto& entity : entities)
		{
			if (!entity.isValid()
				|| !entity.hasComponent<DescriptorComponent>()
				|| !entity.hasComponent<MarkerComponent>())
				continue;

			if (entity.getComponent<MarkerComponent>().type != MT_PLAYER_START)
				continue;

			if (entity.getComponent<DescriptorComponent>().name == name)
				return true;
		}

		return false;
	}

	bool zoneWorldBounds(const anax::Entity& entity, irr::core::aabbox3df& out)
	{
		irr::scene::IAnimatedMeshSceneNode* node = nullptr;

		if (entity.hasComponent<MeshComponent>())
			node = entity.getComponent<MeshComponent>().node;
		if (!node && entity.hasComponent<DebugMeshComponent>())
			node = entity.getComponent<DebugMeshComponent>().node;

		if (!node)
			return false;

		// An INVISIBLE node never refreshes its absolute transform: Irrlicht skips
		// OnAnimate for it and for its children, so a debug zone mesh hidden outside
		// the editor would hand back whatever box it held when it was last drawn.
		// Zones are hidden in game mode, which is precisely when the test matters.
		node->updateAbsolutePosition();

		out = node->getTransformedBoundingBox();
		return true;
	}

	// Fallback when the entity has no node at all (mesh failed to load). Uses the
	// correct 2-unit primitive extent rather than silently testing against a box
	// half the intended size.
	irr::core::aabbox3df zoneScaleBounds(const TransformComponent& transform)
	{
		const auto pos    = transform.getPosition();
		const auto extent = transform.getScale();

		return irr::core::aabbox3df(pos - extent, pos + extent);
	}
}

static void s_drawWaterCurrent(const anax::Entity& entity)
{
	if (!entity.isValid() || !entity.hasComponent<WaterComponent>() || !entity.hasComponent<TransformComponent>())
		return;

	const auto& water = entity.getComponent<WaterComponent>();
	if (water.currentSpeed <= 0.0f)
		return;

	irr::core::aabbox3df bounds;
	if (!zoneWorldBounds(entity, bounds))
		bounds = zoneScaleBounds(entity.getComponent<TransformComponent>());

	// Just above the surface: the water depth-writes, so a line on it or under
	// it would be hidden from above.
	irr::core::vector3df from = bounds.getCenter();
	from.Y = bounds.MaxEdge.Y + 0.1f;

	// One second of travel, but long enough that a slow current still reads as
	// an arrow (the head alone is 0.4).
	irr::core::vector3df travel = water.currentVelocity();
	if (water.currentSpeed < 1.0f)
		travel.setLength(1.0f);

	s_drawLinkArrow(from, from + travel, EntityLinkColors::current, 1.0f);
}

void GameplaySystem::update()
{
	// Re-register effects closeScene() destroyed on the last mode switch.
	// precache() returns early on a name it already holds, so this is two hash
	// lookups in the steady state.
	ensureEffects();

	m_waterZones.clear();
	m_waterNodes.clear();
	if (auto* rm = RenderManager::Get())
		rm->clearWaterVolumes();

	// Where the ears are this frame, for the reverb zone test after the loop.
	irr::core::vector3df listenerPos;
	bool haveListener = false;

	updateBrushVolumes();
	// Stops zones from overwriting each other if there are more than one, only works for player
	static bool player_in_trigger_zone = false, player_in_water_zone = false;

	auto& entities = getEntities();
	
	for (auto& entity : entities)
	{
		auto& descriptorComponent = entity.getComponent<DescriptorComponent>();

		if (descriptorComponent.type == ET_NULL || descriptorComponent.type == ET_STATIC)
		{
			continue;
		}
		
// ---- POSITION SOUND LISTENER
		if (descriptorComponent.type == ET_PLAYER)
		{
			auto camera = entity.getComponent<CameraComponent>().camera;
			
			auto lPos    = camera->getAbsolutePosition();
			// The reverb zone test uses the EARS, not the body: in third person
			// the camera can be in a different room from the character.
			listenerPos  = lPos;
			haveListener = true;
			auto lTarget = camera->getTarget();
			auto lUp     = camera->getUpVector();
			// SoLoud expects a direction vector, not a target point.
			auto lLook = (lTarget - lPos).normalize();
			SoundManager::Get()->sound()->setListenerPosition(
				{ lPos.X,  lPos.Y,  lPos.Z  },
				{ lLook.X, lLook.Y, lLook.Z },
				{},
				{ lUp.X,   lUp.Y,   lUp.Z   });
		}

// ---- ENTITY INTERACTION
		if (entity.hasComponent<InteractionComponent>() && !entity.hasComponent<DialogComponent>())
		{
			if (entity.hasComponent<ScriptComponent>() && !entity.hasComponent<ItemComponent>())
			{
				if (entity.getComponent<InteractionComponent>().interact)
				{
					auto& script = entity.getComponent<ScriptComponent>();

					if (script.has(ScriptHook::Interaction))
					{
						ScriptManager::Get()->dispatch(
							script, ScriptHook::Interaction, descriptorComponent.id);
					}

					entity.getComponent<InteractionComponent>().interact = false;
				}
			}
		}

// ---- PLAYER COLLIDE
		if (entity.hasComponent<ScriptComponent>() && entity.hasComponent<TransformComponent>())
		{
			auto& script = entity.getComponent<ScriptComponent>();

			if (script.has(ScriptHook::PlayerCollide) && WorldManager::Get()->managerSystem()->doesEntityExist("player"))
			{
				auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
				if (player.isValid())
				{
					auto& transformComponent = entity.getComponent<TransformComponent>();
					auto& playerTransform    = player.getComponent<TransformComponent>();

					constexpr float PLAYER_HALF_WIDTH  = 0.25f;
					constexpr float PLAYER_HALF_HEIGHT = 0.875f;

					// The player is tested as a POINT, so the entity's box is grown
					// by the capsule's half-extents to stand in for a box-vs-capsule
					// overlap. That padding is the only part of this that was right
					// before -- the box itself was half size. See zoneWorldBounds.
					irr::core::aabbox3df bounds;
					if (!zoneWorldBounds(entity, bounds))
						bounds = zoneScaleBounds(transformComponent);

					const irr::core::vector3df playerPad(PLAYER_HALF_WIDTH, PLAYER_HALF_HEIGHT, PLAYER_HALF_WIDTH);

					const irr::core::vector3df xyz_min = bounds.MinEdge - playerPad;
					const irr::core::vector3df xyz_max = bounds.MaxEdge + playerPad;

					auto test_point = playerTransform.position;
					bool overlapping =
						test_point.X <= xyz_max.X && test_point.X >= xyz_min.X &&
						test_point.Y <= xyz_max.Y && test_point.Y >= xyz_min.Y &&
						test_point.Z <= xyz_max.Z && test_point.Z >= xyz_min.Z;

					if (overlapping)
					{
						ScriptManager::Get()->dispatch(script, ScriptHook::PlayerCollide, descriptorComponent.id);
					}
				}
			}
		}

// ---- ITEM INTERACTION
		// Deliberately gone. Taking an item is PickupBehavior's job now, with
		// requiresInteract=true selecting press-to-take over walk-over — one
		// class that knows about proximity, worth-testing, sounds and the
		// deferred kill, rather than a second hard-coded path here that knew
		// about none of it. ItemComponent stays as the world-side "what is this"
		// marker: the HUD aim prompt reads it, and the behavior falls back to it
		// so an item entity names its item once.

// ---- DIALOG INTERACTION
		if (entity.hasComponent<InteractionComponent>() && entity.hasComponent<DialogComponent>())
		{
			if (entity.getComponent<InteractionComponent>().interact)
			{
				entity.getComponent<DialogComponent>().active = true;

				entity.getComponent<InteractionComponent>().interact = false;
			}
		}

// ---- ENTITY DEATH
		if (!descriptorComponent.isAlive && !descriptorComponent.processedDeathAction)
		{
			descriptorComponent.processedDeathAction = true;

			if (entity.hasComponent<ScriptComponent>())
			{
				auto& script = entity.getComponent<ScriptComponent>();

				if (script.has(ScriptHook::Kill))
				{
					ScriptManager::Get()->dispatch(
						script, ScriptHook::Kill, descriptorComponent.id);
				}

				continue;
			}
		}
		
// ---- AUTOKILL COMPONENT
		if (entity.hasComponent<AutoKillComponent>())
		{
			auto& autokillComponent = entity.getComponent<AutoKillComponent>();
			
			if (Engine::Get()->getCurrentTime() - autokillComponent.spawn_encoded > autokillComponent.lifetime_ms)
			{
				descriptorComponent.isAlive = false;
			}
		}
		
// ---- DAMAGE COMPONENT
		if (entity.hasComponent<DamageReceiverComponent>())
		{
			auto &damageComponent = entity.getComponent<DamageReceiverComponent>();

			if (!damageComponent.invulnerable) 
			{
				damageComponent.health = damageComponent.threshold - damageComponent.damageReceived;
			}
			else 
			{
				damageComponent.health = damageComponent.threshold;
			}

			if (damageComponent.health > damageComponent.threshold) 
			{
				damageComponent.health = damageComponent.threshold;
			}

			if (damageComponent.health <= 0 && !damageComponent.buddha) 
			{
				descriptorComponent.isAlive = false;
			}
		}

// ---- DIALOG COMPONENT
		if (entity.hasComponent<DialogComponent>())
		{
			auto& dialog = entity.getComponent<DialogComponent>();
			
			static auto current_entry = 0U;

			static bool e_pressed = false;
			// Should detect the 'use' action need to make a way to detect action press once
			if (InputManager::Get()->getKeyPressOnce(KEYBOARD_KEY::KEY_E, &e_pressed) && dialog.active)
			{
				dialog.active = false;

				InputManager::Get()->centerMouse();

				// Null when the scene has no player-start marker; hudController()
				// is separately null for a prototype that ships no HUD.
				if (g_PlayerController)
				{
					g_PlayerController->lockPlayer(false);
					if (auto* hud = g_PlayerController->hudController())
						hud->hide(false);
				}
			}

			if (dialog.active)
			{
				if (g_PlayerController)
				{
					g_PlayerController->lockPlayer();
					if (auto* hud = g_PlayerController->hudController())
						hud->hide();
				}

				if (!dialog.data.empty())
				{
					auto entry = DialogManager::GetDialog(dialog.data.at(0));

					static bool space_pressed = false;
					// Should detect the 'use' action need to make a way to detect action press once
					if (InputManager::Get()->getKeyPressOnce(KEYBOARD_KEY::KEY_SPACE, &space_pressed) && dialog.active)
					{
						if (current_entry < entry.entries.size() - 1)
						{
							// Control which entries we see
							if (entry.entries.at(current_entry + 1).id == 0)
							{
								current_entry++;
							}
						}
					}

					std::string current_text;

					current_text = entry.entries.at(current_entry).text;

					RenderManager::Get()->renderText2D(
						current_text.c_str(),
						TEXT_DEFAULT_FONT::SMALL,
						irr::core::rect<irr::s32>(
						(RenderManager::Get()->getConfiguration().width / 2) - 250, (RenderManager::Get()->getConfiguration().height / 2) + 450, 0, 0));
				}
			}
			else
			{
				current_entry = 0;
			}
		}
		
// ---- LOGIC COMPONENT
		if (entity.hasComponent<LogicComponent>())
		{
			flushLogicComponent(entity);
		}
		
// ---- MARKER COMPONENT
		if (entity.hasComponent<MarkerComponent>())
		{
			auto& transformComponent = entity.getComponent<TransformComponent>();
			auto& markerComponent   = entity.getComponent<MarkerComponent>();

			switch (markerComponent.type)
			{
			case MT_NULL:
				break;

			case MT_PLAYER_START:
			{
				// THIS IS THE ONE PLACE THAT DECIDES WHICH PLAYER PROTOTYPE RUNS.
				// The marker names a profile; the profile names the entity, the
				// spawn height and the controller class. Dragging a different
				// playerstart .ent into the scene is the entire authoring gesture.
				const PlayerProfile& profile = resolvePlayerProfile(markerComponent.profile);

				if (Engine::Get()->isGameMode() && !markerComponent.hasUpdated)
				{
					// NAMED ENTRY POINT. A level with two doors needs to know
					// which one you came in by, so a transition may name the
					// marker to arrive at and only that marker spawns.
					//
					// Resolved by asking whether the named entity exists at all
					// rather than by remembering whether an earlier marker
					// matched: markers are visited in entity order, so a plain
					// "did anyone match yet" flag would let a marker EARLIER in
					// the file win before the named one is ever reached.
					//
					// A name the scene does not have falls back to the old
					// rule — first marker wins — because a playable level and a
					// warning beat an unspawnable one.
					//
					// The guard tests g_PlayerController, not just the entity:
					// anax defers a new entity's activation to the next
					// refresh(), so within THIS pass doesEntityExist("player")
					// still answers false after a spawn. A level with two start
					// markers would otherwise spawn a second player from the
					// second marker on the same frame -- and the assignment below
					// runs no teardown, so the first controller's viewmodel would
					// be orphaned exactly as it was before destroy() was added.
					// The controller pointer flips immediately, so it is the only
					// honest "already spawned" answer at this point in the pass.
					if (!WorldManager::Get()->managerSystem()->doesEntityExist("player")
						&& !g_PlayerController)
					{
						bool maySpawnHere = true;
						{
							const std::string& target = WorldManager::Get()->pendingSpawnTarget();
							if (!target.empty())
							{
								if (playerStartExists(target))
									maySpawnHere = (descriptorComponent.name == target);
								else
									spdlog::warn("MT_PLAYER_START: '{}' is not a player start marker in this "
									             "scene — spawning at the default start", target);
							}
						}

						// Not our door. Another marker is the named one; it
						// gets its turn in this same pass or the next.
						if (!maySpawnHere)
							break;

						// The marker's live position IS its authored one now
						// that nothing drags it around (see the end of this
						// case), so a named entry and a plain load read the
						// same field. A save game's own resume point arrives
						// separately, through PlayerSaveState, and overrides
						// this a frame later.
						WorldManager::Get()->spawnEntity(
							_asset_ent(profile.entityAsset), "player", false,
							transformComponent.position - irr::core::vector3df(0.0f, profile.spawnHeight, 0.0f),
							irr::core::vector3df(0.0f, transformComponent.rotation.Y, 0.0f));

						// Controller construction lives HERE, not in
						// GameManager::init(), because here is where the profile is
						// known. The guard above is what stops two start markers in
						// one scene producing two controllers.
						//
						// Teardown deliberately does NOT move: it stays in
						// GameManager::destroy(), which must run even when the player
						// entity is already dead, because destroy() unregisters the
						// weapon viewmodel and LDR-effect nodes from the RenderManager.
						g_PlayerController = profile.create();
						g_PlayerController->init();

						if (!markerComponent.startItems.empty())
						{
							std::vector<ItemStack> startItems;
							startItems.reserve(markerComponent.startItems.size());

							for (auto& item : markerComponent.startItems)
								startItems.emplace_back(item.id, item.count);

							g_PlayerController->setStartItems(startItems, markerComponent.startItemsOnTransition);
						}

						spdlog::info("MT_PLAYER_START spawned player profile '{}' at marker '{}'",
						    profile.name, descriptorComponent.name);

						// One-shot: the next transition sets its own, and a
						// stale one must never steer a later spawn.
						WorldManager::Get()->clearPendingSpawnTarget();

						markerComponent.hasUpdated = true;
					}
					else
					{
						spdlog::debug("MT_PLAYER_START did not spawn a player controller, one already exists");

						// Retire it. Another marker took the spawn, so this one has
						// nothing left to do; without this a level with two doors
						// logs the line above for every unchosen marker on every
						// frame for the rest of the level.
						markerComponent.hasUpdated = true;
					}
				}

				// NOTHING MOVES THIS MARKER. It used to be dragged to the player's
				// position every frame, by every MT_PLAYER_START in the scene, so
				// that a scene written mid-level stored a resume point -
				// PlayerSaveState had no position of its own. That made a start
				// marker's authored position unrecoverable, which broke two things
				// at once: a level with two doors had every one of its markers piled
				// on the spawn point within a frame, and a door's arrival point was
				// overwritten with wherever the player wandered off to.
				//
				// The resume point now lives in the sidecar
				// (PlayerSaveState::hasPosition), where it belongs to the run rather
				// than to the level, and a marker means only what it was authored to
				// mean.
				break;
			}

			case MT_FREECAMERA:
				if (Engine::Get()->isGameMode() && !markerComponent.hasUpdated)
				{
					if (!WorldManager::Get()->managerSystem()->getEntityByName("freecamera").isValid())
					{
						WorldManager::Get()->spawnEntity(_asset_ent("player/freecamera"), "", false, transformComponent.position,
							transformComponent.rotation);

						markerComponent.hasUpdated = true;
					}
					else
					{
						spdlog::debug("MT_FREECAMERA did not spawn a freecamera controller, one already exists");
					}
				}
				break;

			case MT_SKY_CAMERA:
				// Feed the 3D-skybox anchor + parallax scale to the renderer.
				// Anchor is static during play, but this is cheap enough to set each frame.
				RenderManager::Get()->setSkyCamera(
					transformComponent.getPosition(), markerComponent.skyScale, true);
				break;

			case MT_WAYPOINT:
				if (entity.hasComponent<DataComponent>())
				{
					auto& dataComponent = entity.getComponent<DataComponent>();

					if (!dataComponent.data.empty())
					{
						auto& next_waypoint = WorldManager::Get()->managerSystem()->getEntityByName(dataComponent.data.back());

						if (next_waypoint.isValid())
						{
							if (Engine::Get()->isEditorMode() || WorldManager::Get()->renderSystem()->isDebugSpriteVisible())
							{
								RenderManager::Get()->renderLine3D(Line3D(
									irr::core::line3df(transformComponent.getPosition(),
										next_waypoint.getComponent<TransformComponent>().getPosition()),
									irr::video::SColor(255, 255, 255, 0)));
							}
						}
					}
				}

				break;
			}
		}

// ---- TRIGGERZONE COMPONENT
		if (entity.hasComponent<TriggerZoneComponent>())
		{
			if (entity.hasComponent<TransformComponent>())
			{
				auto& transformComponent   = entity.getComponent<TransformComponent>();
				auto& triggerzoneComponent = entity.getComponent<TriggerZoneComponent>();

				irr::core::vector3df test_point;

				irr::core::aabbox3df bounds;
				if (!zoneWorldBounds(entity, bounds))
					bounds = zoneScaleBounds(transformComponent);

				const irr::core::vector3df xyz_min = bounds.MinEdge;
				const irr::core::vector3df xyz_max = bounds.MaxEdge;


				if (triggerzoneComponent.mask == TRIGGER_ZONE_MASK::PLAYER_ONLY && !player_in_trigger_zone)
				{
					if (WorldManager::Get()->managerSystem()->doesEntityExist("player"))
					{
						auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");
						if (player.isValid())
						{
							test_point = player.getComponent<TransformComponent>().position;
							triggerzoneComponent.triggered =
								test_point.X <= xyz_max.X && test_point.X >= xyz_min.X &&
								test_point.Y <= xyz_max.Y && test_point.Y >= xyz_min.Y &&
								test_point.Z <= xyz_max.Z && test_point.Z >= xyz_min.Z;

							player_in_trigger_zone = triggerzoneComponent.triggered;
						}
					}
				}
				if (triggerzoneComponent.mask == TRIGGER_ZONE_MASK::ENTITY_NAME) // May not work with multiple zones as if entity is in one but not the other they will overwrite triggerzoneComponent.triggered
				{
					auto& test_entity = WorldManager::Get()->managerSystem()->getEntityByName(triggerzoneComponent.entity);
					
					if (test_entity.isValid())
					{
						test_point = test_entity.getComponent<TransformComponent>().position;
						
						triggerzoneComponent.triggered =
							(test_point.X <= xyz_max.X && test_point.X >= xyz_min.X) &&
							(test_point.Y <= xyz_max.Y && test_point.Y >= xyz_min.Y) &&
							(test_point.Z <= xyz_max.Z && test_point.Z >= xyz_min.Z);
					}
				}

				if (!triggerzoneComponent.triggered && !triggerzoneComponent.single_use)
				{
					triggerzoneComponent.reset = true;
				}
				if (triggerzoneComponent.triggered && !triggerzoneComponent.single_use && !triggerzoneComponent.toggle)
				{
					triggerzoneComponent.reset = true;
				}

				if (triggerzoneComponent.triggered && triggerzoneComponent.reset)
				{
					if (triggerzoneComponent.triggered_entity == "null" || triggerzoneComponent.triggered_entity.empty())
					{
						continue;
					}

					const LogicSignal signal = plainSignal(entity.getComponent<DescriptorComponent>().id);

					for (auto& token : LogicLinks::splitNameList(triggerzoneComponent.triggered_entity))
					{
						auto& entity = WorldManager::Get()->managerSystem()->getEntityByName(token);
						if (entity.isValid())
						{
							// A scripted target forwards its own receiver list in the
							// first branch; an unscripted one is forwarded after the
							// chain, so remember which path was taken.
							const bool targetScripted = entity.hasComponent<LogicComponent>()
							                         && entity.hasComponent<ScriptComponent>();

							traceSignal(signal, entity, targetScripted ? "script, trigger zone" : "no script, trigger zone");

							if (targetScripted)
							{
								VisitedSet visited{ entity.getComponent<DescriptorComponent>().id };
								signalScripts(entity, visited, signal, !triggerzoneComponent.invert);

								triggerzoneComponent.reset = false;
							}
							else if (entity.hasComponent<LightComponent>())
							{
								auto& render = entity.getComponent<RenderComponent>();
								if (triggerzoneComponent.toggle)
								{
									render.isVisible = !render.isVisible;
								}
								if (triggerzoneComponent.invert && !triggerzoneComponent.toggle)
								{
									render.isVisible = false;
								}
								if (!triggerzoneComponent.invert && !triggerzoneComponent.toggle)
								{
									render.isVisible = true;
								}


								triggerzoneComponent.reset = false;
							}
							else if (entity.hasComponent<SoundComponent>())
							{
								auto& sound = entity.getComponent<SoundComponent>();

								if (triggerzoneComponent.toggle)
								{
									sound.play(sound.sounds.at(0).name);
								}
								else
								{
									triggerzoneComponent.toggle = true;
									triggerzoneComponent.single_use = true;

									sound.play(sound.sounds.at(0).name);
								}

								triggerzoneComponent.reset = false;
							}

							// Pass the zone's signal on down the chain. The branches
							// above only act on the entity the zone names -- without
							// this, a light or a sound emitter sitting between a zone
							// and the rest of a sequence would swallow the signal.
							// A scripted target has already forwarded (and a gate
							// script that leaves isActivated false has deliberately
							// swallowed it), so it is skipped here.
							if (!targetScripted && entity.hasComponent<LogicComponent>())
							{
								// Copied, not referenced: a receiver's behavior may
								// kill this entity out from under the component.
								const std::string recv = entity.getComponent<LogicComponent>().receiver;
								if (!recv.empty())
								{
									VisitedSet visited{ entity.getComponent<DescriptorComponent>().id };
									deliverSignals({ signal }, recv, visited);

									// One-shot, like every branch above: without this the
									// zone would re-fire the chain on every frame the
									// player stands inside it.
									triggerzoneComponent.reset = false;
								}
							}
						}
					}
				}
			}
		}

		// --------- WATER COMPONENT
		if (entity.hasComponent<WaterComponent>())
		{
			if (entity.hasComponent<MeshComponent>())
			{
				if (auto* waterNode = entity.getComponent<MeshComponent>().node)
					m_waterNodes.push_back(waterNode);
			}

			if (entity.hasComponent<TransformComponent>())
			{
				auto& transformComponent = entity.getComponent<TransformComponent>();

				// Take the volume from the NODE, not from position +/- scale*0.5 --
				// the water the player swims in has to be the water they can see.
				// See zoneWorldBounds for why the old box was half size.
				irr::core::aabbox3df bounds;
				if (!zoneWorldBounds(entity, bounds))
					bounds = zoneScaleBounds(transformComponent);

				const irr::core::vector3df xyz_min = bounds.MinEdge;
				const irr::core::vector3df xyz_max = bounds.MaxEdge;

				// Registered for EVERY water entity, unconditionally. This used to
				// sit under the same guards as the player test below, which meant
				// that once the player was swimming in one pool every other pool
				// fell out of the list -- and with it the buoyancy PhysicsSystem
				// reads from these zones.
				m_waterZones.push_back({ xyz_min, xyz_max, entity.getComponent<WaterComponent>().currentVelocity() });

				// The same box, with its look, for the renderer's underwater pass.
				// The renderer decides submersion from its own camera each drawn
				// frame; nothing player-side feeds it.
				if (auto* rm = RenderManager::Get())
				{
					const auto& water = entity.getComponent<WaterComponent>();
					WaterVolume volume;
					volume.bounds = bounds;
					for (int c = 0; c < 3; ++c)
					{
						volume.shallowColor[c] = water.shallowColor[c];
						volume.deepColor[c]    = water.deepColor[c];
					}
					volume.fogStart = water.fogStart;
					volume.fogEnd   = water.fogEnd;
					rm->addWaterVolume(volume);
				}

				// The player swim/drown test, on the other hand, still wants both
				// guards: one zone must not overwrite another's verdict, and while
				// noclipping setNoclip() has already cleared the flags, so this
				// would just re-set them every frame.
				if (!player_in_water_zone
					&& !(g_PlayerController && g_PlayerController->isNoclip())
					&& WorldManager::Get()->managerSystem()->doesEntityExist("player"))
				{
					auto& player = WorldManager::Get()->managerSystem()->getEntityByName("player");

					// The controller is spawned alongside the player entity, so in
					// practice these agree — but they are two separate objects now
					// and the entity outliving a torn-down controller is exactly the
					// game->edit transition this used to crash on.
					if (player.isValid() && g_PlayerController)
					{
						auto inside = [&](const irr::core::vector3df& p)
						{
							return p.X <= xyz_max.X && p.X >= xyz_min.X &&
							       p.Y <= xyz_max.Y && p.Y >= xyz_min.Y &&
							       p.Z <= xyz_max.Z && p.Z >= xyz_min.Z;
						};

						// Swim from the chest, drown from the eyes: the player only
						// starts swimming once a point below the camera is submerged,
						// and only loses air once the camera itself is.
						const auto eye   = player.getComponent<CameraComponent>().camera->getAbsolutePosition();
						const auto chest = eye - irr::core::vector3df(0.0f, 0.75f, 0.0f);

						const bool swimming  = inside(chest);
						const bool headUnder = inside(eye);

						g_PlayerController->setIsSwimming(swimming);
						g_PlayerController->setIHeadUnderWater(headUnder);

						// The waterline the controller floats against. Pushed only
						// while the player is genuinely in THIS volume, so a pool
						// on the far side of the map can never claim their surface
						// and spring them toward a waterline they are nowhere near.
						if (swimming || headUnder)
							g_PlayerController->setWaterSurfaceY(xyz_max.Y);

						// Latch on EITHER flag. Latching on swimming alone let a later
						// zone clear the head-under-water flag of a shallow zone the
						// player's eyes were in but whose chest test had failed.
						player_in_water_zone = swimming || headUnder;
					}
				}
			}
		}
	}

	player_in_trigger_zone = false;
	player_in_water_zone = false;

	updateReverbZones(listenerPos, haveListener);
	updatePlayerCurrent();

	// Gore ticks here rather than in WorldManager so it only simulates in game
	// mode — gibs must not tumble around the editor viewport. AFTER the loop:
	// the water zones and nodes are cleared at the top of update() and only
	// refilled by the loop, so ticking gibs before it saw no water at all —
	// isSubmerged() was always false and castThroughWater() treated the
	// surface as solid, leaving gibs resting on top of the pool.
	if (GoreManager::Get())
		GoreManager::Get()->update(Engine::Get()->getDeltaTime());

	if (FractureManager::Get())
		FractureManager::Get()->update(Engine::Get()->getDeltaTime());

	// After the loop: it is what refills m_waterZones, which the bubble pop
	// test reads.
	WaterBallistics::updateBubbles();
}

// A water entity's node carries a triangle selector like any other mesh, so a
// shot fired into a pool stops AT the surface instead of reaching the bottom.
// This is how WaterBallistics::pierce() recognises that hit and steps past it.
bool GameplaySystem::isWaterNode(const irr::scene::ISceneNode* node) const
{
	if (!node)
		return false;

	for (const auto* waterNode : m_waterNodes)
	{
		if (waterNode == node)
			return true;
	}

	return false;
}

// Runs once per tick after m_waterZones is complete, and always pushes an answer
// -- zero when the player is in no water. The swim flags are only written by water
// entities, so a flag can outlive its water; a current must not.
void GameplaySystem::updatePlayerCurrent()
{
	if (!g_PlayerController)
		return;

	irr::core::vector3df flow(0.0f, 0.0f, 0.0f);
	float depth = 0.0f;

	auto* entities = WorldManager::Get()->managerSystem();
	if (!m_waterZones.empty() && !g_PlayerController->isNoclip() && entities->doesEntityExist("player"))
	{
		auto& player = entities->getEntityByName("player");
		if (player.isValid() && player.hasComponent<CCTComponent>() && player.hasComponent<CameraComponent>()
			&& player.getComponent<CCTComponent>().controller && player.getComponent<CameraComponent>().camera)
		{
			const physx::PxExtendedVec3 foot = player.getComponent<CCTComponent>().controller->getFootPosition();
			const float x    = static_cast<float>(foot.x);
			const float feet = static_cast<float>(foot.y);
			const float z    = static_cast<float>(foot.z);

			// The swim test's chest point, so depth reaches 1 where swimming starts.
			const float chest = player.getComponent<CameraComponent>().camera->getAbsolutePosition().Y - 0.75f;
			const float height = std::max(chest - feet, 0.1f);

			// Feet resting on the pool floor sit right on the box's lower face.
			const float slack = 0.25f;

			for (const auto& zone : m_waterZones)
			{
				if (x < zone.first.X || x > zone.second.X || z < zone.first.Z || z > zone.second.Z)
					continue;
				if (feet > zone.second.Y || chest < zone.first.Y - slack)
					continue;

				// The deepest water wins where boxes overlap.
				const float d = std::min((zone.second.Y - feet) / height, 1.0f);
				if (d > depth)
				{
					depth = d;
					flow  = zone.flow;
				}
			}
		}
	}

	g_PlayerController->setWaterCurrent(flow, depth);
}

// Picks the reverb environment for this frame and hands it to the sound engine,
// which morphs toward it. setReverb() is edge-guarded, so pushing the same
// answer every frame costs nothing.
void GameplaySystem::updateReverbZones(const irr::core::vector3df& listener, bool haveListener)
{
	if (!SoundManager::Get())
		return;
	auto* snd = SoundManager::Get()->sound();

	// Console override ('snd_reverb <preset>') beats every zone.
	const std::string& forced = ReverbPresets::forced();
	if (!forced.empty())
	{
		if (const ReverbParams* p = ReverbPresets::find(forced))
			snd->setReverb(forced, *p, 0.5f);
		return;
	}

	// CONTENT_REVERB brushes, tested at the exact brush shape (not just its
	// box), so a wedge under a staircase or an L-shaped room built from two
	// brushes behaves as drawn. Highest priority wins; on a tie the smallest
	// volume (by bounds), so a room nested in a cave just works.
	const Brush* winner = nullptr;
	float winnerVolume  = 0.0f;
	if (haveListener && BrushManager::Get())
	{
		for (const auto& b : BrushManager::Get()->getAllBrushesMutable())
		{
			if (!(b.contentFlags & CONTENT_REVERB) || !b.geometryValid || b.isMoverBrush())
				continue;
			if (!b.bounds.isPointInside(listener) || !BrushGeometry::containsPoint(b, listener))
				continue;

			const float volume = b.bounds.getVolume();
			if (!winner
				|| b.reverbPriority > winner->reverbPriority
				|| (b.reverbPriority == winner->reverbPriority && volume < winnerVolume))
			{
				winner       = &b;
				winnerVolume = volume;
			}
		}
	}

	std::string name = winner ? winner->reverbPreset : std::string(ReverbPresets::k_dry);
	const ReverbParams* params = ReverbPresets::find(name);
	if (!params)
	{
		// Zone names a preset that does not exist (warned once) -- play dry.
		name   = ReverbPresets::k_dry;
		params = ReverbPresets::find(name);
		if (!params)
			return;
	}

	// Entering a zone uses ITS fade. Leaving to dry uses the fade of the zone
	// just left, so a cave mouth fades out as gently as it faded in.
	const float fade = winner ? winner->reverbFade : m_reverbExitFade;
	if (winner)
		m_reverbExitFade = winner->reverbFade;

	snd->setReverb(name, *params, fade);
}

void GameplaySystem::destroy()
{
	if (GoreManager::Get())
		GoreManager::Get()->clear();

	GoreManager::destroy();

	if (FractureManager::Get())
		FractureManager::Get()->clear();

	FractureManager::destroy();
}

// --- Damage volleys ----------------------------------------------------------
// Every hit gets a burst id. Outside a volley each call takes a fresh one, so it
// is its own burst; inside one, every call shares the volley's id. 0 is never
// issued, so a component's default burstId never matches a real hit.
namespace
{
	unsigned int g_nextBurstId   = 0;
	unsigned int g_volleyBurstId = 0;
	int          g_volleyDepth   = 0;

	unsigned int issueBurstId()
	{
		if (++g_nextBurstId == 0)
			++g_nextBurstId;
		return g_nextBurstId;
	}
}

void GameplaySystem::beginVolley()
{
	if (g_volleyDepth++ == 0)
		g_volleyBurstId = issueBurstId();
}

void GameplaySystem::endVolley()
{
	if (g_volleyDepth > 0 && --g_volleyDepth == 0)
		g_volleyBurstId = 0;
}

HIT_RESULT GameplaySystem::damageEntity(entityid id, unsigned int damage, DAMAGE_TYPE type,
                                        const DamageContext& ctx)
{
	// The bullet-style surface particle + decal (playSurfaceImpact) are for
	// shots. A physics impact has its own feedback (ImpactSounds: sound + the
	// surface's fx), so it hands playSurfaceImpact an invalid context, which
	// draws nothing. Gore and the ragdoll still get the real one.
	static const DamageContext k_noSurfaceFx;
	const DamageContext& surfaceFxCtx = (type == DAMAGE_TYPE::CRUSH) ? k_noSurfaceFx : ctx;

	auto& entities = getEntities();
	for (auto i = 0U; i < entities.size(); i++)
	{
		if (entities[i].getComponent<DescriptorComponent>().id == id)
		{
			if (entities[i].hasComponent<DamageReceiverComponent>())
			{
				auto& desc  = entities[i].getComponent<DescriptorComponent>();
				auto& dcomp = entities[i].getComponent<DamageReceiverComponent>();

				// The player's guard. 'damage' becomes what gets through; what does
				// is a jolt and not a wound, so it neither bleeds nor grunts.
				bool blocked = false;
				if (ctx.melee && desc.type == ET_PLAYER && desc.isAlive && g_PlayerController)
				{
					if (auto* weapons = g_PlayerController->weaponController())
						blocked = weapons->blockHit(ctx, damage);

					if (blocked && damage == 0)
						return HIT_RESULT::NONE;
				}

				// Too weak to hurt this thing at all. Refused before anything is
				// recorded, so the hit can never accumulate towards death, gore
				// or fracture — but still show the surface impact, otherwise a
				// player shooting an armoured prop gets no feedback at all and
				// reads it as the weapon being broken.
				if (dcomp.minimumDamageRequired > 0 &&
					static_cast<int>(damage) < dcomp.minimumDamageRequired)
				{
					const IMPACT_SURFACE weakSurf =
						resolveImpactSurface(entities[i], dcomp.impactSurface);

					if (weakSurf != IMPACT_FLESH)
						playSurfaceImpact(weakSurf, surfaceFxCtx, false);

					return HIT_RESULT::NONE;
				}

				// Resistances and weaknesses. After the gate above, which compares the
				// raw hit; a resisted hit still does at least 1.
				if (damage > 0 && entities[i].hasComponent<BehaviorComponent>())
				{
					const auto& bc = entities[i].getComponent<BehaviorComponent>();
					const float scale = bc.behavior ? bc.behavior->damageScale(type) : 1.0f;

					if (scale != 1.0f)
					{
						const unsigned int raw = damage;
						damage = scale <= 0.0f ? 0u
							: (std::max)(1u, static_cast<unsigned int>(static_cast<float>(damage) * scale + 0.5f));

						if (GoreManager::Get() && GoreManager::Get()->debugLog)
							spdlog::info("damage: '{}' {} {} x{:.2f} -> {}", desc.name, damageTypeName(type), raw, scale, damage);
					}
				}

				// Was it lethally damaged before this hit? (update() may not have
				// flipped isAlive yet — mirror its health rule so same-frame
				// follow-up hits on a dying entity don't double-report the kill)
				bool pendingDead = !dcomp.invulnerable && !dcomp.buddha &&
					(dcomp.threshold - dcomp.damageReceived) <= 0;

				dcomp.damageReceived += damage;
				dcomp.lastReceivedType = type;
				if (!blocked)
					dcomp.receivedDamage = true;

				// The burst - what gibbing is judged on. A new hit (or the first
				// pellet of a new volley) starts it over; later pellets of the same
				// volley add to it. After the minimum-damage gate, so a refused hit
				// neither counts nor resets it.
				{
					const unsigned int burst = (g_volleyDepth > 0) ? g_volleyBurstId : issueBurstId();

					if (dcomp.burstId != burst)
					{
						dcomp.burstId        = burst;
						dcomp.burstDamage    = 0.0f;
						dcomp.burstExplosive = false;
					}

					dcomp.burstDamage += static_cast<float>(damage);
					if (ctx.explosive)
						dcomp.burstExplosive = true;
				}

				// Latched for the death ragdoll, which is started a step or two
				// from now by the behaviour's handleDeath(). A hit on a body that
				// is dead but not yet limp ADDS its weight to the latch, so every
				// pellet of a point-blank shotgun blast throws the body, not just
				// the last one.
				if (ctx.valid)
				{
					const bool awaitingRagdoll = (!desc.isAlive || pendingDead) &&
						!WorldManager::Get()->ragdollSystem()->isRagdoll(desc.id);

					dcomp.lastHitAmount = (awaitingRagdoll && dcomp.lastHit.valid)
						? dcomp.lastHitAmount + static_cast<float>(damage)
						: static_cast<float>(damage);
					dcomp.lastHit = ctx;
				}

				// Latched, never cleared here — the behaviour layer consumes it
				// with didReceiveExplosive(). Set after the minimum-damage gate
				// so a refused hit cannot set off anything.
				if (ctx.explosive)
					dcomp.receivedExplosive = true;

				// Drowning has no wound. Recorded like any hit (so god/buddha,
				// death and the hurt latch all behave), but none of the
				// gore/fracture/debris theatre below may run: the player is
				// flesh, and every tick would spray blood from their bounding box
				// underwater. deathResolved stays false so the death is ordinary.
				if (type == DAMAGE_TYPE::DROWN || blocked)
				{
					if (!desc.isAlive || pendingDead)
						return HIT_RESULT::NONE;

					const bool drownKills = !dcomp.invulnerable && !dcomp.buddha &&
						(dcomp.threshold - dcomp.damageReceived) <= 0;

					return drownKills ? HIT_RESULT::KILL : HIT_RESULT::HIT;
				}

				// Flesh bleeds; a crate or barrel throws debris instead. Resolved
				// once here so the corpse and alive branches agree.
				const IMPACT_SURFACE impactSurf =
					resolveImpactSurface(entities[i], dcomp.impactSurface);
				const bool fleshy = (impactSurf == IMPACT_FLESH);

				// Bodies that come apart into their OWN pieces (a skeleton's bones)
				// rather than meat. Same one-burst bar as a gib, any surface type.
				GoreManager* const shatterGore =
					shattersIntoParts(entities[i]) ? GoreManager::Get() : nullptr;
				const bool shatters = shatterGore && shatterGore->goreLevel >= 2 &&
					!dcomp.gibbed && dcomp.burstDamage >= shatterGore->gibDamageFor(dcomp);

				if (!desc.isAlive || pendingDead)
				{
					// A fractured prop no longer exists — its entity is already queued
					// for removal and its shards are in the air. Anything still
					// landing on it this frame gets no further theatre.
					if (dcomp.fractured)
						return HIT_RESULT::NONE;

					// A corpse broken apart by one big enough burst. Before the
					// ragdoll push below: waking a frozen body unbakes it, for an
					// entity that is removed this same frame.
					if (shatters && shatterGore->shatter(entities[i], ctx, dcomp.burstRatio()))
					{
						dcomp.gibbed = true;
						return HIT_RESULT::NONE;
					}

					// Corpse. It gibs only when ONE burst is big enough - a rocket, a
					// sniper round, or the rest of the shotgun volley that just killed
					// it (later pellets of the same volley land here, still counting
					// towards the same burst). Emptying an SMG into a body only
					// wounds it: summing every round was what let any weapon gib.
					GoreManager* gore = GoreManager::Get();
					const bool gibs = fleshy && gore && !dcomp.gibbed &&
						dcomp.burstDamage >= gore->gibDamageFor(dcomp);

					// A limp body is pushed by what hits it; a frozen one is woken
					// to take the hit. NOT for a body that is about to come apart (or
					// already has): waking a frozen corpse unbakes it, building a
					// fresh articulation for an entity removed this same frame.
					if (ctx.valid && !gibs && !dcomp.gibbed)
						WorldManager::Get()->ragdollSystem()->applyHit(
							desc.id, ragdollHitFromDamage(ctx, static_cast<float>(damage)));

					if (fleshy && gore && !dcomp.gibbed)
					{
						if (gore->debugLog)
						{
							irr::core::vector3df root;
							const bool ragdoll = WorldManager::Get()->ragdollSystem()->rootPosition(desc.id, root);

							spdlog::info("gore: corpse '{}' burst {:.0f}{} / gib {:.0f} -> {}{}",
								desc.name, dcomp.burstDamage, dcomp.burstExplosive ? " (blast)" : "",
								gore->gibDamageFor(dcomp), gibs ? "GIB" : "wound",
								ragdoll ? fmt::format(" at pelvis ({:.2f}, {:.2f}, {:.2f})", root.X, root.Y, root.Z)
								        : std::string());
						}

						if (gibs)
						{
							dcomp.gibbed = true;
							gore->gib(entities[i], ctx, dcomp.burstRatio());
						}
						else
						{
							gore->wound(entities[i], ctx, damage);
						}
					}
					else if (!fleshy)
					{
						// A non-fracturing prop that keeps eating fire after it "died"
						// — pockmark it, don't bleed it.
						playSurfaceImpact(impactSurf, surfaceFxCtx, false);
					}

					return HIT_RESULT::NONE; // no hitmarker for a corpse
				}

				bool willDie = !dcomp.invulnerable && !dcomp.buddha &&
					(dcomp.threshold - dcomp.damageReceived) <= 0;

				// Fracture wins over the gore ladder: a crate should not bleed.
				// fracture() returns false when it cannot take this entity apart
				// (skinned mesh, no node, degenerate bounds), and the gore path
				// below then runs as normal — a mis-flagged NPC still dies
				// properly instead of dying silently.
				if (willDie && dcomp.fractureOnDeath && !dcomp.fractured && FractureManager::Get())
				{
					if (FractureManager::Get()->fracture(entities[i], ctx))
					{
						dcomp.fractured     = true;
						dcomp.deathResolved = true;

						return HIT_RESULT::KILL;
					}
				}

				// The killing blow was big enough to break it apart: no death
				// animation, no ragdoll, the pieces fly. gibbed tells handleDeath.
				if (willDie && shatters && shatterGore->shatter(entities[i], ctx, dcomp.burstRatio()))
				{
					dcomp.gibbed        = true;
					dcomp.deathResolved = true;
					return HIT_RESULT::KILL;
				}

				if (fleshy && GoreManager::Get())
				{
					if (willDie)
					{
						GoreManager* gore = GoreManager::Get();
						const GORE_TIER tier = gore->tierFor(dcomp);

						dcomp.deathResolved = true;

						if (gore->debugLog)
						{
							static const char* const k_tierNames[] = { "HIT", "DEATH", "MESSY", "GIB" };
							spdlog::info("gore: kill '{}' {} burst {:.0f}{} / gib {:.0f} -> {}",
								desc.name, damageTypeName(type), dcomp.burstDamage, dcomp.burstExplosive ? " (blast)" : "",
								gore->gibDamageFor(dcomp), k_tierNames[tier]);
						}

						// TIER_GIB means the body is removed outright, so the behavior
						// layer must not also play a death animation over the top.
						if (gore->kill(entities[i], ctx, tier, dcomp.burstRatio()) == TIER_GIB)
							dcomp.gibbed = true;
					}
					else
					{
						GoreManager::Get()->wound(entities[i], ctx, damage);
					}
				}
				else if (!fleshy)
				{
					// Non-flesh and either not flagged to fracture, or fracture()
					// declined (skinned mesh, no node, degenerate bounds). Either
					// way: debris, not blood. A killing blow reads heavier.
					if (willDie)
						dcomp.deathResolved = true;

					playSurfaceImpact(impactSurf, surfaceFxCtx, willDie);
				}

				return willDie ? HIT_RESULT::KILL : HIT_RESULT::HIT;
			}
			return HIT_RESULT::NONE;
		}
	}
	return HIT_RESULT::NONE;
}

void GameplaySystem::healEntity(entityid id, unsigned int heal)
{
	auto& entities = getEntities();
	for (auto i = 0U; i < entities.size(); i++)
	{
		if (entities[i].getComponent<DescriptorComponent>().id == id)
		{
			if (entities[i].hasComponent<DamageReceiverComponent>())
			{
				auto& dcomp = entities[i].getComponent<DamageReceiverComponent>();

				dcomp.damageReceived -= heal;

				if (dcomp.damageReceived < 0)
				{
					dcomp.damageReceived = 0;
				}

				return;
			}
		}
	}
}

void GameplaySystem::setInvulnerable(entityid id, bool set)
{
	auto& entities = getEntities();
	for (auto i = 0U; i < entities.size(); i++)
	{
		if (entities[i].getComponent<DescriptorComponent>().id == id)
		{
			entities[i].getComponent<DamageReceiverComponent>().invulnerable = set;
			
			return;
		}
	}
}

void GameplaySystem::setBuddha(entityid id, bool set)
{
	auto& entities = getEntities();
	for (auto i = 0U; i < entities.size(); i++)
	{
		if (entities[i].getComponent<DescriptorComponent>().id == id)
		{
			entities[i].getComponent<DamageReceiverComponent>().buddha = set;
			
			return;
		}
	}
}

void GameplaySystem::interact(entityid receiver)
{
	auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(receiver);

	if (entity.isValid()) 
	{
		if (entity.hasComponent<InteractionComponent>()) 
		{
			entity.getComponent<InteractionComponent>().interact = true;
		}
	}
}