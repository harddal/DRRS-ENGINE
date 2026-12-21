#pragma once

#include <string>

#include "anax/Component.hpp"
#include "Engine/Sound/SoundEngine.h"

#include "cereal/cereal.hpp"
#include "cereal/types/vector.hpp"
#include "cereal/types/string.hpp"

struct sSoundData
{
    SoundHandle  sound;
    SoundSource* source;

    std::string file, name;

    bool
        play, 
        is3D, 
        startPaused, 
        loop, 
        isPlaying;

    float
        volume, minDist, maxDist;

    // --- 3D range -----------------------------------------------------------
    // How the voice fades with distance, applied PER VOICE (see
    // SoundEngine::setVoice3dRange -- the setters on SoundSource would write to
    // the file-keyed source every emitter of that .wav shares).
    //   minDist  full volume out to here
    //   maxDist  silent beyond here; <= minDist means no far limit
    //   falloff  SoLoud::AudioSource::ATTENUATION_MODELS
    //            0 none, 1 inverse, 2 linear, 3 exponential
    //   rolloff  how steeply it falls between the two. 1 = gentle, 2 = the
    //            engine's long-standing default, higher = closer-range.
    int   falloff = 1;
    float rolloff = 2.0f;

    // Play dry, bypassing the world reverb (SoundBus::Interface). For level
    // music and ambience beds that already have their room recorded in --
    // reverberating a reverberant recording just makes mud.
    bool interfaceBus = false;

    sSoundData() :
        source(nullptr),
        play(false), is3D(false), startPaused(true), loop(false), isPlaying(false),
        volume(100.0f), minDist(0.5f), maxDist(100000.0f) {}
    sSoundData(std::string file, std::string name, bool is3D = false, bool loop = false,
        float volume = 100.0f, float minDist = 0.5f, float maxDist = 100000.0f, bool startpaused = true)
    {
        source = nullptr;

        this->file = file;
        this->name = name;
        this->is3D = is3D;
        this->loop = loop;
        this->volume = volume;
        this->minDist = minDist;
        this->maxDist = maxDist;
        this->startPaused = startpaused;
    }

    template <class Archive>
    void serialize(Archive& archive)
    {
        archive(CEREAL_NVP(name), CEREAL_NVP(file), CEREAL_NVP(loop),
                CEREAL_NVP(minDist), CEREAL_NVP(volume), CEREAL_NVP(is3D),
                CEREAL_NVP(startPaused));

        // Added with the reverb bus split; older files simply lack it.
        try { archive(CEREAL_NVP(interfaceBus)); } catch (cereal::Exception&) {}

        // Range and falloff curve. maxDist was a member long before it was
        // written to file (and defaulted to 1.0, which nothing ever read), so a
        // file without these keeps the constructor's values -- an unlimited
        // range on the inverse curve, which is what every voice used when the
        // curve lived on the shared source.
        // One try for the three: they are always written together, so either
        // the file has all of them or none.
        try
        {
            archive(CEREAL_NVP(maxDist), CEREAL_NVP(falloff), CEREAL_NVP(rolloff));
        }
        catch (cereal::Exception&) {}
    }
};

struct SoundComponent : anax::Component
{
    std::vector<sSoundData> sounds;

	void add(sSoundData sound);

    void play(std::string name)
    { 
		for (auto i = 0U; i < sounds.size(); i++) {
		    if (sounds[i].name == name) {
		        sounds[i].play = true; 
		        return;
		    }
		}
    }

	template <class Archive>
	void serialize(Archive& archive)
	{
		archive(CEREAL_NVP(sounds));
	}
};
