#include "Cafe/Rollback/RollbackNet.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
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
		std::atomic<RollbackNet*> g_activeNet{nullptr};

		inline bool ParseIPv4(const std::string& host, uint32_t& outNetOrder)
		{
			in_addr addr{};
			if (::inet_pton(AF_INET, host.c_str(), &addr) == 1)
			{
				outNetOrder = addr.s_addr;
				return true;
			}
			// Fallback DNS resolution for hostnames (e.g. "localhost")
			addrinfo hints{};
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_DGRAM;
			addrinfo* res = nullptr;
			if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res)
			{
				const auto* sin = reinterpret_cast<const sockaddr_in*>(res->ai_addr);
				outNetOrder = sin->sin_addr.s_addr;
				::freeaddrinfo(res);
				return true;
			}
			return false;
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

		inline int StickBucketGC(int16_t raw) noexcept
		{
			const int d = static_cast<int>(raw) - static_cast<int>(GameCube::kMainStickCenter);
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

	RollbackNet::WireInput RollbackNet::GCPadToWire(const GameCube::PadStatus& gc)
	{
		WireInput w{};
		w.buttons = static_cast<uint32_t>(gc.buttons & GameCube::BTN_MASK);
		w.lx = static_cast<int16_t>(gc.stickX);
		w.ly = static_cast<int16_t>(gc.stickY);
		w.rx = static_cast<int16_t>(gc.cStickX);
		w.ry = static_cast<int16_t>(gc.cStickY);
		w.tl = gc.triggerL;
		w.tr = gc.triggerR;
		return w;
	}

	GameCube::PadStatus RollbackNet::WireToGCPad(const WireInput& w)
	{
		GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
		gc.buttons = static_cast<uint16_t>(w.buttons & GameCube::BTN_MASK);
		gc.stickX = static_cast<uint8_t>(std::clamp<int>(w.lx, 0, 255));
		gc.stickY = static_cast<uint8_t>(std::clamp<int>(w.ly, 0, 255));
		gc.cStickX = static_cast<uint8_t>(std::clamp<int>(w.rx, 0, 255));
		gc.cStickY = static_cast<uint8_t>(std::clamp<int>(w.ry, 0, 255));
		gc.triggerL = w.tl;
		gc.triggerR = w.tr;
		return gc;
	}

	RollbackNet::WireInput RollbackNet::PackInput(const PadInput& p) const
	{
		if (m_gcMode)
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

	PadInput RollbackNet::UnpackInput(const WireInput& w) const
	{
		if (m_gcMode)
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

		const auto* active = g_activeNet.load(std::memory_order_acquire);
		const bool gcMode = active && active->IsGCMode();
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
		RollbackNet* self = g_activeNet.load(std::memory_order_acquire);
		if (!self || !self->IsConnected())
			return;
		std::lock_guard _lk(self->m_ioMtx);
		if (!self->IsConnected() || !self->IsGCMode() || port != self->m_gcLocalPort ||
			!self->m_subframeActive || !self->m_script.empty())
			return;
		const WireInput cur = GCPadToWire(status);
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
		auto* active = g_activeNet.load(std::memory_order_acquire);
		if (!active || !data || length <= 0)
			return;
		if (addr && addr->data && addr->size >= 1)
		{
			const int slot = static_cast<uint8_t>(reinterpret_cast<const uint8_t*>(addr->data)[0]);
			active->SendRawPacketToSlot(slot, data, static_cast<size_t>(length));
		}
		else
		{
			active->SendRawPacketBroadcast(data, static_cast<size_t>(length));
		}
	}

	::GekkoNetResult** RollbackNet::AdapterReceive(int* length)
	{
		auto* active = g_activeNet.load(std::memory_order_acquire);
		if (!active)
		{
			*length = 0;
			return nullptr;
		}
		active->DrainSocketIntoQueues();
		active->m_adapterResults.clear();
		for (auto& pkt : active->m_gekkoInbox)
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
			active->m_adapterResults.push_back(res);
		}
		active->m_gekkoInbox.clear();
		*length = static_cast<int>(active->m_adapterResults.size());
		return active->m_adapterResults.empty() ? nullptr : active->m_adapterResults.data();
	}

	void RollbackNet::AdapterFree(void* dataPtr)
	{
		std::free(dataPtr);
	}

	bool RollbackNet::EnsureSocketBoundLocked()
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
				m_lastError = "WSAStartup() failed";
				return false;
			}
			m_wsaStarted = true;
		}
#endif
		const SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (s == INVALID_SOCKET)
		{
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
			m_lastError = fmt::format("UDP bind failed on port {}", m_localPort);
			return false;
		}
		// Record actual assigned ephemeral port if m_localPort was 0
		sockaddr_in boundAddr{};
		socklen_t blen = sizeof(boundAddr);
		if (::getsockname(s, reinterpret_cast<sockaddr*>(&boundAddr), &blen) == 0)
			m_localPort = ntohs(boundAddr.sin_port);
#if defined(_WIN32)
		u_long nonblock = 1;
		::ioctlsocket(s, FIONBIO, &nonblock);
#else
		int flags = ::fcntl(s, F_GETFL, 0);
		::fcntl(s, F_SETFL, flags | O_NONBLOCK);
#endif
		m_sock = static_cast<intptr_t>(s);
		m_localLanHost = DetectLanIp();
		return true;
#else
		m_lastError = "UDP sockets are unsupported on this platform";
		return false;
#endif
	}

	void RollbackNet::CloseSocketLocked()
	{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		if (m_sock != -1)
		{
			::closesocket(static_cast<SOCKET>(m_sock));
			m_sock = -1;
		}
#endif
	}

	void RollbackNet::RunMmEndpointProbe(const std::string& mmHost, uint16_t mmPort, const std::string& token)
	{
		if (token.empty() || mmHost.empty() || mmPort == 0)
			return;
		std::lock_guard lk(m_metaMtx);
		if (!m_roomMode || !m_startRequested || m_sessionInProgress || (m_lastProbeToken == token && m_probeState == "done"))
			return;
		m_lastProbeToken = token;
		m_probeState = "probing";

		// Pick a deterministic UDP port in BrawlOnline's 41000..50999 range if none was forced.
		if (m_localPort == 0)
		{
			std::random_device rd;
			m_localPort = 41000 + static_cast<int>(rd() % 10000);
		}
		if (m_localLanHost.empty())
			m_localLanHost = DetectLanIp();

		// ENet probes from the same port the session will use.
		CloseSocketLocked();

		ENetAddress bindAddr{};
		bindAddr.host = ENET_HOST_ANY;
		bindAddr.port = static_cast<enet_uint16>(m_localPort);
		ENetHost* probeHost = enet_host_create(&bindAddr, 1, 2, 0, 0);
		if (!probeHost)
		{
			m_probeState = "failed: could not bind probe ENet host";
			EnsureSocketBoundLocked();
			return;
		}
		ENetAddress mmAddr{};
		mmAddr.port = mmPort;
		if (enet_address_set_host(&mmAddr, mmHost.c_str()) != 0)
		{
			enet_host_destroy(probeHost);
			m_probeState = "failed: could not resolve mm host";
			EnsureSocketBoundLocked();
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
				while (NowNs() < deadline && !ok && enet_host_service(probeHost, &ev, 20) > 0)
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

		m_probeState = ok ? "done" : "failed: timeout";
		cemuLog_log(LogType::Force, "[RollbackNet] mm mods-endpoint probe on :{} (lan {}:{}) -> {}",
			m_localPort, m_localLanHost, m_localPort, ok ? "OK" : "TIMEOUT");
		EnsureSocketBoundLocked();
	}

	bool RollbackNet::InitFromEnv()
	{
		std::lock_guard lk(m_metaMtx);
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
			m_gcLocalPort = static_cast<uint32_t>(roomCfg.localPad);
			m_rtc = roomCfg.rtc;
			m_startBootFrame = roomCfg.startBootFrame;
			m_startRequested = true;
			m_phase = "armed";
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
				m_rtc = static_cast<uint64_t>(getNum("rtc", 1767225600.0));
				m_startBootFrame = static_cast<uint64_t>(std::max(1.0, getNum("start_boot_frame", 1.0)));
				if (o.count("frames"))
					m_sessionFrames = static_cast<uint64_t>(std::max(0.0, getNum("frames", 0.0)));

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
						ParseIPv4(h, ps.ipv4Net);
						m_peers[s] = std::move(ps);
						maxSlot = std::max(maxSlot, s);
					}
				}
				m_numPlayers = maxSlot + 1;
				m_phase = "armed";
				if (!EnsureSocketBoundLocked())
					return false;
				m_startRequested = true;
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
			m_gcMode = (envGc[0] != '0');

		m_peers = {};
		m_numPlayers = 2;
		m_peers[m_localPlayer].active = true;
		m_peers[m_localPlayer].isLocal = true;
		m_peers[m_localPlayer].slot = m_localPlayer;
		const int remoteSlot = 1 - m_localPlayer;
		m_peers[remoteSlot].active = true;
		m_peers[remoteSlot].slot = remoteSlot;
		m_peers[remoteSlot].host = m_peerHost;
		m_peers[remoteSlot].port = static_cast<uint16_t>(m_peerPort);
		ParseIPv4(m_peerHost, m_peers[remoteSlot].ipv4Net);
		m_phase = "armed";

		if (!EnsureSocketBoundLocked())
			return false;

		m_startRequested = true;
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
		if (!m_roomMode || m_sessionInProgress)
			return;
		m_localPlayer = localSlot;
		std::string myPublicHost;
		for (const auto& m : members)
		{
			if (m.slot == localSlot && !m.host.empty())
				myPublicHost = m.host;
		}
		if (!myPublicHost.empty())
			m_localPublicHost = myPublicHost;

		// Update slots before session locks in.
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
					if (!ps.host.empty() && ps.port > 0 && ParseIPv4(ps.host, ps.ipv4Net))
						readyRemotes++;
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
		std::lock_guard lock(m_metaMtx);
		m_inputDelay = std::clamp(delay, 0, 9);
	}

	void RollbackNet::SetControllerMode(const std::string& controller)
	{
		m_gcMode = (controller == "gc");
	}

	std::optional<std::string> RollbackNet::ConfigureDirectHost(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                                            int delay, bool gcMode, uint64_t startBootFrame)
	{
		return ConfigureDirect(localPort, peerHost, peerPort, 0, delay, gcMode, startBootFrame);
	}

	std::optional<std::string> RollbackNet::ConfigureDirectJoin(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                                            int slot, int delay, bool gcMode, uint64_t startBootFrame)
	{
		if (slot < 1 || slot >= kMaxNetPlayers)
			return "slot must be 1..3";
		return ConfigureDirect(localPort, peerHost, peerPort, slot, delay, gcMode, startBootFrame);
	}

	std::optional<std::string> RollbackNet::ConfigureDirect(uint16_t localPort, const std::string& peerHost, uint16_t peerPort,
	                                                       int slot, int delay, bool gcMode, uint64_t startBootFrame)
	{
		std::lock_guard lk(m_metaMtx);
		if (m_sessionInProgress)
			return "netplay session already in progress";
		if (peerHost.empty() || peerPort == 0)
			return "peer host and port are required";
		uint32_t peerAddress = 0;
		if (!ParseIPv4(peerHost, peerAddress))
			return fmt::format("failed to resolve peer host '{}'", peerHost);

		const int previousPort = m_localPort;
		if (previousPort != localPort)
			CloseSocketLocked();
		m_startRequested = false;
		m_localPort = localPort;
		if (!EnsureSocketBoundLocked())
		{
			m_localPort = previousPort;
			m_phase = "error";
			return m_lastError;
		}
		m_roomMode = false;
		m_localPlayer = slot;
		m_inputDelay = std::clamp(delay, 0, 9);
		m_gcMode = gcMode;
		m_startBootFrame = startBootFrame;
		m_sessionFrames = 0;
		m_peers = {};
		m_numPlayers = std::max(2, slot + 1);
		m_peers[slot].active = true;
		m_peers[slot].isLocal = true;
		m_peers[slot].slot = slot;
		const int remoteSlot = slot == 0 ? 1 : 0;
		m_peers[remoteSlot].active = true;
		m_peers[remoteSlot].slot = remoteSlot;
		m_peers[remoteSlot].host = peerHost;
		m_peers[remoteSlot].port = peerPort;
		m_peers[remoteSlot].ipv4Net = peerAddress;
		m_lastError.clear();
		m_phase = slot == 0 ? "hosting" : "joining";
		m_startRequested = slot != 0;
		m_configured.store(true, std::memory_order_release);
		return std::nullopt;
	}

	std::optional<std::string> RollbackNet::RequestDirectStart()
	{
		std::lock_guard lk(m_metaMtx);
		if (!IsConfigured())
			return "netplay session is not configured";
		if (m_sessionInProgress)
		{
			if (m_stopRequested.load(std::memory_order_acquire))
				return "netplay session is stopping";
			return std::nullopt;
		}
		m_startRequested = true;
		m_lastError.clear();
		m_phase = "armed";
		return std::nullopt;
	}

	bool RollbackNet::BeginSessionAtBoundary(uint64_t bootSwapCount)
	{
		std::lock_guard lk(m_metaMtx);
		if (!IsConfigured() || !m_startRequested || m_sessionInProgress || bootSwapCount < m_startBootFrame ||
			(m_roomMode && !m_roomReadyForStart))
			return false;
		m_startRequested = false;
		m_sessionInProgress = true;
		m_stopRequested.store(false, std::memory_order_release);
		m_phase = "connecting";
		m_lastError.clear();
		m_stats = {};
		m_publishedStats = {};
		m_ioPacketsSent.store(0, std::memory_order_relaxed);
		m_ioPacketsReceived.store(0, std::memory_order_relaxed);
		m_ioSuggestionsSent.store(0, std::memory_order_relaxed);
		return true;
	}

	void RollbackNet::StopSession()
	{
		std::lock_guard lk(m_metaMtx);
		m_startRequested = false;
		m_stopRequested.store(true, std::memory_order_release);
		m_connected.store(false, std::memory_order_release);
		if (m_sessionInProgress)
			m_phase = "stopping";
		else
		{
			CloseSocketLocked();
			m_phase = "stopped";
			m_lastError.clear();
		}
	}

	bool RollbackNet::FailSession(std::string error)
	{
		std::lock_guard lk(m_metaMtx);
		if (!m_stopRequested.load(std::memory_order_acquire))
		{
			cemuLog_log(LogType::Force, "[RollbackNet] P{} ABORTED: {}", m_localPlayer, error);
			m_lastError = std::move(error);
			m_phase = "stopping";
			m_stopRequested.store(true, std::memory_order_release);
			m_connected.store(false, std::memory_order_release);
		}
		return false;
	}

	int RollbackNet::MatchPeerSlotByAddr(uint32_t ipv4Net, uint16_t portHost) const
	{
		std::lock_guard lk(m_metaMtx);
		int singleRemote = -1;
		int remoteCount = 0;
		for (int i = 0; i < kMaxNetPlayers; ++i)
		{
			const auto& p = m_peers[i];
			if (!p.active || p.isLocal)
				continue;
			remoteCount++;
			singleRemote = i;
			if (p.ipv4Net == ipv4Net && p.port == portHost)
				return i;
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
		uint32_t ipv4Net = 0;
		uint16_t port = 0;
		{
			std::lock_guard lk(m_metaMtx);
			const auto& p = m_peers[slot];
			if (!p.active || p.isLocal || p.port == 0 || p.ipv4Net == 0)
				return;
			ipv4Net = p.ipv4Net;
			port = p.port;
		}
		sockaddr_in dst{};
		dst.sin_family = AF_INET;
		dst.sin_port = htons(port);
		dst.sin_addr.s_addr = ipv4Net;
		::sendto(static_cast<SOCKET>(m_sock), reinterpret_cast<const char*>(data), static_cast<int>(len), 0,
			reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
		m_ioPacketsSent.fetch_add(1, std::memory_order_relaxed);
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
				sockaddr_in src{};
				socklen_t slen = sizeof(src);
				while (!m_ioStop.load(std::memory_order_acquire))
				{
					const int n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
						reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
						reinterpret_cast<sockaddr*>(&src), &slen));
					if (n <= 0)
						break;
					m_ioPacketsReceived.fetch_add(1, std::memory_order_relaxed);
					PendingPacket pp;
					pp.fromSlot = MatchPeerSlotByAddr(src.sin_addr.s_addr, ntohs(src.sin_port));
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
							if (MeaningfulChange(m_lastKnownByPeer, cur, m_gcMode))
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
			sockaddr_in src{};
			socklen_t slen = sizeof(src);
			while (!m_stopRequested.load(std::memory_order_acquire) &&
			       (IsConnected() || NowNs() < m_startupDeadlineNs))
			{
				const int n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
					reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
					reinterpret_cast<sockaddr*>(&src), &slen));
				if (n <= 0)
					break;
				m_ioPacketsReceived.fetch_add(1, std::memory_order_relaxed);
				PendingPacket pp;
				pp.fromSlot = MatchPeerSlotByAddr(src.sin_addr.s_addr, ntohs(src.sin_port));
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
				if (!IsConnected())
					m_startupPeerDisconnected = true;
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
				break;
			default:
				break;
			}
		}
	}

	bool RollbackNet::StartSession(uint64_t localRamHash, uint64_t localThrHash, uint64_t timeoutMs)
	{
		if (m_stopRequested.load(std::memory_order_acquire))
			return false;
		m_startupDeadlineNs = NowNs() + timeoutMs * 1'000'000ULL;
		m_startupPeerDisconnected = false;

		// Build list of active slots (sorted 0..kMaxNetPlayers-1)
		std::vector<int> remoteSlots;
		std::string bindError;
		{
			std::lock_guard lk(m_metaMtx);
			if (!EnsureSocketBoundLocked())
				bindError = m_lastError;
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
		if (!bindError.empty())
			return FailSession(std::move(bindError));
		if (remoteSlots.empty())
			return FailSession("No remote peers configured");
		PushTelemetryToBridge();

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

		uint64_t lastSend = 0;

		auto allHandshaked = [&]() {
			std::lock_guard lk(m_metaMtx);
			for (int s : remoteSlots)
			{
				if (!m_peers[s].helloReceived || !m_peers[s].helloAcked)
					return false;
			}
			return true;
		};

		while (!allHandshaked())
		{
			if (!CheckStartup("Peer handshake timed out"))
				return false;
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
			sockaddr_in src{};
			socklen_t slen = sizeof(src);
			int n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
				reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
				reinterpret_cast<sockaddr*>(&src), &slen));
			while (n > 0 && NowNs() < m_startupDeadlineNs && !m_stopRequested.load(std::memory_order_acquire))
			{
				if (n == static_cast<int>(sizeof(HelloDatagram)) && buf[0] == kHelloTag && buf[1] == kHelloVersion)
				{
					HelloDatagram pkt{};
					std::memcpy(&pkt, buf, sizeof(pkt));
					const int slot = static_cast<int>(pkt.playerSlot);
					if (std::find(remoteSlots.begin(), remoteSlots.end(), slot) != remoteSlots.end())
					{
						if (pkt.titleId != titleId || pkt.rpxHashBase != rpxBase || pkt.rpxHashUpdated != rpxUpd)
						{
							return FailSession(fmt::format(
								"Build mismatch with P{}: local title={:016x} rpx={:08x}/{:08x}, peer title={:016x} rpx={:08x}/{:08x}",
								slot + 1, titleId, rpxBase, rpxUpd, pkt.titleId, pkt.rpxHashBase, pkt.rpxHashUpdated));
						}
						else if (pkt.optLevel != optLevel || pkt.reserved != patchFlags)
						{
							return FailSession(fmt::format(
								"Patch/opt mismatch with P{}: local opt={} flags={}, peer opt={} flags={}",
								slot + 1, optLevel, patchFlags, pkt.optLevel, pkt.reserved));
						}
						else if (pkt.ramHash != localRamHash || pkt.thrHash != localThrHash)
						{
							// Give the other peer our hashes even if its socket missed our initial hello.
							SendRawPacketToSlot(slot, &hello, sizeof(hello));
							return FailSession(fmt::format(
								"Initial state mismatch with P{}: local RAM={:016x} threads={:016x}, peer RAM={:016x} threads={:016x}",
								slot + 1, localRamHash, localThrHash, pkt.ramHash, pkt.thrHash));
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
									"[RollbackNet] P{} Hello from P{}: title={:016x} rpx={:08x} opt={} ram=MATCH thr=MATCH",
									m_localPlayer, slot, pkt.titleId, pkt.rpxHashUpdated, pkt.optLevel);
							}
						}
					}
				}
				else
				{
					PendingPacket pp;
					pp.fromSlot = MatchPeerSlotByAddr(src.sin_addr.s_addr, ntohs(src.sin_port));
					pp.bytes.assign(buf, buf + n);
					m_gekkoInbox.push_back(std::move(pp));
				}
				n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
					reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
					reinterpret_cast<sockaddr*>(&src), &slen));
			}
#endif
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}

		if (!CheckStartup("Peer handshake timed out"))
			return false;
		HelloDatagram finalAck = hello;
		finalAck.isAck = 1;
		SendRawPacketBroadcast(&finalAck, sizeof(finalAck));

		// Phase B: Create and sync BrawlOnline's GekkoNet session for all active slots (2-4P)
		{
			std::lock_guard lk(m_metaMtx);
			if (m_stopRequested.load(std::memory_order_acquire))
				return false;
			m_phase = "starting";
		}
		g_activeNet = this;
		gekko_set_suggestion_judge(m_subframeEnabled ? SuggestionWorseCost : nullptr);

		if (!gekko_create(&m_gekko, GekkoGameSession))
			return FailSession("gekko_create() failed");

		// Collect active slots in ascending slot order (0..3) so every peer adds Gekko actors in identical order!
		std::vector<int> orderedSlots;
		{
			std::lock_guard lk(m_metaMtx);
			for (int i = 0; i < kMaxNetPlayers; ++i)
			{
				if (m_peers[i].active)
					orderedSlots.push_back(i);
			}
			m_numPlayers = static_cast<int>(orderedSlots.size());
			m_appliedInputDelay = m_inputDelay;
		}

		GekkoConfig cfg{};
		cfg.num_players = static_cast<unsigned char>(m_numPlayers);
		cfg.max_spectators = 0;
		cfg.input_prediction_window = static_cast<unsigned char>(m_maxRollback);
		cfg.spectator_delay = 0;
		cfg.input_size = sizeof(WireInput);
		cfg.state_size = sizeof(uint64_t);
		cfg.limited_saving = false;
		const bool skipDsp = Rollback::IsSkipDspOnResimEnabled();
		const char* forceChk = std::getenv("CEMU_ROLLBACK_FORCE_FULL_CHECKSUM");
		cfg.desync_detection = !skipDsp || (forceChk && forceChk[0] && forceChk[0] != '0');
		cfg.check_distance = 15;
		gekko_start(m_gekko, &cfg);
		cemuLog_log(LogType::Force, "[RollbackNet] P{} GekkoNet checksum comparison {}",
			m_localPlayer, cfg.desync_detection ? "enabled" : "disabled");

		static GekkoNetAdapter adapter{AdapterSend, AdapterReceive, AdapterFree};
		gekko_net_adapter_set(m_gekko, &adapter);
		gekko_set_disconnect_timeout(m_gekko, 15000);

		for (int s : orderedSlots)
		{
			if (s == m_localPlayer)
			{
				m_localHandle = gekko_add_actor(m_gekko, GekkoLocalPlayer, nullptr);
				if (m_localHandle < 0)
					return FailSession("Could not register the local GekkoNet player");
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
				if (h < 0)
					return FailSession(fmt::format("Could not register P{} with GekkoNet", s + 1));
				std::lock_guard lk(m_metaMtx);
				m_peers[s].gekkoHandle = h;
			}
		}
		gekko_set_local_delay(m_gekko, m_localHandle, static_cast<unsigned char>(m_appliedInputDelay));
		const WireInput neutral = PackInput(PadInput{});
		gekko_set_local_delay_input(m_gekko, m_localHandle, &neutral);
		gekko_set_disconnected_input(m_gekko, &neutral);
		m_lastLocalSubmitFrame = -1;

		m_sessionStarted = false;
		while (!m_sessionStarted)
		{
			if (!CheckStartup("GekkoNet sync timed out"))
				return false;
			gekko_network_poll(m_gekko);
			int evCount = 0;
			gekko_update_session(m_gekko, &evCount);
			ProcessGekkoSessionEvents();
			if (!m_sessionStarted)
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}

		if (!CheckStartup("GekkoNet sync timed out"))
			return false;
		{
			std::lock_guard lk(m_metaMtx);
			if (m_stopRequested.load(std::memory_order_acquire))
				return false;
			m_phase = "waiting_input";
		}
		StartIoThread();
		PushTelemetryToBridge();
		return true;
	}

	bool RollbackNet::CheckStartup(const char* timeoutError)
	{
		if (m_stopRequested.load(std::memory_order_acquire))
			return false;
		if (m_startupPeerDisconnected)
			return FailSession("Peer disconnected during startup");
		if (NowNs() >= m_startupDeadlineNs)
			return FailSession(timeoutError);
		return true;
	}

	bool RollbackNet::MarkRunning()
	{
		{
			std::lock_guard lk(m_metaMtx);
			if (m_stopRequested.load(std::memory_order_acquire))
				return false;
			m_phase = "running";
			m_connected.store(true, std::memory_order_release);
		}
		m_nextFrameWallNs = NowNs();
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (m_gcMode && m_subframeEnabled)
		{
			if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
			{
				auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
				prov->set_report_hook(&RollbackNet::OnHardwareGCReport);
			}
		}
#endif
		return true;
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
		if (!m_gekko || m_stopRequested.load(std::memory_order_acquire))
			return false;
		const bool starting = !IsConnected();
		const char* firstInputTimeout = m_gcMode ? "First GameCube input timed out" : "First netplay frame timed out";
		{
			std::lock_guard lk(m_metaMtx);
			if (m_inputDelay != m_appliedInputDelay)
			{
				m_appliedInputDelay = m_inputDelay;
				gekko_set_local_delay(m_gekko, m_localHandle, static_cast<unsigned char>(m_appliedInputDelay));
			}
		}

		const int32_t currentFrame = gekko_current_frame(m_gekko);
		if (currentFrame != m_lastLocalSubmitFrame)
		{
			WireInput localWire = PackInput(localInput);
			gekko_add_local_input(m_gekko, m_localHandle, &localWire);
			gekko_send_local_inputs(m_gekko);
			m_lastLocalSubmitFrame = currentFrame;
			std::lock_guard lock(m_ioMtx);
			m_lastSentLocal = localWire;
			m_lastKnownByPeer = localWire;
			m_curFrameStartNs = NowNs();
			m_subframeTargetGekkoFrame = gekko_local_input_frame(m_gekko, m_localHandle) + 1;
			m_subframeScriptIdx = m_stats.framesSimulated;
			m_subframeActive = true;
		}
		// GekkoNet's initial prediction is all zero bytes. In GC mode those
		// bytes represent fully deflected sticks, so start with real inputs.
		if (starting && m_gcMode)
		{
			while (gekko_confirmed_frame(m_gekko) < 0)
			{
				if (!CheckStartup(firstInputTimeout))
					return false;
				PollNetwork();
				std::this_thread::sleep_for(std::chrono::microseconds(500));
			}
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
		while (!m_stopRequested.load(std::memory_order_acquire))
		{
			if (starting && !CheckStartup(firstInputTimeout))
				return false;
			events = gekko_update_session(m_gekko, &count);
			ProcessGekkoSessionEvents();
			bool hasAdvance = false;
			for (int i = 0; i < count; ++i)
			{
				if (events[i]->type == GekkoAdvanceEvent)
					hasAdvance = true;
			}
			if (hasAdvance)
				break;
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
		if (m_stopRequested.load(std::memory_order_acquire))
			return false;
		if (starting && !CheckStartup(firstInputTimeout))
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
				if (!onLoad(e.data.load.frame))
					return FailSession(fmt::format("Missing rollback snapshot for frame {}", e.data.load.frame));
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
						op.inputs[slot] = UnpackInput(w);
						if (m_gcMode)
							op.gcInputs[slot] = WireToGCPad(w);
					}
				}
				if (op.rollingBack)
					rollbackCountInBatch++;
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
		// GekkoNet can return replay advances while its prediction window
		// still blocks a new frame. Keep local input on that same frame.
		if (gekko_current_frame(m_gekko) > currentFrame)
			m_stats.framesSimulated++;
		if (starting && !MarkRunning())
			return false;
		CacheGekkoTelemetry();
		if (starting || (m_stats.framesSimulated % 15) == 0 || sawLoad)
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
					if (MeaningfulChange(m_lastKnownByPeer, cur, m_gcMode))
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

	void RollbackNet::CacheGekkoTelemetry()
	{
		std::lock_guard lk(m_metaMtx);
		m_publishedStats = m_stats;
		m_publishedFrame = gekko_current_frame(m_gekko);
		m_publishedConfirmedFrame = gekko_confirmed_frame(m_gekko);
		m_publishedFramesAhead = gekko_frames_ahead(m_gekko);
		for (auto& peer : m_peers)
		{
			if (peer.active && !peer.isLocal && peer.gekkoHandle >= 0)
			{
				GekkoNetworkStats stats{};
				gekko_network_stats(m_gekko, peer.gekkoHandle, &stats);
				peer.rttMs = stats.avg_ping;
			}
		}
	}

	picojson::object RollbackNet::BuildSessionJsonLocked() const
	{
		picojson::object o;
		o["phase"] = picojson::value(m_phase);
		o["error"] = picojson::value(m_lastError);
		o["players"] = picojson::value(static_cast<double>(m_numPlayers));
		o["epoch"] = picojson::value(1.0);
		o["frame"] = picojson::value(static_cast<double>(m_publishedFrame));
		o["confirmed_frame"] = picojson::value(static_cast<double>(m_publishedConfirmedFrame));
		o["slot"] = picojson::value(static_cast<double>(m_localPlayer));
		o["delay"] = picojson::value(static_cast<double>(m_inputDelay));
		o["stall_polls"] = picojson::value(static_cast<double>(m_publishedStats.stallWaits));
		o["frames_ahead"] = picojson::value(static_cast<double>(m_publishedFramesAhead));
		o["rollbacks"] = picojson::value(static_cast<double>(m_publishedStats.rollbacksTriggered));
		o["frames_resimulated"] = picojson::value(static_cast<double>(m_publishedStats.rollbackFramesTotal));
		o["max_rollback_depth"] = picojson::value(static_cast<double>(m_publishedStats.maxRollbackDepth));
		o["desyncs"] = picojson::value(static_cast<double>(m_publishedStats.desyncsDetected));

		picojson::array peers;
		for (int i = 0; i < kMaxNetPlayers; ++i)
		{
			const auto& p = m_peers[i];
			if (!p.active || p.isLocal)
				continue;
			picojson::object po;
			po["slot"] = picojson::value(static_cast<double>(i + 1));
			po["connected"] = picojson::value(p.connected);
			po["rttMs"] = picojson::value(p.rttMs);
			peers.emplace_back(po);
		}
		o["peers"] = picojson::value(peers);
		return o;
	}

	picojson::object RollbackNet::BuildNetplayStatusJson() const
	{
		std::lock_guard lk(m_metaMtx);
		picojson::object o = BuildSessionJsonLocked();
		o["configured"] = picojson::value(m_configured.load(std::memory_order_acquire));
		o["connected"] = picojson::value(m_connected.load(std::memory_order_acquire));
		o["local_port"] = picojson::value(static_cast<double>(m_localPort));
		o["subframe"] = picojson::value(m_subframeEnabled);
		o["gc_mode"] = picojson::value(IsGCMode());
		o["packets_sent"] = picojson::value(static_cast<double>(m_ioPacketsSent.load(std::memory_order_relaxed)));
		o["packets_received"] = picojson::value(static_cast<double>(m_ioPacketsReceived.load(std::memory_order_relaxed)));

		picojson::object rb;
		rb["count"] = picojson::value(static_cast<double>(m_publishedStats.rollbacksTriggered));
		rb["frames"] = picojson::value(static_cast<double>(m_publishedStats.rollbackFramesTotal));
		rb["max_depth"] = picojson::value(static_cast<double>(m_publishedStats.maxRollbackDepth));
		rb["desyncs"] = picojson::value(static_cast<double>(m_publishedStats.desyncsDetected));
		picojson::object byDepth;
		for (int d = 1; d <= kMaxTrackedRollbackDepth; ++d)
		{
			if (m_publishedStats.byDepth[d] > 0)
				byDepth[std::to_string(d)] = picojson::value(static_cast<double>(m_publishedStats.byDepth[d]));
		}
		rb["by_depth"] = picojson::value(byDepth);
		o["rollback"] = picojson::value(rb);
		return o;
	}

	BrawlOnline::HudSnapshot RollbackNet::BuildHudSnapshotLocked() const
	{
		BrawlOnline::HudSnapshot h{};
		h.active = m_configured.load(std::memory_order_acquire);
		h.connected = m_connected.load(std::memory_order_acquire);
		h.roomState = m_roomMode ? "in" : "direct";
		h.error = m_lastError;
		h.localSlot = m_localPlayer;
		h.numPlayers = m_numPlayers;
		h.inputDelay = m_inputDelay;
		h.rollbacks = m_publishedStats.rollbacksTriggered;
		h.maxRollbackDepth = m_publishedStats.maxRollbackDepth;
		h.desyncs = m_publishedStats.desyncsDetected;
		h.gekkoFrame = m_publishedFrame;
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
			h.slots[i].rttMs = p.rttMs;
			maxRtt = std::max(maxRtt, p.rttMs);
		}
		h.peerRttMs = maxRtt;
		return h;
	}

	void RollbackNet::PushTelemetryToBridge() const
	{
		picojson::object session;
		BrawlOnline::HudSnapshot hud;
		{
			std::lock_guard lk(m_metaMtx);
			session = BuildSessionJsonLocked();
			hud = BuildHudSnapshotLocked();
		}
		BrawlOnline::UpdateSessionTelemetry(session, hud);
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
			m_localPlayer, m_numPlayers, m_stats.framesSimulated, m_gekko ? gekko_confirmed_frame(m_gekko) : -1,
			m_stats.rollbacksTriggered, avgDepth, m_stats.maxRollbackDepth,
			m_stats.stallWaits, m_stats.desyncsDetected, avgPing,
			m_ioPacketsSent.load(std::memory_order_relaxed), m_ioPacketsReceived.load(std::memory_order_relaxed));
		cemuLog_log(LogType::Force,
			"[RollbackNet] P{} SUBFRAME STATS: sent={} rx={} gekko(rcvd={} stale={} changed={} checked={} wrong={} helped={} hurt={} shown_wrong={} worse={} ignored={})",
			m_localPlayer, m_ioSuggestionsSent.load(std::memory_order_relaxed), m_stats.suggestionsReceived,
			ss.received, ss.stale, ss.changed, ss.checked, ss.wrong, ss.helped, ss.hurt, ss.shown_wrong, ss.worse, ss.ignored);
	}

	void RollbackNet::EndSession()
	{
		m_connected.store(false, std::memory_order_release);
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
		if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
		{
			auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
			prov->set_report_hook(nullptr);
		}
#endif
		StopIoThread();
		{
			std::lock_guard lk(m_ioMtx);
			m_subframeActive = false;
			m_delayQueue.clear();
			m_readyPackets.clear();
			m_suggestSeq = 0;
			m_lastSuggestFrame = -1;
			m_hwCrossFrame = -1;
			m_lastHwSuggestNs = 0;
			m_curFramePeriodNs = 16'666'667ULL;
		}
		if (m_gekko)
			gekko_destroy(&m_gekko);
		m_gekko = nullptr;
		auto* active = this;
		g_activeNet.compare_exchange_strong(active, nullptr, std::memory_order_acq_rel);
		m_gekkoInbox.clear();
		m_adapterResults.clear();
		m_localHandle = -1;
		{
			std::lock_guard lk(m_metaMtx);
			CloseSocketLocked();
			for (auto& peer : m_peers)
			{
				peer.gekkoHandle = -1;
				peer.connected = false;
				peer.rttMs = -1.0;
			}
			m_publishedStats = m_stats;
			m_publishedFrame = 0;
			m_publishedConfirmedFrame = -1;
			m_publishedFramesAhead = 0.0f;
			m_sessionInProgress = false;
			m_phase = m_lastError.empty() ? "stopped" : "error";
		}
		PushTelemetryToBridge();
	}

	void RollbackNet::Shutdown()
	{
		EndSession();
#if defined(_WIN32)
		std::lock_guard lk(m_metaMtx);
		if (m_wsaStarted)
		{
			m_wsaStarted = false;
			::WSACleanup();
		}
#endif
	}
}
