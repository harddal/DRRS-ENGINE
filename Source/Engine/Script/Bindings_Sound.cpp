#include "Bindings.h"

#include "Engine/Engine.h"
#include "Engine/Sound/GeigerEffect.h"

static void AS_PlayEntitySound(int e, std::string sound)
{
		auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

		if (!entity.isValid())
		{
			return;
		}

		if (entity.hasComponent<SoundComponent>())
		{
			entity.getComponent<SoundComponent>().play(sound);
		}
}

static void AS_PlayEntitySoundByIndex(int e, int index)
{
    auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

    if (!entity.isValid()) return;
    if (!entity.hasComponent<SoundComponent>()) return;

    auto& sounds = entity.getComponent<SoundComponent>().sounds;
    if (index >= 0 && index < (int)sounds.size())
        sounds[index].play = true;
}

static void AS_PlaySoundAtPosition(irr::core::vector3df pos, std::string file)
{
	SoundManager::Get()->sound()->play3D(file.c_str(), pos);
}

static int AS_Play2D(std::string file, float volume, bool loop)
{
	return (int)SoundManager::Get()->sound()->play2D(file.c_str(), loop, 0, volume).handle();
}

// Dry: bypasses the world reverb. For scripted music, stingers and UI cues.
static int AS_PlayInterface2D(std::string file, float volume, bool loop)
{
	return (int)SoundManager::Get()->sound()->playInterface2D(file.c_str(), loop, volume).handle();
}

static int AS_Play3D(irr::core::vector3df pos, std::string file, float volume, bool loop)
{
	return (int)SoundManager::Get()->sound()->play3D(file.c_str(), pos, loop, false, true, 0, volume).handle();
}

static void AS_StopSound(int handle)
{
	SoundManager::Get()->sound()->stopHandle((SoLoud::handle)handle);
}

// Move a voice play3d() already started: what an emitter on a moving entity
// calls from update(). A finished or stopped handle is ignored, so a script does
// not have to track whether its one-shot is still running.
static void AS_SetSoundPosition(int handle, irr::core::vector3df pos)
{
	SoundManager::Get()->sound()->setVoicePosition((SoLoud::handle)handle, pos);
}

// This voice's distance falloff. Per voice, so two emitters playing one file can
// carry different radii -- see SoundEngine::setVoice3dRange.
static void AS_SetSoundRange(int handle, float minDist, float maxDist, int falloff, float rolloff)
{
	SoundManager::Get()->sound()->setVoice3dRange(
		(SoLoud::handle)handle, minDist, maxDist, falloff, rolloff);
}

static bool AS_IsSoundPlaying(int handle)
{
	if (!handle) return false;
	return SoundManager::Get()->sound()->soloud().isValidVoiceHandle((SoLoud::handle)handle);
}

// Per-frame Geiger strength accumulator (max across all radiation sources).
static float s_geigerAccum = 0.0f;

static void AS_GeigerSetEnabled(bool b)   { GeigerEffect::Get()->setEnabled(b); }
static void AS_GeigerSetStrength(float s) { GeigerEffect::Get()->setStrength(s); }
static void AS_GeigerSetGain(float g)     { GeigerEffect::Get()->setGain(g); }
static void AS_GeigerUpdate(float dt)     { GeigerEffect::Get()->update(dt); }

static void AS_ContributeGeigerStrength(float s)
{
#undef max
    s_geigerAccum = std::max(s_geigerAccum, s);
    GeigerEffect::Get()->setStrength(s_geigerAccum);
}

void ScriptBindings::ContributeGeigerStrength(float s)
{
#undef max
    AS_ContributeGeigerStrength(std::max(s, GeigerEffect::Get()->strength));
}

void ScriptBindings::ResetSoundAccumulators()
{
    s_geigerAccum = 0.0f;
    GeigerEffect::Get()->setStrength(0.0f);
}

void ScriptBindings::BeginSoundSession()
{
    s_geigerAccum = 0.0f;
    GeigerEffect::Get()->resetSession();
}

void ScriptBindings::RegisterSound(asIScriptEngine* engine)
{
	engine->SetDefaultNamespace("sound");
	{
		engine->RegisterGlobalFunction("void play(int entityId, string sound)", asFUNCTION(AS_PlayEntitySound), asCALL_CDECL);
		engine->RegisterGlobalFunction("void playIndex(int entityId, int index)", asFUNCTION(AS_PlayEntitySoundByIndex), asCALL_CDECL);
		engine->RegisterGlobalFunction("void playAt(vector3d position, string sound)", asFUNCTION(AS_PlaySoundAtPosition), asCALL_CDECL);
		engine->RegisterGlobalFunction("int play2d(string file, float volume = 1.0f, bool loop = false)", asFUNCTION(AS_Play2D), asCALL_CDECL);
		engine->RegisterGlobalFunction("int play2dInterface(string file, float volume = 1.0f, bool loop = false)", asFUNCTION(AS_PlayInterface2D), asCALL_CDECL);
		engine->RegisterGlobalFunction("int play3d(vector3d position, string file, float volume = 1.0f, bool loop = false)", asFUNCTION(AS_Play3D), asCALL_CDECL);
		engine->RegisterGlobalFunction("void stop(int handle)", asFUNCTION(AS_StopSound), asCALL_CDECL);

		// Live control of a voice started by play3d(). setPosition is what makes
		// an emitter follow its entity; setRange gives that emitter its own
		// radius instead of the engine default.
		//   falloff: 0 none, 1 inverse, 2 linear, 3 exponential
		//   maxDistance <= minDistance means no far limit
		engine->RegisterGlobalFunction("void setPosition(int handle, vector3d position)", asFUNCTION(AS_SetSoundPosition), asCALL_CDECL);
		engine->RegisterGlobalFunction("void setRange(int handle, float minDistance, float maxDistance, int falloff = 1, float rolloff = 2.0f)", asFUNCTION(AS_SetSoundRange), asCALL_CDECL);
		engine->RegisterGlobalFunction("bool isPlaying(int handle)", asFUNCTION(AS_IsSoundPlaying), asCALL_CDECL);

		engine->RegisterGlobalFunction("void setGeigerEnabled(bool enabled)", asFUNCTION(AS_GeigerSetEnabled), asCALL_CDECL);
		engine->RegisterGlobalFunction("void setGeigerStrength(float strength)", asFUNCTION(AS_GeigerSetStrength), asCALL_CDECL);
		engine->RegisterGlobalFunction("void setGeigerGain(float gain)", asFUNCTION(AS_GeigerSetGain), asCALL_CDECL);
		engine->RegisterGlobalFunction("void contributeGeigerStrength(float strength)", asFUNCTION(AS_ContributeGeigerStrength), asCALL_CDECL);
		engine->RegisterGlobalFunction("void updateGeiger(float dt)", asFUNCTION(AS_GeigerUpdate), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("");
}