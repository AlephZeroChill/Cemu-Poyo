#include "Cafe/HW/Latte/Core/FrameTelemetry.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace FrameTelemetry
{
	namespace
	{
		inline uint64_t NowNs()
		{
			return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		struct BusyCounter
		{
			std::atomic<uint64_t> accum{0};
			std::atomic<uint64_t> start{0}; // 0 = not in an interval

			void Begin()
			{
				start.store(NowNs(), std::memory_order_relaxed);
			}
			void End()
			{
				uint64_t s = start.exchange(0, std::memory_order_relaxed);
				if (s)
					accum.fetch_add(NowNs() - s, std::memory_order_relaxed);
			}
			uint64_t Read(uint64_t now) const
			{
				uint64_t a = accum.load(std::memory_order_relaxed);
				uint64_t s = start.load(std::memory_order_relaxed);
				return a + ((s && now > s) ? (now - s) : 0);
			}
		};

		struct State
		{
			bool initialized = false;
			bool enabled = false;
			std::string dir;
			FILE* csv = nullptr;
			FILE* summary = nullptr;

			BusyCounter core[3];
			BusyCounter gpuWait;

			std::atomic<int> hzOverride{0};
			std::string mark = "-";

			// per-frame bookkeeping (only touched by the GX2 main core thread)
			std::atomic<uint64_t> frameIndex{0};
			std::unordered_set<uint64_t> shotFrames;
			uint64_t lastSwapNs = 0;
			uint64_t lastCore[3] = {};
			uint64_t lastGpuWait = 0;
			uint64_t lastControlPollNs = 0;

			// per-second window
			uint64_t windowStartNs = 0;
			std::vector<double> winWallMs, winCoreMs[3], winGpuMs, winMaxCoreMs;
		};

		State& S()
		{
			static State s;
			return s;
		}

		std::once_flag s_initOnce;

		void Init()
		{
			std::call_once(s_initOnce, [] {
				State& s = S();
				const char* d = std::getenv("CEMU_TELEMETRY_DIR");
				if (d && *d)
				{
					s.dir = d;
					s.csv = std::fopen((s.dir + "/frames.csv").c_str(), "w");
					s.summary = std::fopen((s.dir + "/summary.log").c_str(), "w");
					if (s.csv)
						std::fprintf(s.csv, "frame,t_ms,wall_ms,core0_ms,core1_ms,core2_ms,gpu_busy_ms,hz,mark\n");
					s.enabled = s.csv != nullptr;
				}
				if (const char* shots = std::getenv("CEMU_SHOT_FRAMES"); shots && *shots)
				{
					const char* p = shots;
					while (*p)
					{
						char* end = nullptr;
						unsigned long long f = std::strtoull(p, &end, 10);
						if (end != p)
							s.shotFrames.insert((uint64_t)f);
						if (!end || *end == '\0')
							break;
						p = end + 1;
					}
				}
				s.initialized = true;
			});
		}

		void PollControl(State& s, uint64_t now)
		{
			if (now - s.lastControlPollNs < 250'000'000ull)
				return;
			s.lastControlPollNs = now;
			FILE* f = std::fopen((s.dir + "/control").c_str(), "r");
			if (!f)
				return;
			char line[256];
			int hz = 0;
			std::string mark = "-";
			while (std::fgets(line, sizeof(line), f))
			{
				size_t n = std::strlen(line);
				while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' '))
					line[--n] = 0;
				if (std::strncmp(line, "hz=", 3) == 0)
					hz = std::atoi(line + 3);
				else if (std::strncmp(line, "mark=", 5) == 0 && line[5])
					mark = line + 5;
			}
			std::fclose(f);
			s.hzOverride.store(hz < 0 ? 0 : hz, std::memory_order_relaxed);
			s.mark = mark;
		}

		double Pct(std::vector<double> v, double p)
		{
			if (v.empty())
				return 0.0;
			std::sort(v.begin(), v.end());
			size_t i = (size_t)std::min<double>((double)(v.size() - 1), p * (double)(v.size() - 1) + 0.5);
			return v[i];
		}

		double Mean(const std::vector<double>& v)
		{
			if (v.empty())
				return 0.0;
			double t = 0;
			for (double x : v)
				t += x;
			return t / (double)v.size();
		}

		void FlushWindow(State& s, uint64_t now)
		{
			size_t n = s.winWallMs.size();
			if (n && s.summary)
			{
				double secs = (double)(now - s.windowStartNs) / 1e9;
				std::fprintf(s.summary,
					"[%s] hz=%d frames=%zu fps=%.1f | wall ms/frame mean=%.2f p50=%.2f p95=%.2f max=%.2f"
					" | busy ms/frame mean core0=%.2f core1=%.2f core2=%.2f gpu=%.2f"
					" | maxcore p50=%.2f p95=%.2f p99=%.2f max=%.2f | gpu p95=%.2f\n",
					s.mark.c_str(), s.hzOverride.load(), n, (double)n / secs,
					Mean(s.winWallMs), Pct(s.winWallMs, 0.5), Pct(s.winWallMs, 0.95), Pct(s.winWallMs, 1.0),
					Mean(s.winCoreMs[0]), Mean(s.winCoreMs[1]), Mean(s.winCoreMs[2]), Mean(s.winGpuMs),
					Pct(s.winMaxCoreMs, 0.5), Pct(s.winMaxCoreMs, 0.95), Pct(s.winMaxCoreMs, 0.99), Pct(s.winMaxCoreMs, 1.0),
					Pct(s.winGpuMs, 0.95));
				std::fflush(s.summary);
			}
			if (s.csv)
				std::fflush(s.csv);
			s.windowStartNs = now;
			s.winWallMs.clear();
			s.winGpuMs.clear();
			s.winMaxCoreMs.clear();
			for (auto& v : s.winCoreMs)
				v.clear();
		}
	}

	bool Enabled()
	{
		Init();
		return S().enabled;
	}

	void CoreBusyBegin(int coreIndex)
	{
		if (!Enabled() || coreIndex < 0 || coreIndex > 2)
			return;
		S().core[coreIndex].Begin();
	}

	void CoreBusyEnd(int coreIndex)
	{
		if (!Enabled() || coreIndex < 0 || coreIndex > 2)
			return;
		S().core[coreIndex].End();
	}

	void GpuWaitBegin()
	{
		if (!Enabled())
			return;
		S().gpuWait.Begin();
	}

	void GpuWaitEnd()
	{
		if (!Enabled())
			return;
		S().gpuWait.End();
	}

	int VsyncOverrideHz()
	{
		if (!Enabled())
			return 0;
		return S().hzOverride.load(std::memory_order_relaxed);
	}

	uint64_t CurrentFrame()
	{
		Init();
		return S().frameIndex.load(std::memory_order_relaxed);
	}

	void OnGuestSwap()
	{
		Init();
		State& s = S();
		if (!s.enabled)
		{
			s.frameIndex.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		uint64_t now = NowNs();
		PollControl(s, now);

		uint64_t core[3];
		for (int i = 0; i < 3; i++)
			core[i] = s.core[i].Read(now);
		uint64_t gpuWait = s.gpuWait.Read(now);

		if (s.lastSwapNs == 0)
		{
			s.lastSwapNs = now;
			s.windowStartNs = now;
			for (int i = 0; i < 3; i++)
				s.lastCore[i] = core[i];
			s.lastGpuWait = gpuWait;
			return;
		}

		double wallMs = (double)(now - s.lastSwapNs) / 1e6;
		double coreMs[3];
		double maxCore = 0;
		for (int i = 0; i < 3; i++)
		{
			coreMs[i] = (double)(core[i] - s.lastCore[i]) / 1e6;
			maxCore = std::max(maxCore, coreMs[i]);
		}
		double gpuWaitMs = (double)(gpuWait - s.lastGpuWait) / 1e6;
		double gpuBusyMs = std::max(0.0, wallMs - gpuWaitMs);

		const uint64_t curFrame = s.frameIndex.fetch_add(1, std::memory_order_relaxed) + 1;
		if (s.csv)
			std::fprintf(s.csv, "%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%s\n",
				(unsigned long long)curFrame, (double)now / 1e6, wallMs,
				coreMs[0], coreMs[1], coreMs[2], gpuBusyMs, s.hzOverride.load(), s.mark.c_str());

		if (!s.shotFrames.empty() && s.shotFrames.count(curFrame) && g_renderer)
		{
			std::string path = s.dir + "/shot_" + std::to_string(curFrame) + ".ppm";
			g_renderer->RequestScreenshot([path](const std::vector<uint8>& rgb, int w, int h, bool mainWindow) -> std::optional<std::string> {
				if (!mainWindow)
					return std::nullopt;
				FILE* f = std::fopen(path.c_str(), "wb");
				if (f)
				{
					std::fprintf(f, "P6\n%d %d\n255\n", w, h);
					std::fwrite(rgb.data(), 1, rgb.size(), f);
					std::fclose(f);
				}
				return std::nullopt;
			});
		}

		s.winWallMs.push_back(wallMs);
		for (int i = 0; i < 3; i++)
			s.winCoreMs[i].push_back(coreMs[i]);
		s.winGpuMs.push_back(gpuBusyMs);
		s.winMaxCoreMs.push_back(maxCore);

		s.lastSwapNs = now;
		for (int i = 0; i < 3; i++)
			s.lastCore[i] = core[i];
		s.lastGpuWait = gpuWait;

		if (now - s.windowStartNs >= 1'000'000'000ull)
			FlushWindow(s, now);
	}
}
