#pragma once

#include <string>
#include <vector>

#include "Engine/Sound/SoundEngine.h"

// Named reverb environments, one INI file per preset:
//
//   content/sound/reverb/<name>.rvb
//
//   [reverb]
//   room=0.90
//   damp=0.20
//   ...
//
// THE FILENAME IS THE NAME, as with .item files. "dry" is built in and needs no
// file -- it is what every place outside a reverb zone sounds like.
//
// Loaded lazily on first lookup. Every value is optional; a missing key keeps
// the ReverbParams default.
namespace ReverbPresets
{
	constexpr const char* k_dry = "dry";

	// nullptr for an unknown name (warned once per name).
	const ReverbParams* find(const std::string& name);

	// Mutable access for live tuning ('snd_reverb_set'). Edits last until the
	// next reload() and are never written back to disk.
	ReverbParams* findMutable(const std::string& name);

	// Re-scan the folder. Discards any live edits.
	void reload();

	// Every known preset, "dry" first, then the files alphabetically.
	std::vector<std::string> names();

	// The preset as the text of a .rvb file, for pasting back after tuning.
	std::string toIni(const ReverbParams& params);

	// Console override. Empty = reverb zones decide; otherwise this preset is
	// forced everywhere until cleared ('snd_reverb auto').
	const std::string& forced();
	void setForced(const std::string& name);
}
