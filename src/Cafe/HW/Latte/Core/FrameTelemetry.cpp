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

		struct ShaderProgramKey
		{
			uint8_t stage;
			uint32_t size;
			uint64_t hash;

			bool operator==(const ShaderProgramKey& o) const noexcept
			{
				return stage == o.stage && size == o.size && hash == o.hash;
			}
		};

		struct ShaderProgramKeyHash
		{
			size_t operator()(const ShaderProgramKey& k) const noexcept
			{
				uint64_t x = k.hash ^ ((uint64_t)k.size << 1) ^ ((uint64_t)k.stage << 56);
				x ^= x >> 33;
				x *= 0xff51afd7ed558ccdULL;
				x ^= x >> 33;
				return (size_t)x;
			}
		};

		uint64_t HashShaderProgram(const void* data, uint32_t size)
		{
			const uint32_t aligned = size & ~7u;
			uint64_t h = 0x9e3779b97f4a7c15ULL ^ (uint64_t)aligned;
			if (!data || aligned == 0)
				return h;
			const uint8_t* p = static_cast<const uint8_t*>(data);
			for (uint32_t off = 0; off < aligned; off += 8)
			{
				uint64_t w;
				std::memcpy(&w, p + off, sizeof(w));
				h ^= w;
				h *= 0xbf58476d1ce4e5b9ULL;
				h ^= h >> 31;
			}
			h *= 0x94d049bb133111ebULL;
			h ^= h >> 31;
			return h;
		}

		struct State
		{
			bool initialized = false;
			bool enabled = false;
			std::string dir;
			FILE* csv = nullptr;
			FILE* summary = nullptr;
			FILE* shaders = nullptr;

			std::mutex shaderMutex;
			std::unordered_set<ShaderProgramKey, ShaderProgramKeyHash> seenBound;
			std::unordered_set<ShaderProgramKey, ShaderProgramKeyHash> seenDrawn;
			std::unordered_set<uint32_t> scanBufferPaddrs;
			std::atomic<uint64_t> occQueryDraws{0};
			std::atomic<uint64_t> occQuerySkippedDraws{0};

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
					s.shaders = std::fopen((s.dir + "/shaders.csv").c_str(), "w");
					if (s.csv)
						std::fprintf(s.csv, "frame,t_ms,wall_ms,core0_ms,core1_ms,core2_ms,gpu_busy_ms,hz,mark\n");
					if (s.shaders)
					{
						std::fprintf(s.shaders, "event,frame,t_ms,stage,prog_hash,header_vaddr,vaddr,paddr,size,flags,in_dl,base_hash,aux_hash,index_count,offscreen,has_depth,fbo_paddr,skipped,occ_active\n");
						std::fflush(s.shaders);
					}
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
					" | maxcore p50=%.2f p95=%.2f p99=%.2f max=%.2f | gpu p95=%.2f"
					" | occ_draws=%llu occ_skipped=%llu\n",
					s.mark.c_str(), s.hzOverride.load(), n, (double)n / secs,
					Mean(s.winWallMs), Pct(s.winWallMs, 0.5), Pct(s.winWallMs, 0.95), Pct(s.winWallMs, 1.0),
					Mean(s.winCoreMs[0]), Mean(s.winCoreMs[1]), Mean(s.winCoreMs[2]), Mean(s.winGpuMs),
					Pct(s.winMaxCoreMs, 0.5), Pct(s.winMaxCoreMs, 0.95), Pct(s.winMaxCoreMs, 0.99), Pct(s.winMaxCoreMs, 1.0),
					Pct(s.winGpuMs, 0.95),
					(unsigned long long)s.occQueryDraws.load(std::memory_order_relaxed),
					(unsigned long long)s.occQuerySkippedDraws.load(std::memory_order_relaxed));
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

	void OnShaderInvalidate(uint32_t vaddr, uint32_t paddr, uint32_t size, uint32_t flags)
	{
		if (!Enabled())
			return;
		State& s = S();
		if (!s.shaders)
			return;
		const uint64_t now = NowNs();
		const uint64_t frame = s.frameIndex.load(std::memory_order_relaxed);
		std::lock_guard<std::mutex> lock(s.shaderMutex);
		std::fprintf(s.shaders, "invalidate,%llu,%.3f,,,,0x%08x,0x%08x,%u,0x%08x,,,,,,,,,\n",
			(unsigned long long)frame, (double)now / 1e6,
			vaddr, paddr, size, flags);
		std::fflush(s.shaders);
	}

	void OnShaderBound(char stage, uint32_t headerVaddr, uint32_t progVaddr, uint32_t progPaddr, uint32_t progSize, const void* progData, bool inDisplayList)
	{
		if (!Enabled())
			return;
		State& s = S();
		if (!s.shaders)
			return;
		const uint64_t progHash = HashShaderProgram(progData, progSize);
		const ShaderProgramKey key{ static_cast<uint8_t>(stage), progSize & ~7u, progHash };
		const uint64_t now = NowNs();
		const uint64_t frame = s.frameIndex.load(std::memory_order_relaxed);
		std::lock_guard<std::mutex> lock(s.shaderMutex);
		if (!s.seenBound.insert(key).second)
			return;
		std::fprintf(s.shaders, "bound,%llu,%.3f,%c,0x%016llx,0x%08x,0x%08x,0x%08x,%u,,%d,,,,,,,,\n",
			(unsigned long long)frame, (double)now / 1e6,
			stage, (unsigned long long)progHash, headerVaddr, progVaddr, progPaddr, progSize,
			inDisplayList ? 1 : 0);
		std::fflush(s.shaders);
	}

	void OnScanBufferTarget(uint32_t colorBufferPaddr)
	{
		if (!Enabled() || colorBufferPaddr == 0)
			return;
		State& s = S();
		std::lock_guard<std::mutex> lock(s.shaderMutex);
		s.scanBufferPaddrs.insert(colorBufferPaddr);
	}

	void OnShaderDraw(char stage, uint32_t progPaddr, uint32_t progSize, const void* progData, uint64_t baseHash, uint64_t auxHash, uint32_t indexCount, uint32_t fboColor0Paddr, bool hasDepth, bool skipped, bool occQueryActive)
	{
		if (!Enabled())
			return;
		State& s = S();
		if (!s.shaders)
			return;
		const uint64_t progHash = HashShaderProgram(progData, progSize);
		const ShaderProgramKey key{ static_cast<uint8_t>(stage), progSize & ~7u, progHash };
		const uint64_t now = NowNs();
		const uint64_t frame = s.frameIndex.load(std::memory_order_relaxed);
		std::lock_guard<std::mutex> lock(s.shaderMutex);
		if (!s.seenDrawn.insert(key).second)
			return;
		const bool offscreen = (fboColor0Paddr == 0) || (s.scanBufferPaddrs.count(fboColor0Paddr) == 0);
		std::fprintf(s.shaders, "draw,%llu,%.3f,%c,0x%016llx,,,0x%08x,%u,,,0x%016llx,0x%016llx,%u,%d,%d,0x%08x,%d,%d\n",
			(unsigned long long)frame, (double)now / 1e6,
			stage, (unsigned long long)progHash, progPaddr, progSize,
			(unsigned long long)baseHash, (unsigned long long)auxHash, indexCount,
			offscreen ? 1 : 0, hasDepth ? 1 : 0, fboColor0Paddr, skipped ? 1 : 0, occQueryActive ? 1 : 0);
		std::fflush(s.shaders);
	}

	void OnDrawOcclusionQuery(bool skipped)
	{
		if (!Enabled())
			return;
		State& s = S();
		s.occQueryDraws.fetch_add(1, std::memory_order_relaxed);
		if (skipped)
			s.occQuerySkippedDraws.fetch_add(1, std::memory_order_relaxed);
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
