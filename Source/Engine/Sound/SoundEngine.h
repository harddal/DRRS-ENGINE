#pragma once

#include <string>
#include <unordered_map>
#include <memory>

#include <soloud.h>
#include <soloud_wav.h>
#include <soloud_biquadresonantfilter.h>
#include <soloud_bus.h>
#include <soloud_freeverbfilter.h>

#include "Engine/Sound/RoomEchoFilter.h"

#include "irrlicht.h"

class SoundEngine;

// Which mix a voice plays into.
//   World     -- everything that exists in the level: all 3D sound, the player's
//                own weapons and footsteps. Runs through the reverb chain, so it
//                takes on the room the listener is standing in.
//   Interface -- menu music, narration, UI. Plays straight into the master mix
//                and stays dry in every room. (Still muffled underwater: that
//                filter is global, by design.)
enum class SoundBus { World, Interface };

// One reverb environment. Freeverb carries the room itself; the echo adds the
// discrete slapback of a cave or a pipe, and is silent whenever echoWet is 0.
struct ReverbParams
{
	float roomSize   = 0.5f;    // 0..1    tail length
	float damp       = 0.5f;    // 0..1    high = dull, absorbent surfaces
	float width      = 1.0f;    // 0..1    stereo spread of the tail
	float wet        = 0.0f;    // 0..0.9  reverb level ON TOP of an untouched dry signal
	float echoWet    = 0.0f;    // 0..1
	float echoDelay  = 0.25f;   // seconds, 0.002..RoomEchoFilter::k_maxDelaySeconds.
	                            // Below ~15 ms the repeats fuse into a pitched metallic ring.
	float echoDecay  = 0.5f;    // 0..0.95 feedback per repeat
	float echoFilter = 0.0f;    // 0..0.95 lowpass on the repeats
	// Lowpass on EVERYTHING in the room -- direct sound, echo and tail -- for
	// absorbent spaces. Freeverb's damp only darkens the tail; this muffles
	// the sound itself. 20000 = off (the filter is bypassed above ~19 kHz).
	float lowpassHz  = 20000.0f; // 200..20000
	// Highpass on everything, for hard, glassy spaces: strips the low warmth so
	// the bright tail and the echo ring dominate. 20 = off (bypassed below ~25 Hz).
	float highpassHz = 20.0f;    // 20..2000

	ReverbParams clamped() const;
	bool operator==(const ReverbParams& o) const;
	bool operator!=(const ReverbParams& o) const { return !(*this == o); }
};

// Wraps a SoLoud::Wav — drop-in for irrklang::ISoundSource*
class SoundSource
{
public:
	SoLoud::Wav wav;

	void setDefaultMinDistance(float dist) { wav.set3dMinMaxDistance(dist, 100000.0f); }
	void setDefaultVolume(float vol) { wav.setVolume(vol); }
	void drop() {}  // no-op: SoundEngine owns all sources
};

// Wraps a SoLoud voice handle — drop-in for irrklang::ISound*
// Supports pointer-like syntax: if (h), h->stop(), h->drop(), h = nullptr
class SoundHandle
{
	friend class SoundEngine;
public:
	SoundHandle() = default;
	SoundHandle(std::nullptr_t) {}
	SoundHandle& operator=(std::nullptr_t) { m_handle = 0; m_engine = nullptr; return *this; }

	explicit operator bool() const { return m_handle != 0; }
	SoundHandle* operator->() { return this; }

	void setPosition(float x, float y, float z);
	void setPosition(const irr::core::vector3df& pos) { setPosition(pos.X, pos.Y, pos.Z); }
	// This voice's own distance falloff -- see SoundEngine::setVoice3dRange.
	void setRange(float minDist, float maxDist, int falloff, float rolloff);
	void stop();
	void setPaused(bool paused);
	void drop() { m_handle = 0; m_engine = nullptr; }
	SoLoud::handle handle() const { return m_handle; }

private:
	SoundHandle(SoLoud::handle h, SoundEngine* engine) : m_handle(h), m_engine(engine) {}

	SoLoud::handle m_handle = 0;
	SoundEngine*   m_engine = nullptr;
};

// Drop-in replacement for irrklang::ISoundEngine*
class SoundEngine
{
public:
	SoundEngine();
	~SoundEngine();

	// 2D (non-positional) playback
	// maxConcurrent: max simultaneous voices (0 = unlimited). When the limit is hit the oldest voice
	//   is stopped before the new one starts.
	// volume: per-voice scale (default 1.0). Reduce when stacking to prevent SoLoud's additive mixer
	//   from clipping, e.g. 0.35f with maxConcurrent=3 keeps the sum near 1.0.
	// poolGroup: optional shared-pool name. Voices from different source files that share the same
	//   group count against one concurrent limit (e.g. fire1/2/3.wav treated as a single pool).
	// playbackSpeed: relative play speed (1.0 = normal). Doubles as a pitch shift — 1.05 is ~a
	//   semitone up. Use small scatter (±0.03–0.08) to de-machine-gun repeated samples.
	// bus: World by default -- see SoundBus. Only music/UI/narration pass Interface.
	SoundHandle play2D(const char*   file,   bool loop = false, int maxConcurrent = 0, float volume = -1.0f, const char* poolGroup = nullptr, bool startPaused = false, float playbackSpeed = 1.0f, SoundBus bus = SoundBus::World);
	SoundHandle play2D(SoundSource* source,  bool loop = false, int maxConcurrent = 0, float volume = -1.0f, const char* poolGroup = nullptr, bool startPaused = false, float playbackSpeed = 1.0f, SoundBus bus = SoundBus::World);

	// Dry, non-positional playback for music, narration and UI. Shorthand for
	// play2D(..., SoundBus::Interface) without spelling out every default.
	SoundHandle playInterface2D(const char* file, bool loop = false, float volume = -1.0f);

	// 3D (positional) playback — 'track' parameter accepted but ignored (always returns handle)
	SoundHandle play3D(const char*   file,   irr::core::vector3df pos, bool loop = false, bool startPaused = false, bool track = true, int maxConcurrent = 0, float volume = -1.0f, const char* poolGroup = nullptr, float playbackSpeed = 1.0f, SoundBus bus = SoundBus::World);
	SoundHandle play3D(SoundSource* source,  irr::core::vector3df pos, bool loop = false, bool startPaused = false, bool track = true, int maxConcurrent = 0, float volume = -1.0f, const char* poolGroup = nullptr, float playbackSpeed = 1.0f, SoundBus bus = SoundBus::World);

	// For audio sources that are not a SoundSource (GeigerEffect's synth).
	// Plays 2D into the given bus and returns the raw voice handle.
	SoLoud::handle playRaw(SoLoud::AudioSource& source, SoundBus bus = SoundBus::World);

	// Randomized variant playback. 'basePath' has NO extension: "…/pistol/fire" plays a random
	// one of fire1.wav..fireN.wav (contiguous scan from 1, discovered once and cached), falling
	// back to plain fire.wav when no numbered variants exist. The previous pick is re-rolled
	// once so back-to-back repeats are rare. pitchJitter scatters playback speed by ±jitter.
	SoundHandle playRandomized2D(const char* basePath, float pitchJitter = 0.05f, int maxConcurrent = 0, float volume = -1.0f, const char* poolGroup = nullptr);
	SoundHandle playRandomized3D(const char* basePath, irr::core::vector3df pos, float pitchJitter = 0.05f, int maxConcurrent = 0, float volume = -1.0f, const char* poolGroup = nullptr);

	// Source management — same file is only loaded once
	SoundSource* getSoundSource(const char* file, bool preload = false);
	SoundSource* addSoundSourceFromFile(const char* file, bool preload = true);

	// Master volume (0.0 - 1.0)
	void setSoundVolume(float volume);

	// Move a live 3D voice. The one place Irrlicht's left-handed Z is flipped
	// for SoLoud, so anything that moves a voice goes through here.
	void setVoicePosition(SoLoud::handle h, const irr::core::vector3df& pos);

	// --- Per-voice 3D range --------------------------------------------------
	// Distance falloff for ONE voice: full volume out to minDist, silent past
	// maxDist, curved between by the model and rolloff factor.
	//
	// Use this and not SoundSource::setDefaultMinDistance / set3dAttenuation.
	// Sources are cached by FILE and shared by every voice of that file, so a
	// source-level range is global: two emitters on the same .wav overwrite each
	// other's radius, and the last one to spawn wins for the whole level. A
	// voice's own 3D attributes are private to it.
	//
	// maxDist <= minDist is read as "no far limit". Safe to call every frame and
	// on a dead handle (SoLoud ignores a stale one). Takes effect at the next
	// update3dAudio(), like every other 3D attribute.
	//   falloff: SoLoud::AudioSource::ATTENUATION_MODELS
	//            0 none, 1 inverse, 2 linear, 3 exponential
	void setVoice3dRange(SoLoud::handle h, float minDist, float maxDist, int falloff, float rolloff);

	// Call once per frame after updating all 3D source positions
	void update3dAudio();

	// Set listener transform for 3D audio (call before update3dAudio each frame)
	void setListenerPosition(float px, float py, float pz,
		float lookX, float lookY, float lookZ,
		float upX = 0.f, float upY = 1.f, float upZ = 0.f);

	// velocity is ignored (SoLoud does not use it)
	void setListenerPosition(irr::core::vector3df pos, irr::core::vector3df look, irr::core::vector3df /*velocity*/, irr::core::vector3df up)
	{
		setListenerPosition(pos.X, pos.Y, pos.Z, look.X, look.Y, look.Z, up.X, up.Y, up.Z);
	}

	// --- Underwater muffle ---------------------------------------------------
	// A lowpass biquad occupies SoLoud's global (master) filter slot for the whole
	// life of the engine; submerging only fades its wet mix in. The filter is
	// never attached or detached at runtime -- setGlobalFilter() destroys and
	// rebuilds the filter instance, which pops audibly and has to be raced
	// against the mixer thread.
	//
	// Being global, this muffles EVERYTHING, 2D included: music, UI clicks and the
	// player's own weapon sounds go under with the 3D world. That is deliberate --
	// it is what submersion sounds like, and it is how Source-era games do it.
	void setUnderwater(bool underwater, float fadeSeconds = 0.25f);
	bool isUnderwater() const { return m_underwater; }

	// Tuning knobs, exposed for the 'snd_underwater' console command. cutoffHz is
	// the lowpass corner (lower = more muffled); resonance is the biquad Q, which
	// adds the slight bottled ring around the corner. Safe to call while
	// submerged -- the change is audible immediately.
	void setUnderwaterParams(float cutoffHz, float resonance);
	float underwaterCutoff()    const { return m_underwaterCutoff; }
	float underwaterResonance() const { return m_underwaterResonance; }

	// --- Environmental reverb ------------------------------------------------
	// Echo -> Freeverb on the world bus, installed once at startup and never
	// attached or detached (same rule as the underwater filter). Changing
	// environment MORPHS the parameters from wherever they are now to the new
	// preset -- one reverb, not two crossfaded ones: SoLoud filter slots run in
	// series, so two reverbs mid-crossfade would be reverb OF reverb.
	//
	// The morph is driven from updateReverb() on the main thread, NOT with
	// fadeFilterParameter(): FreeverbFilterInstance::filter() never calls
	// updateParams(), so a SoLoud fade on it never advances.
	//
	// Edge-guarded on (name, params): pushing the same preset every frame is
	// free. A changed name OR changed params retargets from the current value,
	// so live tuning takes effect without forcing anything.
	// fadeSeconds <= 0 applies the preset instantly.
	void setReverb(const std::string& name, const ReverbParams& params, float fadeSeconds);
	void clearReverb(float fadeSeconds = 0.0f);   // -> "dry"

	// Advances an in-progress morph. Call once per frame; measures real time
	// itself (audio should not slow down with the game's time scale).
	void updateReverb();

	const std::string&  reverbName()       const { return m_reverbName; }
	const ReverbParams& reverbTarget()     const { return m_reverbTarget; }
	const ReverbParams& reverbCurrent()    const { return m_reverbNow; }
	bool                isReverbMorphing() const { return m_reverbMorphing; }

	void stopHandle(SoLoud::handle h) { if (h) m_soloud.stop(h); }
	void stopAllVoices();   // stop all playing voices without unloading sources
	void removeAllSoundSources();
	void drop() {}  // compatibility shim — SoundManager::~SoundManager calls drop()

	SoLoud::Soloud& soloud() { return m_soloud; }

private:
	SoundSource* loadOrGetSource(const char* file);
	bool ensureWorldBus();   // restarts a bus killed by a raw stopAll(); false if it cannot start
	SoLoud::handle playOnBus(SoLoud::AudioSource& source, SoundBus bus, float volume, bool paused);
	SoLoud::handle play3dOnBus(SoLoud::AudioSource& source, const irr::core::vector3df& pos, SoundBus bus, float volume, bool paused);

	// (Re)starts the world bus. SoLoud's stopAll() stops the bus voice along with
	// everything else, so every stopAll() in this class is followed by this.
	void startBuses();
	void applyReverb(const ReverbParams& p);   // pushes every param to the live filters

	void enforceVoiceLimit(SoundSource* source, int maxConcurrent);
	void enforceGroupVoiceLimit(const char* group, int maxConcurrent);

	// Discovered numbered-variant sets, keyed by extensionless base path
	struct VariantSet
	{
		std::vector<SoundSource*> sources;
		int lastIndex = -1;   // avoid immediate repeats
	};
	VariantSet& getVariantSet(const char* basePath);
	SoundSource* pickVariant(const char* basePath);
	static float jitteredSpeed(float pitchJitter);

	// Global filter slot the underwater lowpass lives in. Slot 0 of 8
	// (FILTERS_PER_STREAM); the rest stay free for future master effects.
	static constexpr unsigned int k_underwaterSlot = 0;

	SoLoud::Soloud m_soloud;

	// Declared after m_soloud so it is destroyed FIRST -- but ~Soloud deletes the
	// filter INSTANCE, which holds a back-pointer to this parent. ~SoundEngine
	// therefore clears the slot explicitly before deinit(); do not rely on
	// member order here.
	SoLoud::BiquadResonantFilter m_underwaterFilter;
	bool  m_underwater          = false;
	float m_underwaterCutoff    = 800.0f;   // Hz
	float m_underwaterResonance = 2.0f;

	// World bus and its reverb chain. Declared after m_soloud, like m_sources:
	// ~Bus calls back into m_soloud, so these must be destroyed first. The
	// filter INSTANCES live inside the bus voice and hold pointers back to these
	// parents, so ~SoundEngine stops every voice before deinit().
	static constexpr unsigned int k_echoSlot    = 0;   // world-bus filter slots:
	static constexpr unsigned int k_reverbSlot  = 1;   // the echo feeds the reverb,
	static constexpr unsigned int k_lowpassSlot  = 2;   // the lowpass muffles both,
	static constexpr unsigned int k_highpassSlot = 3;   // the highpass thins both
	SoLoud::Bus            m_worldBus;
	SoLoud::handle         m_worldBusHandle = 0;
	RoomEchoFilter         m_echoFilter;
	SoLoud::FreeverbFilter m_reverbFilter;
	SoLoud::BiquadResonantFilter m_lowpassFilter;
	SoLoud::BiquadResonantFilter m_highpassFilter;

	// Morph state. The echo cannot slide its DELAY (RoomEchoFilter clears its
	// history on a length change), so a delay change runs DIP -> swap -> RISE
	// while the reverb params morph linearly underneath.
	enum class EchoPhase { Morph, Dip, Rise, Done };
	std::string  m_reverbName       = "dry";
	ReverbParams m_reverbFrom, m_reverbTarget, m_reverbNow;
	float        m_reverbFade       = 0.0f;   // seconds
	float        m_reverbElapsed    = 0.0f;
	bool         m_reverbMorphing   = false;
	EchoPhase    m_echoPhase        = EchoPhase::Done;
	float        m_echoPhaseLen     = 0.0f;
	float        m_echoPhaseElapsed = 0.0f;
	float        m_echoWetFrom      = 0.0f;
	double       m_reverbLastTick   = -1.0;   // steady_clock seconds; < 0 = not ticking yet

	std::unordered_map<std::string, std::unique_ptr<SoundSource>> m_sources;
	std::unordered_map<SoundSource*, std::vector<SoLoud::handle>>  m_voicePool;
	std::unordered_map<std::string,  std::vector<SoLoud::handle>>  m_groupPool;
	std::unordered_map<std::string,  VariantSet>                   m_variantSets;
};
