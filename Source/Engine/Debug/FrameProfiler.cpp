#include "FrameProfiler.h"

#include <algorithm>
#include <cstdio>

#include <spdlog/spdlog.h>

// No std::max/std::min: windows.h macros (no NOMINMAX in this project).

namespace
{
	const char* kNames[FrameProfiler::STAGE_COUNT] = {
		"world update", "state update", "physics", "cloth sim", "cloth meshes", "ui", "animation", "draw+present",
		" cpu shadow", " cpu drawAll", " cpu prepass",
		" gpu shadow", " gpu drawAll", " gpu prepass", " gpu frame",
		" prepass draws",  // a count, not ms
		" cpu occlusion"   // part of cpu drawAll
	};
	// Stages that run per fixed tick (also reported per tick).
	const bool kPerTick[FrameProfiler::STAGE_COUNT] = { true, true, true, true, false, false, false, false,
	                                                     false, false, false, false, false, false, false, false, false };

	bool   s_on        = false;
	double s_remaining = 0.0;   // ms of capture left
	double s_window    = 0.0;

	double s_frame[FrameProfiler::STAGE_COUNT] = {};
	int    s_frameTicks = 0;

	std::vector<float> s_samples[FrameProfiler::STAGE_COUNT];   // per frame
	std::vector<float> s_frameMs;
	std::vector<float> s_tickMs[FrameProfiler::STAGE_COUNT];    // per tick (tick stages only)
	long long          s_ticks = 0;
	double             s_tickAccum[FrameProfiler::STAGE_COUNT] = {};

	std::vector<std::string> s_report;

	float pct(std::vector<float> v, float p)
	{
		if (v.empty())
			return 0.0f;
		std::sort(v.begin(), v.end());
		size_t i = static_cast<size_t>(p * (v.size() - 1) + 0.5f);
		return v[i < v.size() ? i : v.size() - 1];
	}
	float mean(const std::vector<float>& v)
	{
		double s = 0.0;
		for (float x : v) s += x;
		return v.empty() ? 0.0f : static_cast<float>(s / v.size());
	}

	void finish()
	{
		s_report.clear();
		char buf[256];
		const size_t frames = s_frameMs.size();
		const float  avgFrame = mean(s_frameMs);
		snprintf(buf, sizeof(buf), "perf: %.1f s, %zu frames (%.1f fps), %lld ticks (%.2f per frame); frame %.2f ms avg, %.2f p95, %.2f max",
		         s_window / 1000.0, frames, avgFrame > 0.0f ? 1000.0f / avgFrame : 0.0f, s_ticks,
		         frames ? static_cast<double>(s_ticks) / frames : 0.0, avgFrame, pct(s_frameMs, 0.95f), pct(s_frameMs, 1.0f));
		s_report.emplace_back(buf);
		s_report.emplace_back("  stage            per frame: avg    p95     max  |  per tick: avg    p95     max");
		for (int k = 0; k < FrameProfiler::STAGE_COUNT; ++k)
		{
			if (kPerTick[k])
				snprintf(buf, sizeof(buf), "  %-14s            %6.3f %6.3f %7.3f  |          %6.3f %6.3f %7.3f", kNames[k],
				         mean(s_samples[k]), pct(s_samples[k], 0.95f), pct(s_samples[k], 1.0f),
				         mean(s_tickMs[k]), pct(s_tickMs[k], 0.95f), pct(s_tickMs[k], 1.0f));
			else
				snprintf(buf, sizeof(buf), "  %-14s            %6.3f %6.3f %7.3f  |", kNames[k],
				         mean(s_samples[k]), pct(s_samples[k], 0.95f), pct(s_samples[k], 1.0f));
			s_report.emplace_back(buf);
		}
		for (const std::string& line : s_report)
			spdlog::info("[perf] {}", line);
	}
}

namespace FrameProfiler
{
	void start(float seconds)
	{
		s_on = true;
		s_window = s_remaining = (seconds > 0.1f ? seconds : 0.1f) * 1000.0;
		for (int k = 0; k < STAGE_COUNT; ++k)
		{
			s_samples[k].clear();
			s_tickMs[k].clear();
			s_frame[k] = 0.0;
			s_tickAccum[k] = 0.0;
		}
		s_frameMs.clear();
		s_frameTicks = 0;
		s_ticks = 0;
	}

	bool capturing() { return s_on; }

	void add(Stage s, double ms)
	{
		if (!s_on)
			return;
		s_frame[s] += ms;
		if (kPerTick[s])
			s_tickAccum[s] += ms;
	}

	void addTick()
	{
		if (!s_on)
			return;
		// Per-tick samples: what each tick stage cost in the tick that just ended.
		for (int k = 0; k < STAGE_COUNT; ++k)
		{
			if (!kPerTick[k])
				continue;
			s_tickMs[k].push_back(static_cast<float>(s_tickAccum[k]));
			s_tickAccum[k] = 0.0;
		}
		++s_frameTicks;
		++s_ticks;
	}

	void endFrame(double frameMs)
	{
		if (!s_on)
			return;
		for (int k = 0; k < STAGE_COUNT; ++k)
		{
			s_samples[k].push_back(static_cast<float>(s_frame[k]));
			s_frame[k] = 0.0;
		}
		s_frameMs.push_back(static_cast<float>(frameMs));
		s_frameTicks = 0;
		s_remaining -= frameMs;
		if (s_remaining <= 0.0)
		{
			s_on = false;
			finish();
		}
	}

	const std::vector<std::string>& lastReport() { return s_report; }
}
