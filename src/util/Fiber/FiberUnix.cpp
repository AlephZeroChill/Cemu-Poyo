#include "Fiber.h"
#include <ucontext.h>
#include <atomic>
#include <cstring>
#include <algorithm>

thread_local Fiber* sCurrentFiber{};

static constexpr size_t kFiberStackSize = 2 * 1024 * 1024;

Fiber::Fiber(void(*FiberEntryPoint)(void* userParam), void* userParam, void* privateData) : m_privateData(privateData)
{
	ucontext_t* ctx = (ucontext_t*)malloc(sizeof(ucontext_t));
	
	const size_t stackSize = kFiberStackSize;
	m_stackPtr = malloc(stackSize);

	getcontext(ctx);
	ctx->uc_stack.ss_sp = m_stackPtr;
	ctx->uc_stack.ss_size = stackSize;
	ctx->uc_link = &ctx[0];
#ifdef __arm64__
	// https://www.man7.org/linux/man-pages/man3/makecontext.3.html#NOTES
	makecontext(ctx, (void(*)())FiberEntryPoint, 2, (uint64) userParam >> 32, userParam);
#else
	makecontext(ctx, (void(*)())FiberEntryPoint, 1, userParam);
#endif
	this->m_implData = (void*)ctx;
}

Fiber::Fiber(void* privateData) : m_privateData(privateData)
{
	ucontext_t* ctx = (ucontext_t*)malloc(sizeof(ucontext_t));
	getcontext(ctx);
	this->m_implData = (void*)ctx;
	m_stackPtr = nullptr;
}

Fiber::~Fiber()
{
	if(m_stackPtr)
		free(m_stackPtr);
	free(m_implData);
}

Fiber* Fiber::PrepareCurrentThread(void* privateData)
{
	cemu_assert_debug(sCurrentFiber == nullptr);
    sCurrentFiber = new Fiber(privateData);
	return sCurrentFiber;
}

void Fiber::Switch(Fiber& targetFiber)
{
    Fiber* leavingFiber = sCurrentFiber;
    sCurrentFiber = &targetFiber;
	std::atomic_thread_fence(std::memory_order_seq_cst);
	swapcontext((ucontext_t*)(leavingFiber->m_implData), (ucontext_t*)(targetFiber.m_implData));
	std::atomic_thread_fence(std::memory_order_seq_cst);
}

void* Fiber::GetFiberPrivateData()
{
	return sCurrentFiber->m_privateData;
}

bool Fiber::CaptureState(FiberSnapshot& out) const
{
	if (!m_implData || !m_stackPtr || this == sCurrentFiber)
		return false;
	const ucontext_t* ctx = static_cast<const ucontext_t*>(m_implData);
	out.contextBytes.resize(sizeof(ucontext_t));
	std::memcpy(out.contextBytes.data(), ctx, sizeof(ucontext_t));

	const uintptr_t stackBase = reinterpret_cast<uintptr_t>(m_stackPtr);
	const uintptr_t stackEnd = stackBase + kFiberStackSize;
#if defined(__APPLE__) && defined(__x86_64__)
	const uintptr_t sp = ctx->uc_mcontext ? static_cast<uintptr_t>(ctx->uc_mcontext->__ss.__rsp) : stackBase;
#elif defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
	const uintptr_t sp = ctx->uc_mcontext ? static_cast<uintptr_t>(ctx->uc_mcontext->__ss.__sp) : stackBase;
#elif defined(__x86_64__)
	const uintptr_t sp = static_cast<uintptr_t>(ctx->uc_mcontext.gregs[REG_RSP]);
#elif defined(__aarch64__)
	const uintptr_t sp = static_cast<uintptr_t>(ctx->uc_mcontext.sp);
#else
	const uintptr_t sp = stackBase;
#endif
	uintptr_t low = stackBase;
	if (sp > stackBase && sp <= stackEnd)
		low = (sp > stackBase + 256) ? (sp - 256) : stackBase;
	out.stackLow = low;
	const size_t len = stackEnd - low;
	out.stackBytes.resize(len);
	std::memcpy(out.stackBytes.data(), reinterpret_cast<const void*>(low), len);
	return true;
}

bool Fiber::RestoreState(const FiberSnapshot& in)
{
	if (!m_implData || !m_stackPtr || this == sCurrentFiber)
		return false;
	if (in.contextBytes.size() != sizeof(ucontext_t))
		return false;
	ucontext_t* ctx = static_cast<ucontext_t*>(m_implData);
	std::memcpy(ctx, in.contextBytes.data(), sizeof(ucontext_t));
#if defined(__APPLE__)
	ctx->uc_mcontext = &ctx->__mcontext_data;
#elif defined(__x86_64__)
	ctx->uc_mcontext.fpregs = &ctx->__fpregs_mem;
#endif
	const uintptr_t stackBase = reinterpret_cast<uintptr_t>(m_stackPtr);
	const uintptr_t stackEnd = stackBase + kFiberStackSize;
	if (in.stackLow < stackBase || in.stackLow + in.stackBytes.size() > stackEnd)
		return false;
	std::memcpy(reinterpret_cast<void*>(in.stackLow), in.stackBytes.data(), in.stackBytes.size());
	return true;
}
