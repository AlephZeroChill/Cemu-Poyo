#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Online/Smash4/Smash4OverlayUi.h"
#include "Cafe/Rollback/Rollback.h"

#include <fmt/format.h>
#include <picojson.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>
#include <vector>

namespace Smash4Online
{
	namespace
	{
		std::string GetStrArg(const picojson::object& o, const char* key, const std::string& def = {})
		{
			auto it = o.find(key);
			if (it != o.end() && it->second.is<std::string>())
				return it->second.get<std::string>();
			return def;
		}

		double GetNumArg(const picojson::object& o, const char* key, double def = 0.0)
		{
			auto it = o.find(key);
			if (it != o.end() && it->second.is<double>())
				return it->second.get<double>();
			return def;
		}

		bool GetBoolArg(const picojson::object& o, const char* key, bool def = false)
		{
			auto it = o.find(key);
			if (it != o.end() && it->second.is<bool>())
				return it->second.get<bool>();
			return def;
		}

		OnlinePlugin::HarnessResult DispatchHarnessCommand(
			const std::string& cmd, const picojson::object& args,
			picojson::object& res, std::string& errOut)
		{
			if (cmd == "smash4_status")
			{
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_launch_match")
			{
				MatchSetup s{};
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
				if (!RequestMatchLaunch(s))
				{
					errOut = "smash4_launch_match failed (gameplay rollback not eligible or BaseSnapshot not captured yet)";
					return OnlinePlugin::HarnessResult::Error;
				}
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_return_css")
			{
				RequestReturnToCss();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_trigger_lras")
			{
				TriggerLras();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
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
					return OnlinePlugin::HarnessResult::Error;
				}
				InjectTestHandover(ho, skipStageStrike, enableCharPick, skipPingCheck);
				res["injected"] = picojson::value(true);
				res["match_id"] = picojson::value(ho.matchId);
				res["skip_stage_strike"] = picojson::value(skipStageStrike);
				res["char_pick"] = picojson::value(enableCharPick);
				res["skip_ping_check"] = picojson::value(skipPingCheck);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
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
				if (!StartMatchmaking(mode, code))
				{
					errOut = "smash4_mm_search failed (not logged in or brawl_online_core unavailable)";
					return OnlinePlugin::HarnessResult::Error;
				}
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_mm_cancel")
			{
				CancelMatchmaking();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_mm_init")
			{
				EnsureOnlineCoreInit();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_create")
			{
				const bool isPublic = GetBoolArg(args, "public", true);
				const bool teams = GetBoolArg(args, "teams", false);
				res["ok_op"] = picojson::value(RoomCreate(isPublic, teams));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_join")
			{
				const std::string code = GetStrArg(args, "code", "");
				res["ok_op"] = picojson::value(RoomJoin(code));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_leave")
			{
				res["ok_op"] = picojson::value(RoomLeave());
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_ready")
			{
				RoomSetReady(GetBoolArg(args, "ready", true));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_set_rules")
			{
				RoomRulesConfig cfg{};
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
				SetRoomRules(cfg);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_bar_click")
			{
				const int idx = std::clamp(static_cast<int>(GetNumArg(args, "idx", 0.0)), 0, 3);
				TriggerRoomBarButton(idx);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_stage_toggle")
			{
				const uint16_t stageId = static_cast<uint16_t>(std::clamp(static_cast<int>(GetNumArg(args, "stage_id", 1.0)), 0, 65535));
				ToggleStageSwitchEntry(stageId);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_stage_cursor")
			{
				const int idx = static_cast<int>(GetNumArg(args, "idx", 0.0));
				SetStageSwitchCursor(idx);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_ruleset_select")
			{
				const int idx = static_cast<int>(GetNumArg(args, "idx", 0.0));
				SelectRulesetByIndex(idx);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_set_action")
			{
				const bool resume = GetBoolArg(args, "resume", false);
				TriggerRoomSetAction(resume);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_keypad_accept_suggestion")
			{
				AcceptKeypadSuggestion();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_keypad_cycle_suggestion")
			{
				const int delta = static_cast<int>(GetNumArg(args, "delta", 1.0));
				CycleKeypadSuggestion(delta);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_rules_tab")
			{
				const int tab = static_cast<int>(GetNumArg(args, "tab", 0.0));
				SetRoomRulesTab(tab);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_rules_cycle")
			{
				const int row = static_cast<int>(GetNumArg(args, "row", 0.0));
				const int delta = static_cast<int>(GetNumArg(args, "delta", 1.0));
				CycleRoomRuleRow(row, delta);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_code_prompt_open")
			{
				const std::string kindStr = GetStrArg(args, "kind", "");
				CodePromptKind kind = CodePromptKind::None;
				if (kindStr == "with_friends") kind = CodePromptKind::WithFriendsMenu;
				else if (kindStr == "direct") kind = CodePromptKind::DirectConnectCode;
				else if (kindStr == "join_room") kind = CodePromptKind::JoinRoomCode;
				else if (kindStr == "rules") kind = CodePromptKind::RoomRulesModal;
				else if (kindStr == "ping") kind = CodePromptKind::RankedPingPopup;
				else if (kindStr == "ruleset_code") kind = CodePromptKind::RulesetCode;
				else
				{
					errOut = fmt::format("unknown code prompt kind '{}'", kindStr);
					return OnlinePlugin::HarnessResult::Error;
				}
				OpenCodePrompt(kind);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_slot")
			{
				const int slot = static_cast<int>(GetNumArg(args, "slot", 2));
				const bool open = GetBoolArg(args, "open", true);
				res["ok_op"] = picojson::value(RoomSetSlot(slot, open));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_visibility")
			{
				const int vis = static_cast<int>(GetNumArg(args, "visibility", 0));
				res["ok_op"] = picojson::value(Smash4Online::RoomSetVisibility(
					static_cast<BrawlOnlineCore::RoomVisibility>(std::clamp(vis, 0, 3))));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_teams_mode")
			{
				const int mode = static_cast<int>(GetNumArg(args, "mode", 0));
				res["ok_op"] = picojson::value(Smash4Online::RoomSetTeamsMode(
					static_cast<BrawlOnlineCore::RoomTeamsMode>(std::clamp(mode, 0, 4))));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_team_color")
			{
				const uint8_t team = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(args, "team", 0)), 0, 2));
				res["ok_op"] = picojson::value(RoomSetTeamColor(team));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_room_sit_out")
			{
				const int slot = static_cast<int>(GetNumArg(args, "slot", 0));
				const bool sit = GetBoolArg(args, "sit_out", true);
				res["ok_op"] = picojson::value(RoomSetSitOut(slot, sit));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_with_friends_choose")
			{
				const int opt = static_cast<int>(GetNumArg(args, "option", 1));
				ChooseWithFriendsOption(opt);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_code_prompt_submit")
			{
				SubmitCodePrompt(GetStrArg(args, "code", ""));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_code_prompt_cancel")
			{
				CancelCodePrompt();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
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
				StageSetupBegin(localPort, starters, counterpicks, enterSss);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_stage_act")
			{
				const uint8_t stageId = static_cast<uint8_t>(GetNumArg(args, "stage_id", 1));
				res["accepted"] = picojson::value(StageSetupAct(stageId));
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_stage_end")
			{
				StageSetupEnd();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_quickchat_send")
			{
				const uint8_t group = static_cast<uint8_t>(GetNumArg(args, "group", 0));
				const uint8_t dir = static_cast<uint8_t>(GetNumArg(args, "dir", 0));
				std::string sentText;
				res["sent"] = picojson::value(SendQuickChat(group, dir, sentText));
				res["text"] = picojson::value(sentText);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_spectate_abort")
			{
				AbortSpectate();
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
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
				SetMockRoomState(snap);
				res["mock_room_active"] = picojson::value(true);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_clear_mock_room")
			{
				ClearMockRoomState();
				res["mock_room_active"] = picojson::value(false);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_set_input_delay")
			{
				const int delay = std::clamp(static_cast<int>(GetNumArg(args, "delay", 2.0)), 0, 9);
				SetLocalInputDelay(delay);
				res["input_delay"] = picojson::value(static_cast<double>(Rollback::GetEffectiveInputDelay()));
				return OnlinePlugin::HarnessResult::Ok;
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
				SetTestKeyConfig(enabled, kc);
				res["enabled"] = picojson::value(enabled);
				FillHarnessStatusJson(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_set_ping_threshold_ms")
			{
				const uint32_t ms = static_cast<uint32_t>(std::max(0.0, GetNumArg(args, "ms", 180.0)));
				SetPingCheckThresholdMs(ms);
				res["threshold_ms"] = picojson::value(static_cast<double>(ms));
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_trigger_test_desync")
			{
				const bool enabled = GetBoolArg(args, "enabled", true);
				TriggerTestDesync(enabled);
				res["triggered"] = picojson::value(enabled);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_chat_send")
			{
				const std::string text = GetStrArg(args, "text", "");
				const bool ok = SendChatText(text);
				res["sent"] = picojson::value(ok);
				return OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "smash4_play_replay")
			{
				const std::string path = GetStrArg(args, "path", "");
				std::string err;
				if (!StartReplayPlayback(path, err))
				{
					errOut = err.empty() ? "smash4_play_replay failed" : err;
					return OnlinePlugin::HarnessResult::Error;
				}
				res["started"] = picojson::value(true);
				res["path"] = picojson::value(path);
				return OnlinePlugin::HarnessResult::Ok;
			}

			return OnlinePlugin::HarnessResult::Unhandled;
		}

		class Smash4PluginImpl final : public OnlinePlugin::IPlugin
		{
		public:
			void OnTitleLoaded() override { Smash4Online::OnTitleLoaded(); }
			void OnFrameBoundary(int32_t& coreIndex) override { Smash4Online::OnFrameBoundary(coreIndex); }
			void Shutdown() override { Smash4Online::Shutdown(); }

			bool IsGameplayRollbackEnabled() const override { return Smash4Online::IsGameplayRollbackEnabled(); }
			bool IsGameplayRollbackEligible() const override { return Smash4Online::IsGameplayRollbackEligible(); }
			bool IsMatchActiveForSlot(uint8_t slotBit) const override
			{
				const auto st = Smash4Online::GetState();
				return Smash4Online::IsGameplayRollbackEligible() &&
				       (st == State::LaunchingMatch || st == State::InMatchRollback) &&
				       (Smash4Online::GetActiveHumanSlotMask() & slotBit) != 0;
			}
			uint8_t GetGcSlotMask() const override { return Smash4Online::GetGcSlotMask(); }

			bool GetDeterministicCalendarTicks(uint64_t& ticksOut) const noexcept override
			{
				return Smash4Online::GetDeterministicCalendarTicks(ticksOut);
			}
			uint32_t ComputeGameplayChecksum(int32_t simFrame) override
			{
				return Smash4Online::ComputeGameplayChecksum(simFrame);
			}
			std::string DescribeGameplayState() const override { return Smash4Online::DescribeGameplayState(); }
			std::string LookupGameplayChecksumTrace(int32_t simFrame) const override
			{
				return Smash4Online::LookupGameplayChecksumTrace(simFrame);
			}
			void ReseedMatchPrngNow() override { Smash4Online::ReseedMatchPrngNow(); }
			void RequestReturnToCss() override { Smash4Online::RequestReturnToCss(); }

			void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
			                            const Rollback::PadInput inputs[4],
			                            const GameCube::PadStatus gcInputs[4],
			                            uint32_t checksum) override
			{
				Smash4Online::OnConfirmedReplayFrame(frame, activeSlotMask, gcSlotMask, inputs, gcInputs, checksum);
			}

			uint32_t GetSyntheticPrincipalId() const override { return Smash4Online::GetSyntheticPrincipalId(); }
			std::string GetSyntheticAccountId() const override { return Smash4Online::GetSyntheticAccountId(); }

			OnlinePlugin::LocalPadSource GetActiveLocalPadSource() const override
			{
				switch (Smash4Online::GetActiveLocalPadSource())
				{
				case Smash4Online::LocalPadSource::Kpad: return OnlinePlugin::LocalPadSource::Kpad;
				case Smash4Online::LocalPadSource::GameCube: return OnlinePlugin::LocalPadSource::GameCube;
				default: return OnlinePlugin::LocalPadSource::Vpad;
				}
			}
			uint32_t GetActiveLocalGcPort() const override { return Smash4Online::GetActiveLocalGcPort(); }
			bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
			                     float& lx, float& ly, float& rx, float& ry) override
			{
				return Smash4Online::FilterVpadInput(channel, hold, trig, release, lx, ly, rx, ry);
			}
			bool FilterKpadInput(int channel, uint8_t devType,
			                     uint32_t& hold, uint32_t& trig, uint32_t& release,
			                     float& lx, float& ly, float& rx, float& ry) override
			{
				return Smash4Online::FilterKpadInput(channel, devType, hold, trig, release, lx, ly, rx, ry);
			}
			void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports) override
			{
				Smash4Online::FilterGCAdapterPorts(ports);
			}

			bool IsOverlayActive(bool padView) const override
			{
				if (padView)
					return false;
				return Smash4Online::GetOverlayHudState().active;
			}

			bool WantsOverlayRender(bool padView) const override
			{
				if (padView)
					return false;
				const auto s4 = Smash4Online::GetOverlayHudState();
				if (!s4.active)
					return false;
				const bool showInMatchPill = (s4.state == State::InMatchRollback && s4.inMatchNet);
				const bool showCodePrompt =
					s4.codePrompt == CodePromptKind::WithFriendsMenu ||
					s4.codePrompt == CodePromptKind::DirectConnectCode ||
					s4.codePrompt == CodePromptKind::JoinRoomCode ||
					s4.codePrompt == CodePromptKind::RulesetCode ||
					s4.codePrompt == CodePromptKind::RankedPingPopup;
				const bool showKickHold =
					s4.onOnlineCss && s4.inRoomMode &&
					s4.roomKickHoldSlot >= 0 && s4.roomKickHoldProgress > 0.01f;
				return showInMatchPill ||
				       s4.inPracticeQueue ||
				       s4.desyncDetectedInGame ||
				       (s4.pauseQuitHintFrames > 0) ||
				       showCodePrompt ||
				       s4.quickChatOpen ||
				       !s4.quickChatBanner.empty() ||
				       !s4.recentChatLines.empty() ||
				       !s4.roomRulesToast.empty() ||
				       showKickHold;
			}

			void RenderOverlay(float windowWidth, float windowHeight, float fontSize) override
			{
				const auto s4 = Smash4Online::GetOverlayHudState();
				Smash4OverlayUi::Render(s4, Vector2f{ windowWidth, windowHeight }, fontSize);
			}

			OnlinePlugin::HarnessResult HandleHarnessCommand(
				const std::string& cmd, const picojson::object& args,
				picojson::object& res, std::string& errOut) override
			{
				return DispatchHarnessCommand(cmd, args, res, errOut);
			}
		};
	} // namespace

	OnlinePlugin::IPlugin* GetPlugin()
	{
		static Smash4PluginImpl s_plugin;
		return &s_plugin;
	}
} // namespace Smash4Online
