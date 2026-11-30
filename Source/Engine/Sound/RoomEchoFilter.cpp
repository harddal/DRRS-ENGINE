#include "Engine/Sound/RoomEchoFilter.h"

#include <cmath>
#include <cstring>

// --- RoomEchoFilter ---

int RoomEchoFilter::getParamCount()
{
	return 4;
}

const char* RoomEchoFilter::getParamName(unsigned int aParamIndex)
{
	static const char* names[4] = { "Wet", "Delay", "Decay", "Filter" };
	return aParamIndex < 4 ? names[aParamIndex] : nullptr;
}

unsigned int RoomEchoFilter::getParamType(unsigned int /*aParamIndex*/)
{
	return FLOAT_PARAM;
}

float RoomEchoFilter::getParamMax(unsigned int aParamIndex)
{
	return aParamIndex == DELAY ? k_maxDelaySeconds : 1.0f;
}

float RoomEchoFilter::getParamMin(unsigned int /*aParamIndex*/)
{
	return 0.0f;
}

SoLoud::FilterInstance* RoomEchoFilter::createInstance()
{
	return new RoomEchoFilterInstance();
}

// --- RoomEchoFilterInstance ---

RoomEchoFilterInstance::RoomEchoFilterInstance()
{
	initParams(4);

	// initParams() sets WET to 1. Start dry: the owner applies its preset after
	// the bus starts, and until then an echo nobody asked for would be audible.
	mParam[RoomEchoFilter::WET]    = 0.0f;
	mParam[RoomEchoFilter::DELAY]  = 0.25f;
	mParam[RoomEchoFilter::DECAY]  = 0.5f;
	mParam[RoomEchoFilter::FILTER] = 0.0f;
}

RoomEchoFilterInstance::~RoomEchoFilterInstance()
{
	delete[] m_buffer;
}

void RoomEchoFilterInstance::filter(float* aBuffer, unsigned int aSamples, unsigned int aChannels,
	float aSamplerate, SoLoud::time aTime)
{
	updateParams(aTime);

	if (!m_buffer)
	{
		// Sample rate and channel count are only known here, on the audio thread.
		// Allocate for the longest delay a preset may ask for, once.
		m_channels  = aChannels;
		m_maxLength = (unsigned int)std::ceil(RoomEchoFilter::k_maxDelaySeconds * aSamplerate);
		m_buffer    = new float[m_maxLength * m_channels];
		std::memset(m_buffer, 0, sizeof(float) * m_maxLength * m_channels);
	}

	// A bus never changes its channel count, but never index past the allocation.
	const unsigned int channels = aChannels < m_channels ? aChannels : m_channels;

	float delay = mParam[RoomEchoFilter::DELAY];
	if (delay < 0.001f) delay = 0.001f;
	unsigned int length = (unsigned int)std::ceil(delay * aSamplerate);
	if (length < 1)           length = 1;
	if (length > m_maxLength) length = m_maxLength;

	if (length != m_length)
	{
		// New delay: the old history no longer lines up with anything. Clearing
		// it is silent as long as WET is 0, which is how SoundEngine sequences it.
		std::memset(m_buffer, 0, sizeof(float) * m_maxLength * m_channels);
		m_length = length;
		m_offset = 0;
	}

	const float wet    = mParam[RoomEchoFilter::WET];
	const float decay  = mParam[RoomEchoFilter::DECAY];
	const float lowpass = mParam[RoomEchoFilter::FILTER];

	unsigned int prev = (m_offset + m_length - 1) % m_length;
	for (unsigned int i = 0; i < aSamples; i++)
	{
		for (unsigned int j = 0; j < channels; j++)
		{
			// Fixed stride per channel, so a delay change never swaps histories.
			float* line = m_buffer + j * m_maxLength;
			float& io   = aBuffer[i + j * aSamples];

			// Same topology as SoLoud's EchoFilter: lowpass the stored repeat
			// against its neighbour, feed it back under DECAY, mix under WET.
			line[m_offset] = lowpass * line[prev] + (1.0f - lowpass) * line[m_offset];
			const float n = io + line[m_offset] * decay;
			line[m_offset] = n;
			io += (n - io) * wet;
		}
		prev     = m_offset;
		m_offset = (m_offset + 1) % m_length;
	}
}
