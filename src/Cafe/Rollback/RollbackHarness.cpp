#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/Rollback/BrawlOnlineBridge.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Rollback/Smash4Online.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cemu/Logging/CemuLogging.h"
#include "Common/socket.h"
#include "config/LaunchSettings.h"

#include <fmt/format.h>
#include <openssl/sha.h>
#include <picojson.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__linux__) || defined(__APPLE__)
#include <arpa/inet.h>
#include <netinet/tcp.h>
#endif

namespace RollbackHarness
{
	namespace
	{
		constexpr uint64_t kMaxMemTransfer = 16ULL * 1024 * 1024;
#if defined(MSG_NOSIGNAL)
		constexpr int kSendFlags = MSG_NOSIGNAL;
#else
		constexpr int kSendFlags = 0;
#endif

		struct PadOverride
		{
			bool active = false;
			bool gcMode = false;
			Rollback::PadInput pad{};
			GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
		};

		struct ScriptStep
		{
			uint64_t startFrame = 0;
			uint64_t endFrame = 0;
			int port = 0;
			bool gcMode = false;
			Rollback::PadInput pad{};
			GameCube::PadStatus gc = GameCube::PadStatus::Neutral();
		};

		std::atomic<bool> g_running{ false };
		std::atomic<bool> g_quitAfterReply{ false };
		intptr_t g_listenSock = -1;
		std::atomic<intptr_t> g_clientSock{ -1 };
		std::thread g_serverThread;
		std::mutex g_lifecycleMtx;

		std::mutex g_padMtx;
		std::array<PadOverride, 4> g_padOverrides{};
		std::vector<ScriptStep> g_padScript;

		// ---- Base64 encode/decode (RFC 4648) ----
		std::string Base64Encode(const uint8_t* data, size_t len)
		{
			static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
			std::string out;
			out.reserve(((len + 2) / 3) * 4);
			for (size_t i = 0; i < len; i += 3)
			{
				const uint32_t a = data[i];
				const uint32_t b = (i + 1 < len) ? data[i + 1] : 0;
				const uint32_t c = (i + 2 < len) ? data[i + 2] : 0;
				const uint32_t triple = (a << 16) | (b << 8) | c;
				out.push_back(kTab[(triple >> 18) & 0x3F]);
				out.push_back(kTab[(triple >> 12) & 0x3F]);
				out.push_back((i + 1 < len) ? kTab[(triple >> 6) & 0x3F] : '=');
				out.push_back((i + 2 < len) ? kTab[triple & 0x3F] : '=');
			}
			return out;
		}

		bool Base64Decode(std::string_view in, std::vector<uint8_t>& out)
		{
			static const std::array<int8_t, 256> kDec = [] {
				std::array<int8_t, 256> t{};
				t.fill(-1);
				const char* s = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
				for (int i = 0; i < 64; ++i)
					t[static_cast<uint8_t>(s[i])] = static_cast<int8_t>(i);
				return t;
			}();
			out.clear();
			uint32_t buf = 0;
			int bits = 0;
			for (char ch : in)
			{
				if (ch == '=' || ch == '\r' || ch == '\n' || ch == ' ')
					continue;
				const int8_t v = kDec[static_cast<uint8_t>(ch)];
				if (v < 0)
					return false;
				buf = (buf << 6) | static_cast<uint32_t>(v);
				bits += 6;
				if (bits >= 8)
				{
					bits -= 8;
					out.push_back(static_cast<uint8_t>((buf >> bits) & 0xFF));
				}
			}
			return true;
		}

		// ---- Minimal PNG writer using zlib (already linked by CemuCafe) ----
		void AppendBe32(std::vector<uint8_t>& dst, uint32_t v)
		{
			dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
			dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
			dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
			dst.push_back(static_cast<uint8_t>(v & 0xFF));
		}

		void AppendPngChunk(std::vector<uint8_t>& dst, const char type[4], const uint8_t* payload, size_t len)
		{
			AppendBe32(dst, static_cast<uint32_t>(len));
			const size_t typePos = dst.size();
			dst.insert(dst.end(), type, type + 4);
			if (len > 0)
				dst.insert(dst.end(), payload, payload + len);
			const uint32_t crc = static_cast<uint32_t>(::crc32(0L, dst.data() + typePos, static_cast<uInt>(4 + len)));
			AppendBe32(dst, crc);
		}

		bool WriteRgbImageFile(const std::string& path, const std::vector<uint8_t>& rgb, int w, int h)
		{
			if (w <= 0 || h <= 0 || rgb.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 3)
				return false;
			fs::path fp(path);
			std::error_code ec;
			if (fp.has_parent_path())
				fs::create_directories(fp.parent_path(), ec);

			// PPM output if requested explicitly
			if (fp.extension() == ".ppm")
			{
				FILE* f = std::fopen(path.c_str(), "wb");
				if (!f)
					return false;
				std::fprintf(f, "P6\n%d %d\n255\n", w, h);
				std::fwrite(rgb.data(), 1, static_cast<size_t>(w) * h * 3, f);
				std::fclose(f);
				return true;
			}

			// PNG output (8-bit RGB, filter type 0 per scanline)
			const size_t stride = static_cast<size_t>(w) * 3;
			std::vector<uint8_t> raw(static_cast<size_t>(h) * (1 + stride));
			for (int y = 0; y < h; ++y)
			{
				raw[static_cast<size_t>(y) * (1 + stride)] = 0;
				std::memcpy(raw.data() + static_cast<size_t>(y) * (1 + stride) + 1,
				            rgb.data() + static_cast<size_t>(y) * stride, stride);
			}
			uLongf compLen = ::compressBound(static_cast<uLong>(raw.size()));
			std::vector<uint8_t> comp(compLen);
			if (::compress2(comp.data(), &compLen, raw.data(), static_cast<uLong>(raw.size()), 1) != Z_OK)
				return false;
			comp.resize(compLen);

			std::vector<uint8_t> png;
			png.reserve(comp.size() + 128);
			static constexpr uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
			png.insert(png.end(), kSig, kSig + 8);
			uint8_t ihdr[13]{};
			ihdr[0] = static_cast<uint8_t>((w >> 24) & 0xFF);
			ihdr[1] = static_cast<uint8_t>((w >> 16) & 0xFF);
			ihdr[2] = static_cast<uint8_t>((w >> 8) & 0xFF);
			ihdr[3] = static_cast<uint8_t>(w & 0xFF);
			ihdr[4] = static_cast<uint8_t>((h >> 24) & 0xFF);
			ihdr[5] = static_cast<uint8_t>((h >> 16) & 0xFF);
			ihdr[6] = static_cast<uint8_t>((h >> 8) & 0xFF);
			ihdr[7] = static_cast<uint8_t>(h & 0xFF);
			ihdr[8] = 8; // bit depth
			ihdr[9] = 2; // RGB
			AppendPngChunk(png, "IHDR", ihdr, sizeof(ihdr));
			AppendPngChunk(png, "IDAT", comp.data(), comp.size());
			AppendPngChunk(png, "IEND", nullptr, 0);

			std::ofstream ofs(fp, std::ios::binary | std::ios::trunc);
			if (!ofs)
				return false;
			ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
			return ofs.good();
		}

		// ---- JSON argument helpers ----
		const picojson::value* FindArg(const picojson::object& o, const char* key)
		{
			auto it = o.find(key);
			if (it == o.end() || it->second.is<picojson::null>())
				return nullptr;
			return &it->second;
		}

		std::optional<uint64_t> ParseU64(const picojson::value& v)
		{
			if (v.is<double>())
			{
				const double d = v.get<double>();
				if (d < 0.0 || d != std::floor(d))
					return std::nullopt;
				return static_cast<uint64_t>(d);
			}
			if (v.is<std::string>())
			{
				const std::string& s = v.get<std::string>();
				char* end = nullptr;
				const unsigned long long val = std::strtoull(s.c_str(), &end, 0);
				if (end && *end == '\0' && !s.empty())
					return static_cast<uint64_t>(val);
			}
			return std::nullopt;
		}

		std::string GetStrArg(const picojson::object& o, const char* key, const std::string& def = "")
		{
			const auto* v = FindArg(o, key);
			return (v && v->is<std::string>()) ? v->get<std::string>() : def;
		}

		double GetNumArg(const picojson::object& o, const char* key, double def = 0.0)
		{
			const auto* v = FindArg(o, key);
			return (v && v->is<double>()) ? v->get<double>() : def;
		}

		bool GetBoolArg(const picojson::object& o, const char* key, bool def = false)
		{
			const auto* v = FindArg(o, key);
			return (v && v->is<bool>()) ? v->get<bool>() : def;
		}

		uint32_t ParseButtonSpec(const picojson::value* v, bool gcMode)
		{
			if (!v)
				return 0;
			if (v->is<double>())
				return static_cast<uint32_t>(v->get<double>());
			auto mapName = [&](const std::string& tok) -> uint32_t {
				if (gcMode)
				{
					if (tok == "A") return GameCube::BTN_A;
					if (tok == "B") return GameCube::BTN_B;
					if (tok == "X") return GameCube::BTN_X;
					if (tok == "Y") return GameCube::BTN_Y;
					if (tok == "Z") return GameCube::BTN_Z;
					if (tok == "L") return GameCube::BTN_L;
					if (tok == "R") return GameCube::BTN_R;
					if (tok == "START" || tok == "PLUS") return GameCube::BTN_START;
					if (tok == "UP") return GameCube::BTN_UP;
					if (tok == "DOWN") return GameCube::BTN_DOWN;
					if (tok == "LEFT") return GameCube::BTN_LEFT;
					if (tok == "RIGHT") return GameCube::BTN_RIGHT;
					return 0;
				}
				if (tok == "A") return 0x8000u;
				if (tok == "B") return 0x4000u;
				if (tok == "X") return 0x2000u;
				if (tok == "Y") return 0x1000u;
				if (tok == "LEFT") return 0x0800u;
				if (tok == "RIGHT") return 0x0400u;
				if (tok == "UP") return 0x0200u;
				if (tok == "DOWN") return 0x0100u;
				if (tok == "ZL") return 0x0080u;
				if (tok == "ZR") return 0x0040u;
				if (tok == "L") return 0x0020u;
				if (tok == "R" || tok == "Z") return 0x0010u;
				if (tok == "PLUS" || tok == "START") return 0x0008u;
				if (tok == "MINUS" || tok == "SELECT") return 0x0004u;
				return 0;
			};
			uint32_t mask = 0;
			if (v->is<std::string>())
			{
				const std::string& s = v->get<std::string>();
				size_t pos = 0;
				while (pos < s.size())
				{
					size_t comma = s.find(',', pos);
					std::string tok = (comma == std::string::npos) ? s.substr(pos) : s.substr(pos, comma - pos);
					mask |= mapName(tok);
					if (comma == std::string::npos)
						break;
					pos = comma + 1;
				}
			}
			else if (v->is<picojson::array>())
			{
				for (const auto& item : v->get<picojson::array>())
				{
					if (item.is<std::string>())
						mask |= mapName(item.get<std::string>());
				}
			}
			return mask;
		}

		void ParsePadObject(const picojson::object& o, bool gcMode, Rollback::PadInput& padOut, GameCube::PadStatus& gcOut)
		{
			padOut = {};
			gcOut = GameCube::PadStatus::Neutral();
			const uint32_t btns = ParseButtonSpec(FindArg(o, "buttons"), gcMode);
			const float sx = static_cast<float>(std::clamp(GetNumArg(o, "stick_x", 0.0), -1.0, 1.0));
			const float sy = static_cast<float>(std::clamp(GetNumArg(o, "stick_y", 0.0), -1.0, 1.0));
			const float cx = static_cast<float>(std::clamp(GetNumArg(o, "c_x", 0.0), -1.0, 1.0));
			const float cy = static_cast<float>(std::clamp(GetNumArg(o, "c_y", 0.0), -1.0, 1.0));
			const float tl = static_cast<float>(std::clamp(GetNumArg(o, "l", 0.0), 0.0, 1.0));
			const float tr = static_cast<float>(std::clamp(GetNumArg(o, "r", 0.0), 0.0, 1.0));

			padOut.buttons = btns;
			padOut.lx = sx;
			padOut.ly = sy;
			padOut.rx = cx;
			padOut.ry = cy;
			padOut.triggerL = tl;
			padOut.triggerR = tr;

			auto toGc = [](float v) -> uint8_t {
				return static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + v * 100.0f)), 0, 255));
			};
			gcOut.buttons = static_cast<uint16_t>(btns & GameCube::BTN_MASK);
			gcOut.stickX = toGc(sx);
			gcOut.stickY = toGc(sy);
			gcOut.cStickX = toGc(cx);
			gcOut.cStickY = toGc(cy);
			gcOut.triggerL = (gcOut.buttons & GameCube::BTN_L) ? 220u : static_cast<uint8_t>(std::lround(tl * 220.0f));
			gcOut.triggerR = (gcOut.buttons & GameCube::BTN_R) ? 220u : static_cast<uint8_t>(std::lround(tr * 220.0f));
			if (gcMode)
			{
				padOut.hasRawGC = true;
				padOut.rawGC = gcOut;
			}
		}

		bool SendAll(SOCKET sock, std::string_view data)
		{
			while (!data.empty())
			{
				const int sent = static_cast<int>(::send(sock, data.data(), static_cast<int>(data.size()), kSendFlags));
				if (sent <= 0)
					return false;
				data.remove_prefix(static_cast<size_t>(sent));
			}
			return true;
		}

		bool DispatchCommand(const std::string& cmd, const picojson::object& args, picojson::object& res, std::string& errOut)
		{
			if (cmd == "ping")
			{
				res["pong"] = picojson::value(true);
				res["protocol_version"] = picojson::value(1.0);
				res["emulator"] = picojson::value("cemu");
				return true;
			}

			if (cmd == "status")
			{
				const uint64_t titleId = CafeSystem::GetForegroundTitleId();
				const uint32_t rpxHash = CafeSystem::GetRPXHashUpdated();
				const bool paused = Rollback::IsHarnessPaused();
				const uint64_t bootFrame = Rollback::GetBootSwapCount();
				res["state"] = picojson::value(paused ? "paused" : (titleId != 0 ? "running" : "booting"));
				res["game_id"] = picojson::value(titleId != 0 ? fmt::format("{:016X}", titleId) : std::string());
				res["title_id"] = picojson::value(fmt::format("{:016x}", titleId));
				res["rpx_hash"] = picojson::value(fmt::format("{:08x}", rpxHash));
				res["build_hash"] = picojson::value(BrawlOnline::ComputeContentBuildHash());
				res["frame"] = picojson::value(static_cast<double>(bootFrame));
				res["sim_frame"] = picojson::value(static_cast<double>(Rollback::GetSimFrame()));
				res["input_polls"] = picojson::value(static_cast<double>(bootFrame));
				res["paused"] = picojson::value(paused);
				res["audio_muted"] = picojson::value(LaunchSettings::MuteAudioEnabled());
				res["rollback_active"] = picojson::value(Rollback::IsActive());
				res["rollback_opt_level"] = picojson::value(static_cast<double>(RollbackGameOpt::GetActiveOptLevel()));
				picojson::object np;
				Rollback::FillHarnessNetplayStatus(np);
				res["netplay"] = picojson::value(np);
				res["mods_room"] = picojson::value(BrawlOnline::GetModsStatusJson());
				return true;
			}

			if (cmd == "read_mem")
			{
				const auto* av = FindArg(args, "addr");
				const auto* lv = FindArg(args, "len");
				const auto addr = av ? ParseU64(*av) : std::nullopt;
				const auto len = lv ? ParseU64(*lv) : std::nullopt;
				if (!addr || !len || *len > kMaxMemTransfer || *addr > 0xFFFFFFFFULL)
				{
					errOut = "invalid addr or len";
					return false;
				}
				const uint32_t vaddr = static_cast<uint32_t>(*addr);
				const uint32_t n = static_cast<uint32_t>(*len);
				if (!memory_isAddressRangeAccessible(vaddr, n))
				{
					errOut = fmt::format("memory range 0x{:08x}+{} is not mapped", vaddr, n);
					return false;
				}
				const uint8_t* ptr = static_cast<const uint8_t*>(memory_getPointerFromVirtualOffsetAllowNull(vaddr));
				if (!ptr)
				{
					errOut = "unmapped address";
					return false;
				}
				res["data"] = picojson::value(Base64Encode(ptr, n));
				return true;
			}

			if (cmd == "write_mem")
			{
				const auto* av = FindArg(args, "addr");
				const auto addr = av ? ParseU64(*av) : std::nullopt;
				const std::string b64 = GetStrArg(args, "data");
				std::vector<uint8_t> bytes;
				if (!addr || *addr > 0xFFFFFFFFULL || !Base64Decode(b64, bytes) || bytes.size() > kMaxMemTransfer)
				{
					errOut = "invalid addr or base64 data";
					return false;
				}
				const uint32_t vaddr = static_cast<uint32_t>(*addr);
				if (!memory_isAddressRangeAccessible(vaddr, static_cast<uint32_t>(bytes.size())))
				{
					errOut = fmt::format("memory range 0x{:08x}+{} is not mapped", vaddr, bytes.size());
					return false;
				}
				uint8_t* ptr = static_cast<uint8_t*>(memory_getPointerFromVirtualOffsetAllowNull(vaddr));
				if (!ptr)
				{
					errOut = "unmapped address";
					return false;
				}
				Rollback::EnsureWritable(ptr, bytes.size());
				std::memcpy(ptr, bytes.data(), bytes.size());
				res["written"] = picojson::value(static_cast<double>(bytes.size()));
				return true;
			}

			if (cmd == "read_u32")
			{
				const auto* av = FindArg(args, "addr");
				const auto addr = av ? ParseU64(*av) : std::nullopt;
				if (!addr || *addr > 0xFFFFFFFCULL)
				{
					errOut = "invalid addr";
					return false;
				}
				const uint32_t vaddr = static_cast<uint32_t>(*addr);
				if (!memory_isAddressRangeAccessible(vaddr, 4))
				{
					errOut = fmt::format("address 0x{:08x} is not mapped", vaddr);
					return false;
				}
				const uint32_t val = memory_readU32(vaddr);
				res["value"] = picojson::value(static_cast<double>(val));
				res["hex"] = picojson::value(fmt::format("0x{:08x}", val));
				return true;
			}

			if (cmd == "hash_mem")
			{
				const auto* av = FindArg(args, "addr");
				const auto* lv = FindArg(args, "len");
				const auto addr = av ? ParseU64(*av) : std::nullopt;
				const auto len = lv ? ParseU64(*lv) : std::nullopt;
				if (!addr || !len || *len > kMaxMemTransfer || *addr > 0xFFFFFFFFULL)
				{
					errOut = "invalid addr or len";
					return false;
				}
				const uint32_t vaddr = static_cast<uint32_t>(*addr);
				const uint32_t n = static_cast<uint32_t>(*len);
				if (!memory_isAddressRangeAccessible(vaddr, n))
				{
					errOut = fmt::format("memory range 0x{:08x}+{} is not mapped", vaddr, n);
					return false;
				}
				const uint8_t* ptr = static_cast<const uint8_t*>(memory_getPointerFromVirtualOffsetAllowNull(vaddr));
				if (!ptr)
				{
					errOut = "unmapped address";
					return false;
				}
				unsigned char digest[SHA256_DIGEST_LENGTH]{};
				SHA256(ptr, n, digest);
				std::string hex;
				hex.reserve(SHA256_DIGEST_LENGTH * 2);
				for (unsigned char b : digest)
					hex += fmt::format("{:02x}", b);
				res["sha256"] = picojson::value(hex);
				res["len"] = picojson::value(static_cast<double>(n));
				return true;
			}

			if (cmd == "pad_set")
			{
				const int port = std::clamp(static_cast<int>(GetNumArg(args, "port", 0.0)), 0, 3);
				const bool gcMode = GetBoolArg(args, "gc", false);
				PadOverride ov{};
				ov.active = true;
				ov.gcMode = gcMode;
				ParsePadObject(args, gcMode, ov.pad, ov.gc);
				std::lock_guard lk(g_padMtx);
				g_padOverrides[port] = ov;
				res["port"] = picojson::value(static_cast<double>(port));
				return true;
			}

			if (cmd == "pad_clear")
			{
				std::lock_guard lk(g_padMtx);
				if (FindArg(args, "port"))
				{
					const int port = std::clamp(static_cast<int>(GetNumArg(args, "port", 0.0)), 0, 3);
					g_padOverrides[port] = {};
				}
				else
				{
					for (auto& ov : g_padOverrides)
						ov = {};
					g_padScript.clear();
				}
				res["cleared"] = picojson::value(true);
				return true;
			}

			if (cmd == "pad_script")
			{
				const int defaultPort = std::clamp(static_cast<int>(GetNumArg(args, "port", 0.0)), 0, 3);
				const bool defaultGc = GetBoolArg(args, "gc", false);
				const auto* stepsVal = FindArg(args, "steps");
				if (!stepsVal || !stepsVal->is<picojson::array>())
				{
					errOut = "pad_script requires 'steps' array";
					return false;
				}
				std::vector<ScriptStep> parsed;
				for (const auto& sv : stepsVal->get<picojson::array>())
				{
					if (!sv.is<picojson::object>())
						continue;
					const auto& so = sv.get<picojson::object>();
					ScriptStep st{};
					st.port = std::clamp(static_cast<int>(GetNumArg(so, "port", static_cast<double>(defaultPort))), 0, 3);
					st.gcMode = GetBoolArg(so, "gc", defaultGc);
					st.startFrame = static_cast<uint64_t>(std::max(0.0, GetNumArg(so, "start", GetNumArg(so, "frame", 0.0))));
					if (FindArg(so, "end"))
						st.endFrame = static_cast<uint64_t>(std::max<double>(static_cast<double>(st.startFrame), GetNumArg(so, "end", 0.0)));
					else
					{
						const uint64_t dur = static_cast<uint64_t>(std::max(1.0, GetNumArg(so, "duration", 1.0)));
						st.endFrame = st.startFrame + dur - 1;
					}
					ParsePadObject(so, st.gcMode, st.pad, st.gc);
					parsed.push_back(st);
				}
				{
					std::lock_guard lk(g_padMtx);
					g_padScript = std::move(parsed);
				}
				res["steps"] = picojson::value(static_cast<double>(g_padScript.size()));
				return true;
			}

			if (cmd == "pad_script_status")
			{
				std::lock_guard lk(g_padMtx);
				const uint64_t cur = Rollback::GetBootSwapCount();
				bool active = false;
				for (const auto& s : g_padScript)
				{
					if (cur <= s.endFrame)
					{
						active = true;
						break;
					}
				}
				res["active"] = picojson::value(active);
				res["steps"] = picojson::value(static_cast<double>(g_padScript.size()));
				res["frame"] = picojson::value(static_cast<double>(cur));
				return true;
			}

			if (cmd == "wait_frame")
			{
				const auto* fv = FindArg(args, "frame");
				const auto target = fv ? ParseU64(*fv) : std::nullopt;
				if (!target)
				{
					errOut = "wait_frame requires integer 'frame'";
					return false;
				}
				const uint64_t timeoutMs = static_cast<uint64_t>(std::max(100.0, GetNumArg(args, "timeout_ms", 30000.0)));
				const bool reached = Rollback::WaitForBootFrame(*target, timeoutMs);
				res["frame"] = picojson::value(static_cast<double>(Rollback::GetBootSwapCount()));
				res["reached"] = picojson::value(reached);
				if (!reached)
				{
					errOut = fmt::format("timed out waiting for frame {} (at {})", *target, Rollback::GetBootSwapCount());
					return false;
				}
				return true;
			}

			if (cmd == "pause")
			{
				Rollback::SetHarnessPaused(true);
				res["paused"] = picojson::value(true);
				res["frame"] = picojson::value(static_cast<double>(Rollback::GetBootSwapCount()));
				return true;
			}

			if (cmd == "resume")
			{
				Rollback::SetHarnessPaused(false);
				res["paused"] = picojson::value(false);
				res["frame"] = picojson::value(static_cast<double>(Rollback::GetBootSwapCount()));
				return true;
			}

			if (cmd == "frame_advance")
			{
				const uint64_t n = static_cast<uint64_t>(std::max(1.0, GetNumArg(args, "frames", 1.0)));
				const uint64_t target = Rollback::GetBootSwapCount() + n;
				Rollback::SetHarnessPaused(true);
				Rollback::RequestHarnessFrameAdvance(n);
				Rollback::WaitForBootFrame(target, 15000);
				res["frame"] = picojson::value(static_cast<double>(Rollback::GetBootSwapCount()));
				return true;
			}

			if (cmd == "screenshot")
			{
				const std::string path = GetStrArg(args, "path");
				if (path.empty())
				{
					errOut = "screenshot requires 'path'";
					return false;
				}
				if (!g_renderer)
				{
					errOut = "renderer not initialized";
					return false;
				}
				const bool includeOverlay = GetBoolArg(args, "include_overlay", false);
				const uint64_t timeoutMs = static_cast<uint64_t>(std::max(1000.0, GetNumArg(args, "timeout_ms", 10000.0)));
				struct ShotSync
				{
					std::mutex mtx;
					std::condition_variable cv;
					bool done = false;
					bool ok = false;
					int width = 0;
					int height = 0;
				};
				auto sync = std::make_shared<ShotSync>();
				g_renderer->RequestScreenshot([path, sync](const std::vector<uint8>& rgb, int w, int h, bool mainWindow) -> std::optional<std::string> {
					if (!mainWindow)
						return std::nullopt;
					const bool wrote = WriteRgbImageFile(path, rgb, w, h);
					{
						std::lock_guard lk(sync->mtx);
						sync->done = true;
						sync->ok = wrote;
						sync->width = w;
						sync->height = h;
					}
					sync->cv.notify_all();
					return std::nullopt;
				}, includeOverlay);
				std::unique_lock lk(sync->mtx);
				if (!sync->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return sync->done; }))
				{
					errOut = "screenshot timed out waiting for rendered frame";
					return false;
				}
				if (!sync->ok)
				{
					errOut = fmt::format("failed to write screenshot to '{}'", path);
					return false;
				}
				res["path"] = picojson::value(path);
				res["width"] = picojson::value(static_cast<double>(sync->width));
				res["height"] = picojson::value(static_cast<double>(sync->height));
				return true;
			}

			if (cmd == "online_status")
			{
				res = BrawlOnline::GetOnlineStatusJson();
				return true;
			}

			if (cmd == "mods_status")
			{
				res = BrawlOnline::GetModsStatusJson();
				return true;
			}

			if (cmd == "mods_request")
			{
				if (auto err = BrawlOnline::HandleModsRequest(args))
				{
					errOut = *err;
					return false;
				}
				res["ok"] = picojson::value(true);
				return true;
			}

			if (cmd == "netplay_host")
			{
				const uint16_t port = static_cast<uint16_t>(GetNumArg(args, "port", 7000.0));
				const std::string peerHost = GetStrArg(args, "peer_host", "127.0.0.1");
				const uint16_t peerPort = static_cast<uint16_t>(GetNumArg(args, "peer_port", 7001.0));
				const int delay = static_cast<int>(GetNumArg(args, "delay", 2.0));
				const bool gcMode = GetBoolArg(args, "gc", false);
				const uint64_t startFrame = static_cast<uint64_t>(std::max(0.0, GetNumArg(args, "start_frame", 0.0)));
				if (auto err = Rollback::HarnessNetplayHost(port, peerHost, peerPort, delay, gcMode, startFrame))
				{
					errOut = *err;
					return false;
				}
				Rollback::FillHarnessNetplayStatus(res);
				return true;
			}

			if (cmd == "netplay_join")
			{
				const uint16_t port = static_cast<uint16_t>(GetNumArg(args, "port", 7001.0));
				const std::string host = GetStrArg(args, "host", "127.0.0.1");
				const uint16_t peerPort = static_cast<uint16_t>(GetNumArg(args, "peer_port", 7000.0));
				const int slot = static_cast<int>(GetNumArg(args, "slot", 1.0));
				const int delay = static_cast<int>(GetNumArg(args, "delay", 2.0));
				const bool gcMode = GetBoolArg(args, "gc", false);
				const uint64_t startFrame = static_cast<uint64_t>(std::max(0.0, GetNumArg(args, "start_frame", 0.0)));
				if (auto err = Rollback::HarnessNetplayJoin(port, host, peerPort, slot, delay, gcMode, startFrame))
				{
					errOut = *err;
					return false;
				}
				Rollback::FillHarnessNetplayStatus(res);
				return true;
			}

			if (cmd == "netplay_start")
			{
				if (auto err = Rollback::HarnessNetplayStart())
				{
					errOut = *err;
					return false;
				}
				res["started"] = picojson::value(true);
				return true;
			}

			if (cmd == "netplay_status" || cmd == "machine_status")
			{
				Rollback::FillHarnessNetplayStatus(res);
				return true;
			}

			if (cmd == "netplay_leave")
			{
				Rollback::HarnessNetplayLeave();
				res["left"] = picojson::value(true);
				return true;
			}

			if (cmd == "rollback_timings")
			{
				Rollback::FillHarnessRollbackTimings(res);
				return true;
			}

			if (cmd == "smash4_status")
			{
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_launch_match")
			{
				Smash4Online::MatchSetup s{};
				s.stageId = static_cast<uint8_t>(GetNumArg(args, "stage_id", 1.0));
				s.stageForm = static_cast<uint8_t>(GetNumArg(args, "stage_form", 0.0));
				s.stockCount = static_cast<uint8_t>(GetNumArg(args, "stock_count", 2.0));
				s.timeMinutes = static_cast<uint8_t>(GetNumArg(args, "time_minutes", 6.0));
				s.saltyRunback = GetBoolArg(args, "salty_runback", false);
				s.autoSkipResults = GetBoolArg(args, "auto_skip_results", true);
				s.rankedMode = GetBoolArg(args, "ranked", false);
				s.startNetSession = GetBoolArg(args, "net", false);
				const std::string seedStr = GetStrArg(args, "seed", "");
				if (!seedStr.empty())
					s.matchSeed = std::strtoull(seedStr.c_str(), nullptr, 0);

				bool anyPlayer = false;
				if (auto it = args.find("players"); it != args.end() && it->second.is<picojson::array>())
				{
					const auto& arr = it->second.get<picojson::array>();
					for (size_t i = 0; i < arr.size() && i < 8; ++i)
					{
						if (!arr[i].is<picojson::object>())
							continue;
						const auto& po = arr[i].get<picojson::object>();
						auto& dst = s.players[i];
						dst.active = true;
						dst.isCpu = GetBoolArg(po, "is_cpu", false);
						dst.fighterId = static_cast<uint8_t>(GetNumArg(po, "fighter_id", static_cast<double>(i)));
						dst.costumeId = static_cast<uint8_t>(GetNumArg(po, "costume_id", 0.0));
						dst.padSlot = static_cast<int8_t>(GetNumArg(po, "pad_slot", dst.isCpu ? -1.0 : static_cast<double>(i)));
						dst.nametag = GetStrArg(po, "nametag", "");
						anyPlayer = true;
					}
				}
				if (!anyPlayer)
				{
					s.players[0] = { true, false, 0, 0, 0, 0, 0, "P1", false, {} };
					s.players[1] = { true, false, 1, 0, 0, 0, 1, "P2", false, {} };
				}
				if (!Smash4Online::RequestMatchLaunch(s))
				{
					errOut = "smash4_launch_match failed (gameplay rollback not eligible or BaseSnapshot not captured yet)";
					return false;
				}
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_return_css")
			{
				Smash4Online::RequestReturnToCss();
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_trigger_lras")
			{
				Smash4Online::TriggerLras();
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_inject_match_handover")
			{
				BrawlOnlineCore::MatchHandover ho{};
				ho.matchId = GetStrArg(args, "match_id", "e2e-match");
				const std::string modeStr = GetStrArg(args, "mode", "ranked");
				if (modeStr == "ranked") ho.mode = BrawlOnlineCore::SearchMode::Ranked;
				else if (modeStr == "unranked") ho.mode = BrawlOnlineCore::SearchMode::Unranked;
				else if (modeStr == "room" || modeStr == "teams") ho.mode = BrawlOnlineCore::SearchMode::Teams;
				else ho.mode = BrawlOnlineCore::SearchMode::Direct;
				ho.localSlot = std::clamp(static_cast<int>(GetNumArg(args, "local_slot", 0.0)), 0, 3);
				ho.isHost = (ho.localSlot == 0);
				ho.localPort = static_cast<uint16_t>(std::clamp(static_cast<int>(GetNumArg(args, "local_port", 29100.0)), 1, 65535));
				const bool skipStageStrike = GetBoolArg(args, "skip_stage_strike", false);
				const bool enableCharPick = GetBoolArg(args, "char_pick", false);
				const bool skipPingCheck = GetBoolArg(args, "skip_ping_check", false);

				if (auto it = args.find("starters"); it != args.end() && it->second.is<picojson::array>())
				{
					for (const auto& v : it->second.get<picojson::array>())
						if (v.is<double>()) ho.starters.push_back(static_cast<uint16_t>(v.get<double>()));
				}
				if (ho.starters.empty())
					ho.starters = { 1u, 2u, 20u, 29u, 30u };

				if (auto it = args.find("counterpicks"); it != args.end() && it->second.is<picojson::array>())
				{
					for (const auto& v : it->second.get<picojson::array>())
						if (v.is<double>()) ho.stages.push_back(static_cast<uint16_t>(v.get<double>()));
				}
				if (ho.stages.empty())
					ho.stages = ho.starters;

				if (auto it = args.find("players"); it != args.end() && it->second.is<picojson::array>())
				{
					for (const auto& pv : it->second.get<picojson::array>())
					{
						if (!pv.is<picojson::object>())
							continue;
						const auto& po = pv.get<picojson::object>();
						BrawlOnlineCore::MatchedPlayer mp{};
						mp.slot = std::clamp(static_cast<int>(GetNumArg(po, "slot", 0.0)), 0, 3);
						mp.isLocal = GetBoolArg(po, "is_local", mp.slot == ho.localSlot);
						mp.isBot = GetBoolArg(po, "is_bot", false);
						mp.endpointIp = GetStrArg(po, "host", "127.0.0.1");
						mp.endpointPort = static_cast<uint16_t>(std::clamp(static_cast<int>(GetNumArg(po, "port", 0.0)), 0, 65535));
						mp.endpointIp6 = GetStrArg(po, "host6", "");
						mp.endpointPort6 = static_cast<uint16_t>(std::clamp(static_cast<int>(GetNumArg(po, "port6", 0.0)), 0, 65535));
						mp.displayName = GetStrArg(po, "name", fmt::format("P{}", mp.slot + 1));
						mp.connectCode = GetStrArg(po, "code", fmt::format("E2E#{}", mp.slot + 1));
						ho.players.push_back(std::move(mp));
					}
				}
				if (ho.players.size() < 2)
				{
					errOut = "smash4_inject_match_handover requires at least 2 players";
					return false;
				}
				Smash4Online::InjectTestHandover(ho, skipStageStrike, enableCharPick, skipPingCheck);
				res["injected"] = picojson::value(true);
				res["match_id"] = picojson::value(ho.matchId);
				res["skip_stage_strike"] = picojson::value(skipStageStrike);
				res["char_pick"] = picojson::value(enableCharPick);
				res["skip_ping_check"] = picojson::value(skipPingCheck);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_mm_search")
			{
				const std::string modeStr = GetStrArg(args, "mode", "unranked");
				const std::string code = GetStrArg(args, "code", "");
				BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
				if (modeStr == "ranked") mode = BrawlOnlineCore::SearchMode::Ranked;
				else if (modeStr == "direct") mode = BrawlOnlineCore::SearchMode::Direct;
				else if (modeStr == "teams") mode = BrawlOnlineCore::SearchMode::Teams;
				else if (modeStr == "party") mode = BrawlOnlineCore::SearchMode::Party;
				else if (modeStr == "twos") mode = BrawlOnlineCore::SearchMode::Twos;
				if (!Smash4Online::StartMatchmaking(mode, code))
				{
					errOut = "smash4_mm_search failed (not logged in or brawl_online_core unavailable)";
					return false;
				}
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_mm_cancel")
			{
				Smash4Online::CancelMatchmaking();
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_mm_init")
			{
				Smash4Online::EnsureOnlineCoreInit();
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_create")
			{
				const bool isPublic = GetBoolArg(args, "public", true);
				const bool teams = GetBoolArg(args, "teams", false);
				res["ok_op"] = picojson::value(Smash4Online::RoomCreate(isPublic, teams));
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_join")
			{
				const std::string code = GetStrArg(args, "code", "");
				res["ok_op"] = picojson::value(Smash4Online::RoomJoin(code));
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_leave")
			{
				res["ok_op"] = picojson::value(Smash4Online::RoomLeave());
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_ready")
			{
				Smash4Online::RoomSetReady(GetBoolArg(args, "ready", true));
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_set_rules")
			{
				Smash4Online::RoomRulesConfig cfg{};
				cfg.style = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "style", 1.0)), 0, 2));
				cfg.stocks = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "stocks", 2.0)), 1, 99));
				cfg.timeMinutes = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "time_minutes", 6.0)), 0, 99));
				cfg.damageRatio = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "damage_ratio", 10.0)), 5, 20));
				cfg.teamAttack = GetBoolArg(args, "team_attack", true);
				cfg.pauseNormal = GetBoolArg(args, "pause_normal", false);
				cfg.scoreDisplay = GetBoolArg(args, "score_display", false);
				cfg.damageGauge = GetBoolArg(args, "damage_gauge", true);
				cfg.itemFrequency = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "item_frequency", 0.0)), 0, 5));
				cfg.hazards = GetBoolArg(args, "hazards", false);
				cfg.stockControl = GetBoolArg(args, "stock_control", false);
				cfg.bestOf = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "best_of", 3.0)), 1, 7));
				cfg.stageChoice = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "stage_choice", 0.0)), 0, 4));
				cfg.bans = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "bans", 1.0)), 0, 3));
				cfg.dsr = GetBoolArg(args, "dsr", false);
				cfg.alternateStages = GetBoolArg(args, "alternate_stages", false);
				Smash4Online::SetRoomRules(cfg);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_bar_click")
			{
				const int idx = std::clamp(static_cast<int>(GetNumArg(args, "idx", 0.0)), 0, 3);
				Smash4Online::TriggerRoomBarButton(idx);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_stage_toggle")
			{
				const uint16_t stageId = static_cast<uint16_t>(std::clamp(static_cast<int>(GetNumArg(args, "stage_id", 1.0)), 0, 65535));
				Smash4Online::ToggleStageSwitchEntry(stageId);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_stage_cursor")
			{
				const int idx = static_cast<int>(GetNumArg(args, "idx", 0.0));
				Smash4Online::SetStageSwitchCursor(idx);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_ruleset_select")
			{
				const int idx = static_cast<int>(GetNumArg(args, "idx", 0.0));
				Smash4Online::SelectRulesetByIndex(idx);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_set_action")
			{
				const bool resume = GetBoolArg(args, "resume", false);
				Smash4Online::TriggerRoomSetAction(resume);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_keypad_accept_suggestion")
			{
				Smash4Online::AcceptKeypadSuggestion();
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_keypad_cycle_suggestion")
			{
				const int delta = static_cast<int>(GetNumArg(args, "delta", 1.0));
				Smash4Online::CycleKeypadSuggestion(delta);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_rules_tab")
			{
				const int tab = static_cast<int>(GetNumArg(args, "tab", 0.0));
				Smash4Online::SetRoomRulesTab(tab);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_rules_cycle")
			{
				const int row = static_cast<int>(GetNumArg(args, "row", 0.0));
				const int delta = static_cast<int>(GetNumArg(args, "delta", 1.0));
				Smash4Online::CycleRoomRuleRow(row, delta);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_code_prompt_open")
			{
				const std::string kindStr = GetStrArg(args, "kind", "");
				Smash4Online::CodePromptKind kind = Smash4Online::CodePromptKind::None;
				if (kindStr == "with_friends") kind = Smash4Online::CodePromptKind::WithFriendsMenu;
				else if (kindStr == "direct") kind = Smash4Online::CodePromptKind::DirectConnectCode;
				else if (kindStr == "join_room") kind = Smash4Online::CodePromptKind::JoinRoomCode;
				else if (kindStr == "rules") kind = Smash4Online::CodePromptKind::RoomRulesModal;
				else if (kindStr == "ping") kind = Smash4Online::CodePromptKind::RankedPingPopup;
				else if (kindStr == "ruleset_code") kind = Smash4Online::CodePromptKind::RulesetCode;
				else
				{
					errOut = fmt::format("unknown code prompt kind '{}'", kindStr);
					return false;
				}
				Smash4Online::OpenCodePrompt(kind);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_slot")
			{
				const int slot = static_cast<int>(GetNumArg(args, "slot", 2));
				const bool open = GetBoolArg(args, "open", true);
				res["ok_op"] = picojson::value(Smash4Online::RoomSetSlot(slot, open));
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_visibility")
			{
				const int vis = static_cast<int>(GetNumArg(args, "visibility", 0));
				res["ok_op"] = picojson::value(Smash4Online::RoomSetVisibility(
					static_cast<BrawlOnlineCore::RoomVisibility>(std::clamp(vis, 0, 3))));
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_teams_mode")
			{
				const int mode = static_cast<int>(GetNumArg(args, "mode", 0));
				res["ok_op"] = picojson::value(Smash4Online::RoomSetTeamsMode(
					static_cast<BrawlOnlineCore::RoomTeamsMode>(std::clamp(mode, 0, 4))));
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_team_color")
			{
				const uint8_t team = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "team", 0)), 0, 2));
				res["ok_op"] = picojson::value(Smash4Online::RoomSetTeamColor(team));
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_room_sit_out")
			{
				const int slot = static_cast<int>(GetNumArg(args, "slot", 0));
				const bool sit = GetBoolArg(args, "sit_out", true);
				res["ok_op"] = picojson::value(Smash4Online::RoomSetSitOut(slot, sit));
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_with_friends_choose")
			{
				const int opt = static_cast<int>(GetNumArg(args, "option", 1));
				Smash4Online::ChooseWithFriendsOption(opt);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_code_prompt_submit")
			{
				Smash4Online::SubmitCodePrompt(GetStrArg(args, "code", ""));
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_code_prompt_cancel")
			{
				Smash4Online::CancelCodePrompt();
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_stage_begin")
			{
				const int localPort = static_cast<int>(GetNumArg(args, "local_port", 0));
				const bool enterSss = GetBoolArg(args, "enter_sss", true);
				std::vector<uint16_t> starters;
				std::vector<uint16_t> counterpicks;
				if (auto it = args.find("starters"); it != args.end() && it->second.is<picojson::array>())
				{
					for (const auto& v : it->second.get<picojson::array>())
						if (v.is<double>()) starters.push_back(static_cast<uint16_t>(v.get<double>()));
				}
				if (auto it = args.find("counterpicks"); it != args.end() && it->second.is<picojson::array>())
				{
					for (const auto& v : it->second.get<picojson::array>())
						if (v.is<double>()) counterpicks.push_back(static_cast<uint16_t>(v.get<double>()));
				}
				Smash4Online::StageSetupBegin(localPort, starters, counterpicks, enterSss);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_stage_act")
			{
				const uint8_t stageId = static_cast<uint8_t>(GetNumArg(args, "stage_id", 1));
				res["accepted"] = picojson::value(Smash4Online::StageSetupAct(stageId));
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_stage_end")
			{
				Smash4Online::StageSetupEnd();
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_quickchat_send")
			{
				const uint8_t group = static_cast<uint8_t>(GetNumArg(args, "group", 0));
				const uint8_t dir = static_cast<uint8_t>(GetNumArg(args, "dir", 0));
				std::string sentText;
				res["sent"] = picojson::value(Smash4Online::SendQuickChat(group, dir, sentText));
				res["text"] = picojson::value(sentText);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_spectate_abort")
			{
				Smash4Online::AbortSpectate();
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_mock_room_state")
			{
				BrawlOnlineCore::RoomSnapshot snap{};
				snap.inRoom = GetBoolArg(args, "in_room", true);
				snap.joining = GetBoolArg(args, "joining", false);
				snap.isHost = GetBoolArg(args, "is_host", true);
				snap.code = GetStrArg(args, "code", "KFQB");
				snap.visibility = static_cast<BrawlOnlineCore::RoomVisibility>(std::clamp(static_cast<int>(GetNumArg(args, "visibility", 0)), 0, 3));
				snap.teamsMode = static_cast<BrawlOnlineCore::RoomTeamsMode>(std::clamp(static_cast<int>(GetNumArg(args, "teams_mode", 0)), 0, 4));
				snap.isPublic = (snap.visibility == BrawlOnlineCore::RoomVisibility::Public);
				snap.friendsOnly = (snap.visibility == BrawlOnlineCore::RoomVisibility::Friends);
				snap.inviteOnly = (snap.visibility == BrawlOnlineCore::RoomVisibility::Invite);
				snap.teams = (snap.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa);
				snap.teamColors = (snap.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
				                   snap.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
				snap.randomTeams = (snap.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams ||
				                    snap.teamsMode == BrawlOnlineCore::RoomTeamsMode::RainbowRandom);
				snap.localSlot = static_cast<int>(GetNumArg(args, "local_slot", 0));
				snap.hostSlot = static_cast<int>(GetNumArg(args, "host_slot", 0));
				snap.gameNumber = static_cast<uint32_t>(std::max(1.0, GetNumArg(args, "game_number", 1.0)));
				snap.roomStatus = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "room_status", 0)), 0, 3));
				snap.statusText = GetStrArg(args, "status_text", "");
				snap.slots.resize(4);
				if (auto it = args.find("slots"); it != args.end() && it->second.is<picojson::array>())
				{
					const auto& arr = it->second.get<picojson::array>();
					for (size_t i = 0; i < arr.size() && i < 4; ++i)
					{
						if (!arr[i].is<picojson::object>())
							continue;
						const auto& so = arr[i].get<picojson::object>();
						auto& dst = snap.slots[i];
						dst.open = GetBoolArg(so, "open", true);
						dst.host = GetBoolArg(so, "host", i == static_cast<size_t>(snap.hostSlot));
						dst.occupied = GetBoolArg(so, "occupied", false);
						dst.ready = GetBoolArg(so, "ready", false);
						dst.sittingOut = GetBoolArg(so, "sitting_out", false);
						dst.watching = GetBoolArg(so, "watching", false);
						dst.inGame = GetBoolArg(so, "in_game", false);
						dst.team = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(so, "team", 0)), 0, 2));
						dst.fighterId = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(so, "fighter_id", 255)), 0, 255));
						dst.costumeId = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(so, "costume_id", 0)), 0, 15));
						dst.wins = static_cast<uint16_t>(std::max(0.0, GetNumArg(so, "wins", 0.0)));
						dst.name = GetStrArg(so, "name", "");
						dst.code = GetStrArg(so, "code", "");
					}
				}
				Smash4Online::SetMockRoomState(snap);
				res["mock_room_active"] = picojson::value(true);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_clear_mock_room")
			{
				Smash4Online::ClearMockRoomState();
				res["mock_room_active"] = picojson::value(false);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_set_input_delay")
			{
				const int delay = std::clamp(static_cast<int>(GetNumArg(args, "delay", 2.0)), 0, 9);
				Smash4Online::SetLocalInputDelay(delay);
				res["input_delay"] = picojson::value(static_cast<double>(Rollback::GetEffectiveInputDelay()));
				return true;
			}

			if (cmd == "smash4_set_test_keyconfig")
			{
				const bool enabled = GetBoolArg(args, "enabled", true);
				std::array<uint8_t, 60> kc{};
				if (auto it = args.find("bytes"); it != args.end() && it->second.is<picojson::array>())
				{
					const auto& arr = it->second.get<picojson::array>();
					for (size_t i = 0; i < arr.size() && i < kc.size(); ++i)
						if (arr[i].is<double>())
							kc[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(arr[i].get<double>()), 0, 255));
				}
				else
				{
					const uint32_t seed = static_cast<uint32_t>(std::max(1.0, GetNumArg(args, "seed", 1.0)));
					for (size_t i = 0; i < kc.size(); ++i)
						kc[i] = static_cast<uint8_t>((seed * 31u + static_cast<uint32_t>(i) * 17u) & 0xFFu);
				}
				Smash4Online::SetTestKeyConfig(enabled, kc);
				res["enabled"] = picojson::value(enabled);
				Smash4Online::FillHarnessStatusJson(res);
				return true;
			}

			if (cmd == "smash4_set_ping_threshold_ms")
			{
				const uint32_t ms = static_cast<uint32_t>(std::max(0.0, GetNumArg(args, "ms", 180.0)));
				Smash4Online::SetPingCheckThresholdMs(ms);
				res["threshold_ms"] = picojson::value(static_cast<double>(ms));
				return true;
			}

			if (cmd == "smash4_trigger_test_desync")
			{
				const bool enabled = GetBoolArg(args, "enabled", true);
				Smash4Online::TriggerTestDesync(enabled);
				res["triggered"] = picojson::value(enabled);
				return true;
			}

			if (cmd == "smash4_chat_send")
			{
				const std::string text = GetStrArg(args, "text", "");
				const bool ok = Smash4Online::SendChatText(text);
				res["sent"] = picojson::value(ok);
				return true;
			}

			if (cmd == "smash4_play_replay")
			{
				const std::string path = GetStrArg(args, "path", "");
				std::string err;
				if (!Smash4Online::StartReplayPlayback(path, err))
				{
					errOut = err.empty() ? "smash4_play_replay failed" : err;
					return false;
				}
				res["started"] = picojson::value(true);
				res["path"] = picojson::value(path);
				return true;
			}

			if (cmd == "log_mark")
			{
				const std::string label = GetStrArg(args, "label", "");
				cemuLog_log(LogType::Force, "[HarnessMark] {}", label);
				res["marked"] = picojson::value(label);
				return true;
			}

			if (cmd == "stop_game" || cmd == "quit")
			{
				g_quitAfterReply.store(true, std::memory_order_release);
				res["quitting"] = picojson::value(true);
				return true;
			}

			errOut = fmt::format("unknown command '{}'", cmd);
			return false;
		}

		void HandleClient(SOCKET client)
		{
			g_clientSock.store(static_cast<intptr_t>(client), std::memory_order_release);
			int one = 1;
			::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
			std::string buffer;
			char tmp[4096];

			while (g_running.load(std::memory_order_acquire))
			{
				const int n = static_cast<int>(::recv(client, tmp, sizeof(tmp), 0));
				if (n <= 0)
					break;
				buffer.append(tmp, static_cast<size_t>(n));
				size_t nl = 0;
				while ((nl = buffer.find('\n')) != std::string::npos)
				{
					std::string line = buffer.substr(0, nl);
					buffer.erase(0, nl + 1);
					if (!line.empty() && line.back() == '\r')
						line.pop_back();
					if (line.empty())
						continue;

					picojson::value reqVal;
					picojson::object reply;
					const std::string parseErr = picojson::parse(reqVal, line);
					if (!parseErr.empty() || !reqVal.is<picojson::object>())
					{
						reply["id"] = picojson::value();
						reply["ok"] = picojson::value(false);
						reply["error"] = picojson::value("invalid JSON request: " + parseErr);
					}
					else
					{
						const auto& req = reqVal.get<picojson::object>();
						auto idIt = req.find("id");
						reply["id"] = (idIt != req.end()) ? idIt->second : picojson::value();
						const std::string cmd = GetStrArg(req, "cmd");
						picojson::object args;
						if (auto ait = req.find("args"); ait != req.end() && ait->second.is<picojson::object>())
							args = ait->second.get<picojson::object>();

						picojson::object result;
						std::string err;
						if (DispatchCommand(cmd, args, result, err))
						{
							reply["ok"] = picojson::value(true);
							reply["result"] = picojson::value(result);
						}
						else
						{
							reply["ok"] = picojson::value(false);
							reply["error"] = picojson::value(err);
						}
					}

					std::string outLine = picojson::value(reply).serialize();
					outLine.push_back('\n');
					if (!SendAll(client, outLine))
						break;

					if (g_quitAfterReply.load(std::memory_order_acquire))
					{
						::closesocket(client);
						Rollback::ShutdownAll();
						std::_Exit(0);
					}
				}
			}
			g_clientSock.store(-1, std::memory_order_release);
			::closesocket(client);
		}

		void ServerThreadMain(uint16_t port)
		{
#if defined(_WIN32)
			WSADATA wsa{};
			::WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
			SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (ls == INVALID_SOCKET)
			{
				cemuLog_log(LogType::Force, "[RollbackHarness] socket() failed");
				return;
			}
			int reuse = 1;
			::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_port = htons(port);
			::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
			if (::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
			    ::listen(ls, 4) == SOCKET_ERROR)
			{
				cemuLog_log(LogType::Force, "[RollbackHarness] bind/listen failed on 127.0.0.1:{}", port);
				::closesocket(ls);
				return;
			}
			g_listenSock = static_cast<intptr_t>(ls);
			cemuLog_log(LogType::Force, "[RollbackHarness] Listening on 127.0.0.1:{} (BrawlOnline v1 JSON protocol)", port);

			while (g_running.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(ls, &rfds);
				timeval tv{};
				tv.tv_sec = 0;
				tv.tv_usec = 200'000;
				const int ready = ::select(static_cast<int>(ls) + 1, &rfds, nullptr, nullptr, &tv);
				if (ready <= 0)
					continue;
				sockaddr_in caddr{};
				socklen_t clen = sizeof(caddr);
				SOCKET client = ::accept(ls, reinterpret_cast<sockaddr*>(&caddr), &clen);
				if (client == INVALID_SOCKET)
					continue;
				HandleClient(client);
			}

			::closesocket(ls);
			g_listenSock = -1;
		}
	}

	void Start()
	{
		std::lock_guard lk(g_lifecycleMtx);
		if (g_running.load(std::memory_order_acquire))
			return;
		const auto port = LaunchSettings::GetHarnessPort();
		if (!port.has_value() || *port == 0)
			return;
		g_running.store(true, std::memory_order_release);
		g_serverThread = std::thread(ServerThreadMain, *port);
	}

	void Shutdown()
	{
		std::lock_guard lk(g_lifecycleMtx);
		if (!g_running.exchange(false, std::memory_order_acq_rel))
			return;
		const intptr_t cs = g_clientSock.load(std::memory_order_acquire);
		if (cs != -1)
		{
#if defined(_WIN32)
			::shutdown(static_cast<SOCKET>(cs), SD_BOTH);
#else
			::shutdown(static_cast<SOCKET>(cs), SHUT_RDWR);
#endif
		}
		if (g_listenSock != -1)
		{
			::closesocket(static_cast<SOCKET>(g_listenSock));
			g_listenSock = -1;
		}
		if (g_serverThread.joinable())
		{
			if (g_serverThread.get_id() == std::this_thread::get_id())
				g_serverThread.detach();
			else
				g_serverThread.join();
		}
	}

	bool IsRunning()
	{
		return g_running.load(std::memory_order_acquire);
	}

	bool TryGetInjectedPad(int32_t port, uint64_t frameIndex, Rollback::PadInput& out)
	{
		if (port < 0 || port >= 4)
			return false;
		std::lock_guard lk(g_padMtx);
		for (const auto& st : g_padScript)
		{
			if (st.port == port && frameIndex >= st.startFrame && frameIndex <= st.endFrame)
			{
				out = st.pad;
				return true;
			}
		}
		if (g_padOverrides[port].active)
		{
			out = g_padOverrides[port].pad;
			return true;
		}
		return false;
	}

	bool TryGetInjectedGCPad(int32_t port, uint64_t frameIndex, GameCube::PadStatus& out)
	{
		if (port < 0 || port >= 4)
			return false;
		std::lock_guard lk(g_padMtx);
		for (const auto& st : g_padScript)
		{
			if (st.port == port && st.gcMode && frameIndex >= st.startFrame && frameIndex <= st.endFrame)
			{
				out = st.gc;
				return true;
			}
		}
		if (g_padOverrides[port].active && g_padOverrides[port].gcMode)
		{
			out = g_padOverrides[port].gc;
			return true;
		}
		return false;
	}

	void NotifyFramePresented()
	{
	}
}
