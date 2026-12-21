#include "SoundSystem.h"

#include "Engine/Engine.h"
#include "Game/IPlayerController.h"

namespace
{
	SoundBus busFor(const sSoundData& s)
	{
		return s.interfaceBus ? SoundBus::Interface : SoundBus::World;
	}

	// The entry's distance falloff, pushed onto the voice it just started.
	// Per-voice and not per-source: the source is shared by every entity playing
	// that file (see SoundEngine::setVoice3dRange), so a radius set there is a
	// level-wide setting pretending to be a per-emitter one.
	void applyRange(sSoundData& s)
	{
		if (s.is3D && s.sound)
			s.sound->setRange(s.minDist, s.maxDist, s.falloff, s.rolloff);
	}
}

void SoundComponent::add(sSoundData sound)
{
	sounds.push_back(sound);
}

void SoundSystem::onEntityAdded(anax::Entity& entity)
{
    auto& sounds = entity.getComponent<SoundComponent>().sounds;

    for (auto i = 0U; i < sounds.size(); i++) {
		auto src = SoundManager::Get()->sound()->getSoundSource(sounds[i].file.c_str(), false);
        if (src) {
			sounds[i].source = src;
        }
		else {
			sounds[i].source = SoundManager::Get()->sound()->addSoundSourceFromFile(sounds[i].file.c_str());
			if (!sounds[i].source) {
				spdlog::error("Failed to load sound file \'" + sounds[i].file + "\' in entity \'" + entity.getComponent<DescriptorComponent>().name + "\'");
			}
		}

        // A missing file leaves source null. play2D/play3D already treat that as
        // a silent no-op, so the entry is kept (its play flag still works) and
        // this setter needs guarding -- it used to crash the spawn.
        //
        // Volume is still a property of the source, because play2D/play3D are
        // called with volume -1, meaning "use the source's own". The DISTANCE no
        // longer is: setDefaultMinDistance() writes to the source, which is
        // cached by file and shared, so one emitter's radius used to become
        // every other emitter's radius for the same .wav. Each voice is now
        // given its own range as it starts -- see applyRange() above.
        if (sounds[i].source) {
            sounds[i].source->setDefaultVolume(sounds[i].volume / 100.0f);
        }

		if (sounds[i].startPaused) {
		    sounds[i].play = false;
		}
		else {
		    sounds[i].play = true;
		}
        
    }
}

void SoundSystem::onEntityRemoved(anax::Entity& entity)
{
	for (auto& s : entity.getComponent<SoundComponent>().sounds) {
		if (s.sound) {
			s.sound->stop();
			s.sound->drop();
		}
	}
}

void SoundSystem::update()
{
    auto& entities = getEntities();
    std::vector<SoundHandle> toUnpause;

    for (auto& entity : entities) {
        auto& sounds = entity.getComponent<SoundComponent>().sounds;

        for (auto i = 0U; i < sounds.size(); i++) {
			// A live 3D voice tracks its entity, and re-reads its range every
			// frame so a drag in the Sound panel is heard while the slider
			// moves. Both are cheap writes into the voice's 3D attributes,
			// applied by the single update3dAudio() at the end of this pass.
			// (The system only requires Descriptor + Sound, so the transform has
			// to be checked for -- as the play sites below already do.)
			if (sounds[i].is3D && entity.hasComponent<TransformComponent>()) {
				if (sounds[i].sound) {
					auto pos = entity.getComponent<TransformComponent>().getPosition();
					sounds[i].sound->setPosition(pos);
					applyRange(sounds[i]);
				}
			}

            if (sounds[i].play && !sounds[i].loop) {
                if (sounds[i].is3D && entity.hasComponent<TransformComponent>()) {
                    auto pos = entity.getComponent<TransformComponent>().getPosition();

                    if (sounds[i].sound) {
						sounds[i].sound->drop();
                    }
					sounds[i].sound = SoundManager::Get()->sound()->play3D(
						sounds[i].source, pos, sounds[i].loop, true, true,
						0, -1.0f, nullptr, 1.0f, busFor(sounds[i]));
					applyRange(sounds[i]);
					toUnpause.push_back(sounds[i].sound);
                }
                else {
                    if (sounds[i].sound) {
						sounds[i].sound->drop();
                    }
					sounds[i].sound = SoundManager::Get()->sound()->play2D(sounds[i].source, sounds[i].loop,
						0, -1.0f, nullptr, false, 1.0f, busFor(sounds[i]));
                }

                sounds[i].isPlaying = false;
            }
            else
			if (sounds[i].play && sounds[i].loop && !sounds[i].isPlaying) {
                if (sounds[i].is3D && entity.hasComponent<TransformComponent>()) {
                    auto pos = entity.getComponent<TransformComponent>().getPosition();

					if (sounds[i].sound) {
						sounds[i].sound->stop();
					}
					sounds[i].sound = SoundManager::Get()->sound()->play3D(
						sounds[i].source, pos, sounds[i].loop, true, true,
						0, -1.0f, nullptr, 1.0f, busFor(sounds[i]));
					applyRange(sounds[i]);
					toUnpause.push_back(sounds[i].sound);
                }
                else {
                    if (sounds[i].sound) {
						sounds[i].sound->stop();
                    }
					sounds[i].sound = SoundManager::Get()->sound()->play2D(sounds[i].source, sounds[i].loop,
						0, -1.0f, nullptr, false, 1.0f, busFor(sounds[i]));
                }

                sounds[i].isPlaying = true;
            }

			if (!sounds[i].loop) {
				sounds[i].play = false;
			}
        }
    }

    // Underwater muffle. Keyed off the EYES, not the chest: GameplaySystem sets
    // both flags from separate probes, and swimming with your head above the
    // surface should still sound dry. setUnderwater() edge-guards internally, so
    // pushing the state every frame is free.
    //
    // A null controller reads as dry, which is what lifts the filter on a
    // game->edit transition — though GameManager::destroy() clears it outright,
    // because this update only runs in game mode.
    SoundManager::Get()->sound()->setUnderwater(
        g_PlayerController && g_PlayerController->isHeadUnderWater());

    // Advance any in-progress reverb morph. The zone that picks the preset is
    // chosen in GameplaySystem, which runs before this.
    SoundManager::Get()->sound()->updateReverb();

    SoundManager::Get()->sound()->update3dAudio();

    for (auto& h : toUnpause)
        h->setPaused(false);
}
