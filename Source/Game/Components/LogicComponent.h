#pragma once

#include "anax/Component.hpp"

#include "cereal/cereal.hpp"
#include "cereal/types/string.hpp"
#include "cereal/types/vector.hpp"

#include <vector>

#include "Game/LogicSignal.h"

// NOIMP
struct LogicComponent : anax::Component
{
    bool isActivated = false;

    std::string receiver;

    // logic::send() / sendTo() calls waiting for GameplaySystem. Runtime only,
    // and kept here rather than in a global queue so they go away with the entity.
    std::vector<LogicSignal> outbox;

    template <class Archive>
    void serialize(Archive& archive) { archive(CEREAL_NVP(isActivated), CEREAL_NVP(receiver)); }
};
