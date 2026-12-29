#pragma once

// Precompiled header, force-included into every engine .cpp by the project
// settings (Release|x64 and RelWithDebInfo|x64). Nothing needs to include it.
//
// Only third-party headers that rarely change belong here: editing anything in
// this list, or anything it includes, recompiles the whole engine.
//
// Source files must still include what they use, because the Debug and Win32
// configurations build without it. A file that needs a macro defined before one
// of these headers (IMGUI_DEFINE_MATH_OPERATORS, for example), that clashes with
// the trimmed windows.h spdlog brings in (IN, OUT, no OPENFILENAME), or that uses a
// different /std, has to opt out in the .vcxproj: PrecompiledHeader=NotUsing
// plus an empty ForcedIncludeFiles.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <spdlog/spdlog.h>
#include <irrlicht.h>
#include <PxPhysicsAPI.h>
#include <anax/anax.hpp>
#include <IMGUI/imgui.h>
#include "cereal/cereal.hpp"
#include "cereal/types/string.hpp"
#include "cereal/types/vector.hpp"
#include "cereal/archives/xml.hpp"
#include <boost/filesystem.hpp>
#include <SPK.h>
#include <SPK_IRR.h>
#include <angelscript.h>
#include <assimp/scene.h>
#include <assimp/postprocess.h>
#include <assimp/Importer.hpp>
#include <assimp/Exporter.hpp>
#include <assimp/Logger.hpp>
#include <soloud.h>
#include <soloud_wav.h>
#include <soloud_biquadresonantfilter.h>
#include <soloud_bus.h>
#include <soloud_freeverbfilter.h>
