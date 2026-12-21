#include "Cafe/Rollback/RollbackCow.h"

#include "Cemu/Logging/CemuLogging.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

#if defined(__linux__)
#include <cerrno>
#include <fcntl.h>
#include <linux/fs.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#ifndef PAGEMAP_SCAN
// Linux 6.7+ UAPI definitions so builds against older kernel headers (e.g. Ubuntu 22.04) still support PAGEMAP_SCAN at runtime.
#ifndef PROCFS_IOCTL_MAGIC
#define PROCFS_IOCTL_MAGIC 'f'
#endif
#ifndef PAGE_IS_PRESENT
#define PAGE_IS_PRESENT (1 << 3)
#endif
#ifndef PAGE_IS_SWAPPED
#define PAGE_IS_SWAPPED (1 << 4)
#endif
struct page_region
{
	uint64_t start;
	uint64_t end;
	uint64_t categories;
};
struct pm_scan_arg
{
	uint64_t size;
	uint64_t flags;
	uint64_t start;
	uint64_t end;
	uint64_t walk_end;
	uint64_t vec;
	uint64_t vec_len;
	uint64_t max_pages;
	uint64_t category_inverted;
	uint64_t category_mask;
	uint64_t category_anyof_mask;
	uint64_t return_mask;
};
#define PAGEMAP_SCAN _IOWR(PROCFS_IOCTL_MAGIC, 16, struct pm_scan_arg)
#endif
#elif defined(__APPLE__)
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <malloc.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define COW_TARGET(t) __attribute__((target(t)))
#else
#define COW_TARGET(t)
#endif

namespace Rollback
{
	namespace
	{
		constexpr size_t kPageSize = CowTracker::kPageSize;
		constexpr size_t kGranuleSize = CowTracker::kGranuleSize;
		constexpr size_t kTotalPages = CowTracker::kTotalPages;
		constexpr size_t kBitWords = kTotalPages / 64; // 16384 uint64_t = 128 KiB
		constexpr size_t kMaxParts = 9;                // caller + up to 8 helpers
		constexpr size_t kMinParallelPages = 128;
		constexpr size_t kFaultReservePages = 32768; // 128 MiB per frame (virtual mmap, zero RSS until touched)

		inline uint64_t NowNs() noexcept
		{
			return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		int EnvInt(const char* name, int fallback, int lo, int hi)
		{
			const char* v = std::getenv(name);
			if (!v || !*v)
				return fallback;
			return std::clamp(std::atoi(v), lo, hi);
		}

		uint8_t* AlignedAlloc64(size_t bytes)
		{
			const size_t padded = (bytes + 63) & ~size_t{63};
			if (padded == 0)
				return nullptr;
#if defined(_WIN32)
			return static_cast<uint8_t*>(_aligned_malloc(padded, 64));
#else
			return static_cast<uint8_t*>(std::aligned_alloc(64, padded));
#endif
		}

		void AlignedFree64(uint8_t* p)
		{
#if defined(_WIN32)
			_aligned_free(p);
#else
			std::free(p);
#endif
		}

		struct AlignedDeleter
		{
			void operator()(uint8_t* p) const noexcept { AlignedFree64(p); }
		};
		using AlignedPtr = std::unique_ptr<uint8_t, AlignedDeleter>;

		struct HugeBlock
		{
			uint8_t* ptr = nullptr;
			size_t bytes = 0;
			bool mmapped = false;
			HugeBlock() = default;
			HugeBlock(const HugeBlock&) = delete;
			HugeBlock& operator=(const HugeBlock&) = delete;
			HugeBlock(HugeBlock&& o) noexcept : ptr(o.ptr), bytes(o.bytes), mmapped(o.mmapped)
			{
				o.ptr = nullptr;
				o.bytes = 0;
				o.mmapped = false;
			}
			HugeBlock& operator=(HugeBlock&& o) noexcept
			{
				if (this != &o)
				{
					Reset();
					ptr = o.ptr;
					bytes = o.bytes;
					mmapped = o.mmapped;
					o.ptr = nullptr;
					o.bytes = 0;
					o.mmapped = false;
				}
				return *this;
			}
			~HugeBlock() { Reset(); }
			void Reset() noexcept
			{
				if (!ptr) return;
#if defined(__linux__)
				if (mmapped)
					::munmap(ptr, bytes);
				else
#endif
					AlignedFree64(ptr);
				ptr = nullptr;
				bytes = 0;
				mmapped = false;
			}
			static HugeBlock Alloc(size_t sz)
			{
				HugeBlock b;
				b.bytes = sz;
#if defined(__linux__)
				void* p = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				if (p != MAP_FAILED)
				{
#ifdef MADV_HUGEPAGE
					::madvise(p, sz, MADV_HUGEPAGE);
#endif
					b.ptr = static_cast<uint8_t*>(p);
					b.mmapped = true;
					return b;
				}
#endif
				b.ptr = AlignedAlloc64(sz);
				b.mmapped = false;
				return b;
			}
		};

		inline void CpuPause() noexcept
		{
#if defined(__x86_64__) || defined(_M_X64)
			_mm_pause();
#elif defined(__aarch64__)
			asm volatile("yield" ::: "memory");
#elif defined(_M_ARM64)
			__yield();
#endif
		}

		enum class SimdTier : uint8_t
		{
			Scalar = 0,
			SSE2 = 1,
			AVX2 = 2,
			AVX512 = 3,
			NEON = 4,
		};

		SimdTier DetectSimdTier()
		{
			if (const char* env = std::getenv("CEMU_COW_SIMD"); env && *env)
			{
				if (std::strcmp(env, "scalar") == 0) return SimdTier::Scalar;
				if (std::strcmp(env, "sse2") == 0)   return SimdTier::SSE2;
				if (std::strcmp(env, "avx2") == 0)   return SimdTier::AVX2;
				if (std::strcmp(env, "avx512") == 0) return SimdTier::AVX512;
				if (std::strcmp(env, "neon") == 0)   return SimdTier::NEON;
			}
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
			if (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512dq"))
				return SimdTier::AVX512;
			if (__builtin_cpu_supports("avx2"))
				return SimdTier::AVX2;
			return SimdTier::SSE2;
#elif defined(_MSC_VER) && defined(_M_X64)
			int cpuInfo[4] = {};
			__cpuid(cpuInfo, 0);
			const int maxLeaf = cpuInfo[0];
			if (maxLeaf >= 7)
			{
				int leaf1[4] = {};
				__cpuid(leaf1, 1);
				const bool osxsave = (leaf1[2] & (1 << 27)) != 0;
				const bool avx = (leaf1[2] & (1 << 28)) != 0;
				if (osxsave && avx)
				{
					const unsigned long long xcr0 = _xgetbv(0);
					const bool ymmOk = (xcr0 & 0x6ULL) == 0x6ULL;
					const bool zmmOk = (xcr0 & 0xE6ULL) == 0xE6ULL;
					int leaf7[4] = {};
					__cpuidex(leaf7, 7, 0);
					const bool avx2 = (leaf7[1] & (1 << 5)) != 0;
					const bool avx512f = (leaf7[1] & (1 << 16)) != 0;
					const bool avx512dq = (leaf7[1] & (1 << 17)) != 0;
					const bool avx512bw = (leaf7[1] & (1 << 30)) != 0;
					if (zmmOk && avx512f && avx512bw && avx512dq)
						return SimdTier::AVX512;
					if (ymmOk && avx2)
						return SimdTier::AVX2;
				}
			}
			return SimdTier::SSE2;
#elif defined(__aarch64__) || defined(_M_ARM64)
			return SimdTier::NEON;
#else
			return SimdTier::Scalar;
#endif
		}

		bool HasAesHash() noexcept
		{
			static const bool supported = [] {
				if (const char* env = std::getenv("CEMU_COW_AES_HASH"); env && env[0] == '0')
					return false;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
				return __builtin_cpu_supports("aes") && __builtin_cpu_supports("sse4.1");
#elif defined(_MSC_VER) && defined(_M_X64)
				int leaf1[4] = {};
				__cpuid(leaf1, 1);
				return ((leaf1[2] & (1 << 25)) != 0) && ((leaf1[2] & (1 << 19)) != 0); // AES-NI + SSE4.1
#elif (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_FEATURE_AES)
				return true;
#else
				return false;
#endif
			}();
			return supported;
		}

		const char* SimdTierName(SimdTier tier) noexcept
		{
			switch (tier)
			{
			case SimdTier::AVX512: return "AVX-512";
			case SimdTier::AVX2:   return "AVX2";
			case SimdTier::SSE2:   return "SSE2";
			case SimdTier::NEON:   return "NEON";
			default:               return "Scalar";
			}
		}

		// ---- 64-byte granule order-independent XOR hash ----
		// Zero granules return 0 so sparse zero pages contribute nothing to the XOR hash.
		// AES-NI variant runs ~6 cycles in-register with zero store-to-load stalls!
		inline uint64_t HashGranule64_Scalar(uint32_t pageIdx, uint32_t granuleIdx, const uint8_t* p) noexcept
		{
			const uint64_t* w = reinterpret_cast<const uint64_t*>(p);
			if (((w[0] | w[1]) | (w[2] | w[3]) | (w[4] | w[5]) | (w[6] | w[7])) == 0)
				return 0;
			uint64_t h = ((static_cast<uint64_t>(pageIdx) << 6) | granuleIdx) ^ 0x9E3779B97F4A7C15ULL;
			h *= 0xBF58476D1CE4E5B9ULL;
			h ^= h >> 30;
			for (int i = 0; i < 8; ++i)
			{
				h ^= w[i];
				h *= 0x94D049BB133111EBULL;
				h ^= h >> 31;
			}
			return h;
		}

#if defined(__x86_64__) || defined(_M_X64)
		COW_TARGET("aes,sse4.1")
		inline uint64_t HashGranule64_AES_Xmm(uint32_t pageIdx, uint32_t granuleIdx,
		                                      __m128i v0, __m128i v1, __m128i v2, __m128i v3) noexcept
		{
			const __m128i any = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
			if (_mm_testz_si128(any, any))
				return 0;
			const uint64_t tag = (static_cast<uint64_t>(pageIdx) << 6) | granuleIdx;
			const __m128i key = _mm_set_epi64x(
				static_cast<long long>(tag ^ 0x9E3779B97F4A7C15ULL),
				static_cast<long long>(tag * 0xBF58476D1CE4E5B9ULL));
			const __m128i a = _mm_aesenc_si128(_mm_xor_si128(v0, key), v1);
			const __m128i b = _mm_aesenc_si128(_mm_xor_si128(v2, key), v3);
			const __m128i c = _mm_aesenc_si128(_mm_aesenc_si128(a, b), key);
			return static_cast<uint64_t>(_mm_cvtsi128_si64(c)) ^
			       static_cast<uint64_t>(_mm_extract_epi64(c, 1));
		}

		COW_TARGET("aes,sse4.1")
		uint64_t HashGranule64_AES_Mem(uint32_t pageIdx, uint32_t granuleIdx, const uint8_t* p) noexcept
		{
			const __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i*>(p));
			const __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i*>(p + 16));
			const __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i*>(p + 32));
			const __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i*>(p + 48));
			return HashGranule64_AES_Xmm(pageIdx, granuleIdx, v0, v1, v2, v3);
		}

		COW_TARGET("aes,sse4.1")
		uint64_t HashPage4K_AES(uint32_t pageIdx, const uint8_t* p) noexcept
		{
			uint64_t acc = 0;
			for (uint32_t g = 0; g < 64; ++g)
				acc ^= HashGranule64_AES_Mem(pageIdx, g, p + static_cast<size_t>(g) * 64);
			return acc;
		}
#elif (defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_FEATURE_AES)
		// Bit-for-bit identical to x86_64 _mm_aesenc_si128 HashGranule64_AES_Xmm so cross-platform
		// x86_64 <-> Apple Silicon ARM64 GekkoNet checksums match identically!
		inline uint64_t HashGranule64_AES_Neon(uint32_t pageIdx, uint32_t granuleIdx,
		                                       uint8x16_t v0, uint8x16_t v1, uint8x16_t v2, uint8x16_t v3) noexcept
		{
			const uint8x16_t any = vorrq_u8(vorrq_u8(v0, v1), vorrq_u8(v2, v3));
			const uint64x2_t any64 = vreinterpretq_u64_u8(any);
			if ((vgetq_lane_u64(any64, 0) | vgetq_lane_u64(any64, 1)) == 0)
				return 0;
			const uint64_t tag = (static_cast<uint64_t>(pageIdx) << 6) | granuleIdx;
			const uint64x2_t key64 = vcombine_u64(
				vcreate_u64(tag * 0xBF58476D1CE4E5B9ULL),
				vcreate_u64(tag ^ 0x9E3779B97F4A7C15ULL));
			const uint8x16_t key = vreinterpretq_u8_u64(key64);
			const uint8x16_t zero = vdupq_n_u8(0);
			// vaeseq_u8(x, k) = ShiftRows(SubBytes(x ^ k)); vaesmcq_u8 = MixColumns.
			const uint8x16_t a = veorq_u8(vaesmcq_u8(vaeseq_u8(v0, key)), v1);
			const uint8x16_t b = veorq_u8(vaesmcq_u8(vaeseq_u8(v2, key)), v3);
			const uint8x16_t ab = veorq_u8(vaesmcq_u8(vaeseq_u8(a, zero)), b);
			const uint8x16_t c = veorq_u8(vaesmcq_u8(vaeseq_u8(ab, zero)), key);
			const uint64x2_t c64 = vreinterpretq_u64_u8(c);
			return vgetq_lane_u64(c64, 0) ^ vgetq_lane_u64(c64, 1);
		}

		inline uint64_t HashGranule64_AES_Mem(uint32_t pageIdx, uint32_t granuleIdx, const uint8_t* p) noexcept
		{
			return HashGranule64_AES_Neon(pageIdx, granuleIdx,
				vld1q_u8(p), vld1q_u8(p + 16), vld1q_u8(p + 32), vld1q_u8(p + 48));
		}

		uint64_t HashPage4K_AES(uint32_t pageIdx, const uint8_t* p) noexcept
		{
			uint64_t acc = 0;
			for (uint32_t g = 0; g < 64; ++g)
				acc ^= HashGranule64_AES_Mem(pageIdx, g, p + static_cast<size_t>(g) * 64);
			return acc;
		}
#endif

		inline uint64_t HashPage4K(uint32_t pageIdx, const uint8_t* p) noexcept
		{
#if defined(__x86_64__) || defined(_M_X64) || ((defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_FEATURE_AES))
			if (HasAesHash())
				return HashPage4K_AES(pageIdx, p);
#endif
			uint64_t acc = 0;
			for (uint32_t g = 0; g < 64; ++g)
				acc ^= HashGranule64_Scalar(pageIdx, g, p + static_cast<size_t>(g) * 64);
			return acc;
		}

		// ---- Straggler-immune low-latency atomic WorkerPool ----
		// Uses a single m_epoch futex wake (1 syscall, zero TDP bloat) and a Dekker seq_cst
		// (inFlight / epoch) gate so dynamic work-stealing jobs return as soon as all batches
		// complete without waiting for slow-waking sleeping helpers!
		class WorkerPool
		{
		public:
			explicit WorkerPool(int helpers)
				: m_helpers(std::clamp(helpers, 0, static_cast<int>(kMaxParts) - 1))
			{
				m_threads.reserve(static_cast<size_t>(m_helpers));
				for (int i = 0; i < m_helpers; ++i)
					m_threads.emplace_back([this, i] { WorkerLoop(i + 1); });
			}

			~WorkerPool()
			{
				m_stop.store(true, std::memory_order_seq_cst);
				const uint64_t endEpoch = (m_epoch.load(std::memory_order_relaxed) + 2u) & ~uint64_t{1};
				m_epoch.store(endEpoch, std::memory_order_seq_cst);
				m_epoch.notify_all();
				for (auto& th : m_threads)
				{
					if (th.joinable())
						th.join();
				}
			}

			int Parts() const noexcept { return m_helpers + 1; }
			int Helpers() const noexcept { return m_helpers; }

			// Runs `job(0..Parts()-1)` waiting for all lanes (used by static-sharded Restore / Hash).
			void RunParts(const std::function<void(int)>& job)
			{
				if (m_helpers == 0)
				{
					job(0);
					return;
				}
				m_job = &job;
				m_pending.store(m_helpers, std::memory_order_release);
				const uint64_t openEpoch = (m_epoch.load(std::memory_order_relaxed) + 2u) | uint64_t{1};
				m_epoch.store(openEpoch, std::memory_order_seq_cst);
				if (m_sleeping.load(std::memory_order_seq_cst) > 0)
					m_epoch.notify_all();
				job(0);
				while (m_pending.load(std::memory_order_acquire) != 0)
					CpuPause();
				m_epoch.store(openEpoch + 1u, std::memory_order_seq_cst);
				while (m_inFlight.load(std::memory_order_seq_cst) != 0)
					CpuPause();
				m_job = nullptr;
			}

			// Straggler-immune dynamic dispatch: returns as soon as `isWorkDone()` is true and all
			// already-entered helpers exit `job`, without waiting for sleeping stragglers to wake!
			void RunWork(const std::function<void(int)>& job, const std::function<bool()>& isWorkDone)
			{
				if (m_helpers == 0)
				{
					job(0);
					return;
				}
				m_job = &job;
				m_pending.store(0, std::memory_order_relaxed);
				const uint64_t openEpoch = (m_epoch.load(std::memory_order_relaxed) + 2u) | uint64_t{1};
				m_epoch.store(openEpoch, std::memory_order_seq_cst);
				if (m_sleeping.load(std::memory_order_seq_cst) > 0)
					m_epoch.notify_all();
				job(0);
				while (!isWorkDone())
					CpuPause();
				m_epoch.store(openEpoch + 1u, std::memory_order_seq_cst);
				while (m_inFlight.load(std::memory_order_seq_cst) != 0)
					CpuPause();
				m_job = nullptr;
			}

		private:
			void WorkerLoop(int part)
			{
				uint64_t seenOdd = 0;
				while (true)
				{
					uint64_t g = m_epoch.load(std::memory_order_acquire);
					if ((g & 1u) == 0 || g == seenOdd)
					{
						for (int spin = 0; spin < 2048; ++spin)
						{
							CpuPause();
							g = m_epoch.load(std::memory_order_acquire);
							if (m_stop.load(std::memory_order_relaxed) || ((g & 1u) != 0 && g != seenOdd))
								break;
						}
					}
					while (!m_stop.load(std::memory_order_acquire) && ((g & 1u) == 0 || g == seenOdd))
					{
						m_sleeping.fetch_add(1, std::memory_order_seq_cst);
						g = m_epoch.load(std::memory_order_seq_cst);
						if (m_stop.load(std::memory_order_acquire) || ((g & 1u) != 0 && g != seenOdd))
						{
							m_sleeping.fetch_sub(1, std::memory_order_release);
							break;
						}
						m_epoch.wait(g, std::memory_order_acquire);
						m_sleeping.fetch_sub(1, std::memory_order_release);
						g = m_epoch.load(std::memory_order_acquire);
					}
					if (m_stop.load(std::memory_order_acquire))
						return;
					seenOdd = g;

					m_inFlight.fetch_add(1, std::memory_order_seq_cst);
					if (m_epoch.load(std::memory_order_seq_cst) == g && m_job != nullptr)
					{
						(*m_job)(part);
						if (m_pending.load(std::memory_order_relaxed) > 0)
							m_pending.fetch_sub(1, std::memory_order_release);
					}
					m_inFlight.fetch_sub(1, std::memory_order_release);
				}
			}

			int m_helpers = 0;
			std::vector<std::thread> m_threads;
			const std::function<void(int)>* m_job = nullptr;
			std::atomic<uint64_t> m_epoch{0};
			std::atomic<int> m_pending{0};
			std::atomic<int> m_inFlight{0};
			std::atomic<int> m_sleeping{0};
			std::atomic<bool> m_stop{false};
		};

		// ---- Compact recycled delta arenas ----
		struct ByteArena
		{
			uint8_t* buf = nullptr;
			size_t size = 0;
			size_t cap = 0;

			ByteArena() = default;
			ByteArena(const ByteArena&) = delete;
			ByteArena& operator=(const ByteArena&) = delete;
			ByteArena(ByteArena&& o) noexcept : buf(o.buf), size(o.size), cap(o.cap)
			{
				o.buf = nullptr;
				o.size = 0;
				o.cap = 0;
			}
			ByteArena& operator=(ByteArena&& o) noexcept
			{
				if (this != &o)
				{
					AlignedFree64(buf);
					buf = o.buf;
					size = o.size;
					cap = o.cap;
					o.buf = nullptr;
					o.size = 0;
					o.cap = 0;
				}
				return *this;
			}
			~ByteArena() { AlignedFree64(buf); }

			void Reserve(size_t needed)
			{
				if (needed <= cap)
					return;
				size_t newCap = std::max(cap * 2, needed);
				newCap = (newCap + 4095) & ~size_t{4095};
				uint8_t* next = AlignedAlloc64(newCap);
				if (buf && size > 0)
					std::memcpy(next, buf, size);
				AlignedFree64(buf);
				buf = next;
				cap = newCap;
			}

			inline uint8_t* EnsureTail(size_t extra)
			{
				if (size + extra > cap) [[unlikely]]
					Reserve(size + extra);
				return buf + size;
			}

			void Clear() noexcept { size = 0; }
		};

		struct LineDelta
		{
			uint32_t pageIdx;
			uint32_t offset;
			uint64_t mask; // 1 bit per 64-byte granule in the 4 KiB page
		};

		struct WorkerBucket
		{
			std::vector<LineDelta> headers;
			ByteArena payload;

			void Reset() noexcept
			{
				headers.clear();
				payload.Clear();
			}
		};

		struct PageBackup
		{
			uint32_t pageIdx;
			uint8_t* data; // 4096 bytes from m_faultFree (zero malloc in SIGSEGV!)
		};

		struct EpochDelta
		{
			uint64_t id = 0;
			uint64_t savedRamXorHash = 0; // Exact RAM XOR hash AT snapshot `id` (zero hashing on Restore!)
			uint64_t reprotectedAtOpen = 0; // counters.pagesReprotected when this log opened (O(1) preOpenColdPages skip!)
			bool savedRamHashValid = true;
			std::vector<PageBackup> faultEntries;
			std::array<WorkerBucket, kMaxParts> parts;
			uint32_t activeParts = 0;

			void Reset(uint64_t newId, uint64_t ramHash = 0, uint64_t reproCount = 0, bool hashValid = true) noexcept
			{
				id = newId;
				savedRamXorHash = ramHash;
				reprotectedAtOpen = reproCount;
				savedRamHashValid = hashValid;
				faultEntries.clear();
				for (uint32_t i = 0; i < activeParts; ++i)
					parts[i].Reset();
				activeParts = 0;
			}
		};

		struct ShadowEntry
		{
			uint8_t* live;
			uint8_t* shadow;
			uint32_t pageIdx;
			uint8_t heat;
		};

		// ---- Fused Two-Level SIMD Kernels ----
		// 256B coarse -> 64B fine diff + non-temporal undo-arena stream + shadow update + in-register AES-NI hash!

#if defined(__x86_64__) || defined(_M_X64)
		COW_TARGET("avx512f,avx512bw,avx512dq,aes,sse4.1")
		uint64_t ScanAndLogPage4K_AVX512_AES(uint32_t pageIdx, const uint8_t* __restrict live,
		                                     uint8_t* __restrict shadow, uint8_t* __restrict out,
		                                     size_t* __restrict outBytes, uint64_t* __restrict hashDelta)
		{
			uint64_t mask = 0;
			size_t written = 0;
			uint64_t hXor = 0;

			for (uint32_t g = 0; g < 64; g += 4)
			{
				const size_t base = static_cast<size_t>(g) * 64;
				const __m512i l0 = _mm512_load_si512(live + base);
				const __m512i s0 = _mm512_load_si512(shadow + base);
				const __m512i l1 = _mm512_load_si512(live + base + 64);
				const __m512i s1 = _mm512_load_si512(shadow + base + 64);
				const __m512i l2 = _mm512_load_si512(live + base + 128);
				const __m512i s2 = _mm512_load_si512(shadow + base + 128);
				const __m512i l3 = _mm512_load_si512(live + base + 192);
				const __m512i s3 = _mm512_load_si512(shadow + base + 192);

				const __m512i d0 = _mm512_xor_si512(l0, s0);
				const __m512i d1 = _mm512_xor_si512(l1, s1);
				const __m512i d2 = _mm512_xor_si512(l2, s2);
				const __m512i d3 = _mm512_xor_si512(l3, s3);

				const __m512i any = _mm512_or_si512(_mm512_or_si512(d0, d1), _mm512_or_si512(d2, d3));
				if (_mm512_test_epi64_mask(any, any) == 0) [[likely]]
					continue;

#define COMMIT_AVX512_AES(J, LJ, SJ, DJ) \
				do { \
					if (_mm512_test_epi64_mask((DJ), (DJ)) != 0) \
					{ \
						const uint32_t gi = g + (J); \
						const size_t off = base + static_cast<size_t>(J) * 64; \
						mask |= uint64_t{1} << gi; \
						_mm512_store_si512(out + written, (SJ)); \
						_mm512_store_si512(shadow + off, (LJ)); \
						const uint64_t hOld = HashGranule64_AES_Xmm(pageIdx, gi, \
							_mm512_extracti32x4_epi32((SJ), 0), _mm512_extracti32x4_epi32((SJ), 1), \
							_mm512_extracti32x4_epi32((SJ), 2), _mm512_extracti32x4_epi32((SJ), 3)); \
						const uint64_t hNew = HashGranule64_AES_Xmm(pageIdx, gi, \
							_mm512_extracti32x4_epi32((LJ), 0), _mm512_extracti32x4_epi32((LJ), 1), \
							_mm512_extracti32x4_epi32((LJ), 2), _mm512_extracti32x4_epi32((LJ), 3)); \
						hXor ^= hOld ^ hNew; \
						written += 64; \
					} \
				} while (0)
				COMMIT_AVX512_AES(0, l0, s0, d0);
				COMMIT_AVX512_AES(1, l1, s1, d1);
				COMMIT_AVX512_AES(2, l2, s2, d2);
				COMMIT_AVX512_AES(3, l3, s3, d3);
#undef COMMIT_AVX512_AES
			}
			*outBytes = written;
			*hashDelta ^= hXor;
			return mask;
		}

		COW_TARGET("avx512f,avx512bw,avx512dq")
		uint64_t ScanAndLogPage4K_AVX512_ScalarHash(uint32_t pageIdx, const uint8_t* __restrict live,
		                                            uint8_t* __restrict shadow, uint8_t* __restrict out,
		                                            size_t* __restrict outBytes, uint64_t* __restrict hashDelta)
		{
			uint64_t mask = 0;
			size_t written = 0;
			uint64_t hXor = 0;
			for (uint32_t g = 0; g < 64; g += 4)
			{
				const size_t base = static_cast<size_t>(g) * 64;
				const __m512i l0 = _mm512_load_si512(live + base);
				const __m512i s0 = _mm512_load_si512(shadow + base);
				const __m512i l1 = _mm512_load_si512(live + base + 64);
				const __m512i s1 = _mm512_load_si512(shadow + base + 64);
				const __m512i l2 = _mm512_load_si512(live + base + 128);
				const __m512i s2 = _mm512_load_si512(shadow + base + 128);
				const __m512i l3 = _mm512_load_si512(live + base + 192);
				const __m512i s3 = _mm512_load_si512(shadow + base + 192);

				const __m512i d0 = _mm512_xor_si512(l0, s0);
				const __m512i d1 = _mm512_xor_si512(l1, s1);
				const __m512i d2 = _mm512_xor_si512(l2, s2);
				const __m512i d3 = _mm512_xor_si512(l3, s3);

				const __m512i any = _mm512_or_si512(_mm512_or_si512(d0, d1), _mm512_or_si512(d2, d3));
				if (_mm512_test_epi64_mask(any, any) == 0) [[likely]]
					continue;

#define COMMIT_AVX512_SC(J, LJ, SJ, DJ) \
				do { \
					if (_mm512_test_epi64_mask((DJ), (DJ)) != 0) \
					{ \
						const uint32_t gi = g + (J); \
						const size_t off = base + static_cast<size_t>(J) * 64; \
						mask |= uint64_t{1} << gi; \
						hXor ^= HashGranule64_Scalar(pageIdx, gi, shadow + off) ^ HashGranule64_Scalar(pageIdx, gi, live + off); \
						_mm512_store_si512(out + written, (SJ)); \
						_mm512_store_si512(shadow + off, (LJ)); \
						written += 64; \
					} \
				} while (0)
				COMMIT_AVX512_SC(0, l0, s0, d0);
				COMMIT_AVX512_SC(1, l1, s1, d1);
				COMMIT_AVX512_SC(2, l2, s2, d2);
				COMMIT_AVX512_SC(3, l3, s3, d3);
#undef COMMIT_AVX512_SC
			}
			*outBytes = written;
			*hashDelta ^= hXor;
			return mask;
		}

		COW_TARGET("avx512f,avx512bw,avx512dq")
		void RestoreShadow4K_AVX512(uint8_t* __restrict live, const uint8_t* __restrict shadow)
		{
			for (size_t base = 0; base < 4096; base += 256)
			{
				const __m512i l0 = _mm512_load_si512(live + base);
				const __m512i s0 = _mm512_load_si512(shadow + base);
				const __m512i l1 = _mm512_load_si512(live + base + 64);
				const __m512i s1 = _mm512_load_si512(shadow + base + 64);
				const __m512i l2 = _mm512_load_si512(live + base + 128);
				const __m512i s2 = _mm512_load_si512(shadow + base + 128);
				const __m512i l3 = _mm512_load_si512(live + base + 192);
				const __m512i s3 = _mm512_load_si512(shadow + base + 192);

				const __m512i d0 = _mm512_xor_si512(l0, s0);
				const __m512i d1 = _mm512_xor_si512(l1, s1);
				const __m512i d2 = _mm512_xor_si512(l2, s2);
				const __m512i d3 = _mm512_xor_si512(l3, s3);

				const __m512i any = _mm512_or_si512(_mm512_or_si512(d0, d1), _mm512_or_si512(d2, d3));
				if (_mm512_test_epi64_mask(any, any) == 0) [[likely]]
					continue;

				if (_mm512_test_epi64_mask(d0, d0)) _mm512_store_si512(live + base, s0);
				if (_mm512_test_epi64_mask(d1, d1)) _mm512_store_si512(live + base + 64, s1);
				if (_mm512_test_epi64_mask(d2, d2)) _mm512_store_si512(live + base + 128, s2);
				if (_mm512_test_epi64_mask(d3, d3)) _mm512_store_si512(live + base + 192, s3);
			}
		}

		COW_TARGET("avx512f,avx512bw,avx512dq")
		uint64_t ScanAndLogPage4K_AVX512_NoHash(const uint8_t* __restrict live,
		                                        uint8_t* __restrict shadow, uint8_t* __restrict out,
		                                        size_t* __restrict outBytes)
		{
			uint64_t mask = 0;
			size_t written = 0;
			for (uint32_t g = 0; g < 64; g += 4)
			{
				const size_t base = static_cast<size_t>(g) * 64;
				const __m512i l0 = _mm512_load_si512(live + base);
				const __mmask8 k0 = _mm512_cmpneq_epi64_mask(l0, _mm512_load_si512(shadow + base));
				const __m512i l1 = _mm512_load_si512(live + base + 64);
				const __mmask8 k1 = _mm512_cmpneq_epi64_mask(l1, _mm512_load_si512(shadow + base + 64));
				const __m512i l2 = _mm512_load_si512(live + base + 128);
				const __mmask8 k2 = _mm512_cmpneq_epi64_mask(l2, _mm512_load_si512(shadow + base + 128));
				const __m512i l3 = _mm512_load_si512(live + base + 192);
				const __mmask8 k3 = _mm512_cmpneq_epi64_mask(l3, _mm512_load_si512(shadow + base + 192));

				if ((k0 | k1 | k2 | k3) == 0) [[likely]]
					continue;

#define COMMIT_AVX512_NH(J, LJ, KJ) \
				do { \
					if ((KJ) != 0) \
					{ \
						const size_t off = base + static_cast<size_t>(J) * 64; \
						mask |= uint64_t{1} << (g + (J)); \
						const __m512i sj = _mm512_load_si512(shadow + off); \
						_mm512_store_si512(out + written, sj); \
						_mm512_store_si512(shadow + off, (LJ)); \
						written += 64; \
					} \
				} while (0)
				COMMIT_AVX512_NH(0, l0, k0);
				COMMIT_AVX512_NH(1, l1, k1);
				COMMIT_AVX512_NH(2, l2, k2);
				COMMIT_AVX512_NH(3, l3, k3);
#undef COMMIT_AVX512_NH
			}
			*outBytes = written;
			return mask;
		}

		COW_TARGET("avx512f")
		void ApplyLineDeltaFiltered_AVX512(uint64_t fullMask, uint64_t effMask, const uint8_t* __restrict packed,
		                                   uint8_t* __restrict dst1, uint8_t* __restrict dst2) noexcept
		{
			const uint8_t* src = packed;
			if (dst2)
			{
				for (uint64_t m = fullMask; m != 0; m &= m - 1)
				{
					const uint64_t bit = m & (~m + 1);
					if (effMask & bit)
					{
						const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
						const __m512i v = _mm512_load_si512(src);
						_mm512_store_si512(dst1 + off, v);
						_mm512_store_si512(dst2 + off, v);
					}
					src += kGranuleSize;
				}
			}
			else
			{
				for (uint64_t m = fullMask; m != 0; m &= m - 1)
				{
					const uint64_t bit = m & (~m + 1);
					if (effMask & bit)
					{
						const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
						const __m512i v = _mm512_load_si512(src);
						_mm512_store_si512(dst1 + off, v);
					}
					src += kGranuleSize;
				}
			}
		}

		COW_TARGET("avx2")
		uint64_t ScanAndLogPage4K_AVX2_NoHash(const uint8_t* __restrict live,
		                                      uint8_t* __restrict shadow, uint8_t* __restrict out,
		                                      size_t* __restrict outBytes)
		{
			uint64_t mask = 0;
			size_t written = 0;
			for (uint32_t g = 0; g < 64; g += 4)
			{
				const size_t base = static_cast<size_t>(g) * 64;
				__m256i acc = _mm256_xor_si256(
					_mm256_load_si256(reinterpret_cast<const __m256i*>(live + base)),
					_mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base)));
				for (size_t k = 32; k < 256; k += 32)
				{
					acc = _mm256_or_si256(acc, _mm256_xor_si256(
						_mm256_load_si256(reinterpret_cast<const __m256i*>(live + base + k)),
						_mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base + k))));
				}
				if (_mm256_testz_si256(acc, acc)) [[likely]]
					continue;
				for (uint32_t j = 0; j < 4; ++j)
				{
					const size_t off = base + static_cast<size_t>(j) * 64;
					const __m256i l0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(live + off));
					const __m256i s0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off));
					const __m256i l1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(live + off + 32));
					const __m256i s1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off + 32));
					const __m256i diff = _mm256_or_si256(_mm256_xor_si256(l0, s0), _mm256_xor_si256(l1, s1));
					if (!_mm256_testz_si256(diff, diff))
					{
						mask |= uint64_t{1} << (g + j);
						_mm256_store_si256(reinterpret_cast<__m256i*>(out + written), s0);
						_mm256_store_si256(reinterpret_cast<__m256i*>(out + written + 32), s1);
						_mm256_store_si256(reinterpret_cast<__m256i*>(shadow + off), l0);
						_mm256_store_si256(reinterpret_cast<__m256i*>(shadow + off + 32), l1);
						written += 64;
					}
				}
			}
			*outBytes = written;
			return mask;
		}

		COW_TARGET("avx2")
		void ApplyLineDeltaFiltered_AVX2(uint64_t fullMask, uint64_t effMask, const uint8_t* __restrict packed,
		                                 uint8_t* __restrict dst1, uint8_t* __restrict dst2) noexcept
		{
			const uint8_t* src = packed;
			if (dst2)
			{
				for (uint64_t m = fullMask; m != 0; m &= m - 1)
				{
					const uint64_t bit = m & (~m + 1);
					if (effMask & bit)
					{
						const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
						const __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src));
						const __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + 32));
						_mm256_store_si256(reinterpret_cast<__m256i*>(dst1 + off), v0);
						_mm256_store_si256(reinterpret_cast<__m256i*>(dst1 + off + 32), v1);
						_mm256_store_si256(reinterpret_cast<__m256i*>(dst2 + off), v0);
						_mm256_store_si256(reinterpret_cast<__m256i*>(dst2 + off + 32), v1);
					}
					src += kGranuleSize;
				}
			}
			else
			{
				for (uint64_t m = fullMask; m != 0; m &= m - 1)
				{
					const uint64_t bit = m & (~m + 1);
					if (effMask & bit)
					{
						const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
						const __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src));
						const __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + 32));
						_mm256_store_si256(reinterpret_cast<__m256i*>(dst1 + off), v0);
						_mm256_store_si256(reinterpret_cast<__m256i*>(dst1 + off + 32), v1);
					}
					src += kGranuleSize;
				}
			}
		}

		COW_TARGET("avx512f")
		void ApplyLineDelta_AVX512(uint64_t mask, const uint8_t* __restrict packed,
		                             uint8_t* __restrict dst1, uint8_t* __restrict dst2) noexcept
		{
			const uint8_t* src = packed;
			if (dst2)
			{
				for (uint64_t m = mask; m != 0; m &= m - 1)
				{
					const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
					const __m512i v = _mm512_load_si512(src);
					_mm512_store_si512(dst1 + off, v);
					_mm512_store_si512(dst2 + off, v);
					src += kGranuleSize;
				}
			}
			else
			{
				for (uint64_t m = mask; m != 0; m &= m - 1)
				{
					const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
					const __m512i v = _mm512_load_si512(src);
					_mm512_store_si512(dst1 + off, v);
					src += kGranuleSize;
				}
			}
		}

		COW_TARGET("avx2,aes,sse4.1")
		uint64_t ScanAndLogPage4K_AVX2_AES(uint32_t pageIdx, const uint8_t* __restrict live,
		                                   uint8_t* __restrict shadow, uint8_t* __restrict out,
		                                   size_t* __restrict outBytes, uint64_t* __restrict hashDelta)
		{
			uint64_t mask = 0;
			size_t written = 0;
			uint64_t hXor = 0;
			for (uint32_t g = 0; g < 64; g += 4)
			{
				const size_t base = static_cast<size_t>(g) * 64;
				__m256i acc = _mm256_xor_si256(
					_mm256_load_si256(reinterpret_cast<const __m256i*>(live + base)),
					_mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base)));
				for (size_t k = 32; k < 256; k += 32)
				{
					acc = _mm256_or_si256(acc, _mm256_xor_si256(
						_mm256_load_si256(reinterpret_cast<const __m256i*>(live + base + k)),
						_mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base + k))));
				}
				if (_mm256_testz_si256(acc, acc)) [[likely]]
					continue;
				for (uint32_t j = 0; j < 4; ++j)
				{
					const size_t off = base + static_cast<size_t>(j) * 64;
					const __m256i l0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(live + off));
					const __m256i s0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off));
					const __m256i l1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(live + off + 32));
					const __m256i s1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off + 32));
					const __m256i diff = _mm256_or_si256(_mm256_xor_si256(l0, s0), _mm256_xor_si256(l1, s1));
					if (!_mm256_testz_si256(diff, diff))
					{
						const uint32_t gi = g + j;
						mask |= uint64_t{1} << gi;
						_mm256_store_si256(reinterpret_cast<__m256i*>(out + written), s0);
						_mm256_store_si256(reinterpret_cast<__m256i*>(out + written + 32), s1);
						_mm256_store_si256(reinterpret_cast<__m256i*>(shadow + off), l0);
						_mm256_store_si256(reinterpret_cast<__m256i*>(shadow + off + 32), l1);
						const uint64_t hOld = HashGranule64_AES_Xmm(pageIdx, gi,
							_mm256_castsi256_si128(s0), _mm256_extracti128_si256(s0, 1),
							_mm256_castsi256_si128(s1), _mm256_extracti128_si256(s1, 1));
						const uint64_t hNew = HashGranule64_AES_Xmm(pageIdx, gi,
							_mm256_castsi256_si128(l0), _mm256_extracti128_si256(l0, 1),
							_mm256_castsi256_si128(l1), _mm256_extracti128_si256(l1, 1));
						hXor ^= hOld ^ hNew;
						written += 64;
					}
				}
			}
			*outBytes = written;
			*hashDelta ^= hXor;
			return mask;
		}

		COW_TARGET("avx2")
		uint64_t ScanAndLogPage4K_AVX2_ScalarHash(uint32_t pageIdx, const uint8_t* __restrict live,
		                                          uint8_t* __restrict shadow, uint8_t* __restrict out,
		                                          size_t* __restrict outBytes, uint64_t* __restrict hashDelta)
		{
			uint64_t mask = 0;
			size_t written = 0;
			uint64_t hXor = 0;
			for (uint32_t g = 0; g < 64; g += 4)
			{
				const size_t base = static_cast<size_t>(g) * 64;
				__m256i acc = _mm256_xor_si256(
					_mm256_load_si256(reinterpret_cast<const __m256i*>(live + base)),
					_mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base)));
				for (size_t k = 32; k < 256; k += 32)
				{
					acc = _mm256_or_si256(acc, _mm256_xor_si256(
						_mm256_load_si256(reinterpret_cast<const __m256i*>(live + base + k)),
						_mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base + k))));
				}
				if (_mm256_testz_si256(acc, acc)) [[likely]]
					continue;
				for (uint32_t j = 0; j < 4; ++j)
				{
					const size_t off = base + static_cast<size_t>(j) * 64;
					const __m256i l0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(live + off));
					const __m256i s0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off));
					const __m256i l1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(live + off + 32));
					const __m256i s1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off + 32));
					const __m256i diff = _mm256_or_si256(_mm256_xor_si256(l0, s0), _mm256_xor_si256(l1, s1));
					if (!_mm256_testz_si256(diff, diff))
					{
						const uint32_t gi = g + j;
						mask |= uint64_t{1} << gi;
						hXor ^= HashGranule64_Scalar(pageIdx, gi, shadow + off) ^ HashGranule64_Scalar(pageIdx, gi, live + off);
						_mm256_store_si256(reinterpret_cast<__m256i*>(out + written), s0);
						_mm256_store_si256(reinterpret_cast<__m256i*>(out + written + 32), s1);
						_mm256_store_si256(reinterpret_cast<__m256i*>(shadow + off), l0);
						_mm256_store_si256(reinterpret_cast<__m256i*>(shadow + off + 32), l1);
						written += 64;
					}
				}
			}
			*outBytes = written;
			*hashDelta ^= hXor;
			return mask;
		}

		COW_TARGET("avx2")
		void RestoreShadow4K_AVX2(uint8_t* __restrict live, const uint8_t* __restrict shadow)
		{
			for (size_t base = 0; base < 4096; base += 256)
			{
				__m256i acc = _mm256_xor_si256(
					_mm256_load_si256(reinterpret_cast<const __m256i*>(live + base)),
					_mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base)));
				for (size_t k = 32; k < 256; k += 32)
				{
					acc = _mm256_or_si256(acc, _mm256_xor_si256(
						_mm256_load_si256(reinterpret_cast<const __m256i*>(live + base + k)),
						_mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base + k))));
				}
				if (_mm256_testz_si256(acc, acc)) [[likely]]
					continue;
				for (size_t j = 0; j < 256; j += 64)
				{
					const size_t off = base + j;
					const __m256i l0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(live + off));
					const __m256i s0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off));
					const __m256i l1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(live + off + 32));
					const __m256i s1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off + 32));
					const __m256i diff = _mm256_or_si256(_mm256_xor_si256(l0, s0), _mm256_xor_si256(l1, s1));
					if (!_mm256_testz_si256(diff, diff))
					{
						_mm256_store_si256(reinterpret_cast<__m256i*>(live + off), s0);
						_mm256_store_si256(reinterpret_cast<__m256i*>(live + off + 32), s1);
					}
				}
			}
		}

		COW_TARGET("avx2")
		void ApplyLineDelta_AVX2(uint64_t mask, const uint8_t* __restrict packed,
		                           uint8_t* __restrict dst1, uint8_t* __restrict dst2) noexcept
		{
			const uint8_t* src = packed;
			if (dst2)
			{
				for (uint64_t m = mask; m != 0; m &= m - 1)
				{
					const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
					const __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src));
					const __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + 32));
					_mm256_store_si256(reinterpret_cast<__m256i*>(dst1 + off), v0);
					_mm256_store_si256(reinterpret_cast<__m256i*>(dst1 + off + 32), v1);
					_mm256_store_si256(reinterpret_cast<__m256i*>(dst2 + off), v0);
					_mm256_store_si256(reinterpret_cast<__m256i*>(dst2 + off + 32), v1);
					src += kGranuleSize;
				}
			}
			else
			{
				for (uint64_t m = mask; m != 0; m &= m - 1)
				{
					const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
					const __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src));
					const __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + 32));
					_mm256_store_si256(reinterpret_cast<__m256i*>(dst1 + off), v0);
					_mm256_store_si256(reinterpret_cast<__m256i*>(dst1 + off + 32), v1);
					src += kGranuleSize;
				}
			}
		}

		uint64_t ScanAndLogPage4K_SSE2(uint32_t pageIdx, const uint8_t* __restrict live,
		                               uint8_t* __restrict shadow, uint8_t* __restrict out,
		                               size_t* __restrict outBytes, uint64_t* __restrict hashDelta, bool useAes)
		{
			const __m128i zero = _mm_setzero_si128();
			uint64_t mask = 0;
			size_t written = 0;
			uint64_t hXor = 0;
			for (uint32_t g = 0; g < 64; g += 4)
			{
				const size_t base = static_cast<size_t>(g) * 64;
				__m128i acc = _mm_xor_si128(
					_mm_load_si128(reinterpret_cast<const __m128i*>(live + base)),
					_mm_load_si128(reinterpret_cast<const __m128i*>(shadow + base)));
				for (size_t k = 16; k < 256; k += 16)
				{
					acc = _mm_or_si128(acc, _mm_xor_si128(
						_mm_load_si128(reinterpret_cast<const __m128i*>(live + base + k)),
						_mm_load_si128(reinterpret_cast<const __m128i*>(shadow + base + k))));
				}
				if (_mm_movemask_epi8(_mm_cmpeq_epi8(acc, zero)) == 0xFFFF) [[likely]]
					continue;
				for (uint32_t j = 0; j < 4; ++j)
				{
					const size_t off = base + static_cast<size_t>(j) * 64;
					const __m128i l0 = _mm_load_si128(reinterpret_cast<const __m128i*>(live + off));
					const __m128i s0 = _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + off));
					const __m128i l1 = _mm_load_si128(reinterpret_cast<const __m128i*>(live + off + 16));
					const __m128i s1 = _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + off + 16));
					const __m128i l2 = _mm_load_si128(reinterpret_cast<const __m128i*>(live + off + 32));
					const __m128i s2 = _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + off + 32));
					const __m128i l3 = _mm_load_si128(reinterpret_cast<const __m128i*>(live + off + 48));
					const __m128i s3 = _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + off + 48));
					const __m128i diff = _mm_or_si128(
						_mm_or_si128(_mm_xor_si128(l0, s0), _mm_xor_si128(l1, s1)),
						_mm_or_si128(_mm_xor_si128(l2, s2), _mm_xor_si128(l3, s3)));
					if (_mm_movemask_epi8(_mm_cmpeq_epi8(diff, zero)) != 0xFFFF)
					{
						const uint32_t gi = g + j;
						mask |= uint64_t{1} << gi;
						if (useAes)
							hXor ^= HashGranule64_AES_Mem(pageIdx, gi, shadow + off) ^ HashGranule64_AES_Mem(pageIdx, gi, live + off);
						else
							hXor ^= HashGranule64_Scalar(pageIdx, gi, shadow + off) ^ HashGranule64_Scalar(pageIdx, gi, live + off);
						_mm_store_si128(reinterpret_cast<__m128i*>(out + written), s0);
						_mm_store_si128(reinterpret_cast<__m128i*>(out + written + 16), s1);
						_mm_store_si128(reinterpret_cast<__m128i*>(out + written + 32), s2);
						_mm_store_si128(reinterpret_cast<__m128i*>(out + written + 48), s3);
						_mm_store_si128(reinterpret_cast<__m128i*>(shadow + off), l0);
						_mm_store_si128(reinterpret_cast<__m128i*>(shadow + off + 16), l1);
						_mm_store_si128(reinterpret_cast<__m128i*>(shadow + off + 32), l2);
						_mm_store_si128(reinterpret_cast<__m128i*>(shadow + off + 48), l3);
						written += 64;
					}
				}
			}
			*outBytes = written;
			*hashDelta ^= hXor;
			return mask;
		}

		void RestoreShadow4K_SSE2(uint8_t* __restrict live, const uint8_t* __restrict shadow)
		{
			const __m128i zero = _mm_setzero_si128();
			for (size_t base = 0; base < 4096; base += 256)
			{
				__m128i acc = _mm_xor_si128(
					_mm_load_si128(reinterpret_cast<const __m128i*>(live + base)),
					_mm_load_si128(reinterpret_cast<const __m128i*>(shadow + base)));
				for (size_t k = 16; k < 256; k += 16)
				{
					acc = _mm_or_si128(acc, _mm_xor_si128(
						_mm_load_si128(reinterpret_cast<const __m128i*>(live + base + k)),
						_mm_load_si128(reinterpret_cast<const __m128i*>(shadow + base + k))));
				}
				if (_mm_movemask_epi8(_mm_cmpeq_epi8(acc, zero)) == 0xFFFF) [[likely]]
					continue;
				for (size_t j = 0; j < 256; j += 64)
				{
					const size_t off = base + j;
					if (std::memcmp(live + off, shadow + off, 64) != 0)
						std::memcpy(live + off, shadow + off, 64);
				}
			}
		}
#elif defined(__aarch64__) || defined(_M_ARM64)
		uint64_t ScanAndLogPage4K_NEON(uint32_t pageIdx, const uint8_t* __restrict live,
		                               uint8_t* __restrict shadow, uint8_t* __restrict out,
		                               size_t* __restrict outBytes, uint64_t* __restrict hashDelta, bool useAes)
		{
			uint64_t mask = 0;
			size_t written = 0;
			uint64_t hXor = 0;
			for (uint32_t g = 0; g < 64; g += 4)
			{
				const size_t base = static_cast<size_t>(g) * 64;
				uint8x16_t acc = veorq_u8(vld1q_u8(live + base), vld1q_u8(shadow + base));
				for (size_t k = 16; k < 256; k += 16)
					acc = vorrq_u8(acc, veorq_u8(vld1q_u8(live + base + k), vld1q_u8(shadow + base + k)));
				const uint64x2_t acc64 = vreinterpretq_u64_u8(acc);
				if ((vgetq_lane_u64(acc64, 0) | vgetq_lane_u64(acc64, 1)) == 0) [[likely]]
					continue;
				for (uint32_t j = 0; j < 4; ++j)
				{
					const size_t off = base + static_cast<size_t>(j) * 64;
					const uint8x16_t l0 = vld1q_u8(live + off);
					const uint8x16_t s0 = vld1q_u8(shadow + off);
					const uint8x16_t l1 = vld1q_u8(live + off + 16);
					const uint8x16_t s1 = vld1q_u8(shadow + off + 16);
					const uint8x16_t l2 = vld1q_u8(live + off + 32);
					const uint8x16_t s2 = vld1q_u8(shadow + off + 32);
					const uint8x16_t l3 = vld1q_u8(live + off + 48);
					const uint8x16_t s3 = vld1q_u8(shadow + off + 48);
					const uint8x16_t diff = vorrq_u8(
						vorrq_u8(veorq_u8(l0, s0), veorq_u8(l1, s1)),
						vorrq_u8(veorq_u8(l2, s2), veorq_u8(l3, s3)));
					const uint64x2_t d64 = vreinterpretq_u64_u8(diff);
					if ((vgetq_lane_u64(d64, 0) | vgetq_lane_u64(d64, 1)) != 0)
					{
						const uint32_t gi = g + j;
						mask |= uint64_t{1} << gi;
						vst1q_u8(out + written, s0);
						vst1q_u8(out + written + 16, s1);
						vst1q_u8(out + written + 32, s2);
						vst1q_u8(out + written + 48, s3);
						vst1q_u8(shadow + off, l0);
						vst1q_u8(shadow + off + 16, l1);
						vst1q_u8(shadow + off + 32, l2);
						vst1q_u8(shadow + off + 48, l3);
#if defined(__ARM_FEATURE_AES)
						if (useAes)
							hXor ^= HashGranule64_AES_Neon(pageIdx, gi, s0, s1, s2, s3) ^
							        HashGranule64_AES_Neon(pageIdx, gi, l0, l1, l2, l3);
						else
#endif
							hXor ^= HashGranule64_Scalar(pageIdx, gi, out + written) ^
							        HashGranule64_Scalar(pageIdx, gi, live + off);
						written += 64;
					}
				}
			}
			(void)useAes;
			*outBytes = written;
			*hashDelta ^= hXor;
			return mask;
		}

		void RestoreShadow4K_NEON(uint8_t* __restrict live, const uint8_t* __restrict shadow)
		{
			for (size_t base = 0; base < 4096; base += 256)
			{
				uint8x16_t acc = veorq_u8(vld1q_u8(live + base), vld1q_u8(shadow + base));
				for (size_t k = 16; k < 256; k += 16)
					acc = vorrq_u8(acc, veorq_u8(vld1q_u8(live + base + k), vld1q_u8(shadow + base + k)));
				const uint64x2_t acc64 = vreinterpretq_u64_u8(acc);
				if ((vgetq_lane_u64(acc64, 0) | vgetq_lane_u64(acc64, 1)) == 0) [[likely]]
					continue;
				for (size_t j = 0; j < 256; j += 64)
				{
					const size_t off = base + j;
					const uint8x16_t s0 = vld1q_u8(shadow + off);
					const uint8x16_t s1 = vld1q_u8(shadow + off + 16);
					const uint8x16_t s2 = vld1q_u8(shadow + off + 32);
					const uint8x16_t s3 = vld1q_u8(shadow + off + 48);
					vst1q_u8(live + off, s0);
					vst1q_u8(live + off + 16, s1);
					vst1q_u8(live + off + 32, s2);
					vst1q_u8(live + off + 48, s3);
				}
			}
		}

		void ApplyLineDelta_NEON(uint64_t mask, const uint8_t* __restrict packed,
		                         uint8_t* __restrict dst1, uint8_t* __restrict dst2) noexcept
		{
			const uint8_t* src = packed;
			if (dst2)
			{
				for (uint64_t m = mask; m != 0; m &= m - 1)
				{
					const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
					const uint8x16_t v0 = vld1q_u8(src);
					const uint8x16_t v1 = vld1q_u8(src + 16);
					const uint8x16_t v2 = vld1q_u8(src + 32);
					const uint8x16_t v3 = vld1q_u8(src + 48);
					vst1q_u8(dst1 + off, v0);
					vst1q_u8(dst1 + off + 16, v1);
					vst1q_u8(dst1 + off + 32, v2);
					vst1q_u8(dst1 + off + 48, v3);
					vst1q_u8(dst2 + off, v0);
					vst1q_u8(dst2 + off + 16, v1);
					vst1q_u8(dst2 + off + 32, v2);
					vst1q_u8(dst2 + off + 48, v3);
					src += kGranuleSize;
				}
			}
			else
			{
				for (uint64_t m = mask; m != 0; m &= m - 1)
				{
					const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
					vst1q_u8(dst1 + off, vld1q_u8(src));
					vst1q_u8(dst1 + off + 16, vld1q_u8(src + 16));
					vst1q_u8(dst1 + off + 32, vld1q_u8(src + 32));
					vst1q_u8(dst1 + off + 48, vld1q_u8(src + 48));
					src += kGranuleSize;
				}
			}
		}
#endif

		uint64_t ScanAndLogPage4K_Scalar(uint32_t pageIdx, const uint8_t* __restrict live,
		                                 uint8_t* __restrict shadow, uint8_t* __restrict out,
		                                 size_t* __restrict outBytes, uint64_t* __restrict hashDelta, bool useAes)
		{
			uint64_t mask = 0;
			size_t written = 0;
			uint64_t hXor = 0;
			for (uint32_t g = 0; g < 64; ++g)
			{
				const size_t off = static_cast<size_t>(g) * 64;
				if (std::memcmp(live + off, shadow + off, 64) != 0)
				{
					mask |= uint64_t{1} << g;
#if defined(__x86_64__) || defined(_M_X64) || ((defined(__aarch64__) || defined(_M_ARM64)) && defined(__ARM_FEATURE_AES))
					if (useAes)
						hXor ^= HashGranule64_AES_Mem(pageIdx, g, shadow + off) ^ HashGranule64_AES_Mem(pageIdx, g, live + off);
					else
#endif
						hXor ^= HashGranule64_Scalar(pageIdx, g, shadow + off) ^ HashGranule64_Scalar(pageIdx, g, live + off);
					std::memcpy(out + written, shadow + off, 64);
					std::memcpy(shadow + off, live + off, 64);
					written += 64;
				}
			}
			(void)useAes;
			*outBytes = written;
			*hashDelta ^= hXor;
			return mask;
		}

		void RestoreShadow4K_Scalar(uint8_t* __restrict live, const uint8_t* __restrict shadow)
		{
			if (std::memcmp(live, shadow, kPageSize) != 0)
				std::memcpy(live, shadow, kPageSize);
		}

		void ApplyLineDelta_Scalar(uint64_t mask, const uint8_t* __restrict packed,
		                             uint8_t* __restrict dst1, uint8_t* __restrict dst2) noexcept
		{
			const uint8_t* src = packed;
			for (uint64_t m = mask; m != 0; m &= m - 1)
			{
				const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
				std::memcpy(dst1 + off, src, kGranuleSize);
				if (dst2)
					std::memcpy(dst2 + off, src, kGranuleSize);
				src += kGranuleSize;
			}
		}

		uint64_t ScanAndLogPage4K_Scalar_NoHash(const uint8_t* __restrict live,
		                                        uint8_t* __restrict shadow, uint8_t* __restrict out,
		                                        size_t* __restrict outBytes)
		{
			uint64_t mask = 0;
			size_t written = 0;
			for (uint32_t g = 0; g < 64; ++g)
			{
				const size_t off = static_cast<size_t>(g) * 64;
				if (std::memcmp(live + off, shadow + off, 64) != 0)
				{
					mask |= uint64_t{1} << g;
					std::memcpy(out + written, shadow + off, 64);
					std::memcpy(shadow + off, live + off, 64);
					written += 64;
				}
			}
			*outBytes = written;
			return mask;
		}

		void ApplyLineDeltaFiltered_Scalar(uint64_t fullMask, uint64_t effMask, const uint8_t* __restrict packed,
		                                   uint8_t* __restrict dst1, uint8_t* __restrict dst2) noexcept
		{
			const uint8_t* src = packed;
			for (uint64_t m = fullMask; m != 0; m &= m - 1)
			{
				const uint64_t bit = m & (~m + 1);
				if (effMask & bit)
				{
					const size_t off = static_cast<size_t>(std::countr_zero(m)) * kGranuleSize;
					std::memcpy(dst1 + off, src, kGranuleSize);
					if (dst2)
						std::memcpy(dst2 + off, src, kGranuleSize);
				}
				src += kGranuleSize;
			}
		}
	} // namespace

	struct CowTracker::Impl
	{
		// Async-signal-safe spinlock (never blocks on futex inside SIGSEGV)
		std::atomic_flag faultSpin = ATOMIC_FLAG_INIT;
		std::atomic<bool> armed{false};
		uint8_t* memBase = nullptr;
		std::vector<WritableSpan> spans;
		size_t hostPageSize = kPageSize;
		uint32_t pagesPerHostPage = 1;
#if defined(__linux__)
		int pagemapFd = -1;
#endif

		// Config knobs
		SimdTier simdTier = SimdTier::AVX2;
		bool useAesHash = true;
		uint8_t heatAfterFault = 45;
		uint8_t heatWhileChanging = 60;
		size_t coolMaxPerFrame = 64;
		int diffHelpers = 3;
		std::unique_ptr<WorkerPool> pool;

		// Flat per-4KiB-page metadata over 4 GiB guest space (1,048,576 pages).
		std::array<uint64_t, kBitWords> trackedBits{};
		std::array<std::atomic<uint64_t>, kBitWords> openBits{};
		std::vector<uint8_t*> shadowPtr;
		std::vector<uint8_t> heat;
		std::vector<uint8_t> coolCount; // Pages cooled once and re-faulted get pinned (heat=255) to prevent thrash!
		std::vector<uint64_t> faultRecordedIn;
		std::vector<const uint8_t*> faultRecordedPtr;
		std::vector<uint64_t> restoreAppliedMask;
		std::array<std::vector<uint32_t>, kMaxParts> restoreTouchedPages;

		// Hot shadowed pages (sorted by pageIdx) & newly faulted unshadowed pages
		std::vector<ShadowEntry> hotPages;
		std::vector<uint32_t> openUnshadowed;
		std::vector<uint32_t> coldScratch;

		// Snapshot undo log ring & recycled pools (zero per-frame heap churn!)
		std::deque<std::unique_ptr<EpochDelta>> logs;
		std::vector<std::unique_ptr<EpochDelta>> freeLogs;
		std::vector<AlignedPtr> faultBlocks;
		std::vector<uint8_t*> faultFree;
		std::vector<HugeBlock> shadowBlocks;
		std::vector<uint8_t*> shadowFree;

		uint64_t nextSnapId = 1;
		uint64_t ramXorHash = 0;
		bool ramHashValid = true;
		std::atomic<uint32_t> faultsSincePrev{0};
		std::atomic<uint32_t> faultOverflowCount{0};
		bool dirtySinceSnapshot = true;
		CowCounters counters{};

		// Optional per-4KiB-page dirty-region heatmap (allocated only when CEMU_COW_HEATMAP_OUT is set)
		bool heatmapEnabled = false;
		uint64_t heatmapNormalSnaps = 0;
		uint64_t heatmapResimSnaps = 0;
		std::vector<uint32_t> hmNormalFrames;
		std::vector<uint64_t> hmNormalBytes;
		std::vector<uint32_t> hmResimFrames;
		std::vector<uint64_t> hmResimBytes;

#if defined(__linux__) || defined(__APPLE__)
		struct sigaction prevSegvAction{};
		bool segvInstalled = false;
#if defined(__APPLE__)
		struct sigaction prevBusAction{};
		bool busInstalled = false;
#endif
#elif defined(_WIN32)
		void* vehHandle = nullptr;
#endif

		static void ProtectRange(uint8_t* addr, size_t len, bool writable) noexcept
		{
			if (len == 0)
				return;
#if defined(__linux__) || defined(__APPLE__)
			::mprotect(addr, len, writable ? (PROT_READ | PROT_WRITE) : PROT_READ);
#elif defined(_WIN32)
			const DWORD prot = writable ? PAGE_READWRITE : PAGE_READONLY;
			uint8_t* cur = addr;
			uint8_t* const end = addr + len;
			while (cur < end)
			{
				MEMORY_BASIC_INFORMATION mbi{};
				if (::VirtualQuery(cur, &mbi, sizeof(mbi)) == 0)
					break;
				uint8_t* regEnd = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
				uint8_t* chunkEnd = (regEnd < end) ? regEnd : end;
				if (mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_NOACCESS) == 0 && (mbi.Protect & PAGE_GUARD) == 0)
				{
					DWORD oldProt = 0;
					::VirtualProtect(cur, static_cast<size_t>(chunkEnd - cur), prot, &oldProt);
				}
				if (chunkEnd <= cur)
					break;
				cur = chunkEnd;
			}
#else
			(void)addr;
			(void)len;
			(void)writable;
#endif
		}

		inline void LockFault() noexcept
		{
			while (faultSpin.test_and_set(std::memory_order_acquire))
				CpuPause();
		}
		inline void UnlockFault() noexcept
		{
			faultSpin.clear(std::memory_order_release);
		}

		inline bool IsTracked(uint32_t pageIdx) const noexcept
		{
			return (trackedBits[pageIdx >> 6] & (uint64_t{1} << (pageIdx & 63))) != 0;
		}
		inline bool IsOpen(uint32_t pageIdx) const noexcept
		{
			return (openBits[pageIdx >> 6].load(std::memory_order_acquire) & (uint64_t{1} << (pageIdx & 63))) != 0;
		}
		inline void SetOpen(uint32_t pageIdx) noexcept
		{
			openBits[pageIdx >> 6].fetch_or(uint64_t{1} << (pageIdx & 63), std::memory_order_release);
		}
		inline void ClearOpen(uint32_t pageIdx) noexcept
		{
			openBits[pageIdx >> 6].fetch_and(~(uint64_t{1} << (pageIdx & 63)), std::memory_order_release);
		}

		void ReserveFaultBuffers(size_t minFree)
		{
			constexpr size_t kBlockPages = 128;
			while (faultFree.size() < minFree)
			{
				faultBlocks.emplace_back(AlignedAlloc64(kBlockPages * kPageSize));
				uint8_t* blk = faultBlocks.back().get();
				// Push in reverse so sequential pops hand out sequential addresses!
				for (size_t i = kBlockPages; i-- > 0;)
					faultFree.push_back(blk + i * kPageSize);
			}
		}

		uint8_t* TakeShadow()
		{
			if (shadowFree.empty())
			{
				// 512 x 4 KiB = 2 MiB THP-backed slab so ~2,400 shadow pages use ~5 TLB entries instead of 2,400.
				constexpr size_t kBlockPages = 512;
				shadowBlocks.emplace_back(HugeBlock::Alloc(kBlockPages * kPageSize));
				uint8_t* blk = shadowBlocks.back().ptr;
				// Push in reverse so sequential pops hand out contiguous shadow addresses!
				for (size_t i = kBlockPages; i-- > 0;)
					shadowFree.push_back(blk + i * kPageSize);
			}
			uint8_t* p = shadowFree.back();
			shadowFree.pop_back();
			return p;
		}

		std::unique_ptr<EpochDelta> TakeLog(uint64_t id, uint64_t ramHash, uint64_t reproCount = 0, bool hashValid = true)
		{
			std::unique_ptr<EpochDelta> log;
			if (!freeLogs.empty())
			{
				log = std::move(freeLogs.back());
				freeLogs.pop_back();
			}
			else
			{
				log = std::make_unique<EpochDelta>();
				log->faultEntries.reserve(kFaultReservePages);
			}
			log->Reset(id, ramHash, reproCount, hashValid);
			if (log->faultEntries.capacity() < kFaultReservePages)
				log->faultEntries.reserve(kFaultReservePages);
			return log;
		}

		void RecycleLog(std::unique_ptr<EpochDelta> log)
		{
			if (!log)
				return;
			for (const PageBackup& fe : log->faultEntries)
				faultFree.push_back(fe.data);
			log->Reset(0, 0);
			freeLogs.push_back(std::move(log));
		}

		void ClearFaultRecordedMarks(const EpochDelta& log)
		{
			const uint64_t id = log.id;
			for (const PageBackup& fe : log.faultEntries)
			{
				if (faultRecordedIn[fe.pageIdx] == id)
				{
					faultRecordedIn[fe.pageIdx] = 0;
					faultRecordedPtr[fe.pageIdx] = nullptr;
				}
			}
		}

		void ReprotectPages(const std::vector<uint32_t>& sortedPages)
		{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
			if (pagesPerHostPage == 1)
			{
				size_t i = 0;
				const size_t n = sortedPages.size();
				while (i < n)
				{
					const uint32_t p0 = sortedPages[i];
					size_t j = i + 1;
					while (j < n && sortedPages[j] == sortedPages[j - 1] + 1)
						++j;
					const size_t count = j - i;
					ProtectRange(memBase + (static_cast<size_t>(p0) << 12), count * kPageSize, false);
					for (size_t k = i; k < j; ++k)
						ClearOpen(sortedPages[k]);
					counters.pagesReprotected += count;
					i = j;
				}
			}
			else
			{
				// Host OS page spans multiple 4KiB logical pages (e.g. 16KiB Apple Silicon):
				// only reprotect a host page once every tracked 4KiB subpage inside it is cold.
				const uint32_t mask = ~(pagesPerHostPage - 1u);
				uint32_t lastGroup = ~uint32_t{0};
				for (uint32_t pg : sortedPages)
				{
					const uint32_t groupBase = pg & mask;
					if (groupBase == lastGroup)
						continue;
					lastGroup = groupBase;
					bool allCold = true;
					for (uint32_t sub = 0; sub < pagesPerHostPage; ++sub)
					{
						const uint32_t p = groupBase + sub;
						if (!IsTracked(p) || shadowPtr[p] != nullptr || heat[p] != 0)
						{
							allCold = false;
							break;
						}
					}
					if (!allCold)
						continue;
					ProtectRange(memBase + (static_cast<size_t>(groupBase) << 12), hostPageSize, false);
					for (uint32_t sub = 0; sub < pagesPerHostPage; ++sub)
					{
						const uint32_t p = groupBase + sub;
						if (IsTracked(p))
						{
							ClearOpen(p);
							++counters.pagesReprotected;
						}
					}
				}
			}
#else
			(void)sortedPages;
#endif
		}

		// Signal/VEH-safe fault / host-write opener (MUST NOT allocate heap memory!)
		bool OpenPageSignalSafe(uint32_t pageIdx, bool recordFault)
		{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
			if (!IsTracked(pageIdx))
				return false;
			if (IsOpen(pageIdx))
				return true;

			LockFault();
			if (IsOpen(pageIdx))
			{
				UnlockFault();
				return true;
			}

			const uint32_t groupBase = (pagesPerHostPage > 1) ? (pageIdx & ~(pagesPerHostPage - 1u)) : pageIdx;
			const uint32_t groupEnd = groupBase + pagesPerHostPage;
			if (recordFault && !logs.empty())
			{
				EpochDelta& newest = *logs.back();
				for (uint32_t p = groupBase; p < groupEnd; ++p)
				{
					if (!IsTracked(p) || IsOpen(p) || shadowPtr[p] != nullptr)
						continue;
					if (faultRecordedIn[p] != newest.id)
					{
						if (!faultFree.empty() && newest.faultEntries.size() < newest.faultEntries.capacity())
						{
							uint8_t* buf = faultFree.back();
							faultFree.pop_back();
							std::memcpy(buf, memBase + (static_cast<size_t>(p) << 12), kPageSize);
							newest.faultEntries.push_back(PageBackup{p, buf});
							faultRecordedIn[p] = newest.id;
							faultRecordedPtr[p] = buf;
						}
						else
						{
							faultOverflowCount.fetch_add(1, std::memory_order_relaxed);
						}
					}
				}
			}

			ProtectRange(memBase + (static_cast<size_t>(groupBase) << 12), hostPageSize, true);
			for (uint32_t p = groupBase; p < groupEnd; ++p)
			{
				if (!IsTracked(p) || IsOpen(p))
					continue;
				SetOpen(p);
				if (!shadowPtr[p])
				{
					// If this page was previously cooled and re-faulted, pin it permanently hot (heat=255)
					// so periodic pages never thrash mprotect/SIGSEGV while one-shot pages stay cold!
					heat[p] = (coolCount[p] > 0) ? uint8_t{255} : heatAfterFault;
					if (openUnshadowed.size() < openUnshadowed.capacity())
						openUnshadowed.push_back(p);
					else
						faultOverflowCount.fetch_add(1, std::memory_order_relaxed);
				}
			}
			dirtySinceSnapshot = true;
			UnlockFault();
			return true;
#else
			(void)pageIdx;
			(void)recordFault;
			return false;
#endif
		}

		// Sort openUnshadowed BEFORE shadow allocation so contiguous live pages get contiguous shadow slabs,
		// then O(N) inplace_merge into already-sorted hotPages!
		void PromoteOpenUnshadowed(uint8_t defaultHeat)
		{
			if (openUnshadowed.empty())
				return;
			std::sort(openUnshadowed.begin(), openUnshadowed.end());
			const size_t oldCount = hotPages.size();
			for (uint32_t pg : openUnshadowed)
			{
				if (shadowPtr[pg])
					continue;
				uint8_t* live = memBase + (static_cast<size_t>(pg) << 12);
				uint8_t* shad = TakeShadow();
				std::memcpy(shad, live, kPageSize);
				shadowPtr[pg] = shad;
				const uint8_t h = heat[pg] > 0 ? heat[pg] : defaultHeat;
				hotPages.push_back(ShadowEntry{live, shad, pg, h});
				++counters.pagesPromoted;
			}
			openUnshadowed.clear();
			if (hotPages.size() > oldCount && oldCount > 0)
			{
				std::inplace_merge(hotPages.begin(), hotPages.begin() + static_cast<ptrdiff_t>(oldCount), hotPages.end(),
					[](const ShadowEntry& a, const ShadowEntry& b) { return a.pageIdx < b.pageIdx; });
			}
		}

		uint64_t FusedDiffPage(uint32_t pageIdx, const uint8_t* live, uint8_t* shadow,
		                       uint8_t* out, size_t* outBytes, uint64_t* hashDelta, bool computeHash) const
		{
			if (!computeHash)
			{
#if defined(__x86_64__) || defined(_M_X64)
				switch (simdTier)
				{
				case SimdTier::AVX512:
					return ScanAndLogPage4K_AVX512_NoHash(live, shadow, out, outBytes);
				case SimdTier::AVX2:
					return ScanAndLogPage4K_AVX2_NoHash(live, shadow, out, outBytes);
				default:
					break;
				}
#endif
				return ScanAndLogPage4K_Scalar_NoHash(live, shadow, out, outBytes);
			}
#if defined(__x86_64__) || defined(_M_X64)
			switch (simdTier)
			{
			case SimdTier::AVX512:
				return useAesHash
					? ScanAndLogPage4K_AVX512_AES(pageIdx, live, shadow, out, outBytes, hashDelta)
					: ScanAndLogPage4K_AVX512_ScalarHash(pageIdx, live, shadow, out, outBytes, hashDelta);
			case SimdTier::AVX2:
				return useAesHash
					? ScanAndLogPage4K_AVX2_AES(pageIdx, live, shadow, out, outBytes, hashDelta)
					: ScanAndLogPage4K_AVX2_ScalarHash(pageIdx, live, shadow, out, outBytes, hashDelta);
			case SimdTier::SSE2:
				return ScanAndLogPage4K_SSE2(pageIdx, live, shadow, out, outBytes, hashDelta, useAesHash);
			default:
				break;
			}
#elif defined(__aarch64__) || defined(_M_ARM64)
			if (simdTier == SimdTier::NEON)
				return ScanAndLogPage4K_NEON(pageIdx, live, shadow, out, outBytes, hashDelta, useAesHash);
#endif
			return ScanAndLogPage4K_Scalar(pageIdx, live, shadow, out, outBytes, hashDelta, useAesHash);
		}

		void SyncShadowToLive(uint8_t* live, const uint8_t* shadow) const
		{
#if defined(__x86_64__) || defined(_M_X64)
			switch (simdTier)
			{
			case SimdTier::AVX512:
				RestoreShadow4K_AVX512(live, shadow);
				return;
			case SimdTier::AVX2:
				RestoreShadow4K_AVX2(live, shadow);
				return;
			case SimdTier::SSE2:
				RestoreShadow4K_SSE2(live, shadow);
				return;
			default:
				break;
			}
#elif defined(__aarch64__) || defined(_M_ARM64)
			if (simdTier == SimdTier::NEON)
			{
				RestoreShadow4K_NEON(live, shadow);
				return;
			}
#endif
			RestoreShadow4K_Scalar(live, shadow);
		}

		// Zero-hash SIMD packed 64B granule apply (used by Restore — hash restored in O(1) from savedRamXorHash!)
		void ApplyLineDelta(uint64_t mask, const uint8_t* packed,
		                            uint8_t* dst1, uint8_t* dst2) const noexcept
		{
#if defined(__x86_64__) || defined(_M_X64)
			switch (simdTier)
			{
			case SimdTier::AVX512:
				ApplyLineDelta_AVX512(mask, packed, dst1, dst2);
				return;
			case SimdTier::AVX2:
				ApplyLineDelta_AVX2(mask, packed, dst1, dst2);
				return;
			default:
				break;
			}
#elif defined(__aarch64__) || defined(_M_ARM64)
			if (simdTier == SimdTier::NEON)
			{
				ApplyLineDelta_NEON(mask, packed, dst1, dst2);
				return;
			}
#endif
			ApplyLineDelta_Scalar(mask, packed, dst1, dst2);
		}

		void ApplyLineDeltaFiltered(uint64_t fullMask, uint64_t effMask, const uint8_t* packed,
		                            uint8_t* dst1, uint8_t* dst2) const noexcept
		{
			if (effMask == fullMask)
			{
				ApplyLineDelta(fullMask, packed, dst1, dst2);
				return;
			}
#if defined(__x86_64__) || defined(_M_X64)
			switch (simdTier)
			{
			case SimdTier::AVX512:
				ApplyLineDeltaFiltered_AVX512(fullMask, effMask, packed, dst1, dst2);
				return;
			case SimdTier::AVX2:
				ApplyLineDeltaFiltered_AVX2(fullMask, effMask, packed, dst1, dst2);
				return;
			default:
				break;
			}
#endif
			ApplyLineDeltaFiltered_Scalar(fullMask, effMask, packed, dst1, dst2);
		}
	};

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
	static std::atomic<CowTracker::Impl*> g_activeFaultImpl{nullptr};
#endif

#if defined(__linux__) || defined(__APPLE__)
	static void CowSignalHandler(int sig, siginfo_t* si, void* uctx)
	{
		CowTracker::Impl* impl = g_activeFaultImpl.load(std::memory_order_acquire);
		if (impl && impl->armed.load(std::memory_order_relaxed) && si)
		{
			const uintptr_t addr = reinterpret_cast<uintptr_t>(si->si_addr);
			const uintptr_t base = reinterpret_cast<uintptr_t>(impl->memBase);
			if (addr >= base && addr < base + 0x100000000ULL)
			{
				const uint32_t pageIdx = static_cast<uint32_t>((addr - base) >> 12);
				if (impl->OpenPageSignalSafe(pageIdx, true))
				{
					impl->faultsSincePrev.fetch_add(1, std::memory_order_relaxed);
					return;
				}
			}
		}
		if (impl)
		{
			const struct sigaction* prev = nullptr;
			if (sig == SIGSEGV && impl->segvInstalled)
				prev = &impl->prevSegvAction;
#if defined(__APPLE__)
			else if (sig == SIGBUS && impl->busInstalled)
				prev = &impl->prevBusAction;
#endif
			if (prev)
			{
				if ((prev->sa_flags & SA_SIGINFO) && prev->sa_sigaction)
				{
					prev->sa_sigaction(sig, si, uctx);
					return;
				}
				if (prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN && prev->sa_handler != nullptr)
				{
					prev->sa_handler(sig);
					return;
				}
			}
		}
		::signal(sig, SIG_DFL);
		::raise(sig);
	}
#elif defined(_WIN32)
	static LONG CALLBACK CowVehHandler(EXCEPTION_POINTERS* ep)
	{
		if (ep && ep->ExceptionRecord &&
			ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
			ep->ExceptionRecord->NumberParameters >= 2 &&
			ep->ExceptionRecord->ExceptionInformation[0] == 1) // 1 == write access violation
		{
			CowTracker::Impl* impl = g_activeFaultImpl.load(std::memory_order_acquire);
			if (impl && impl->armed.load(std::memory_order_relaxed))
			{
				const uintptr_t addr = static_cast<uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1]);
				const uintptr_t base = reinterpret_cast<uintptr_t>(impl->memBase);
				if (addr >= base && addr < base + 0x100000000ULL)
				{
					const uint32_t pageIdx = static_cast<uint32_t>((addr - base) >> 12);
					if (impl->OpenPageSignalSafe(pageIdx, true))
					{
						impl->faultsSincePrev.fetch_add(1, std::memory_order_relaxed);
						return EXCEPTION_CONTINUE_EXECUTION;
					}
				}
			}
		}
		return EXCEPTION_CONTINUE_SEARCH;
	}
#endif

	CowTracker::CowTracker() : m_impl(new Impl()) {}
	CowTracker::~CowTracker()
	{
		Shutdown();
		delete m_impl;
	}

	uint64_t CowTracker::Init(uint8_t* memBase, const std::vector<WritableSpan>& spans)
	{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		Impl& t = *m_impl;
		if (t.armed.load(std::memory_order_acquire))
			Shutdown();

		const uint64_t t0 = NowNs();
		t.memBase = memBase;
		t.spans = spans;
#if defined(_WIN32)
		SYSTEM_INFO sysInfo{};
		::GetSystemInfo(&sysInfo);
		t.hostPageSize = std::max<size_t>(kPageSize, static_cast<size_t>(sysInfo.dwPageSize));
#else
		const long osPageSize = ::sysconf(_SC_PAGESIZE);
		t.hostPageSize = std::max<size_t>(kPageSize, osPageSize > 0 ? static_cast<size_t>(osPageSize) : kPageSize);
#endif
		t.pagesPerHostPage = static_cast<uint32_t>(std::max<size_t>(1, t.hostPageSize / kPageSize));
		t.simdTier = DetectSimdTier();
		t.useAesHash = HasAesHash();
		t.heatAfterFault = static_cast<uint8_t>(EnvInt("CEMU_COW_FAULT_HEAT", 60, 1, 254));
		t.heatWhileChanging = static_cast<uint8_t>(EnvInt("CEMU_COW_HEAT", 90, 1, 254));
		t.coolMaxPerFrame = static_cast<size_t>(EnvInt("CEMU_COW_COOL_MAX", 256, 0, 4096));
		const int hw = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
		// Portable scaling: 3T on 4c/8t, 4T on 6c/12t, capped at 6T (caller + 5 helpers) on 8c+
		// to leave headroom for Latte GPU / audio / OS without SMT oversubscription or boost drop.
		const int defaultTotal = std::clamp((hw + 2) / 3, 2, 6);
		const int defaultHelpers = std::max(0, defaultTotal - 1);
		t.diffHelpers = EnvInt("CEMU_COW_DIFF_THREADS", defaultHelpers, 0, static_cast<int>(kMaxParts) - 1);
		t.pool = std::make_unique<WorkerPool>(t.diffHelpers);

#if defined(__linux__)
		t.pagemapFd = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
		if (t.pagemapFd < 0)
		{
			cemuLog_log(LogType::Force, "[RollbackCow] Failed to open /proc/self/pagemap");
			return 0;
		}
#endif

		t.trackedBits.fill(0);
		for (auto& w : t.openBits)
			w.store(0, std::memory_order_relaxed);
		t.shadowPtr.assign(kTotalPages, nullptr);
		t.heat.assign(kTotalPages, 0);
		t.coolCount.assign(kTotalPages, 0);
		t.faultRecordedIn.assign(kTotalPages, 0);
		t.faultRecordedPtr.assign(kTotalPages, nullptr);
		t.restoreAppliedMask.assign(kTotalPages, 0);
		for (auto& tv : t.restoreTouchedPages)
		{
			tv.clear();
			tv.reserve(2048);
		}

		const char* hmOut = std::getenv("CEMU_COW_HEATMAP_OUT");
		t.heatmapEnabled = (hmOut && hmOut[0] != '\0');
		t.heatmapNormalSnaps = 0;
		t.heatmapResimSnaps = 0;
		if (t.heatmapEnabled)
		{
			t.hmNormalFrames.assign(kTotalPages, 0);
			t.hmNormalBytes.assign(kTotalPages, 0);
			t.hmResimFrames.assign(kTotalPages, 0);
			t.hmResimBytes.assign(kTotalPages, 0);
		}
		else
		{
			t.hmNormalFrames.clear();
			t.hmNormalBytes.clear();
			t.hmResimFrames.clear();
			t.hmResimBytes.clear();
		}

		t.hotPages.clear();
		t.hotPages.reserve(4096);
		t.openUnshadowed.clear();
		t.openUnshadowed.reserve(kFaultReservePages);
		t.coldScratch.clear();
		t.coldScratch.reserve(4096);
		t.ReserveFaultBuffers(kFaultReservePages);
		t.faultOverflowCount.store(0, std::memory_order_relaxed);

		size_t trackedPages = 0;
		for (const auto& sp : t.spans)
		{
			const uint32_t firstPg = sp.base >> 12;
			const uint32_t numPg = sp.size >> 12;
			for (uint32_t pg = firstPg; pg < firstPg + numPg; ++pg)
			{
				t.trackedBits[pg >> 6] |= uint64_t{1} << (pg & 63);
				++trackedPages;
			}
		}

		// Parallel S0 resident RAM hash (NO 609 MiB mirror copy!)
		t.ramXorHash = HashResidentRam();
		t.ramHashValid = true;

		t.logs.clear();
		t.nextSnapId = 1;
		const uint64_t s0Id = t.nextSnapId++;
		t.counters = CowCounters{};
		t.logs.push_back(t.TakeLog(s0Id, t.ramXorHash, t.counters.pagesReprotected, true));
		t.faultsSincePrev.store(0, std::memory_order_relaxed);
		t.dirtySinceSnapshot = false;

		g_activeFaultImpl.store(&t, std::memory_order_release);
#if defined(__linux__) || defined(__APPLE__)
		if (!t.segvInstalled)
		{
			struct sigaction sa{};
			sa.sa_sigaction = CowSignalHandler;
			sigemptyset(&sa.sa_mask);
			sa.sa_flags = SA_SIGINFO;
			if (::sigaction(SIGSEGV, &sa, &t.prevSegvAction) == 0)
				t.segvInstalled = true;
#if defined(__APPLE__)
			if (!t.busInstalled && ::sigaction(SIGBUS, &sa, &t.prevBusAction) == 0)
				t.busInstalled = true;
#endif
		}
#elif defined(_WIN32)
		if (!t.vehHandle)
			t.vehHandle = ::AddVectoredExceptionHandler(1, CowVehHandler);
#endif
		t.armed.store(true, std::memory_order_release);

		const size_t hpMask = t.hostPageSize - 1;
		for (const auto& sp : t.spans)
		{
			const size_t protStart = (static_cast<size_t>(sp.base) + hpMask) & ~hpMask;
			const size_t protEnd = (static_cast<size_t>(sp.base) + sp.size) & ~hpMask;
			if (protEnd > protStart)
				Impl::ProtectRange(t.memBase + protStart, protEnd - protStart, false);
			// Any unaligned 4KiB edge pages on 16KiB-page hosts stay writable and tracked via shadow!
			if (t.pagesPerHostPage > 1)
			{
				const uint32_t spFirst = sp.base >> 12;
				const uint32_t spLast = (sp.base + sp.size) >> 12;
				const uint32_t pFirst = static_cast<uint32_t>(protStart >> 12);
				const uint32_t pLast = static_cast<uint32_t>(protEnd >> 12);
				for (uint32_t pg = spFirst; pg < std::min(spLast, pFirst); ++pg)
				{
					t.SetOpen(pg);
					t.heat[pg] = t.heatAfterFault;
					t.openUnshadowed.push_back(pg);
				}
				for (uint32_t pg = std::max(spFirst, pLast); pg < spLast; ++pg)
				{
					t.SetOpen(pg);
					t.heat[pg] = t.heatAfterFault;
					t.openUnshadowed.push_back(pg);
				}
			}
		}
		if (!t.openUnshadowed.empty())
			t.PromoteOpenUnshadowed(t.heatAfterFault);

		const double ms = static_cast<double>(NowNs() - t0) / 1e6;
		cemuLog_log(LogType::Force,
			"[RollbackCow] Armed 4KiB hot-shadow CoW ({}{}, {} threads, osPage={}KiB, heat={}/{}, {} tracked pages) in {:.2f} ms",
			SimdTierName(t.simdTier), t.useAesHash ? "+AES" : "", t.pool->Parts(),
			t.hostPageSize / 1024, t.heatAfterFault, t.heatWhileChanging, trackedPages, ms);
		return s0Id;
#else
		(void)memBase;
		(void)spans;
		return 0;
#endif
	}

	void CowTracker::Shutdown()
	{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		Impl& t = *m_impl;
		if (!t.armed.load(std::memory_order_acquire))
			return;
		const size_t hpMask = t.hostPageSize - 1;
		for (const auto& sp : t.spans)
		{
			const size_t protStart = (static_cast<size_t>(sp.base) + hpMask) & ~hpMask;
			const size_t protEnd = (static_cast<size_t>(sp.base) + sp.size) & ~hpMask;
			if (protEnd > protStart)
				Impl::ProtectRange(t.memBase + protStart, protEnd - protStart, true);
		}
		t.armed.store(false, std::memory_order_release);
#if defined(__linux__) || defined(__APPLE__)
		if (t.segvInstalled)
		{
			::sigaction(SIGSEGV, &t.prevSegvAction, nullptr);
			t.segvInstalled = false;
		}
#if defined(__APPLE__)
		if (t.busInstalled)
		{
			::sigaction(SIGBUS, &t.prevBusAction, nullptr);
			t.busInstalled = false;
		}
#endif
#elif defined(_WIN32)
		if (t.vehHandle)
		{
			::RemoveVectoredExceptionHandler(t.vehHandle);
			t.vehHandle = nullptr;
		}
#endif
		g_activeFaultImpl.store(nullptr, std::memory_order_release);
#if defined(__linux__)
		if (t.pagemapFd >= 0)
		{
			::close(t.pagemapFd);
			t.pagemapFd = -1;
		}
#endif
		t.logs.clear();
		t.freeLogs.clear();
		t.hotPages.clear();
		t.openUnshadowed.clear();
		t.faultFree.clear();
		t.faultBlocks.clear();
		t.shadowFree.clear();
		t.shadowBlocks.clear();
		t.pool.reset();
#endif
	}

	bool CowTracker::IsArmed() const noexcept
	{
		return m_impl->armed.load(std::memory_order_relaxed);
	}

	void CowTracker::EnsureWritableRange(void* ptr, size_t size)
	{
		Impl& t = *m_impl;
		if (!t.armed.load(std::memory_order_relaxed) || size == 0)
			return;
		const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
		const uintptr_t base = reinterpret_cast<uintptr_t>(t.memBase);
		if (addr < base || addr >= base + 0x100000000ULL)
			return;
		const uintptr_t end = std::min<uintptr_t>(addr + size, base + 0x100000000ULL);
		const uint32_t firstPg = static_cast<uint32_t>((addr - base) >> 12);
		const uint32_t lastPg = static_cast<uint32_t>(((end - 1) - base) >> 12);
		// EnsureWritableRange runs in normal host-thread context (e.g. FSReadFile), never inside a signal handler,
		// so dynamically top up fault backup buffers if a single large read exceeds the pre-reserved pool.
		const size_t needPages = static_cast<size_t>(lastPg - firstPg + 1) * t.pagesPerHostPage;
		if (needPages > 64)
		{
			t.LockFault();
			if (t.faultFree.size() < needPages)
				t.ReserveFaultBuffers(needPages);
			if (!t.logs.empty())
			{
				auto& fe = t.logs.back()->faultEntries;
				if (fe.capacity() < fe.size() + needPages)
					fe.reserve(fe.size() + needPages);
			}
			if (t.openUnshadowed.capacity() < t.openUnshadowed.size() + needPages)
				t.openUnshadowed.reserve(t.openUnshadowed.size() + needPages);
			t.UnlockFault();
		}
		for (uint32_t pg = firstPg; pg <= lastPg; ++pg)
		{
			if (!t.IsOpen(pg) && t.IsTracked(pg))
				t.OpenPageSignalSafe(pg, true);
		}
	}

	uint64_t CowTracker::Snapshot(CowSnapshotProfile* profOut, const std::function<void()>& alongside, bool isResim, bool computeHash)
	{
		Impl& t = *m_impl;
		const uint64_t tStart = NowNs();
		CowSnapshotProfile prof{};
		prof.faultsSincePrev = t.faultsSincePrev.exchange(0, std::memory_order_relaxed);
		t.counters.faults += prof.faultsSincePrev;
		if (!computeHash)
			t.ramHashValid = false;
		const bool doHash = computeHash && t.ramHashValid;
		const bool allowCooling = !isResim && t.coolMaxPerFrame > 0;
		std::atomic<bool> anyHitZero{false};

		// 1. Single-pass parallel fused SIMD diff + non-temporal arena log + shadow update + in-register AES hash!
		const uint64_t tFin0 = NowNs();
		bool alongsideRan = false;
		if (!t.hotPages.empty() && !t.logs.empty())
		{
			EpochDelta& newest = *t.logs.back();
			const size_t n = t.hotPages.size();
			const bool parallel = t.pool && t.pool->Parts() > 1 && n >= kMinParallelPages;
			const size_t parts = parallel ? std::min<size_t>(static_cast<size_t>(t.pool->Parts()), kMaxParts) : 1;
			newest.activeParts = std::max<uint32_t>(newest.activeParts, static_cast<uint32_t>(parts));

			std::array<uint64_t, kMaxParts> partHashXor{};
			std::array<size_t, kMaxParts> partGranules{};
			std::array<size_t, kMaxParts> partPages{};
			std::array<size_t, kMaxParts> partBytes{};
			constexpr size_t kBatch = 16;
			const size_t totalBatches = (n + kBatch - 1) / kBatch;
			std::atomic<size_t> nextIdx{0};
			std::atomic<size_t> remBatches{totalBatches};

			const auto runPart = [&](int partIdx) {
				const size_t p = static_cast<size_t>(partIdx);
				if (p >= parts)
					return;
				// Execute `alongside` on part 0 (caller / main OSSched thread) for TLS/fiber safety,
				// then immediately join dynamic kBatch=16 work-stealing at full turbo clock!
				if (alongside && p == 0)
					alongside();
				WorkerBucket& slice = newest.parts[p];
				uint64_t hXor = 0;
				size_t granules = 0;
				size_t dirtyPg = 0;
				size_t bytes = 0;
				bool localZero = false;
				while (true)
				{
					const size_t lo = nextIdx.fetch_add(kBatch, std::memory_order_relaxed);
					if (lo >= n)
						break;
					const size_t hi = std::min(lo + kBatch, n);
					for (size_t i = lo; i < hi; ++i)
					{
#if defined(__x86_64__) || defined(_M_X64)
						if (i + 2 < hi)
						{
							_mm_prefetch(reinterpret_cast<const char*>(t.hotPages[i + 2].live), _MM_HINT_T0);
							_mm_prefetch(reinterpret_cast<const char*>(t.hotPages[i + 2].shadow), _MM_HINT_T0);
						}
#endif
						ShadowEntry& hp = t.hotPages[i];
						uint8_t* dst = slice.payload.EnsureTail(kPageSize);
						size_t written = 0;
						const uint64_t mask = t.FusedDiffPage(hp.pageIdx, hp.live, hp.shadow, dst, &written, &hXor, doHash);
						if (written > 0)
						{
							slice.headers.push_back(LineDelta{hp.pageIdx, static_cast<uint32_t>(slice.payload.size), mask});
							slice.payload.size += written;
							granules += static_cast<size_t>(std::popcount(mask));
							++dirtyPg;
							bytes += written;
							if (hp.heat < 255)
								hp.heat = t.heatWhileChanging;
						}
						else if (allowCooling && hp.heat < 255)
						{
							if (hp.heat > 0)
								--hp.heat;
							if (hp.heat == 0)
								localZero = true;
						}
					}
					remBatches.fetch_sub(1, std::memory_order_release);
				}
				if (localZero)
					anyHitZero.store(true, std::memory_order_relaxed);
				partHashXor[p] = hXor;
				partGranules[p] = granules;
				partPages[p] = dirtyPg;
				partBytes[p] = bytes;
			};

			if (parallel)
			{
				t.pool->RunWork(runPart, [&]() { return remBatches.load(std::memory_order_acquire) == 0; });
				alongsideRan = static_cast<bool>(alongside);
			}
			else
			{
				runPart(0);
			}

			for (size_t p = 0; p < parts; ++p)
			{
				t.ramXorHash ^= partHashXor[p];
				prof.dirtyGranules += partGranules[p];
				prof.dirtyPages += partPages[p];
				prof.bytesLogged += partBytes[p];
			}
			t.counters.pagesDiffed += n;
			t.counters.granulesLogged += prof.dirtyGranules;
			t.counters.bytesLogged += prof.bytesLogged;
		}
		if (alongside && !alongsideRan)
			alongside();
		prof.finalizeMs = static_cast<double>(NowNs() - tFin0) / 1e6;

		// 2. Update incremental RAM hash for newly-faulted unshadowed pages (cold -> hot transition).
		const uint64_t tUnsh0 = NowNs();
		prof.openUnshadowed = t.openUnshadowed.size();
		if (!t.openUnshadowed.empty())
		{
			const size_t un = t.openUnshadowed.size();
			if (doHash)
			{
				if (t.pool && t.pool->Parts() > 1 && un >= kMinParallelPages)
				{
					const size_t parts = std::min<size_t>(static_cast<size_t>(t.pool->Parts()), kMaxParts);
					std::array<uint64_t, kMaxParts> partHash{};
					t.pool->RunParts([&](int partIdx) {
						const size_t p = static_cast<size_t>(partIdx);
						if (p >= parts)
							return;
						const size_t lo = un * p / parts;
						const size_t hi = un * (p + 1) / parts;
						uint64_t hx = 0;
						for (size_t i = lo; i < hi; ++i)
						{
							const uint32_t pg = t.openUnshadowed[i];
							const uint8_t* pre = t.faultRecordedPtr[pg];
							if (pre)
								hx ^= HashPage4K(pg, pre) ^ HashPage4K(pg, t.memBase + (static_cast<size_t>(pg) << 12));
						}
						partHash[p] = hx;
					});
					for (size_t p = 0; p < parts; ++p)
						t.ramXorHash ^= partHash[p];
				}
				else
				{
					uint64_t hx = 0;
					for (uint32_t pg : t.openUnshadowed)
					{
						const uint8_t* pre = t.faultRecordedPtr[pg];
						if (pre)
							hx ^= HashPage4K(pg, pre) ^ HashPage4K(pg, t.memBase + (static_cast<size_t>(pg) << 12));
					}
					t.ramXorHash ^= hx;
				}
			}
			prof.dirtyPages += un;
			prof.bytesLogged += un * kPageSize;
			t.counters.bytesLogged += un * kPageSize;
		}
		prof.unshadowedHashMs = static_cast<double>(NowNs() - tUnsh0) / 1e6;
		if (const uint32_t overflows = t.faultOverflowCount.exchange(0, std::memory_order_relaxed); overflows > 0)
		{
			cemuLog_log(LogType::Force, "[RollbackCow] WARNING: {} cold page fault(s) exceeded reserve buffer ({} pages); recomputing full RAM hash",
				overflows, kFaultReservePages);
			if (doHash)
				t.ramXorHash = HashResidentRam();
			else
				t.ramHashValid = false;
		}

		if (t.heatmapEnabled && !t.logs.empty())
		{
			if (isResim)
				++t.heatmapResimSnaps;
			else
				++t.heatmapNormalSnaps;
			auto& framesVec = isResim ? t.hmResimFrames : t.hmNormalFrames;
			auto& bytesVec = isResim ? t.hmResimBytes : t.hmNormalBytes;
			const EpochDelta& newest = *t.logs.back();
			for (uint32_t p = 0; p < newest.activeParts; ++p)
			{
				for (const LineDelta& h : newest.parts[p].headers)
				{
					framesVec[h.pageIdx] += 1;
					bytesVec[h.pageIdx] += static_cast<uint64_t>(std::popcount(h.mask)) * kGranuleSize;
				}
			}
			for (uint32_t pg : t.openUnshadowed)
			{
				framesVec[pg] += 1;
				bytesVec[pg] += kPageSize;
			}
		}

		// 3. Periodic cooling (at most once every 64 snapshots): batch-reprotects dead one-shot pages
		//    so steady-state frames pay 0.0us mprotect cost at BOTH p50 and p95, while hotPages stays lean!
		const uint64_t tSettle0 = NowNs();
		const bool doCoolThisFrame = allowCooling && anyHitZero.load(std::memory_order_relaxed) &&
			((t.counters.snapshots & 63u) == 63u);
		if (doCoolThisFrame)
		{
			t.coldScratch.clear();
			size_t writeIdx = 0;
			const size_t maxCool = t.coolMaxPerFrame;
			if (t.pagesPerHostPage == 1)
			{
				for (size_t i = 0; i < t.hotPages.size(); ++i)
				{
					const ShadowEntry& hp = t.hotPages[i];
					if (hp.heat > 0 || t.coldScratch.size() >= maxCool)
					{
						if (writeIdx != i)
							t.hotPages[writeIdx] = hp;
						++writeIdx;
					}
					else
					{
						t.shadowFree.push_back(hp.shadow);
						t.shadowPtr[hp.pageIdx] = nullptr;
						t.heat[hp.pageIdx] = 0;
						if (t.coolCount[hp.pageIdx] < 255)
							++t.coolCount[hp.pageIdx];
						t.coldScratch.push_back(hp.pageIdx);
					}
				}
			}
			else
			{
				const uint32_t groupMask = ~(t.pagesPerHostPage - 1u);
				size_t i = 0;
				const size_t nHot = t.hotPages.size();
				while (i < nHot)
				{
					const uint32_t groupBase = t.hotPages[i].pageIdx & groupMask;
					size_t j = i + 1;
					while (j < nHot && (t.hotPages[j].pageIdx & groupMask) == groupBase)
						++j;
					bool canCoolGroup = (j - i == t.pagesPerHostPage) && (t.coldScratch.size() + t.pagesPerHostPage <= maxCool);
					if (canCoolGroup)
					{
						for (size_t k = i; k < j; ++k)
						{
							if (t.hotPages[k].heat > 0 || !t.IsTracked(t.hotPages[k].pageIdx))
							{
								canCoolGroup = false;
								break;
							}
						}
					}
					if (canCoolGroup)
					{
						for (size_t k = i; k < j; ++k)
						{
							const ShadowEntry& hp = t.hotPages[k];
							t.shadowFree.push_back(hp.shadow);
							t.shadowPtr[hp.pageIdx] = nullptr;
							t.heat[hp.pageIdx] = 0;
							if (t.coolCount[hp.pageIdx] < 255)
								++t.coolCount[hp.pageIdx];
							t.coldScratch.push_back(hp.pageIdx);
						}
					}
					else
					{
						for (size_t k = i; k < j; ++k)
						{
							if (writeIdx != k)
								t.hotPages[writeIdx] = t.hotPages[k];
							++writeIdx;
						}
					}
					i = j;
				}
			}
			t.hotPages.resize(writeIdx);
			if (!t.coldScratch.empty())
			{
				t.ReprotectPages(t.coldScratch);
				t.counters.pagesCooled += t.coldScratch.size();
				prof.cooledPages = t.coldScratch.size();
			}
		}
		prof.settleMs = static_cast<double>(NowNs() - tSettle0) / 1e6;

		// 4. Open next EpochDelta (storing exact savedRamXorHash for O(1) zero-hash Restore!)
		//    and promote newly-faulted pages into contiguous shadow slabs + O(N) inplace_merge.
		const uint64_t tProm0 = NowNs();
		const uint64_t newId = t.nextSnapId++;
		t.logs.push_back(t.TakeLog(newId, t.ramXorHash, t.counters.pagesReprotected, t.ramHashValid));
		t.ReserveFaultBuffers(kFaultReservePages);
		t.PromoteOpenUnshadowed(t.heatAfterFault);
		prof.promoteMs = static_cast<double>(NowNs() - tProm0) / 1e6;

		t.dirtySinceSnapshot = false;
		++t.counters.snapshots;
		prof.hotPages = t.hotPages.size();
		prof.totalMs = static_cast<double>(NowNs() - tStart) / 1e6;
		if (profOut)
			*profOut = prof;
		return newId;
	}

	bool CowTracker::Restore(uint64_t targetSnapId, bool liveCleanHint,
	                         CowRestoreProfile* profOut, const std::function<void()>& alongside)
	{
		Impl& t = *m_impl;
		const uint64_t tStart = NowNs();
		CowRestoreProfile prof{};

		size_t startIdx = t.logs.size();
		for (size_t i = 0; i < t.logs.size(); ++i)
		{
			if (t.logs[i]->id == targetSnapId)
			{
				startIdx = i;
				break;
			}
		}
		if (startIdx >= t.logs.size())
		{
			if (alongside)
				alongside();
			return false;
		}

		const bool liveClean = liveCleanHint && !t.dirtySinceSnapshot && t.openUnshadowed.empty();
		prof.liveClean = liveClean;
		if (liveClean)
			++t.counters.cleanRestores;
		else
			++t.counters.dirtyRestores;

		static const bool verifyClean = [] {
			const char* v = std::getenv("CEMU_COW_VERIFY_CLEAN");
			return v && v[0] && v[0] != '0';
		}();
		if (liveClean && verifyClean)
		{
			size_t diffs = 0;
			if (!VerifyLiveMatchesShadow(&diffs))
				cemuLog_log(LogType::Force, "[RollbackCow] WARNING: liveClean=true but {} hot pages differed from shadow!", diffs);
		}

		const uint64_t tRew0 = NowNs();
		const size_t newestIdx = t.logs.size() - 1;
		prof.logsRewound = newestIdx - startIdx;
		bool alongsideRan = false;

		// Ensure any cold pages touched by rewound logs are writable before parallel restore!
		// O(1) skip when zero pages were reprotected since targetSnapId opened.
		auto preOpenColdPages = [&](size_t fromLi, size_t toLiExclusive) {
			if (t.counters.pagesReprotected == t.logs[fromLi]->reprotectedAtOpen)
				return;
			for (size_t li = toLiExclusive; li-- > fromLi;)
			{
				const EpochDelta& log = *t.logs[li];
				for (uint32_t p = 0; p < log.activeParts; ++p)
				{
					for (const LineDelta& h : log.parts[p].headers)
					{
						if (!t.IsOpen(h.pageIdx)) [[unlikely]]
							t.OpenPageSignalSafe(h.pageIdx, false);
					}
				}
				for (const PageBackup& fe : log.faultEntries)
				{
					if (!t.IsOpen(fe.pageIdx)) [[unlikely]]
						t.OpenPageSignalSafe(fe.pageIdx, false);
				}
			}
		};

		if (liveClean)
		{
			preOpenColdPages(startIdx, newestIdx);

			// Forward-pass (oldest -> newest) parallel page-sharded deduplicated rewind directly into BOTH live & shadow!
			// Walking startIdx .. newestIdx-1 with a per-page 64-bit appliedMask writes each modified 64B granule
			// AT MOST ONCE (earliest pre-change value wins), cutting 4-frame rewind write traffic by ~3x!
			// Sharded by (pageIdx >> 3) (8 pages = 64B cache line in restoreAppliedMask -> zero false sharing).
			const bool parallel = t.pool && t.pool->Parts() > 1 && prof.logsRewound > 0;
			const size_t parts = parallel ? std::min<size_t>(static_cast<size_t>(t.pool->Parts()), kMaxParts) : 1;
			const bool dedicatedMainAlongside = parallel && static_cast<bool>(alongside) && parts >= 2;
			const size_t rewindWorkers = dedicatedMainAlongside ? (parts - 1) : parts;
			std::array<size_t, kMaxParts> partGranules{};
			std::array<size_t, kMaxParts> partFaults{};

			const auto rewindWorker = [&](int partIdx) {
				const size_t w = static_cast<size_t>(partIdx);
				if (w >= parts)
					return;
				if (dedicatedMainAlongside && w == 0)
				{
					alongside();
					return;
				}
				const size_t shard = dedicatedMainAlongside ? (w - 1) : w;
				auto& touched = t.restoreTouchedPages[w];
				touched.clear();
				uint64_t* const appliedArr = t.restoreAppliedMask.data();
				size_t granules = 0;
				size_t faults = 0;
				for (size_t li = startIdx; li < newestIdx; ++li)
				{
					const EpochDelta& log = *t.logs[li];
					for (uint32_t p = 0; p < log.activeParts; ++p)
					{
						const WorkerBucket& slice = log.parts[p];
						const size_t nh = slice.headers.size();
						if (nh == 0)
							continue;
						const uint8_t* payload = slice.payload.buf;
						for (size_t hi = 0; hi < nh; ++hi)
						{
							const LineDelta& h = slice.headers[hi];
							if (rewindWorkers > 1 && ((h.pageIdx >> 3) % rewindWorkers) != shard)
								continue;
							uint64_t& applied = appliedArr[h.pageIdx];
							const uint64_t eff = h.mask & ~applied;
							if (eff == 0)
								continue;
							if (applied == 0)
								touched.push_back(h.pageIdx);
							applied |= eff;
							uint8_t* live = t.memBase + (static_cast<size_t>(h.pageIdx) << 12);
							uint8_t* shad = t.shadowPtr[h.pageIdx];
							t.ApplyLineDeltaFiltered(h.mask, eff, payload + h.offset, live, shad);
							granules += static_cast<size_t>(std::popcount(eff));
						}
					}
					for (size_t fi = 0; fi < log.faultEntries.size(); ++fi)
					{
						const PageBackup& fe = log.faultEntries[fi];
						if (rewindWorkers > 1 && ((fe.pageIdx >> 3) % rewindWorkers) != shard)
							continue;
						uint64_t& applied = appliedArr[fe.pageIdx];
						if (applied == ~uint64_t{0})
							continue;
						uint8_t* live = t.memBase + (static_cast<size_t>(fe.pageIdx) << 12);
						uint8_t* shad = t.shadowPtr[fe.pageIdx];
						if (applied == 0)
						{
							touched.push_back(fe.pageIdx);
							std::memcpy(live, fe.data, kPageSize);
							if (shad)
								std::memcpy(shad, fe.data, kPageSize);
						}
						else
						{
							for (uint64_t rem = ~applied; rem != 0; rem &= rem - 1)
							{
								const size_t off = static_cast<size_t>(std::countr_zero(rem)) * kGranuleSize;
								std::memcpy(live + off, fe.data + off, kGranuleSize);
								if (shad)
									std::memcpy(shad + off, fe.data + off, kGranuleSize);
							}
						}
						applied = ~uint64_t{0};
						++faults;
					}
				}
				for (uint32_t pg : touched)
					appliedArr[pg] = 0;
				partGranules[w] = granules;
				partFaults[w] = faults;
			};

			if (parallel)
			{
				t.pool->RunParts(rewindWorker);
				alongsideRan = dedicatedMainAlongside;
			}
			else
			{
				rewindWorker(0);
			}
			for (size_t w = 0; w < parts; ++w)
			{
				prof.granulesApplied += partGranules[w];
				prof.faultPagesApplied += partFaults[w];
			}
			prof.rewindMs = static_cast<double>(NowNs() - tRew0) / 1e6;
			if (alongside && !alongsideRan)
				alongside();
		}
		else
		{
			preOpenColdPages(startIdx, newestIdx + 1);

			// Step 1: Undo unshadowed faulted tail pages in logs[newestIdx].
			{
				const EpochDelta& tail = *t.logs[newestIdx];
				for (size_t fi = tail.faultEntries.size(); fi-- > 0;)
				{
					const PageBackup& fe = tail.faultEntries[fi];
					std::memcpy(t.memBase + (static_cast<size_t>(fe.pageIdx) << 12), fe.data, kPageSize);
					++prof.faultPagesApplied;
				}
			}

			// Step 2: Rewind logs newest-1 down to startIdx into shadow (if hot) or live (if unshadowed).
			for (size_t li = newestIdx; li-- > startIdx;)
			{
				const EpochDelta& log = *t.logs[li];
				for (uint32_t p = log.activeParts; p-- > 0;)
				{
					const WorkerBucket& slice = log.parts[p];
					const uint8_t* payload = slice.payload.buf;
					for (size_t hi = slice.headers.size(); hi-- > 0;)
					{
						const LineDelta& h = slice.headers[hi];
						uint8_t* shad = t.shadowPtr[h.pageIdx];
						uint8_t* dst = shad ? shad : (t.memBase + (static_cast<size_t>(h.pageIdx) << 12));
						t.ApplyLineDelta(h.mask, payload + h.offset, dst, nullptr);
						prof.granulesApplied += static_cast<size_t>(std::popcount(h.mask));
					}
				}
				for (size_t fi = log.faultEntries.size(); fi-- > 0;)
				{
					const PageBackup& fe = log.faultEntries[fi];
					uint8_t* shad = t.shadowPtr[fe.pageIdx];
					uint8_t* dst = shad ? shad : (t.memBase + (static_cast<size_t>(fe.pageIdx) << 12));
					std::memcpy(dst, fe.data, kPageSize);
					++prof.faultPagesApplied;
				}
			}
			prof.rewindMs = static_cast<double>(NowNs() - tRew0) / 1e6;

			// Step 3: Parallel fused SIMD sync shadow -> live across all ShadowEntrys!
			const uint64_t tSync0 = NowNs();
			const size_t n = t.hotPages.size();
			prof.hotPagesSynced = n;
			if (n > 0)
			{
				const bool parallel = t.pool && t.pool->Parts() > 1 && n >= kMinParallelPages;
				if (parallel)
				{
					const size_t parts = std::min<size_t>(static_cast<size_t>(t.pool->Parts()), kMaxParts);
					std::atomic<size_t> nextSync{0};
					t.pool->RunParts([&](int partIdx) {
						const size_t p = static_cast<size_t>(partIdx);
						if (p >= parts)
							return;
						if (alongside && p == 0)
							alongside();
						constexpr size_t kBatch = 64;
						while (true)
						{
							const size_t lo = nextSync.fetch_add(kBatch, std::memory_order_relaxed);
							if (lo >= n)
								break;
							const size_t hi = std::min(lo + kBatch, n);
							for (size_t i = lo; i < hi; ++i)
								t.SyncShadowToLive(t.hotPages[i].live, t.hotPages[i].shadow);
						}
					});
					alongsideRan = static_cast<bool>(alongside);
				}
				else
				{
					for (size_t i = 0; i < n; ++i)
						t.SyncShadowToLive(t.hotPages[i].live, t.hotPages[i].shadow);
				}
				t.counters.pagesDiffed += n;
			}
			if (alongside && !alongsideRan)
				alongside();
			prof.syncMs = static_cast<double>(NowNs() - tSync0) / 1e6;
		}

		// O(1) RAM XOR hash restore directly from targetSnapId's saved hash!
		const uint64_t targetRamHash = t.logs[startIdx]->savedRamXorHash;
		const bool targetHashValid = t.logs[startIdx]->savedRamHashValid;
		t.ramXorHash = targetRamHash;
		t.ramHashValid = targetHashValid;

		// Recycle logs after targetSnapId, and reset targetSnapId's log to empty (staying open!).
		const uint64_t tSettle0 = NowNs();
		while (t.logs.back()->id != targetSnapId)
		{
			t.ClearFaultRecordedMarks(*t.logs.back());
			t.RecycleLog(std::move(t.logs.back()));
			t.logs.pop_back();
		}
		t.ClearFaultRecordedMarks(*t.logs.back());
		for (const PageBackup& fe : t.logs.back()->faultEntries)
			t.faultFree.push_back(fe.data);
		t.logs.back()->Reset(targetSnapId, targetRamHash, t.counters.pagesReprotected, targetHashValid);
		t.ReserveFaultBuffers(kFaultReservePages);
		t.PromoteOpenUnshadowed(t.heatAfterFault);
		prof.settleMs = static_cast<double>(NowNs() - tSettle0) / 1e6;

		t.dirtySinceSnapshot = false;
		++t.counters.restores;
		prof.totalMs = static_cast<double>(NowNs() - tStart) / 1e6;
		if (profOut)
			*profOut = prof;
		return true;
	}

	void CowTracker::DropOldest()
	{
		Impl& t = *m_impl;
		if (t.logs.size() <= 1)
			return;
		t.ClearFaultRecordedMarks(*t.logs.front());
		t.RecycleLog(std::move(t.logs.front()));
		t.logs.pop_front();
	}

	uint64_t CowTracker::GetRamXorHash() const noexcept
	{
		if (!m_impl->ramHashValid)
		{
			m_impl->ramXorHash = HashResidentRam();
			m_impl->ramHashValid = true;
		}
		return m_impl->ramXorHash;
	}

	uint64_t CowTracker::HashResidentRam() const
	{
		const Impl& t = *m_impl;
		uint64_t totalXor = 0;
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		if (!t.memBase)
			return 0;

		struct PresentSpan
		{
			uint32_t firstPg;
			uint32_t numPg;
		};
		std::vector<PresentSpan> present;
		present.reserve(4096);
		const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(t.memBase);
		size_t totalPages = 0;

#if defined(__linux__)
		if (t.pagemapFd < 0)
			return 0;
		std::vector<page_region> regions(8192);
		std::vector<uint64_t> pagemapBuf;
		bool usePagemapScan = true;
		for (const auto& sp : t.spans)
		{
			uint64_t cur = baseAddr + sp.base;
			const uint64_t end = cur + sp.size;
			while (usePagemapScan && cur < end)
			{
				pm_scan_arg arg{};
				arg.size = sizeof(arg);
				arg.flags = 0;
				arg.start = cur;
				arg.end = end;
				arg.vec = reinterpret_cast<uint64_t>(regions.data());
				arg.vec_len = regions.size();
#ifdef PAGE_IS_SWAPPED
				arg.category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;
				arg.return_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;
#else
				arg.category_mask = PAGE_IS_PRESENT;
				arg.return_mask = PAGE_IS_PRESENT;
#endif
				long n;
				do
				{
					n = ::ioctl(t.pagemapFd, PAGEMAP_SCAN, &arg);
				} while (n < 0 && errno == EINTR);
				if (n < 0)
				{
					usePagemapScan = false;
					break;
				}
				// Note: Linux PAGEMAP_SCAN can report walk_end < regions[n-1].end on a partial
				// trailing PMD boundary; advance cur by max(walk_end, regions[n-1].end) and clamp
				// each region to [cur, end) so no page is ever hashed twice (which cancels in XOR!).
				uint64_t nextCur = arg.walk_end;
				for (long i = 0; i < n; ++i)
				{
					const uint64_t rStart = std::max<uint64_t>(regions[i].start, cur);
					const uint64_t rEnd = std::min<uint64_t>(regions[i].end, end);
					if (rEnd <= rStart)
						continue;
					const uint32_t firstPg = static_cast<uint32_t>((rStart - baseAddr) >> 12);
					const uint32_t numPg = static_cast<uint32_t>((rEnd - rStart) >> 12);
					present.push_back(PresentSpan{firstPg, numPg});
					totalPages += numPg;
					if (rEnd > nextCur)
						nextCur = rEnd;
				}
				if (nextCur <= cur)
					break;
				cur = nextCur;
			}
			if (!usePagemapScan && cur < end)
			{
				// Fallback for kernels older than Linux 6.7 without PAGEMAP_SCAN.
				const uint64_t hpSize = static_cast<uint64_t>(t.hostPageSize);
				const uint64_t hpMask = hpSize - 1;
				uint64_t hpAddr = cur & ~hpMask;
				const uint64_t hpEnd = (end + hpMask) & ~hpMask;
				pagemapBuf.resize(4096);
				while (hpAddr < hpEnd)
				{
					const size_t want = static_cast<size_t>(std::min<uint64_t>((hpEnd - hpAddr) / hpSize, pagemapBuf.size()));
					const size_t wantBytes = want * sizeof(uint64_t);
					const off_t baseOff = static_cast<off_t>((hpAddr / hpSize) * sizeof(uint64_t));
					size_t gotBytes = 0;
					while (gotBytes < wantBytes)
					{
						const ssize_t r = ::pread(t.pagemapFd, reinterpret_cast<uint8_t*>(pagemapBuf.data()) + gotBytes,
						                          wantBytes - gotBytes, baseOff + static_cast<off_t>(gotBytes));
						if (r < 0)
						{
							if (errno == EINTR)
								continue;
							break;
						}
						if (r == 0)
							break;
						gotBytes += static_cast<size_t>(r);
					}
					const size_t count = gotBytes / sizeof(uint64_t);
					if (count == 0)
						break;
					size_t i = 0;
					while (i < count)
					{
						if ((pagemapBuf[i] & (uint64_t{3} << 62)) == 0)
						{
							++i;
							continue;
						}
						size_t j = i + 1;
						while (j < count && (pagemapBuf[j] & (uint64_t{3} << 62)) != 0)
							++j;
						const uint64_t rStart = std::max<uint64_t>(hpAddr + static_cast<uint64_t>(i) * hpSize, cur);
						const uint64_t rEnd = std::min<uint64_t>(hpAddr + static_cast<uint64_t>(j) * hpSize, end);
						if (rEnd > rStart)
						{
							const uint32_t firstPg = static_cast<uint32_t>((rStart - baseAddr) >> 12);
							const uint32_t numPg = static_cast<uint32_t>((rEnd - rStart) >> 12);
							if (numPg > 0)
							{
								present.push_back(PresentSpan{firstPg, numPg});
								totalPages += numPg;
							}
						}
						i = j;
					}
					hpAddr += static_cast<uint64_t>(count) * hpSize;
				}
			}
		}
#elif defined(__APPLE__)
		std::vector<char> coreVec;
		const size_t hpMask = t.hostPageSize - 1;
		for (const auto& sp : t.spans)
		{
			const size_t alignedStart = static_cast<size_t>(sp.base) & ~hpMask;
			const size_t alignedEnd = (static_cast<size_t>(sp.base) + sp.size + hpMask) & ~hpMask;
			const size_t hostCount = (alignedEnd - alignedStart) / t.hostPageSize;
			coreVec.resize(hostCount);
			if (::mincore(t.memBase + alignedStart, alignedEnd - alignedStart, coreVec.data()) != 0)
			{
				const uint32_t firstPg = sp.base >> 12;
				const uint32_t numPg = sp.size >> 12;
				present.push_back(PresentSpan{firstPg, numPg});
				totalPages += numPg;
				continue;
			}
			const uint32_t spLoPg = sp.base >> 12;
			const uint32_t spHiPg = (sp.base + sp.size) >> 12;
			size_t i = 0;
			while (i < hostCount)
			{
				if ((coreVec[i] & 1) == 0)
				{
					++i;
					continue;
				}
				size_t j = i + 1;
				while (j < hostCount && (coreVec[j] & 1) != 0)
					++j;
				const uint32_t runStart = std::max(spLoPg, static_cast<uint32_t>((alignedStart + i * t.hostPageSize) >> 12));
				const uint32_t runEnd = std::min(spHiPg, static_cast<uint32_t>((alignedStart + j * t.hostPageSize) >> 12));
				if (runEnd > runStart)
				{
					present.push_back(PresentSpan{runStart, runEnd - runStart});
					totalPages += (runEnd - runStart);
				}
				i = j;
			}
		}
#elif defined(_WIN32)
		for (const auto& sp : t.spans)
		{
			uintptr_t cur = baseAddr + sp.base;
			const uintptr_t end = cur + sp.size;
			while (cur < end)
			{
				MEMORY_BASIC_INFORMATION mbi{};
				if (::VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0)
					break;
				const uintptr_t regEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
				const uintptr_t chunkEnd = std::min(regEnd, end);
				if (mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_NOACCESS) == 0 && (mbi.Protect & PAGE_GUARD) == 0)
				{
					const uint32_t firstPg = static_cast<uint32_t>((cur - baseAddr) >> 12);
					const uint32_t numPg = static_cast<uint32_t>((chunkEnd - cur) >> 12);
					if (numPg > 0)
					{
						present.push_back(PresentSpan{firstPg, numPg});
						totalPages += numPg;
					}
				}
				if (chunkEnd <= cur)
					break;
				cur = chunkEnd;
			}
		}
#endif

		if (t.pool && t.pool->Parts() > 1 && totalPages >= 512)
		{
			const size_t parts = std::min<size_t>(static_cast<size_t>(t.pool->Parts()), kMaxParts);
			std::array<uint64_t, kMaxParts> partXor{};
			t.pool->RunParts([&](int partIdx) {
				const size_t p = static_cast<size_t>(partIdx);
				if (p >= parts)
					return;
				uint64_t hx = 0;
				size_t pgCursor = 0;
				const size_t targetLo = totalPages * p / parts;
				const size_t targetHi = totalPages * (p + 1) / parts;
				for (const auto& ps : present)
				{
					const size_t spanEnd = pgCursor + ps.numPg;
					if (spanEnd > targetLo && pgCursor < targetHi)
					{
						const size_t lo = std::max(pgCursor, targetLo) - pgCursor;
						const size_t hi = std::min(spanEnd, targetHi) - pgCursor;
						for (size_t k = lo; k < hi; ++k)
						{
							const uint32_t pg = ps.firstPg + static_cast<uint32_t>(k);
							hx ^= HashPage4K(pg, t.memBase + (static_cast<size_t>(pg) << 12));
						}
					}
					pgCursor = spanEnd;
					if (pgCursor >= targetHi)
						break;
				}
				partXor[p] = hx;
			});
			for (size_t p = 0; p < parts; ++p)
				totalXor ^= partXor[p];
		}
		else
		{
			for (const auto& ps : present)
			{
				for (uint32_t k = 0; k < ps.numPg; ++k)
				{
					const uint32_t pg = ps.firstPg + k;
					totalXor ^= HashPage4K(pg, t.memBase + (static_cast<size_t>(pg) << 12));
				}
			}
		}
#endif
		return totalXor;
	}

	void CowTracker::CaptureTouchedPages(uint64_t sinceSnapId,
	                                     std::unordered_map<uint32_t, std::vector<uint8_t>>& outPages) const
	{
		const Impl& t = *m_impl;
		outPages.clear();
		size_t startIdx = t.logs.size();
		for (size_t i = 0; i < t.logs.size(); ++i)
		{
			if (t.logs[i]->id == sinceSnapId)
			{
				startIdx = i;
				break;
			}
		}
		if (startIdx >= t.logs.size())
			return;
		auto record = [&](uint32_t pg) {
			if (outPages.find(pg) != outPages.end())
				return;
			std::vector<uint8_t> buf(kPageSize);
			std::memcpy(buf.data(), t.memBase + (static_cast<size_t>(pg) << 12), kPageSize);
			outPages.emplace(pg, std::move(buf));
		};
		for (size_t li = startIdx; li < t.logs.size(); ++li)
		{
			const EpochDelta& log = *t.logs[li];
			for (const PageBackup& fe : log.faultEntries)
				record(fe.pageIdx);
			for (uint32_t p = 0; p < log.activeParts; ++p)
				for (const LineDelta& h : log.parts[p].headers)
					record(h.pageIdx);
		}
	}

	void CowTracker::LogRamDiff(const std::unordered_map<uint32_t, std::vector<uint8_t>>& refPages) const
	{
		const Impl& t = *m_impl;
		std::vector<uint32_t> diffList;
		for (const auto& [pg, refBuf] : refPages)
		{
			const uint8_t* cur = t.memBase + (static_cast<size_t>(pg) << 12);
			if (std::memcmp(cur, refBuf.data(), kPageSize) != 0)
				diffList.push_back(pg);
		}
		std::sort(diffList.begin(), diffList.end());
		// Log contiguous ranges of differing pages
		size_t idx = 0;
		while (idx < diffList.size())
		{
			uint32_t startPg = diffList[idx];
			uint32_t endPg = startPg;
			while (idx + 1 < diffList.size() && diffList[idx + 1] == endPg + 1)
			{
				++idx;
				endPg = diffList[idx];
			}
			const uint8_t* cur = t.memBase + (static_cast<size_t>(startPg) << 12);
			const auto& refBuf = refPages.at(startPg);
			uint32_t firstOff = 0, a = 0, b = 0;
			for (size_t off = 0; off < kPageSize; off += 4)
			{
				std::memcpy(&a, refBuf.data() + off, 4);
				std::memcpy(&b, cur + off, 4);
				if (a != b)
				{
					firstOff = static_cast<uint32_t>(off);
					break;
				}
			}
			cemuLog_log(LogType::Force, "[RollbackDiff] range [0x{:08x}, 0x{:08x}) ({} pages) firstDiff=0x{:08x} A=0x{:08x} B=0x{:08x}",
				startPg << 12, (endPg + 1) << 12, (endPg - startPg + 1), (startPg << 12) + firstOff, a, b);
			++idx;
		}
		cemuLog_log(LogType::Force, "[RollbackDiff] total differing pages in touched set: {} / {}",
			diffList.size(), refPages.size());
	}

	bool CowTracker::VerifyLiveMatchesShadow(size_t* outDiffPages) const
	{
		const Impl& t = *m_impl;
		size_t diffs = 0;
		for (const ShadowEntry& hp : t.hotPages)
		{
			if (std::memcmp(hp.live, hp.shadow, kPageSize) != 0)
				++diffs;
		}
		if (outDiffPages)
			*outDiffPages = diffs;
		return diffs == 0;
	}

	void CowTracker::DumpDirtyHeatmap(const char* path) const
	{
		const Impl& t = *m_impl;
		if (!t.heatmapEnabled || !path || !path[0])
			return;
		FILE* f = std::fopen(path, "w");
		if (!f)
		{
			cemuLog_log(LogType::Force, "[RollbackCow] Failed to open heatmap output: {}", path);
			return;
		}
		std::fprintf(f, "# normal_snaps=%llu resim_snaps=%llu total_snaps=%llu\n",
			static_cast<unsigned long long>(t.heatmapNormalSnaps),
			static_cast<unsigned long long>(t.heatmapResimSnaps),
			static_cast<unsigned long long>(t.heatmapNormalSnaps + t.heatmapResimSnaps));
		std::fprintf(f, "page_addr\tnorm_frames\tnorm_bytes\tresim_frames\tresim_bytes\n");
		size_t uniquePages = 0;
		for (uint32_t pg = 0; pg < kTotalPages; ++pg)
		{
			const uint32_t nf = t.hmNormalFrames[pg];
			const uint32_t rf = t.hmResimFrames[pg];
			if (nf == 0 && rf == 0)
				continue;
			++uniquePages;
			std::fprintf(f, "0x%08x\t%u\t%llu\t%u\t%llu\n",
				pg << 12,
				nf, static_cast<unsigned long long>(t.hmNormalBytes[pg]),
				rf, static_cast<unsigned long long>(t.hmResimBytes[pg]));
		}
		std::fclose(f);
		cemuLog_log(LogType::Force, "[RollbackCow] Wrote dirty-page heatmap ({} unique 4KiB pages, norm={} resim={}) to {}",
			uniquePages, t.heatmapNormalSnaps, t.heatmapResimSnaps, path);
	}

	uint64_t CowTracker::CurrentSnapId() const noexcept
	{
		return m_impl->logs.empty() ? 0 : m_impl->logs.back()->id;
	}

	size_t CowTracker::HotPageCount() const noexcept
	{
		return m_impl->hotPages.size();
	}

	size_t CowTracker::ActiveLogCount() const noexcept
	{
		return m_impl->logs.size();
	}

	const CowCounters& CowTracker::GetCounters() const noexcept
	{
		return m_impl->counters;
	}

	const char* CowTracker::ActiveSimdName() const noexcept
	{
		return SimdTierName(m_impl->simdTier);
	}

	int CowTracker::ActiveWorkerCount() const noexcept
	{
		return m_impl->pool ? m_impl->pool->Parts() : 1;
	}

	namespace
	{
		struct BasePresentSpan
		{
			uint32_t firstPage;
			uint32_t count;
		};

		bool PageHasNonZero(const uint8_t* p) noexcept
		{
			const auto* w = reinterpret_cast<const uint64_t*>(p);
			uint64_t acc = 0;
			for (size_t i = 0; i < CowTracker::kPageSize / sizeof(uint64_t); ++i)
				acc |= w[i];
			return acc != 0;
		}

		void CollectPresentPageSpans(uint8_t* memBase, const std::vector<WritableSpan>& spans,
		                             std::vector<BasePresentSpan>& outPresent)
		{
			outPresent.clear();
			const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(memBase);
#if defined(__linux__)
			const int pmFd = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
			if (pmFd < 0)
			{
				for (const auto& sp : spans)
					outPresent.push_back({ sp.base >> 12, sp.size >> 12 });
				return;
			}
			const size_t hostPageSize = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
			std::vector<page_region> regions(8192);
			std::vector<uint64_t> pagemapBuf;
			bool usePagemapScan = true;
			for (const auto& sp : spans)
			{
				uint64_t cur = baseAddr + sp.base;
				const uint64_t end = cur + sp.size;
				while (usePagemapScan && cur < end)
				{
					pm_scan_arg arg{};
					arg.size = sizeof(arg);
					arg.flags = 0;
					arg.start = cur;
					arg.end = end;
					arg.vec = reinterpret_cast<uint64_t>(regions.data());
					arg.vec_len = regions.size();
#ifdef PAGE_IS_SWAPPED
					arg.category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;
					arg.return_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;
#else
					arg.category_mask = PAGE_IS_PRESENT;
					arg.return_mask = PAGE_IS_PRESENT;
#endif
					long n;
					do
					{
						n = ::ioctl(pmFd, PAGEMAP_SCAN, &arg);
					} while (n < 0 && errno == EINTR);
					if (n < 0)
					{
						usePagemapScan = false;
						break;
					}
					uint64_t nextCur = arg.walk_end;
					for (long i = 0; i < n; ++i)
					{
						const uint64_t rStart = std::max<uint64_t>(regions[i].start, cur);
						const uint64_t rEnd = std::min<uint64_t>(regions[i].end, end);
						if (rEnd <= rStart)
							continue;
						const uint32_t firstPg = static_cast<uint32_t>((rStart - baseAddr) >> 12);
						const uint32_t numPg = static_cast<uint32_t>((rEnd - rStart) >> 12);
						if (numPg > 0)
							outPresent.push_back({ firstPg, numPg });
						if (rEnd > nextCur)
							nextCur = rEnd;
					}
					if (nextCur <= cur)
						break;
					cur = nextCur;
				}
				if (!usePagemapScan && cur < end)
				{
					const uint64_t hpSize = static_cast<uint64_t>(hostPageSize);
					const uint64_t hpMask = hpSize - 1;
					uint64_t hpAddr = cur & ~hpMask;
					const uint64_t hpEnd = (end + hpMask) & ~hpMask;
					pagemapBuf.resize(4096);
					while (hpAddr < hpEnd)
					{
						const size_t want = static_cast<size_t>(std::min<uint64_t>((hpEnd - hpAddr) / hpSize, pagemapBuf.size()));
						const size_t wantBytes = want * sizeof(uint64_t);
						const off_t baseOff = static_cast<off_t>((hpAddr / hpSize) * sizeof(uint64_t));
						size_t gotBytes = 0;
						while (gotBytes < wantBytes)
						{
							const ssize_t r = ::pread(pmFd, reinterpret_cast<uint8_t*>(pagemapBuf.data()) + gotBytes,
							                          wantBytes - gotBytes, baseOff + static_cast<off_t>(gotBytes));
							if (r < 0)
							{
								if (errno == EINTR)
									continue;
								break;
							}
							if (r == 0)
								break;
							gotBytes += static_cast<size_t>(r);
						}
						const size_t count = gotBytes / sizeof(uint64_t);
						if (count == 0)
							break;
						size_t i = 0;
						while (i < count)
						{
							if ((pagemapBuf[i] & (uint64_t{3} << 62)) == 0)
							{
								++i;
								continue;
							}
							size_t j = i + 1;
							while (j < count && (pagemapBuf[j] & (uint64_t{3} << 62)) != 0)
								++j;
							const uint64_t rStart = std::max<uint64_t>(hpAddr + static_cast<uint64_t>(i) * hpSize, cur);
							const uint64_t rEnd = std::min<uint64_t>(hpAddr + static_cast<uint64_t>(j) * hpSize, end);
							if (rEnd > rStart)
							{
								const uint32_t firstPg = static_cast<uint32_t>((rStart - baseAddr) >> 12);
								const uint32_t numPg = static_cast<uint32_t>((rEnd - rStart) >> 12);
								if (numPg > 0)
									outPresent.push_back({ firstPg, numPg });
							}
							i = j;
						}
						hpAddr += static_cast<uint64_t>(count) * hpSize;
					}
				}
			}
			::close(pmFd);
#elif defined(__APPLE__)
			const size_t hostPageSize = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
			const size_t hpMask = hostPageSize - 1;
			std::vector<char> coreVec;
			for (const auto& sp : spans)
			{
				const size_t alignedStart = static_cast<size_t>(sp.base) & ~hpMask;
				const size_t alignedEnd = (static_cast<size_t>(sp.base) + sp.size + hpMask) & ~hpMask;
				const size_t hostCount = (alignedEnd - alignedStart) / hostPageSize;
				coreVec.resize(hostCount);
				if (::mincore(memBase + alignedStart, alignedEnd - alignedStart, coreVec.data()) != 0)
				{
					outPresent.push_back({ sp.base >> 12, sp.size >> 12 });
					continue;
				}
				const uint32_t spLoPg = sp.base >> 12;
				const uint32_t spHiPg = (sp.base + sp.size) >> 12;
				size_t i = 0;
				while (i < hostCount)
				{
					if ((coreVec[i] & 1) == 0)
					{
						++i;
						continue;
					}
					size_t j = i + 1;
					while (j < hostCount && (coreVec[j] & 1) != 0)
						++j;
					const uint32_t rLo = std::max(spLoPg, static_cast<uint32_t>((alignedStart + i * hostPageSize) >> 12));
					const uint32_t rHi = std::min(spHiPg, static_cast<uint32_t>((alignedStart + j * hostPageSize) >> 12));
					if (rHi > rLo)
						outPresent.push_back({ rLo, rHi - rLo });
					i = j;
				}
			}
#else
			// Windows / fallback: scan full spans (Windows QueryWorkingSetEx can be added if needed).
			for (const auto& sp : spans)
				outPresent.push_back({ sp.base >> 12, sp.size >> 12 });
#endif
		}
	} // namespace

	struct BaseRamSnapshot::Impl
	{
		bool valid = false;
		std::vector<WritableSpan> spans;
		std::vector<uint32_t> savedPageIndices;
		std::vector<uint8_t> savedData; // savedPageIndices.size() * 4096
		std::vector<int32_t> pageToSlot; // size kTotalPages, -1 if zero/absent at base
	};

	BaseRamSnapshot::BaseRamSnapshot() : m_impl(new Impl()) {}
	BaseRamSnapshot::~BaseRamSnapshot() { delete m_impl; }

	bool BaseRamSnapshot::Capture(uint8_t* memBase, const std::vector<WritableSpan>& spans)
	{
		if (!memBase || spans.empty())
			return false;
		Impl& b = *m_impl;
		b.valid = false;
		b.spans = spans;
		b.savedPageIndices.clear();
		b.savedData.clear();
		b.pageToSlot.assign(CowTracker::kTotalPages, -1);

		std::vector<BasePresentSpan> present;
		present.reserve(4096);
		CollectPresentPageSpans(memBase, spans, present);

		size_t totalPresent = 0;
		for (const auto& ps : present)
			totalPresent += ps.count;
		b.savedPageIndices.reserve(totalPresent);
		b.savedData.reserve(totalPresent * CowTracker::kPageSize);

		for (const auto& ps : present)
		{
			for (uint32_t k = 0; k < ps.count; ++k)
			{
				const uint32_t pg = ps.firstPage + k;
				if (pg >= CowTracker::kTotalPages || b.pageToSlot[pg] >= 0)
					continue;
				const uint8_t* live = memBase + (static_cast<size_t>(pg) << 12);
				if (!PageHasNonZero(live))
					continue;
				const int32_t slot = static_cast<int32_t>(b.savedPageIndices.size());
				b.pageToSlot[pg] = slot;
				b.savedPageIndices.push_back(pg);
				const size_t oldSize = b.savedData.size();
				b.savedData.resize(oldSize + CowTracker::kPageSize);
				std::memcpy(b.savedData.data() + oldSize, live, CowTracker::kPageSize);
			}
		}
		b.valid = true;
		cemuLog_log(LogType::Force, "[BaseSnapshot] Captured {} non-zero 4KiB pages ({:.1f} MiB) from {} present pages",
			b.savedPageIndices.size(),
			static_cast<double>(b.savedData.size()) / (1024.0 * 1024.0),
			totalPresent);
		return true;
	}

	bool BaseRamSnapshot::Restore(uint8_t* memBase, size_t* outRestoredPages, size_t* outZeroedPages) const
	{
		const Impl& b = *m_impl;
		if (!b.valid || !memBase)
			return false;

		std::vector<BasePresentSpan> present;
		present.reserve(4096);
		CollectPresentPageSpans(memBase, b.spans, present);

		std::vector<uint8_t> visited(b.savedPageIndices.size(), 0);
		size_t restored = 0;
		size_t zeroed = 0;

		for (const auto& ps : present)
		{
			for (uint32_t k = 0; k < ps.count; ++k)
			{
				const uint32_t pg = ps.firstPage + k;
				if (pg >= CowTracker::kTotalPages)
					continue;
				uint8_t* live = memBase + (static_cast<size_t>(pg) << 12);
				const int32_t slot = b.pageToSlot[pg];
				if (slot >= 0)
				{
					visited[static_cast<size_t>(slot)] = 1;
					const uint8_t* saved = b.savedData.data() + static_cast<size_t>(slot) * CowTracker::kPageSize;
					if (std::memcmp(live, saved, CowTracker::kPageSize) != 0)
					{
						std::memcpy(live, saved, CowTracker::kPageSize);
						++restored;
					}
				}
				else if (PageHasNonZero(live))
				{
					std::memset(live, 0, CowTracker::kPageSize);
					++zeroed;
				}
			}
		}

		// Ensure any saved page that wasn't currently resident gets restored too.
		for (size_t slot = 0; slot < b.savedPageIndices.size(); ++slot)
		{
			if (visited[slot])
				continue;
			const uint32_t pg = b.savedPageIndices[slot];
			uint8_t* live = memBase + (static_cast<size_t>(pg) << 12);
			const uint8_t* saved = b.savedData.data() + slot * CowTracker::kPageSize;
			std::memcpy(live, saved, CowTracker::kPageSize);
			++restored;
		}

		if (outRestoredPages)
			*outRestoredPages = restored;
		if (outZeroedPages)
			*outZeroedPages = zeroed;
		return true;
	}

	void BaseRamSnapshot::Clear()
	{
		Impl& b = *m_impl;
		b.valid = false;
		b.spans.clear();
		b.savedPageIndices.clear();
		b.savedData.clear();
		b.savedData.shrink_to_fit();
		b.pageToSlot.clear();
		b.pageToSlot.shrink_to_fit();
	}

	bool BaseRamSnapshot::IsValid() const noexcept { return m_impl->valid; }
	size_t BaseRamSnapshot::SavedPageCount() const noexcept { return m_impl->savedPageIndices.size(); }
	size_t BaseRamSnapshot::SavedBytes() const noexcept { return m_impl->savedData.size(); }
} // namespace Rollback
