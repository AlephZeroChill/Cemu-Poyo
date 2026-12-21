#include "Fiber.h"
#include <Windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace
{
#if defined(_WIN32)
	DWORD GetCurrentFiberTlsSlot() noexcept
	{
		static const DWORD s_slot = ::TlsAlloc();
		return s_slot;
	}

	__declspec(noinline) Fiber* ReadActiveFiber() noexcept
	{
		return static_cast<Fiber*>(::TlsGetValue(GetCurrentFiberTlsSlot()));
	}

	__declspec(noinline) void WriteActiveFiber(Fiber* f) noexcept
	{
		::TlsSetValue(GetCurrentFiberTlsSlot(), f);
	}
#else
	thread_local Fiber* sCurrentFiber{};

	__attribute__((noinline)) Fiber* ReadActiveFiber() noexcept
	{
		return sCurrentFiber;
	}

	__attribute__((noinline)) void WriteActiveFiber(Fiber* f) noexcept
	{
		sCurrentFiber = f;
	}
#endif
}

#if defined(_M_X64) || defined(__x86_64__)

namespace
{
	constexpr size_t kFiberStackSize = 2 * 1024 * 1024;
	constexpr size_t kGuardPageSize = 4096;

	struct alignas(16) WinFiberCtx
	{
		uint64_t rbx = 0;         // +0x00
		uint64_t rbp = 0;         // +0x08
		uint64_t rdi = 0;         // +0x10
		uint64_t rsi = 0;         // +0x18
		uint64_t r12 = 0;         // +0x20
		uint64_t r13 = 0;         // +0x28
		uint64_t r14 = 0;         // +0x30
		uint64_t r15 = 0;         // +0x38
		uint64_t rsp = 0;         // +0x40
		uint64_t rip = 0;         // +0x48
		uint32_t mxcsr = 0x1F80u; // +0x50
		uint16_t fcw = 0x027Fu;   // +0x54
		uint16_t pad56 = 0;       // +0x56
		uint64_t stackBase = 0;   // +0x58 (NT_TIB.StackBase = high address)
		uint64_t stackLimit = 0;  // +0x60 (NT_TIB.StackLimit = low address)
		uint64_t pad68 = 0;       // +0x68
		uint8_t xmm[10][16]{};    // +0x70..+0x10F (xmm6..xmm15)
	};

	static_assert(offsetof(WinFiberCtx, rbx) == 0x00);
	static_assert(offsetof(WinFiberCtx, rbp) == 0x08);
	static_assert(offsetof(WinFiberCtx, rdi) == 0x10);
	static_assert(offsetof(WinFiberCtx, rsi) == 0x18);
	static_assert(offsetof(WinFiberCtx, r12) == 0x20);
	static_assert(offsetof(WinFiberCtx, r13) == 0x28);
	static_assert(offsetof(WinFiberCtx, r14) == 0x30);
	static_assert(offsetof(WinFiberCtx, r15) == 0x38);
	static_assert(offsetof(WinFiberCtx, rsp) == 0x40);
	static_assert(offsetof(WinFiberCtx, rip) == 0x48);
	static_assert(offsetof(WinFiberCtx, mxcsr) == 0x50);
	static_assert(offsetof(WinFiberCtx, fcw) == 0x54);
	static_assert(offsetof(WinFiberCtx, stackBase) == 0x58);
	static_assert(offsetof(WinFiberCtx, stackLimit) == 0x60);
	static_assert(offsetof(WinFiberCtx, xmm) == 0x70);

	using WinFiberSwapFn = void (*)(WinFiberCtx* from, const WinFiberCtx* to);

	struct WinFiberThunks
	{
		WinFiberSwapFn swapFn = nullptr;
		uint64_t entryTrampolineAddr = 0;
	};

	const WinFiberThunks& GetWinFiberThunks()
	{
		static WinFiberThunks s_thunks{};
		static std::once_flag s_once;
		std::call_once(s_once, [] {
			// Microsoft x64 ABI cooperative fiber context switch (rcx = from, rdx = to)
			// followed by a 12-byte entry trampoline (r12 = entryFn, r13 = userParam).
			static constexpr uint8_t kCode[] = {
				// Save non-volatile GPRs
				0x48, 0x89, 0x59, 0x00,                         // mov [rcx+0x00], rbx
				0x48, 0x89, 0x69, 0x08,                         // mov [rcx+0x08], rbp
				0x48, 0x89, 0x79, 0x10,                         // mov [rcx+0x10], rdi
				0x48, 0x89, 0x71, 0x18,                         // mov [rcx+0x18], rsi
				0x4C, 0x89, 0x61, 0x20,                         // mov [rcx+0x20], r12
				0x4C, 0x89, 0x69, 0x28,                         // mov [rcx+0x28], r13
				0x4C, 0x89, 0x71, 0x30,                         // mov [rcx+0x30], r14
				0x4C, 0x89, 0x79, 0x38,                         // mov [rcx+0x38], r15
				// Save caller RSP (past return address) and RIP
				0x48, 0x8D, 0x44, 0x24, 0x08,                   // lea rax, [rsp+0x08]
				0x48, 0x89, 0x41, 0x40,                         // mov [rcx+0x40], rax
				0x48, 0x8B, 0x04, 0x24,                         // mov rax, [rsp]
				0x48, 0x89, 0x41, 0x48,                         // mov [rcx+0x48], rax
				// Save FP control state
				0x0F, 0xAE, 0x59, 0x50,                         // stmxcsr [rcx+0x50]
				0xD9, 0x79, 0x54,                               // fnstcw  [rcx+0x54]
				// Save NT_TIB.StackBase (gs:[0x08]) and StackLimit (gs:[0x10])
				0x65, 0x48, 0x8B, 0x04, 0x25, 0x08, 0x00, 0x00, 0x00, // mov rax, gs:[0x08]
				0x48, 0x89, 0x41, 0x58,                         // mov [rcx+0x58], rax
				0x65, 0x48, 0x8B, 0x04, 0x25, 0x10, 0x00, 0x00, 0x00, // mov rax, gs:[0x10]
				0x48, 0x89, 0x41, 0x60,                         // mov [rcx+0x60], rax
				// Save non-volatile XMM6..XMM15
				0x0F, 0x11, 0x71, 0x70,                         // movups [rcx+0x70], xmm6
				0x0F, 0x11, 0xB9, 0x80, 0x00, 0x00, 0x00,       // movups [rcx+0x80], xmm7
				0x44, 0x0F, 0x11, 0x81, 0x90, 0x00, 0x00, 0x00, // movups [rcx+0x90], xmm8
				0x44, 0x0F, 0x11, 0x89, 0xA0, 0x00, 0x00, 0x00, // movups [rcx+0xA0], xmm9
				0x44, 0x0F, 0x11, 0x91, 0xB0, 0x00, 0x00, 0x00, // movups [rcx+0xB0], xmm10
				0x44, 0x0F, 0x11, 0x99, 0xC0, 0x00, 0x00, 0x00, // movups [rcx+0xC0], xmm11
				0x44, 0x0F, 0x11, 0xA1, 0xD0, 0x00, 0x00, 0x00, // movups [rcx+0xD0], xmm12
				0x44, 0x0F, 0x11, 0xA9, 0xE0, 0x00, 0x00, 0x00, // movups [rcx+0xE0], xmm13
				0x44, 0x0F, 0x11, 0xB1, 0xF0, 0x00, 0x00, 0x00, // movups [rcx+0xF0], xmm14
				0x44, 0x0F, 0x11, 0xB9, 0x00, 0x01, 0x00, 0x00, // movups [rcx+0x100], xmm15
				// Restore NT_TIB.StackBase and StackLimit
				0x48, 0x8B, 0x42, 0x58,                         // mov rax, [rdx+0x58]
				0x65, 0x48, 0x89, 0x04, 0x25, 0x08, 0x00, 0x00, 0x00, // mov gs:[0x08], rax
				0x48, 0x8B, 0x42, 0x60,                         // mov rax, [rdx+0x60]
				0x65, 0x48, 0x89, 0x04, 0x25, 0x10, 0x00, 0x00, 0x00, // mov gs:[0x10], rax
				// Restore XMM6..XMM15
				0x0F, 0x10, 0x72, 0x70,                         // movups xmm6, [rdx+0x70]
				0x0F, 0x10, 0xBA, 0x80, 0x00, 0x00, 0x00,       // movups xmm7, [rdx+0x80]
				0x44, 0x0F, 0x10, 0x82, 0x90, 0x00, 0x00, 0x00, // movups xmm8, [rdx+0x90]
				0x44, 0x0F, 0x10, 0x8A, 0xA0, 0x00, 0x00, 0x00, // movups xmm9, [rdx+0xA0]
				0x44, 0x0F, 0x10, 0x92, 0xB0, 0x00, 0x00, 0x00, // movups xmm10, [rdx+0xB0]
				0x44, 0x0F, 0x10, 0x9A, 0xC0, 0x00, 0x00, 0x00, // movups xmm11, [rdx+0xC0]
				0x44, 0x0F, 0x10, 0xA2, 0xD0, 0x00, 0x00, 0x00, // movups xmm12, [rdx+0xD0]
				0x44, 0x0F, 0x10, 0xAA, 0xE0, 0x00, 0x00, 0x00, // movups xmm13, [rdx+0xE0]
				0x44, 0x0F, 0x10, 0xB2, 0xF0, 0x00, 0x00, 0x00, // movups xmm14, [rdx+0xF0]
				0x44, 0x0F, 0x10, 0xBA, 0x00, 0x01, 0x00, 0x00, // movups xmm15, [rdx+0x100]
				// Restore FP control state
				0x0F, 0xAE, 0x52, 0x50,                         // ldmxcsr [rdx+0x50]
				0xD9, 0x6A, 0x54,                               // fldcw   [rdx+0x54]
				// Restore non-volatile GPRs
				0x48, 0x8B, 0x5A, 0x00,                         // mov rbx, [rdx+0x00]
				0x48, 0x8B, 0x6A, 0x08,                         // mov rbp, [rdx+0x08]
				0x48, 0x8B, 0x7A, 0x10,                         // mov rdi, [rdx+0x10]
				0x48, 0x8B, 0x72, 0x18,                         // mov rsi, [rdx+0x18]
				0x4C, 0x8B, 0x62, 0x20,                         // mov r12, [rdx+0x20]
				0x4C, 0x8B, 0x6A, 0x28,                         // mov r13, [rdx+0x28]
				0x4C, 0x8B, 0x72, 0x30,                         // mov r14, [rdx+0x30]
				0x4C, 0x8B, 0x7A, 0x38,                         // mov r15, [rdx+0x38]
				// Switch stack and resume target RIP
				0x48, 0x8B, 0x62, 0x40,                         // mov rsp, [rdx+0x40]
				0xFF, 0x62, 0x48,                               // jmp qword ptr [rdx+0x48]
				// Entry trampoline at offset 304: r12 = entryFn, r13 = userParam, rsp is 16B-aligned
				0x4C, 0x89, 0xE9,                               // mov rcx, r13
				0x48, 0x83, 0xEC, 0x20,                         // sub rsp, 0x20 (32B shadow space)
				0x41, 0xFF, 0xD4,                               // call r12
				0x0F, 0x0B,                                     // ud2
			};
			constexpr size_t kTrampOffset = 304;
			static_assert(sizeof(kCode) == kTrampOffset + 12);

			uint8_t* page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
			std::memcpy(page, kCode, sizeof(kCode));
			DWORD oldProt = 0;
			VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &oldProt);
			FlushInstructionCache(GetCurrentProcess(), page, sizeof(kCode));
			s_thunks.swapFn = reinterpret_cast<WinFiberSwapFn>(page);
			s_thunks.entryTrampolineAddr = reinterpret_cast<uint64_t>(page + kTrampOffset);
		});
		return s_thunks;
	}
}

Fiber::Fiber(void(*FiberEntryPoint)(void* userParam), void* userParam, void* privateData) : m_privateData(privateData)
{
	const auto& thunks = GetWinFiberThunks();
	auto* ctx = new WinFiberCtx{};
	uint8_t* stackMem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kFiberStackSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
	DWORD oldProt = 0;
	VirtualProtect(stackMem, kGuardPageSize, PAGE_READWRITE | PAGE_GUARD, &oldProt);
	m_stackPtr = stackMem;

	const uintptr_t stackLow = reinterpret_cast<uintptr_t>(stackMem) + kGuardPageSize;
	const uintptr_t stackHigh = reinterpret_cast<uintptr_t>(stackMem) + kFiberStackSize;
	ctx->r12 = reinterpret_cast<uint64_t>(FiberEntryPoint);
	ctx->r13 = reinterpret_cast<uint64_t>(userParam);
	ctx->rsp = static_cast<uint64_t>(stackHigh & ~uintptr_t{15});
	ctx->rip = thunks.entryTrampolineAddr;
	ctx->stackBase = static_cast<uint64_t>(stackHigh);
	ctx->stackLimit = static_cast<uint64_t>(stackLow);
	m_implData = ctx;
}

Fiber::Fiber(void* privateData) : m_privateData(privateData)
{
	(void)GetWinFiberThunks();
	m_implData = new WinFiberCtx{};
	m_stackPtr = nullptr;
}

Fiber::~Fiber()
{
	if (m_stackPtr)
		VirtualFree(m_stackPtr, 0, MEM_RELEASE);
	delete static_cast<WinFiberCtx*>(m_implData);
}

Fiber* Fiber::PrepareCurrentThread(void* privateData)
{
	cemu_assert_debug(ReadActiveFiber() == nullptr); // thread already prepared
	Fiber* currentFiber = new Fiber(privateData);
	WriteActiveFiber(currentFiber);
	return currentFiber;
}

#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
void Fiber::Switch(Fiber& targetFiber)
{
	Fiber* leavingFiber = ReadActiveFiber();
	WriteActiveFiber(&targetFiber);
	std::atomic_thread_fence(std::memory_order_seq_cst);
	GetWinFiberThunks().swapFn(
		static_cast<WinFiberCtx*>(leavingFiber->m_implData),
		static_cast<const WinFiberCtx*>(targetFiber.m_implData));
	std::atomic_thread_fence(std::memory_order_seq_cst);
}

#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
void* Fiber::GetFiberPrivateData()
{
	return ReadActiveFiber()->m_privateData;
}

bool Fiber::CaptureState(FiberSnapshot& out) const
{
	if (!m_implData || !m_stackPtr || this == ReadActiveFiber())
		return false;
	const auto* ctx = static_cast<const WinFiberCtx*>(m_implData);
	out.contextBytes.resize(sizeof(WinFiberCtx));
	std::memcpy(out.contextBytes.data(), ctx, sizeof(WinFiberCtx));

	const uintptr_t stackLowGuard = reinterpret_cast<uintptr_t>(m_stackPtr) + kGuardPageSize;
	const uintptr_t stackEnd = reinterpret_cast<uintptr_t>(m_stackPtr) + kFiberStackSize;
	const uintptr_t sp = static_cast<uintptr_t>(ctx->rsp);
	uintptr_t low = stackLowGuard;
	if (sp > stackLowGuard && sp <= stackEnd)
		low = (sp > stackLowGuard + 256) ? (sp - 256) : stackLowGuard;
	out.stackLow = low;
	const size_t len = stackEnd - low;
	out.stackBytes.resize(len);
	std::memcpy(out.stackBytes.data(), reinterpret_cast<const void*>(low), len);
	return true;
}

bool Fiber::RestoreState(const FiberSnapshot& in)
{
	if (!m_implData || !m_stackPtr || this == ReadActiveFiber())
		return false;
	if (in.contextBytes.size() != sizeof(WinFiberCtx))
		return false;
	auto* ctx = static_cast<WinFiberCtx*>(m_implData);
	std::memcpy(ctx, in.contextBytes.data(), sizeof(WinFiberCtx));

	const uintptr_t stackLowGuard = reinterpret_cast<uintptr_t>(m_stackPtr) + kGuardPageSize;
	const uintptr_t stackEnd = reinterpret_cast<uintptr_t>(m_stackPtr) + kFiberStackSize;
	if (in.stackLow < stackLowGuard || in.stackLow + in.stackBytes.size() > stackEnd)
		return false;
	std::memcpy(reinterpret_cast<void*>(in.stackLow), in.stackBytes.data(), in.stackBytes.size());
	return true;
}

#else

Fiber::Fiber(void(*FiberEntryPoint)(void* userParam), void* userParam, void* privateData) : m_privateData(privateData)
{
	HANDLE fiberHandle = CreateFiber(2 * 1024 * 1024, (LPFIBER_START_ROUTINE)FiberEntryPoint, userParam);
	this->m_implData = (void*)fiberHandle;
}

Fiber::Fiber(void* privateData) : m_privateData(privateData)
{
	this->m_implData = (void*)ConvertThreadToFiber(nullptr);
	this->m_stackPtr = nullptr;
}

Fiber::~Fiber()
{
	DeleteFiber((HANDLE)m_implData);
}

Fiber* Fiber::PrepareCurrentThread(void* privateData)
{
	cemu_assert_debug(sCurrentFiber == nullptr); // thread already prepared
	Fiber* currentFiber = new Fiber(privateData);
	sCurrentFiber = currentFiber;
	return currentFiber;
}

void Fiber::Switch(Fiber& targetFiber)
{
	sCurrentFiber = &targetFiber;
	SwitchToFiber((HANDLE)targetFiber.m_implData);
}

void* Fiber::GetFiberPrivateData()
{
	return sCurrentFiber->m_privateData;
}

bool Fiber::CaptureState(FiberSnapshot&) const
{
	return false;
}

bool Fiber::RestoreState(const FiberSnapshot&)
{
	return false;
}

#endif
