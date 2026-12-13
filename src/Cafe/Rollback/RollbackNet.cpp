#include "Cafe/Rollback/RollbackNet.h"
#include "Cemu/Logging/CemuLogging.h"
#include "input/InputManager.h"
#include "input/api/GameCube/GameCubeControllerProvider.h"
#include <gekkonet.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "Common/socket.h"

#if defined(__linux__) || defined(__APPLE__)
#include <arpa/inet.h>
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

		// Pre-sync S0 verification datagram ('H', version 1)
		constexpr uint8_t kHelloTag = 'H';
		constexpr uint8_t kHelloVersion = 1;

#pragma pack(push, 1)
		struct HelloDatagram
		{
			uint8_t tag;
			uint8_t version;
			uint8_t isAck;
			uint8_t player;
			uint64_t ramHash;
			uint64_t thrHash;
		};
#pragma pack(pop)

		// Active instance pointer for GekkoNetAdapter C callbacks
		RollbackNet* g_activeNet = nullptr;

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

		// BrawlOnline/Dolphin GameCube raw 8-bit stick buckets around center 128
		// (walk/tilt 28, dash 65, smash 80) and trigger light/hard shield lines (45, 140).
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

		// Convert VPAD-style button mask from CEMU_NET_SCRIPT into native WUP-028 GameCube buttons.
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
			if (vpadMask & 0x0010u || vpadMask & 0x0004u) b |= GameCube::BTN_Z; // R or MINUS -> Z
			if (vpadMask & 0x0040u) b |= GameCube::BTN_R;                       // ZR -> R
			if (vpadMask & 0x0080u || vpadMask & 0x0020u) b |= GameCube::BTN_L; // ZL or L -> L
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
		if (StickBucket(prev.lx) != StickBucket(next.lx))
			return true;
		if (StickBucket(prev.ly) != StickBucket(next.ly))
			return true;
		if (StickBucket(prev.rx) != StickBucket(next.rx))
			return true;
		if (StickBucket(prev.ry) != StickBucket(next.ry))
			return true;
		return false;
	}

	// BrawlOnline.net's GekkoSuggestionJudge: penalizes suggestions that predict worse than holding previous input.
	unsigned int RollbackNet::SuggestionWorseCost(const unsigned char* prevBytes,
	                                              const unsigned char* suggBytes,
	                                              const unsigned char* realBytes)
	{
		WireInput prev{}, sugg{}, real{};
		std::memcpy(&prev, prevBytes, sizeof(WireInput));
		std::memcpy(&sugg, suggBytes, sizeof(WireInput));
		std::memcpy(&real, realBytes, sizeof(WireInput));

		const bool gcMode = g_activeNet ? g_activeNet->m_gcMode : false;
		unsigned int cost = 0;
		const uint32_t prevWrong = prev.buttons ^ real.buttons;
		const uint32_t suggWrong = sugg.buttons ^ real.buttons;
		if (suggWrong & ~prevWrong)
			cost += 3; // BrawlOnline Suggest::WorseCost: wrong button = 3 points
		auto axisWorse = [gcMode](int16_t p, int16_t s, int16_t r) -> bool {
			const int bp = gcMode ? StickBucketGC(p) : StickBucket(p);
			const int bs = gcMode ? StickBucketGC(s) : StickBucket(s);
			const int br = gcMode ? StickBucketGC(r) : StickBucket(r);
			return (bs != br) && (bp == br || std::abs(bs - br) > std::abs(bp - br));
		};
		if (axisWorse(prev.lx, sugg.lx, real.lx) || axisWorse(prev.ly, sugg.ly, real.ly))
			cost += 1;
		if (gcMode)
		{
			if (axisWorse(prev.rx, sugg.rx, real.rx) || axisWorse(prev.ry, sugg.ry, real.ry))
				cost += 1;
			auto trigWorse = [](uint8_t p, uint8_t s, uint8_t r) -> bool {
				const int bp = TriggerBucketGC(p), bs = TriggerBucketGC(s), br = TriggerBucketGC(r);
				return (bs != br) && (bp == br);
			};
			if (trigWorse(prev.tl, sugg.tl, real.tl) || trigWorse(prev.tr, sugg.tr, real.tr))
				cost += 1;
		}
		return cost;
	}

	// Fired directly on GameCubeControllerProvider's USB interrupt read thread for zero-delay
	// BrawlOnline 'S' v1 subframe suggestions from real physical GameCube controllers!
	void RollbackNet::OnHardwareGCReport(uint32_t adapterIdx, uint32_t port,
	                                     const GameCube::PadStatus& status, GameCube::Clock::time_point /*t*/)
	{
		RollbackNet* self = g_activeNet;
		if (!self || adapterIdx != 0 || !self->m_connected || !self->m_subframeEnabled || !self->m_gcMode)
			return;
		if (port != self->m_gcLocalPort || !self->m_script.empty())
			return;

		const WireInput cur = GCPadToWire(status);
		const uint64_t now = NowNs();
		std::lock_guard _lk(self->m_ioMtx);
		if (!self->m_subframeActive || cur == self->m_lastKnownByPeer)
			return;

		const int32_t targetFrame = self->m_subframeTargetGekkoFrame;
		if (MeaningfulChange(self->m_lastKnownByPeer, cur, true))
		{
			self->SendSubframeSuggestion(targetFrame, cur);
			self->m_lastKnownByPeer = cur;
			self->m_lastSuggestFrame = targetFrame;
			self->m_hwCrossFrame = targetFrame;
			self->m_lastHwSuggestNs = now;
		}
		else if (self->m_hwCrossFrame == targetFrame && (now - self->m_lastHwSuggestNs) >= 2'000'000ULL)
		{
			// BrawlOnline Rules::Follow: after a crossing for this frame, send analog follow-ups at <= 500 Hz
			self->SendSubframeSuggestion(targetFrame, cur);
			self->m_lastKnownByPeer = cur;
			self->m_lastHwSuggestNs = now;
		}
	}

	void RollbackNet::AdapterSend(GekkoNetAddress* /*addr*/, const char* data, int length)
	{
		if (g_activeNet && data && length > 0)
			g_activeNet->SendRawPacket(data, static_cast<size_t>(length));
	}

	GekkoNetResult** RollbackNet::AdapterReceive(int* length)
	{
		if (!g_activeNet || !length)
		{
			if (length) *length = 0;
			return nullptr;
		}
		g_activeNet->DrainSocketIntoQueues();
		g_activeNet->m_adapterResults.clear();
		for (auto& pkt : g_activeNet->m_gekkoInbox)
		{
			auto* res = static_cast<::GekkoNetResult*>(std::malloc(sizeof(::GekkoNetResult)));
			const size_t ipLen = g_activeNet->m_peerHost.size() + 1;
			char* ipBuf = static_cast<char*>(std::malloc(ipLen));
			std::memcpy(ipBuf, g_activeNet->m_peerHost.c_str(), ipLen);
			res->addr.data = ipBuf;
			res->addr.size = static_cast<unsigned int>(ipLen);
			uint8_t* dataBuf = static_cast<uint8_t*>(std::malloc(pkt.size()));
			std::memcpy(dataBuf, pkt.data(), pkt.size());
			res->data = dataBuf;
			res->data_len = static_cast<unsigned int>(pkt.size());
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

	bool RollbackNet::InitFromEnv()
	{
		const char* peer = std::getenv("CEMU_NET_PEER");
		if (!peer || !*peer)
			return false;
		const char* colon = std::strchr(peer, ':');
		if (!colon)
			return false;
		m_peerHost.assign(peer, colon - peer);
		m_peerPort = std::atoi(colon + 1);

		if (const char* lp = std::getenv("CEMU_NET_LOCAL_PORT"); lp && *lp)
			m_localPort = std::atoi(lp);
		if (const char* pl = std::getenv("CEMU_NET_PLAYER"); pl && *pl)
			m_localPlayer = std::clamp(std::atoi(pl), 0, 1);
		if (const char* dl = std::getenv("CEMU_NET_DELAY"); dl && *dl)
			m_inputDelay = std::clamp(std::atoi(dl), 0, 8);
		if (const char* mr = std::getenv("CEMU_NET_MAX_ROLLBACK"); mr && *mr)
			m_maxRollback = std::clamp(std::atoi(mr), 1, 16);
		if (const char* sf = std::getenv("CEMU_NET_START_FRAME"); sf && *sf)
			m_startBootFrame = std::strtoull(sf, nullptr, 10);
		if (const char* nf = std::getenv("CEMU_NET_SESSION_FRAMES"); nf && *nf)
			m_sessionFrames = std::strtoull(nf, nullptr, 10);
		if (const char* sl = std::getenv("CEMU_NET_SIM_LATENCY_MS"); sl && *sl)
			m_simLatencyNs = std::strtoull(sl, nullptr, 10) * 1'000'000ULL;
		if (const char* sub = std::getenv("CEMU_NET_SUBFRAME"); sub && *sub)
			m_subframeEnabled = (sub[0] != '0');
		if (const char* gc = std::getenv("CEMU_NET_GC"); gc && *gc)
			m_gcMode = (gc[0] != '0');
		if (const char* gp = std::getenv("CEMU_NET_GC_PORT"); gp && *gp)
			m_gcLocalPort = static_cast<uint32_t>(std::clamp(std::atoi(gp), 0, 3));

		if (const char* sp = std::getenv("CEMU_NET_SCRIPT"); sp && *sp)
		{
			if (FILE* f = std::fopen(sp, "r"))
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

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
#if defined(_WIN32)
		if (!m_wsaStarted)
		{
			WSADATA wsaData{};
			if (::WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
			{
				cemuLog_log(LogType::Force, "[RollbackNet] WSAStartup() failed");
				return false;
			}
			m_wsaStarted = true;
		}
#endif
		const SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (s == INVALID_SOCKET)
		{
			cemuLog_log(LogType::Force, "[RollbackNet] socket() failed");
			return false;
		}
		m_sock = static_cast<intptr_t>(s);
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
			m_sock = -1;
			return false;
		}
#if defined(_WIN32)
		u_long nonblock = 1;
		::ioctlsocket(s, FIONBIO, &nonblock);
#else
		int flags = ::fcntl(s, F_GETFL, 0);
		::fcntl(s, F_SETFL, flags | O_NONBLOCK);
#endif
#endif
		m_configured = true;
		cemuLog_log(LogType::Force,
			"[RollbackNet] BrawlOnline/GekkoNet P{} local=:{} peer={}:{} delay={}f maxRb={}f subframe={} gc={} simLat={}ms startFrame={}",
			m_localPlayer, m_localPort, m_peerHost, m_peerPort, m_inputDelay, m_maxRollback,
			m_subframeEnabled ? "ON" : "OFF", m_gcMode ? "ON" : "OFF", m_simLatencyNs / 1'000'000ULL, m_startBootFrame);
		return true;
	}

	void RollbackNet::SendRawPacket(const void* data, size_t len)
	{
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
		if (m_sock == -1)
			return;
		sockaddr_in dst{};
		dst.sin_family = AF_INET;
		dst.sin_port = htons(static_cast<uint16_t>(m_peerPort));
		::inet_pton(AF_INET, m_peerHost.c_str(), &dst.sin_addr);
		::sendto(static_cast<SOCKET>(m_sock), reinterpret_cast<const char*>(data), static_cast<int>(len), 0,
			reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
		m_ioPacketsSent.fetch_add(1, std::memory_order_relaxed);
#endif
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
		SendRawPacket(buf, sizeof(buf));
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
				while (true)
				{
					const int n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
						reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
						reinterpret_cast<sockaddr*>(&src), &slen));
					if (n <= 0)
						break;
					m_ioPacketsReceived.fetch_add(1, std::memory_order_relaxed);
					std::lock_guard _lk(m_ioMtx);
					if (m_simLatencyNs > 0)
					{
						QueuedPkt qp;
						qp.deliverNs = now + m_simLatencyNs;
						qp.bytes.assign(buf, buf + n);
						m_delayQueue.push_back(std::move(qp));
					}
					else
					{
						m_readyPackets.emplace_back(buf, buf + n);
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
						{
							m_readyPackets.push_back(std::move(m_delayQueue[i].bytes));
						}
						else
						{
							if (w != i)
								m_delayQueue[w] = std::move(m_delayQueue[i]);
							++w;
						}
					}
					m_delayQueue.resize(w);
				}

				// 1000 Hz BrawlOnline 'S' v1 subframe suggestion sampler (runs even while main thread is mid-frame!)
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
		std::vector<std::vector<uint8_t>> batch;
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
			while (true)
			{
				const int n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
					reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
					reinterpret_cast<sockaddr*>(&src), &slen));
				if (n <= 0)
					break;
				m_ioPacketsReceived.fetch_add(1, std::memory_order_relaxed);
				if (m_simLatencyNs > 0)
				{
					QueuedPkt qp;
					qp.deliverNs = now + m_simLatencyNs;
					qp.bytes.assign(buf, buf + n);
					m_delayQueue.push_back(std::move(qp));
				}
				else
				{
					batch.emplace_back(buf, buf + n);
				}
			}
			if (!m_delayQueue.empty())
			{
				size_t w = 0;
				for (size_t i = 0; i < m_delayQueue.size(); ++i)
				{
					if (m_delayQueue[i].deliverNs <= now)
						batch.push_back(std::move(m_delayQueue[i].bytes));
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

		for (auto& bytes : batch)
		{
			if (bytes.size() == kSuggestHeaderSize + sizeof(WireInput) &&
				bytes[0] == kSuggestTag && bytes[1] == kSuggestVersion)
			{
				if (m_subframeEnabled && m_gekko && m_remoteHandle >= 0)
				{
					int32_t frame = 0;
					uint32_t seq = 0;
					std::memcpy(&frame, bytes.data() + 2, 4);
					std::memcpy(&seq, bytes.data() + 6, 4);
					gekko_add_input_suggestion(m_gekko, m_remoteHandle, frame, seq, bytes.data() + kSuggestHeaderSize);
					m_stats.suggestionsReceived++;
				}
			}
			else if (bytes.size() == sizeof(HelloDatagram) && bytes[0] == kHelloTag && bytes[1] == kHelloVersion)
			{
				// Late hello
			}
			else
			{
				m_gekkoInbox.push_back(std::move(bytes));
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
				cemuLog_log(LogType::Force, "[RollbackNet] P{} GekkoNet session STARTED!", m_localPlayer);
				break;
			case GekkoPlayerConnected:
				cemuLog_log(LogType::Force, "[RollbackNet] P{} GekkoNet remote actor {} connected", m_localPlayer, ev->data.connected.handle);
				break;
			case GekkoPlayerDisconnected:
				cemuLog_log(LogType::Force, "[RollbackNet] P{} GekkoNet remote actor {} disconnected", m_localPlayer, ev->data.disconnected.handle);
				break;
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
		if (!m_configured)
			return false;

		// Phase A: S0 initial state hash verification handshake (so both peers start GekkoNet simultaneously with proven identical S0).
		const uint64_t deadline = NowNs() + timeoutMs * 1'000'000ULL;
		HelloDatagram hello{kHelloTag, kHelloVersion, 0, static_cast<uint8_t>(m_localPlayer), localRamHash, localThrHash};
		bool gotHello = false;
		bool gotAck = false;
		uint64_t peerRam = 0, peerThr = 0;
		uint64_t lastSend = 0;

		while (NowNs() < deadline && !(gotHello && gotAck))
		{
			const uint64_t now = NowNs();
			if (now - lastSend >= 20'000'000ULL)
			{
				hello.isAck = 0;
				SendRawPacket(&hello, sizeof(hello));
				if (gotHello)
				{
					HelloDatagram ack = hello;
					ack.isAck = 1;
					SendRawPacket(&ack, sizeof(ack));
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
			while (n > 0)
			{
				if (n == static_cast<int>(sizeof(HelloDatagram)) && buf[0] == kHelloTag && buf[1] == kHelloVersion)
				{
					HelloDatagram pkt;
					std::memcpy(&pkt, buf, sizeof(pkt));
					peerRam = pkt.ramHash;
					peerThr = pkt.thrHash;
					gotHello = true;
					if (pkt.isAck)
						gotAck = true;
					else
					{
						HelloDatagram ack = hello;
						ack.isAck = 1;
						SendRawPacket(&ack, sizeof(ack));
					}
				}
				else
				{
					// Early GekkoNet packet from a peer that already entered GekkoNet sync: preserve it!
					m_gekkoInbox.emplace_back(buf, buf + n);
				}
				n = static_cast<int>(::recvfrom(static_cast<SOCKET>(m_sock),
					reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
					reinterpret_cast<sockaddr*>(&src), &slen));
			}
#endif
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}

		if (!gotHello)
		{
			cemuLog_log(LogType::Force, "[RollbackNet] P{} S0 handshake TIMED OUT", m_localPlayer);
			return false;
		}
		HelloDatagram finalAck = hello;
		finalAck.isAck = 1;
		SendRawPacket(&finalAck, sizeof(finalAck));

		const bool ramMatch = (peerRam == localRamHash);
		const bool thrMatch = (peerThr == localThrHash);
		cemuLog_log(LogType::Force,
			"[RollbackNet] P{} S0 Pre-Sync COMPLETE: ramHash=0x{:016x} ({}) thrHash=0x{:016x} ({})",
			m_localPlayer, localRamHash, ramMatch ? "EXACT MATCH" : "MISMATCH",
			localThrHash, thrMatch ? "EXACT MATCH" : "MISMATCH");

		// Phase B: Create and sync BrawlOnline's GekkoNet session!
		g_activeNet = this;
		gekko_set_suggestion_judge(m_subframeEnabled ? SuggestionWorseCost : nullptr);

		if (!gekko_create(&m_gekko, GekkoGameSession))
		{
			cemuLog_log(LogType::Force, "[RollbackNet] gekko_create() failed");
			return false;
		}

		GekkoConfig cfg{};
		cfg.num_players = 2;
		cfg.max_spectators = 0;
		cfg.input_prediction_window = static_cast<unsigned char>(m_maxRollback);
		cfg.spectator_delay = 0;
		cfg.input_size = sizeof(WireInput);
		cfg.state_size = sizeof(uint64_t);
		cfg.limited_saving = false;
		const bool skipDsp = Rollback::IsSkipDspOnResimEnabled();
		cfg.desync_detection = !skipDsp;
		if (skipDsp)
		{
			cemuLog_log(LogType::Force,
				"[RollbackNet] P{} CEMU_ROLLBACK_SKIP_DSP=1 active: full-RAM GekkoNet desync detection disabled (audio RAM diverges across asymmetric rollbacks)",
				m_localPlayer);
		}
		cfg.check_distance = 15;
		gekko_start(m_gekko, &cfg);

		static GekkoNetAdapter adapter{AdapterSend, AdapterReceive, AdapterFree};
		gekko_net_adapter_set(m_gekko, &adapter);
		gekko_set_disconnect_timeout(m_gekko, 15000);

		GekkoNetAddress peerAddr{};
		peerAddr.data = const_cast<char*>(m_peerHost.c_str());
		peerAddr.size = static_cast<unsigned int>(m_peerHost.size() + 1);

		if (m_localPlayer == 0)
		{
			m_localHandle = gekko_add_actor(m_gekko, GekkoLocalPlayer, nullptr);
			m_remoteHandle = gekko_add_actor(m_gekko, GekkoRemotePlayer, &peerAddr);
		}
		else
		{
			m_remoteHandle = gekko_add_actor(m_gekko, GekkoRemotePlayer, &peerAddr);
			m_localHandle = gekko_add_actor(m_gekko, GekkoLocalPlayer, nullptr);
		}
		gekko_set_local_delay(m_gekko, m_localHandle, static_cast<unsigned char>(m_inputDelay));

		// Run GekkoNet's built-in sync handshake until GekkoSessionStarted fires on both peers.
		// Note: GameSession::AllActorsValid() (which emits GekkoSessionStarted) runs inside gekko_update_session().
		while (NowNs() < deadline && !m_sessionStarted)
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
			return false;
		}
		m_connected = true;
		m_nextFrameWallNs = NowNs();
		StartIoThread();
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

	int32_t RollbackNet::CurrentGekkoFrame() const
	{
		return m_gekko ? gekko_current_frame(m_gekko) : 0;
	}

	int32_t RollbackNet::ConfirmedGekkoFrame() const
	{
		return m_gekko ? gekko_confirmed_frame(m_gekko) : -1;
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
		if (!m_gekko || !m_connected)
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

		// Poll GekkoNet until it produces at least one AdvanceEvent (handles prediction-window stall automatically).
		int count = 0;
		GekkoGameEvent** events = nullptr;
		while (true)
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
				break;
			// Handle any standalone SaveEvent before sleeping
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
				{
					// Save BEFORE the first AdvanceEvent of this batch (initial state / current frame)
					onSave(e.data.save.frame, e.data.save.checksum);
				}
				else
				{
					// Save AFTER the preceding AdvanceEvent finishes running!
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
				if (e.data.adv.inputs && e.data.adv.input_len >= 2 * sizeof(WireInput))
				{
					WireInput w0{}, w1{};
					std::memcpy(&w0, e.data.adv.inputs, sizeof(WireInput));
					std::memcpy(&w1, e.data.adv.inputs + sizeof(WireInput), sizeof(WireInput));
					op.inputs[0] = UnpackInput(w0);
					op.inputs[1] = UnpackInput(w1);
					if (m_gcMode)
					{
						op.gcInputs[0] = WireToGCPad(w0);
						op.gcInputs[1] = WireToGCPad(w1);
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
		}
		m_stats.framesSimulated++;
		return !outOps.empty();
	}

	void RollbackNet::PaceAndSampleSubframe(uint64_t nextInputFrame, const std::function<PadInput(double phase)>& sampleLocal)
	{
		// BrawlOnline.net time-sync: gently adjust frame period based on gekko_frames_ahead().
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

		// Slice the pacing wait at ~1 ms (1000 Hz) to pump UDP and emit live-controller BrawlOnline 'S' suggestions!
		const int32_t nextGekkoInputFrame = m_gekko ? (gekko_local_input_frame(m_gekko, m_localHandle) + 1) : static_cast<int32_t>(nextInputFrame);
		while (true)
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

	void RollbackNet::LogSummary() const
	{
		GekkoNetworkStats ns{};
		GekkoSuggestionStats ss{};
		if (m_gekko)
		{
			if (m_remoteHandle >= 0)
				gekko_network_stats(m_gekko, m_remoteHandle, &ns);
			gekko_suggestion_stats(m_gekko, &ss);
		}
		const double avgDepth = m_stats.rollbacksTriggered ? (double)m_stats.rollbackFramesTotal / m_stats.rollbacksTriggered : 0.0;
		cemuLog_log(LogType::Force,
			"[RollbackNet] P{} SUMMARY (BrawlOnline/GekkoNet): frames={} confirmed={} rollbacks={} (avgDepth={:.2f} maxDepth={}) stalls={} desyncs={} ping={:.1f}ms tx={} rx={}",
			m_localPlayer, m_stats.framesSimulated, ConfirmedGekkoFrame(),
			m_stats.rollbacksTriggered, avgDepth, m_stats.maxRollbackDepth,
			m_stats.stallWaits, m_stats.desyncsDetected, ns.avg_ping,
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
