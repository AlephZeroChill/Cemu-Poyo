#pragma once

#include <cstdint>
#include <vector>

#if BOOST_OS_WINDOWS

#endif

struct FiberSnapshot
{
	std::vector<uint8_t> contextBytes;
	uintptr_t stackLow = 0;
	std::vector<uint8_t> stackBytes;
};

class Fiber
{
public:
	Fiber(void(*FiberEntryPoint)(void* userParam), void* userParam, void* privateData);
	~Fiber();

	static Fiber* PrepareCurrentThread(void* privateData = nullptr);
	static void Switch(Fiber& targetFiber);
	static void* GetFiberPrivateData();

	bool CaptureState(FiberSnapshot& out) const;
	bool RestoreState(const FiberSnapshot& in);
private:
	Fiber(void* privateData); // fiber from current thread

	void* m_implData{nullptr};
	void* m_privateData;
	void* m_stackPtr{ nullptr };
};