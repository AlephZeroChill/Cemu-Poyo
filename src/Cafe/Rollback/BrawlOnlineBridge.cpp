#include "Cafe/Rollback/BrawlOnlineBridge.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/OS/libs/gx2/GX2_Event.h"
#include "Cafe/CafeSystem.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"

#include <enet/enet.h>
#include <fmt/format.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace Rollback
{
	// Callbacks into the active RollbackNet instance (implemented in Rollback.cpp / RollbackNet.cpp).
	void NotifyBrawlOnlineRoomMembers(int localSlot, const std::vector<BrawlOnline::RoomMember>& members,
	                                  const std::string& mmHost, uint16_t mmPort, const std::string& token, bool probed);
	void NotifyBrawlOnlineInputDelay(int delay);
	void NotifyBrawlOnlineController(const std::string& controller);
	void NotifyBrawlOnlineRoomLeft();
	std::string GetBrawlOnlineProbeState();
}

namespace BrawlOnline
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		constexpr int kMmChannels = 3;
		constexpr size_t kBuildHashLen = 64;
		constexpr size_t kMaxMessageBytes = 16 * 1024;
		constexpr size_t kMaxRequestFileBytes = 8192;
		constexpr auto kConnectTimeout = std::chrono::seconds(5);
		constexpr auto kHelloTimeout = std::chrono::seconds(5);
		constexpr auto kLeaveWait = std::chrono::seconds(3);
		constexpr auto kFilePollInterval = std::chrono::milliseconds(250);
		constexpr auto kUserPollInterval = std::chrono::milliseconds(500);
		constexpr auto kStatusHeartbeat = std::chrono::seconds(5);

		enum class ConnState
		{
			Down,
			Connecting,
			Hello,
			Online,
		};

		const char* ConnStateName(ConnState c)
		{
			switch (c)
			{
			case ConnState::Down: return "down";
			case ConnState::Connecting: return "connecting";
			case ConnState::Hello: return "hello";
			case ConnState::Online: return "online";
			}
			return "down";
		}

		struct RoomView
		{
			std::string code;
			bool isPublic = false;
			std::string buildHash;
			std::string buildName;
			int host = 0; // 1..4
			int you = 0;  // 1..4
			std::string token;
			std::array<bool, 4> open{};
			std::array<std::optional<RoomMember>, 4> slots{};
		};

		struct BridgeState
		{
			std::mutex mtx;

			// User state from <OnlineDir>/user.json
			UserInfo user;
			fs::file_time_type userMtime{};
			bool hasUserMtime = false;

			// Configured room from --mods-room / PPR_MODS_ROOM
			ModsRoomConfig cfg;
			bool enetInitialized = false;

			// ENet mm connection state
			ConnState conn = ConnState::Down;
			std::string connError;
			bool connHold = false;
			uint64_t connects = 0;
			uint64_t hellos = 0;
			uint64_t drops = 0;
			uint64_t sent = 0;
			uint64_t received = 0;

			// Room state
			uint64_t sentOnConn = 0;
			std::string roomCode;
			int roomSlot = 0;
			bool rejoining = false;
			bool leaving = false;
			bool done = false;
			bool everIn = false;
			bool quitAfterWrite = false;
			Clock::time_point leaveAt{};
			std::optional<RoomView> view;
			std::string error;
			uint64_t states = 0;
			std::deque<std::string> outbox;
			std::deque<std::string> logLines;

			// Launcher handoff state
			picojson::value lastRequest;
			std::string lastDelayReqId;
			std::string lastWrittenKey;
			Clock::time_point lastWrittenAt{};

			// Session telemetry & HUD snapshot pushed from RollbackNet
			picojson::object sessionJson;
			HudSnapshot hud;
		};

		BridgeState g_s;
		std::atomic<bool> g_running{ false };
		std::atomic<bool> g_quitRequested{ false };
		std::thread g_thread;
		std::mutex g_lifecycleMtx;

		void PushLogLocked(std::string line)
		{
			cemuLog_log(LogType::Force, "[BrawlOnline] {}", line);
			if (g_s.logLines.size() >= 64)
				g_s.logLines.pop_front();
			g_s.logLines.push_back(std::move(line));
		}

		bool ReadWholeFile(const fs::path& p, size_t maxBytes, std::string& out)
		{
			std::error_code ec;
			if (!fs::exists(p, ec))
				return false;
			const auto sz = fs::file_size(p, ec);
			if (ec || sz > maxBytes)
				return false;
			std::ifstream ifs(p, std::ios::binary);
			if (!ifs)
				return false;
			std::ostringstream oss;
			oss << ifs.rdbuf();
			out = oss.str();
			return true;
		}

		bool WriteFileAtomic(const fs::path& target, const std::string& content)
		{
			std::error_code ec;
			if (target.has_parent_path())
				fs::create_directories(target.parent_path(), ec);
			fs::path tmp = target;
			tmp += ".tmp";
			{
				std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
				if (!ofs)
					return false;
				ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
				ofs.flush();
				if (!ofs.good())
					return false;
			}
			fs::rename(tmp, target, ec);
			if (ec)
			{
				// Windows fallback when destination exists
				std::error_code ec2;
				fs::remove(target, ec2);
				fs::rename(tmp, target, ec);
			}
			return !ec;
		}

		std::string IsoUtcNow()
		{
			const std::time_t t = std::time(nullptr);
			std::tm tm{};
#ifdef _WIN32
			gmtime_s(&tm, &t);
#else
			gmtime_r(&t, &tm);
#endif
			return fmt::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z",
				tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
				tm.tm_hour, tm.tm_min, tm.tm_sec);
		}

		int GetProcessPid()
		{
#ifdef _WIN32
			return _getpid();
#else
			return static_cast<int>(getpid());
#endif
		}

		std::string JsonStr(const picojson::object& o, const char* key, size_t maxLen = 256)
		{
			auto it = o.find(key);
			if (it == o.end() || !it->second.is<std::string>())
				return {};
			const std::string& v = it->second.get<std::string>();
			return v.size() > maxLen ? v.substr(0, maxLen) : v;
		}

		double JsonNum(const picojson::object& o, const char* key, double def = 0.0)
		{
			auto it = o.find(key);
			return (it != o.end() && it->second.is<double>()) ? it->second.get<double>() : def;
		}

		bool JsonBool(const picojson::object& o, const char* key, bool def = false)
		{
			auto it = o.find(key);
			return (it != o.end() && it->second.is<bool>()) ? it->second.get<bool>() : def;
		}

		const picojson::object* JsonObj(const picojson::object& o, const char* key)
		{
			auto it = o.find(key);
			return (it != o.end() && it->second.is<picojson::object>()) ? &it->second.get<picojson::object>() : nullptr;
		}

		bool ValidHexHash(const std::string& h, size_t len)
		{
			if (h.size() != len)
				return false;
			for (char c : h)
			{
				if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
					return false;
			}
			return true;
		}

		bool ParseEndpointObj(const picojson::object& o, const char* key, std::string& hostOut, uint16_t& portOut)
		{
			const picojson::object* ep = JsonObj(o, key);
			if (!ep)
				return false;
			std::string h = JsonStr(*ep, "host", 64);
			double p = JsonNum(*ep, "port", 0.0);
			if (h.empty() || p < 1.0 || p > 65535.0)
				return false;
			hostOut = std::move(h);
			portOut = static_cast<uint16_t>(p);
			return true;
		}

		std::optional<RoomView> ParseModsState(const picojson::object& o)
		{
			RoomView v;
			v.code = JsonStr(o, "code", 16);
			v.isPublic = JsonBool(o, "public", false);
			if (const picojson::object* b = JsonObj(o, "build"))
			{
				v.buildHash = JsonStr(*b, "hash", kBuildHashLen);
				v.buildName = JsonStr(*b, "name", 64);
			}
			v.host = static_cast<int>(JsonNum(o, "host", 0));
			v.you = static_cast<int>(JsonNum(o, "you", 0));
			v.token = JsonStr(o, "token", 128);
			if (v.code.empty() || v.you < 1 || v.you > 4 || v.host < 1 || v.host > 4)
				return std::nullopt;
			auto sl = o.find("slots");
			if (sl == o.end() || !sl->second.is<picojson::array>())
				return std::nullopt;
			for (const auto& entry : sl->second.get<picojson::array>())
			{
				if (!entry.is<picojson::object>())
					continue;
				const auto& so = entry.get<picojson::object>();
				const int slot = static_cast<int>(JsonNum(so, "slot", 0));
				if (slot < 1 || slot > 4)
					continue;
				v.open[slot - 1] = JsonBool(so, "open", false);
				const picojson::object* po = JsonObj(so, "player");
				if (!po)
					continue;
				RoomMember m;
				m.slot = slot - 1;
				m.displayName = JsonStr(*po, "displayName", 64);
				m.connectCode = JsonStr(*po, "connectCode", 16);
				m.controller = JsonStr(*po, "controller", 16);
				ParseEndpointObj(*po, "endpoint", m.host, m.port);
				ParseEndpointObj(*po, "lan", m.lanHost, m.lanPort);
				ParseEndpointObj(*po, "endpoint6", m.host6, m.port6);
				v.slots[slot - 1] = std::move(m);
			}
			if (!v.slots[v.you - 1].has_value())
				return std::nullopt;
			return v;
		}

		picojson::object BuildRoomJsonForFile(const RoomView& v)
		{
			picojson::object r;
			r["code"] = picojson::value(v.code);
			r["public"] = picojson::value(v.isPublic);
			picojson::object build;
			build["hash"] = picojson::value(v.buildHash);
			build["name"] = picojson::value(v.buildName);
			r["build"] = picojson::value(build);
			r["host"] = picojson::value(static_cast<double>(v.host));
			r["you"] = picojson::value(static_cast<double>(v.you));
			picojson::array slots;
			for (int i = 0; i < 4; ++i)
			{
				picojson::object so;
				so["slot"] = picojson::value(static_cast<double>(i + 1));
				so["open"] = picojson::value(v.open[i]);
				if (const auto& m = v.slots[i])
				{
					picojson::object p;
					p["displayName"] = picojson::value(m->displayName);
					p["connectCode"] = picojson::value(m->connectCode);
					p["controller"] = picojson::value(m->controller);
					p["connected"] = picojson::value(!m->host.empty());
					so["player"] = picojson::value(p);
				}
				slots.emplace_back(so);
			}
			r["slots"] = picojson::value(slots);
			return r;
		}

		std::string BuildHelloJson(const UserInfo& u)
		{
			picojson::object user;
			user["uid"] = picojson::value(u.uid);
			user["playKey"] = picojson::value(u.playKey);
			picojson::object o;
			o["type"] = picojson::value("hello");
			o["user"] = picojson::value(user);
			o["appVersion"] = picojson::value(std::string(kAppVersion));
			o["platform"] = picojson::value(std::string(kAppPlatform));
			o["gameAlive"] = picojson::value(true);
			return picojson::value(o).serialize();
		}

		std::string BuildCreateJsonLocked()
		{
			picojson::object build;
			build["hash"] = picojson::value(g_s.cfg.buildHash);
			build["name"] = picojson::value(g_s.cfg.buildName);
			picojson::object m;
			m["type"] = picojson::value("mods-create");
			m["build"] = picojson::value(build);
			m["public"] = picojson::value(g_s.cfg.isPublic);
			m["controller"] = picojson::value(g_s.cfg.controller);
			return picojson::value(m).serialize();
		}

		std::string BuildJoinJsonLocked(const std::string& code, int slot)
		{
			picojson::object build;
			build["hash"] = picojson::value(g_s.cfg.buildHash);
			picojson::object m;
			m["type"] = picojson::value("mods-join");
			m["code"] = picojson::value(code);
			m["build"] = picojson::value(build);
			m["controller"] = picojson::value(g_s.cfg.controller);
			if (slot > 0)
				m["slot"] = picojson::value(static_cast<double>(slot));
			return picojson::value(m).serialize();
		}

		void PollUserJson()
		{
			const fs::path path = GetOnlineDir() / "user.json";
			std::error_code ec;
			if (!fs::exists(path, ec))
				return;
			const auto mtime = fs::last_write_time(path, ec);
			{
				std::lock_guard lk(g_s.mtx);
				if (g_s.hasUserMtime && !ec && mtime == g_s.userMtime && g_s.user.loggedIn)
					return;
			}
			std::string content;
			if (!ReadWholeFile(path, 65536, content))
				return;
			picojson::value root;
			if (!picojson::parse(root, content).empty() || !root.is<picojson::object>())
				return;
			const auto& o = root.get<picojson::object>();
			UserInfo info;
			info.uid = JsonStr(o, "uid", 128);
			info.playKey = JsonStr(o, "playKey", 256);
			info.displayName = JsonStr(o, "displayName", 64);
			info.connectCode = JsonStr(o, "connectCode", 32);
			info.latestVersion = JsonStr(o, "latestVersion", 32);
			info.loggedIn = !info.uid.empty() && !info.playKey.empty();
			if (!info.loggedIn)
				return;

			std::lock_guard lk(g_s.mtx);
			const bool changed = (g_s.user.uid != info.uid || g_s.user.connectCode != info.connectCode);
			g_s.user = std::move(info);
			if (!ec)
			{
				g_s.userMtime = mtime;
				g_s.hasUserMtime = true;
			}
			if (changed)
				PushLogLocked(fmt::format("Logged in as {} ({})", g_s.user.displayName, g_s.user.connectCode));
		}

		void PollLauncherFiles()
		{
			const fs::path dir = GetOnlineDir();
			std::error_code ec;

			// 1. Live input-delay handoff (<OnlineDir>/input-delay.json)
			const fs::path delayPath = dir / "input-delay.json";
			if (fs::exists(delayPath, ec))
			{
				std::string text;
				const bool ok = ReadWholeFile(delayPath, kMaxRequestFileBytes, text);
				fs::remove(delayPath, ec);
				picojson::value v;
				if (ok && picojson::parse(v, text).empty() && v.is<picojson::object>())
				{
					const auto& o = v.get<picojson::object>();
					const std::string id = JsonStr(o, "id", 100);
					const int delay = static_cast<int>(JsonNum(o, "delay", -1));
					if (delay >= 0 && delay <= 9)
					{
						{
							std::lock_guard lk(g_s.mtx);
							if (id.empty() || id != g_s.lastDelayReqId)
							{
								g_s.lastDelayReqId = id;
								g_s.cfg.delay = delay;
								PushLogLocked(fmt::format("Launcher set input delay to {}f", delay));
							}
						}
						Rollback::NotifyBrawlOnlineInputDelay(delay);
					}
				}
			}

			// 2. Room commands (<OnlineDir>/mods-request.json)
			bool active = false;
			{
				std::lock_guard lk(g_s.mtx);
				active = g_s.cfg.active;
			}
			if (!active)
				return;

			const fs::path reqPath = dir / "mods-request.json";
			if (fs::exists(reqPath, ec))
			{
				std::string text;
				const bool ok = ReadWholeFile(reqPath, kMaxRequestFileBytes, text);
				fs::remove(reqPath, ec);
				picojson::value v;
				picojson::object answer;
				if (ok && picojson::parse(v, text).empty() && v.is<picojson::object>())
				{
					const auto& o = v.get<picojson::object>();
					const std::string id = JsonStr(o, "id", 100);
					answer["id"] = picojson::value(id);
					if (JsonNum(o, "version", 0) != 1.0 || id.empty())
					{
						answer["result"] = picojson::value("failed");
						answer["error"] = picojson::value("not version 1 with an id");
					}
					else if (auto err = HandleModsRequest(o))
					{
						answer["result"] = picojson::value("failed");
						answer["error"] = picojson::value(*err);
					}
					else
					{
						answer["result"] = picojson::value("ok");
					}
				}
				else
				{
					answer["result"] = picojson::value("failed");
					answer["error"] = picojson::value("not a JSON object");
				}
				std::lock_guard lk(g_s.mtx);
				g_s.lastRequest = picojson::value(answer);
			}

			// 3. Leave timeout guard
			bool leaveTimeout = false;
			{
				std::lock_guard lk(g_s.mtx);
				if (g_s.leaving && !g_s.done && (Clock::now() - g_s.leaveAt) > kLeaveWait)
				{
					PushLogLocked("No answer to mods-leave; closing room cleanly");
					g_s.view.reset();
					g_s.roomCode.clear();
					g_s.done = true;
					g_s.quitAfterWrite = true;
					leaveTimeout = true;
				}
			}
			if (leaveTimeout)
				Rollback::NotifyBrawlOnlineRoomLeft();

			// 4. Write <OnlineDir>/mods-room.json on state change or every 5s heartbeat
			picojson::object out;
			bool shouldWrite = false;
			{
				std::lock_guard lk(g_s.mtx);
				out["version"] = picojson::value(1.0);
				out["kind"] = picojson::value(g_s.cfg.isHost ? "host" : "join");
				out["state"] = picojson::value(g_s.done ? "left" : g_s.view.has_value() ? "in" : "joining");
				out["error"] = picojson::value(g_s.error);
				out["room"] = g_s.view.has_value() ? picojson::value(BuildRoomJsonForFile(*g_s.view)) : picojson::value();
				out["session"] = picojson::value(g_s.sessionJson);

				picojson::object input;
				input["controller"] = picojson::value(g_s.cfg.controller);
				input["index"] = picojson::value(static_cast<double>(g_s.cfg.localPad + 1));
				input["device"] = picojson::value(g_s.cfg.controller == "gc" ? "WUP-028 / GameCube" : "Wii U GamePad");
				input["plugged"] = picojson::value(true);
				input["real"] = picojson::value(g_s.cfg.controller == "gc");
				out["input"] = picojson::value(input);

				out["lastRequest"] = g_s.lastRequest;
				out["pid"] = picojson::value(static_cast<double>(GetProcessPid()));

				picojson::object keyed = out;
				picojson::object ks = g_s.sessionJson;
				ks.erase("frame");
				keyed["session"] = picojson::value(ks);
				const std::string key = picojson::value(keyed).serialize();
				const auto now = Clock::now();
				if (key != g_s.lastWrittenKey || (now - g_s.lastWrittenAt) >= kStatusHeartbeat)
				{
					g_s.lastWrittenKey = key;
					g_s.lastWrittenAt = now;
					shouldWrite = true;
				}
				else if (std::exchange(g_s.quitAfterWrite, false))
				{
					g_quitRequested.store(true, std::memory_order_release);
				}
			}

			if (shouldWrite)
			{
				out["updatedAt"] = picojson::value(IsoUtcNow());
				WriteFileAtomic(dir / "mods-room.json", picojson::value(out).serialize(true));
				std::lock_guard lk(g_s.mtx);
				if (std::exchange(g_s.quitAfterWrite, false))
					g_quitRequested.store(true, std::memory_order_release);
			}
		}

		void HandleServerJson(const std::string& text)
		{
			if (text.size() > kMaxMessageBytes)
				return;
			picojson::value v;
			if (!picojson::parse(v, text).empty() || !v.is<picojson::object>())
				return;
			const auto& o = v.get<picojson::object>();
			const std::string type = JsonStr(o, "type", 32);

			if (type == "hello-resp")
			{
				std::lock_guard lk(g_s.mtx);
				g_s.conn = ConnState::Online;
				g_s.connError.clear();
				g_s.hellos++;
				PushLogLocked("Connected to BrawlOnline mm server (hello-resp)");
				return;
			}
			if (type == "error")
			{
				const std::string err = JsonStr(o, "error", 200);
				bool stop = false;
				{
					std::lock_guard lk(g_s.mtx);
					g_s.connError = err;
					PushLogLocked(fmt::format("Server error: {}", err));
					if (err == "Signed in from another game." || err == "This account is banned.")
					{
						g_s.connHold = true;
						g_s.error = err;
						g_s.view.reset();
						g_s.roomCode.clear();
						g_s.done = true;
						g_s.quitAfterWrite = !g_s.everIn;
						stop = true;
					}
				}
				if (stop)
					Rollback::NotifyBrawlOnlineRoomLeft();
				return;
			}
			if (type == "mods-state")
			{
				auto view = ParseModsState(o);
				if (!view)
				{
					std::lock_guard lk(g_s.mtx);
					PushLogLocked("Received malformed mods-state");
					return;
				}
				std::vector<RoomMember> members;
				bool probed = false;
				for (int i = 0; i < 4; ++i)
				{
					if (const auto& m = view->slots[i])
					{
						members.push_back(*m);
						if (i == view->you - 1)
							probed = !m->host.empty();
					}
				}
				{
					std::lock_guard lk(g_s.mtx);
					if (!g_s.view || g_s.view->code != view->code || g_s.view->you != view->you)
					{
						PushLogLocked(fmt::format("In room {} (slot {}, host slot {}, members={})",
							view->code, view->you, view->host, members.size()));
					}
					g_s.view = view;
					g_s.everIn = true;
					g_s.roomCode = view->code;
					g_s.roomSlot = view->you;
					g_s.rejoining = false;
					g_s.error.clear();
					g_s.states++;
				}
				Rollback::NotifyBrawlOnlineRoomMembers(
					view->you - 1, members, GetMatchmakingHost(), GetMatchmakingPort(), view->token, probed);
				return;
			}
			if (type == "mods-left")
			{
				{
					std::lock_guard lk(g_s.mtx);
					PushLogLocked(g_s.leaving ? "Left the room" : "Removed from the room");
					if (!g_s.leaving)
					{
						const std::string why = JsonStr(o, "reason", 200);
						g_s.error = why.empty() ? "You were removed from the room." : why;
					}
					g_s.view.reset();
					g_s.roomCode.clear();
					g_s.done = true;
					g_s.quitAfterWrite = true;
				}
				Rollback::NotifyBrawlOnlineRoomLeft();
				return;
			}
			if (type == "mods-error")
			{
				const std::string op = JsonStr(o, "op", 32);
				const std::string why = JsonStr(o, "error", 200);
				bool stop = false;
				{
					std::lock_guard lk(g_s.mtx);
					PushLogLocked(fmt::format("mods-error ({}): {}", op, why));
					g_s.error = why;
					if ((op == "mods-create" || op == "mods-join") && !g_s.view)
					{
						g_s.done = true;
						if (!g_s.everIn)
						{
							g_s.quitAfterWrite = true;
							stop = true;
						}
					}
				}
				if (stop)
					Rollback::NotifyBrawlOnlineRoomLeft();
			}
		}

		void WorkerThreadMain()
		{
			ENetHost* host = nullptr;
			ENetPeer* peer = nullptr;
			Clock::time_point stateSince{};
			Clock::time_point nextConnectAt{};
			Clock::time_point lastUserPoll{};
			Clock::time_point lastFilePoll{};
			int backoffSec = 1;

			auto closeConn = [&](bool polite) {
				if (peer)
				{
					if (polite)
					{
						enet_peer_disconnect(peer, 0);
						if (host)
							enet_host_flush(host);
					}
					else
					{
						enet_peer_reset(peer);
					}
					peer = nullptr;
				}
				if (host)
				{
					enet_host_destroy(host);
					host = nullptr;
				}
				std::lock_guard lk(g_s.mtx);
				g_s.conn = ConnState::Down;
			};

			auto sendReliable = [&](const std::string& msg) {
				if (!peer || !host)
					return;
				ENetPacket* pkt = enet_packet_create(msg.data(), msg.size(), ENET_PACKET_FLAG_RELIABLE);
				if (pkt)
				{
					enet_peer_send(peer, 0, pkt);
					std::lock_guard lk(g_s.mtx);
					g_s.sent++;
				}
			};

			while (g_running.load(std::memory_order_acquire))
			{
				const auto now = Clock::now();
				if (now - lastUserPoll >= kUserPollInterval)
				{
					lastUserPoll = now;
					PollUserJson();
				}
				if (now - lastFilePoll >= kFilePollInterval)
				{
					lastFilePoll = now;
					PollLauncherFiles();
				}

				bool wantOnline = false;
				UserInfo userCopy;
				{
					std::lock_guard lk(g_s.mtx);
					wantOnline = g_s.cfg.active && !g_s.connHold && !g_s.done && g_s.user.loggedIn;
					userCopy = g_s.user;
				}

				if (wantOnline && !host && now >= nextConnectAt)
				{
					host = enet_host_create(nullptr, 1, kMmChannels, 0, 0);
					if (host)
					{
						ENetAddress addr{};
						const std::string mmHost = GetMatchmakingHost();
						const uint16_t mmPort = GetMatchmakingPort();
						addr.port = mmPort;
						if (enet_address_set_host(&addr, mmHost.c_str()) == 0)
						{
							peer = enet_host_connect(host, &addr, kMmChannels, 0);
							if (peer)
							{
								stateSince = now;
								std::lock_guard lk(g_s.mtx);
								g_s.conn = ConnState::Connecting;
								g_s.connects++;
								PushLogLocked(fmt::format("Connecting to mm {}:{}", mmHost, mmPort));
							}
							else
							{
								closeConn(false);
								nextConnectAt = now + std::chrono::seconds(backoffSec);
								backoffSec = std::min(backoffSec * 2, 30);
							}
						}
						else
						{
							std::lock_guard lk(g_s.mtx);
							g_s.connError = fmt::format("Could not resolve mm host '{}'", mmHost);
							PushLogLocked(g_s.connError);
							closeConn(false);
							nextConnectAt = now + std::chrono::seconds(backoffSec);
							backoffSec = std::min(backoffSec * 2, 30);
						}
					}
				}

				if (host)
				{
					ENetEvent ev{};
					while (enet_host_service(host, &ev, 10) > 0)
					{
						if (ev.type == ENET_EVENT_TYPE_CONNECT)
						{
							const std::string hello = BuildHelloJson(userCopy);
							sendReliable(hello);
							stateSince = Clock::now();
							std::lock_guard lk(g_s.mtx);
							g_s.conn = ConnState::Hello;
						}
						else if (ev.type == ENET_EVENT_TYPE_RECEIVE)
						{
							const std::string text(reinterpret_cast<const char*>(ev.packet->data), ev.packet->dataLength);
							enet_packet_destroy(ev.packet);
							{
								std::lock_guard lk(g_s.mtx);
								g_s.received++;
							}
							HandleServerJson(text);
						}
						else if (ev.type == ENET_EVENT_TYPE_DISCONNECT)
						{
							{
								std::lock_guard lk(g_s.mtx);
								g_s.drops++;
								PushLogLocked("Disconnected from mm server");
							}
							peer = nullptr;
							closeConn(false);
							nextConnectAt = Clock::now() + std::chrono::seconds(backoffSec);
							backoffSec = std::min(backoffSec * 2, 30);
							break;
						}
					}

					// Check connect/hello timeouts and flush outbox when Online
					ConnState curConn = ConnState::Down;
					uint64_t curConnId = 0;
					{
						std::lock_guard lk(g_s.mtx);
						curConn = g_s.conn;
						curConnId = g_s.connects;
					}
					if ((curConn == ConnState::Connecting && (Clock::now() - stateSince) > kConnectTimeout) ||
					    (curConn == ConnState::Hello && (Clock::now() - stateSince) > kHelloTimeout))
					{
						{
							std::lock_guard lk(g_s.mtx);
							g_s.connError = (curConn == ConnState::Connecting) ? "Can't reach the server." : "Server hello timed out.";
							PushLogLocked(g_s.connError);
						}
						closeConn(false);
						nextConnectAt = Clock::now() + std::chrono::seconds(backoffSec);
						backoffSec = std::min(backoffSec * 2, 30);
					}
					else if (curConn == ConnState::Online)
					{
						backoffSec = 1;
						std::vector<std::string> toSend;
						{
							std::lock_guard lk(g_s.mtx);
							if (g_s.cfg.active && !g_s.done)
							{
								if (g_s.sentOnConn != curConnId)
								{
									g_s.sentOnConn = curConnId;
									g_s.outbox.clear();
									g_s.view.reset();
									if (!g_s.roomCode.empty())
									{
										g_s.rejoining = true;
										toSend.push_back(BuildJoinJsonLocked(g_s.roomCode, g_s.roomSlot));
									}
									else if (g_s.cfg.isHost)
									{
										toSend.push_back(BuildCreateJsonLocked());
									}
									else
									{
										toSend.push_back(BuildJoinJsonLocked(g_s.cfg.joinCode, 0));
									}
								}
								while (!g_s.outbox.empty())
								{
									toSend.push_back(std::move(g_s.outbox.front()));
									g_s.outbox.pop_front();
								}
							}
						}
						for (const std::string& msg : toSend)
							sendReliable(msg);
						if (!toSend.empty() && host)
							enet_host_flush(host);
					}
				}
				else
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(20));
				}
			}

			// Graceful room leave on shutdown
			if (host && peer)
			{
				bool sendLeave = false;
				{
					std::lock_guard lk(g_s.mtx);
					sendLeave = g_s.cfg.active && g_s.view.has_value() && !g_s.done;
				}
				if (sendLeave)
				{
					sendReliable("{\"type\":\"mods-leave\"}");
					enet_host_flush(host);
					ENetEvent ev{};
					enet_host_service(host, &ev, 100);
				}
				closeConn(true);
			}

			// Write final left status if a room was active
			{
				std::lock_guard lk(g_s.mtx);
				if (g_s.cfg.active)
				{
					g_s.done = true;
					g_s.view.reset();
					g_s.lastWrittenKey.clear();
				}
			}
			PollLauncherFiles();
		}
	}

	fs::path GetOnlineDir()
	{
		if (const auto od = LaunchSettings::GetBrawlOnlineDir(); od.has_value() && !od->empty())
			return *od;
		if (const auto ud = LaunchSettings::GetBrawlOnlineUserDir(); ud.has_value() && !ud->empty())
			return *ud / "Online";
		return ActiveSettings::GetUserDataPath("Online");
	}

	std::string GetMatchmakingHost()
	{
		if (const auto h = LaunchSettings::GetMatchmakingHost(); h.has_value() && !h->empty())
			return *h;
		if (LaunchSettings::UseDevServer())
			return "127.0.0.1";
		return "mm.brawlonline.net";
	}

	uint16_t GetMatchmakingPort()
	{
		if (const auto p = LaunchSettings::GetMatchmakingPort(); p.has_value() && *p > 0)
			return *p;
		return 43113;
	}

	bool ParseModsRoomConfig(ModsRoomConfig& out, std::string* errorOut)
	{
		out = {};
		const auto rawOpt = LaunchSettings::GetModsRoomJson();
		if (!rawOpt.has_value() || rawOpt->empty())
			return false;

		picojson::value v;
		const std::string parseErr = picojson::parse(v, *rawOpt);
		if (!parseErr.empty() || !v.is<picojson::object>())
		{
			if (errorOut)
				*errorOut = fmt::format("--mods-room is not a JSON object: {}", parseErr);
			return false;
		}
		const auto& o = v.get<picojson::object>();
		const picojson::object* build = JsonObj(o, "build");
		const std::string hash = build ? JsonStr(*build, "hash", kBuildHashLen + 1) : "";
		if (!ValidHexHash(hash, kBuildHashLen))
		{
			if (errorOut)
				*errorOut = "--mods-room: build.hash must be 64 lowercase hex digits";
			return false;
		}
		const bool isHost = JsonBool(o, "host", false);
		const std::string join = JsonStr(o, "join", 16);
		if (isHost == !join.empty())
		{
			if (errorOut)
				*errorOut = "--mods-room: specify either \"host\": true or \"join\": \"<code>\"";
			return false;
		}

		out.active = true;
		out.isHost = isHost;
		out.joinCode = join;
		out.buildHash = hash;
		out.buildName = build ? JsonStr(*build, "name", 64) : "";
		out.isPublic = JsonBool(o, "public", true);
		out.controller = o.count("controller") ? JsonStr(o, "controller", 16) : "gc";
		const int cliDelay = LaunchSettings::GetInputDelay().value_or(2);
		out.delay = std::clamp(static_cast<int>(JsonNum(o, "delay", static_cast<double>(cliDelay))), 0, 9);
		out.localPort = static_cast<uint16_t>(std::clamp(static_cast<int>(JsonNum(o, "port", 0)), 0, 65535));
		out.localPad = std::clamp(static_cast<int>(JsonNum(o, "pad", 0)), 0, 3);
		if (o.count("rtc"))
		{
			const double r = JsonNum(o, "rtc", 1767225600.0);
			if (r >= 946684800.0)
				out.rtc = static_cast<uint64_t>(r);
		}
		if (o.count("start_boot_frame"))
		{
			const double sf = JsonNum(o, "start_boot_frame", 1.0);
			if (sf >= 1.0)
				out.startBootFrame = static_cast<uint64_t>(sf);
		}
		return true;
	}

	void Start()
	{
		std::lock_guard lk(g_lifecycleMtx);
		if (g_running.load(std::memory_order_acquire))
			return;

		ModsRoomConfig cfg;
		std::string err;
		const bool hasRoom = ParseModsRoomConfig(cfg, &err);
		if (!hasRoom && !err.empty())
			cemuLog_log(LogType::Force, "[BrawlOnline] {}", err);

		{
			std::lock_guard slk(g_s.mtx);
			if (!g_s.enetInitialized)
			{
				if (enet_initialize() == 0)
					g_s.enetInitialized = true;
				else
					cemuLog_log(LogType::Force, "[BrawlOnline] enet_initialize() failed");
			}
			g_s.cfg = cfg;
			g_s.done = false;
			g_s.leaving = false;
			g_s.everIn = false;
			g_s.quitAfterWrite = false;
			g_s.error = err;
		}

		// Read user.json synchronously once so RollbackNet sees display_name immediately if present.
		PollUserJson();

		g_running.store(true, std::memory_order_release);
		g_thread = std::thread(WorkerThreadMain);
	}

	void Shutdown()
	{
		std::lock_guard lk(g_lifecycleMtx);
		if (!g_running.exchange(false, std::memory_order_acq_rel))
			return;
		if (g_thread.joinable())
		{
			if (g_thread.get_id() == std::this_thread::get_id())
				g_thread.detach();
			else
				g_thread.join();
		}
		std::lock_guard slk(g_s.mtx);
		if (g_s.enetInitialized)
		{
			enet_deinitialize();
			g_s.enetInitialized = false;
		}
	}

	UserInfo GetUserInfo()
	{
		std::lock_guard lk(g_s.mtx);
		return g_s.user;
	}

	bool IsModsRoomActive()
	{
		std::lock_guard lk(g_s.mtx);
		return g_s.cfg.active;
	}

	bool TakeQuitRequest()
	{
		return g_quitRequested.exchange(false, std::memory_order_acq_rel);
	}

	void UpdateSessionTelemetry(const picojson::object& sessionJson, const HudSnapshot& hud)
	{
		std::lock_guard lk(g_s.mtx);
		g_s.sessionJson = sessionJson;
		g_s.hud = hud;
		if (g_s.cfg.active)
		{
			g_s.hud.active = true;
			g_s.hud.inRoom = g_s.view.has_value();
			g_s.hud.roomState = g_s.done ? "left" : g_s.view.has_value() ? "in" : "joining";
			if (g_s.view.has_value())
			{
				g_s.hud.roomCode = g_s.view->code;
				for (int i = 0; i < 4; ++i)
				{
					if (const auto& m = g_s.view->slots[i])
					{
						g_s.hud.slots[i].occupied = true;
						g_s.hud.slots[i].name = m->displayName;
						g_s.hud.slots[i].code = m->connectCode;
					}
				}
			}
			if (g_s.hud.error.empty())
				g_s.hud.error = g_s.error;
		}
	}

	HudSnapshot GetHudSnapshot()
	{
		std::lock_guard lk(g_s.mtx);
		return g_s.hud;
	}

	picojson::object GetOnlineStatusJson()
	{
		std::lock_guard lk(g_s.mtx);
		picojson::object o;
		o["logged_in"] = picojson::value(g_s.user.loggedIn);
		o["uid"] = picojson::value(g_s.user.uid);
		o["display_name"] = picojson::value(g_s.user.displayName);
		o["connect_code"] = picojson::value(g_s.user.connectCode);
		o["latest_version"] = picojson::value(g_s.user.latestVersion);
		o["app_version"] = picojson::value(std::string(kAppVersion));
		o["platform"] = picojson::value(std::string(kAppPlatform));
		o["online_dir"] = picojson::value(GetOnlineDir().generic_string());
		o["mm_host"] = picojson::value(GetMatchmakingHost());
		o["mm_port"] = picojson::value(static_cast<double>(GetMatchmakingPort()));
		o["conn"] = picojson::value(ConnStateName(g_s.conn));
		o["conn_error"] = picojson::value(g_s.connError);
		return o;
	}

	picojson::object GetModsStatusJson()
	{
		std::lock_guard lk(g_s.mtx);
		picojson::object o;
		o["kind"] = picojson::value(!g_s.cfg.active ? "none" : g_s.cfg.isHost ? "host" : "join");
		o["state"] = picojson::value(!g_s.cfg.active ? "none" : g_s.done ? "left" : g_s.view.has_value() ? "in" : "joining");
		o["error"] = picojson::value(g_s.error);
		o["done"] = picojson::value(g_s.done);
		o["states"] = picojson::value(static_cast<double>(g_s.states));
		o["conn"] = picojson::value(ConnStateName(g_s.conn));
		o["probe"] = picojson::value(Rollback::GetBrawlOnlineProbeState());
		if (g_s.view.has_value())
		{
			const RoomView& v = *g_s.view;
			picojson::object r;
			r["code"] = picojson::value(v.code);
			r["public"] = picojson::value(v.isPublic);
			r["build"] = picojson::value(v.buildHash);
			r["build_name"] = picojson::value(v.buildName);
			r["host"] = picojson::value(static_cast<double>(v.host));
			r["you"] = picojson::value(static_cast<double>(v.you));
			picojson::array slots;
			for (int i = 0; i < 4; ++i)
			{
				picojson::object so;
				so["slot"] = picojson::value(static_cast<double>(i + 1));
				so["open"] = picojson::value(v.open[i]);
				if (const auto& m = v.slots[i])
				{
					so["name"] = picojson::value(m->displayName);
					so["code"] = picojson::value(m->connectCode);
					so["controller"] = picojson::value(m->controller);
					so["endpoint"] = picojson::value(m->host.empty() ? "" : fmt::format("{}:{}", m->host, m->port));
					so["endpoint6"] = picojson::value(m->host6.empty() ? "" : fmt::format("[{}]:{}", m->host6, m->port6));
					so["lan"] = picojson::value(m->lanHost.empty() ? "" : fmt::format("{}:{}", m->lanHost, m->lanPort));
				}
				slots.emplace_back(so);
			}
			r["slots"] = picojson::value(slots);
			o["room"] = picojson::value(r);
		}
		picojson::array log;
		for (const auto& l : g_s.logLines)
			log.emplace_back(l);
		o["log"] = picojson::value(log);
		return o;
	}

	std::optional<std::string> HandleModsRequest(const picojson::object& args)
	{
		const std::string op = JsonStr(args, "op", 16);
		picojson::object msg;
		if (op == "leave")
		{
			msg["type"] = picojson::value("mods-leave");
			bool closeNow = false;
			{
				std::lock_guard lk(g_s.mtx);
				if (g_s.leaving || !g_s.view.has_value())
				{
					g_s.done = true;
					g_s.leaving = true;
					g_s.quitAfterWrite = true;
					closeNow = true;
				}
				else
				{
					g_s.leaving = true;
					g_s.leaveAt = Clock::now();
					g_s.outbox.push_back(picojson::value(msg).serialize());
				}
			}
			if (closeNow)
				Rollback::NotifyBrawlOnlineRoomLeft();
			return std::nullopt;
		}
		if (op == "kick" || op == "slot")
		{
			const double slot = JsonNum(args, "slot", 0);
			if (slot < 1 || slot > 4)
				return "slot must be 1 to 4";
			msg["type"] = picojson::value(op == "kick" ? "mods-kick" : "mods-slot");
			msg["slot"] = picojson::value(slot);
			if (op == "slot")
				msg["open"] = picojson::value(JsonBool(args, "open", true));
		}
		else if (op == "public")
		{
			msg["type"] = picojson::value("mods-public");
			msg["public"] = picojson::value(JsonBool(args, "public", true));
		}
		else if (op == "controller")
		{
			const std::string ctrl = JsonStr(args, "controller", 16);
			if (ctrl != "gc" && ctrl != "wiimote" && ctrl != "pro" && ctrl != "vpad")
				return "controller must be gc, wiimote, pro or vpad";
			Rollback::NotifyBrawlOnlineController(ctrl);
			std::lock_guard lk(g_s.mtx);
			g_s.cfg.controller = ctrl;
			if (g_s.view.has_value())
			{
				msg["type"] = picojson::value("mods-controller");
				msg["controller"] = picojson::value(ctrl);
				g_s.outbox.push_back(picojson::value(msg).serialize());
			}
			return std::nullopt;
		}
		else if (op == "configure")
		{
			return std::nullopt;
		}
		else
		{
			return "op must be leave, kick, slot, public, controller or configure";
		}

		std::lock_guard lk(g_s.mtx);
		if (!g_s.view.has_value())
			return "not in a room";
		g_s.outbox.push_back(picojson::value(msg).serialize());
		return std::nullopt;
	}

	std::string ComputeContentBuildHash()
	{
		const uint64_t titleId = CafeSystem::GetForegroundTitleId();
		const uint32_t baseRpx = CafeSystem::GetRPXHashBase();
		const uint32_t updRpx = CafeSystem::GetRPXHashUpdated();
		const int optLevel = RollbackGameOpt::GetActiveOptLevel();
		const int bootCss = RollbackGameOpt::IsBootToCssApplied() ? 1 : 0;
		const int compRules = RollbackGameOpt::IsCompetitiveRulesApplied() ? 1 : 0;
		std::string material = fmt::format("cemu-wiiu-v1:{:016x}:{:08x}:{:08x}:opt={}:css={}:rules={}",
			titleId, baseRpx, updRpx, optLevel, bootCss, compRules);
		if (GX2::EarlySwapEnabled())
			material += ":earlyswap=1"; // changes guest frame timing; only appended when on so other hashes stay unchanged
		if (GX2::LoopTopPacingEnabled())
			material += ":looptop=1";
		unsigned char digest[SHA256_DIGEST_LENGTH]{};
		SHA256(reinterpret_cast<const unsigned char*>(material.data()), material.size(), digest);
		std::string hex;
		hex.reserve(SHA256_DIGEST_LENGTH * 2);
		for (unsigned char b : digest)
			hex += fmt::format("{:02x}", b);
		return hex;
	}
}
