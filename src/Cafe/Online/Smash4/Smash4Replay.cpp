#include "Cafe/Online/Smash4/Smash4Internal.h"

namespace Smash4Online
{
	using namespace Detail;

	namespace
	{
		void PackPadSlot(uint8_t out[64], bool isGc, const Rollback::PadInput& vp, const GameCube::PadStatus& gc) noexcept
		{
			std::memset(out, 0, 64);
			out[0] = 'S';
			out[1] = isGc ? 1u : 0u;
			if (isGc)
			{
				std::memcpy(out + 2, &gc.buttons, sizeof(gc.buttons));
				out[4] = gc.stickX;
				out[5] = gc.stickY;
				out[6] = gc.cStickX;
				out[7] = gc.cStickY;
				out[8] = gc.triggerL;
				out[9] = gc.triggerR;
			}
			else
			{
				std::memcpy(out + 2, &vp.buttons, sizeof(vp.buttons));
				std::memcpy(out + 6, &vp.lx, sizeof(float));
				std::memcpy(out + 10, &vp.ly, sizeof(float));
				std::memcpy(out + 14, &vp.rx, sizeof(float));
				std::memcpy(out + 18, &vp.ry, sizeof(float));
				std::memcpy(out + 22, &vp.triggerL, sizeof(float));
				std::memcpy(out + 26, &vp.triggerR, sizeof(float));
			}
		}

		void UnpackPadSlot(const uint8_t in[64], bool& isGcOut, Rollback::PadInput& vpOut, GameCube::PadStatus& gcOut) noexcept
		{
			vpOut = {};
			gcOut = GameCube::PadStatus::Neutral();
			isGcOut = false;
			if (in[0] != 'S')
				return;
			isGcOut = (in[1] != 0u);
			if (isGcOut)
			{
				std::memcpy(&gcOut.buttons, in + 2, sizeof(gcOut.buttons));
				gcOut.stickX = in[4];
				gcOut.stickY = in[5];
				gcOut.cStickX = in[6];
				gcOut.cStickY = in[7];
				gcOut.triggerL = in[8];
				gcOut.triggerR = in[9];
			}
			else
			{
				std::memcpy(&vpOut.buttons, in + 2, sizeof(vpOut.buttons));
				std::memcpy(&vpOut.lx, in + 6, sizeof(float));
				std::memcpy(&vpOut.ly, in + 10, sizeof(float));
				std::memcpy(&vpOut.rx, in + 14, sizeof(float));
				std::memcpy(&vpOut.ry, in + 18, sizeof(float));
				std::memcpy(&vpOut.triggerL, in + 22, sizeof(float));
				std::memcpy(&vpOut.triggerR, in + 26, sizeof(float));
			}
		}

		std::string BytesToHex(const uint8_t* data, size_t n)
		{
			static constexpr char kHex[] = "0123456789abcdef";
			std::string s;
			s.resize(n * 2);
			for (size_t i = 0; i < n; ++i)
			{
				s[i * 2] = kHex[(data[i] >> 4) & 0xFu];
				s[i * 2 + 1] = kHex[data[i] & 0xFu];
			}
			return s;
		}

		void HexToBytes(const std::string& hex, uint8_t* out, size_t maxBytes)
		{
			auto nib = [](char c) -> uint8_t {
				if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
				if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
				if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(c - 'A' + 10);
				return 0;
			};
			for (size_t i = 0; i < maxBytes && i * 2 + 1 < hex.size(); ++i)
				out[i] = static_cast<uint8_t>((nib(hex[i * 2]) << 4) | nib(hex[i * 2 + 1]));
		}

	} // namespace

	namespace Detail
	{
		std::string SerializeMatchSetupJson(const MatchSetup& s, uint8_t gcMask)
		{
			picojson::object o;
			o["stageId"] = picojson::value(static_cast<double>(s.stageId));
			o["stageForm"] = picojson::value(static_cast<double>(s.stageForm));
			o["stockCount"] = picojson::value(static_cast<double>(s.stockCount));
			o["timeMinutes"] = picojson::value(static_cast<double>(s.timeMinutes));
			o["teamBattle"] = picojson::value(s.teamBattle);
			o["teamAttack"] = picojson::value(s.teamAttack);
			o["gcSlotMask"] = picojson::value(static_cast<double>(gcMask));
			o["matchSeed"] = picojson::value(std::to_string(s.matchSeed));
			picojson::array parr;
			for (int i = 0; i < 4; ++i)
			{
				const auto& p = s.players[i];
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(i));
				po["active"] = picojson::value(p.active);
				po["isCpu"] = picojson::value(p.isCpu);
				po["fighterId"] = picojson::value(static_cast<double>(p.fighterId));
				po["costumeId"] = picojson::value(static_cast<double>(p.costumeId));
				po["teamId"] = picojson::value(static_cast<double>(p.teamId));
				po["cpuLevel"] = picojson::value(static_cast<double>(p.cpuLevel));
				po["padSlot"] = picojson::value(static_cast<double>(p.padSlot));
				po["nametag"] = picojson::value(p.nametag);
				po["hasKeyConfig"] = picojson::value(p.hasKeyConfig);
				if (p.hasKeyConfig)
					po["keyConfig"] = picojson::value(BytesToHex(p.keyConfig.data(), p.keyConfig.size()));
				parr.emplace_back(po);
			}
			o["players"] = picojson::value(parr);
			return picojson::value(o).serialize();
		}
	} // namespace Detail

	namespace
	{
		bool DeserializeMatchSetupJson(const std::string& json, MatchSetup& out, uint8_t& gcMaskOut)
		{
			picojson::value v;
			if (!picojson::parse(v, json).empty() || !v.is<picojson::object>())
				return false;
			const auto& o = v.get<picojson::object>();
			auto num = [&](const char* k, double d) {
				auto it = o.find(k);
				return (it != o.end() && it->second.is<double>()) ? it->second.get<double>() : d;
			};
			auto bl = [&](const char* k, bool d) {
				auto it = o.find(k);
				return (it != o.end() && it->second.is<bool>()) ? it->second.get<bool>() : d;
			};
			out = {};
			out.stageId = static_cast<uint8_t>(num("stageId", 1.0));
			out.stageForm = static_cast<uint8_t>(num("stageForm", 0.0));
			out.bgmId = 0xFFu;
			out.stockCount = static_cast<uint8_t>(num("stockCount", 2.0));
			out.timeMinutes = static_cast<uint8_t>(num("timeMinutes", 6.0));
			out.teamBattle = bl("teamBattle", false);
			out.teamAttack = bl("teamAttack", true);
			out.pauseEnabled = false;
			out.autoSkipResults = true;
			out.saltyRunback = false;
			out.rankedMode = false;
			out.startNetSession = false;
			gcMaskOut = static_cast<uint8_t>(num("gcSlotMask", 0.0));
			if (auto it = o.find("matchSeed"); it != o.end() && it->second.is<std::string>())
				out.matchSeed = std::strtoull(it->second.get<std::string>().c_str(), nullptr, 10);
			if (auto it = o.find("players"); it != o.end() && it->second.is<picojson::array>())
			{
				for (const auto& pv : it->second.get<picojson::array>())
				{
					if (!pv.is<picojson::object>()) continue;
					const auto& po = pv.get<picojson::object>();
					auto pnum = [&](const char* k, double d) {
						auto pit = po.find(k);
						return (pit != po.end() && pit->second.is<double>()) ? pit->second.get<double>() : d;
					};
					auto pbl = [&](const char* k, bool d) {
						auto pit = po.find(k);
						return (pit != po.end() && pit->second.is<bool>()) ? pit->second.get<bool>() : d;
					};
					const int slot = static_cast<int>(pnum("slot", -1.0));
					if (slot < 0 || slot >= 4) continue;
					auto& p = out.players[slot];
					p.active = pbl("active", false);
					p.isCpu = pbl("isCpu", false);
					p.fighterId = static_cast<uint8_t>(pnum("fighterId", 0xFF));
					p.costumeId = static_cast<uint8_t>(pnum("costumeId", 0.0));
					p.teamId = static_cast<uint8_t>(pnum("teamId", 0.0));
					p.cpuLevel = static_cast<uint8_t>(pnum("cpuLevel", 0.0));
					p.padSlot = static_cast<int8_t>(pnum("padSlot", -1.0));
					if (auto pit = po.find("nametag"); pit != po.end() && pit->second.is<std::string>())
						p.nametag = pit->second.get<std::string>();
					p.hasKeyConfig = pbl("hasKeyConfig", false);
					if (p.hasKeyConfig)
					{
						if (auto pit = po.find("keyConfig"); pit != po.end() && pit->second.is<std::string>())
							HexToBytes(pit->second.get<std::string>(), p.keyConfig.data(), p.keyConfig.size());
					}
				}
			}
			return true;
		}
	} // namespace

	void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
	                            const Rollback::PadInput inputs[4], const GameCube::PadStatus gcInputs[4],
	                            uint32_t checksum)
	{
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return;
		BrawlOnlineCore::ReplayFrameRecord rec{};
		rec.frame = frame;
		rec.portsMask = activeSlotMask;
		rec.checksum = checksum;
		for (int s = 0; s < 4; ++s)
		{
			if (activeSlotMask & (1u << s))
				PackPadSlot(rec.padSlots[s].data(), (gcSlotMask & (1u << s)) != 0u, inputs[s], gcInputs[s]);
		}
		BrawlOnlineCore::ReplayRecordFrame(rec);
	}

	bool StartReplayPlayback(const std::string& path, std::string& errOut)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !Rollback::HasBaseSnapshot())
		{
			errOut = "BaseSnapshot not ready for replay playback";
			return false;
		}
		BrawlOnlineCore::LoadedReplay loaded{};
		if (!BrawlOnlineCore::ReplayLoadForPlayback(path, loaded, errOut))
			return false;
		if (loaded.frames.empty())
		{
			errOut = "Replay contains zero frames";
			return false;
		}
		MatchSetup setup{};
		uint8_t gcMask = 0;
		if (!DeserializeMatchSetupJson(loaded.setupJson, setup, gcMask))
		{
			errOut = "Failed to parse replay SETP JSON";
			return false;
		}
		std::vector<Rollback::ReplayPlaybackFrame> playFrames;
		playFrames.reserve(loaded.frames.size());
		for (const auto& r : loaded.frames)
		{
			Rollback::ReplayPlaybackFrame pf{};
			pf.frame = r.frame;
			pf.portsMask = r.portsMask;
			pf.checksum = r.checksum;
			for (int s = 0; s < 4; ++s)
			{
				bool isGc = false;
				UnpackPadSlot(r.padSlots[s].data(), isGc, pf.inputs[s], pf.gcInputs[s]);
			}
			playFrames.push_back(std::move(pf));
		}
		g_gcSlotMask.store(gcMask, std::memory_order_release);
		Rollback::SetReplayPlayback(true, loaded.portsMask, gcMask, std::move(playFrames));
		cemuLog_log(LogType::Force, "[Smash4Replay] Starting playback of '{}' (frames={}, stage={}, seed=0x{:016x}, gcMask=0x{:x})",
			path, loaded.frames.size(), setup.stageId, setup.matchSeed, gcMask);
		return RequestMatchLaunch(setup);
	}


} // namespace Smash4Online
