#include "EngineVersion.h"

// Generated into the intermediate folder before every compile. Include it only
// here (and in Resource.rc): it changes with each commit, and whatever includes
// it recompiles.
#include "GitVersion.h"

#include <ctime>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace EngineVersion
{
	const char* number()        { return ENGINE_VERSION_STRING; }
	const char* commit()        { return ENGINE_GIT_COMMIT; }
	const char* commitDate()    { return ENGINE_GIT_DATE; }
	const char* branch()        { return ENGINE_GIT_BRANCH; }
	const char* configuration() { return ENGINE_BUILD_CONFIG " " ENGINE_BUILD_PLATFORM; }
	bool        modified()      { return ENGINE_GIT_MODIFIED != 0; }

	const std::string& buildTime()
	{
		// The linker's own timestamp from the .exe header. __DATE__ would only say
		// when this one file was last compiled, not when the engine was built.
		static const std::string s_time = []() -> std::string
		{
			const auto* base = reinterpret_cast<const unsigned char*>(GetModuleHandleA(nullptr));
			const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);

			const std::time_t stamp = static_cast<std::time_t>(nt->FileHeader.TimeDateStamp);
			std::tm local = {};
			if (localtime_s(&local, &stamp) != 0) return "unknown";

			char text[32];
			return std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M", &local) ? text : "unknown";
		}();
		return s_time;
	}

	std::string summary()
	{
		return std::string(number()) + " (" + commit() + ", " + commitDate() + ", " + branch() + ") "
			+ configuration() + ", built " + buildTime();
	}
}
