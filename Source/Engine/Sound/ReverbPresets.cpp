#include "Engine/Sound/ReverbPresets.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>

#include <boost/range/iterator_range.hpp>
#include <boost/filesystem.hpp>

#include <spdlog/spdlog.h>

#include "Utility/INIFile.h"
#include "Utility/Utility.h"

namespace
{
	std::map<std::string, ReverbParams> g_presets;
	std::set<std::string>               g_warned;
	std::string                         g_forced;
	bool                                g_loaded = false;

	void readFloat(const CIniFileA& ini, const char* key, float& out)
	{
		const std::string v = ini.GetKeyValue("reverb", key);
		if (!v.empty())
			out = (float)atof(v.c_str());
	}

	void ensureLoaded()
	{
		if (!g_loaded)
			ReverbPresets::reload();
	}
}

void ReverbPresets::reload()
{
	using namespace boost::filesystem;

	g_presets.clear();
	g_warned.clear();
	g_loaded = true;

	// Built in: all wets 0. The other fields are what the filters idle at.
	g_presets[k_dry] = ReverbParams{};

	const path dir = "content/sound/reverb/";

	boost::system::error_code ec;
	if (!exists(dir, ec))
	{
		spdlog::warn("ReverbPresets: no content/sound/reverb/ directory -- only 'dry' is available");
		return;
	}

	int count = 0;
	for (auto& entry : boost::make_iterator_range(directory_iterator(dir), {}))
	{
		if (!is_regular_file(entry))
			continue;

		const std::string p = entry.path().string();
		// FileExtensionFromPath strips the dot -- compare without it.
		if (Utility::FileExtensionFromPath(p) != "rvb")
			continue;

		CIniFileA ini; // narrow explicitly -- CIniFile is the wide type under _UNICODE
		if (!ini.Load(p))
		{
			spdlog::warn("ReverbPresets: failed to parse '{}'", p);
			continue;
		}

		const std::string name = Utility::FilenameFromPath(p);
		if (name == k_dry)
		{
			spdlog::warn("ReverbPresets: '{}' shadows the built-in 'dry' preset and is ignored", p);
			continue;
		}

		ReverbParams params;
		readFloat(ini, "room",        params.roomSize);
		readFloat(ini, "damp",        params.damp);
		readFloat(ini, "width",       params.width);
		readFloat(ini, "wet",         params.wet);
		readFloat(ini, "echo_wet",    params.echoWet);
		readFloat(ini, "echo_delay",  params.echoDelay);
		readFloat(ini, "echo_decay",  params.echoDecay);
		readFloat(ini, "echo_filter", params.echoFilter);
		readFloat(ini, "lowpass_hz",  params.lowpassHz);
		readFloat(ini, "highpass_hz", params.highpassHz);

		g_presets[name] = params.clamped();
		++count;
	}

	spdlog::info("ReverbPresets: {} preset(s) loaded", count);
}

const ReverbParams* ReverbPresets::find(const std::string& name)
{
	return findMutable(name);
}

ReverbParams* ReverbPresets::findMutable(const std::string& name)
{
	ensureLoaded();

	auto it = g_presets.find(name);
	if (it != g_presets.end())
		return &it->second;

	// Once per name: a zone naming a deleted preset is looked up every frame.
	if (g_warned.insert(name).second)
		spdlog::warn("ReverbPresets: unknown preset '{}' -- treated as dry", name);
	return nullptr;
}

std::vector<std::string> ReverbPresets::names()
{
	ensureLoaded();

	std::vector<std::string> out;
	out.reserve(g_presets.size());
	out.emplace_back(k_dry);
	for (auto& kv : g_presets)   // std::map -- already alphabetical
		if (kv.first != k_dry)
			out.push_back(kv.first);
	return out;
}

std::string ReverbPresets::toIni(const ReverbParams& p)
{
	char buf[512];
	snprintf(buf, sizeof(buf),
		"[reverb]\n"
		"room=%.2f\n"
		"damp=%.2f\n"
		"width=%.2f\n"
		"wet=%.2f\n"
		"echo_wet=%.2f\n"
		"echo_delay=%.3f\n"
		"echo_decay=%.2f\n"
		"echo_filter=%.2f\n"
		"lowpass_hz=%.0f\n"
		"highpass_hz=%.0f\n",
		p.roomSize, p.damp, p.width, p.wet,
		p.echoWet, p.echoDelay, p.echoDecay, p.echoFilter, p.lowpassHz, p.highpassHz);
	return buf;
}

const std::string& ReverbPresets::forced()
{
	return g_forced;
}

void ReverbPresets::setForced(const std::string& name)
{
	g_forced = name;
}
