#pragma once

#include <soloud.h>
#include <soloud_filter.h>

// A feedback echo for the world bus's reverb chain -- the cave slapback and the
// metal-vent flutter that Freeverb alone cannot produce.
//
// Written in place of SoLoud::EchoFilter, which cannot be driven live:
//   - It sizes its delay buffer from whatever DELAY holds on its FIRST mix
//     call, and clamps every later DELAY to that length. The first mix runs on
//     the audio thread at some unknowable point after play(), so a preset
//     applied right after starting the bus races it and can lock the echo to a
//     short buffer for the rest of the session.
//   - It lays the channels out in the buffer at a stride of the CURRENT delay
//     length, so any DELAY change reshuffles one channel's history into the
//     other's.
//   - initParams() starts WET at 1, so it comes up fully wet.
//
// This one allocates for k_maxDelaySeconds up front, uses a fixed channel
// stride, starts dry, and CLEARS its history whenever the delay length changes.
// The clear is silent only while WET is 0 -- SoundEngine dips the echo out,
// changes the delay, then brings it back in, and never slides DELAY directly.
class RoomEchoFilter : public SoLoud::Filter
{
public:
	enum PARAM
	{
		WET = 0,   // 0..1   mix of the echo into the output
		DELAY,     // secs   repeat spacing, clamped to (0, k_maxDelaySeconds]
		DECAY,     // 0..<1  feedback per repeat
		FILTER     // 0..<1  one-pole lowpass on the repeats (0 = bright)
	};

	static constexpr float k_maxDelaySeconds = 1.0f;

	int getParamCount() override;
	const char* getParamName(unsigned int aParamIndex) override;
	unsigned int getParamType(unsigned int aParamIndex) override;
	float getParamMax(unsigned int aParamIndex) override;
	float getParamMin(unsigned int aParamIndex) override;

	SoLoud::FilterInstance* createInstance() override;
};

class RoomEchoFilterInstance : public SoLoud::FilterInstance
{
public:
	RoomEchoFilterInstance();
	~RoomEchoFilterInstance() override;

	void filter(float* aBuffer, unsigned int aSamples, unsigned int aChannels,
		float aSamplerate, SoLoud::time aTime) override;

private:
	float*       m_buffer    = nullptr;
	unsigned int m_maxLength = 0;   // per channel, in samples
	unsigned int m_channels  = 0;
	unsigned int m_length    = 0;   // current delay, in samples
	unsigned int m_offset    = 0;
};
