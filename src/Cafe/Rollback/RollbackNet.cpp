#include "Cafe/Rollback/RollbackNet.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Rollback/Smash4Online.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/OS/libs/gx2/GX2_Event.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/LaunchSettings.h"
#include "input/InputManager.h"
#include "input/api/GameCube/GameCubeControllerProvider.h"

#include <enet/enet.h>
#include <fmt/format.h>
#include <gekkonet.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>

#include "Common/socket.h"

#if defined(__linux__) || defined(__APPLE__)
#include <arpa/inet.h>
#include <netdb.h>
#elif defined(_WIN32)
#pragma comment(lib, "Ws2_32.lib")
#endif

namespace Rollback
{
	namespace
	{
		inline uint64_t NowNs()
		{
			return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		// BrawlOnline.net InputSuggest wire header ('S', version 1, s32 frame, u32 seq)
		constexpr uint8_t kSuggestTag = 'S';
		constexpr uint8_t kSuggestVersion = 1;
		constexpr size_t kSuggestHeaderSize = 2 + 4 + 4;

		// Pre-sync S0 + content-hash verification datagram ('H', version 2)
		constexpr uint8_t kHelloTag = 'H';
		constexpr uint8_t kHelloVersion = 2;

#pragma pack(push, 1)
		struct HelloDatagram
		{
			uint8_t tag;
			uint8_t version;
			uint8_t isAck;
			uint8_t playerSlot;
			uint8_t numPlayers;
			uint8_t optLevel;
			uint16_t reserved;
			uint64_t titleId;
			uint32_t rpxHashBase;
			uint32_t rpxHashUpdated;
			uint64_t ramHash;
			uint64_t thrHash;
		};
#pragma pack(pop)

		// Active instance pointer for GekkoNetAdapter C callbacks
		RollbackNet* g_activeNet = nullptr;

		inline bool ParseEndpointToSockaddr(const std::string& rawHost, uint16_t port, bool sockIsV6,
		                                    uint8_t outAddr[128], uint32_t& outLen)
		{
			if (rawHost.empty() || port == 0)
				return false;
			std::string host = rawHost;
			if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
				host = host.substr(1, host.size() - 2);
			std::memset(outAddr, 0, 128);

			in6_addr v6{};
			if (::inet_pton(AF_INET6, host.c_str(), &v6) == 1)
			{
				if (!sockIsV6)
					return false;
				auto* sin6 = reinterpret_cast<sockaddr_in6*>(outAddr);
				sin6->sin6_family = AF_INET6;
				sin6->sin6_port = htons(port);
				sin6->sin6_addr = v6;
				outLen = sizeof(sockaddr_in6);
				return true;
			}

			in_addr v4{};
			if (::inet_pton(AF_INET, host.c_str(), &v4) == 1)
			{
				if (sockIsV6)
				{
					auto* sin6 = reinterpret_cast<sockaddr_in6*>(outAddr);
					sin6->sin6_family = AF_INET6;
					sin6->sin6_port = htons(port);
					sin6->sin6_addr.s6_addr[10] = 0xFF;
					sin6->sin6_addr.s6_addr[11] = 0xFF;
					std::memcpy(sin6->sin6_addr.s6_addr + 12, &v4.s_addr, 4);
					outLen = sizeof(sockaddr_in6);
				}
				else
				{
					auto* sin = reinterpret_cast<sockaddr_in*>(outAddr);
					sin->sin_family = AF_INET;
					sin->sin_port = htons(port);
					sin->sin_addr = v4;
					outLen = sizeof(sockaddr_in);
				}
				return true;
			}

			addrinfo hints{};
			hints.ai_family = sockIsV6 ? AF_UNSPEC : AF_INET;
			hints.ai_socktype = SOCK_DGRAM;
			addrinfo* res = nullptr;
			if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res)
			{
				bool ok = false;
				for (addrinfo* cur = res; cur && !ok; cur = cur->ai_next)
				{
					if (cur->ai_family == AF_INET6 && sockIsV6)
					{
						auto* sin6 = reinterpret_cast<sockaddr_in6*>(outAddr);
						*sin6 = *reinterpret_cast<const sockaddr_in6*>(cur->ai_addr);
						sin6->sin6_port = htons(port);
						outLen = sizeof(sockaddr_in6);
						ok = true;
					}
					else if (cur->ai_family == AF_INET)
					{
						const auto* src4 = reinterpret_cast<const sockaddr_in*>(cur->ai_addr);
						if (sockIsV6)
						{
							auto* sin6 = reinterpret_cast<sockaddr_in6*>(outAddr);
							sin6->sin6_family = AF_INET6;
							sin6->sin6_port = htons(port);
							sin6->sin6_addr.s6_addr[10] = 0xFF;
							sin6->sin6_addr.s6_addr[11] = 0xFF;
							std::memcpy(sin6->sin6_addr.s6_addr + 12, &src4->sin_addr.s_addr, 4);
							outLen = sizeof(sockaddr_in6);
						}
						else
						{
							auto* sin = reinterpret_cast<sockaddr_in*>(outAddr);
							*sin = *src4;
							sin->sin_port = htons(port);
							outLen = sizeof(sockaddr_in);
						}
						ok = true;
					}
				}
				::freeaddrinfo(res);
				return ok;
			}
			return false;
		}

		inline bool ExtractCanonicalAddr(const void* saPtr, uint8_t outV6[16], uint16_t& outPort)
		{
			const auto* sa = reinterpret_cast<const sockaddr*>(saPtr);
			std::memset(outV6, 0, 16);
			if (sa->sa_family == AF_INET6)
			{
				const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(saPtr);
				std::memcpy(outV6, sin6->sin6_addr.s6_addr, 16);
				outPort = ntohs(sin6->sin6_port);
				return true;
			}
			if (sa->sa_family == AF_INET)
			{
				const auto* sin = reinterpret_cast<const sockaddr_in*>(saPtr);
				outV6[10] = 0xFF;
				outV6[11] = 0xFF;
				std::memcpy(outV6 + 12, &sin->sin_addr.s_addr, 4);
				outPort = ntohs(sin->sin_port);
				return true;
			}
			return false;
		}

		inline bool CanonicalAddrsEqual(const void* aPtr, const void* bPtr)
		{
			uint8_t a6[16]{}, b6[16]{};
			uint16_t ap = 0, bp = 0;
			if (!ExtractCanonicalAddr(aPtr, a6, ap) || !ExtractCanonicalAddr(bPtr, b6, bp))
				return false;
			return ap == bp && std::memcmp(a6, b6, 16) == 0;
		}

		std::string DetectLanIp()
		{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
			SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (s == INVALID_SOCKET)
				return "127.0.0.1";
			sockaddr_in dst{};
			dst.sin_family = AF_INET;
			dst.sin_port = htons(53);
			::inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr);
			if (::connect(s, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) == 0)
			{
				sockaddr_in local{};
				socklen_t len = sizeof(local);
				if (::getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0)
				{
					char buf[64]{};
					if (::inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf)))
					{
						::closesocket(s);
						return buf;
					}
				}
			}
			::closesocket(s);
#endif
			return "127.0.0.1";
		}

		// Stick quantization buckets matching BrawlOnline's coarse gameplay lines (deadzone 0.28, tilt 0.65, smash 0.85)
		inline int StickBucket(int16_t v) noexcept
		{
			const float f = static_cast<float>(v) / 32767.0f;
			if (f <= -0.85f) return -3;
			if (f <= -0.65f) return -2;
			if (f <= -0.28f) return -1;
			if (f >= 0.85f) return 3;
			if (f >= 0.65f) return 2;
			if (f >= 0.28f) return 1;
			return 0;
		}

		inline int StickBucketGC(int16_t centered) noexcept
		{
			const int d = static_cast<int>(centered);
			if (d <= -80) return -3;
			if (d <= -65) return -2;
			if (d <= -28) return -1;
			if (d >= 80) return 3;
			if (d >= 65) return 2;
			if (d >= 28) return 1;
			return 0;
		}

		inline int TriggerBucketGC(uint8_t v) noexcept
		{
			if (v >= 140) return 2;
			if (v >= 45) return 1;
			return 0;
		}

		inline uint16_t VpadMaskToGCButtons(uint32_t vpadMask) noexcept
		{
			uint16_t b = 0;
			if (vpadMask & 0x8000u) b |= GameCube::BTN_A;
			if (vpadMask & 0x4000u) b |= GameCube::BTN_B;
			if (vpadMask & 0x2000u) b |= GameCube::BTN_X;
			if (vpadMask & 0x1000u) b |= GameCube::BTN_Y;
			if (vpadMask & 0x0800u) b |= GameCube::BTN_LEFT;
			if (vpadMask & 0x0400u) b |= GameCube::BTN_RIGHT;
			if (vpadMask & 0x0100u) b |= GameCube::BTN_DOWN;
			if (vpadMask & 0x0200u) b |= GameCube::BTN_UP;
			if (vpadMask & 0x0008u) b |= GameCube::BTN_START;
			if (vpadMask & 0x0010u || vpadMask & 0x0004u) b |= GameCube::BTN_Z;
			if (vpadMask & 0x0040u) b |= GameCube::BTN_R;
			if (vpadMask & 0x0080u || vpadMask & 0x0020u) b |= GameCube::BTN_L;
			return b;
		}

		uint32_t ParseButtons(const char* str)
		{
			uint32_t mask = 0;
			const char* p = str;
			while (*p)
			{
				const char* comma = std::strchr(p, ',');
				size_t len = comma ? (size_t)(comma - p) : std::strlen(p);
				std::string tok(p, len);
				if (tok == "A") mask |= 0x8000u;
				else if (tok == "B") mask |= 0x4000u;
				else if (tok == "X") mask |= 0x2000u;
				else if (tok == "Y") mask |= 0x1000u;
				else if (tok == "L") mask |= 0x0020u;
				else if (tok == "R") mask |= 0x0010u;
				else if (tok == "ZL") mask |= 0x0080u;
				else if (tok == "ZR") mask |= 0x0040u;
				else if (tok == "PLUS" || tok == "START") mask |= 0x0008u;
				else if (tok == "MINUS" || tok == "SELECT") mask |= 0x0004u;
				else if (tok == "UP") mask |= 0x0200u;
				else if (tok == "DOWN") mask |= 0x0100u;
				else if (tok == "LEFT") mask |= 0x0800u;
				else if (tok == "RIGHT") mask |= 0x0400u;
				if (!comma) break;
				p = comma + 1;
			}
			return mask;
		}
	}

	uint8_t RollbackNet::ActiveSlotMask() const
	{
		uint8_t mask = 0;
		std::lock_guard lk(m_metaMtx);
		for (int i = 0; i < kMaxNetPlayers; ++i)
		{
			if (m_peers[i].active)
				mask |= static_cast<uint8_t>(1u << i);
		}
		return mask;
	}

	RollbackNet::WireInput RollbackNet::GCPadToWire(const GameCube::PadStatus& gc)
	{
		// Zero-center GC sticks so all-zero WireInput{} is exact neutral for BOTH VPAD/Pro and GC.
		WireInput w{};
		w.buttons = static_cast<uint32_t>(gc.buttons & GameCube::BTN_MASK);
		w.lx = static_cast<int16_t>(static_cast<int>(gc.stickX) - 128);
		w.ly = static_cast<int16_t>(static_cast<int>(gc.stickY) - 128);
		w.rx = static_cast<int16_t>(static_cast<int>(gc.cStickX) - 128);
		w.ry = static_cast<int16_t>(static_cast<int>(gc.cStickY) - 128);
		w.tl = gc.triggerL;
		w.tr = gc.triggerR;
		return w;
	}

	GameCube::PadStatus RollbackNet::WireToGCPad(const WireInput& w)
	{
		GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
		gc.buttons = static_cast<uint16_t>(w.buttons & GameCube::BTN_MASK);
		gc.stickX = static_cast<uint8_t>(std::clamp<int>(128 + w.lx, 0, 255));
		gc.stickY = static_cast<uint8_t>(std::clamp<int>(128 + w.ly, 0, 255));
		gc.cStickX = static_cast<uint8_t>(std::clamp<int>(128 + w.rx, 0, 255));
		gc.cStickY = static_cast<uint8_t>(std::clamp<int>(128 + w.ry, 0, 255));
		gc.triggerL = w.tl;
		gc.triggerR = w.tr;
		return gc;
	}

	RollbackNet::WireInput RollbackNet::PackInputForSlot(const PadInput& p, int slot) const
	{
		if (IsSlotGC(slot))
		{
			if (p.hasRawGC)
				return GCPadToWire(p.rawGC);
			auto toGCStick = [](float v) -> uint8_t {
				return static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + std::clamp(v, -1.0f, 1.0f) * 100.0f)), 0, 255));
			};
			GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
			gc.buttons = VpadMaskToGCButtons(p.buttons);
			gc.stickX = toGCStick(p.lx);
			gc.stickY = toGCStick(p.ly);
			gc.cStickX = toGCStick(p.rx);
			gc.cStickY = toGCStick(p.ry);
			gc.triggerL = (gc.buttons & GameCube::BTN_L) ? 220u : static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(p.triggerL * 220.0f)), 0, 255));
			gc.triggerR = (gc.buttons & GameCube::BTN_R) ? 220u : static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(p.triggerR * 220.0f)), 0, 255));
			return GCPadToWire(gc);
		}
		auto q = [](float v) -> int16_t {
			v = std::clamp(v, -1.0f, 1.0f);
			return static_cast<int16_t>(std::lrint(v * 32767.0f));
		};
		return {p.buttons, q(p.lx), q(p.ly), q(p.rx), q(p.ry),
		        static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(p.triggerL * 255.0f)), 0, 255)),
		        static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(p.triggerR * 255.0f)), 0, 255))};
	}

	PadInput RollbackNet::UnpackInputForSlot(const WireInput& w, int slot) const
	{
		if (IsSlotGC(slot))
		{
			PadInput out{};
			out.hasRawGC = true;
			out.rawGC = WireToGCPad(w);
			out.buttons = w.buttons;
			out.lx = std::clamp((static_cast<float>(out.rawGC.stickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			out.ly = std::clamp((static_cast<float>(out.rawGC.stickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			out.rx = std::clamp((static_cast<float>(out.rawGC.cStickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			out.ry = std::clamp((static_cast<float>(out.rawGC.cStickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			out.triggerL = static_cast<float>(out.rawGC.triggerL) / 255.0f;
			out.triggerR = static_cast<float>(out.rawGC.triggerR) / 255.0f;
			return out;
		}
		auto u = [](int16_t v) -> float {
			return static_cast<float>(v) / 32767.0f;
		};
		PadInput out{};
		out.buttons = w.buttons;
		out.lx = u(w.lx);
		out.ly = u(w.ly);
		out.rx = u(w.rx);
		out.ry = u(w.ry);
		out.triggerL = static_cast<float>(w.tl) / 255.0f;
		out.triggerR = static_cast<float>(w.tr) / 255.0f;
		return out;
	}

	RollbackNet::WireInput RollbackNet::PackInput(const PadInput& p) const
	{
		return PackInputForSlot(p, m_localPlayer);
	}

	PadInput RollbackNet::UnpackInput(const WireInput& w) const
	{
		return UnpackInputForSlot(w, m_localPlayer);
	}

	bool RollbackNet::MeaningfulChange(const WireInput& prev, const WireInput& next, bool gcMode)
	{
		if (prev.buttons != next.buttons)
			return true;
		if (gcMode)
		{
			if (StickBucketGC(prev.lx) != StickBucketGC(next.lx)) return true;
			if (StickBucketGC(prev.ly) != StickBucketGC(next.ly)) return true;
			if (StickBucketGC(prev.rx) != StickBucketGC(next.rx)) return true;
			if (StickBucketGC(prev.ry) != StickBucketGC(next.ry)) return true;
			if (TriggerBucketGC(prev.tl) != TriggerBucketGC(next.tl)) return true;
			if (TriggerBucketGC(prev.tr) != TriggerBucketGC(next.tr)) return true;
			return false;
		}
		if (StickBucket(prev.lx) != StickBucket(next.lx)) return true;
		if (StickBucket(prev.ly) != StickBucket(next.ly)) return true;
		if (StickBucket(prev.rx) != StickBucket(next.rx)) return true;
		if (StickBucket(prev.ry) != StickBucket(next.ry)) return true;
		return false;
	}

	unsigned int RollbackNet::SuggestionWorseCost(const unsigned char* prevBytes,
	                                              const unsigned char* suggBytes,
	                                              const unsigned char* realBytes)
	{
		WireInput prev{}, sugg{}, real{};
		std::memcpy(&prev, prevBytes, sizeof(WireInput));
		std::memcpy(&sugg, suggBytes, sizeof(WireInput));
		std::memcpy(&real, realBytes, sizeof(WireInput));

		unsigned int cost = 0;
		const uint32_t suggButtonsChanged = prev.buttons ^ sugg.buttons;
		const uint32_t wrongButtons = suggButtonsChanged & (sugg.buttons ^ real.buttons);
		if (wrongButtons)
			cost += 100u;

		const bool gcMode = g_activeNet ? g_activeNet->m_gcMode : false;
		auto checkAxis = [&](int16_t p, int16_t s, int16_t r) {
			const int pb = gcMode ? StickBucketGC(p) : StickBucket(p);
			const int sb = gcMode ? StickBucketGC(s) : StickBucket(s);
			const int rb = gcMode ? StickBucketGC(r) : StickBucket(r);
			if (sb != pb && sb != rb)
				cost += 50u;
		};
		checkAxis(prev.lx, sugg.lx, real.lx);
		checkAxis(prev.ly, sugg.ly, real.ly);
		checkAxis(prev.rx, sugg.rx, real.rx);
		checkAxis(prev.ry, sugg.ry, real.ry);
		if (gcMode)
		{
			auto checkTrig = [&](uint8_t p, uint8_t s, uint8_t r) {
				const int pb = TriggerBucketGC(p);
				const int sb = TriggerBucketGC(s);
				const int rb = TriggerBucketGC(r);
				if (sb != pb && sb != rb)
					cost += 40u;
			};
			checkTrig(prev.tl, sugg.tl, real.tl);
			checkTrig(prev.tr, sugg.tr, real.tr);
		}
		return cost;
	}

	void RollbackNet::OnHardwareGCReport(uint32_t /*adapterIdx*/, uint32_t port,
	                                     const GameCube::PadStatus& status, GameCube::Clock::time_point /*t*/)
	{
		RollbackNet* self = g_activeNet;
		if (!self || !self->m_connected.load(std::memory_order_acquire) || !self->IsSlotGC(self->m_localPlayer) || !self->m_subframeEnabled)
			return;
		if (port != self->m_gcLocalPort)
			return;
		const WireInput cur = GCPadToWire(status);
		std::lock_guard _lk(self->m_ioMtx);
		if (!self->m_subframeActive || !self->m_script.empty())
			return;
		const int32_t targetFrame = self->m_subframeTargetGekkoFrame;
		const bool crossed = MeaningfulChange(self->m_lastKnownByPeer, cur, true);
		const uint64_t now = NowNs();
		if (crossed)
		{
			self->SendSubframeSuggestion(targetFrame, cur);
			self->m_lastKnownByPeer = cur;
			self->m_lastSuggestFrame = targetFrame;
			self->m_hwCrossFrame = targetFrame;
			self->m_lastHwSuggestNs = now;
		}
		else if (self->m_hwCrossFrame == targetFrame && cur != self->m_lastKnownByPeer && (now - self->m_lastHwSuggestNs) >= 1'000'000ULL)
		{
			self->SendSubframeSuggestion(targetFrame, cur);
			self->m_lastKnownByPeer = cur;
			self->m_lastHwSuggestNs = now;
		}
	}

	void RollbackNet::AdapterSend(::GekkoNetAddress* addr, const char* data, int length)
	{
		if (!g_activeNet || !data || length <= 0)
			return;
		if (addr && addr->data && addr->size >= 1)
		{
			const int slot = static_cast<uint8_t>(reinterpret_cast<const uint8_t*>(addr->data)[0]);
			g_activeNet->SendRawPacketToSlot(slot, data, static_cast<size_t>(length));
		}
		else
		{
			g_activeNet->SendRawPacketBroadcast(data, static_cast<size_t>(length));
		}
	}

	::GekkoNetResult** RollbackNet::AdapterReceive(int* length)
	{
		if (!g_activeNet)
		{
			*length = 0;
			return nullptr;
		}
		g_activeNet->DrainSocketIntoQueues();
		g_activeNet->m_adapterResults.clear();
		for (auto& pkt : g_activeNet->m_gekkoInbox)
		{
			if (pkt.fromSlot < 0 || pkt.fromSlot >= kMaxNetPlayers)
				continue;
			auto* res = static_cast<GekkoNetResult*>(std::malloc(sizeof(GekkoNetResult)));
			res->data_len = static_cast<unsigned int>(pkt.bytes.size());
			res->data = std::malloc(pkt.bytes.size());
			std::memcpy(res->data, pkt.bytes.data(), pkt.bytes.size());
			auto* slotBuf = static_cast<uint8_t*>(std::malloc(1));
			slotBuf[0] = static_cast<uint8_t>(pkt.fromSlot);
			res->addr.data = slotBuf;
			res->addr.size = 1;
			g_activeNet->m_adapterResults.push_back(res);
		}
		g_activeNet->m_gekkoInbox.clear();
		*length = static_cast<int>(g_activeNet->m_adapterResults.size());
		return g_activeNet->m_adapterResults.empty() ? nullptr : g_activeNet->m_adapterResults.data();
	}

	void RollbackNet::AdapterFree(void* dataPtr)
	{
		std::free(dataPtr);
	}

	bool RollbackNet::EnsureSocketBound()
	{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		if (m_sock != -1)
			return true;
#if defined(_WIN32)
		if (!m_wsaStarted)
		{
			WSADATA wsaData{};
			if (::WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
			{
				std::lock_guard lk(m_metaMtx);
				m_lastError = "WSAStartup() failed";
				return false;
			}
			m_wsaStarted = true;
		}
#endif
		SOCKET s = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
		bool isV6 = false;
		if (s != INVALID_SOCKET)
		{
			int reuse = 1;
			::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
			int v6only = 0;
			::setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
			sockaddr_in6 localAddr6{};
			localAddr6.sin6_family = AF_INET6;
			localAddr6.sin6_addr = in6addr_any;
			localAddr6.sin6_port = htons(static_cast<uint16_t>(m_localPort));
			if (::bind(s, reinterpret_cast<sockaddr*>(&localAddr6), sizeof(localAddr6)) == 0)
			{
				isV6 = true;
			}
			else
			{
				::closesocket(s);
				s = INVALID_SOCKET;
			}
		}
		if (s == INVALID_SOCKET)
		{
			s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (s == INVALID_SOCKET)
			{
				std::lock_guard lk(m_metaMtx);
				m_lastError = "socket() failed";
				return false;
			}
			int reuse = 1;
			::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
			sockaddr_in localAddr{};
			localAddr.sin_family = AF_INET;
			localAddr.sin_addr.s_addr = INADDR_ANY;
			localAddr.sin_port = htons(static_cast<uint16_t>(m_localPort));
			if (::bind(s, reinterpret_cast<sockaddr*>(&localAddr), sizeof(localAddr)) == SOCKET_ERROR)
			{
				cemuLog_log(LogType::Force, "[RollbackNet] bind(port={}) failed", m_localPort);
				::closesocket(s);
				std::lock_guard lk(m_metaMtx);
				m_lastError = fmt::format("UDP bind failed on port {}", m_localPort);
				return false;
			}
		}
		// Record actual assigned ephemeral port if m_localPort was 0
		sockaddr_storage boundAddr{};
		socklen_t blen = sizeof(boundAddr);
		if (::getsockname(s, reinterpret_cast<sockaddr*>(&boundAddr), &blen) == 0)
		{
			if (boundAddr.ss_family == AF_INET6)
				m_localPort = ntohs(reinterpret_cast<const sockaddr_in6*>(&boundAddr)->sin6_port);
			else if (boundAddr.ss_family == AF_INET)
				m_localPort = ntohs(reinterpret_cast<const sockaddr_in*>(&boundAddr)->sin_port);
		}
#if defined(_WIN32)
		u_long nonblock = 1;
		::ioctlsocket(s, FIONBIO, &nonblock);
#else
		int flags = ::fcntl(s, F_GETFL, 0);
		::fcntl(s, F_SETFL, flags | O_NONBLOCK);
#endif
		m_sock = static_cast<intptr_t>(s);
		m_socketIsV6 = isV6;
		m_localLanHost = DetectLanIp();
		// Re-resolve configured peer addresses to match the bound socket family.
		{
			std::lock_guard lk(m_metaMtx);
			for (auto& ps : m_peers)
			{
				if (!ps.active || ps.isLocal)
					continue;
				ps.hasPrimary = ParseEndpointToSockaddr(ps.host, ps.port, m_socketIsV6, ps.primaryAddr, ps.primaryLen);
				ps.hasAlt = false;
				ps.useAlt = false;
				if (!ps.host6.empty() && ps.port6 != 0)
				{
					uint8_t tmp[128]{};
					uint32_t tmpLen = 0;
					if (ParseEndpointToSockaddr(ps.host6, ps.port6, m_socketIsV6, tmp, tmpLen))
					{
						if (!ps.hasPrimary)
						{
							std::memcpy(ps.primaryAddr, tmp, 128);
							ps.primaryLen = tmpLen;
							ps.hasPrimary = true;
						}
						else if (!CanonicalAddrsEqual(ps.primaryAddr, tmp))
						{
							std::memcpy(ps.altAddr, tmp, 128);
							ps.altLen = tmpLen;
							ps.hasAlt = true;
						}
					}
				}
			}
		}
		return true;
#else
		return false;
#endif
	}

	void RollbackNet::RunMmEndpointProbe(const std::string& mmHost, uint16_t mmPort, const std::string& token)
	{
		if (token.empty() || mmHost.empty() || mmPort == 0)
			return;
		{
			std::lock_guard lk(m_metaMtx);
			if (m_lastProbeToken == token && m_probeState == "done")
				return;
			m_lastProbeToken = token;
			m_probeState = "probing";
		}

		// Pick a deterministic UDP port in BrawlOnline's 41000..50999 range if none was forced.
		if (m_localPort == 0)
		{
			std::random_device rd;
			m_localPort = 41000 + static_cast<int>(rd() % 10000);
		}
		if (m_localLanHost.empty())
			m_localLanHost = DetectLanIp();

		// Temporarily release m_sock if not yet connected so ENet can probe from the exact P2P port.
		const bool wasConnected = m_connected.load(std::memory_order_acquire);
		if (wasConnected)
			return;
		if (m_sock != -1)
		{
			::closesocket(static_cast<SOCKET>(m_sock));
			m_sock = -1;
		}

		ENetAddress bindAddr{};
		bindAddr.host = ENET_HOST_ANY;
		bindAddr.port = static_cast<enet_uint16>(m_localPort);
		ENetHost* probeHost = enet_host_create(&bindAddr, 1, 2, 0, 0);
		if (!probeHost)
		{
			std::lock_guard lk(m_metaMtx);
			m_probeState = "failed: could not bind probe ENet host";
			EnsureSocketBound();
			return;
		}
		ENetAddress mmAddr{};
		mmAddr.port = mmPort;
		if (enet_address_set_host(&mmAddr, mmHost.c_str()) != 0)
		{
			enet_host_destroy(probeHost);
			std::lock_guard lk(m_metaMtx);
			m_probeState = "failed: could not resolve mm host";
			EnsureSocketBound();
			return;
		}
		ENetPeer* mmPeer = enet_host_connect(probeHost, &mmAddr, 2, 0);
		bool ok = false;
		if (mmPeer)
		{
			const uint64_t deadline = NowNs() + 2'500'000'000ULL;
			bool sent = false;
			while (NowNs() < deadline && !ok)
			{
				ENetEvent ev{};
				while (enet_host_service(probeHost, &ev, 20) > 0)
				{
					if (ev.type == ENET_EVENT_TYPE_CONNECT && !sent)
					{
						picojson::object lan;
						lan["host"] = picojson::value(m_localLanHost);
						lan["port"] = picojson::value(static_cast<double>(m_localPort));
						picojson::object msg;
						msg["type"] = picojson::value("mods-endpoint");
						msg["token"] = picojson::value(token);
						msg["lan"] = picojson::value(lan);
						const std::string text = picojson::value(msg).serialize();
						enet_peer_send(mmPeer, 0, enet_packet_create(text.data(), text.size(), ENET_PACKET_FLAG_RELIABLE));
						enet_host_flush(probeHost);
						sent = true;
					}
					else if (ev.type == ENET_EVENT_TYPE_RECEIVE)
					{
						const std::string resp(reinterpret_cast<const char*>(ev.packet->data), ev.packet->dataLength);
						enet_packet_destroy(ev.packet);
						if (resp.find("mods-endpoint-resp") != std::string::npos)
							ok = true;
					}
					else if (ev.type == ENET_EVENT_TYPE_DISCONNECT)
					{
						break;
					}
				}
			}
			enet_peer_reset(mmPeer);
		}
		enet_host_destroy(probeHost);

		{
			std::lock_guard lk(m_metaMtx);
			m_probeState = ok ? "done" : "failed: timeout";
		}
		cemuLog_log(LogType::Force, "[RollbackNet] mm mods-endpoint probe on :{} (lan {}:{}) -> {}",
			m_localPort, m_localLanHost, m_localPort, ok ? "OK" : "TIMEOUT");
		EnsureSocketBound();
	}

	bool RollbackNet::InitFromEnv()
	{
		if (m_configured.load(std::memory_order_acquire))
			return true;

		// Common tuning overrides
		if (const auto cliDelay = LaunchSettings::GetInputDelay(); cliDelay.has_value())
			m_inputDelay = std::clamp(*cliDelay, 0, 9);
		if (const char* envDelay = std::getenv("CEMU_NET_DELAY"); envDelay && envDelay[0])
			m_inputDelay = std::clamp(std::atoi(envDelay), 0, 9);
		if (const char* envMaxRb = std::getenv("CEMU_NET_MAX_ROLLBACK"); envMaxRb && envMaxRb[0])
			m_maxRollback = std::clamp(std::atoi(envMaxRb), 1, 12);
		if (const char* envSub = std::getenv("CEMU_NET_SUBFRAME"); envSub && envSub[0])
			m_subframeEnabled = (envSub[0] != '0');
		else if (const char* envPprSub = std::getenv("PPR_GPRB_SUGGEST"); envPprSub && envPprSub[0])
			m_subframeEnabled = (envPprSub[0] != '0');
		if (const char* envSimLat = std::getenv("CEMU_NET_SIM_LATENCY_MS"); envSimLat && envSimLat[0])
			m_simLatencyNs = static_cast<uint64_t>(std::max(0, std::atoi(envSimLat))) * 1'000'000ULL;
		if (const char* envFrames = std::getenv("CEMU_NET_FRAMES"); envFrames && envFrames[0])
			m_sessionFrames = std::strtoull(envFrames, nullptr, 10);
		if (const char* envGcPort = std::getenv("CEMU_NET_GC_PORT"); envGcPort && envGcPort[0])
			m_gcLocalPort = static_cast<uint32_t>(std::clamp(std::atoi(envGcPort), 0, 3));

		// Optional scripted inputs (CEMU_NET_SCRIPT)
		if (const char* envScript = std::getenv("CEMU_NET_SCRIPT"); envScript && envScript[0])
		{
			if (FILE* f = std::fopen(envScript, "r"))
			{
				char line[256];
				while (std::fgets(line, sizeof(line), f))
				{
					if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
						continue;
					double s = 0, e = 0;
					char btns[128] = {};
					float lx = 0, ly = 0;
					if (std::sscanf(line, "%lf %lf %127s %f %f", &s, &e, btns, &lx, &ly) >= 3)
						m_script.push_back({s, e, ParseButtons(btns), lx, ly});
				}
				std::fclose(f);
			}
		}

		// 1. BrawlOnline --mods-room / PPR_MODS_ROOM mode
		BrawlOnline::ModsRoomConfig roomCfg;
		if (BrawlOnline::ParseModsRoomConfig(roomCfg))
		{
			m_roomMode = true;
			m_localPlayer = 0;
			m_localPort = roomCfg.localPort;
			m_inputDelay = roomCfg.delay;
			m_gcMode = (roomCfg.controller == "gc");
			m_gcSlotMask = m_gcMode ? 0x0Fu : 0u;
			m_gcLocalPort = static_cast<uint32_t>(roomCfg.localPad);
			m_rtc = roomCfg.rtc;
			m_startBootFrame = roomCfg.startBootFrame;
			m_directStartRequested.store(true, std::memory_order_release);
			{
				std::lock_guard lk(m_metaMtx);
				m_phase = "armed";
			}
			m_configured.store(true, std::memory_order_release);
			cemuLog_log(LogType::Force,
				"[RollbackNet] Armed BrawlOnline --mods-room ({}, build={}, ctrl={}, delay={}f, port={}, startFrame={})",
				roomCfg.isHost ? "host" : fmt::format("join {}", roomCfg.joinCode),
				roomCfg.buildHash.substr(0, 8), roomCfg.controller, m_inputDelay, m_localPort, m_startBootFrame);
			return true;
		}

		// 2. BrawlOnline --machine-session / PPR_MACHINE_SESSION (direct 2-4P JSON)
		if (const auto machJson = LaunchSettings::GetMachineSessionJson(); machJson.has_value() && !machJson->empty())
		{
			picojson::value v;
			if (picojson::parse(v, *machJson).empty() && v.is<picojson::object>())
			{
				const auto& o = v.get<picojson::object>();
				auto getNum = [&](const char* k, double def) {
					auto it = o.find(k);
					return (it != o.end() && it->second.is<double>()) ? it->second.get<double>() : def;
				};
				auto getStr = [&](const char* k, const char* def) -> std::string {
					auto it = o.find(k);
					return (it != o.end() && it->second.is<std::string>()) ? it->second.get<std::string>() : def;
				};
				m_localPlayer = std::clamp(static_cast<int>(getNum("slot", 0)), 0, kMaxNetPlayers - 1);
				m_localPort = std::clamp(static_cast<int>(getNum("port", 7000 + m_localPlayer)), 0, 65535);
				m_inputDelay = std::clamp(static_cast<int>(getNum("delay", m_inputDelay)), 0, 9);
				m_gcMode = (getStr("controller", "gc") == "gc");
				m_gcSlotMask = m_gcMode ? 0x0Fu : 0u;
				m_rtc = static_cast<uint64_t>(getNum("rtc", 1767225600.0));
				m_startBootFrame = static_cast<uint64_t>(std::max(1.0, getNum("start_boot_frame", 1.0)));
				if (o.count("frames"))
					m_sessionFrames = static_cast<uint64_t>(std::max(0.0, getNum("frames", 0.0)));

				std::lock_guard lk(m_metaMtx);
				m_peers = {};
				m_peers[m_localPlayer].active = true;
				m_peers[m_localPlayer].isLocal = true;
				m_peers[m_localPlayer].slot = m_localPlayer;
				int maxSlot = m_localPlayer;
				if (auto pit = o.find("peers"); pit != o.end() && pit->second.is<picojson::array>())
				{
					for (const auto& pv : pit->second.get<picojson::array>())
					{
						if (!pv.is<picojson::object>())
							continue;
						const auto& po = pv.get<picojson::object>();
						int s = po.count("slot") && po.at("slot").is<double>() ? static_cast<int>(po.at("slot").get<double>()) : -1;
						std::string h = po.count("host") && po.at("host").is<std::string>() ? po.at("host").get<std::string>() : "";
						int p = po.count("port") && po.at("port").is<double>() ? static_cast<int>(po.at("port").get<double>()) : 0;
						if (s < 0 || s >= kMaxNetPlayers || s == m_localPlayer || h.empty() || p <= 0 || p > 65535)
							continue;
						PeerSlot ps{};
						ps.active = true;
						ps.isLocal = false;
						ps.slot = s;
						ps.host = h;
						ps.port = static_cast<uint16_t>(p);
						ps.hasPrimary = ParseEndpointToSockaddr(h, ps.port, m_socketIsV6, ps.primaryAddr, ps.primaryLen);
						m_peers[s] = std::move(ps);
						maxSlot = std::max(maxSlot, s);
					}
				}
				m_numPlayers = maxSlot + 1;
				m_phase = "armed";
				if (!EnsureSocketBound())
					return false;
				m_directStartRequested.store(true, std::memory_order_release);
				m_configured.store(true, std::memory_order_release);
				cemuLog_log(LogType::Force,
					"[RollbackNet] Armed --machine-session P{}/{} local=:{} delay={}f gc={} startFrame={}",
					m_localPlayer, m_numPlayers, m_localPort, m_inputDelay, m_gcMode ? "ON" : "OFF", m_startBootFrame);
				return true;
			}
		}

		// 3. Legacy CEMU_NET_PEER env vars (100% backwards-compatible 2P)
		const char* envPeer = std::getenv("CEMU_NET_PEER");
		if (!envPeer || !envPeer[0])
			return false;

		std::string peerSpec(envPeer);
		const size_t colon = peerSpec.rfind(':');
		if (colon == std::string::npos)
		{
			cemuLog_log(LogType::Force, "[RollbackNet] Invalid CEMU_NET_PEER='{}' (expected host:port)", peerSpec);
			return false;
		}
		m_peerHost = peerSpec.substr(0, colon);
		m_peerPort = std::atoi(peerSpec.substr(colon + 1).c_str());

		if (const char* envLocal = std::getenv("CEMU_NET_LOCAL_PORT"); envLocal && envLocal[0])
			m_localPort = std::atoi(envLocal);
		if (const char* envPlayer = std::getenv("CEMU_NET_PLAYER"); envPlayer && envPlayer[0])
			m_localPlayer = std::clamp(std::atoi(envPlayer), 0, 1);
		if (const char* envStart = std::getenv("CEMU_NET_START_FRAME"); envStart && envStart[0])
			m_startBootFrame = std::strtoull(envStart, nullptr, 10);
		else
			m_startBootFrame = 3450;
		if (m_sessionFrames == 0)
			m_sessionFrames = 300;
		if (const char* envGc = std::getenv("CEMU_NET_GC"); envGc && envGc[0])
		{
			m_gcMode = (envGc[0] != '0');
			m_gcSlotMask = m_gcMode ? 0x0Fu : 0u;
		}

		{
			std::lock_guard lk(m_metaMtx);
			m_peers = {};
			m_numPlayers = 2;
			m_peers[m_localPlayer].active = true;
			m_peers[m_localPlayer].isLocal = true;
			m_peers[m_localPlayer].slot = m_localPlayer;
			const int remoteSlot = 1 - m_localPlayer;
			m_peers[remoteSlot].active = true;
			m_peers[remoteSlot].isLocal = false;
			m_peers[remoteSlot].slot = remoteSlot;
			m_peers[remoteSlot].host = m_peerHost;
			m_peers[remoteSlot].port = static_cast<uint16_t>(m_peerPort);
			m_peers[remoteSlot].hasPrimary = ParseEndpointToSockaddr(m_peerHost, static_cast<uint16_t>(m_peerPort), m_socketIsV6,
				m_peers[remoteSlot].primaryAddr, m_peers[remoteSlot].primaryLen);
			m_phase = "armed";
		}

		if (!EnsureSocketBound())
			return false;

		m_directStartRequested.store(true, std::memory_order_release);
		m_configured.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force,
			"[RollbackNet] BrawlOnline/GekkoNet P{} local=:{} peer={}:{} delay={}f maxRb={}f subframe={} gc={} simLat={}ms startFrame={}",
			m_localPlayer, m_localPort, m_peerHost, m_peerPort, m_inputDelay, m_maxRollback,
			m_subframeEnabled ? "ON" : "OFF", m_gcMode ? "ON" : "OFF", m_simLatencyNs / 1'000'000ULL, m_startBootFrame);
		return true;
	}

	void RollbackNet::UpdateRoomMembers(int localSlot, const std::vector<BrawlOnline::RoomMember>& members,
	                                    const std::string& mmHost, uint16_t mmPort, const std::string& token, bool probed)
	{
		if (localSlot < 0 || localSlot >= kMaxNetPlayers)
			return;
		if (!probed && !token.empty() && !m_connected.load(std::memory_order_acquire))
			RunMmEndpointProbe(mmHost, mmPort, token);

		std::lock_guard lk(m_metaMtx);
		m_localPlayer = localSlot;
		std::string myPublicHost;
		for (const auto& m : members)
		{
			if (m.slot == localSlot && !m.host.empty())
				myPublicHost = m.host;
		}
		if (!myPublicHost.empty())
			m_localPublicHost = myPublicHost;

		// Update slots before session locks in
		if (!m_connected.load(std::memory_order_acquire))
		{
			m_peers = {};
			int maxSlot = localSlot;
			int readyRemotes = 0;
			int totalRemotes = 0;
			for (const auto& m : members)
			{
				if (m.slot < 0 || m.slot >= kMaxNetPlayers)
					continue;
				PeerSlot ps{};
				ps.active = true;
				ps.isLocal = (m.slot == localSlot);
				ps.slot = m.slot;
				ps.name = m.displayName;
				ps.code = m.connectCode;
				if (!ps.isLocal)
				{
					totalRemotes++;
					// BrawlOnline / Slippi LAN rule: if both share external IP, connect via LAN address!
					const bool sameLan = (!m_localPublicHost.empty() && !m.host.empty() && m.host == m_localPublicHost && !m.lanHost.empty() && m.lanPort > 0);
					ps.host = sameLan ? m.lanHost : m.host;
					ps.port = sameLan ? m.lanPort : m.port;
					if (!ps.host.empty() && ps.port > 0)
					{
						ps.hasPrimary = ParseEndpointToSockaddr(ps.host, ps.port, m_socketIsV6, ps.primaryAddr, ps.primaryLen);
						if (ps.hasPrimary)
							readyRemotes++;
					}
				}
				m_peers[m.slot] = std::move(ps);
				maxSlot = std::max(maxSlot, m.slot);
			}
			m_numPlayers = std::max(2, maxSlot + 1);
			m_roomReadyForStart = (totalRemotes > 0 && readyRemotes == totalRemotes);
		}
	}

	void RollbackNet::SetInputDelay(int delay)
	{
		const int clamped = std::clamp(delay, 0, 9);
		m_inputDelay = clamped;
		if (m_gekko && m_localHandle >= 0)
			gekko_set_local_delay(m_gekko, m_localHandle, static_cast<unsigned char>(clamped));
	}

	void RollbackNet::SetControllerMode(const std::string& controller)
	{
		m_gcMode = (controller == "gc");
		m_gcSlotMask = m_gcMode ? 0x0Fu : 0u;
	}

	std::optional<std::string> RollbackNet::ConfigureDirectHost(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                                            int delay, bool gcMode, uint64_t startBootFrame)
	{
		if (m_connected.load(std::memory_order_acquire))
			return "netplay session already running";
		if (peerHost.empty() || peerPort == 0)
			return "peer host and port are required";
		m_roomMode = false;
		m_localPlayer = 0;
		m_localPort = localPort;
		m_peerHost = peerHost;
		m_peerPort = peerPort;
		m_inputDelay = std::clamp(delay, 0, 9);
		m_gcSlotMask = gcMode ? 0x0Fu : 0u;
		m_gcMode = (m_gcSlotMask != 0);
		m_startBootFrame = startBootFrame;
		m_sessionFrames = 0;
		{
			std::lock_guard lk(m_metaMtx);
			m_peers = {};
			m_numPlayers = 2;
			m_peers[0].active = true;
			m_peers[0].isLocal = true;
			m_peers[0].slot = 0;
			m_peers[1].active = true;
			m_peers[1].isLocal = false;
			m_peers[1].slot = 1;
			m_peers[1].host = peerHost;
			m_peers[1].port = peerPort;
			m_peers[1].hasPrimary = ParseEndpointToSockaddr(peerHost, peerPort, true, m_peers[1].primaryAddr, m_peers[1].primaryLen);
			if (!m_peers[1].hasPrimary && !ParseEndpointToSockaddr(peerHost, peerPort, false, m_peers[1].primaryAddr, m_peers[1].primaryLen))
				return fmt::format("failed to resolve peer host '{}'", peerHost);
			m_lastError.clear();
			m_phase = "hosting";
		}
		if (!EnsureSocketBound())
			return LastError();
		m_directStartRequested.store(false, std::memory_order_release);
		m_configured.store(true, std::memory_order_release);
		return std::nullopt;
	}

	std::optional<std::string> RollbackNet::ConfigureDirectJoin(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                                            int slot, int delay, bool gcMode, uint64_t startBootFrame)
	{
		if (m_connected.load(std::memory_order_acquire))
			return "netplay session already running";
		if (peerHost.empty() || peerPort == 0)
			return "host and port are required";
		if (slot < 1 || slot >= kMaxNetPlayers)
			return "slot must be 1..3";
		m_roomMode = false;
		m_localPlayer = slot;
		m_localPort = localPort;
		m_peerHost = peerHost;
		m_peerPort = peerPort;
		m_inputDelay = std::clamp(delay, 0, 9);
		m_gcSlotMask = gcMode ? 0x0Fu : 0u;
		m_gcMode = (m_gcSlotMask != 0);
		m_startBootFrame = startBootFrame;
		m_sessionFrames = 0;
		{
			std::lock_guard lk(m_metaMtx);
			m_peers = {};
			m_numPlayers = slot + 1;
			m_peers[slot].active = true;
			m_peers[slot].isLocal = true;
			m_peers[slot].slot = slot;
			m_peers[0].active = true;
			m_peers[0].isLocal = false;
			m_peers[0].slot = 0;
			m_peers[0].host = peerHost;
			m_peers[0].port = peerPort;
			m_peers[0].hasPrimary = ParseEndpointToSockaddr(peerHost, peerPort, true, m_peers[0].primaryAddr, m_peers[0].primaryLen);
			if (!m_peers[0].hasPrimary && !ParseEndpointToSockaddr(peerHost, peerPort, false, m_peers[0].primaryAddr, m_peers[0].primaryLen))
				return fmt::format("failed to resolve host '{}'", peerHost);
			m_lastError.clear();
			m_phase = "joining";
		}
		if (!EnsureSocketBound())
			return LastError();
		m_directStartRequested.store(true, std::memory_order_release);
		m_configured.store(true, std::memory_order_release);
		return std::nullopt;
	}

	std::optional<std::string> RollbackNet::ConfigureMatchHandover(int localSlot, uint16_t localPort,
	                                                               const std::vector<HandoverPeer>& peers,
	                                                               int delay, bool gcMode, uint8_t gcSlotMask)
	{
		if (m_connected.load(std::memory_order_acquire))
			StopSession();
		if (peers.size() < 2 || peers.size() > static_cast<size_t>(kMaxNetPlayers))
			return "match handover requires 2..4 players";
		if (localSlot < 0 || localSlot >= kMaxNetPlayers)
			return "invalid local slot";
		m_roomMode = false;
		m_localPlayer = localSlot;
		m_localPort = localPort;
		m_inputDelay = std::clamp(delay, 0, 9);
		m_gcSlotMask = (gcSlotMask != 0) ? gcSlotMask : (gcMode ? 0x0Fu : 0u);
		m_gcMode = (m_gcSlotMask != 0);
		m_startBootFrame = 0;
		m_sessionFrames = 0;
		m_peerDisconnected.store(false, std::memory_order_release);
		m_stallStartNs.store(0, std::memory_order_release);
		m_lastSimFrame.store(0, std::memory_order_release);
		m_stats = NetStats{};
		{
			std::lock_guard lk(m_metaMtx);
			m_peers = {};
			int maxSlot = localSlot;
			for (const auto& p : peers)
			{
				if (p.slot < 0 || p.slot >= kMaxNetPlayers)
					continue;
				maxSlot = std::max(maxSlot, p.slot);
				auto& ps = m_peers[p.slot];
				ps.active = true;
				ps.isLocal = p.isLocal;
				ps.slot = p.slot;
				ps.name = p.name;
				ps.code = p.code;
				if (!p.isLocal)
				{
					ps.host = p.host;
					ps.port = p.port;
					ps.host6 = p.host6;
					ps.port6 = p.port6;
					const bool hasV4 = !p.host.empty() && p.port != 0;
					const bool hasV6 = !p.host6.empty() && p.port6 != 0;
					if (!hasV4 && !hasV6)
						return fmt::format("peer slot {} has no endpoint", p.slot);
				}
			}
			m_numPlayers = maxSlot + 1;
			m_lastError.clear();
			m_phase = "handover_ready";
		}
		if (!EnsureSocketBound())
			return LastError();
		m_directStartRequested.store(false, std::memory_order_release);
		m_configured.store(true, std::memory_order_release);
		return std::nullopt;
	}

	std::optional<std::string> RollbackNet::RequestDirectStart()
	{
		if (!m_configured.load(std::memory_order_acquire))
			return "netplay session is not configured";
		m_directStartRequested.store(true, std::memory_order_release);
		return std::nullopt;
	}

	bool RollbackNet::ShouldAutoStartAtBoundary(uint64_t bootSwapCount) const
	{
		if (!m_configured.load(std::memory_order_acquire))
			return false;
		if (bootSwapCount < m_startBootFrame)
			return false;
		if (!m_directStartRequested.load(std::memory_order_acquire))
			return false;
		if (m_roomMode)
		{
			std::lock_guard lk(m_metaMtx);
			return m_roomReadyForStart;
		}
		return true;
	}

	void RollbackNet::StopSession()
	{
		m_stopRequested.store(true, std::memory_order_release);
		m_connected.store(false, std::memory_order_release);
		m_configured.store(false, std::memory_order_release);
		m_peerDisconnected.store(false, std::memory_order_release);
		m_stallStartNs.store(0, std::memory_order_release);
		m_lastSimFrame.store(0, std::memory_order_release);
		StopIoThread();
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			prov->set_report_hook(nullptr);
		}
#endif
		{
			std::lock_guard lk(m_metaMtx);
			if (m_gekko)
			{
				gekko_destroy(&m_gekko);
				m_gekko = nullptr;
			}
			if (g_activeNet == this)
				g_activeNet = nullptr;
			m_sessionStarted = false;
			m_localHandle = -1;
			m_phase = "stopped";
			for (auto& p : m_peers)
			{
				p.connected = false;
				p.gekkoHandle = -1;
			}
		}
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		if (m_sock != -1)
		{
			::closesocket(static_cast<SOCKET>(m_sock));
			m_sock = -1;
		}
#endif
		{
			std::lock_guard _lk(m_ioMtx);
			m_subframeActive = false;
			m_delayQueue.clear();
			m_readyPackets.clear();
			m_gekkoInbox.clear();
		}
		m_stats = NetStats{};
		m_ioPacketsSent.store(0, std::memory_order_relaxed);
		m_ioPacketsReceived.store(0, std::memory_order_relaxed);
		m_ioSuggestionsSent.store(0, std::memory_order_relaxed);
		PushTelemetryToBridge();
	}

	int RollbackNet::MatchPeerSlotByAddr(const void* sockaddrPtr) const
	{
		std::lock_guard lk(m_metaMtx);
		int singleRemote = -1;
		int remoteCount = 0;
		for (int i = 0; i < kMaxNetPlayers; ++i)
		{
			auto& p = const_cast<PeerSlot&>(m_peers[i]);
			if (!p.active || p.isLocal)
				continue;
			remoteCount++;
			singleRemote = i;
			if (p.hasPrimary && CanonicalAddrsEqual(p.primaryAddr, sockaddrPtr))
			{
				p.useAlt = false;
				return i;
			}
			if (p.hasAlt && CanonicalAddrsEqual(p.altAddr, sockaddrPtr))
			{
				p.useAlt = true;
				return i;
			}
		}
		return (remoteCount == 1) ? singleRemote : -1;
	}

	int RollbackNet::FindPeerSlotByGekkoHandle(int handle) const
	{
		std::lock_guard lk(m_metaMtx);
		for (int i = 0; i < kMaxNetPlayers; ++i)
		{
			if (m_peers[i].active && !m_peers[i].isLocal && m_peers[i].gekkoHandle == handle)
				return i;
		}
		return -1;
	}

	void RollbackNet::SendRawPacketToSlot(int slot, const void* data, size_t len)
	{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		if (m_sock == -1 || slot < 0 || slot >= kMaxNetPlayers)
			return;
		uint8_t addrA[128]{}, addrB[128]{};
		uint32_t lenA = 0, lenB = 0;
		bool sendA = false, sendB = false;
		{
			std::lock_guard lk(m_metaMtx);
			const auto& p = m_peers[slot];
			if (!p.active || p.isLocal)
				return;
			if (!p.helloReceived && p.hasAlt && p.hasPrimary)
			{
				std::memcpy(addrA, p.primaryAddr, 128); lenA = p.primaryLen; sendA = true;
				std::memcpy(addrB, p.altAddr, 128); lenB = p.altLen; sendB = true;
			}
			else if (p.useAlt && p.hasAlt)
			{
				std::memcpy(addrA, p.altAddr, 128); lenA = p.altLen; sendA = true;
			}
			else if (p.hasPrimary)
			{
				std::memcpy(addrA, p.primaryAddr, 128); lenA = p.primaryLen; sendA = true;
			}
			else if (p.hasAlt)
			{
				std::memcpy(addrA, p.altAddr, 128); lenA = p.altLen; sendA = true;
			}
		}
		if (sendA)
		{
			::sendto(static_cast<SOCKET>(m_sock), reinterpret_cast<const char*>(data), static_cast<int>(len), 0,
				reinterpret_cast<const sockaddr*>(addrA), static_cast<socklen_t>(lenA));
			m_ioPacketsSent.fetch_add(1, std::memory_order_relaxed);
		}
		if (sendB)
		{
			::sendto(static_cast<SOCKET>(m_sock), reinterpret_cast<const char*>(data), static_cast<int>(len), 0,
				reinterpret_cast<const sockaddr*>(addrB), static_cast<socklen_t>(lenB));
			m_ioPacketsSent.fetch_add(1, std::memory_order_relaxed);
		}
#endif
	}

	void RollbackNet::SendRawPacketBroadcast(const void* data, size_t len)
	{
		for (int i = 0; i < kMaxNetPlayers; ++i)
		{
			bool isRemote = false;
			{
				std::lock_guard lk(m_metaMtx);
				isRemote = m_peers[i].active && !m_peers[i].isLocal && m_peers[i].port != 0;
			}
			if (isRemote)
				SendRawPacketToSlot(i, data, len);
		}
	}

	void RollbackNet::SendSubframeSuggestion(int32_t frame, const WireInput& input)
	{
		uint8_t buf[kSuggestHeaderSize + sizeof(WireInput)];
		buf[0] = kSuggestTag;
		buf[1] = kSuggestVersion;
		std::memcpy(buf + 2, &frame, 4);
		const uint32_t seq = ++m_suggestSeq;
		std::memcpy(buf + 6, &seq, 4);
		std::memcpy(buf + kSuggestHeaderSize, &input, sizeof(WireInput));
		SendRawPacketBroadcast(buf, sizeof(buf));
		m_ioSuggestionsSent.fetch_add(1, std::memory_order_relaxed);
	}

	void RollbackNet::StartIoThread()
	{
		if (m_ioThread.joinable())
			return;
		m_ioStop.store(false, std::memory_order_release);
		m_ioThread = std::thread(&RollbackNet::IoThreadMain, this);
	}

	void RollbackNet::StopIoThread()
	{
		m_ioStop.store(true, std::memory_order_release);
		if (m_ioThread.joinable())
			m_ioThread.join();
	}

	void RollbackNet::IoThreadMain()
	{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		uint8_t buf[2048];
		while (!m_ioStop.load(std::memory_order_acquire))
		{
			const uint64_t now = NowNs();
			if (m_sock != -1)
			{
				sockaddr_storage src{};
				socklen_t slen = sizeof(src);
				while (true)
				{
					slen = sizeof(src);
					const int n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
						reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
						reinterpret_cast<sockaddr*>(&src), &slen));
					if (n <= 0)
						break;
					m_ioPacketsReceived.fetch_add(1, std::memory_order_relaxed);
					PendingPacket pp;
					pp.fromSlot = MatchPeerSlotByAddr(&src);
					pp.bytes.assign(buf, buf + n);
					std::lock_guard _lk(m_ioMtx);
					if (m_simLatencyNs > 0)
					{
						QueuedPkt qp;
						qp.deliverNs = now + m_simLatencyNs;
						qp.pkt = std::move(pp);
						m_delayQueue.push_back(std::move(qp));
					}
					else
					{
						m_readyPackets.push_back(std::move(pp));
					}
				}
			}

			{
				std::lock_guard _lk(m_ioMtx);
				if (!m_delayQueue.empty())
				{
					size_t w = 0;
					for (size_t i = 0; i < m_delayQueue.size(); ++i)
					{
						if (m_delayQueue[i].deliverNs <= now)
							m_readyPackets.push_back(std::move(m_delayQueue[i].pkt));
						else
						{
							if (w != i)
								m_delayQueue[w] = std::move(m_delayQueue[i]);
							++w;
						}
					}
					m_delayQueue.resize(w);
				}

				if (m_subframeEnabled && m_subframeActive && !m_script.empty() && m_curFramePeriodNs > 0)
				{
					const double phase = std::clamp(
						(now > m_curFrameStartNs) ? static_cast<double>(now - m_curFrameStartNs) / static_cast<double>(m_curFramePeriodNs) : 0.0,
						0.0, 0.99);
					if (phase >= 0.05)
					{
						PadInput pi{};
						if (TryReadLocalScriptInput(m_subframeScriptIdx, phase, pi))
						{
							const WireInput cur = PackInput(pi);
							if (MeaningfulChange(m_lastKnownByPeer, cur, IsSlotGC(m_localPlayer)))
							{
								SendSubframeSuggestion(m_subframeTargetGekkoFrame, cur);
								m_lastKnownByPeer = cur;
								m_lastSuggestFrame = m_subframeTargetGekkoFrame;
							}
						}
					}
				}
			}

			std::this_thread::sleep_for(std::chrono::microseconds(1000));
		}
#endif
	}

	void RollbackNet::DrainSocketIntoQueues()
	{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		std::vector<PendingPacket> batch;
		if (m_ioThread.joinable())
		{
			std::lock_guard _lk(m_ioMtx);
			batch.swap(m_readyPackets);
		}
		else if (m_sock != -1)
		{
			const uint64_t now = NowNs();
			uint8_t buf[2048];
			sockaddr_storage src{};
			socklen_t slen = sizeof(src);
			while (true)
			{
				slen = sizeof(src);
				const int n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
					reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
					reinterpret_cast<sockaddr*>(&src), &slen));
				if (n <= 0)
					break;
				m_ioPacketsReceived.fetch_add(1, std::memory_order_relaxed);
				PendingPacket pp;
				pp.fromSlot = MatchPeerSlotByAddr(&src);
				pp.bytes.assign(buf, buf + n);
				if (m_simLatencyNs > 0)
				{
					QueuedPkt qp;
					qp.deliverNs = now + m_simLatencyNs;
					qp.pkt = std::move(pp);
					m_delayQueue.push_back(std::move(qp));
				}
				else
				{
					batch.push_back(std::move(pp));
				}
			}
			if (!m_delayQueue.empty())
			{
				size_t w = 0;
				for (size_t i = 0; i < m_delayQueue.size(); ++i)
				{
					if (m_delayQueue[i].deliverNs <= now)
						batch.push_back(std::move(m_delayQueue[i].pkt));
					else
					{
						if (w != i)
							m_delayQueue[w] = std::move(m_delayQueue[i]);
						++w;
					}
				}
				m_delayQueue.resize(w);
			}
		}

		for (auto& pp : batch)
		{
			auto& bytes = pp.bytes;
			if (bytes.size() == kSuggestHeaderSize + sizeof(WireInput) &&
				bytes[0] == kSuggestTag && bytes[1] == kSuggestVersion)
			{
				int remoteHandle = -1;
				if (pp.fromSlot >= 0 && pp.fromSlot < kMaxNetPlayers)
				{
					std::lock_guard lk(m_metaMtx);
					remoteHandle = m_peers[pp.fromSlot].gekkoHandle;
				}
				if (m_subframeEnabled && m_gekko && remoteHandle >= 0)
				{
					int32_t frame = 0;
					uint32_t seq = 0;
					std::memcpy(&frame, bytes.data() + 2, 4);
					std::memcpy(&seq, bytes.data() + 6, 4);
					gekko_add_input_suggestion(m_gekko, remoteHandle, frame, seq, bytes.data() + kSuggestHeaderSize);
					m_stats.suggestionsReceived++;
				}
			}
			else if (bytes.size() == sizeof(HelloDatagram) && bytes[0] == kHelloTag && bytes[1] == kHelloVersion)
			{
				// Late hello datagram; ignore once GekkoNet is running
			}
			else if (bytes.size() >= 4 && (std::memcmp(bytes.data(), "S4SS", 4) == 0 || std::memcmp(bytes.data(), "S4MS", 4) == 0 || std::memcmp(bytes.data(), "S4SK", 4) == 0))
			{
				// Ignore stray Smash 4 pre-match / stage-strike datagrams on the reused UDP port
			}
			else
			{
				m_gekkoInbox.push_back(std::move(pp));
			}
		}
#endif
	}

	void RollbackNet::PollNetwork()
	{
		DrainSocketIntoQueues();
		if (m_gekko)
		{
			gekko_network_poll(m_gekko);
			ProcessGekkoSessionEvents();
		}
	}

	void RollbackNet::ProcessGekkoSessionEvents()
	{
		if (!m_gekko)
			return;
		int count = 0;
		GekkoSessionEvent** events = gekko_session_events(m_gekko, &count);
		for (int i = 0; i < count; ++i)
		{
			GekkoSessionEvent* ev = events[i];
			switch (ev->type)
			{
			case GekkoSessionStarted:
				m_sessionStarted = true;
				m_peerDisconnected.store(false, std::memory_order_release);
				cemuLog_log(LogType::Force, "[RollbackNet] P{} GekkoNet session STARTED ({} players)!", m_localPlayer, m_numPlayers);
				break;
			case GekkoPlayerConnected:
			{
				const int slot = FindPeerSlotByGekkoHandle(ev->data.connected.handle);
				if (slot >= 0)
				{
					std::lock_guard lk(m_metaMtx);
					m_peers[slot].connected = true;
				}
				cemuLog_log(LogType::Force, "[RollbackNet] P{} GekkoNet remote actor {} (slot {}) connected",
					m_localPlayer, ev->data.connected.handle, slot);
				break;
			}
			case GekkoPlayerDisconnected:
			{
				const int slot = FindPeerSlotByGekkoHandle(ev->data.disconnected.handle);
				if (slot >= 0)
				{
					std::lock_guard lk(m_metaMtx);
					m_peers[slot].connected = false;
				}
				m_peerDisconnected.store(true, std::memory_order_release);
				cemuLog_log(LogType::Force, "[RollbackNet] P{} GekkoNet remote actor {} (slot {}) disconnected",
					m_localPlayer, ev->data.disconnected.handle, slot);
				break;
			}
			case GekkoDesyncDetected:
				m_stats.desyncsDetected++;
				cemuLog_log(LogType::Force,
					"[RollbackNet] P{} GEKKONET DESYNC DETECTED frame={} local=0x{:08x} remote=0x{:08x}",
					m_localPlayer, ev->data.desynced.frame,
					ev->data.desynced.local_checksum, ev->data.desynced.remote_checksum);
				if (Smash4Online::IsGameplayRollbackEnabled())
				{
					cemuLog_log(LogType::Force, "[RollbackNet] P{} DESYNC TRACE frame={}: [atFrame: {}] [now: {}]",
						m_localPlayer, ev->data.desynced.frame,
						Smash4Online::LookupGameplayChecksumTrace(ev->data.desynced.frame),
						Smash4Online::DescribeGameplayState());
				}
				break;
			default:
				break;
			}
		}
	}

	bool RollbackNet::StartSession(uint64_t localRamHash, uint64_t localThrHash, uint64_t timeoutMs)
	{
		if (!m_configured.load(std::memory_order_acquire))
			return false;
		// Ensure no stale IO thread or Gekko session survives across consecutive matches
		StopIoThread();
		if (m_gekko)
		{
			gekko_destroy(&m_gekko);
			m_gekko = nullptr;
		}
		if (!EnsureSocketBound())
			return false;

		m_stopRequested.store(false, std::memory_order_release);
		m_peerDisconnected.store(false, std::memory_order_release);
		m_stallStartNs.store(0, std::memory_order_release);
		m_lastSimFrame.store(0, std::memory_order_release);
		m_stats = NetStats{};
		m_ioPacketsSent.store(0, std::memory_order_relaxed);
		m_ioPacketsReceived.store(0, std::memory_order_relaxed);
		m_ioSuggestionsSent.store(0, std::memory_order_relaxed);
		{
			std::lock_guard _lk(m_ioMtx);
			m_delayQueue.clear();
			m_readyPackets.clear();
			m_gekkoInbox.clear();
		}
		{
			std::lock_guard lk(m_metaMtx);
			m_phase = "connecting";
			m_lastError.clear();
		}
		PushTelemetryToBridge();

		// Build list of active slots (sorted 0..kMaxNetPlayers-1)
		std::vector<int> remoteSlots;
		{
			std::lock_guard lk(m_metaMtx);
			for (int i = 0; i < kMaxNetPlayers; ++i)
			{
				m_peers[i].helloReceived = false;
				m_peers[i].helloAcked = false;
				m_peers[i].gekkoHandle = -1;
				m_peers[i].connected = m_peers[i].isLocal;
				if (m_peers[i].active && !m_peers[i].isLocal)
					remoteSlots.push_back(i);
			}
		}
		if (remoteSlots.empty())
		{
			std::lock_guard lk(m_metaMtx);
			m_phase = "error";
			m_lastError = "No remote peers configured";
			return false;
		}

		// Phase A: S0 + content-hash pre-sync handshake across all remote slots
		const uint64_t titleId = CafeSystem::GetForegroundTitleId();
		const uint32_t rpxBase = CafeSystem::GetRPXHashBase();
		const uint32_t rpxUpd = CafeSystem::GetRPXHashUpdated();
		const uint8_t optLevel = static_cast<uint8_t>(RollbackGameOpt::GetActiveOptLevel());
		const uint16_t patchFlags =
			(RollbackGameOpt::IsBootToCssApplied() ? 1u : 0u) |
			(RollbackGameOpt::IsCompetitiveRulesApplied() ? 2u : 0u) |
			(GX2::EarlySwapEnabled() ? 4u : 0u) | // changes guest frame timing
			(GX2::LoopTopPacingEnabled() ? 8u : 0u); // Smash 4 loop-top render reorder + pacing

		HelloDatagram hello{};
		hello.tag = kHelloTag;
		hello.version = kHelloVersion;
		hello.isAck = 0;
		hello.playerSlot = static_cast<uint8_t>(m_localPlayer);
		hello.numPlayers = static_cast<uint8_t>(remoteSlots.size() + 1);
		hello.optLevel = optLevel;
		hello.reserved = patchFlags;
		hello.titleId = titleId;
		hello.rpxHashBase = rpxBase;
		hello.rpxHashUpdated = rpxUpd;
		hello.ramHash = localRamHash;
		hello.thrHash = localThrHash;

		const uint64_t deadline = NowNs() + timeoutMs * 1'000'000ULL;
		uint64_t lastSend = 0;
		std::string mismatchErr;

		auto allHandshaked = [&]() {
			std::lock_guard lk(m_metaMtx);
			for (int s : remoteSlots)
			{
				if (!m_peers[s].helloReceived || !m_peers[s].helloAcked)
					return false;
			}
			return true;
		};

		while (NowNs() < deadline && !allHandshaked() && mismatchErr.empty() && !m_stopRequested.load(std::memory_order_acquire))
		{
			const uint64_t now = NowNs();
			if (now - lastSend >= 20'000'000ULL)
			{
				for (int s : remoteSlots)
				{
					hello.isAck = 0;
					SendRawPacketToSlot(s, &hello, sizeof(hello));
					bool got = false;
					{
						std::lock_guard lk(m_metaMtx);
						got = m_peers[s].helloReceived;
					}
					if (got)
					{
						HelloDatagram ack = hello;
						ack.isAck = 1;
						SendRawPacketToSlot(s, &ack, sizeof(ack));
					}
				}
				lastSend = now;
			}
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
			uint8_t buf[2048];
			sockaddr_storage src{};
			socklen_t slen = sizeof(src);
			int n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
				reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
				reinterpret_cast<sockaddr*>(&src), &slen));
			while (n > 0)
			{
				if (n == static_cast<int>(sizeof(HelloDatagram)) && buf[0] == kHelloTag && buf[1] == kHelloVersion)
				{
					HelloDatagram pkt{};
					std::memcpy(&pkt, buf, sizeof(pkt));
					const int slot = static_cast<int>(pkt.playerSlot);
					if (slot >= 0 && slot < kMaxNetPlayers && slot != m_localPlayer)
					{
						if (pkt.titleId != titleId || pkt.rpxHashBase != rpxBase || pkt.rpxHashUpdated != rpxUpd)
						{
							mismatchErr = fmt::format(
								"Build mismatch with P{}: local title={:016x} rpx={:08x}/{:08x}, peer title={:016x} rpx={:08x}/{:08x}",
								slot + 1, titleId, rpxBase, rpxUpd, pkt.titleId, pkt.rpxHashBase, pkt.rpxHashUpdated);
						}
						else if (pkt.optLevel != optLevel || pkt.reserved != patchFlags)
						{
							mismatchErr = fmt::format(
								"Patch/opt mismatch with P{}: local opt={} flags={}, peer opt={} flags={}",
								slot + 1, optLevel, patchFlags, pkt.optLevel, pkt.reserved);
						}
						else
						{
							bool firstHello = false;
							{
								std::lock_guard lk(m_metaMtx);
								firstHello = !m_peers[slot].helloReceived;
								m_peers[slot].helloReceived = true;
								if (pkt.isAck)
									m_peers[slot].helloAcked = true;
							}
							if (!pkt.isAck)
							{
								HelloDatagram ack = hello;
								ack.isAck = 1;
								SendRawPacketToSlot(slot, &ack, sizeof(ack));
							}
							if (firstHello)
							{
								cemuLog_log(LogType::Force,
									"[RollbackNet] P{} Hello from P{}: title={:016x} rpx={:08x} opt={} ram={} thr={}",
									m_localPlayer, slot, pkt.titleId, pkt.rpxHashUpdated, pkt.optLevel,
									(pkt.ramHash == localRamHash) ? "MATCH" : "DIFF",
									(pkt.thrHash == localThrHash) ? "MATCH" : "DIFF");
							}
						}
					}
				}
				else if (n >= 4 && (std::memcmp(buf, "S4SS", 4) == 0 || std::memcmp(buf, "S4MS", 4) == 0))
				{
					// Ignore stray Smash 4 stage-strike / pre-match datagrams during Gekko handshake
				}
				else
				{
					PendingPacket pp;
					pp.fromSlot = MatchPeerSlotByAddr(&src);
					pp.bytes.assign(buf, buf + n);
					m_gekkoInbox.push_back(std::move(pp));
				}
				slen = sizeof(src);
				n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
					reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
					reinterpret_cast<sockaddr*>(&src), &slen));
			}
#endif
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}

		if (!mismatchErr.empty())
		{
			cemuLog_log(LogType::Force, "[RollbackNet] P{} ABORTED: {}", m_localPlayer, mismatchErr);
			std::lock_guard lk(m_metaMtx);
			m_phase = "error";
			m_lastError = mismatchErr;
			PushTelemetryToBridge();
			return false;
		}
		if (!allHandshaked())
		{
			cemuLog_log(LogType::Force, "[RollbackNet] P{} S0 handshake TIMED OUT", m_localPlayer);
			std::lock_guard lk(m_metaMtx);
			m_phase = "error";
			m_lastError = "Peer handshake timed out";
			PushTelemetryToBridge();
			return false;
		}
		HelloDatagram finalAck = hello;
		finalAck.isAck = 1;
		SendRawPacketBroadcast(&finalAck, sizeof(finalAck));

		// Phase B: Create and sync BrawlOnline's GekkoNet session for all active slots (2-4P)
		{
			std::lock_guard lk(m_metaMtx);
			m_phase = "starting";
		}
		g_activeNet = this;
		gekko_set_suggestion_judge(m_subframeEnabled ? SuggestionWorseCost : nullptr);

		if (!gekko_create(&m_gekko, GekkoGameSession))
		{
			std::lock_guard lk(m_metaMtx);
			m_phase = "error";
			m_lastError = "gekko_create() failed";
			return false;
		}

		// Collect active slots in ascending slot order (0..3) so every peer adds Gekko actors in identical order!
		std::vector<int> orderedSlots;
		{
			std::lock_guard lk(m_metaMtx);
			for (int i = 0; i < kMaxNetPlayers; ++i)
			{
				if (m_peers[i].active)
					orderedSlots.push_back(i);
			}
		}
		m_numPlayers = static_cast<int>(orderedSlots.size());

		GekkoConfig cfg{};
		cfg.num_players = static_cast<unsigned char>(m_numPlayers);
		cfg.max_spectators = 0;
		cfg.input_prediction_window = static_cast<unsigned char>(m_maxRollback);
		cfg.spectator_delay = 0;
		cfg.input_size = sizeof(WireInput);
		cfg.state_size = sizeof(uint64_t);
		cfg.limited_saving = false;
		const bool skipDsp = Rollback::IsSkipDspOnResimEnabled();
		const bool smash4Gp = Smash4Online::IsGameplayRollbackEnabled();
		const char* forceChk = std::getenv("CEMU_ROLLBACK_FORCE_FULL_CHECKSUM");
		cfg.desync_detection = smash4Gp || !skipDsp || (forceChk && forceChk[0] && forceChk[0] != '0');
		cfg.check_distance = 15;
		cemuLog_log(LogType::Force, "[RollbackNet] P{} GekkoConfig: players={} delay={} maxRb={} skipDsp={} desyncDetection={}",
			m_localPlayer, m_numPlayers, m_inputDelay, m_maxRollback, skipDsp ? 1 : 0, cfg.desync_detection ? 1 : 0);
		gekko_start(m_gekko, &cfg);

		static GekkoNetAdapter adapter{AdapterSend, AdapterReceive, AdapterFree};
		gekko_net_adapter_set(m_gekko, &adapter);
		gekko_set_disconnect_timeout(m_gekko, 15000);

		for (int s : orderedSlots)
		{
			if (s == m_localPlayer)
			{
				m_localHandle = gekko_add_actor(m_gekko, GekkoLocalPlayer, nullptr);
				std::lock_guard lk(m_metaMtx);
				m_peers[s].gekkoHandle = m_localHandle;
			}
			else
			{
				uint8_t slotByte = static_cast<uint8_t>(s);
				GekkoNetAddress peerAddr{};
				peerAddr.data = &slotByte;
				peerAddr.size = 1;
				const int h = gekko_add_actor(m_gekko, GekkoRemotePlayer, &peerAddr);
				std::lock_guard lk(m_metaMtx);
				m_peers[s].gekkoHandle = h;
			}
		}
		gekko_set_local_delay(m_gekko, m_localHandle, static_cast<unsigned char>(m_inputDelay));

		m_sessionStarted = false;
		while (NowNs() < deadline && !m_sessionStarted && !m_stopRequested.load(std::memory_order_acquire))
		{
			gekko_network_poll(m_gekko);
			int evCount = 0;
			gekko_update_session(m_gekko, &evCount);
			ProcessGekkoSessionEvents();
			if (!m_sessionStarted)
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}

		if (!m_sessionStarted)
		{
			cemuLog_log(LogType::Force, "[RollbackNet] P{} GekkoNet sync TIMED OUT", m_localPlayer);
			std::lock_guard lk(m_metaMtx);
			m_phase = "error";
			m_lastError = "GekkoNet sync timed out";
			PushTelemetryToBridge();
			return false;
		}
		{
			std::lock_guard lk(m_metaMtx);
			m_phase = "running";
		}
		if (IsSlotGC(m_localPlayer))
		{
			const char* envGcPort = std::getenv("CEMU_NET_GC_PORT");
			if (!envGcPort || !envGcPort[0])
			{
				if (Smash4Online::GetActiveLocalPadSource() == Smash4Online::LocalPadSource::GameCube)
					m_gcLocalPort = std::clamp<uint32_t>(Smash4Online::GetActiveLocalGcPort(), 0u, 3u);
				else
					m_gcLocalPort = nsyshid::GameCubeAdapterDevice::DetectFirstConnectedPhysicalPort();
			}
		}
		m_connected.store(true, std::memory_order_release);
		m_nextFrameWallNs = NowNs();
		StartIoThread();
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (IsSlotGC(m_localPlayer) && m_subframeEnabled)
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				prov->set_report_hook(&RollbackNet::OnHardwareGCReport);
			}
		}
#endif
		PushTelemetryToBridge();
		return true;
	}

	int32_t RollbackNet::CurrentGekkoFrame() const
	{
		return m_gekko ? gekko_current_frame(m_gekko) : 0;
	}

	int32_t RollbackNet::ConfirmedGekkoFrame() const
	{
		return m_gekko ? gekko_confirmed_frame(m_gekko) : -1;
	}

	std::string RollbackNet::LastError() const
	{
		std::lock_guard lk(m_metaMtx);
		return m_lastError;
	}

	std::string RollbackNet::ProbeState() const
	{
		std::lock_guard lk(m_metaMtx);
		return m_probeState;
	}

	bool RollbackNet::TryReadLocalScriptInput(uint64_t frameIndex, double subframePhase, PadInput& out) const
	{
		if (m_script.empty())
			return false;
		const double t = static_cast<double>(frameIndex) + subframePhase;
		out = PadInput{};
		for (const auto& e : m_script)
		{
			if (t >= e.startF && t <= e.endF)
			{
				out.buttons |= e.buttons;
				if (e.lx != 0.0f) out.lx = e.lx;
				if (e.ly != 0.0f) out.ly = e.ly;
			}
		}
		return true;
	}

	bool RollbackNet::StepSession(
		const PadInput& localInput,
		const std::function<void(int32_t frame, uint32_t* checksumOut)>& onSave,
		const std::function<bool(int32_t frame)>& onLoad,
		std::vector<GekkoAdvanceOp>& outOps)
	{
		outOps.clear();
		if (!m_gekko || !m_connected.load(std::memory_order_acquire))
			return false;

		WireInput localWire = PackInput(localInput);
		gekko_add_local_input(m_gekko, m_localHandle, &localWire);
		gekko_send_local_inputs(m_gekko);
		{
			std::lock_guard _lk(m_ioMtx);
			m_lastSentLocal = localWire;
			m_lastKnownByPeer = localWire;
			m_curFrameStartNs = NowNs();
			m_subframeTargetGekkoFrame = gekko_local_input_frame(m_gekko, m_localHandle) + 1;
			m_subframeScriptIdx = m_stats.framesSimulated;
			m_subframeActive = true;
		}

		// Collect active slot order matching Gekko actor handles
		std::array<int, kMaxNetPlayers> actorSlotMap{};
		uint8_t activeMask = 0;
		int activeCount = 0;
		{
			std::lock_guard lk(m_metaMtx);
			for (int i = 0; i < kMaxNetPlayers; ++i)
			{
				if (m_peers[i].active)
				{
					actorSlotMap[activeCount++] = i;
					activeMask |= static_cast<uint8_t>(1u << i);
				}
			}
		}

		int count = 0;
		GekkoGameEvent** events = nullptr;
		uint64_t stallEnteredNs = 0;
		while (!m_stopRequested.load(std::memory_order_acquire))
		{
			events = gekko_update_session(m_gekko, &count);
			ProcessGekkoSessionEvents();
			bool hasAdvance = false;
			for (int i = 0; i < count; ++i)
			{
				if (events[i]->type == GekkoAdvanceEvent)
					hasAdvance = true;
			}
			if (hasAdvance)
			{
				m_stallStartNs.store(0, std::memory_order_release);
				break;
			}
			if (m_peerDisconnected.load(std::memory_order_acquire))
			{
				m_stallStartNs.store(0, std::memory_order_release);
				return false;
			}
			const uint64_t nowNs = NowNs();
			if (stallEnteredNs == 0)
			{
				stallEnteredNs = nowNs;
				m_stallStartNs.store(nowNs, std::memory_order_release);
			}
			else if (nowNs - stallEnteredNs >= 5'000'000'000ULL)
			{
				cemuLog_log(LogType::Force, "[RollbackNet] P{} peer stall exceeded 5000ms — marking peer disconnected", m_localPlayer);
				m_peerDisconnected.store(true, std::memory_order_release);
				m_stallStartNs.store(0, std::memory_order_release);
				return false;
			}
			for (int i = 0; i < count; ++i)
			{
				if (events[i]->type == GekkoSaveEvent)
				{
					if (events[i]->data.save.state_len)
						*events[i]->data.save.state_len = sizeof(uint64_t);
					onSave(events[i]->data.save.frame, events[i]->data.save.checksum);
				}
			}
			m_stats.stallWaits++;
			std::this_thread::sleep_for(std::chrono::microseconds(500));
			gekko_network_poll(m_gekko);
			ProcessGekkoSessionEvents();
		}
		m_stallStartNs.store(0, std::memory_order_release);
		if (m_stopRequested.load(std::memory_order_acquire))
			return false;

		bool sawLoad = false;
		uint64_t rollbackCountInBatch = 0;
		for (int i = 0; i < count; ++i)
		{
			GekkoGameEvent& e = *events[i];
			switch (e.type)
			{
			case GekkoSaveEvent:
				if (e.data.save.state_len)
					*e.data.save.state_len = sizeof(uint64_t);
				if (outOps.empty())
					onSave(e.data.save.frame, e.data.save.checksum);
				else
				{
					outOps.back().saveAfter = true;
					outOps.back().saveFrame = e.data.save.frame;
					outOps.back().checksumOut = e.data.save.checksum;
				}
				break;

			case GekkoLoadEvent:
				sawLoad = true;
				onLoad(e.data.load.frame);
				break;

			case GekkoAdvanceEvent:
			{
				GekkoAdvanceOp op{};
				op.frame = e.data.adv.frame;
				op.rollingBack = e.data.adv.rolling_back;
				op.numPlayers = static_cast<uint8_t>(activeCount);
				op.activeSlotMask = activeMask;
				if (e.data.adv.inputs && e.data.adv.input_len >= static_cast<unsigned int>(activeCount) * sizeof(WireInput))
				{
					for (int idx = 0; idx < activeCount; ++idx)
					{
						const int slot = actorSlotMap[idx];
						WireInput w{};
						std::memcpy(&w, e.data.adv.inputs + idx * sizeof(WireInput), sizeof(WireInput));
						op.inputs[slot] = UnpackInputForSlot(w, slot);
						if (IsSlotGC(slot))
							op.gcInputs[slot] = WireToGCPad(w);
					}
				}
				if (op.rollingBack)
					rollbackCountInBatch++;
				if (op.frame >= 0)
					m_lastSimFrame.store(static_cast<uint64_t>(op.frame), std::memory_order_release);
				outOps.push_back(op);
				break;
			}

			default:
				break;
			}
		}

		if (sawLoad)
		{
			m_stats.rollbacksTriggered++;
			const uint64_t depth = std::max<uint64_t>(1, rollbackCountInBatch);
			m_stats.rollbackFramesTotal += depth;
			if (depth > m_stats.maxRollbackDepth)
				m_stats.maxRollbackDepth = depth;
			const size_t bucket = static_cast<size_t>(std::min<uint64_t>(depth, kMaxTrackedRollbackDepth));
			m_stats.byDepth[bucket]++;
		}
		m_stats.framesSimulated++;
		if ((m_stats.framesSimulated % 15) == 0 || sawLoad)
			PushTelemetryToBridge();
		return !outOps.empty();
	}

	void RollbackNet::PaceAndSampleSubframe(uint64_t nextInputFrame, const std::function<PadInput(double phase)>& sampleLocal)
	{
		constexpr uint64_t kBaseFrameNs = 16'666'667ULL;
		const float ahead = m_gekko ? gekko_frames_ahead(m_gekko) : 0.0f;
		int64_t adjNs = 0;
		if (ahead > 0.5f)
			adjNs = std::min<int64_t>(2'000'000LL, static_cast<int64_t>(ahead * 750'000.0f));
		else if (ahead < -0.5f)
			adjNs = std::max<int64_t>(-1'500'000LL, static_cast<int64_t>(ahead * 750'000.0f));

		const uint64_t frameStartNs = m_nextFrameWallNs;
		const uint64_t periodNs = static_cast<uint64_t>(static_cast<int64_t>(kBaseFrameNs) + adjNs);
		m_nextFrameWallNs += periodNs;
		const uint64_t now0 = NowNs();
		if (now0 > m_nextFrameWallNs + kBaseFrameNs)
			m_nextFrameWallNs = now0;
		{
			std::lock_guard _lk(m_ioMtx);
			m_curFramePeriodNs = periodNs;
		}

		const int32_t nextGekkoInputFrame = m_gekko ? (gekko_local_input_frame(m_gekko, m_localHandle) + 1) : static_cast<int32_t>(nextInputFrame);
		while (!m_stopRequested.load(std::memory_order_acquire))
		{
			const uint64_t now = NowNs();
			PollNetwork();
			if (m_subframeEnabled && m_gekko && sampleLocal && m_script.empty() && periodNs > 0)
			{
				const double phase = std::clamp(
					(now > frameStartNs) ? static_cast<double>(now - frameStartNs) / static_cast<double>(periodNs) : 0.0,
					0.0, 0.99);
				if (phase >= 0.05)
				{
					const WireInput cur = PackInput(sampleLocal(phase));
					std::lock_guard _lk(m_ioMtx);
					if (MeaningfulChange(m_lastKnownByPeer, cur, IsSlotGC(m_localPlayer)))
					{
						SendSubframeSuggestion(nextGekkoInputFrame, cur);
						m_lastKnownByPeer = cur;
						m_lastSuggestFrame = nextGekkoInputFrame;
					}
				}
			}
			if (now >= m_nextFrameWallNs)
				break;
			const uint64_t rem = m_nextFrameWallNs - now;
			std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<uint64_t>(rem, 1'000'000ULL)));
		}
	}

	picojson::object RollbackNet::BuildSessionJson() const
	{
		std::lock_guard lk(m_metaMtx);
		picojson::object o;
		o["phase"] = picojson::value(m_phase);
		o["error"] = picojson::value(m_lastError);
		o["players"] = picojson::value(static_cast<double>(m_numPlayers));
		o["epoch"] = picojson::value(1.0);
		o["frame"] = picojson::value(static_cast<double>(CurrentGekkoFrame()));
		o["confirmed_frame"] = picojson::value(static_cast<double>(ConfirmedGekkoFrame()));
		o["slot"] = picojson::value(static_cast<double>(m_localPlayer));
		o["delay"] = picojson::value(static_cast<double>(m_inputDelay));
		o["stall_polls"] = picojson::value(static_cast<double>(m_stats.stallWaits));
		o["frames_ahead"] = picojson::value(static_cast<double>(m_gekko ? gekko_frames_ahead(m_gekko) : 0.0f));
		o["rollbacks"] = picojson::value(static_cast<double>(m_stats.rollbacksTriggered));
		o["frames_resimulated"] = picojson::value(static_cast<double>(m_stats.rollbackFramesTotal));
		o["max_rollback_depth"] = picojson::value(static_cast<double>(m_stats.maxRollbackDepth));
		o["desyncs"] = picojson::value(static_cast<double>(m_stats.desyncsDetected));

		picojson::array peers;
		for (int i = 0; i < kMaxNetPlayers; ++i)
		{
			const auto& p = m_peers[i];
			if (!p.active || p.isLocal)
				continue;
			double rtt = -1.0;
			if (m_gekko && p.gekkoHandle >= 0)
			{
				GekkoNetworkStats ns{};
				gekko_network_stats(m_gekko, p.gekkoHandle, &ns);
				rtt = ns.avg_ping;
			}
			picojson::object po;
			po["slot"] = picojson::value(static_cast<double>(i + 1));
			po["connected"] = picojson::value(p.connected);
			po["rttMs"] = picojson::value(rtt);
			peers.emplace_back(po);
		}
		o["peers"] = picojson::value(peers);
		return o;
	}

	picojson::object RollbackNet::BuildNetplayStatusJson() const
	{
		picojson::object o = BuildSessionJson();
		o["configured"] = picojson::value(m_configured.load(std::memory_order_acquire));
		o["connected"] = picojson::value(m_connected.load(std::memory_order_acquire));
		o["local_port"] = picojson::value(static_cast<double>(m_localPort));
		o["subframe"] = picojson::value(m_subframeEnabled);
		o["gc_mode"] = picojson::value(m_gcMode);
		o["gc_slot_mask"] = picojson::value(static_cast<double>(m_gcSlotMask));
		o["packets_sent"] = picojson::value(static_cast<double>(m_ioPacketsSent.load(std::memory_order_relaxed)));
		o["packets_received"] = picojson::value(static_cast<double>(m_ioPacketsReceived.load(std::memory_order_relaxed)));

		picojson::object rb;
		rb["count"] = picojson::value(static_cast<double>(m_stats.rollbacksTriggered));
		rb["frames"] = picojson::value(static_cast<double>(m_stats.rollbackFramesTotal));
		rb["max_depth"] = picojson::value(static_cast<double>(m_stats.maxRollbackDepth));
		rb["desyncs"] = picojson::value(static_cast<double>(m_stats.desyncsDetected));
		picojson::object byDepth;
		for (int d = 1; d <= kMaxTrackedRollbackDepth; ++d)
		{
			if (m_stats.byDepth[d] > 0)
				byDepth[std::to_string(d)] = picojson::value(static_cast<double>(m_stats.byDepth[d]));
		}
		rb["by_depth"] = picojson::value(byDepth);
		o["rollback"] = picojson::value(rb);
		return o;
	}

	uint64_t RollbackNet::GetLiveStallMs() const
	{
		const uint64_t start = m_stallStartNs.load(std::memory_order_acquire);
		if (start == 0)
			return 0;
		const uint64_t now = NowNs();
		return (now > start) ? ((now - start) / 1'000'000ULL) : 0;
	}

	NetHudMetrics RollbackNet::BuildNetHudMetrics() const
	{
		std::lock_guard lk(m_metaMtx);
		NetHudMetrics m{};
		m.connected = m_connected.load(std::memory_order_acquire);
		m.peerDisconnected = m_peerDisconnected.load(std::memory_order_acquire);
		m.localSlot = m_localPlayer;
		m.maxRollbackDepth = m_stats.maxRollbackDepth;
		m.rollbacksTriggered = m_stats.rollbacksTriggered;
		m.inputDelay = m_inputDelay;
		m.desyncs = m_stats.desyncsDetected;
		m.simFrame = m_lastSimFrame.load(std::memory_order_acquire);
		m.stallMs = GetLiveStallMs();

		double pingSum = 0.0;
		int pingCount = 0;
		for (int i = 0; i < kMaxNetPlayers; ++i)
		{
			const auto& p = m_peers[i];
			if (!p.active || p.isLocal)
				continue;
			if (m.remoteName.empty())
			{
				m.remoteName = p.name.empty() ? fmt::format("P{}", i + 1) : p.name;
				m.remoteCode = p.code;
			}
			if (m_gekko && p.gekkoHandle >= 0)
			{
				GekkoNetworkStats ns{};
				gekko_network_stats(m_gekko, p.gekkoHandle, &ns);
				if (ns.avg_ping >= 0.0f)
				{
					pingSum += ns.avg_ping;
					++pingCount;
				}
			}
		}
		if (pingCount > 0)
			m.avgPingMs = static_cast<int>(pingSum / pingCount + 0.5);
		return m;
	}

	BrawlOnline::HudSnapshot RollbackNet::BuildHudSnapshot() const
	{
		std::lock_guard lk(m_metaMtx);
		BrawlOnline::HudSnapshot h{};
		h.active = m_configured.load(std::memory_order_acquire) && m_phase != "stopped";
		h.connected = m_connected.load(std::memory_order_acquire);
		h.roomState = m_roomMode ? "in" : "direct";
		h.error = m_lastError;
		h.localSlot = m_localPlayer;
		h.numPlayers = m_numPlayers;
		h.inputDelay = m_inputDelay;
		h.rollbacks = m_stats.rollbacksTriggered;
		h.maxRollbackDepth = m_stats.maxRollbackDepth;
		h.desyncs = m_stats.desyncsDetected;
		h.gekkoFrame = CurrentGekkoFrame();
		double maxRtt = -1.0;
		for (int i = 0; i < kMaxNetPlayers; ++i)
		{
			const auto& p = m_peers[i];
			if (!p.active)
				continue;
			h.slots[i].occupied = true;
			h.slots[i].connected = p.connected;
			h.slots[i].name = p.name.empty() ? fmt::format("P{}", i + 1) : p.name;
			h.slots[i].code = p.code;
			if (!p.isLocal && m_gekko && p.gekkoHandle >= 0)
			{
				GekkoNetworkStats ns{};
				gekko_network_stats(m_gekko, p.gekkoHandle, &ns);
				h.slots[i].rttMs = ns.avg_ping;
				if (ns.avg_ping >= 0.0)
					maxRtt = std::max(maxRtt, static_cast<double>(ns.avg_ping));
			}
		}
		h.peerRttMs = maxRtt;
		return h;
	}

	void RollbackNet::PushTelemetryToBridge() const
	{
		BrawlOnline::UpdateSessionTelemetry(BuildSessionJson(), BuildHudSnapshot());
	}

	void RollbackNet::LogSummary() const
	{
		double avgPing = 0.0;
		int pingCount = 0;
		GekkoSuggestionStats ss{};
		if (m_gekko)
		{
			{
				std::lock_guard lk(m_metaMtx);
				for (int i = 0; i < kMaxNetPlayers; ++i)
				{
					if (m_peers[i].active && !m_peers[i].isLocal && m_peers[i].gekkoHandle >= 0)
					{
						GekkoNetworkStats ns{};
						gekko_network_stats(m_gekko, m_peers[i].gekkoHandle, &ns);
						avgPing += ns.avg_ping;
						pingCount++;
					}
				}
			}
			gekko_suggestion_stats(m_gekko, &ss);
		}
		if (pingCount > 0)
			avgPing /= pingCount;
		const double avgDepth = m_stats.rollbacksTriggered ? (double)m_stats.rollbackFramesTotal / m_stats.rollbacksTriggered : 0.0;
		cemuLog_log(LogType::Force,
			"[RollbackNet] P{} SUMMARY (BrawlOnline/GekkoNet {}P): frames={} confirmed={} rollbacks={} (avgDepth={:.2f} maxDepth={}) stalls={} desyncs={} ping={:.1f}ms tx={} rx={}",
			m_localPlayer, m_numPlayers, m_stats.framesSimulated, ConfirmedGekkoFrame(),
			m_stats.rollbacksTriggered, avgDepth, m_stats.maxRollbackDepth,
			m_stats.stallWaits, m_stats.desyncsDetected, avgPing,
			m_ioPacketsSent.load(std::memory_order_relaxed), m_ioPacketsReceived.load(std::memory_order_relaxed));
		cemuLog_log(LogType::Force,
			"[RollbackNet] P{} SUBFRAME STATS: sent={} rx={} gekko(rcvd={} stale={} changed={} checked={} wrong={} helped={} hurt={} shown_wrong={} worse={} ignored={})",
			m_localPlayer, m_ioSuggestionsSent.load(std::memory_order_relaxed), m_stats.suggestionsReceived,
			ss.received, ss.stale, ss.changed, ss.checked, ss.wrong, ss.helped, ss.hurt, ss.shown_wrong, ss.worse, ss.ignored);
	}

	void RollbackNet::Shutdown()
	{
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			prov->set_report_hook(nullptr);
		}
#endif
		m_stopRequested.store(true, std::memory_order_release);
		m_connected.store(false, std::memory_order_release);
		StopIoThread();
		if (m_gekko)
		{
			gekko_destroy(&m_gekko);
			m_gekko = nullptr;
		}
		if (g_activeNet == this)
			g_activeNet = nullptr;
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		if (m_sock != -1)
		{
			::closesocket(static_cast<SOCKET>(m_sock));
			m_sock = -1;
		}
#if defined(_WIN32)
		if (m_wsaStarted)
		{
			::WSACleanup();
			m_wsaStarted = false;
		}
#endif
#endif
	}
}
