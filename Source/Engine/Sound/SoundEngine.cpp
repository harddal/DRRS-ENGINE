#include "Engine/Sound/SoundEngine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <random>
#include <spdlog/spdlog.h>

// --- SoundHandle ---

void SoundHandle::setPosition(float x, float y, float z)
{
	if (m_handle && m_engine)
		m_engine->setVoicePosition(m_handle, irr::core::vector3df(x, y, z));
}

void SoundHandle::setRange(float minDist, float maxDist, int falloff, float rolloff)
{
	if (m_handle && m_engine)
		m_engine->setVoice3dRange(m_handle, minDist, maxDist, falloff, rolloff);
}

void SoundHandle::stop()
{
	if (m_handle && m_engine)
		m_engine->soloud().stop(m_handle);
	m_handle = 0;
}

void SoundHandle::setPaused(bool paused)
{
	if (m_handle && m_engine)
		m_engine->soloud().setPause(m_handle, paused);
}

// --- SoundEngine ---

SoundEngine::SoundEngine()
{
	// 512-sample buffer (~11.6ms @ 44100Hz) keeps audio-onset jitter tight enough
	// that rapid-fire sounds at 250ms intervals stay perceptually in sync.
	// The default 2048-sample buffer (~46ms) produces audible timing drift at that rate.
	SoLoud::result result = m_soloud.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::XAUDIO2, 44100, 512);
	if (result != SoLoud::SO_NO_ERROR)
	{
		spdlog::warn("SoLoud: XAudio2 init failed ({}), falling back to auto-detect", m_soloud.getErrorString(result));
		result = m_soloud.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::AUTO, 44100, 512);
	}
	if (result != SoLoud::SO_NO_ERROR)
		spdlog::error("SoLoud: init failed: {}", m_soloud.getErrorString(result));
	else
		spdlog::info("SoLoud {}", SOLOUD_VERSION);

	// Default ceiling is 16 — far too low for a scene with rapid-fire weapons,
	// 3D shell bounces, and ambient sounds all stacking simultaneously.
	m_soloud.setMaxActiveVoiceCount(64);

	// Underwater muffle, installed once and left in place. Wet starts at 0, so
	// the filter is inaudible until setUnderwater() fades it in — see the header
	// for why it is never attached/detached per submersion. The dry path still
	// pays the biquad's cost every frame, which at 44.1kHz stereo is noise.
	m_underwaterFilter.setParams(SoLoud::BiquadResonantFilter::LOWPASS,
		m_underwaterCutoff, m_underwaterResonance);
	m_soloud.setGlobalFilter(k_underwaterSlot, &m_underwaterFilter);
	m_soloud.setFilterParameter(0, k_underwaterSlot,
		SoLoud::BiquadResonantFilter::WET, 0.0f);

	// World bus reverb chain. Attached to the Bus SOURCE exactly once, here:
	// Soloud::play() builds fresh filter instances from these on every
	// (re)start, so startBuses() never needs to touch them again. Calling
	// Bus::setFilter() after a stopAll() would be worse than unnecessary -- it
	// deletes filters out of the bus's cached mInstance, which stopAll() has
	// already freed.
	// Q 0.707 (Butterworth): a clean rolloff with no resonant bump, so a low
	// cutoff reads as "absorbent room" rather than "filter sweep".
	m_lowpassFilter.setParams(SoLoud::BiquadResonantFilter::LOWPASS, 20000.0f, 0.707f);
	m_highpassFilter.setParams(SoLoud::BiquadResonantFilter::HIGHPASS, 20.0f, 0.707f);

	m_worldBus.setFilter(k_echoSlot,    &m_echoFilter);
	m_worldBus.setFilter(k_reverbSlot,  &m_reverbFilter);
	m_worldBus.setFilter(k_lowpassSlot, &m_lowpassFilter);
	m_worldBus.setFilter(k_highpassSlot, &m_highpassFilter);
	startBuses();
}

SoundEngine::~SoundEngine()
{
	// Clear the slot while m_underwaterFilter is still alive: ~Soloud deletes the
	// filter INSTANCE, and the instance holds a raw parent pointer back into this
	// object. Doing it here keeps the teardown independent of member order.
	m_soloud.setGlobalFilter(k_underwaterSlot, nullptr);

	// deinit() stops every voice -- the world bus included, and with it the echo
	// and reverb instances that point back at m_echoFilter / m_reverbFilter --
	// while those members are still alive. Keep it in the destructor body.
	m_soloud.deinit();
}

// --- Buses ---

void SoundEngine::startBuses()
{
	// Started PAUSED so the reverb target is applied before the first mix: until
	// a param is set, the Freeverb model runs its own defaults, which are fully
	// wet.
	m_worldBusHandle = m_soloud.play(m_worldBus, 1.0f, 0.0f, true);
	if (!m_soloud.isValidVoiceHandle(m_worldBusHandle))
	{
		spdlog::error("SoundEngine: world bus failed to start -- world sounds will play dry");
		m_worldBusHandle = 0;
		return;
	}

	// BusInstance already flags itself PROTECTED; stated here because the voice
	// ceiling culling the bus would silence every world sound at once.
	m_soloud.setProtectVoice(m_worldBusHandle, true);

	// Full-scale on both sides. At the default centre pan SoLoud's
	// constant-power law puts the bus at 0.707 per channel, ON TOP of the same
	// 0.707 each child voice already got going into the bus -- every world sound
	// came out 3 dB quieter than it did straight into the master.
	m_soloud.setPanAbsolute(m_worldBusHandle, 1.0f, 1.0f);

	applyReverb(m_reverbNow);
	m_soloud.setPause(m_worldBusHandle, false);
}

// World voices go in through Bus::play / Bus::play3d, NEVER through
// Soloud::play(..., busHandle). The Bus only mixes its children once it has
// cached its own voice handle (Bus::mChannelHandle), and only Bus::play* fill
// that cache -- BusInstance::getAudio() outputs silence while it is 0. Passing
// the handle to Soloud::play directly left the cache empty and the whole world
// bus silent.

bool SoundEngine::ensureWorldBus()
{
	// Self-heal: anything that reaches soloud().stopAll() directly kills the bus
	// with no restart. The Bus object would still hand out its stale cached
	// handle, and every world sound would be mixed into a voice that no longer
	// exists -- i.e. silence.
	if (!m_soloud.isValidVoiceHandle(m_worldBusHandle))
	{
		spdlog::warn("SoundEngine: world bus was stopped externally -- restarting it");
		startBuses();
	}
	return m_worldBusHandle != 0;
}

SoLoud::handle SoundEngine::playOnBus(SoLoud::AudioSource& source, SoundBus bus, float volume, bool paused)
{
	if (bus == SoundBus::World && ensureWorldBus())
		return m_worldBus.play(source, volume, 0.0f, paused);

	// Interface, or the world bus failed to start: straight into the master.
	return m_soloud.play(source, volume, 0.0f, paused);
}

SoLoud::handle SoundEngine::play3dOnBus(SoLoud::AudioSource& source, const irr::core::vector3df& pos, SoundBus bus, float volume, bool paused)
{
	// Z negated: Irrlicht is left-handed, SoLoud right-handed.
	if (bus == SoundBus::World && ensureWorldBus())
		return m_worldBus.play3d(source, pos.X, pos.Y, -pos.Z,
			0.f, 0.f, 0.f,   // velocity
			volume, paused);

	return m_soloud.play3d(source, pos.X, pos.Y, -pos.Z,
		0.f, 0.f, 0.f,
		volume, paused);
}

SoLoud::handle SoundEngine::playRaw(SoLoud::AudioSource& source, SoundBus bus)
{
	return playOnBus(source, bus, -1.0f, false);
}

// --- Environmental reverb ---

ReverbParams ReverbParams::clamped() const
{
	auto c = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };

	ReverbParams r;
	r.roomSize   = c(roomSize,   0.0f,  1.0f);
	r.damp       = c(damp,       0.0f,  1.0f);
	r.width      = c(width,      0.0f,  1.0f);
	// Capped below 1: the bus gain that holds the dry signal at unity is
	// 0.5 / (1 - wet), which blows up as wet approaches 1.
	r.wet        = c(wet,        0.0f,  0.9f);
	r.echoWet    = c(echoWet,    0.0f,  1.0f);
	r.echoDelay  = c(echoDelay,  0.002f, RoomEchoFilter::k_maxDelaySeconds);
	r.echoDecay  = c(echoDecay,  0.0f,  0.95f);   // 1.0 would never die away
	r.echoFilter = c(echoFilter, 0.0f,  0.95f);
	r.lowpassHz  = c(lowpassHz,  200.0f, 20000.0f);
	r.highpassHz = c(highpassHz, 20.0f,  2000.0f);
	return r;
}

bool ReverbParams::operator==(const ReverbParams& o) const
{
	return roomSize == o.roomSize && damp == o.damp && width == o.width && wet == o.wet
		&& echoWet == o.echoWet && echoDelay == o.echoDelay
		&& echoDecay == o.echoDecay && echoFilter == o.echoFilter
		&& lowpassHz == o.lowpassHz && highpassHz == o.highpassHz;
}

void SoundEngine::applyReverb(const ReverbParams& p)
{
	if (!m_worldBusHandle)
		return;

	const SoLoud::handle h = m_worldBusHandle;

	m_soloud.setFilterParameter(h, k_reverbSlot, SoLoud::FreeverbFilter::FREEZE,   0.0f);
	m_soloud.setFilterParameter(h, k_reverbSlot, SoLoud::FreeverbFilter::ROOMSIZE, p.roomSize);
	m_soloud.setFilterParameter(h, k_reverbSlot, SoLoud::FreeverbFilter::DAMP,     p.damp);
	m_soloud.setFilterParameter(h, k_reverbSlot, SoLoud::FreeverbFilter::WIDTH,    p.width);
	m_soloud.setFilterParameter(h, k_reverbSlot, SoLoud::FreeverbFilter::WET,      p.wet);

	m_soloud.setFilterParameter(h, k_echoSlot, RoomEchoFilter::WET,    p.echoWet);
	m_soloud.setFilterParameter(h, k_echoSlot, RoomEchoFilter::DELAY,  p.echoDelay);
	m_soloud.setFilterParameter(h, k_echoSlot, RoomEchoFilter::DECAY,  p.echoDecay);
	m_soloud.setFilterParameter(h, k_echoSlot, RoomEchoFilter::FILTER, p.echoFilter);

	// Bypassed (WET 0) near the top of the band rather than asked to filter at
	// 20 kHz. The switch happens at 19 kHz, where a Butterworth lowpass is
	// already inaudible, so crossing it mid-morph does not click. The filter
	// keeps running while bypassed, so its state is continuous either way.
	m_soloud.setFilterParameter(h, k_lowpassSlot, SoLoud::BiquadResonantFilter::FREQUENCY, p.lowpassHz);
	m_soloud.setFilterParameter(h, k_lowpassSlot, SoLoud::BiquadResonantFilter::WET,
		p.lowpassHz < 19000.0f ? 1.0f : 0.0f);

	// Same bypass trick at the bottom of the band: a 25 Hz highpass is inaudible.
	m_soloud.setFilterParameter(h, k_highpassSlot, SoLoud::BiquadResonantFilter::FREQUENCY, p.highpassHz);
	m_soloud.setFilterParameter(h, k_highpassSlot, SoLoud::BiquadResonantFilter::WET,
		p.highpassHz > 25.0f ? 1.0f : 0.0f);

	// SoLoud's Freeverb is not transparent when dry: it outputs
	// dry * (1 - WET) * 2 (gScaledry), so at WET 0 the whole world bus is +6 dB
	// and every wet setting also pulls the direct sound down. Scale the bus so
	// the dry path is always exactly unity and WET only ADDS the room.
	// SoLoud ramps voice volume across the mix buffer, so per-frame changes
	// during a morph do not zipper.
	m_soloud.setVolume(h, 0.5f / (1.0f - p.wet));
}

void SoundEngine::setReverb(const std::string& name, const ReverbParams& params, float fadeSeconds)
{
	const ReverbParams target = params.clamped();

	// Edge guard. Restarting the morph every frame would pin it at its start.
	// An INSTANT request for the target already being morphed to still goes
	// through: scene teardown's clearReverb(0) must land dry, not leave a
	// half-finished fade toward dry running into the next scene.
	const bool snapMorph = fadeSeconds <= 0.0f && m_reverbMorphing;
	if (name == m_reverbName && target == m_reverbTarget && !snapMorph)
		return;

	m_reverbName   = name;
	m_reverbTarget = target;

	if (fadeSeconds <= 0.0f || !m_worldBusHandle)
	{
		m_reverbNow      = target;
		m_reverbMorphing = false;
		m_echoPhase      = EchoPhase::Done;
		applyReverb(m_reverbNow);
		return;
	}

	// Retargeting mid-morph starts from wherever the filters are NOW.
	constexpr float eps = 1e-4f;

	m_echoPhase = EchoPhase::Morph;
	if (target.echoDelay != m_reverbNow.echoDelay && target.echoWet > eps)
	{
		if (m_reverbNow.echoWet <= eps)
		{
			// Echo is already silent: RoomEchoFilter clears its history on the
			// length change, which is inaudible at WET 0. Swap now, then morph
			// the wet up from 0.
			m_reverbNow.echoDelay  = target.echoDelay;
			m_reverbNow.echoDecay  = target.echoDecay;
			m_reverbNow.echoFilter = target.echoFilter;
		}
		else
		{
			// Audible echo at the wrong delay: dip it out over the first half,
			// swap the delay at silence, bring it back over the second half.
			m_echoPhase        = EchoPhase::Dip;
			m_echoWetFrom      = m_reverbNow.echoWet;
			m_echoPhaseLen     = fadeSeconds * 0.5f;
			m_echoPhaseElapsed = 0.0f;
		}
	}
	// Otherwise the delays match, or the echo is fading OUT -- in which case the
	// old delay is kept until the morph lands at WET 0 and snaps to the target.

	m_reverbFrom     = m_reverbNow;
	m_reverbFade     = fadeSeconds;
	m_reverbElapsed  = 0.0f;
	m_reverbMorphing = true;
	m_reverbLastTick = -1.0;   // the next updateReverb() starts the clock
}

void SoundEngine::clearReverb(float fadeSeconds)
{
	setReverb("dry", ReverbParams{}, fadeSeconds);
}

void SoundEngine::updateReverb()
{
	const double now = std::chrono::duration<double>(
		std::chrono::steady_clock::now().time_since_epoch()).count();

	if (!m_reverbMorphing)
	{
		m_reverbLastTick = now;
		return;
	}

	float dt = m_reverbLastTick < 0.0 ? 0.0f : (float)(now - m_reverbLastTick);
	m_reverbLastTick = now;

	// A load hitch should lengthen the fade, not skip it.
	if (dt > 0.1f) dt = 0.1f;

	auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
	// elapsed / length, saturated at 1. A zero-length phase is already complete.
	// (Hand-rolled rather than std::min: windows.h min/max macros, no NOMINMAX.)
	auto progress = [](float elapsed, float length) { return (length <= 0.0f || elapsed >= length) ? 1.0f : elapsed / length; };

	m_reverbElapsed += dt;
	const float a = progress(m_reverbElapsed, m_reverbFade);

	const ReverbParams& from   = m_reverbFrom;
	const ReverbParams& target = m_reverbTarget;
	ReverbParams&       cur    = m_reverbNow;

	cur.roomSize = lerp(from.roomSize, target.roomSize, a);
	cur.damp     = lerp(from.damp,     target.damp,     a);
	cur.width    = lerp(from.width,    target.width,    a);
	cur.wet      = lerp(from.wet,      target.wet,      a);
	// Cutoff morphs in LOG space: we hear pitch logarithmically, so a linear
	// 20000 -> 2000 sweep would spend almost the whole fade in the inaudible
	// top octave and then drop all at once.
	cur.lowpassHz  = std::exp(lerp(std::log(from.lowpassHz),  std::log(target.lowpassHz),  a));
	cur.highpassHz = std::exp(lerp(std::log(from.highpassHz), std::log(target.highpassHz), a));

	bool echoDone = true;
	switch (m_echoPhase)
	{
	case EchoPhase::Morph:
		cur.echoWet    = lerp(from.echoWet,    target.echoWet,    a);
		cur.echoDecay  = lerp(from.echoDecay,  target.echoDecay,  a);
		cur.echoFilter = lerp(from.echoFilter, target.echoFilter, a);
		echoDone = a >= 1.0f;
		break;

	case EchoPhase::Dip:
	{
		m_echoPhaseElapsed += dt;
		const float k = progress(m_echoPhaseElapsed, m_echoPhaseLen);
		cur.echoWet = lerp(m_echoWetFrom, 0.0f, k);
		if (k >= 1.0f)
		{
			// Silent now: swap the delay (the filter clears its history) and
			// take the rest of the target with it.
			cur.echoWet        = 0.0f;
			cur.echoDelay      = target.echoDelay;
			cur.echoDecay      = target.echoDecay;
			cur.echoFilter     = target.echoFilter;
			m_echoPhase        = EchoPhase::Rise;
			m_echoPhaseElapsed = 0.0f;
		}
		echoDone = false;
		break;
	}

	case EchoPhase::Rise:
	{
		m_echoPhaseElapsed += dt;
		const float k = progress(m_echoPhaseElapsed, m_echoPhaseLen);
		cur.echoWet = lerp(0.0f, target.echoWet, k);
		echoDone = k >= 1.0f;
		break;
	}

	case EchoPhase::Done:
		break;
	}

	if (a >= 1.0f && echoDone)
	{
		// Land exactly on the target. For an echo that faded OUT this is also
		// where its delay finally changes -- at WET 0, so silently.
		cur              = target;
		m_reverbMorphing = false;
		m_echoPhase      = EchoPhase::Done;
	}

	applyReverb(cur);
}

// --- Underwater muffle ---

void SoundEngine::setUnderwater(bool underwater, float fadeSeconds)
{
	// Edge-guarded here rather than at every call site: the per-frame driver in
	// SoundSystem pushes the current state unconditionally, and restarting the
	// fade every frame would freeze it at its start value.
	if (underwater == m_underwater)
		return;

	m_underwater = underwater;

	const float target = underwater ? 1.0f : 0.0f;

	// Voice handle 0 addresses the global filter slot rather than a voice.
	if (fadeSeconds <= 0.0f)
	{
		// Not just an optimisation: Fader divides by its duration, so a
		// zero-length fade lands on a division by zero for the sample that hits
		// the end time exactly. Hard-set instead.
		m_soloud.setFilterParameter(0, k_underwaterSlot,
			SoLoud::BiquadResonantFilter::WET, target);
	}
	else
	{
		m_soloud.fadeFilterParameter(0, k_underwaterSlot,
			SoLoud::BiquadResonantFilter::WET, target, fadeSeconds);
	}
}

void SoundEngine::setUnderwaterParams(float cutoffHz, float resonance)
{
	m_underwaterCutoff    = cutoffHz;
	m_underwaterResonance = resonance;

	m_soloud.setFilterParameter(0, k_underwaterSlot,
		SoLoud::BiquadResonantFilter::FREQUENCY, cutoffHz);
	m_soloud.setFilterParameter(0, k_underwaterSlot,
		SoLoud::BiquadResonantFilter::RESONANCE, resonance);
}

// --- Per-voice 3D range ---

void SoundEngine::setVoicePosition(SoLoud::handle h, const irr::core::vector3df& pos)
{
	// Z negated: Irrlicht is left-handed, SoLoud right-handed. Same flip
	// play3dOnBus() applies when the voice starts.
	if (h)
		m_soloud.set3dSourcePosition(h, pos.X, pos.Y, -pos.Z);
}

void SoundEngine::setVoice3dRange(SoLoud::handle h, float minDist, float maxDist, int falloff, float rolloff)
{
	if (!h) return;

	// No isValidVoiceHandle() guard on purpose. A finished voice is not an
	// error here -- emitters push their range every frame and a one-shot can end
	// between two of them -- and SoLoud's own per-voice setters already ignore a
	// stale handle (they match m3dData[ch].mHandle before writing). The validity
	// check would only add an audio-mutex lock per emitter per frame, contending
	// with the mixer thread for nothing.

	// SoLoud divides by minDist in every model but NO_ATTENUATION, so it can
	// never reach zero.
	if (!(minDist > 0.0f)) minDist = 0.01f;

	// "No far limit" -- the value loadOrGetSource() has always used for it.
	if (!(maxDist > minDist)) maxDist = 100000.0f;

	// A negative or zero factor would invert or flatten the curve.
	if (!(rolloff > 0.0f)) rolloff = 1.0f;

	if (falloff < 0 || falloff > int(SoLoud::AudioSource::EXPONENTIAL_DISTANCE))
		falloff = int(SoLoud::AudioSource::INVERSE_DISTANCE);

	m_soloud.set3dSourceMinMaxDistance(h, minDist, maxDist);
	m_soloud.set3dSourceAttenuation(h, (unsigned int)falloff, rolloff);
}

SoundSource* SoundEngine::loadOrGetSource(const char* file)
{
	auto it = m_sources.find(file);
	if (it != m_sources.end())
		return it->second.get();

	auto src = std::make_unique<SoundSource>();
	SoLoud::result result = src->wav.load(file);
	if (result != SoLoud::SO_NO_ERROR)
	{
		spdlog::warn("SoundEngine: failed to load '{}'", file);
		return nullptr;
	}

	// SoLoud defaults to NO_ATTENUATION and minDist=1. Set inverse distance rolloff
	// with a larger min distance so sounds stay at full volume within a reasonable
	// radius before falling off. Override per-source with setDefaultMinDistance().
	src->wav.set3dAttenuation(SoLoud::AudioSource::INVERSE_DISTANCE, 2.0f);
	src->wav.set3dMinMaxDistance(30.0f, 100000.0f);

	SoundSource* ptr = src.get();
	m_sources.emplace(file, std::move(src));
	return ptr;
}

SoundSource* SoundEngine::getSoundSource(const char* file, bool preload)
{
	auto it = m_sources.find(file);
	if (it != m_sources.end())
		return it->second.get();
	if (preload)
		return loadOrGetSource(file);
	return nullptr;
}

SoundSource* SoundEngine::addSoundSourceFromFile(const char* file, bool preload)
{
	return loadOrGetSource(file);
}

// Prunes finished per-source voices then stops the oldest if at the limit.
void SoundEngine::enforceVoiceLimit(SoundSource* source, int maxConcurrent)
{
	if (maxConcurrent <= 0) return;

	auto& voices = m_voicePool[source];
	voices.erase(
		std::remove_if(voices.begin(), voices.end(),
			[this](SoLoud::handle h) { return !m_soloud.isValidVoiceHandle(h); }),
		voices.end());

	while ((int)voices.size() >= maxConcurrent)
	{
		m_soloud.stop(voices.front());
		voices.erase(voices.begin());
	}
}

// Prunes finished group voices then stops the oldest if at the limit.
// Voices from different source files that share the same group name count together.
void SoundEngine::enforceGroupVoiceLimit(const char* group, int maxConcurrent)
{
	if (maxConcurrent <= 0) return;

	auto& voices = m_groupPool[group];
	voices.erase(
		std::remove_if(voices.begin(), voices.end(),
			[this](SoLoud::handle h) { return !m_soloud.isValidVoiceHandle(h); }),
		voices.end());

	while ((int)voices.size() >= maxConcurrent)
	{
		m_soloud.stop(voices.front());
		voices.erase(voices.begin());
	}
}

SoundHandle SoundEngine::play2D(const char* file, bool loop, int maxConcurrent, float volume, const char* poolGroup, bool startPaused, float playbackSpeed, SoundBus bus)
{
	SoundSource* src = loadOrGetSource(file);
	if (!src) return {};
	return play2D(src, loop, maxConcurrent, volume, poolGroup, startPaused, playbackSpeed, bus);
}

SoundHandle SoundEngine::playInterface2D(const char* file, bool loop, float volume)
{
	return play2D(file, loop, 0, volume, nullptr, false, 1.0f, SoundBus::Interface);
}

SoundHandle SoundEngine::play2D(SoundSource* source, bool loop, int maxConcurrent, float volume, const char* poolGroup, bool startPaused, float playbackSpeed, SoundBus bus)
{
	if (!source) return {};

	if (poolGroup)
		enforceGroupVoiceLimit(poolGroup, maxConcurrent);
	else
		enforceVoiceLimit(source, maxConcurrent);

	SoLoud::handle h = playOnBus(source->wav, bus, volume, startPaused);
	if (loop) m_soloud.setLooping(h, true);
	if (playbackSpeed != 1.0f) m_soloud.setRelativePlaySpeed(h, playbackSpeed);

	if (maxConcurrent > 0)
	{
		if (poolGroup)
			m_groupPool[poolGroup].push_back(h);
		else
			m_voicePool[source].push_back(h);
	}

	return SoundHandle(h, this);
}

SoundHandle SoundEngine::play3D(const char* file, irr::core::vector3df pos, bool loop, bool startPaused, bool track, int maxConcurrent, float volume, const char* poolGroup, float playbackSpeed, SoundBus bus)
{
	SoundSource* src = loadOrGetSource(file);
	if (!src) return {};
	return play3D(src, pos, loop, startPaused, track, maxConcurrent, volume, poolGroup, playbackSpeed, bus);
}

SoundHandle SoundEngine::play3D(SoundSource* source, irr::core::vector3df pos, bool loop, bool startPaused, bool track, int maxConcurrent, float volume, const char* poolGroup, float playbackSpeed, SoundBus bus)
{
	if (!source) return {};

	if (poolGroup)
		enforceGroupVoiceLimit(poolGroup, maxConcurrent);
	else
		enforceVoiceLimit(source, maxConcurrent);

	SoLoud::handle h = play3dOnBus(source->wav, pos, bus, volume, startPaused);
	if (loop) m_soloud.setLooping(h, true);
	if (playbackSpeed != 1.0f) m_soloud.setRelativePlaySpeed(h, playbackSpeed);

	if (maxConcurrent > 0)
	{
		if (poolGroup)
			m_groupPool[poolGroup].push_back(h);
		else
			m_voicePool[source].push_back(h);
	}

	return SoundHandle(h, this);
}

// --- Randomized variant playback ---

// Quiet existence probe — matches SoLoud's stdio loading, avoids the
// loadOrGetSource() warning while scanning for variants that may not exist.
static bool fileExists(const std::string& path)
{
	FILE* f = fopen(path.c_str(), "rb");
	if (!f) return false;
	fclose(f);
	return true;
}

SoundEngine::VariantSet& SoundEngine::getVariantSet(const char* basePath)
{
	auto it = m_variantSets.find(basePath);
	if (it != m_variantSets.end())
		return it->second;

	VariantSet set;

	// Contiguous scan: base1.wav, base2.wav, ... stop at the first gap
	for (int i = 1;; i++)
	{
		std::string candidate = std::string(basePath) + std::to_string(i) + ".wav";
		if (!fileExists(candidate))
			break;
		if (SoundSource* src = loadOrGetSource(candidate.c_str()))
			set.sources.push_back(src);
	}

	// No numbered variants — fall back to the plain un-numbered file
	if (set.sources.empty())
	{
		std::string plain = std::string(basePath) + ".wav";
		if (SoundSource* src = fileExists(plain) ? loadOrGetSource(plain.c_str()) : nullptr)
			set.sources.push_back(src);
		else
			spdlog::warn("SoundEngine: no variants or fallback found for '{}'", basePath);
	}
	else if (set.sources.size() > 1)
	{
		spdlog::info("SoundEngine: '{}' -> {} variants", basePath, set.sources.size());
	}

	return m_variantSets.emplace(basePath, std::move(set)).first->second;
}

SoundSource* SoundEngine::pickVariant(const char* basePath)
{
	VariantSet& set = getVariantSet(basePath);
	if (set.sources.empty())
		return nullptr;

	static std::mt19937 rng{ std::random_device{}() };
	int index = (int)(rng() % set.sources.size());

	// Re-roll once to make back-to-back repeats rare
	if ((int)set.sources.size() > 1 && index == set.lastIndex)
		index = (int)(rng() % set.sources.size());

	set.lastIndex = index;
	return set.sources[index];
}

float SoundEngine::jitteredSpeed(float pitchJitter)
{
	if (pitchJitter <= 0.0f)
		return 1.0f;
	static std::mt19937 rng{ std::random_device{}() };
	std::uniform_real_distribution<float> dist(-pitchJitter, pitchJitter);
	return 1.0f + dist(rng);
}

SoundHandle SoundEngine::playRandomized2D(const char* basePath, float pitchJitter, int maxConcurrent, float volume, const char* poolGroup)
{
	SoundSource* src = pickVariant(basePath);
	if (!src) return {};
	return play2D(src, false, maxConcurrent, volume, poolGroup, false, jitteredSpeed(pitchJitter));
}

SoundHandle SoundEngine::playRandomized3D(const char* basePath, irr::core::vector3df pos, float pitchJitter, int maxConcurrent, float volume, const char* poolGroup)
{
	SoundSource* src = pickVariant(basePath);
	if (!src) return {};
	return play3D(src, pos, false, false, true, maxConcurrent, volume, poolGroup, jitteredSpeed(pitchJitter));
}

void SoundEngine::setSoundVolume(float volume)
{
	m_soloud.setGlobalVolume(volume);
}

void SoundEngine::update3dAudio()
{
	m_soloud.update3dAudio();
}

void SoundEngine::setListenerPosition(float px, float py, float pz,
	float lookX, float lookY, float lookZ,
	float upX, float upY, float upZ)
{
	// Negate Z to convert from Irrlicht's left-handed coordinate system to SoLoud's
	// right-handed system. Applied consistently to listener and sources so relative
	// positions are correct and the derived right vector (cross(at,up)) points +X.
	m_soloud.set3dListenerParameters(px, py, -pz, lookX, lookY, -lookZ, upX, upY, -upZ);
}

void SoundEngine::stopAllVoices()
{
	m_soloud.stopAll();

	// Scene teardown. Without this, changing level while submerged brings the
	// next scene up muffled — the filter is global and outlives every voice.
	setUnderwater(false, 0.0f);

	// Same for the room: the next scene starts dry until a zone says otherwise.
	// Cleared BEFORE the restart so startBuses() applies dry, not the old room.
	clearReverb(0.0f);

	// stopAll() took the world bus with it.
	startBuses();
}

void SoundEngine::removeAllSoundSources()
{
	m_soloud.stopAll();
	startBuses();   // stopAll() took the world bus with it
	m_sources.clear();
	// These hold raw SoundSource* / voice handles into the sources we just freed
	m_variantSets.clear();
	m_voicePool.clear();
	m_groupPool.clear();
}
