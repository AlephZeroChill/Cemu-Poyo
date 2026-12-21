#include "Cafe/Rollback/Smash4Online.h"
#include "Cafe/Rollback/BrawlOnlineCoreAdapter.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Rollback/Smash4Persistence.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/libs/gx2/GX2_Event.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"

#include <picojson.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "Common/socket.h"
#if BOOST_OS_LINUX || BOOST_OS_MACOS || BOOST_OS_BSD
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace Smash4Online
{
	namespace
	{
		// Super Smash Bros. for Wii U (USA Update v304 / v1.1.7)
		constexpr uint64_t kSmash4UsaTitleId = 0x0005000010144F00ULL;
		constexpr uint32_t kSmash4UsaV304RpxHash = 0xC80DD694u;

		// Verified USA v304 guest VAs and 4-word big-endian instruction signatures
		struct HookSpec
		{
			uint32_t va;
			std::array<uint32_t, 4> sig4;
			const char* name;
			bool required;
		};

		constexpr HookSpec kV304Hooks[] = {
			{ 0x033F3868u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }, "App::MainLoopSeam", true },
			{ 0x033B9F18u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }, "SceneManager::replaceScene", true },
			{ 0x033BA034u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }, "SceneManager::pushScene", true },
			{ 0x033FD92Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "SceneRequest::setName", false },
			{ 0x02176C04u, { 0x7C0802A6u, 0x90010004u, 0x9421FFC8u, 0x38610008u }, "MeleeLocalSequenceScene::BuildMatchFromCSS", true },
			{ 0x02176C80u, { 0x9421FFE0u, 0x7C0802A6u, 0xBF410008u, 0x7C7C1B78u }, "MeleeLocalSequenceScene::Update", true },
			{ 0x02176FACu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "MeleeLocalSequenceScene::PushCSS", true },
			{ 0x0217721Cu, { 0x9421FF98u, 0xBF410050u, 0x7C0802A6u, 0x7C7E1B78u }, "MeleeLocalSequenceScene::LaunchMelee", true },
			{ 0x021773A8u, { 0x7C0802A6u, 0x9421FFE8u, 0xBFC10010u, 0x7C7F1B78u }, "MeleeLocalSequenceScene::State5_ReturnToCSS", true },
			{ 0x02177468u, { 0x9421FF50u, 0xBF410098u, 0x7C0802A6u, 0x900100B4u }, "MeleeLocalSequenceScene::EnterState", true },
			{ 0x02FF69A8u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x7C7E1B78u }, "BattleScene::OnSimStart", true },
			{ 0x02FBC9F8u, { 0x9421FF38u, 0xBF0100A8u, 0x7C0802A6u, 0x900100CCu }, "MeleeScene::updateResult", true },
			{ 0x02FBD100u, { 0x7C0802A6u, 0x9421FFE0u, 0x93E1001Cu, 0x7C7F1B78u }, "MeleeScene::isResultFinished", true },
			{ 0x02FBD1E0u, { 0x7C0802A6u, 0x9421FFD8u, 0x93C10020u, 0x93810018u }, "MeleeScene::onExitResult", true },
			{ 0x02FC5A24u, { 0x9421FFA8u, 0xBF21003Cu, 0x7C0802A6u, 0x9001005Cu }, "MeleePause::UpdatePaused", true },
			{ 0x02FC5D54u, { 0x9421FFC0u, 0xBF210024u, 0x7C0802A6u, 0x7C7E1B78u }, "MeleePause::State_Unpaused", false },
			{ 0x030B6B74u, { 0x1D64003Cu, 0x3900000Fu, 0x7CAA2B78u, 0x7D0903A6u }, "BattleMapper::SetSlotKeyConfig", true },
			// Layer C: Native Online UI & Runtime MSBT patching (non-fatal if modded out)
			{ 0x0337A100u, { 0x7C0802A6u, 0x9421FFE8u, 0xBF810008u, 0x7C7C1B78u }, "MessageManager::getTextByLabel", false },
			{ 0x036720BCu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "LMS_GetTextByLabel", false },
			{ 0x029ABBE8u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u }, "MenuViewBase::onDecideSlot", false },
			{ 0x029ABC98u, { 0x9421FFD8u, 0xBF21000Cu, 0x7C0802A6u, 0x7C7E1B78u }, "MenuViewBase::registerButton", false },
			// Layer C: NetworkManager NEX bypass (unlocks native Online menus without Nintendo NEX)
			{ 0x029EE0A0u, { 0x3D80102Fu, 0x818C79E0u, 0x880C0001u, 0x2C000000u }, "NetworkManager::isOnline", false },
			{ 0x029EE2A4u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "NetworkManager::getConnectionState", false },
			{ 0x029EB78Cu, { 0x3D801034u, 0x818C08F4u, 0x886C0000u, 0x4E800020u }, "NetworkManager::isNexConnected", false },
			{ 0x029EE0E8u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "NetworkManager::startNexLogin", false },
			{ 0x029ED8A8u, { 0x3D830001u, 0x800C3794u, 0x68000001u, 0x7C000034u }, "NetworkManager::isConnectedReady", false },
			{ 0x029EE23Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x39600001u }, "NetworkManager::getAuthStatus", false },
			// Milestone 3: StageSelectScene & WifiViewFriendListScene hooks
			{ 0x0223FE40u, { 0x7C0802A6u, 0x9421FFE0u, 0xBF810010u, 0x7C7F1B79u }, "StageSelectScene::ctor", false },
			{ 0x0231811Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B79u }, "WifiViewFriendListScene::ctor", false },
			// Layer C: Disable unsupported Nintendo Online features & buttons cleanly in-app
			{ 0x0293B030u, { 0x9421FFD0u, 0xBF61001Cu, 0x7C0802A6u, 0x7CBE2B78u }, "MenuLayout::isButtonEnabled", false },
			{ 0x02946220u, { 0x80C30000u, 0x38600001u, 0x2C060000u, 0x4D820020u }, "MenuLayout::isButtonUnlocked", false },
			{ 0x029ABDF0u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }, "MenuViewBase::update", false },
			{ 0x029ABF58u, { 0x9421FFE0u, 0xBFA10014u, 0x7C0802A6u, 0x7C7E1B78u }, "MenuViewBase::setActive", false },
			{ 0x029AD320u, { 0x9421FFE8u, 0xBFA1000Cu, 0x7C0802A6u, 0x9001001Cu }, "MenuButtonSequenceScene::update", false },
			{ 0x029ABC68u, { 0x81430144u, 0x554C103Au, 0x7D636214u, 0x7D835214u }, "MenuViewBase::addButtonEntry", false },
			{ 0x0309A060u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C9F2378u }, "LayoutCtrl::getRootHandle", false },
			{ 0x03268A44u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }, "LumenMC::dtor", false },
			{ 0x029ACE04u, { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x90010014u }, "MenuButtonSequenceScene::openView", false },
			{ 0x02028920u, { 0x7C0802A6u, 0x9421FF58u, 0x93E100A4u, 0x93A1009Cu }, "BootSequenceScene::enterState", false },
			{ 0x02C881D4u, { 0x9421FF40u, 0xBF2100A4u, 0x7C0802A6u, 0x7C7F1B78u }, "MenuSequenceScene::executeTransition", false },
			{ 0x0301C8F4u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }, "OnlineFeature::isShareEnabled", false },
			{ 0x0301C96Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "OnlineFeature::isTourneyEnabled", false },
			{ 0x0301CA00u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }, "OnlineFeature::isEventsEnabled", false },
			// Layer C: Native Online CSS integration (rewrite CharacterSelectNormalScene::onSetupLayout + native buttons/exits)
			{ 0x020469A0u, { 0x9421FFC8u, 0xBF410020u, 0x7C0802A6u, 0x7C7F1B78u }, "CharacterSelectNormalScene::onSetupLayout", false },
			{ 0x0204772Cu, { 0x7C0802A6u, 0x9421FFE0u, 0x93C10018u, 0x93E1001Cu }, "CSS::createBtn02_DisplayOnly", false },
			{ 0x02047C54u, { 0x7C0802A6u, 0x9421FFE0u, 0x93E1001Cu, 0x7C7F1B78u }, "CSS::createBtn03_DisplayOnly", false },
			{ 0x02048330u, { 0x7C0802A6u, 0x9421FFC8u, 0x93C10030u, 0x7C7E1B78u }, "CSS::createBtn08_DisplayOnly", false },
			{ 0x02049DF0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "CSS::btn03_onClickRules", false },
			{ 0x028AD898u, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D801049u }, "CSS::btn02_onClick", false },
			{ 0x028AB1B8u, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D801049u }, "CSS::btn08_onClick", false },
			{ 0x02051650u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "CSS::exitToStageSelectA", false },
			{ 0x020523B8u, { 0x9421F518u, 0x7C0802A6u, 0xBF610AD4u, 0x7C7B1B78u }, "CSS::exitToStageSelectB", false },
			{ 0x020532A4u, { 0x9421FFD8u, 0xBF410010u, 0x7C0802A6u, 0x7C7F1B78u }, "CharacterSelectBaseScene::update", false },
			{ 0x02051A58u, { 0x7C0802A6u, 0x9421FFB8u, 0x93C10040u, 0x93A1003Cu }, "CSS::onReadyBannerPressed", false },
			{ 0x0290CD88u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }, "CSS::isReadyToFight", false },
			{ 0x02049BC0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }, "CSS::setReadyBanner", false },
			{ 0x028954F4u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7B1B78u }, "Lumen::SetTextUtf16", false },
			// Layer C Phase 2: Native 4-Panel Room CSS panel clicks, per-slot nametags & team colors
			{ 0x028BB95Cu, { 0x9421FF48u, 0xBEE10094u, 0x7C0802A6u, 0x7C7F1B78u }, "CSS::panelName_onClick", false },
			{ 0x028BCD28u, { 0x7C0802A6u, 0x9421FF68u, 0x93E10094u, 0x7C7F1B78u }, "CSS::teamFlag_onClick", false },
			{ 0x028B191Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFC8u, 0x88630018u }, "CSS::face2Collide_onClick", false },
			{ 0x028B8A08u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }, "CSS::panelWidget_dispatchClick", false },
			{ 0x0290BB6Cu, { 0x9421FF78u, 0xBF21006Cu, 0x7C0802A6u, 0x7C7B1B78u }, "CSS::registerSlotNametag", false },
			{ 0x028BB4E4u, { 0x9421FF50u, 0xBF61009Cu, 0x7C0802A6u, 0x7CBE2B78u }, "CSS::panelName_refresh", false },
			{ 0x0309A41Cu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93C10010u }, "Lumen::SetTextByLabel", false },
			{ 0x028BCE7Cu, { 0x9421FF88u, 0xBF610064u, 0x7C0802A6u, 0x7C7E1B78u }, "CSS::teamFlag_update", false },
			{ 0x028B8E98u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }, "CSS::panelFrame_updateTeam", false },
			{ 0x028B8C64u, { 0x9421FF28u, 0xBF2100BCu, 0x7C0802A6u, 0x7C9F2378u }, "CSS::panelFrame_buildLabel", false },
			// Layer C Phase 3: Native StageSelectScene stage striking & counterpicking hooks
			{ 0x02176FF0u, { 0x9421FF88u, 0x7C0802A6u, 0xBF410060u, 0x9001007Cu }, "MeleeLocalSequenceScene::EnterState2_StageSelect", false },
			// Layer A/C Phase 4: MatchResult winner finalization, BattleController end & LRAS/abort hooks
			{ 0x02FD5158u, { 0x7C0802A6u, 0x9421FFE8u, 0x93A1000Cu, 0x93C10010u }, "MatchResult::FinalizeWinner", false },
			{ 0x02FD6420u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7F1B78u }, "BattleController::OnMatchEnd", false },
			{ 0x02FD53ACu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "BattleController::CheckMatchEnd", false },
			{ 0x02FC6300u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "MeleePause::State_LrasDone", false },
			{ 0x02FC6374u, { 0x7C0802A6u, 0x9421FFC0u, 0x93C10038u, 0x7C7E1B78u }, "BattleController::State_CheckLRAS", false },
			{ 0x02FC577Cu, { 0x8803018Cu, 0x2C000000u, 0x4182000Cu, 0x38600000u }, "BattleController::GetQuitState", false },
			{ 0x0301B858u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x9001001Cu }, "ShouldEnterStageSelectScene", false },
			{ 0x02246218u, { 0x9421FFE0u, 0xBF810010u, 0x7C0802A6u, 0x7C7F1B78u }, "StageSelectScene::update", false },
			{ 0x02245B18u, { 0x9421FF30u, 0xBE210084u, 0xDBE100C0u, 0x13FFFCA0u }, "StageSelectScene::decideStage", false },
			{ 0x02245840u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7CBF2B78u }, "StageSelectScene::canSelectStage", false },
			{ 0x02244A44u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "StageSelectScene::onCancel", false },
			{ 0x02244CE0u, { 0x9421FD78u, 0xBFA1027Cu, 0x7C0802A6u, 0x7C7F1B78u }, "StageSelectScene::checkBackOrRules", false },
			{ 0x030A9354u, { 0x280400C7u, 0x81430000u, 0x3920FFFFu, 0x40810040u }, "StageParamMgr::getMaxPlayers", false },
			{ 0x02895AB4u, { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFF98u }, "LumenSetTextUtf16_BySlot", false },
			{ 0x02896360u, { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFFACu }, "LumenSetTextByLabel_BySlot", false },
			{ 0x031272B4u, { 0x80630000u, 0x4BFFFD84u, 0x9421FF70u, 0x7C0802A6u }, "UiSfxPlay", false },
			{ 0x033EFD88u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }, "UiSfxHandleRelease", false },
			{ 0x0298D068u, { 0x9421FCE8u, 0xBDC102D0u, 0x7D1C4378u, 0x7CFB3B78u }, "StageIconGrid::setupIcons", false },
			{ 0x032691DCu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x7C9F2378u }, "LumenMC::getChild", false },
			{ 0x03269AD0u, { 0x7C0802A6u, 0x9421FFE8u, 0x93810008u, 0x7C9C2378u }, "LumenMC::setLabel", false },
			{ 0x03269C80u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "LumenMC::gotoAndStop", false },
			{ 0x03268A44u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }, "LumenMC::releaseHandle", false },
			{ 0x03400188u, { 0x80030040u, 0x540C103Au, 0x7C8C192Eu, 0x4BFFFFE8u }, "StateStack::replaceTop", false },
			// Wave 1 Milestone 2: Native Room CSS portraits, nameplates, cursor remapping & CPU dial hiding
			{ 0x0290ADA4u, { 0x9421F5F0u, 0x7C0802A6u, 0xBF0109F0u, 0x7C7E1B79u }, "CSS::commitSlotEntry", false },
			{ 0x0290953Cu, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7F1B78u }, "CSS::cursorIdxToSlot", false },
			{ 0x029098C4u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7F1B78u }, "CSS::cursorIdxToSlot2", false },
			{ 0x02909BB4u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7F1B78u }, "CSS::slotToCursorIdx", false },
			// Native Smash 4 Rules, Stage Switch & Item Switch (RuleSequenceScene)
			{ 0x021F70C8u, { 0x7C0802A6u, 0x9421FF58u, 0x93810098u, 0x93A1009Cu }, "RuleViewRuleScene::onSetupLayout", false },
			{ 0x021F4A14u, { 0x28050001u, 0x41800010u, 0x41820098u, 0x38600000u }, "RuleViewRuleScene::isRowEditable", false },
			{ 0x021F7728u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7F1B78u }, "RuleViewRuleScene::save_rules", false },
			{ 0x021FA928u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "RuleViewRuleScene::exit_scene", false },
			{ 0x021F48FCu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x38A00002u }, "RuleViewRuleScene::reset_defaults", false },
			{ 0x021F8348u, { 0x9421FF98u, 0xBF610034u, 0x7C0802A6u, 0xDBC10048u }, "RuleViewRuleScene::edit_mode", false },
			{ 0x021F879Cu, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }, "RuleViewRuleScene::edit_time_or_stock", false },
			{ 0x021F88A8u, { 0x9421FFA0u, 0xBF410028u, 0x7C0802A6u, 0xDBE10050u }, "RuleViewRuleScene::edit_bool_toggle", false },
			{ 0x021F8B8Cu, { 0x7C0802A6u, 0x9421FFA0u, 0xDBC10040u, 0x13DEF4A0u }, "RuleViewRuleScene::edit_custom_fighters", false },
			{ 0x021F8F10u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }, "RuleViewRuleScene::edit_damage_ratio", false },
			{ 0x021F8FD8u, { 0x7C0802A6u, 0x9421FF60u, 0xDBE10090u, 0x13FFFCA0u }, "RuleViewRuleScene::edit_stage_choice", false },
			{ 0x021F9990u, { 0x7C0802A6u, 0x9421FFB0u, 0xDBE10040u, 0x13FFFCA0u }, "RuleViewRuleScene::edit_sd_penalty", false },
			{ 0x021FF994u, { 0x9421FF48u, 0x7C0802A6u, 0xBFA100ACu, 0x900100BCu }, "RuleViewStageSwitchScene::onSetupLayout", false },
			{ 0x022005D4u, { 0x9421FFA8u, 0x7C0802A6u, 0xBFC10050u, 0x7C7E1B78u }, "RuleViewStageSwitchScene::toggle_stage", false },
			{ 0x021FFE8Cu, { 0x9421FFB0u, 0xBE010010u, 0x7C0802A6u, 0x7C771B78u }, "RuleViewStageSwitchScene::save_mask", false },
			{ 0x021FFDB4u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7F1B78u }, "RuleViewStageSwitchScene::onExit", false },
			{ 0x021F2944u, { 0x9421FEB0u, 0xBEC10128u, 0x7C0802A6u, 0x90010154u }, "RuleViewItemSwitchScene::onSetupLayout", false },
			{ 0x021F35CCu, { 0x9421FFA8u, 0x7C0802A6u, 0xBFC10050u, 0x7C7E1B78u }, "RuleViewItemSwitchScene::toggle_item", false },
			{ 0x021F2828u, { 0x9421FEB0u, 0x7C0802A6u, 0xBFA10144u, 0x7C9E2378u }, "RuleViewItemSwitchScene::change_freq", false },
			{ 0x021F2F74u, { 0x9421FFD0u, 0xBF210014u, 0x7C0802A6u, 0x7C7B1B78u }, "RuleViewItemSwitchScene::save_mask_or_freq", false },
			{ 0x021F2E8Cu, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u }, "RuleViewItemSwitchScene::onExit", false },
			// Native PopupManager (ui/lumen/popup2)
			{ 0x0287EEB4u, { 0x7C0802A6u, 0x9421FFE8u, 0xBFA1000Cu, 0x7C7F1B79u }, "PopupParam::ctor", false },
			{ 0x028808DCu, { 0x9421FE78u, 0xBDE10134u, 0xDBE10178u, 0x13FFFCA0u }, "PopupManager::open", false },
			{ 0x02882200u, { 0x39800001u, 0x91830AE0u, 0x4E800020u, 0x80630AD8u }, "PopupManager::show", false },
			{ 0x0288220Cu, { 0x80630AD8u, 0x4E800020u, 0x80630AD4u, 0x4E800020u }, "PopupManager::getResult", false },
			{ 0x0288221Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x7C6A1B78u }, "PopupManager::close", false },
			{ 0x02882340u, { 0x81630AE0u, 0x396BFFFEu, 0x280B0001u, 0x39800001u }, "PopupManager::isBusy", false },
			{ 0x033FE694u, { 0x2C030000u, 0x4D820020u, 0x548007FFu, 0x4D820020u }, "FixedStr::dtor", false },
			// Native CSS Lumen polish (btn_08 wrench, panel nothing/ctr, panel win counter)
			{ 0x028AB270u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }, "Btn08CustomWidget::refresh", false },
			{ 0x028BAF80u, { 0x9421FFD8u, 0x7C0802A6u, 0xBF610014u, 0x7C7E1B79u }, "PanelWidget2_nothing_ctr::ctor", false },
			{ 0x028BC764u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x7C7F1B78u }, "PanelWidget2_nothing::setVisible", false },
			{ 0x028BC824u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x7C7E1B78u }, "PanelWidget2_ctr::refresh", false },
			{ 0x028B83F8u, { 0x7C0802A6u, 0x9421FFE0u, 0x93C10018u, 0x93E1001Cu }, "PanelWidget6_win::ctor", false },
			{ 0x028B8508u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93A1000Cu }, "PanelWidget6_win::refresh", false },
			{ 0x028B7430u, { 0x9421FE60u, 0xBEE1017Cu, 0x7C0802A6u, 0x7C7E1B78u }, "CSS::panelNametag_refresh", false },
			{ 0x028961FCu, { 0x9421F7E0u, 0xBF61080Cu, 0x7C0802A6u, 0x7C7E1B78u }, "LumenSetTextByLabelFmt_BySlot", false },
			{ 0x028B204Cu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }, "CSS::cpuDial_refresh", false },
			{ 0x028B20E4u, { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x7C9F2378u }, "CSS::cpuDial_hitTest", false },
			{ 0x032671CCu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }, "LumenMC::copyHandle", false },
			{ 0x03268704u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "LumenMC::setVisible", false },
			{ 0x0326C554u, { 0x7C0802A6u, 0x9421FFF0u, 0x7C6C1B78u, 0x93E1000Cu }, "Lumen::getRootRawHandle", false },
			{ 0x03268834u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93C10010u }, "LumenMC::wrapRootHandle", false },
			{ 0x03268B30u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "Lumen::releaseRawRootHandle", false },
			{ 0x0309F114u, { 0x7C0802A6u, 0x9421FF78u, 0xBFA1007Cu, 0x7C7F1B78u }, "LumenMC::getChildByPath", false },
			{ 0x0309A0B4u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }, "LayoutWrapper::getMovieClip", false },
			{ 0x0309A854u, { 0x7C0802A6u, 0x9421FBF0u, 0x93C10408u, 0x93E1040Cu }, "LayoutNode::setTextUtf8", false },
			{ 0x0204C188u, { 0x9421FEE0u, 0xBE2100E4u, 0x7C0802A6u, 0x7CD93378u }, "CSS::selectFighterAndDropCoin", false },
			{ 0x0204CC08u, { 0x9421FF50u, 0x7C0802A6u, 0xBF410098u, 0x7C9E2378u }, "CSS::onClickFighterIcon", false },
			{ 0x0204CD6Cu, { 0x7C0802A6u, 0x9421FF90u, 0x93C10068u, 0x93E1006Cu }, "CSS::unselectFighter", false },
			{ 0x0204F688u, { 0x7C0802A6u, 0x9421FFE0u, 0x93C10018u, 0x93A10014u }, "CSS::teleportCursorToFighter", false },
		};

		// Verified USA v304 guest RAM addresses
		constexpr uint32_t kVaSceneManagerReplaceScene = 0x033B9F18u;
		constexpr uint32_t kVaSceneManagerPopScene = 0x033BA150u;
		constexpr uint32_t kVaSceneRequestSetName = 0x033FD92Cu;
		constexpr uint32_t kVaMenuTearDown = 0x02C88190u;
		constexpr uint32_t kVaMenuHeaderFooterDestroy = 0x029969FCu;
		constexpr uint32_t kVaMenuWallpaperDestroy = 0x029A5400u;
		constexpr uint32_t kVaMenuSequenceSceneName = 0x10004590u;
		constexpr uint32_t kVaMeleeLocalSeqSceneName = 0x100CCB20u;
		constexpr uint32_t kVaStageSelectSceneName = 0x10020CB0u;
		constexpr uint32_t kVaSceneReqScratch = 0x01820000u; // 72-byte SceneRequest in CODE_CAVE
		constexpr uint32_t kVaTeamRulesScratch = 0x01820060u; // 24-byte team rules struct in CODE_CAVE
		constexpr uint32_t kVaSfxHandleScratch = 0x01820080u; // 8-byte UiSfx handle in CODE_CAVE
		constexpr uint32_t kVaLockHandleScratch = 0x01820090u; // 8-byte LumenMC handle in CODE_CAVE
		constexpr uint32_t kVaSlotEntry92Scratch = 0x01820100u; // 92-byte CSS::commitSlotEntry payload in CODE_CAVE
		constexpr uint32_t kVaCpuDialHandleScratch = 0x01820180u; // 8-byte CPU dial LumenMC handle in CODE_CAVE
		constexpr uint32_t kVaWinLabelScratch = 0x01820200u; // 16-byte ASCII "win_1".."win_9" in CODE_CAVE
		constexpr uint32_t kVaSssChildNameScratch = 0x01820220u; // 32-byte ASCII child name in CODE_CAVE
		constexpr uint32_t kVaSssHandleScratch = 0x01820250u; // 8-byte SSS child LumenMC handle in CODE_CAVE
		constexpr uint32_t kVaSssTmpHandleScratch = 0x01820260u; // 8-byte SSS raw root handle in CODE_CAVE
		constexpr uint32_t kVaSssRootHandleScratch = 0x01820270u; // 8-byte SSS wrapped root LumenMC handle in CODE_CAVE
		constexpr uint32_t kVaNothingTmpScratch = 0x01820280u; // 8-byte nothing_ctr parent handle copy in CODE_CAVE
		constexpr uint32_t kVaNothingChildScratch = 0x01820290u; // 8-byte nothing_mc child handle in CODE_CAVE
		constexpr uint32_t kVaNothingNameScratch = 0x018202A0u; // 16-byte ASCII "nothing_mc" in CODE_CAVE
		constexpr uint32_t kVaPopupManagerPtr = 0x102F7070u;
		constexpr uint32_t kVaPopupParamScratch = 0x01822000u; // 0xAC4-byte PopupParam in CODE_CAVE
		constexpr uint32_t kVaPopupParamCtor = 0x0287EEB4u;
		constexpr uint32_t kVaPopupManagerOpen = 0x028808DCu;
		constexpr uint32_t kVaPopupManagerShow = 0x02882200u;
		constexpr uint32_t kVaPopupManagerGetResult = 0x0288220Cu;
		constexpr uint32_t kVaPopupManagerClose = 0x0288221Cu;
		constexpr uint32_t kVaPopupManagerIsBusy = 0x02882340u;
		constexpr uint32_t kVaFixedStrDtor = 0x033FE694u;
		constexpr uint32_t kVaCssBtn03ClickRules = 0x02049DF0u;
		constexpr uint32_t kVaCommitSlotEntry = 0x0290ADA4u;
		constexpr uint32_t kVaLumenMcCopyHandle = 0x032671CCu;
		constexpr uint32_t kVaLumenMcSetVisible = 0x03268704u;
		constexpr uint32_t kVaLumenGetRoot = 0x0326C554u;
		constexpr uint32_t kVaLumenWrapRoot = 0x03268834u;
		constexpr uint32_t kVaLumenReleaseRawRoot = 0x03268B30u;
		constexpr uint32_t kVaLumenMcGetChildByPath = 0x0309F114u;
		constexpr uint32_t kVaLayoutCtrlGetRootHandle = 0x0309A060u;
		constexpr uint32_t kVaLumenMcDtor = 0x03268A44u;
		constexpr uint32_t kVaLayoutGetMovieClip = 0x0309A0B4u;
		constexpr uint32_t kPanelNamePoolSlotBase = 96u;
		constexpr uint32_t kPanelStatusPoolSlotBase = 100u;
		constexpr uint32_t kVaUiSfxGlobalPtr = 0x102F7288u;
		constexpr uint32_t kVaStageParamMgrGlobalPtr = 0x102F7188u;
		constexpr uint32_t kVaStrLock = 0x100BDB18u;
		constexpr uint32_t kVaStrOn = 0x100BDB14u;
		constexpr uint32_t kVaStrOff = 0x100BDAF0u;
		constexpr uint32_t kSssHeaderPoolSlot = 90u;
		constexpr uint32_t kVaLumenSetTextUtf16BySlot = 0x02895AB4u;
		constexpr uint32_t kVaUiSfxPlay = 0x031272B4u;
		constexpr uint32_t kVaUiSfxRelease = 0x033EFD88u;
		constexpr uint32_t kVaLumenMcGetChild = 0x032691DCu;
		constexpr uint32_t kVaLumenMcSetLabel = 0x03269AD0u;
		constexpr uint32_t kVaLumenMcGotoAndStop = 0x03269C80u;
		constexpr uint32_t kVaLumenMcReleaseHandle = 0x03268A44u;
		constexpr uint32_t kVaStateMachineRequestState = 0x03400188u;
		constexpr uint32_t kVaGetGameState = 0x0300266Cu;
		constexpr uint32_t kVaResolveAppState = 0x02868080u;
		constexpr uint32_t kVaSetTeamRules = 0x0290D068u;
		constexpr uint32_t kVaGlobalGameStateArg = 0x104D162Cu;
		constexpr uint32_t kVaBuildMatchFromCss = 0x02176C04u;
		constexpr uint32_t kVaLaunchMelee = 0x0217721Cu;
		// Runtime MSBT UTF-16BE scratch pool inside CODE_CAVE (excluded from CoW, 0 rollback drift)
		constexpr uint32_t kVaMsbtPoolBase = 0x01810000u;
		constexpr uint32_t kMsbtPoolSlotBytes = 512u;
		constexpr uint32_t kMsbtPoolMaxSlots = 128u;
		constexpr uint32_t kVaAppState = 0x10488240u;
		constexpr uint32_t kVaGlobalModeId = 0x104882A8u; // appState + 0x68, verified in 0x02C840CC / 0x02176B60; 0x01 = Regular 4P Smash, 0x31 = Special Smash
		constexpr uint32_t kAppRuleLiveOff = 0x00u;
		constexpr uint32_t kAppRuleBackupOff = 0x4Cu;
		constexpr uint32_t kVaCssSelectionBlock = 0x1048BDCCu;
		constexpr uint32_t kCssSlotStride = 0x80u;
		constexpr uint32_t kCssStageBlockOff = 0x470u;
		constexpr uint32_t kVaCssCursorManagerPtr = 0x102F72C4u;
		constexpr uint32_t kVaMatchRuleSetup = 0x10470D30u;
		constexpr uint32_t kVaMatchPlayerSetupBase = 0x10472888u;
		constexpr uint32_t kMatchPlayerSetupStride = 0x3A0u;
		constexpr uint32_t kVaMasterPrng = 0x105759C0u;
		constexpr uint32_t kVaLiveMatchFrame = 0x10575A04u;
		constexpr uint32_t kVaFighterManagerPtr = 0x102F7024u;
		constexpr uint8_t kDefaultRosterFighterIds[4] = { 4u, 12u, 18u, 24u }; // Mario, Luigi, Sheik, Meta Knight (never Mii 0..3)
		constexpr uint32_t kVaMatchResult = 0x10475A18u;
		constexpr uint32_t kVaMatchResultPlayers = 0x10475A40u;
		constexpr uint32_t kMatchResultPlayerStride = 0x24CCu;
		constexpr uint32_t kVaNameTagTablePtr = 0x1048EC94u; // sub_03008BD8(0x104D162C) -> 120 x 0x4100 NameTag SaveData entries
		constexpr uint32_t kNameTagEntryStride = 0x4100u;
		constexpr uint32_t kNameTagKeyConfigOff = 0x40B8u;   // sub_030C8CFC -> 60-byte KeyConfig
		constexpr uint32_t kBtnLrasMask = 0x8038u; // A (0x8000) | L (0x0020) | R (0x0010) | PLUS/START (0x0008)

		// Canonical Smash 4 USA v304 ui_character_db.bin IDs (verified in sm4shnet/app/src/common/fighters.ts).
		constexpr uint8_t kRandomFighterId = 0u;
		constexpr uint8_t kRandomFighterInternalId = 200u; // 0xC8
		constexpr uint8_t kLittleMacFighterId = 39u; // 16 costumes; standard fighters have 8.
		constexpr uint8_t kUnlockedStarterFighterIds[] = {
			4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 15u, 16u, 17u, 18u, 19u,
			24u, 25u, 26u, 27u, 28u, 29u, 30u, 31u, 33u, 34u, 35u, 37u, 38u, 39u,
			40u, 41u, 42u, 45u, 49u, 50u, 51u
		};

		inline bool IsRandomFighterId(uint8_t fid) noexcept
		{
			return fid == kRandomFighterId || fid == kRandomFighterInternalId;
		}

		inline uint8_t CostumeCountForFighter(uint8_t fighterId) noexcept
		{
			return (fighterId == kLittleMacFighterId) ? 16u : 8u;
		}

		uint32_t Crc32Bytes(const uint8_t* data, size_t len) noexcept
		{
			uint32_t crc = 0xFFFFFFFFu;
			for (size_t i = 0; i < len; ++i)
			{
				crc ^= data[i];
				for (int b = 0; b < 8; ++b)
					crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
			}
			return ~crc;
		}

		uint64_t Fnv1a64Bytes(const uint8_t* data, size_t len, uint64_t seed = 14695981039346656037ULL) noexcept
		{
			uint64_t h = seed;
			for (size_t i = 0; i < len; ++i)
			{
				h ^= data[i];
				h *= 1099511628211ULL;
			}
			return h;
		}

		inline bool IsGuestWritable(uint32_t addr, uint32_t size) noexcept
		{
			return addr >= 0x10000000u && addr + size <= 0x50000000u && memory_isAddressRangeAccessible(addr, size);
		}

		inline void WriteU8(uint32_t addr, uint8_t val) noexcept
		{
			if (!IsGuestWritable(addr, 1))
				return;
			uint8_t* ptr = memory_getPointerFromVirtualOffset(addr);
			Rollback::EnsureWritable(ptr, 1);
			*ptr = val;
		}

		inline void WriteBE16(uint32_t addr, uint16_t val) noexcept
		{
			if (!IsGuestWritable(addr, 2))
				return;
			uint8_t* ptr = memory_getPointerFromVirtualOffset(addr);
			Rollback::EnsureWritable(ptr, 2);
			ptr[0] = static_cast<uint8_t>((val >> 8) & 0xFFu);
			ptr[1] = static_cast<uint8_t>(val & 0xFFu);
		}

		inline void WriteBE32(uint32_t addr, uint32_t val) noexcept
		{
			if (!IsGuestWritable(addr, 4))
				return;
			uint8_t* ptr = memory_getPointerFromVirtualOffset(addr);
			Rollback::EnsureWritable(ptr, 4);
			ptr[0] = static_cast<uint8_t>((val >> 24) & 0xFFu);
			ptr[1] = static_cast<uint8_t>((val >> 16) & 0xFFu);
			ptr[2] = static_cast<uint8_t>((val >> 8) & 0xFFu);
			ptr[3] = static_cast<uint8_t>(val & 0xFFu);
		}

		inline uint8_t ReadU8(uint32_t addr) noexcept
		{
			if (!memory_isAddressRangeAccessible(addr, 1))
				return 0;
			return *memory_getPointerFromVirtualOffset(addr);
		}

		inline uint16_t ReadBE16(uint32_t addr) noexcept
		{
			if (!memory_isAddressRangeAccessible(addr, 2))
				return 0;
			const uint8_t* p = memory_getPointerFromVirtualOffset(addr);
			return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
		}

		inline uint32_t ReadBE32(uint32_t addr) noexcept
		{
			if (!memory_isAddressRangeAccessible(addr, 4))
				return 0;
			const uint8_t* p = memory_getPointerFromVirtualOffset(addr);
			return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
			       (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
		}

		// Verified derived BattleInputManager action-9 button bitmask (from 0x030B6B74).
		uint32_t ComputeAction9Mask(const std::array<uint8_t, 60>& kc) noexcept
		{
			uint32_t mask = 0u;
			if (kc[14] == 9u)
			{
				mask = 0x00000C00u;
				if (kc[17] == 9u)
					mask |= 0x00000030u;
				else
				{
					if (kc[15] == 9u) mask |= 0x00000010u;
					if (kc[16] == 9u) mask |= 0x00000020u;
				}
			}
			else
			{
				if (kc[12] == 9u) mask |= 0x00000400u;
				if (kc[13] == 9u) mask |= 0x00000800u;
				if (kc[17] == 9u)
					mask |= 0x00000030u;
				else
				{
					if (kc[15] == 9u) mask |= 0x00000010u;
					if (kc[16] == 9u) mask |= 0x00000020u;
				}
			}
			if (kc[18] == 9u) mask |= 0x00000008u;
			if (kc[19] == 9u) mask |= 0x00020000u;
			return mask;
		}

		void WriteUtf16BeNametag(uint32_t slotBase, const std::string& utf8) noexcept
		{
			if (utf8.empty())
			{
				WriteU8(slotBase + 0xE6u, 0u);
				for (uint32_t i = 0; i < 11; ++i)
					WriteBE16(slotBase + 0xE8u + i * 2u, 0u);
				return;
			}
			WriteU8(slotBase + 0xE6u, 1u);
			size_t outIdx = 0;
			for (size_t i = 0; i < utf8.size() && outIdx < 10; ++i)
			{
				const unsigned char ch = static_cast<unsigned char>(utf8[i]);
				if (ch >= 0x20 && ch < 0x7F)
					WriteBE16(slotBase + 0xE8u + static_cast<uint32_t>(outIdx++) * 2u, static_cast<uint16_t>(ch));
			}
			for (; outIdx < 11; ++outIdx)
				WriteBE16(slotBase + 0xE8u + static_cast<uint32_t>(outIdx) * 2u, 0u);
		}

		// Deterministically resolve Random picks (0 or 200) across all peers into guaranteed unlocked base starters.
		void ResolveRandomFighters(MatchSetup& setup, const std::string& matchId) noexcept
		{
			constexpr size_t kNumStarters = std::size(kUnlockedStarterFighterIds);
			for (size_t s = 0; s < setup.players.size(); ++s)
			{
				auto& p = setup.players[s];
				if (!p.active || !IsRandomFighterId(p.fighterId))
					continue;
				const std::string key = matchId + ":rand:" + std::to_string(s);
				const uint64_t h = Fnv1a64Bytes(reinterpret_cast<const uint8_t*>(key.data()), key.size());
				p.fighterId = kUnlockedStarterFighterIds[h % kNumStarters];
				p.costumeId = static_cast<uint8_t>((h >> 16) % CostumeCountForFighter(p.fighterId));
				cemuLog_log(LogType::Force, "[Smash4Online] Resolved Random slot {} -> fighter={} costume={}", s, p.fighterId, p.costumeId);
			}
		}

		// Map Smash 4 teamId (0=Red, 1=Blue, 2=Green) to a deterministic costume shade for plain Team Colors mode.
		// (Rainbow teams / FFA allow any costume index freely.)
		uint8_t PickTeamColorCostume(uint8_t teamId, uint8_t baseCostume, uint8_t maxCostumes) noexcept
		{
			// Conservative Smash 4 default palette stride offsets (slot 0=Red/Default, 1=Blue, 2=Green when available).
			// Idempotent so already-valid team shades (e.g. Blue 1 and 4) never oscillate every frame.
			const uint8_t teamBase = (teamId == 0u) ? 0u : ((teamId == 1u) ? 1u : 2u);
			if (maxCostumes >= 8u)
			{
				const uint8_t alt0 = static_cast<uint8_t>(teamBase % maxCostumes);
				const uint8_t alt1 = static_cast<uint8_t>((teamBase + 3u) % maxCostumes);
				if (baseCostume == alt0 || baseCostume == alt1)
					return baseCostume;
				const uint8_t shade = (baseCostume & 1u); // preserve subtle shade alternation for teammates
				return shade ? alt1 : alt0;
			}
			return static_cast<uint8_t>(teamBase % maxCostumes);
		}

		// Resolve identical (fighterId, costumeId) collisions deterministically; team-aware in plain Team Colors mode.
		void ResolveColorClashes(MatchSetup& setup, bool enforceTeamColors = false) noexcept
		{
			for (size_t i = 0; i < setup.players.size(); ++i)
			{
				auto& p = setup.players[i];
				if (!p.active || p.fighterId == 0xFF)
					continue;
				const uint8_t maxCostumes = CostumeCountForFighter(p.fighterId);
				if (enforceTeamColors && setup.teamBattle)
					p.costumeId = PickTeamColorCostume(p.teamId, p.costumeId, maxCostumes);
				else
					p.costumeId %= maxCostumes;

				for (uint8_t tries = 0; tries < maxCostumes; ++tries)
				{
					bool clash = false;
					for (size_t j = 0; j < i; ++j)
					{
						const auto& o = setup.players[j];
						if (o.active && o.fighterId == p.fighterId && o.costumeId == p.costumeId)
						{
							clash = true;
							break;
						}
					}
					if (!clash)
						break;
					if (enforceTeamColors && setup.teamBattle && maxCostumes >= 8u)
						p.costumeId = static_cast<uint8_t>((p.costumeId + 3u) % maxCostumes);
					else
						p.costumeId = static_cast<uint8_t>((p.costumeId + 1u) % maxCostumes);
				}
			}
		}

		uint64_t ComputeMatchSetupKey(const MatchSetup& setup, uint8_t gcSlotMask) noexcept
		{
			uint64_t h = 14695981039346656037ULL;
			auto mixU8 = [&](uint8_t v) { h ^= v; h *= 1099511628211ULL; };
			auto mixU32 = [&](uint32_t v) {
				mixU8(static_cast<uint8_t>((v >> 24) & 0xFFu));
				mixU8(static_cast<uint8_t>((v >> 16) & 0xFFu));
				mixU8(static_cast<uint8_t>((v >> 8) & 0xFFu));
				mixU8(static_cast<uint8_t>(v & 0xFFu));
			};
			mixU8(setup.stageId);
			mixU8(setup.stageForm);
			mixU8(static_cast<uint8_t>(setup.substageVariant));
			mixU8(setup.stockCount);
			mixU8(setup.timeMinutes);
			mixU8(setup.teamBattle ? 1u : 0u);
			mixU8(setup.teamAttack ? 1u : 0u);
			mixU8(setup.pauseEnabled ? 1u : 0u);
			mixU8(gcSlotMask);
			mixU32(static_cast<uint32_t>((setup.matchSeed >> 32) & 0xFFFFFFFFu));
			mixU32(static_cast<uint32_t>(setup.matchSeed & 0xFFFFFFFFu));
			for (size_t s = 0; s < setup.players.size(); ++s)
			{
				const auto& p = setup.players[s];
				if (!p.active)
				{
					mixU8(0u);
					continue;
				}
				mixU8(1u);
				mixU8(static_cast<uint8_t>(s));
				mixU8(p.fighterId);
				mixU8(p.costumeId);
				mixU8(p.teamId);
				mixU8(p.isCpu ? 1u : 0u);
				mixU8(static_cast<uint8_t>(p.padSlot));
				mixU8(p.hasKeyConfig ? 1u : 0u);
				mixU32(p.hasKeyConfig ? Crc32Bytes(p.keyConfig.data(), p.keyConfig.size()) : 0u);
			}
			return h;
		}

		void WriteCssRuleBlock(bool writeTeamBattle, bool teamBattle, uint8_t stockCount, uint8_t timeMinutes,
		                       bool teamAttack, bool pauseEnabled, uint8_t style = 1u, uint8_t damageRatio = 10u,
		                       bool scoreDisplay = false, bool damageGauge = true) noexcept
		{
			if (writeTeamBattle)
				WriteU8(kVaCssSelectionBlock + 0x458u, teamBattle ? 1u : 0u);
			WriteU8(kVaCssSelectionBlock + 0x459u, 0u); // customs off
			WriteU8(kVaCssSelectionBlock + 0x45Au, 0u); // handicap off
			WriteU8(kVaCssSelectionBlock + 0x45Bu, style); // ruleMode: 0=Time, 1=Stock, 2=Coin
			WriteU8(kVaCssSelectionBlock + 0x45Cu, damageRatio); // launchRate (x10: 5..20)
			WriteBE32(kVaCssSelectionBlock + 0x460u, static_cast<uint32_t>(stockCount)); // Stock count (BE32!)
			WriteU8(kVaCssSelectionBlock + 0x467u, teamAttack ? 1u : 0u);
			WriteU8(kVaCssSelectionBlock + 0x468u, timeMinutes); // Time minutes
			WriteU8(kVaCssSelectionBlock + 0x469u, pauseEnabled ? 1u : 0u);
			WriteU8(kVaCssSelectionBlock + 0x46Au, scoreDisplay ? 1u : 0u);
			WriteU8(kVaCssSelectionBlock + 0x46Bu, damageGauge ? 1u : 0u);
			WriteU8(kVaCssSelectionBlock + 0x46Cu, 0xFFu); // sdPenalty = -1
		}

		// Declared below with globals
		bool GetRoomRuleOverridesForMatch(uint8_t& styleOut, uint8_t& damageRatioOut, uint8_t& itemFreqOut,
		                                  bool& scoreDispOut, bool& damageGaugeOut, bool& pauseNormOut) noexcept;

		// Write MatchSetup into appState (0x10488240), CSS/Stage block (0x1048BDCC), and Master PRNG (0x105759C0).
		void InjectPreBuildMatchSetup(const MatchSetup& setup) noexcept
		{
			uint8_t style = 1u;
			uint8_t damageRatio = 10u;
			uint8_t itemFreq = 0u;
			bool scoreDisplay = false;
			bool damageGauge = true;
			bool pauseEnabled = setup.pauseEnabled;
			(void)GetRoomRuleOverridesForMatch(style, damageRatio, itemFreq, scoreDisplay, damageGauge, pauseEnabled);

			// 1. Ruleset (live +0x00 and backup +0x4C pair inside appState)
			for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
			{
				const uint32_t r = kVaAppState + off;
				WriteU8(r + 0x00u, style);
				WriteU8(r + 0x01u, setup.timeMinutes);
				WriteU8(r + 0x02u, setup.stockCount);
				WriteU8(r + 0x03u, 0u); // Customs off
				WriteU8(r + 0x04u, damageRatio);
				WriteU8(r + 0x05u, 0u); // Stage choice: Choose
				WriteU8(r + 0x06u, 0u); // Handicap off
				WriteU8(r + 0x0Au, setup.timeMinutes);
				WriteU8(r + 0x0Bu, setup.teamAttack ? 1u : 0u);
				WriteU8(r + 0x0Cu, pauseEnabled ? 1u : 0u);
				WriteU8(r + 0x0Du, scoreDisplay ? 1u : 0u);
				WriteU8(r + 0x0Fu, damageGauge ? 1u : 0u);
				WriteU8(r + 0x10u, 0xFFu); // SD penalty -1
			}
			// Items (0=Off in competitive 1v1; room rules may override frequency)
			WriteU8(kVaAppState + 0xE4u, itemFreq);
			if (itemFreq == 0u)
			{
				WriteBE32(kVaAppState + 0xE8u, 0u);
				WriteBE32(kVaAppState + 0xECu, 0u);
				WriteBE32(kVaAppState + 0xF0u, 0u);
			}
			// Regular 4-Player Smash mode (0x01) in appState+0x68 (0x104882A8)
			WriteBE32(kVaGlobalModeId, 0x01u);
			WriteCssRuleBlock(true, setup.teamBattle, setup.stockCount, setup.timeMinutes, setup.teamAttack,
				pauseEnabled, style, damageRatio, scoreDisplay, damageGauge);

			// 2. CSS selection block (0x1048BDCC): 8 x 0x80 slots + stage vote + selected_stage (+0x470)
			auto writeStage12 = [&](uint32_t addr) {
				if (!IsGuestWritable(addr, 12))
					return;
				uint8_t* dst = memory_getPointerFromVirtualOffset(addr);
				Rollback::EnsureWritable(dst, 12);
				std::memset(dst, 0, 12);
				dst[0] = setup.stageId;                          // raw/clicked UI stage ID
				dst[1] = setup.stageId;                          // resolved UI stage ID (read by sub_03019780 & sub_0301480C)
				dst[2] = (setup.stageForm == 0u) ? 1u : 0u;      // 1 = Normal, 0 = Omega (verified in sub_02245B18 & sub_030A9000)
				dst[8] = (setup.stageId == 20u)                  // Lylat (UI ID 20 -> internal 0x0C Assault)
					? static_cast<uint8_t>(std::clamp<int8_t>(setup.substageVariant, 0, 2))
					: 0u;
			};

			for (uint32_t slot = 0; slot < 8; ++slot)
			{
				const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
				const auto& p = setup.players[slot];
				if (p.active && p.fighterId != 0xFF)
				{
					WriteU8(sb + 0x18u + 0x00u, 0u); // handicap
					WriteU8(sb + 0x18u + 0x01u, p.isCpu ? p.cpuLevel : 0u);
					WriteU8(sb + 0x18u + 0x02u, p.fighterId); // display fighterId
					WriteU8(sb + 0x18u + 0x04u, p.costumeId); // display costumeId
					WriteU8(sb + 0x18u + 0x05u, setup.teamBattle ? p.teamId : 0u);
					WriteU8(sb + 0x18u + 0x06u, p.isCpu ? 0u : 2u); // CSS Selection Block: 0=CPU, 1=Empty, 2=HUMAN, 3=amiibo
					WriteU8(sb + 0x18u + 0x07u, p.fighterId);
					WriteU8(sb + 0x18u + 0x08u, p.costumeId);
					// Also bind pad slot in appState + 0xB58 (8 x 12B)
					const uint32_t padEntry = kVaAppState + 0xB58u + slot * 12u;
					WriteU8(padEntry + 0x00u, static_cast<uint8_t>(p.isCpu ? -1 : (p.padSlot >= 0 ? p.padSlot : static_cast<int8_t>(slot))));
					WriteU8(padEntry + 0x01u, 120u); // default keyconfig idx (overridden by SetSlotKeyConfig hook)
				}
				else
				{
					WriteU8(sb + 0x18u + 0x02u, 0xFFu);
					WriteU8(sb + 0x18u + 0x04u, 0u);
					WriteU8(sb + 0x18u + 0x06u, 1u); // 1=Empty/Disabled
					WriteU8(sb + 0x18u + 0x07u, 0xFFu);
					WriteU8(sb + 0x18u + 0x08u, 0u);
					const uint32_t padEntry = kVaAppState + 0xB58u + slot * 12u;
					WriteU8(padEntry + 0x00u, static_cast<uint8_t>(-1));
					WriteU8(padEntry + 0x01u, 120u);
				}
				writeStage12(sb + 0x74u);
			}
			writeStage12(kVaCssSelectionBlock + kCssStageBlockOff);

			// 3. Seed Master PRNG (0x105759C0..0x105759CF)
			const uint32_t sHi = static_cast<uint32_t>((setup.matchSeed >> 32) & 0xFFFFFFFFu);
			const uint32_t sLo = static_cast<uint32_t>(setup.matchSeed & 0xFFFFFFFFu);
			WriteBE32(kVaMasterPrng + 0x00u, sHi ? sHi : 0x12345678u);
			WriteBE32(kVaMasterPrng + 0x04u, sLo ? sLo : 0x9ABCDEF0u);
			WriteBE32(kVaMasterPrng + 0x08u, (sHi ^ 0xA5A55A5Au) | 1u);
			WriteBE32(kVaMasterPrng + 0x0Cu, (sLo ^ 0x5A5AA5A5u) | 1u);
		}

		// Patch post-build MatchPlayerSetup[8] nametags, resolved costumes, and PRNG inside LaunchMelee.
		void ApplyPostBuildMatchSetup(const MatchSetup& setup) noexcept
		{
			uint8_t style = 1u, damageRatio = 10u, itemFreq = 0u;
			bool scoreDisp = false, damageGauge = true, pauseNorm = setup.pauseEnabled;
			(void)GetRoomRuleOverridesForMatch(style, damageRatio, itemFreq, scoreDisp, damageGauge, pauseNorm);
			for (uint32_t slot = 0; slot < 8; ++slot)
			{
				const auto& p = setup.players[slot];
				const uint32_t mpBase = kVaMatchPlayerSetupBase + slot * kMatchPlayerSetupStride;
				if (!p.active || p.fighterId == 0xFF)
					continue;
				WriteU8(mpBase + 0x02u, p.isCpu ? 1u : 0u); // MatchPlayerSetup kind: 0=Human, 1=CPU, 2=Empty
				WriteU8(mpBase + 0x05u, (style == 1u) ? setup.stockCount : 0u); // MatchPlayerSetup +0x05 = per-player stockCount (0=Time/Coin, >0=Stock)
				WriteU8(mpBase + 0x06u, p.costumeId);
				WriteU8(mpBase + 0x08u, p.costumeId);
				if (!p.isCpu && p.padSlot >= 0)
					WriteU8(mpBase + 0x09u, static_cast<uint8_t>(p.padSlot));
				WriteU8(mpBase + 0x26u, 120u); // default keyconfig idx so sub_030195F8 never dereferences stale local SaveData before HookSetSlotKeyConfig
				WriteUtf16BeNametag(mpBase, p.nametag);
			}
			// Re-seed Master PRNG right before MeleeScene consumes it in BattleScene::InitMatchAndSeed
			Smash4Online::ReseedMatchPrngNow();
			// MatchSetup base is 0x10470D30 (sub_02FFFF4C): +0x60=timeFrames, +0x64=stocks
			cemuLog_log(LogType::Force, "[Smash4Online] MatchSetup post-build: stocks={} timeFrames={} teamBattle={} ruleMode={} mode={} bits0=0x{:08x} bits1=0x{:08x} teamW={}",
				ReadBE32(0x10470D94u), ReadBE32(0x10470D90u), setup.teamBattle ? 1 : 0,
				static_cast<unsigned>(ReadU8(kVaCssSelectionBlock + 0x45Bu)),
				ReadBE32(0x10470D30u), ReadBE32(0x10470D44u), ReadBE32(0x10470D48u), ReadBE32(0x10470D88u));
		}

		// ---- Global state ----
		std::mutex g_mtx;
		std::atomic<bool> g_enabled{ false };
		std::atomic<bool> g_eligible{ false };
		bool g_coreInited = false;
		std::atomic<State> g_state{ State::Disabled };
		std::string g_currentScene;
		uint32_t g_seqSceneThis = 0;
		uint32_t g_sceneMgrThis = 0;
		uint32_t g_baseSnapshotSeqSceneThis = 0;
		uint32_t g_baseSnapshotSceneMgrThis = 0;
		uint32_t g_baseSnapshotCssSceneThis = 0;
		uint64_t g_cssEnteredBootFrame = 0;
		bool g_seenCssEnterState = false;
		bool g_pendingBaseCapture = false;
		bool g_pendingLaunch = false;
		std::atomic<bool> g_pendingForceLaunchGuest{ false };
		std::atomic<bool> g_awaitingEnterState3{ false };
		std::atomic<bool> g_bootToOnlinePending{ false };
		std::atomic<bool> g_bootToOnlineWantWifiView{ false };
		std::atomic<int32_t> g_activeMenuViewId{ -1 };
		std::atomic<uint32_t> g_activeMenuViewVtbl{ 0u };
		std::atomic<uint32_t> g_wifiHiddenBtnMask{ 0u };
		bool g_hasLayoutCtrlGetRootHandle = false;
		bool g_hasLumenMcDtor = false;
		std::atomic<uint32_t> g_pendingReplaceSceneNameVa{ 0 };
		bool g_pendingOnSimStartEngage = false;
		uint32_t g_unpausedTickCount = 0;
		bool g_pendingReturnToCss = false;
		bool g_pendingSaltyRunback = false;
		MatchSetup g_activeSetup{};
		MatchSetup g_queuedSetup{};
		uint8_t g_rememberedFighterId = 4u; // Mario CSS ID 4 (never Mii Brawler 0)
		uint8_t g_rememberedCostumeId = 0;
		bool g_hasRememberedPick = false;
		bool g_restoredPickThisVisit = false;
		bool g_restoredPickActive = false;
		std::string g_rememberedNameTag;
		std::atomic<uint64_t> g_activeMatchSeedAtomic{ 0 };
		std::array<bool, 3> g_prevInMatchPlus{};
		bool g_prevLocalNetPlus = false;
		bool g_hasRememberedKeyConfig = false;
		std::array<uint8_t, 60> g_rememberedKeyConfig{};
		bool g_testKeyConfigOverride = false;
		std::array<uint8_t, 60> g_testKeyConfig{};
		std::atomic<uint8_t> g_gcSlotMask{ 0u };
		std::atomic<uint8_t> g_activeHumanSlotMask{ 0u };
		std::atomic<uint8_t> g_activeLocalSource{ static_cast<uint8_t>(LocalPadSource::Vpad) };
		std::atomic<uint32_t> g_activeLocalGcPort{ 0u };
		std::atomic<uint32_t> g_lastPrimaryHoldCanonical{ 0u };
		std::atomic<uint32_t> g_pendingCssSfx{ 0u };
		int g_roomRulesTab = 0; // 0=RULES, 1=MORE RULES, 2=MATCH SETUP, 3=STAGE SWITCH, 4=ITEMS, 5=LOCAL
		int g_roomStageSwitchCursor = 0;
		std::string g_roomRulesToast;
		std::chrono::steady_clock::time_point g_roomRulesToastUntil{};
		std::string g_lastSyncedRulesSig;
		bool g_rulesSigInitialized = false;
		std::vector<BrawlOnlineCore::RoomRulesetEntry> g_availableRulesets;
		int g_selectedRulesetIdx = 0;
		int g_lastRoomLocalSlot = -1;
		uint32_t g_roomSlotTransitionFrame = 0;
		bool g_panelP1McForced = false;
		// Persistence state (flushed off-hook on OnFrameBoundary / Shutdown)
		std::string g_onlineDir;
		std::string g_loadedPickUid;
		bool g_loadedPickAttempted = false;
		bool g_pendingSavePick = false;
		uint8_t g_pendingSavePickFid = 0xFFu;
		uint8_t g_pendingSavePickCid = 0u;
		uint8_t g_lastSavedPickFid = 0xFFu;
		uint8_t g_lastSavedPickCid = 0u;
		std::string g_lastSavedPickUid;
		// Pending kVaCommitSlotEntry requests issued outside PoyoBridge hook context (e.g. START auto-drop, X/Y team shade)
		bool g_pendingLocalCommit = false;
		int g_pendingLocalCommitSlot = 0;
		uint8_t g_pendingLocalCommitFid = 0xFFu;
		uint8_t g_pendingLocalCommitCid = 0u;
		uint8_t g_pendingLocalCommitTeam = 0u;
		// Online menu logged-out / update-required banner
		bool g_onlineMenuBlockedNotice = false;
		std::string g_onlineMenuBannerText;
		std::chrono::steady_clock::time_point g_onlineMenuBannerUntil{};
		// Direct face2 Hold-A kick state
		int g_directKickHoldSlot = -1;
		int g_directKickHoldFrames = 0;
		// Room R-release guard (avoid cycling teams if R was part of L+R+A+START)
		bool g_roomShortcutRBlocked = false;
		uint32_t g_panelLumenDoc = 0;
		std::array<uint32_t, 4> g_panelNametagObj{};
		std::array<std::string, 4> g_panelTexts{};
		std::array<uint8_t, 4> g_panelPortraits{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };
		struct CommittedPanelState
		{
			uint8_t kind = 0xFFu;
			uint8_t fid = 0xFFu;
			uint8_t cid = 0xFFu;
			uint8_t team = 0xFFu;
			uint32_t mockVer = UINT32_MAX;
		};
		std::array<CommittedPanelState, 4> g_lastCommittedPanel{};
		std::array<bool, 4> g_prevRoomOccupied{};
		bool g_hasCommitSlotEntry = false;
		bool g_hasCssBtn03ClickRules = false;
		bool g_hasLumenMcCopyHandle = false;
		bool g_hasLumenMcSetVisible = false;
		bool g_hasLumenGetRoot = false;
		bool g_hasLumenWrapRoot = false;
		bool g_hasLumenReleaseRawRoot = false;
		bool g_hasLumenMcGetChildByPath = false;
		bool g_hasLayoutGetMovieClip = false;
		bool g_hasNativePopup = false;
		std::atomic<bool> g_inNativeRuleFlow{ false };
		std::atomic<bool> g_pendingOpenNativeRules{ false };
		enum class NativePopupPurpose : uint8_t
		{
			None = 0,
			OnlineMenuNotice = 1,
			RankedPingCheck = 2,
		};
		struct PendingNativePopup
		{
			bool valid = false;
			uint32_t kind = 0;
			uint32_t focusBtn = 0;
			std::string bodyUtf8;
			NativePopupPurpose purpose = NativePopupPurpose::None;
		};
		PendingNativePopup g_pendingNativePopup{};
		std::atomic<bool> g_nativePopupOpen{ false };
		std::atomic<bool> g_nativePopupDrainRelease{ false };
		NativePopupPurpose g_activeNativePopupPurpose = NativePopupPurpose::None;
		std::atomic<bool> g_pendingCloseNativePopup{ false };
		std::atomic<uint32_t> g_btn08Widget{ 0u };
		std::array<uint32_t, 4> g_panelNothingCtrWidgets{};
		uint32_t g_panelNothingCtrCount = 0u;
		std::array<uint32_t, 4> g_panelWinWidgets{};
		uint32_t g_panelWinCount = 0u;
		std::array<uint16_t, 4> g_panelLastWins{ 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu };
		uint32_t g_sssBottomBarHiddenCount = 0u;
		thread_local bool g_inCommitSlotEntry = false;
		thread_local bool g_inPanelTextWrite = false;
		struct SourceInputState
		{
			uint64_t lastTickFrame = UINT64_MAX;
			uint32_t prevHold = 0u;
			uint32_t prevDir = 0u;
			int dirHoldFrames = 0;
			int bHoldFramesWhileLocked = 0;
			bool lastFrameConsumedByModal = false;
		};
		std::array<SourceInputState, 3> g_srcInput{}; // 0=VPAD, 1=KPAD, 2=GC
		std::atomic<uint8_t> g_resetInputEdgesMask{ 0u };

		// Layer C: Search/mode HUD + Direct/Room code prompt state
		BrawlOnlineCore::SearchMode g_activeSearchMode = BrawlOnlineCore::SearchMode::Unranked;
		std::string g_activeConnectCode;
		bool g_pendingOnlineMenuIntent = false;
		bool g_pendingDirectPromptOnCss = false;
		std::chrono::steady_clock::time_point g_searchStartedAt{};
		CodePromptKind g_codePrompt = CodePromptKind::None;
		std::string g_codePromptError;
		std::string g_quickChatBanner;
		std::chrono::steady_clock::time_point g_quickChatUntil{};
		bool g_hasSceneReqSetName = false;
		bool g_hasMenuTearDown = false;
		bool g_hasPopScene = false;
		bool g_hasMenuSeqTransition = false;
		bool g_hasMenuBtnSeqUpdate = false;
		bool g_hasSetTeamRules = false;
		bool g_hasGetGameState = false;
		bool g_hasResolveAppState = false;
		bool g_hasStateLrasDone = false;
		std::atomic<bool> g_pendingMenuSeqToCss{ false };
		std::atomic<bool> g_pendingMenuViewExit{ false };
		// Test-only mock room state (zero effect unless smash4_mock_room_state is called)
		bool g_mockRoomActive = false;
		BrawlOnlineCore::RoomSnapshot g_mockRoomSnapshot{};
		// Per-panel Room CSS Lumen text bindings & live state tracking
		std::array<std::string, 4> g_lastPanelNameText{};
		std::array<std::string, 4> g_lastPanelStatusText{};
		struct PanelLumenBinding
		{
			uint32_t lumenDoc = 0;
			uint32_t textId = 0;
			uint32_t poolVa = 0;
			int8_t panelSlot = -1; // 0..3
			bool isStatus = false; // false = nameplate/pill, true = controller sub-label
		};
		std::vector<PanelLumenBinding> g_panelLumenBindings;
		std::unordered_set<std::string> g_loggedCssTextCalls;
		int8_t g_activePanelWidgetSlot = -1;
		int g_cssLastTeamModeApplied = -1; // -1=unknown, 0=FFA, 1=Teams
		uint32_t g_liveAppStateVa = 0;     // Resolved via sub_02868080(sub_0300266C(0x104D162C))
		uint32_t g_cssMockVersion = 0;
		uint32_t g_cssLastMockVersionApplied = 0;
		uint8_t g_lastReportedRoomCoinFid = 0xFF;
		uint8_t g_lastReportedRoomCoinCid = 0;
		bool g_lastReportedRoomCoinPlaced = false;
		bool g_lastReportedRoomReady = false;
		bool g_pendingRoomKickSync = false;
		// Milestone 3 & Full Online CSS state: Rooms, Stage Striking, QuickChat, Controller Keypad & CSS Lock
		bool g_onlineCssSession = false;
		bool g_onCssLive = false;
		bool g_cssAutoJoinedThisEntry = false;
		bool g_onlineCssLock = false;
		bool g_localCoinPlaced = false;
		uint8_t g_localLiveFighterId = 0xFF;
		uint8_t g_localLiveCostumeId = 0;
		uint32_t g_cssSceneThis = 0;
		uint32_t g_cssUpdateFrame = 0;
		bool g_cssReadyBannerShown = false;
		bool g_cssLumenTextDirty = false;
		bool g_cssMsbtRefreshPending = false;
		uint32_t g_cssLastSearchSecRendered = UINT32_MAX;
		bool g_cssHadTransientErrRendered = false;
		bool g_roomOptHasTeams = false;
		BrawlOnlineCore::RoomTeamsMode g_roomOptTeamsMode = BrawlOnlineCore::RoomTeamsMode::Ffa;
		bool g_roomOptHasVis = false;
		BrawlOnlineCore::RoomVisibility g_roomOptVisibility = BrawlOnlineCore::RoomVisibility::Public;
		std::string g_cssLastRoomRenderKey;

		BrawlOnlineCore::RoomSnapshot GetEffectiveRoomSnapshot()
		{
			{
				std::lock_guard lk(g_mtx);
				if (g_mockRoomActive)
					return g_mockRoomSnapshot;
			}
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				return BrawlOnlineCore::GetRoomSnapshot();
			return {};
		}

		// True room slot ordering (panelIdx == roomSlot), matching PPOnline so P1..P4 match identically on every screen.
		int RoomSlotToPanelIdx(const BrawlOnlineCore::RoomSnapshot&, int roomSlot) noexcept
		{
			return (roomSlot >= 0 && roomSlot < 4) ? roomSlot : -1;
		}

		int PanelIdxToRoomSlot(const BrawlOnlineCore::RoomSnapshot&, int panelIdx) noexcept
		{
			return (panelIdx >= 0 && panelIdx < 4) ? panelIdx : -1;
		}

		std::string BuildNonRoomPanelDisplayName(int panelIdx);

		std::string BuildPanelDisplayName(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, bool localReady)
		{
			const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
			if (rslot < 0 || rslot >= static_cast<int>(rm.slots.size()))
				return "OPEN";
			const auto& sl = rm.slots[rslot];
			if (!sl.occupied)
				return sl.open ? "OPEN" : "CLOSED";
			std::string baseName;
			if (!sl.name.empty())
				baseName = sl.name.substr(0, 10);
			else if (rslot == rm.localSlot)
			{
				const auto acc = (BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetAccountInfo() : BrawlOnlineCore::AccountInfo{};
				if (acc.loggedIn && !acc.displayName.empty())
					baseName = acc.displayName.substr(0, 10);
			}
			if (baseName.empty())
				baseName = "Player " + std::to_string(rslot + 1);
			if (sl.sittingOut)
				return baseName + " (SIT OUT)";
			if (sl.watching)
				return baseName + " (WATCH)";
			const bool isRdy = (rslot == rm.localSlot) ? localReady : sl.ready;
			if (isRdy)
				return baseName + " [RDY]";
			if (sl.host)
				return baseName + " \xE2\x98\x85";
			return baseName;
		}

		std::string BuildPanelStatusText(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, bool localReady, bool localCoinPlaced)
		{
			const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
			if (rslot < 0 || rslot >= static_cast<int>(rm.slots.size()))
				return "OPEN";
			const auto& sl = rm.slots[rslot];
			if (!sl.occupied)
				return sl.open ? "OPEN" : "CLOSED";
			if (sl.sittingOut)
				return "SIT OUT";
			if (sl.watching)
				return "WATCHING";
			if (sl.inGame)
				return "BRAWLING...";
			if (rslot == rm.localSlot)
				return localReady ? "READY" : (localCoinPlaced ? "CHOOSING..." : "PICK FIGHTER");
			return sl.ready ? "READY" : "CHOOSING...";
		}

		bool g_inRoomSessionMode = false;

		bool ReadLocalCssKeyConfig(std::array<uint8_t, 60>& kcOut, std::string& tagUtf8Out) noexcept
		{
			kcOut.fill(0);
			tagUtf8Out.clear();
			int localSlot = 0;
			{
				std::lock_guard lk(g_mtx);
				if (g_inRoomSessionMode)
				{
					const auto rm = g_mockRoomActive ? g_mockRoomSnapshot
						: ((BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{});
					if (rm.localSlot >= 0 && rm.localSlot < 4)
						localSlot = rm.localSlot;
				}
			}
			const uint32_t padEntry = kVaAppState + 0xB58u + static_cast<uint32_t>(localSlot) * 12u;
			if (!memory_isAddressRangeAccessible(padEntry + 2u, 1u))
				return false;
			const uint8_t kcIdx = ReadU8(padEntry + 1u);
			if (kcIdx >= 120u)
				return false;
			const uint32_t table = ReadBE32(kVaNameTagTablePtr);
			const uint32_t entryVa = table + static_cast<uint32_t>(kcIdx) * kNameTagEntryStride;
			if (table < 0x10000000u || !memory_isAddressRangeAccessible(entryVa, kNameTagKeyConfigOff + 60u))
				return false;
			std::memcpy(kcOut.data(), memory_getPointerFromVirtualOffset(entryVa + kNameTagKeyConfigOff), 60u);
			// Decode up to 10 UTF-16BE characters at entryVa + 0x00 into ASCII/UTF-8 tag name.
			for (uint32_t i = 0; i < 10u; ++i)
			{
				const uint16_t ch = ReadBE16(entryVa + i * 2u);
				if (ch == 0u)
					break;
				if (ch >= 0x20u && ch < 0x7Fu)
					tagUtf8Out.push_back(static_cast<char>(ch));
				else if (ch < 0x800u)
				{
					tagUtf8Out.push_back(static_cast<char>(0xC0u | (ch >> 6)));
					tagUtf8Out.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
				}
			}
			return true;
		}
		struct BoundLumenText
		{
			uint32_t lumenDoc = 0;
			uint32_t textId = 0;
			uint32_t poolVa = 0;
		};
		std::vector<BoundLumenText> g_cssBoundLumenTexts;
		bool g_roomLocalReady = false;
		bool g_wasOnCss = false;
		bool g_inTwosPartyMode = false;
		bool g_directPeerConnected = false;
		std::string g_directOpponentName;
		std::string g_rankedOpponentName;
		bool g_roomBarFocused = false;
		int g_roomBarFocusIdx = 0; // 0=Rules, 1=Teams, 2=Vis, 3=SitOut, 4..7=Slots P1..P4
		int g_roomKickHoldFrames = 0;
		int g_roomKickHoldSlot = -1;
		RoomRulesConfig g_roomRules{};
		int g_withFriendsCursor = 0;
		int g_roomRulesCursor = 0;
		int g_pingPopupCursor = 1;
		int g_pingPopupGuardFrames = 0;
		std::string g_keypadSuggestionFull;
		std::string g_keypadGhostSuffix;
		uint32_t g_keypadSuggestIndex = 0u;

		bool GetRoomRuleOverridesForMatch(uint8_t& styleOut, uint8_t& damageRatioOut, uint8_t& itemFreqOut,
		                                  bool& scoreDispOut, bool& damageGaugeOut, bool& pauseNormOut) noexcept
		{
			std::lock_guard lk(g_mtx);
			if (!g_inRoomSessionMode)
				return false;
			styleOut = g_roomRules.style;
			damageRatioOut = g_roomRules.damageRatio;
			itemFreqOut = g_roomRules.itemFrequency;
			scoreDispOut = g_roomRules.scoreDisplay;
			damageGaugeOut = g_roomRules.damageGauge;
			pauseNormOut = g_roomRules.pauseNormal;
			return true;
		}

		// Wave 2: Saved offline rules, Ranked ping check (S4PG), Char-First Pick, Desync recovery, Pause hint & Chat
		struct SavedOfflineRules
		{
			bool saved = false;
			std::array<uint8_t, 0x18> live{};
			std::array<uint8_t, 0x18> backup{};
			std::array<uint8_t, 0x10> items{};
			uint32_t globalMode = 0;
		};
		SavedOfflineRules g_savedOfflineRules{};

		std::atomic<uint32_t> g_pingCheckThresholdMs{ 180u };
		bool g_pingCheckActive = false;
		uint32_t g_pingCheckMeasuredMs = 0;
		uint8_t g_pingCheckMyAnswer = 0;   // 0=none, 1=play, 2=cancel
		uint8_t g_pingCheckPeerAnswer = 0; // 0=none, 1=play, 2=cancel
		std::chrono::steady_clock::time_point g_pingCheckOpenedAt{};
		BrawlOnlineCore::MatchHandover g_pingCheckHandover{};
		MatchSetup g_pingCheckSetup{};
		bool g_pingCheckEnableCharPick = false;
		bool g_pingCheckSkipStageStrike = false;

		bool g_charPickActive = false;
		bool g_charPickMyLocked = false;
		bool g_charPickPeerLocked = false;
		int g_charPickWinnerSlot = -1; // -1 = Game 1 blind, >=0 = Game 2+ winner-first
		uint8_t g_charPickPeerFighter = 0xFF;
		uint8_t g_charPickPeerCostume = 0;
		std::string g_charPickPeerName;
		std::chrono::steady_clock::time_point g_charPickDeadline{};
		BrawlOnlineCore::MatchHandover g_charPickHandover{};
		bool g_charPickSkipStageStrike = false;
		bool g_pendingEnableCharPick = false;
		bool g_pendingSkipPingCheck = false;
		bool g_injectedEnableCharPick = false;
		bool g_injectedSkipPingCheck = false;

		std::string BuildNonRoomPanelDisplayName(int panelIdx)
		{
			if (panelIdx == 0)
			{
				std::string tag;
				{
					std::lock_guard lk(g_mtx);
					tag = g_rememberedNameTag;
				}
				if (!tag.empty())
					return tag;
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					const auto acc = BrawlOnlineCore::GetAccountInfo();
					if (acc.loggedIn && !acc.displayName.empty())
						return acc.displayName;
				}
				return "Player 1";
			}
			if (panelIdx == 1)
			{
				std::lock_guard lk(g_mtx);
				if (g_inTwosPartyMode)
					return "A: Enter Code";
				if (g_charPickActive && !g_charPickPeerName.empty())
					return g_charPickPeerName;
				if (g_directPeerConnected && !g_directOpponentName.empty())
					return g_directOpponentName;
				if (!g_rankedOpponentName.empty())
					return g_rankedOpponentName;
				return {};
			}
			return {};
		}

		bool g_desyncDetectedInGame = false;
		int g_desyncCountdownFrames = 0;
		uint32_t g_desyncRecoveryCount = 0;
		std::atomic<bool> g_testDesyncTrigger{ false };
		std::atomic<int> g_pauseQuitHintFrames{ 0 };
		uint64_t g_lastChatSerial = 0;
		uint64_t g_lastSeenChatLineId = 0;
		std::string g_keypadText;
		int g_keypadRow = 0;
		int g_keypadCol = 0;
		bool g_keypadOpenedFromCss = false;
		std::vector<std::string> g_recentCodes;
		int g_recentCodeIdx = 0;
		std::string g_onlineCssTransientError;
		std::chrono::steady_clock::time_point g_onlineCssErrorUntil{};
		// Controller edge/repeat tracking (deduplicated once per bootSwapCount)
		uint64_t g_lastVpadTickFrame = UINT64_MAX;
		bool g_pendingReturnToMenusFromLocked = false;
		uint8_t g_lastLauncherJoinSeq = 0;
		uint8_t g_lastLauncherCreateSeq = 0;
		uint8_t g_lastLauncherDirectSeq = 0;
		bool g_launcherSeqInitialized = false;
		uint32_t g_stageSelectCtorHits = 0;
		uint32_t g_friendListCtorHits = 0;
		uint32_t g_disabledBtnBlockHits = 0;
		uint32_t g_cssOfflineBtnSuppressedHits = 0;
		uint32_t g_cssOfflineExitBlockedHits = 0;
		uint8_t g_lastObservedStageId = 0xFF;
		std::string g_activeMatchId;
		uint32_t g_activeGameNumber = 0;
		std::string g_lastReportedRoomScene;
		uint8_t g_lastReportedRoomScreen = 0xFF;

		// Layer C Phase 4: MatchResult winner tracking, Bo3 progression, LRAS & disconnect state
		struct MatchResultPlayer
		{
			int8_t kind = 2; // 2 = Empty/skip
			uint16_t stocks = 0;
			uint8_t rank = 0xFF;
			uint32_t kos = 0;
			uint32_t falls = 0;
			uint16_t sds = 0;
			uint32_t elimFrame = 0;
		};
		struct MatchResultSummary
		{
			bool valid = false;
			bool isTeamBattle = false;
			uint8_t numWinners = 0;
			uint8_t winnerSlot = 0xFF;
			uint8_t winnerTeam = 0xFF;
			uint8_t displayWinnerSlot = 0xFF;
			uint8_t lastPlaceSlot = 0xFF;
			uint32_t gameNumber = 0;
			std::array<MatchResultPlayer, 8> players{};
		};
		MatchResultSummary g_lastMatchResult{};
		std::array<uint16_t, 8> g_setWins{};
		uint32_t g_recordedResultForGame = 0;
		bool g_hasActiveHandover = false;
		BrawlOnlineCore::MatchHandover g_activeHandover{};
		bool g_hasInjectedTestHandover = false;
		bool g_injectedSkipStageStrike = false;
		BrawlOnlineCore::MatchHandover g_injectedTestHandover{};
		bool g_pendingBo3NextGame = false;
		bool g_pendingClearHandoverOnReturn = false;
		bool g_pendingReenterStageSelectAfterCss = false;
		std::atomic<bool> g_pendingLrasAbort{ false };
		std::atomic<bool> g_pendingMeleeAbortFlags{ false };
		std::atomic<bool> g_loggedUnpausedAbort{ false };
		std::atomic<bool> g_loggedLrasFadeAbort{ false };
		std::atomic<bool> g_abortingToCss{ false };
		std::atomic<uint32_t> g_battleCtrlThis{ 0 };
		std::atomic<uint32_t> g_matchCtrlThis{ 0 };

		struct GameplayTraceEntry
		{
			int32_t frame = -1;
			uint32_t checksum = 0;
			std::string desc;
		};
		std::mutex g_gpTraceMtx;
		std::array<GameplayTraceEntry, 64> g_gpTraceRing{};
		int32_t g_lastLoggedChkFrame = -1;

		void Fnv1aMixU8(uint32_t& h, uint8_t v) noexcept
		{
			h ^= static_cast<uint32_t>(v);
			h *= 0x01000193u;
		}

		void Fnv1aMixBE32(uint32_t& h, uint32_t v) noexcept
		{
			Fnv1aMixU8(h, static_cast<uint8_t>((v >> 24) & 0xFFu));
			Fnv1aMixU8(h, static_cast<uint8_t>((v >> 16) & 0xFFu));
			Fnv1aMixU8(h, static_cast<uint8_t>((v >> 8) & 0xFFu));
			Fnv1aMixU8(h, static_cast<uint8_t>(v & 0xFFu));
		}

		float BitsToFloat(uint32_t bits) noexcept
		{
			float f = 0.0f;
			std::memcpy(&f, &bits, sizeof(f));
			return f;
		}

		uint32_t SnapshotGameplayState(std::string& descOut)
		{
			const uint32_t matchCtrl = g_matchCtrlThis.load(std::memory_order_acquire);
			uint32_t remainingFrames = 0;
			uint32_t liveMatchFrame = 0;
			if (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x310u, 0x18u))
			{
				remainingFrames = ReadBE32(matchCtrl + 0x310u); // Timer+0x04: live countdown frames (verified in sub_02FCF324 & sub_02FCF688)
				liveMatchFrame = ReadBE32(matchCtrl + 0x314u);  // Timer+0x08: elapsed match frames
			}
			uint32_t prng[4]{};
			for (uint32_t i = 0; i < 4; ++i)
				prng[i] = ReadBE32(kVaMasterPrng + i * 4u);

			uint32_t h = 0x811C9DC5u;
			Fnv1aMixBE32(h, remainingFrames);
			Fnv1aMixBE32(h, liveMatchFrame);
			for (uint32_t i = 0; i < 4; ++i)
				Fnv1aMixBE32(h, prng[i]);

			uint32_t slotCount = 0;
			const uint32_t mgr = ReadBE32(kVaFighterManagerPtr);
			if (mgr >= 0x10000000u && memory_isAddressRangeAccessible(mgr, 0x48u))
				slotCount = std::min<uint32_t>(ReadBE32(mgr + 0x18u), 8u);
			Fnv1aMixBE32(h, slotCount);

			char buf[768];
			int pos = std::snprintf(buf, sizeof(buf),
				"liveF=%u tmr=%.2f prng=%08x:%08x:%08x:%08x slots=%u",
				liveMatchFrame, static_cast<float>(remainingFrames) / 60.0f, prng[0], prng[1], prng[2], prng[3], slotCount);
			if (pos < 0)
				pos = 0;

			for (uint32_t slot = 0; slot < slotCount; ++slot)
			{
				uint8_t valid = 0;
				uint8_t subIdx = 0;
				uint8_t stateByte = 0;
				uint32_t x = 0, y = 0, z = 0, lr = 0;
				const uint32_t entry = ReadBE32(mgr + 0x24u + slot * 4u);
				if (entry >= 0x10000000u && memory_isAddressRangeAccessible(entry + 0x14F0u, 1u) &&
				    memory_isAddressRangeAccessible(entry + 0xDC0u, 16u))
				{
					subIdx = ReadU8(entry + 0x14E9u);
					if (subIdx >= 4u)
						subIdx = 0u;
					stateByte = ReadU8(entry + 0x14EFu);
					const uint32_t fighter = ReadBE32(entry + 0xDC0u + subIdx * 4u);
					if (fighter >= 0x10000000u && memory_isAddressRangeAccessible(fighter + 0x0Cu, 4u))
					{
						const uint32_t modAcc = ReadBE32(fighter + 0x0Cu);
						if (modAcc >= 0x10000000u && memory_isAddressRangeAccessible(modAcc + 0x18u, 4u))
						{
							const uint32_t posture = ReadBE32(modAcc + 0x18u);
							if (posture >= 0x10000000u && memory_isAddressRangeAccessible(posture + 0x1Cu, 12u) &&
							    memory_isAddressRangeAccessible(posture + 0x60u, 4u))
							{
								valid = 1;
								x = ReadBE32(posture + 0x1Cu);
								y = ReadBE32(posture + 0x20u);
								z = ReadBE32(posture + 0x24u);
								lr = ReadBE32(posture + 0x60u);
							}
						}
					}
				}
				Fnv1aMixU8(h, valid);
				Fnv1aMixU8(h, subIdx);
				Fnv1aMixU8(h, stateByte);
				Fnv1aMixBE32(h, x);
				Fnv1aMixBE32(h, y);
				Fnv1aMixBE32(h, z);
				Fnv1aMixBE32(h, lr);
				if (pos < static_cast<int>(sizeof(buf)) - 72)
				{
					int n = 0;
					if (valid)
					{
						n = std::snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
							" [%u:st=%u x=%.2f y=%.2f z=%.2f lr=%.1f]",
							slot, static_cast<unsigned>(stateByte),
							BitsToFloat(x), BitsToFloat(y), BitsToFloat(z), BitsToFloat(lr));
					}
					else
					{
						n = std::snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
							" [%u:inv]", slot);
					}
					if (n > 0)
						pos += n;
				}
			}
			descOut.assign(buf, static_cast<size_t>(std::min<int>(pos, static_cast<int>(sizeof(buf)) - 1)));
			return h;
		}
		std::atomic<uint32_t> g_lastInMatchVpadHold{ 0 };
		uint64_t g_abortReturnDeadlineFrame = 0;
		int g_lrasHoldFrames = 0;
		uint64_t g_lrasLastSimFrame = UINT64_MAX;
		bool g_peerDisconnectedLatched = false;
		int g_disconnectCountdownFrames = 0;
		bool g_finalizeWinnerSeen = false;
		bool g_matchEndedSeen = false;

		// Layer C Phase 3: Native StageSelectScene stage striking & real-time P2P "S4SS" UDP sync state
		std::atomic<bool> g_inOnlineStageStrike{ false };
		std::atomic<bool> g_pendingEnterStageSelect{ false };
		std::atomic<bool> g_sssLocksDirty{ false };
		std::atomic<int> g_sssPendingSfx{ -1 };
		uint32_t g_sssSceneThis = 0;
		uint32_t g_sssIconGridPtr = 0;
		uint32_t g_sssHeaderDoc = 0;
		uint32_t g_sssHeaderTextId = 0;
		uint32_t g_sssHeaderPoolSlot = UINT32_MAX;
		std::string g_sssLastHeaderText;
		std::string g_sssLastTimerText;
		bool g_sssDumpedStageTable = false;
		std::unordered_set<uint32_t> g_sssLoggedMaxPIds;
		std::unordered_set<std::string> g_sssLoggedTitleTexts;
		std::unordered_set<std::string> g_sssLoggedUtf16Texts;
		bool g_logMsbtLabels = false;
		bool g_hasBuildMatchFromCss = false;
		bool g_hasStateStackReplaceTop = false;
		bool g_hasEnterState2 = false;
		bool g_hasLumenSetTextUtf16BySlot = false;
		bool g_hasUiSfxPlay = false;
		bool g_hasUiSfxRelease = false;
		bool g_hasLumenMcGetChild = false;
		bool g_hasLumenMcSetLabel = false;
		bool g_hasLumenMcGotoAndStop = false;
		bool g_hasLumenMcReleaseHandle = false;
		bool g_hasPendingNetHandover = false;
		BrawlOnlineCore::MatchHandover g_pendingNetHandover{};
		uint32_t g_sssIllegalClickRejects = 0;

		struct alignas(4) StageStrikePacket
		{
			char magic[4];            // "S4SS"
			uint8_t version;          // 2
			uint8_t actorSlot;        // local actor slot (0..3)
			uint8_t actionCount;      // total actions recorded (0..16)
			uint8_t flags;            // reserved flags
			uint32_t matchIdHash;     // FNV-1a 32-bit of matchId
			uint32_t gameNum;         // 1-based game number
			uint8_t actionStages[16]; // ordered flat sequence of uiStageIds
			uint8_t actionActors[16]; // corresponding actorSlot for each action
			uint8_t hoverStageId;     // currently hovered uiStageId (0xFF=unknown)
			uint8_t isOmega;          // 1 if local cursor in Omega mode
			int16_t cursorX;          // optional normalized cursor X
			int16_t cursorY;          // optional normalized cursor Y
			uint8_t fighterIds[4];    // active fighter IDs for SSS pick cards
			uint8_t costumeIds[4];    // active costume IDs
			uint8_t dsrStageId;       // DSR locked stage (0xFF=none)
			uint8_t pad;
		};
		static_assert(sizeof(StageStrikePacket) == 64);

		struct alignas(4) PreMatchPacket
		{
			char magic[4];           // "S4MS"
			uint8_t version;         // 1
			uint8_t slot;            // 0..7
			uint8_t fighterId;
			uint8_t costumeId;
			uint8_t hasKeyConfig;
			uint8_t stageVote;
			uint8_t reserved[2];     // reserved[0]: controllerType (0=VPAD/Pro, 1=GC); reserved[1]: bit0=charPickLocked, bit1=isCharPickSync
			uint8_t keyConfig[60];
			char nametag[16];
		};
		static_assert(sizeof(PreMatchPacket) == 88);

		struct alignas(4) PingProbePacket
		{
			char magic[4];          // "S4PG"
			uint8_t version;        // 1
			uint8_t kind;           // 0=ping, 1=pong, 2=summary/answer
			uint8_t slot;           // 0..3
			uint8_t answer;         // 0=none, 1=play, 2=cancel
			uint32_t matchIdHash;
			uint32_t seq;
			uint32_t reportedRttMs;
		};
		static_assert(sizeof(PingProbePacket) == 20);

		struct RemoteSssHover
		{
			bool valid = false;
			uint8_t stageId = 0xFF;
			uint8_t isOmega = 0;
			int16_t cursorX = 0;
			int16_t cursorY = 0;
		};
		std::array<RemoteSssHover, 4> g_s4ssRemoteHover{};
		std::atomic<uint8_t> g_s4ssLocalHoverStage{ 0xFF };
		std::atomic<uint8_t> g_s4ssLocalIsOmega{ 0 };
		uint32_t g_s4ssFrameTick = 0;

		using UdpAddr = std::pair<sockaddr_storage, socklen_t>;

		bool ResolveUdpEndpoint(const std::string& rawIp, uint16_t port, bool sockIsV6, sockaddr_storage& out, socklen_t& outLen) noexcept
		{
			if (rawIp.empty() || port == 0)
				return false;
			std::string ip = rawIp;
			if (ip.size() >= 2 && ip.front() == '[' && ip.back() == ']')
				ip = ip.substr(1, ip.size() - 2);
			std::memset(&out, 0, sizeof(out));
			in6_addr v6{};
			if (::inet_pton(AF_INET6, ip.c_str(), &v6) == 1)
			{
				if (!sockIsV6)
					return false;
				auto* s6 = reinterpret_cast<sockaddr_in6*>(&out);
				s6->sin6_family = AF_INET6;
				s6->sin6_port = htons(port);
				s6->sin6_addr = v6;
				outLen = sizeof(sockaddr_in6);
				return true;
			}
			in_addr v4{};
			if (::inet_pton(AF_INET, ip.c_str(), &v4) == 1)
			{
				if (sockIsV6)
				{
					auto* s6 = reinterpret_cast<sockaddr_in6*>(&out);
					s6->sin6_family = AF_INET6;
					s6->sin6_port = htons(port);
					s6->sin6_addr.s6_addr[10] = 0xFF;
					s6->sin6_addr.s6_addr[11] = 0xFF;
					std::memcpy(s6->sin6_addr.s6_addr + 12, &v4.s_addr, 4);
					outLen = sizeof(sockaddr_in6);
				}
				else
				{
					auto* s4 = reinterpret_cast<sockaddr_in*>(&out);
					s4->sin_family = AF_INET;
					s4->sin_port = htons(port);
					s4->sin_addr = v4;
					outLen = sizeof(sockaddr_in);
				}
				return true;
			}
			return false;
		}

		SOCKET OpenDualStackUdpSocket(uint16_t localPort, bool& isV6Out) noexcept
		{
			isV6Out = false;
			SOCKET sock = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
			if (sock != INVALID_SOCKET)
			{
				int reuse = 1;
				::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
				int v6only = 0;
				::setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
				sockaddr_in6 bindAddr6{};
				bindAddr6.sin6_family = AF_INET6;
				bindAddr6.sin6_addr = in6addr_any;
				bindAddr6.sin6_port = htons(localPort);
				if (::bind(sock, reinterpret_cast<const sockaddr*>(&bindAddr6), sizeof(bindAddr6)) == 0)
				{
					isV6Out = true;
#if BOOST_OS_LINUX || BOOST_OS_MACOS || BOOST_OS_BSD
					::fcntl(sock, F_SETFL, O_NONBLOCK);
#endif
					return sock;
				}
				closesocket(sock);
			}
			sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (sock == INVALID_SOCKET)
				return INVALID_SOCKET;
			int reuse = 1;
			::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
			sockaddr_in bindAddr{};
			bindAddr.sin_family = AF_INET;
			bindAddr.sin_addr.s_addr = INADDR_ANY;
			bindAddr.sin_port = htons(localPort);
			if (::bind(sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) != 0)
			{
				closesocket(sock);
				return INVALID_SOCKET;
			}
#if BOOST_OS_LINUX || BOOST_OS_MACOS || BOOST_OS_BSD
			::fcntl(sock, F_SETFL, O_NONBLOCK);
#endif
			return sock;
		}

		void AppendPlayerEndpoints(const BrawlOnlineCore::MatchedPlayer& p, bool sockIsV6, std::vector<UdpAddr>& out) noexcept
		{
			sockaddr_storage a{};
			socklen_t al = 0;
			if (!p.endpointIp.empty() && p.endpointPort != 0 && ResolveUdpEndpoint(p.endpointIp, p.endpointPort, sockIsV6, a, al))
				out.emplace_back(a, al);
			if (!p.endpointIp6.empty() && p.endpointPort6 != 0 &&
			    (p.endpointIp6 != p.endpointIp || p.endpointPort6 != p.endpointPort) &&
			    ResolveUdpEndpoint(p.endpointIp6, p.endpointPort6, sockIsV6, a, al))
				out.emplace_back(a, al);
		}

		std::mutex g_s4pgMtx;
		SOCKET g_s4pgSock = INVALID_SOCKET;
		std::vector<UdpAddr> g_s4pgRemotes;
		uint32_t g_s4pgMatchHash = 0;
		int g_s4pgLocalSlot = 0;

		std::mutex g_s4cpMtx;
		SOCKET g_s4cpSock = INVALID_SOCKET;
		std::vector<std::pair<int, UdpAddr>> g_s4cpRemotes;
		std::chrono::steady_clock::time_point g_s4cpNextSend{};

		void CloseS4pgSocket() noexcept
		{
			std::lock_guard lk(g_s4pgMtx);
			if (g_s4pgSock != INVALID_SOCKET)
			{
				closesocket(g_s4pgSock);
				g_s4pgSock = INVALID_SOCKET;
			}
			g_s4pgRemotes.clear();
			g_s4pgMatchHash = 0;
		}

		void CloseS4cpSocket() noexcept
		{
			std::lock_guard lk(g_s4cpMtx);
			if (g_s4cpSock != INVALID_SOCKET)
			{
				closesocket(g_s4cpSock);
				g_s4cpSock = INVALID_SOCKET;
			}
			g_s4cpRemotes.clear();
		}

		void SendS4pgAnswer(uint8_t answer, uint32_t rttMs) noexcept
		{
			std::lock_guard lk(g_s4pgMtx);
			if (g_s4pgSock == INVALID_SOCKET || g_s4pgRemotes.empty())
				return;
			PingProbePacket pkt{};
			std::memcpy(pkt.magic, "S4PG", 4);
			pkt.version = 1;
			pkt.kind = 2;
			pkt.slot = static_cast<uint8_t>(std::clamp(g_s4pgLocalSlot, 0, 3));
			pkt.answer = answer;
			pkt.matchIdHash = g_s4pgMatchHash;
			pkt.reportedRttMs = rttMs;
			for (const auto& [ra, ral] : g_s4pgRemotes)
				::sendto(g_s4pgSock, reinterpret_cast<const char*>(&pkt), sizeof(pkt), 0,
				         reinterpret_cast<const sockaddr*>(&ra), ral);
		}

		std::mutex g_s4ssMtx;
		SOCKET g_s4ssSock = INVALID_SOCKET;
		std::vector<UdpAddr> g_s4ssRemotes;
		uint32_t g_s4ssMatchHash = 0;
		int g_s4ssLocalSlot = 0;
		std::chrono::steady_clock::time_point g_s4ssNextSend{};

		void CloseS4ssSocket() noexcept
		{
			{
				std::lock_guard lk(g_s4ssMtx);
				if (g_s4ssSock != INVALID_SOCKET)
				{
					closesocket(g_s4ssSock);
					g_s4ssSock = INVALID_SOCKET;
				}
				g_s4ssRemotes.clear();
				g_s4ssMatchHash = 0;
			}
			std::lock_guard lk(g_mtx);
			g_s4ssRemoteHover = {};
		}

		void StartS4ssSocket(uint16_t localPort, int localSlot, const std::vector<BrawlOnlineCore::MatchedPlayer>& players,
		                     uint32_t matchHash) noexcept
		{
			CloseS4ssSocket();
			if (localPort == 0)
				return;

			bool isV6 = false;
			SOCKET sock = OpenDualStackUdpSocket(localPort, isV6);
			if (sock == INVALID_SOCKET)
			{
				cemuLog_log(LogType::Force, "[Smash4S4SS] Failed to bind UDP port {} for Stage Striking sync", localPort);
				return;
			}
			std::vector<UdpAddr> remotes;
			for (const auto& p : players)
			{
				if (p.isLocal || p.isBot)
					continue;
				AppendPlayerEndpoints(p, isV6, remotes);
			}
			if (remotes.empty())
			{
				closesocket(sock);
				return;
			}
			std::lock_guard lk(g_s4ssMtx);
			g_s4ssSock = sock;
			g_s4ssRemotes = std::move(remotes);
			g_s4ssMatchHash = matchHash;
			g_s4ssLocalSlot = std::clamp(localSlot, 0, 3);
			g_s4ssNextSend = std::chrono::steady_clock::now();
			cemuLog_log(LogType::Force, "[Smash4S4SS] Opened non-blocking UDP socket on port {} (slot={}, remotes={})",
				localPort, g_s4ssLocalSlot, g_s4ssRemotes.size());
		}

		void SendS4ssPacket() noexcept
		{
			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			if (!ss.active)
				return;
			const auto actions = BrawlOnlineCore::StageSetupGetActions();
			StageStrikePacket pkt{};
			std::memcpy(pkt.magic, "S4SS", 4);
			pkt.version = 2;
			pkt.gameNum = ss.game;
			pkt.actionCount = static_cast<uint8_t>(std::min<size_t>(actions.size(), 16));
			for (uint8_t i = 0; i < pkt.actionCount; ++i)
			{
				pkt.actionActors[i] = actions[i].actorSlot;
				pkt.actionStages[i] = actions[i].stageId;
			}
			pkt.hoverStageId = g_s4ssLocalHoverStage.load(std::memory_order_relaxed);
			pkt.isOmega = g_s4ssLocalIsOmega.load(std::memory_order_relaxed);
			pkt.dsrStageId = !ss.dsrLocked.empty() ? ss.dsrLocked[0] : 0xFFu;
			{
				std::lock_guard lk(g_mtx);
				for (int s = 0; s < 4; ++s)
				{
					pkt.fighterIds[s] = g_activeSetup.players[s].active ? g_activeSetup.players[s].fighterId : 0xFFu;
					pkt.costumeIds[s] = g_activeSetup.players[s].costumeId;
				}
			}

			std::lock_guard lk(g_s4ssMtx);
			if (g_s4ssSock == INVALID_SOCKET || g_s4ssRemotes.empty())
				return;
			pkt.actorSlot = static_cast<uint8_t>(g_s4ssLocalSlot);
			pkt.matchIdHash = g_s4ssMatchHash;
			for (const auto& [ra, ral] : g_s4ssRemotes)
				::sendto(g_s4ssSock, reinterpret_cast<const char*>(&pkt), sizeof(pkt), 0,
				         reinterpret_cast<const sockaddr*>(&ra), ral);
			g_s4ssNextSend = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
		}

		bool PumpS4ssSocket() noexcept
		{
			bool anyApplied = false;
			bool shouldSend = false;
			SOCKET sock = INVALID_SOCKET;
			uint32_t matchHash = 0;
			{
				std::lock_guard lk(g_s4ssMtx);
				sock = g_s4ssSock;
				matchHash = g_s4ssMatchHash;
				if (sock != INVALID_SOCKET && std::chrono::steady_clock::now() >= g_s4ssNextSend)
					shouldSend = true;
			}
			if (sock == INVALID_SOCKET)
				return false;
			if (shouldSend)
				SendS4ssPacket();

			const auto cur = BrawlOnlineCore::StageSetupCurrent();
			if (!cur.active)
				return false;

			for (int iter = 0; iter < 16; ++iter)
			{
				StageStrikePacket rx{};
				sockaddr_storage from{};
				socklen_t fromLen = sizeof(from);
				const int n = ::recvfrom(sock, reinterpret_cast<char*>(&rx), sizeof(rx), 0,
				                         reinterpret_cast<sockaddr*>(&from), &fromLen);
				if (n != static_cast<int>(sizeof(rx)))
					break;
				if (std::memcmp(rx.magic, "S4SS", 4) != 0 || rx.version != 2 ||
				    rx.matchIdHash != matchHash || rx.gameNum != cur.game || rx.actionCount > 16)
					continue;

				if (rx.actorSlot < 4)
				{
					std::lock_guard lk(g_mtx);
					g_s4ssRemoteHover[rx.actorSlot] = {
						rx.hoverStageId != 0xFFu,
						rx.hoverStageId,
						rx.isOmega,
						rx.cursorX,
						rx.cursorY
					};
				}

				const auto localActions = BrawlOnlineCore::StageSetupGetActions();
				if (rx.actionCount <= localActions.size())
					continue;
				for (uint8_t i = static_cast<uint8_t>(localActions.size()); i < rx.actionCount; ++i)
				{
					if (BrawlOnlineCore::StageSetupSyncRemoteAction(rx.actionActors[i], rx.actionStages[i]))
					{
						anyApplied = true;
						cemuLog_log(LogType::Force, "[Smash4S4SS] Applied remote action idx={} actor=P{} stage={}",
							i, static_cast<int>(rx.actionActors[i]) + 1, static_cast<int>(rx.actionStages[i]));
					}
					else
					{
						break;
					}
				}
			}
			return anyApplied;
		}

		std::string FormatSssHeaderText(const BrawlOnlineCore::StageSetupView& ss)
		{
			if (!ss.active)
				return "Stage Select";
			if (ss.decidedStage != 0xFFFF)
				return "Stage selected!";
			char buf[64]{};
			const char* actor = (ss.actorSlot == 1) ? "P2" : "P1";
			if (ss.type == BrawlOnlineCore::StageStepType::Strike)
			{
				if (ss.myTurn)
				{
					const char* verb = ss.isStriking ? "Strike" : "Ban";
					const char* noun = ss.isStriking ? ((ss.count == 1) ? "starter" : "starters")
					                                 : ((ss.count == 1) ? "stage" : "stages");
					std::snprintf(buf, sizeof(buf), "%s: %s %u %s (%us)",
						actor, verb, static_cast<unsigned>(ss.count), noun, static_cast<unsigned>(ss.seconds));
				}
				else
				{
					const char* verb = ss.isStriking ? "strike" : "ban";
					std::snprintf(buf, sizeof(buf), "Wait for %s to %s (%us)",
						actor, verb, static_cast<unsigned>(ss.seconds));
				}
			}
			else if (ss.type == BrawlOnlineCore::StageStepType::Pick)
			{
				if (ss.myTurn)
					std::snprintf(buf, sizeof(buf), "%s: Counterpick stage (%us)", actor, static_cast<unsigned>(ss.seconds));
				else
					std::snprintf(buf, sizeof(buf), "Wait for %s to pick (%us)", actor, static_cast<unsigned>(ss.seconds));
			}
			else
			{
				std::snprintf(buf, sizeof(buf), "Stage Select");
			}
			return std::string(buf);
		}

		bool IsStageInList(const std::vector<uint8_t>& list, uint8_t stageId) noexcept
		{
			return std::find(list.begin(), list.end(), stageId) != list.end();
		}

		void PlayUiSfx(PoyoBridge::GuestHookContext& ctx, uint32_t seCode) noexcept
		{
			if (!g_hasUiSfxPlay || !g_hasUiSfxRelease)
				return;
			if (!memory_isAddressRangeAccessible(kVaUiSfxGlobalPtr, 4) ||
			    !memory_isAddressRangeAccessible(kVaSfxHandleScratch, 8))
				return;
			const uint32_t mgr = ReadBE32(kVaUiSfxGlobalPtr);
			if (mgr < 0x10000000u)
				return;
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			const uint32_t savedR5 = ctx.gpr[5];
			std::memset(memory_getPointerFromVirtualOffset(kVaSfxHandleScratch), 0, 8);
			PoyoBridge::CallGuest(ctx, kVaUiSfxPlay, mgr, kVaSfxHandleScratch, seCode);
			PoyoBridge::CallGuest(ctx, kVaUiSfxRelease, kVaSfxHandleScratch, 2u);
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			ctx.gpr[5] = savedR5;
		}

		void RefreshStageIconLocks(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis) noexcept
		{
			(void)sssThis;
			if (!g_hasLumenMcGetChild || !g_hasLumenMcSetLabel || !g_hasLumenMcGotoAndStop || !g_hasLumenMcReleaseHandle)
				return;
			if (!memory_isAddressRangeAccessible(kVaLockHandleScratch, 8))
				return;
			uint32_t gridPtr = 0;
			{
				std::lock_guard lk(g_mtx);
				gridPtr = g_sssIconGridPtr;
			}
			if (gridPtr < 0x10000000u || !memory_isAddressRangeAccessible(gridPtr + 44u, 8))
				return;
			const uint32_t begin = ReadBE32(gridPtr + 44u);
			const uint32_t end = ReadBE32(gridPtr + 48u);
			if (begin < 0x10000000u || end <= begin || (end - begin) > 128u * 16u || ((end - begin) % 16u) != 0u)
				return;

			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			const uint32_t savedR5 = ctx.gpr[5];
			for (uint32_t entry = begin; entry < end; entry += 16u)
			{
				if (!memory_isAddressRangeAccessible(entry, 16u))
					break;
				const uint8_t uiStageId = ReadU8(entry);
				const bool isLegal = ss.active && IsStageInList(ss.selectable, uiStageId);
				std::memset(memory_getPointerFromVirtualOffset(kVaLockHandleScratch), 0, 8);
				PoyoBridge::CallGuest(ctx, kVaLumenMcGetChild, entry + 4u, kVaLockHandleScratch, kVaStrLock);
				if (ReadBE32(kVaLockHandleScratch) != 0u)
				{
					PoyoBridge::CallGuest(ctx, kVaLumenMcSetLabel, kVaLockHandleScratch, isLegal ? kVaStrOff : kVaStrOn);
					PoyoBridge::CallGuest(ctx, kVaLumenMcGotoAndStop, kVaLockHandleScratch);
				}
				PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaLockHandleScratch, 2u);
			}
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			ctx.gpr[5] = savedR5;
		}

		uint32_t WriteMsbtPoolUtf16Be(uint32_t slotIdx, std::string_view utf8) noexcept;
		const char* Smash4StageShortName(uint8_t stageId) noexcept;
		const char* Smash4FighterName(uint8_t fid) noexcept;

		std::string FormatSssBarTitle(const BrawlOnlineCore::StageSetupView& ss)
		{
			if (!ss.active)
				return "Stage Select";
			if (ss.decidedStage != 0xFFFF)
				return "Stage Selected!";
			uint32_t gameNum = 1u;
			uint16_t w0 = 0u, w1 = 0u;
			std::string f0, f1;
			{
				std::lock_guard lk(g_mtx);
				gameNum = std::max<uint32_t>(1u, g_activeGameNumber);
				w0 = g_setWins[0];
				w1 = g_setWins[1];
				if (g_activeSetup.players[0].active && g_activeSetup.players[0].fighterId != 0xFFu)
					f0 = Smash4FighterName(g_activeSetup.players[0].fighterId);
				if (g_activeSetup.players[1].active && g_activeSetup.players[1].fighterId != 0xFFu)
					f1 = Smash4FighterName(g_activeSetup.players[1].fighterId);
			}
			char buf[96]{};
			const char* actor = (ss.actorSlot == 1) ? "P2" : "P1";
			if (ss.type == BrawlOnlineCore::StageStepType::Strike)
			{
				const char* verb = ss.isStriking ? "Strike" : "Ban";
				if (ss.myTurn)
					std::snprintf(buf, sizeof(buf), "%s: %s %u (%us) | G%u %u-%u",
						actor, verb, static_cast<unsigned>(ss.count), static_cast<unsigned>(ss.seconds),
						gameNum, static_cast<unsigned>(w0), static_cast<unsigned>(w1));
				else
					std::snprintf(buf, sizeof(buf), "Wait: %s %s %u (%us) | G%u %u-%u",
						actor, verb, static_cast<unsigned>(ss.count), static_cast<unsigned>(ss.seconds),
						gameNum, static_cast<unsigned>(w0), static_cast<unsigned>(w1));
			}
			else if (ss.type == BrawlOnlineCore::StageStepType::Pick)
			{
				if (ss.myTurn)
					std::snprintf(buf, sizeof(buf), "%s: Counterpick (%us) | G%u %u-%u",
						actor, static_cast<unsigned>(ss.seconds),
						gameNum, static_cast<unsigned>(w0), static_cast<unsigned>(w1));
				else
					std::snprintf(buf, sizeof(buf), "Wait: %s Pick (%us) | G%u %u-%u",
						actor, static_cast<unsigned>(ss.seconds),
						gameNum, static_cast<unsigned>(w0), static_cast<unsigned>(w1));
			}
			else
			{
				std::snprintf(buf, sizeof(buf), "Stage Select | G%u %u-%u",
					gameNum, static_cast<unsigned>(w0), static_cast<unsigned>(w1));
			}
			std::string out(buf);
			if (!f0.empty() && !f1.empty() && out.size() + f0.size() + f1.size() + 7u <= 54u)
				out += " | " + f0 + " v " + f1;
			return out;
		}

		void UpdateSssHeaderNative(PoyoBridge::GuestHookContext& ctx, uint32_t sssThis, const BrawlOnlineCore::StageSetupView& ss) noexcept
		{
			const std::string title = FormatSssBarTitle(ss);
			const std::string timer = (ss.active && ss.decidedStage == 0xFFFF) ? (std::to_string(ss.seconds) + "s") : "1v1";
			const uint32_t titleVa = WriteMsbtPoolUtf16Be(kSssHeaderPoolSlot, title);
			const uint32_t timerVa = WriteMsbtPoolUtf16Be(kSssHeaderPoolSlot + 1u, timer);
			SetMsbtOverride("MmelStage_55", title);
			SetMsbtOverride("MmelRule_36", timer);

			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			const uint32_t savedR5 = ctx.gpr[5];

			uint32_t hdrDoc = 0;
			uint32_t hdrTextId = 0;
			{
				std::lock_guard lk(g_mtx);
				hdrDoc = g_sssHeaderDoc;
				hdrTextId = g_sssHeaderTextId;
			}
			if (hdrDoc >= 0x10000000u && titleVa != 0u && memory_isAddressRangeAccessible(hdrDoc, 16))
				PoyoBridge::CallGuest(ctx, 0x028954F4u, hdrDoc, hdrTextId, titleVa);

			if (g_hasLumenSetTextUtf16BySlot && timerVa != 0u && sssThis >= 0x10000000u &&
			    memory_isAddressRangeAccessible(sssThis + 0x214u, 4))
			{
				const uint32_t titleGroup = ReadBE32(sssThis + 0x214u);
				if (titleGroup >= 0x10000000u && memory_isAddressRangeAccessible(titleGroup + 0x2Cu, 4))
				{
					const uint32_t lumen = ReadBE32(titleGroup + 0x2Cu);
					if (lumen >= 0x10000000u)
						PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, lumen, 30u, timerVa);
				}
			}
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			ctx.gpr[5] = savedR5;
		}

		void FinishOnlineStageStrike(uint16_t decidedStage)
		{
			if (!g_inOnlineStageStrike.exchange(false, std::memory_order_acq_rel))
				return;
			// Courtesy burst before closing UDP socket so the peer never misses the final deciding strike!
			for (int k = 0; k < 3; ++k)
				SendS4ssPacket();
			g_pendingEnterStageSelect.store(false, std::memory_order_release);
			g_sssLocksDirty.store(false, std::memory_order_release);
			// CRITICAL: Always close "S4SS" UDP socket BEFORE GekkoNet binds ho.localPort!
			CloseS4ssSocket();
			ClearMsbtOverride("MmelRule_36");
			ClearMsbtOverride("MmelStage_55");
			ClearMsbtOverride("MmelStage_49");
			ClearMsbtOverride("MmelStage_50");
			ClearMsbtOverride("MmelStage_51");
			ClearMsbtOverride("MmenButton_cmn_16");
			ClearMsbtOverride("MmenButton_cmn_19");

			bool hasHo = false;
			BrawlOnlineCore::MatchHandover ho{};
			MatchSetup setup{};
			const auto ssNow = BrawlOnlineCore::StageSetupCurrent();
			{
				std::lock_guard lk(g_mtx);
				hasHo = g_hasPendingNetHandover;
				if (hasHo)
				{
					ho = g_pendingNetHandover;
					g_hasPendingNetHandover = false;
					g_activeHandover = ho;
					g_hasActiveHandover = true;
				}
				g_activeSetup.stageId = static_cast<uint8_t>(decidedStage);
				if (!ssNow.alternateStages)
					g_activeSetup.stageForm = 0u;
				setup = g_activeSetup;
			}
			cemuLog_log(LogType::Force, "[Smash4Online] Stage Strike COMPLETE -> decidedStage={} [{}] (hasNetHandover={}) — launching match!",
				decidedStage, Smash4StageShortName(static_cast<uint8_t>(decidedStage)), hasHo ? 1 : 0);

			if (hasHo)
			{
				std::vector<Rollback::GameplayNetPeer> peers;
				peers.reserve(ho.players.size());
				for (const auto& p : ho.players)
				{
					Rollback::GameplayNetPeer gp{};
					gp.slot = p.slot;
					gp.isLocal = p.isLocal;
					gp.host = p.endpointIp;
					gp.port = p.endpointPort;
					gp.host6 = p.endpointIp6;
					gp.port6 = p.endpointPort6;
					gp.name = p.displayName;
					gp.code = p.connectCode;
					peers.push_back(std::move(gp));
				}
				const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
				if (auto err = Rollback::ConfigureGameplayNetHandover(ho.localSlot, ho.localPort, peers, -1, gcMask != 0u, gcMask))
				{
					cemuLog_log(LogType::Force, "[Smash4Online] Post-strike netplay configure failed: {}", *err);
					BrawlOnlineCore::NotifyMatchSessionEnded();
					g_state.store(State::LocalCssIdle, std::memory_order_release);
					return;
				}
			}
			RequestMatchLaunch(setup);
		}

		// 4x10 controller keypad table (shared with LatteOverlay rendering)
		constexpr int kKeypadRows = 4;
		constexpr int kKeypadCols = 10;
		constexpr char kKeypadGrid[kKeypadRows][kKeypadCols] = {
			{ 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P' },
			{ 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', '#' },
			{ 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '1', '2', '3' },
			{ '4', '5', '6', '7', '8', '9', '0', '<', '!', '+' }, // '<'=DEL, '!'=CLR, '+'=OK
		};

		bool IsRoomCodeCharAllowed(char c) noexcept
		{
			switch (c)
			{
			case 'B': case 'C': case 'D': case 'F': case 'G':
			case 'H': case 'J': case 'K': case 'L': case 'M':
			case 'N': case 'P': case 'Q': case 'R': case 'S':
			case 'T': case 'V': case 'W': case 'X': case 'Z':
				return true;
			default:
				return false;
			}
		}

		bool IsKeypadCellEnabled(CodePromptKind kind, int r, int c) noexcept
		{
			if (r < 0 || r >= kKeypadRows || c < 0 || c >= kKeypadCols)
				return false;
			const char ch = kKeypadGrid[r][c];
			if (ch == '<' || ch == '!' || ch == '+')
				return true;
			if (kind == CodePromptKind::JoinRoomCode || kind == CodePromptKind::RulesetCode)
				return IsRoomCodeCharAllowed(ch);
			return true; // DirectConnectCode allows A-Z, 0-9, #
		}

		const char* StageChoiceToWire(uint8_t sc) noexcept
		{
			switch (sc % 5u)
			{
			case 0: return "loser-picks";
			case 1: return "loser-picks-list";
			case 2: return "strike";
			case 3: return "random";
			case 4: return "anyone-picks";
			default: return "loser-picks";
			}
		}

		uint8_t StageChoiceFromWire(const std::string& s) noexcept
		{
			if (s == "loser-picks-list" || s == "list") return 1u;
			if (s == "strike" || s == "stage-strike") return 2u;
			if (s == "random" || s == "random-legal") return 3u;
			if (s == "anyone-picks" || s == "anyone") return 4u;
			return 0u;
		}

		std::vector<std::vector<uint8_t>> ValidStrikePatternsForCount(size_t starterCount)
		{
			switch (starterCount)
			{
			case 0:
			case 1: return { {} };
			case 2: return { { 1 } };
			case 3: return { { 1, 1 } };
			case 4: return { { 1, 1, 1 }, { 1, 2 } };
			case 5: return { { 1, 2, 1 }, { 1, 1, 1, 1 } };
			case 6: return { { 1, 2, 2 }, { 2, 2, 1 } };
			case 7: return { { 1, 2, 2, 1 }, { 1, 2, 1, 2 }, { 2, 2, 2 } };
			case 8: return { { 1, 2, 2, 2 }, { 2, 2, 2, 1 } };
			case 9: return { { 1, 2, 2, 2, 1 } };
			default:
			{
				std::vector<uint8_t> p;
				size_t rem = starterCount - 1;
				if (rem > 0) { p.push_back(1); --rem; }
				while (rem >= 2) { p.push_back(2); rem -= 2; }
				if (rem > 0) p.push_back(static_cast<uint8_t>(rem));
				return { p };
			}
			}
		}

		void EnsureValidStrikesForStarters(RoomRulesConfig& cfg)
		{
			const auto patterns = ValidStrikePatternsForCount(cfg.starters.size());
			for (const auto& p : patterns)
			{
				if (p == cfg.strikes)
					return;
			}
			cfg.strikes = patterns.front();
		}

		std::string ComputeRoomRulesSignature(const BrawlOnlineCore::RoomSnapshot& room)
		{
			std::string s;
			s.reserve(192);
			s += std::to_string(room.rules.valid ? 1 : 0) + ":" +
			     std::to_string(room.rules.style) + ":" +
			     std::to_string(room.rules.stocks) + ":" +
			     std::to_string(room.rules.timeMinutes) + ":" +
			     std::to_string(room.rules.damageRatio) + ":" +
			     std::to_string(room.rules.teamAttack ? 1 : 0) + ":" +
			     std::to_string(room.rules.pauseNormal ? 1 : 0) + ":" +
			     std::to_string(room.rules.itemFrequency) + ":" +
			     std::to_string(room.rules.hazards ? 1 : 0) + ":" +
			     std::to_string(room.rules.scoreDisplay ? 1 : 0) + ":" +
			     std::to_string(room.rules.damageGauge ? 1 : 0) + ":" +
			     std::to_string(room.rules.stockControl ? 1 : 0) + "|";
			s += room.ruleset.code + ":" + std::to_string(room.ruleset.bestOf) + ":" +
			     room.ruleset.stageChoice + ":" + std::to_string(room.ruleset.bans) + ":" +
			     std::to_string(room.ruleset.dsr ? 1 : 0) + ":" +
			     std::to_string(room.ruleset.alternateStages ? 1 : 0) + "|";
			for (uint16_t id : room.ruleset.starters) s += std::to_string(id) + ",";
			s += "|";
			for (uint16_t id : room.ruleset.counterpicks) s += std::to_string(id) + ",";
			s += "|";
			for (uint8_t k : room.ruleset.strikes) s += std::to_string(k) + ",";
			return s;
		}

		void SyncGuestRulesFromRoomSnapshot(const BrawlOnlineCore::RoomSnapshot& room, bool allowToast)
		{
			bool mockActive = false;
			{
				std::lock_guard lk(g_mtx);
				mockActive = g_mockRoomActive;
			}
			if (!room.inRoom || mockActive || room.isHost)
				return;
			const bool hasAnyRuleset = !room.ruleset.code.empty() || !room.ruleset.starters.empty() ||
			                           room.ruleset.bestOf > 0 || !room.ruleset.stageChoice.empty();
			if (!room.rules.valid && !hasAnyRuleset)
				return;
			const std::string sig = ComputeRoomRulesSignature(room);
			bool fireToast = false;
			{
				std::lock_guard lk(g_mtx);
				if (room.rules.valid)
				{
					g_roomRules.style = room.rules.style;
					g_roomRules.stocks = room.rules.stocks;
					g_roomRules.timeMinutes = room.rules.timeMinutes;
					g_roomRules.damageRatio = room.rules.damageRatio;
					g_roomRules.teamAttack = room.rules.teamAttack;
					g_roomRules.pauseNormal = room.rules.pauseNormal;
					g_roomRules.itemFrequency = room.rules.itemFrequency;
					g_roomRules.hazards = room.rules.hazards;
					g_roomRules.scoreDisplay = room.rules.scoreDisplay;
					g_roomRules.damageGauge = room.rules.damageGauge;
					g_roomRules.stockControl = room.rules.stockControl;
				}
				if (hasAnyRuleset)
				{
					const uint8_t bo = room.ruleset.bestOf;
					g_roomRules.bestOf = (bo == 3 || bo == 5 || bo == 7) ? bo : 1u;
					if (!room.ruleset.stageChoice.empty())
						g_roomRules.stageChoice = StageChoiceFromWire(room.ruleset.stageChoice);
					g_roomRules.bans = room.ruleset.bans;
					g_roomRules.dsr = room.ruleset.dsr;
					g_roomRules.alternateStages = room.ruleset.alternateStages;
					if (!room.ruleset.strikes.empty())
						g_roomRules.strikes = room.ruleset.strikes;
					if (!room.ruleset.starters.empty())
						g_roomRules.starters = room.ruleset.starters;
					if (!room.ruleset.counterpicks.empty() || !room.ruleset.starters.empty())
						g_roomRules.counterpicks = room.ruleset.counterpicks;
					if (!room.ruleset.code.empty())
						g_roomRules.rulesetCode = room.ruleset.code;
					if (!room.ruleset.name.empty())
						g_roomRules.rulesetName = room.ruleset.name;
				}
				if (g_rulesSigInitialized && allowToast && sig != g_lastSyncedRulesSig)
				{
					g_roomRulesToast = "Host changed the rules";
					g_roomRulesToastUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					fireToast = true;
				}
				g_lastSyncedRulesSig = sig;
				g_rulesSigInitialized = true;
			}
			if (fireToast)
				g_pendingCssSfx.store(1u, std::memory_order_release);
		}

		void RefreshAvailableRulesets()
		{
			if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
				return;
			const auto list = BrawlOnlineCore::RoomGetRulesetList();
			const auto rm = GetEffectiveRoomSnapshot();
			std::lock_guard lk(g_mtx);
			g_availableRulesets = list;
			if (!rm.ruleset.code.empty())
			{
				for (int i = 0; i < static_cast<int>(g_availableRulesets.size()); ++i)
				{
					if (g_availableRulesets[i].code == rm.ruleset.code)
					{
						g_selectedRulesetIdx = i;
						break;
					}
				}
			}
			else if (!g_availableRulesets.empty())
			{
				g_selectedRulesetIdx = std::clamp(g_selectedRulesetIdx, 0, static_cast<int>(g_availableRulesets.size()) - 1);
			}
			else
			{
				g_selectedRulesetIdx = 0;
			}
		}

		void PushRoomRulesToWire(const RoomRulesConfig& cfg, bool pushStages, bool pushFormat)
		{
			bool sendWire = false;
			{
				std::lock_guard lk(g_mtx);
				sendWire = g_inRoomSessionMode && !g_mockRoomActive;
			}
			if (!sendWire || !BrawlOnlineCore::IsAvailable() || !g_coreInited)
				return;
			const auto rm = BrawlOnlineCore::GetRoomSnapshot();
			if (rm.inRoom && !rm.isHost)
				return;
			BrawlOnlineCore::RoomRulesSnapshot wr{};
			wr.valid = true;
			wr.style = cfg.style;
			wr.stocks = cfg.stocks;
			wr.timeMinutes = cfg.timeMinutes;
			wr.damageRatio = cfg.damageRatio;
			wr.teamAttack = cfg.teamAttack;
			wr.pauseNormal = cfg.pauseNormal;
			wr.itemFrequency = cfg.itemFrequency;
			wr.hazards = cfg.hazards;
			wr.scoreDisplay = cfg.scoreDisplay;
			wr.damageGauge = cfg.damageGauge;
			wr.stockControl = cfg.stockControl;
			BrawlOnlineCore::RoomSetRules(wr);
			BrawlOnlineCore::RoomSetBestOf(cfg.bestOf == 1u ? 0u : cfg.bestOf);
			if (pushFormat)
			{
				RoomRulesConfig fixed = cfg;
				EnsureValidStrikesForStarters(fixed);
				BrawlOnlineCore::RoomSetFormat(StageChoiceToWire(fixed.stageChoice), fixed.strikes,
					fixed.bans, fixed.dsr, fixed.alternateStages);
			}
			if (pushStages)
			{
				BrawlOnlineCore::RoomSetStages(cfg.starters, cfg.counterpicks, StageChoiceToWire(cfg.stageChoice));
			}
		}

		void UpdateKeypadSuggestion(uint8_t scrollMode)
		{
			CodePromptKind kind = CodePromptKind::None;
			std::string text;
			uint32_t curIdx = 0u;
			std::string onlineDir;
			{
				std::lock_guard lk(g_mtx);
				kind = g_codePrompt;
				text = g_keypadText;
				curIdx = g_keypadSuggestIndex;
				onlineDir = g_onlineDir;
			}
			if (kind != CodePromptKind::DirectConnectCode)
			{
				std::lock_guard lk(g_mtx);
				g_keypadSuggestionFull.clear();
				g_keypadGhostSuffix.clear();
				g_keypadSuggestIndex = 0u;
				return;
			}

			std::string full;
			uint32_t newIdx = curIdx;
			std::vector<std::string> refreshedCodes;
			bool hasRefreshedCodes = false;

			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				const auto sug = BrawlOnlineCore::RecentCodesSuggest(acc.uid, text, curIdx, scrollMode);
				if (sug.found)
				{
					full = sug.code;
					newIdx = sug.index;
				}
				if (scrollMode == 3u)
				{
					refreshedCodes = BrawlOnlineCore::RecentCodesList(acc.uid);
					hasRefreshedCodes = true;
				}
			}
			else
			{
				std::vector<std::string> codes;
				{
					std::lock_guard lk(g_mtx);
					codes = g_recentCodes;
				}
				if (codes.empty() && !onlineDir.empty())
				{
					codes = Smash4Persistence::LoadDirectCodes(onlineDir, "");
					refreshedCodes = codes;
					hasRefreshedCodes = true;
				}
				std::vector<std::string> matches;
				for (const auto& c : codes)
				{
					if (text.empty() || (c.size() >= text.size() && c.compare(0, text.size(), text) == 0))
						matches.push_back(c);
				}
				if (!matches.empty())
				{
					const uint32_t n = static_cast<uint32_t>(matches.size());
					if (scrollMode == 3u) newIdx = 0u;
					else if (scrollMode == 1u) newIdx = (curIdx + 1u) % n;
					else if (scrollMode == 2u) newIdx = (curIdx + n - 1u) % n;
					else newIdx = std::min(curIdx, n - 1u);
					full = matches[newIdx];
				}
				else
				{
					newIdx = 0u;
				}
			}

			std::string ghost;
			if (!full.empty() && full.size() >= text.size())
			{
				bool prefixMatch = true;
				for (size_t i = 0; i < text.size(); ++i)
				{
					if (std::toupper(static_cast<unsigned char>(full[i])) !=
					    std::toupper(static_cast<unsigned char>(text[i])))
					{
						prefixMatch = false;
						break;
					}
				}
				if (prefixMatch)
					ghost = full.substr(text.size());
			}
			std::lock_guard lk(g_mtx);
			g_keypadSuggestionFull = std::move(full);
			g_keypadGhostSuffix = std::move(ghost);
			g_keypadSuggestIndex = newIdx;
			if (hasRefreshedCodes)
			{
				g_recentCodes = std::move(refreshedCodes);
				g_recentCodeIdx = g_recentCodes.empty() ? 0 : static_cast<int>(std::min<uint32_t>(newIdx, static_cast<uint32_t>(g_recentCodes.size() - 1)));
			}
		}

		void EnsurePersistedPickLoaded(const std::string& uid)
		{
			std::string onlineDir;
			{
				std::lock_guard lk(g_mtx);
				if (g_loadedPickAttempted && g_loadedPickUid == uid)
					return;
				g_loadedPickAttempted = true;
				g_loadedPickUid = uid;
				onlineDir = g_onlineDir;
			}
			if (onlineDir.empty())
				return;
			Smash4Persistence::SavedCssPick saved{};
			if (Smash4Persistence::LoadCssPick(onlineDir, uid, saved) && saved.fighterId != 0xFFu)
			{
				const uint8_t cid = saved.costumeId % CostumeCountForFighter(saved.fighterId);
				std::lock_guard lk(g_mtx);
				g_hasRememberedPick = true;
				g_rememberedFighterId = saved.fighterId;
				g_rememberedCostumeId = cid;
				g_lastSavedPickFid = saved.fighterId;
				g_lastSavedPickCid = cid;
				g_lastSavedPickUid = uid;
				cemuLog_log(LogType::Force, "[Smash4Online] Loaded persisted CSS pick (uid='{}', fighter={}, costume={})",
					uid, static_cast<unsigned>(saved.fighterId), static_cast<unsigned>(cid));
			}
			if (!BrawlOnlineCore::IsAvailable())
			{
				auto codes = Smash4Persistence::LoadDirectCodes(onlineDir, uid);
				if (!codes.empty())
				{
					std::lock_guard lk(g_mtx);
					g_recentCodes = std::move(codes);
				}
			}
		}

		void FlushPendingSavedPick()
		{
			bool doSave = false;
			uint8_t fid = 0xFFu;
			uint8_t cid = 0u;
			std::string onlineDir;
			{
				std::lock_guard lk(g_mtx);
				if (g_pendingSavePick && g_pendingSavePickFid != 0xFFu && !g_onlineDir.empty())
				{
					doSave = true;
					fid = g_pendingSavePickFid;
					cid = g_pendingSavePickCid;
					onlineDir = g_onlineDir;
					g_pendingSavePick = false;
				}
			}
			if (!doSave)
				return;
			std::string uid;
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				uid = BrawlOnlineCore::GetAccountInfo().uid;
			{
				std::lock_guard lk(g_mtx);
				if (fid == g_lastSavedPickFid && cid == g_lastSavedPickCid && uid == g_lastSavedPickUid)
					return;
				g_lastSavedPickFid = fid;
				g_lastSavedPickCid = cid;
				g_lastSavedPickUid = uid;
			}
			Smash4Persistence::SavedCssPick pick{};
			pick.fighterId = fid;
			pick.costumeId = cid;
			(void)Smash4Persistence::SaveCssPick(onlineDir, uid, pick);
		}

		void WriteRawUtf16Be(uint32_t dstVa, std::string_view utf8, size_t maxChars) noexcept
		{
			if (!memory_isAddressRangeAccessible(dstVa, static_cast<uint32_t>((maxChars + 1u) * 2u)))
				return;
			uint8_t* dst = memory_getPointerFromVirtualOffset(dstVa);
			size_t outIdx = 0;
			for (size_t i = 0; i < utf8.size() && outIdx < maxChars; )
			{
				uint32_t cp = static_cast<unsigned char>(utf8[i]);
				if (cp < 0x80u)
				{
					++i;
				}
				else if ((cp & 0xE0u) == 0xC0u && i + 1 < utf8.size())
				{
					cp = ((cp & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
					i += 2;
				}
				else if ((cp & 0xF0u) == 0xE0u && i + 2 < utf8.size())
				{
					cp = ((cp & 0x0Fu) << 12) |
					     ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6) |
					     (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
					i += 3;
				}
				else
				{
					cp = '?';
					++i;
				}
				dst[outIdx * 2u] = static_cast<uint8_t>((cp >> 8) & 0xFFu);
				dst[outIdx * 2u + 1u] = static_cast<uint8_t>(cp & 0xFFu);
				++outIdx;
			}
			dst[outIdx * 2u] = 0u;
			dst[outIdx * 2u + 1u] = 0u;
		}

		// Prepare 92-byte payload for CSS::commitSlotEntry (0x0290ADA4).
		// Selection entries stay 1:1 with visual panels (entry[slot].field9 = slot = roomSlot 0..3).
		// entry92[3] (sb + 0x1B) is holderSlot: 0xFF = placed on grid / empty / remote; 0 = held by local cursor 0.
		// CursorManager (0x0289FF88) maps holderSlot -> cursors[sub_02909BB4(holderSlot)], so holderSlot=0 puts
		// coin[localRoomSlot] directly into local cursor 0's hand!
		inline void PrepareSlotEntry92(uint8_t* dst, int slotIdx, bool isLocalHeldEmpty, uint8_t kind, uint8_t fid, uint8_t cid, uint8_t team) noexcept
		{
			std::memset(dst, 0, 92);
			dst[0] = 0u; // handicap
			dst[1] = 0u; // cpuLevel (dial hidden)
			dst[2] = fid;
			dst[3] = isLocalHeldEmpty ? 0u : 0xFFu;
			dst[4] = cid;
			dst[5] = team;
			dst[6] = kind;
			dst[7] = fid;
			dst[8] = cid;
			dst[9] = static_cast<uint8_t>(slotIdx);
			// dst[0x10..0x15] (equipStats[3]) remain 0!
			dst[22] = 0xFFu;
			dst[23] = 0xFFu;
			dst[24] = 0xFFu;
		}

		void WriteStageMask16(uint32_t baseVa, const std::vector<uint16_t>& ids) noexcept
		{
			if (!IsGuestWritable(baseVa, 16u))
				return;
			uint8_t* ptr = memory_getPointerFromVirtualOffset(baseVa);
			Rollback::EnsureWritable(ptr, 16u);
			std::memset(ptr, 0, 16u);
			for (uint16_t id : ids)
			{
				if (id >= 128u)
					continue;
				const uint32_t wordOff = (static_cast<uint32_t>(id) >> 5) * 4u;
				const uint32_t cur = ReadBE32(baseVa + wordOff);
				WriteBE32(baseVa + wordOff, cur | (1u << (id & 31u)));
			}
		}

		std::vector<uint16_t> ReadStageMask16(uint32_t baseVa)
		{
			std::vector<uint16_t> out;
			if (!memory_isAddressRangeAccessible(baseVa, 16u))
				return out;
			for (const auto& entry : GetStageCatalog())
			{
				const uint16_t id = entry.stageId;
				if (id >= 128u)
					continue;
				const uint32_t wordOff = (static_cast<uint32_t>(id) >> 5) * 4u;
				const uint32_t cur = ReadBE32(baseVa + wordOff);
				if (cur & (1u << (id & 31u)))
					out.push_back(id);
			}
			return out;
		}

		uint8_t RoomStageChoiceToNative(uint8_t sc) noexcept
		{
			switch (sc)
			{
			case 2:  return 2u; // StageStrike
			case 3:  return 1u; // Random
			case 4:  return 3u; // AnyonePicks
			default: return 0u; // LoserPicks (0 or 1)
			}
		}

		uint8_t NativeStageChoiceToRoom(uint8_t n) noexcept
		{
			switch (n)
			{
			case 1:  return 3u; // Random
			case 2:  return 2u; // StageStrike
			case 3:  return 4u; // AnyonePicks
			default: return 0u; // LoserPicks
			}
		}

		void WriteRoomRulesToAppState(const RoomRulesConfig& cfg) noexcept
		{
			const uint8_t boRow = (cfg.bestOf >= 5u) ? 2u : ((cfg.bestOf == 3u) ? 1u : 0u);
			const uint8_t scRow = RoomStageChoiceToNative(cfg.stageChoice);
			const uint8_t dsrRow = cfg.dsr ? 1u : 0u;
			for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
			{
				const uint32_t r = kVaAppState + off;
				WriteU8(r + 0x00u, static_cast<uint8_t>(cfg.style % 3u));
				WriteU8(r + 0x01u, cfg.timeMinutes);
				WriteU8(r + 0x02u, cfg.stocks);
				WriteU8(r + 0x03u, boRow); // repurposed CustomFighters row: 0=FreePlay, 1=Bo3, 2=Bo5
				WriteU8(r + 0x04u, cfg.damageRatio);
				WriteU8(r + 0x05u, scRow); // Stage Choice: 0=LoserPicks, 1=Random, 2=StageStrike, 3=AnyonePicks
				WriteU8(r + 0x06u, dsrRow); // repurposed Handicap row: 0=Off, 1=DSR
				WriteU8(r + 0x0Au, cfg.timeMinutes);
				WriteU8(r + 0x0Bu, cfg.teamAttack ? 1u : 0u);
				WriteU8(r + 0x0Cu, cfg.pauseNormal ? 1u : 0u);
				WriteU8(r + 0x0Du, cfg.scoreDisplay ? 1u : 0u);
				WriteU8(r + 0x0Fu, cfg.damageGauge ? 1u : 0u);
				WriteU8(r + 0x10u, 0xFFu);
			}
			WriteU8(kVaAppState + 0xE4u, std::min<uint8_t>(cfg.itemFrequency, 3u));
			WriteStageMask16(kVaAppState + 0xF4u, cfg.starters);
			WriteStageMask16(kVaAppState + 0x104u, cfg.counterpicks);
		}

		void SetNativeRuleMsbtOverrides()
		{
			ClearMsbtOverride("MmelRule_2");
			ClearMsbtOverride("MmelRule_3");
			ClearMsbtOverride("MmelRule_36");
			ClearMsbtOverride("MmelChara_9");
			ClearMsbtOverride("MmelChara_10");
		}

		void ClearNativeRuleMsbtOverrides()
		{
		}

		void PrepareAndEnterNativeRules()
		{
			RoomRulesConfig cfg{};
			{
				std::lock_guard lk(g_mtx);
				cfg = g_roomRules;
				g_onCssLive = false;
			}
			WriteRoomRulesToAppState(cfg);
			g_inNativeRuleFlow.store(true, std::memory_order_release);
			SetNativeRuleMsbtOverrides();
		}

		void QueueNativePopup(uint32_t kind, const std::string& bodyUtf8, uint32_t focusBtn, NativePopupPurpose purpose)
		{
			std::lock_guard lk(g_mtx);
			g_pendingNativePopup = { true, kind, focusBtn, bodyUtf8, purpose };
		}

		void DrainAndPollNativePopup(PoyoBridge::GuestHookContext& ctx) noexcept
		{
			if (!g_hasNativePopup || !memory_isAddressRangeAccessible(kVaPopupManagerPtr, 4u))
				return;
			const uint32_t mgr = ReadBE32(kVaPopupManagerPtr);
			if (mgr < 0x10000000u || !memory_isAddressRangeAccessible(mgr, 0xAE4u))
				return;

			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			const uint32_t savedR5 = ctx.gpr[5];
			const uint32_t savedR6 = ctx.gpr[6];

			if (g_pendingCloseNativePopup.exchange(false, std::memory_order_acq_rel))
			{
				if (g_nativePopupOpen.exchange(false, std::memory_order_acq_rel))
				{
					PoyoBridge::CallGuest(ctx, kVaPopupManagerClose, mgr);
					NativePopupPurpose prevPurpose = NativePopupPurpose::None;
					{
						std::lock_guard lk(g_mtx);
						prevPurpose = g_activeNativePopupPurpose;
						g_activeNativePopupPurpose = NativePopupPurpose::None;
						if (prevPurpose == NativePopupPurpose::OnlineMenuNotice)
							g_onlineMenuBlockedNotice = false;
					}
					if (prevPurpose == NativePopupPurpose::RankedPingCheck)
					{
						ClearMsbtOverride("MmenPopup_button_1");
						ClearMsbtOverride("MmenPopup_button_2");
					}
				}
			}

			if (g_nativePopupOpen.load(std::memory_order_acquire))
			{
				const uint32_t res = PoyoBridge::CallGuest(ctx, kVaPopupManagerGetResult, mgr);
				if (res == 4u)
				{
					std::lock_guard lk(g_mtx);
					if (g_activeNativePopupPurpose == NativePopupPurpose::OnlineMenuNotice)
					{
						g_onlineMenuBlockedNotice = true;
						g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
					}
				}
				else
				{
					g_nativePopupOpen.store(false, std::memory_order_release);
					g_nativePopupDrainRelease.store(true, std::memory_order_release);
					NativePopupPurpose purpose = NativePopupPurpose::None;
					{
						std::lock_guard lk(g_mtx);
						purpose = g_activeNativePopupPurpose;
						g_activeNativePopupPurpose = NativePopupPurpose::None;
						if (purpose == NativePopupPurpose::OnlineMenuNotice)
							g_onlineMenuBlockedNotice = false;
					}
					if (purpose == NativePopupPurpose::RankedPingCheck)
					{
						ClearMsbtOverride("MmenPopup_button_1");
						ClearMsbtOverride("MmenPopup_button_2");
						if (res == 0u)
							RespondRankedPingCheck(true);
						else if (res == 1u || res == 3u)
							RespondRankedPingCheck(false);
					}
				}
			}

			bool hasReq = false;
			PendingNativePopup req{};
			{
				std::lock_guard lk(g_mtx);
				if (g_pendingNativePopup.valid)
				{
					hasReq = true;
					req = g_pendingNativePopup;
				}
			}
			if (hasReq && !g_nativePopupOpen.load(std::memory_order_acquire) &&
			    memory_isAddressRangeAccessible(kVaPopupParamScratch, 0xAD0u) &&
			    PoyoBridge::CallGuest(ctx, kVaPopupManagerIsBusy, mgr) == 0u)
			{
				{
					std::lock_guard lk(g_mtx);
					if (!g_pendingNativePopup.valid)
						hasReq = false;
					else
						g_pendingNativePopup.valid = false;
				}
				if (hasReq)
				{
					if (req.purpose == NativePopupPurpose::RankedPingCheck)
					{
						SetMsbtOverride("MmenPopup_button_2", "Play");
						SetMsbtOverride("MmenPopup_button_1", "Cancel");
					}
					uint8_t* p = memory_getPointerFromVirtualOffset(kVaPopupParamScratch);
					std::memset(p, 0, 0xAC4u);
					PoyoBridge::CallGuest(ctx, kVaPopupParamCtor, kVaPopupParamScratch);
					WriteRawUtf16Be(kVaPopupParamScratch + 0x430u, req.bodyUtf8, 510u);
					p[0x52] = 1u;
					p[0x1C] = static_cast<uint8_t>((req.focusBtn >> 24) & 0xFFu);
					p[0x1D] = static_cast<uint8_t>((req.focusBtn >> 16) & 0xFFu);
					p[0x1E] = static_cast<uint8_t>((req.focusBtn >> 8) & 0xFFu);
					p[0x1F] = static_cast<uint8_t>(req.focusBtn & 0xFFu);
					p[0x58] = 0u; // 0 = accept controller input (1 disables PopupManager pad loop at 0x0287FAFC!)
					p[0x59] = 0u;
					PoyoBridge::CallGuest(ctx, kVaPopupManagerOpen, mgr, req.kind, kVaPopupParamScratch);
					PoyoBridge::CallGuest(ctx, kVaPopupManagerShow, mgr);
					static constexpr uint32_t kFixedStrOffsets[8] = {
						0xA30u, 0x394u, 0x30Cu, 0x284u, 0x1FCu, 0x174u, 0xECu, 0x64u
					};
					for (uint32_t off : kFixedStrOffsets)
						PoyoBridge::CallGuest(ctx, kVaFixedStrDtor, kVaPopupParamScratch + off, 2u);
					{
						std::lock_guard lk(g_mtx);
						g_activeNativePopupPurpose = req.purpose;
						if (req.purpose == NativePopupPurpose::OnlineMenuNotice)
						{
							g_onlineMenuBlockedNotice = true;
							g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
						}
					}
					g_nativePopupOpen.store(true, std::memory_order_release);
				}
			}

			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			ctx.gpr[5] = savedR5;
			ctx.gpr[6] = savedR6;
		}

		bool ShouldBlockOnlineMenuAction(std::string& bannerOut)
		{
			if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
				return false;
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			const char* req = std::getenv("CEMU_BRAWL_ONLINE_REQUIRE_LOGIN");
			const bool requireLogin = (req && req[0] && req[0] != '0');
			if (acc.updateRequired)
			{
				bannerOut = "Update required — open BrawlOnline Launcher.";
				return true;
			}
			if (!acc.loggedIn && requireLogin)
			{
				bannerOut = "Sign in to BrawlOnline via the launcher to play online.";
				return true;
			}
			return false;
		}

		void SetTransientCssErrorLocked(const std::string& msg, int seconds = 4)
		{
			g_onlineCssTransientError = msg;
			g_onlineCssErrorUntil = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
			g_cssMsbtRefreshPending = true;
		}

		void PushRecentCodeLocked(const std::string& code)
		{
			if (code.empty())
				return;
			g_recentCodes.erase(std::remove(g_recentCodes.begin(), g_recentCodes.end(), code), g_recentCodes.end());
			g_recentCodes.insert(g_recentCodes.begin(), code);
			if (g_recentCodes.size() > 8)
				g_recentCodes.resize(8);
			g_recentCodeIdx = 0;
		}

		// Write locked BrawlOnline competitive rules into appState (0x10488240).
		// Note: Do NOT overwrite slot 0 in 0x1048BDCC directly before Smash 4 binds VPAD 0 —
		// P1 joins cleanly via Smash 4's native controller join so it gets a real red P1 panel & hand cursor!
		void SaveOfflineRulesIfNeeded() noexcept
		{
			std::lock_guard lk(g_mtx);
			if (g_savedOfflineRules.saved)
				return;
			if (!memory_isAddressRangeAccessible(kVaAppState + kAppRuleLiveOff, 0x18u) ||
			    !memory_isAddressRangeAccessible(kVaAppState + kAppRuleBackupOff, 0x18u) ||
			    !memory_isAddressRangeAccessible(kVaAppState + 0xE4u, 0x10u))
				return;
			std::memcpy(g_savedOfflineRules.live.data(), memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleLiveOff), 0x18u);
			std::memcpy(g_savedOfflineRules.backup.data(), memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleBackupOff), 0x18u);
			std::memcpy(g_savedOfflineRules.items.data(), memory_getPointerFromVirtualOffset(kVaAppState + 0xE4u), 0x10u);
			g_savedOfflineRules.globalMode = ReadBE32(kVaGlobalModeId);
			g_savedOfflineRules.saved = true;
		}

		void RestoreOfflineRulesIfSaved() noexcept
		{
			std::lock_guard lk(g_mtx);
			if (!g_savedOfflineRules.saved)
				return;
			if (memory_isAddressRangeAccessible(kVaAppState + kAppRuleLiveOff, 0x18u))
				std::memcpy(memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleLiveOff), g_savedOfflineRules.live.data(), 0x18u);
			if (memory_isAddressRangeAccessible(kVaAppState + kAppRuleBackupOff, 0x18u))
				std::memcpy(memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleBackupOff), g_savedOfflineRules.backup.data(), 0x18u);
			if (memory_isAddressRangeAccessible(kVaAppState + 0xE4u, 0x10u))
				std::memcpy(memory_getPointerFromVirtualOffset(kVaAppState + 0xE4u), g_savedOfflineRules.items.data(), 0x10u);
			WriteBE32(kVaGlobalModeId, g_savedOfflineRules.globalMode);
			g_savedOfflineRules.saved = false;
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Restored saved offline rules on Online CSS exit");
		}

		void ApplyOnlineCssRulesAndAutoJoin(bool clearRemoteSlots) noexcept
		{
			bool saveNow = false;
			{
				std::lock_guard lk(g_mtx);
				saveNow = g_onlineCssSession;
			}
			if (saveNow)
				SaveOfflineRulesIfNeeded();
			RoomRulesConfig rules{};
			bool isRoom = false;
			{
				std::lock_guard lk(g_mtx);
				rules = g_roomRules;
				isRoom = g_inRoomSessionMode;
			}
			const uint8_t style = isRoom ? rules.style : 1u;
			const uint8_t stocks = isRoom ? rules.stocks : 2u;
			const uint8_t mins = isRoom ? rules.timeMinutes : 6u;
			const uint8_t dmgRatio = isRoom ? rules.damageRatio : 10u;
			const bool teamAtk = isRoom ? rules.teamAttack : true;
			const bool pauseNorm = isRoom ? rules.pauseNormal : false;
			const bool scoreDisp = isRoom ? rules.scoreDisplay : false;
			const bool dmgGauge = isRoom ? rules.damageGauge : true;
			const uint8_t itemFreq = isRoom ? rules.itemFrequency : 0u;

			for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
			{
				const uint32_t r = kVaAppState + off;
				WriteU8(r + 0x00u, style);
				WriteU8(r + 0x01u, mins);
				WriteU8(r + 0x02u, stocks);
				WriteU8(r + 0x03u, 0u); // Custom Fighters Off
				WriteU8(r + 0x04u, dmgRatio);
				WriteU8(r + 0x05u, 0u); // Stage choice: Choose
				WriteU8(r + 0x06u, 0u); // Handicap Off
				WriteU8(r + 0x0Au, mins);
				WriteU8(r + 0x0Bu, teamAtk ? 1u : 0u);
				WriteU8(r + 0x0Cu, pauseNorm ? 1u : 0u);
				WriteU8(r + 0x0Du, scoreDisp ? 1u : 0u);
				WriteU8(r + 0x0Fu, dmgGauge ? 1u : 0u);
				WriteU8(r + 0x10u, 0xFFu); // SD penalty -1
			}
			// Items (cleared when Off)
			WriteU8(kVaAppState + 0xE4u, itemFreq);
			if (itemFreq == 0u)
			{
				WriteBE32(kVaAppState + 0xE8u, 0u);
				WriteBE32(kVaAppState + 0xECu, 0u);
				WriteBE32(kVaAppState + 0xF0u, 0u);
			}
			WriteBE32(kVaGlobalModeId, 0x01u);
			WriteCssRuleBlock(!isRoom, false, stocks, mins, teamAtk, pauseNorm, style, dmgRatio, scoreDisp, dmgGauge);

			if (clearRemoteSlots)
			{
				// Ensure P2..P4 start empty (no offline CPUs)
				for (uint32_t slot = 1; slot < 8; ++slot)
				{
					const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
					WriteU8(sb + 0x18u + 0x02u, 0xFFu);
					WriteU8(sb + 0x18u + 0x04u, 0u);
					WriteU8(sb + 0x18u + 0x06u, 1u); // Empty
					WriteU8(sb + 0x18u + 0x07u, 0xFFu);
					WriteU8(sb + 0x18u + 0x08u, 0u);
				}
			}
		}

		// Sync native Smash 4 MSBT labels used by ui/lumen/chara, ui/lumen/chara_base, and ui/lumen/chara_ready
		// so the in-game CSS header, buttons, empty slots, and banner reflect live BrawlOnline state natively!
		void UpdateOnlineCssMsbtOverrides()
		{
			BrawlOnlineCore::SearchMode sm = BrawlOnlineCore::SearchMode::Unranked;
			bool inRoom = false;
			bool locked = false;
			bool roomReady = false;
			RoomRulesConfig rules{};
			std::string transientErr;
			bool hasOptTeams = false;
			BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
			bool hasOptVis = false;
			BrawlOnlineCore::RoomVisibility optVis = BrawlOnlineCore::RoomVisibility::Public;
			{
				std::lock_guard lk(g_mtx);
				if (!g_onlineCssSession)
					return;
				sm = g_activeSearchMode;
				inRoom = g_inRoomSessionMode;
				locked = g_onlineCssLock;
				roomReady = g_roomLocalReady;
				rules = g_roomRules;
				hasOptTeams = g_roomOptHasTeams;
				optTeams = g_roomOptTeamsMode;
				hasOptVis = g_roomOptHasVis;
				optVis = g_roomOptVisibility;
				if (!g_onlineCssTransientError.empty() && std::chrono::steady_clock::now() < g_onlineCssErrorUntil)
					transientErr = g_onlineCssTransientError;
			}

			if (inRoom)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				const auto activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode : (hasOptTeams ? optTeams : rm.teamsMode);
				const auto activeVis = (rm.inRoom && !hasOptVis) ? rm.visibility : (hasOptVis ? optVis : rm.visibility);
				const char* tmStr = "FFA";
				switch (activeTeams)
				{
				case BrawlOnlineCore::RoomTeamsMode::Ffa:           tmStr = "FFA"; break;
				case BrawlOnlineCore::RoomTeamsMode::Teams:         tmStr = "Teams"; break;
				case BrawlOnlineCore::RoomTeamsMode::RainbowTeams:  tmStr = "Rainbow"; break;
				case BrawlOnlineCore::RoomTeamsMode::RandomTeams:   tmStr = "Random"; break;
				case BrawlOnlineCore::RoomTeamsMode::RainbowRandom: tmStr = "R.Random"; break;
				}
				const char* visStr = "Public";
				switch (activeVis)
				{
				case BrawlOnlineCore::RoomVisibility::Public:  visStr = "Public"; break;
				case BrawlOnlineCore::RoomVisibility::Friends: visStr = "Friends"; break;
				case BrawlOnlineCore::RoomVisibility::Invite:  visStr = "Invite"; break;
				case BrawlOnlineCore::RoomVisibility::Private: visStr = "Private"; break;
				}
				std::string roomRuleTitle = "Room Setup";
				const bool hideCode = rm.inviteOnly || activeVis == BrawlOnlineCore::RoomVisibility::Invite;
				if (rm.inRoom)
					roomRuleTitle = (!hideCode && !rm.code.empty()) ? ("Room " + rm.code) : "Room (Invite)";
				else if (rm.joining)
					roomRuleTitle = "Joining...";

				const std::string subLabel = !transientErr.empty()
					? transientErr
					: (roomReady ? "READY - B/Z TO CANCEL" : "PRESS START TO READY");

				// Verified live CSS Lumen bindings (re-queried every frame at 0x02892064!):
				// - MmelChara_36 / 38 -> btn_02 (left red pill: FFA/Teams/Rainbow/Random)
				// - MmelRule_3        -> btn_08 line 1 (top-right: Room Code / Invite)
				// - MmelChara_9       -> btn_08 line 2 (top-right bold: Public/Friends/Invite/Private)
				// - MmelChara_46      -> empty panel bottom pill ("Open Slot")
				// - MmelChara_57/176  -> empty panel controller & GamePad sub-label
				SetMsbtOverride("MmelChara_36", tmStr);
				SetMsbtOverride("MmelChara_37", tmStr);
				SetMsbtOverride("MmelChara_38", tmStr);
				SetMsbtOverride("MmelRule_3", roomRuleTitle);
				SetMsbtOverride("MmelChara_9", visStr);
				SetMsbtOverride("MmelChara_10", visStr);
				SetMsbtOverride("MmelChara_46", "Open Slot");
				SetMsbtOverride("MmelChara_57", subLabel);
				SetMsbtOverride("MmelChara_176", subLabel);
			}
			else
			{
				bool inTwos = false;
				bool directConn = false;
				std::string directOpp;
				bool cpActive = false;
				bool cpMyLock = false;
				int cpWinSlot = -1;
				uint8_t cpPeerFid = 0xFF;
				std::string cpPeerName;
				int cpSecs = 0;
				{
					std::lock_guard lk(g_mtx);
					inTwos = g_inTwosPartyMode;
					directConn = g_directPeerConnected;
					directOpp = g_directOpponentName;
					cpActive = g_charPickActive;
					cpMyLock = g_charPickMyLocked;
					cpWinSlot = g_charPickWinnerSlot;
					cpPeerFid = g_charPickPeerFighter;
					cpPeerName = g_charPickPeerName;
					if (cpActive)
					{
						const auto rem = std::chrono::duration_cast<std::chrono::seconds>(
							g_charPickDeadline - std::chrono::steady_clock::now()).count();
						cpSecs = static_cast<int>(std::clamp<long long>(rem, 0, 45));
					}
				}
				const char* modeTitle = inTwos ? "2v2 Queue"
					: ((sm == BrawlOnlineCore::SearchMode::Ranked) ? "Ranked 1v1"
					: ((sm == BrawlOnlineCore::SearchMode::Direct) ? "Direct 1v1" : "Unranked 1v1"));
				char ruleBuf[48]{};
				std::snprintf(ruleBuf, sizeof(ruleBuf), "%u Stock \xC2\xB7 %u:00",
					static_cast<unsigned>(rules.stocks), static_cast<unsigned>(rules.timeMinutes));

				std::string btn08Line1 = ruleBuf;
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					const auto acc = BrawlOnlineCore::GetAccountInfo();
					if (sm == BrawlOnlineCore::SearchMode::Ranked)
					{
						const auto rk = BrawlOnlineCore::GetRankedRankInfo();
						const float rating = (rk.state == 2u && rk.rating > 0.0f) ? rk.rating : acc.rankedRating;
						if (rating > 0.0f)
						{
							char ebuf[48]{};
							if (rk.state == 2u && rk.hasChange)
							{
								const int chg = static_cast<int>(rk.change >= 0.0f ? rk.change + 0.5f : rk.change - 0.5f);
								std::snprintf(ebuf, sizeof(ebuf), "ELO %d (%+d)", static_cast<int>(rating + 0.5f), chg);
							}
							else
							{
								std::snprintf(ebuf, sizeof(ebuf), "ELO %d", static_cast<int>(rating + 0.5f));
							}
							btn08Line1 = ebuf;
						}
						else
						{
							btn08Line1 = "ELO ????";
						}
					}
					else if (acc.loggedIn && !acc.connectCode.empty())
					{
						btn08Line1 = "Code: " + acc.connectCode;
					}
				}

				std::string btn08Line2;
				std::string bannerTxt;
				if (!transientErr.empty())
				{
					bannerTxt = transientErr;
					btn08Line2 = transientErr;
				}
				else if (cpActive)
				{
					const int mySlot = g_charPickHandover.localSlot;
					char cbuf[128]{};
					if (cpMyLock)
						std::snprintf(cbuf, sizeof(cbuf), "LOCKED - Waiting on %s (%ds)", cpPeerName.empty() ? "opponent" : cpPeerName.c_str(), cpSecs);
					else if (cpWinSlot >= 0 && cpWinSlot != mySlot && cpPeerFid == 0xFF)
						std::snprintf(cbuf, sizeof(cbuf), "Waiting for %s to pick (%ds)", cpPeerName.empty() ? "winner" : cpPeerName.c_str(), cpSecs);
					else if (cpWinSlot >= 0 && cpWinSlot != mySlot && cpPeerFid != 0xFF)
						std::snprintf(cbuf, sizeof(cbuf), "Your turn: %s picked - START (%ds)", cpPeerName.empty() ? "winner" : cpPeerName.c_str(), cpSecs);
					else
						std::snprintf(cbuf, sizeof(cbuf), "Opponent: %s - Press START (%ds)", cpPeerName.empty() ? "opponent" : cpPeerName.c_str(), cpSecs);
					bannerTxt = cbuf;
					btn08Line2 = "Pick Fighter (" + std::to_string(cpSecs) + "s)";
				}
				else if (locked)
				{
					std::chrono::steady_clock::time_point startedAt{};
					{
						std::lock_guard lk(g_mtx);
						startedAt = g_searchStartedAt;
					}
					const uint32_t sec = (startedAt.time_since_epoch().count() > 0)
						? static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - startedAt).count())
						: 0u;
					char sbuf[80]{};
					std::snprintf(sbuf, sizeof(sbuf), "SEARCHING... (%u:%02u)  B/Z: CANCEL", sec / 60u, sec % 60u);
					bannerTxt = sbuf;
					char s2buf[48]{};
					std::snprintf(s2buf, sizeof(s2buf), "Searching %u:%02u", sec / 60u, sec % 60u);
					btn08Line2 = s2buf;
				}
				else if (inTwos)
				{
					bannerTxt = "A ON P2: PARTNER CODE | START: QUEUE";
					btn08Line2 = "Press START";
				}
				else if (sm == BrawlOnlineCore::SearchMode::Direct)
				{
					bannerTxt = directConn ? ("PLAYING: " + directOpp + " - START") : "PRESS START FOR CODE";
					btn08Line2 = directConn ? directOpp : "Direct Ready";
				}
				else
				{
					bannerTxt = "PRESS START TO SEARCH";
					btn08Line2 = "Press START";
				}
				SetMsbtOverride("MmelChara_9", btn08Line2);
				SetMsbtOverride("MmelChara_10", btn08Line2);
				SetMsbtOverride("MmelRule_3", btn08Line1);
				SetMsbtOverride("MmelRule_2", ruleBuf);
				SetMsbtOverride("MmelChara_4", ruleBuf);
				SetMsbtOverride("MmelChara_5", ruleBuf);
				SetMsbtOverride("MmelChara_36", modeTitle);
				SetMsbtOverride("MmelChara_37", modeTitle);
				SetMsbtOverride("MmelChara_38", modeTitle);
				SetMsbtOverride("MmelChara_46", inTwos ? "A: Enter Code" : (locked ? "Searching..." : (cpActive && !cpPeerName.empty() ? cpPeerName : (directConn && !directOpp.empty() ? directOpp : ""))));
				const bool showP2SubText = inTwos || locked || cpActive || directConn || !transientErr.empty();
				SetMsbtOverride("MmelChara_57", showP2SubText ? bannerTxt : std::string{});
				SetMsbtOverride("MmelChara_176", showP2SubText ? bannerTxt : std::string{});
			}
			{
				std::lock_guard lk(g_mtx);
				g_cssLumenTextDirty = true;
				g_cssMsbtRefreshPending = false;
				g_cssHadTransientErrRendered = !transientErr.empty();
			}
		}

		void ClearOnlineCssMsbtOverrides()
		{
			ClearMsbtOverride("MmelChara_9");
			ClearMsbtOverride("MmelChara_10");
			ClearMsbtOverride("MmelRule_3");
			ClearMsbtOverride("MmelRule_2");
			ClearMsbtOverride("MmelChara_4");
			ClearMsbtOverride("MmelChara_5");
			ClearMsbtOverride("MmelChara_36");
			ClearMsbtOverride("MmelChara_37");
			ClearMsbtOverride("MmelChara_38");
			ClearMsbtOverride("MmelChara_46");
			ClearMsbtOverride("MmelChara_57");
			ClearMsbtOverride("MmelChara_176");
			std::lock_guard lk(g_mtx);
			g_cssBoundLumenTexts.clear();
			g_panelLumenBindings.clear();
			g_loggedCssTextCalls.clear();
			g_lastPanelNameText.fill({});
			g_lastPanelStatusText.fill({});
			g_activePanelWidgetSlot = -1;
			g_cssLastTeamModeApplied = -1;
			g_lastReportedRoomCoinFid = 0xFF;
			g_lastReportedRoomCoinCid = 0;
			g_lastReportedRoomCoinPlaced = false;
			g_lastReportedRoomReady = false;
			g_cssLumenTextDirty = false;
			g_cssMsbtRefreshPending = false;
			g_cssReadyBannerShown = false;
			g_cssLastSearchSecRendered = UINT32_MAX;
			g_cssHadTransientErrRendered = false;
			g_roomOptHasTeams = false;
			g_roomOptHasVis = false;
			g_cssLastRoomRenderKey.clear();
		}

		bool IsLocalCoinHeldInHand() noexcept
		{
			if (!memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4))
				return false;
			const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
			if (cursorMgr < 0x10000000u || !memory_isAddressRangeAccessible(cursorMgr + 0x18u, 4))
				return false;
			const uint32_t cursor0 = ReadBE32(cursorMgr + 0x14u);
			if (cursor0 < 0x10000000u || !memory_isAddressRangeAccessible(cursor0 + 0x24u, 4))
				return false;
			return ReadBE32(cursor0 + 0x20u) != 0u;
		}

		const char* Smash4StageShortName(uint8_t stageId) noexcept
		{
			switch (stageId)
			{
			case 1:  return "BF";
			case 2:  return "FD";
			case 3:  return "MarioGal";
			case 4:  return "Mushroom";
			case 5:  return "Delfino";
			case 6:  return "Mariocir";
			case 7:  return "MarioU";
			case 8:  return "LuigiMan";
			case 9:  return "JungleH";
			case 11: return "Kongo";
			case 12: return "Skyloft";
			case 13: return "BridgeEl";
			case 14: return "Temple";
			case 15: return "Pyrosph";
			case 16: return "Norfair";
			case 17: return "PortTown";
			case 18: return "Woolly";
			case 19: return "YoshiIsl";
			case 20: return "Lylat";
			case 21: return "Kalos";
			case 23: return "Halberd";
			case 24: return "Stadium2";
			case 25: return "Coliseum";
			case 26: return "CastleSg";
			case 27: return "FlatZone";
			case 28: return "Palutena";
			case 29: return "T&C";
			case 30: return "SV";
			case 31: return "Gaur";
			case 32: return "Boxing";
			case 33: return "Windy";
			case 34: return "Wuhu";
			case 35: return "Wily";
			case 36: return "Boxing";
			case 37: return "Xeno";
			case 38: return "Cave";
			case 39: return "DuckHunt";
			case 40: return "Pilot";
			case 41: return "Wreck";
			case 43: return "Onett";
			case 45: return "PacLand";
			case 47: return "BigBF";
			case 48: return "DL64";
			case 49: return "Suzaku";
			case 50: return "Midgar";
			case 51: return "Umbra";
			default: return "Stage";
			}
		}

		const char* Smash4FighterName(uint8_t fid) noexcept
		{
			switch (fid)
			{
			case 0: case 200: return "Random";
			case 1:  return "Mii Brawler";
			case 2:  return "Mii Sword";
			case 3:  return "Mii Gunner";
			case 4:  return "Mario";
			case 5:  return "Donkey Kong";
			case 6:  return "Link";
			case 7:  return "Samus";
			case 8:  return "Yoshi";
			case 9:  return "Kirby";
			case 10: return "Fox";
			case 11: return "Pikachu";
			case 12: return "Luigi";
			case 13: return "Captain Falcon";
			case 14: return "Ness";
			case 15: return "Peach";
			case 16: return "Bowser";
			case 17: return "Zelda";
			case 18: return "Sheik";
			case 19: return "Marth";
			case 20: return "Ganondorf";
			case 21: return "Falco";
			case 22: return "Dr. Mario";
			case 23: return "Jigglypuff";
			case 24: return "Meta Knight";
			case 25: return "Pit";
			case 26: return "Zero Suit Samus";
			case 27: return "Olimar";
			case 28: return "Diddy Kong";
			case 29: return "King Dedede";
			case 30: return "Ike";
			case 31: return "Lucario";
			case 32: return "R.O.B.";
			case 33: return "Toon Link";
			case 34: return "Charizard";
			case 35: return "Sonic";
			case 36: return "Wii Fit Trainer";
			case 37: return "Rosalina & Luma";
			case 38: return "Villager";
			case 39: return "Little Mac";
			case 40: return "Greninja";
			case 41: return "Palutena";
			case 42: return "Pac-Man";
			case 43: return "Robin";
			case 44: return "Shulk";
			case 45: return "Bowser Jr.";
			case 46: return "Duck Hunt";
			case 47: return "Mega Man";
			case 48: return "Dark Pit";
			case 49: return "Lucina";
			case 50: return "Mewtwo";
			case 51: return "Lucas";
			case 52: return "Roy";
			case 53: return "Ryu";
			case 54: return "Cloud";
			case 55: return "Corrin";
			case 56: return "Bayonetta";
			default: return "Fighter";
			}
		}

		// Layer C: Runtime MSBT string override table + guest CODE_CAVE UTF-16BE pool
		struct MsbtSlot
		{
			uint32_t slotIdx = 0;
			std::string utf8;
		};
		std::mutex g_msbtMtx;
		std::unordered_map<std::string, MsbtSlot> g_msbtOverrides;
		uint32_t g_msbtNextSlot = 0;
		std::unordered_set<std::string> g_loggedMsbtLabels;

		uint32_t WriteMsbtPoolUtf16Be(uint32_t slotIdx, std::string_view utf8) noexcept
		{
			if (slotIdx >= kMsbtPoolMaxSlots)
				return 0;
			const uint32_t dstVa = kVaMsbtPoolBase + slotIdx * kMsbtPoolSlotBytes;
			if (!memory_isAddressRangeAccessible(dstVa, kMsbtPoolSlotBytes))
				return 0;
			uint8_t* dst = memory_getPointerFromVirtualOffset(dstVa);
			const size_t maxChars = (kMsbtPoolSlotBytes / 2u) - 1u;
			size_t outIdx = 0;
			// Simple UTF-8 -> UTF-16BE decoder (handles ASCII + 2/3-byte BMP)
			for (size_t i = 0; i < utf8.size() && outIdx < maxChars; )
			{
				uint32_t cp = static_cast<unsigned char>(utf8[i]);
				if (cp < 0x80u)
				{
					++i;
				}
				else if ((cp & 0xE0u) == 0xC0u && i + 1 < utf8.size())
				{
					cp = ((cp & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
					i += 2;
				}
				else if ((cp & 0xF0u) == 0xE0u && i + 2 < utf8.size())
				{
					cp = ((cp & 0x0Fu) << 12) |
					     ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6) |
					     (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
					i += 3;
				}
				else
				{
					cp = '?';
					++i;
				}
				dst[outIdx * 2]     = static_cast<uint8_t>((cp >> 8) & 0xFFu);
				dst[outIdx * 2 + 1] = static_cast<uint8_t>(cp & 0xFFu);
				++outIdx;
			}
			dst[outIdx * 2] = 0;
			dst[outIdx * 2 + 1] = 0;
			return dstVa;
		}

		uint32_t LookupMsbtOverrideGuestVa(uint32_t labelPtr) noexcept
		{
			if (labelPtr < 0x02000000u || !memory_isAddressRangeAccessible(labelPtr, 4))
				return 0;
			const char* raw = reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(labelPtr));
			char buf[96]{};
			size_t len = 0;
			for (; len + 1 < sizeof(buf); ++len)
			{
				const char c = raw[len];
				if (c == '\0')
					break;
				if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7F)
					return 0;
				buf[len] = c;
			}
			if (len == 0)
				return 0;
			std::string key(buf, len);
			std::lock_guard lk(g_msbtMtx);
			if (g_logMsbtLabels && g_loggedMsbtLabels.insert(key).second)
			{
				cemuLog_log(LogType::Force, "[Smash4Msbt] label='{}' (scene='{}')", key, g_currentScene);
			}
			auto it = g_msbtOverrides.find(key);
			if (it == g_msbtOverrides.end())
				return 0;
			return WriteMsbtPoolUtf16Be(it->second.slotIdx, it->second.utf8);
		}

		void SeedDefaultBrawlOnlineMsbtOverrides()
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			const std::string idTag = acc.loggedIn && !acc.connectCode.empty()
				? ("BrawlOnline [" + acc.connectCode + "]")
				: "BrawlOnline Rollback";
			// Main menu Online tile description (verified live: MmenMain_2h)
			SetMsbtOverride("MmenMain_2h", idTag + " — Unranked, Ranked, Direct & Rooms with rollback netcode.");
			SetMsbtOverride("MmenPopup_159", "Connect to BrawlOnline?");
			SetMsbtOverride("MmenPopup_37", "Connecting to BrawlOnline...");
			// Native MenuViewWifiScene overrides (verified live in online_ui7.log)
			SetMsbtOverride("MmenWifi_0", idTag);
			SetMsbtOverride("MmenWifi_1h", "Direct 1v1, Create Room, or Join Room (2-4P BrawlOnline rollback).");
			SetMsbtOverride("MmenWifi_2h", "For Fun (Unranked 1v1) or For Glory (Ranked Bo3 + Stage Striking).");
			SetMsbtOverride("MmenWifi_3h", "Unavailable in BrawlOnline.");
			SetMsbtOverride("MmenWifi_4", "Disabled");
			SetMsbtOverride("MmenWifi_5", "Disabled");
			SetMsbtOverride("MmenWifi_6", "Disabled");
			SetMsbtOverride("MmenWifi_7h", "Unavailable in BrawlOnline.");
			// Native With Anyone (For Fun -> Unranked CSS directly; For Glory -> Ranked CSS directly)
			SetMsbtOverride("MmenWifi_other_0", "Matchmaking");
			SetMsbtOverride("MmenWifi_other_1h", "Go straight into Unranked 1v1 CSS with gameplay-only rollback (no Elo change).");
			SetMsbtOverride("MmenWifi_other_2h", "Go straight into Ranked 1v1 CSS (Bo3 sets, Stage Striking & Elo rating).");
		}

		uint64_t Fnv1a64(const std::string& s) noexcept;

		enum class PreMatchOutcome : uint8_t
		{
			Ok = 0,
			Mismatch = 1,
			PendingPingCheck = 2,
		};

		void SendS4cpPacket() noexcept
		{
			PreMatchPacket pkt{};
			std::memcpy(pkt.magic, "S4MS", 4);
			pkt.version = 1;
			{
				std::lock_guard lk(g_mtx);
				if (!g_charPickActive)
					return;
				const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
				pkt.slot = static_cast<uint8_t>(mySlot);
				const auto& ps = g_activeSetup.players[mySlot];
				pkt.fighterId = g_charPickMyLocked ? ps.fighterId : g_rememberedFighterId;
				pkt.costumeId = g_charPickMyLocked ? ps.costumeId : g_rememberedCostumeId;
				pkt.hasKeyConfig = ps.hasKeyConfig ? 1u : 0u;
				pkt.reserved[0] = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube) ? 1u : 0u;
				pkt.reserved[1] = static_cast<uint8_t>((g_charPickMyLocked ? 1u : 0u) | 2u);
				if (pkt.hasKeyConfig)
					std::memcpy(pkt.keyConfig, ps.keyConfig.data(), 60);
				std::strncpy(pkt.nametag, ps.nametag.c_str(), sizeof(pkt.nametag) - 1);
			}
			std::lock_guard slk(g_s4cpMtx);
			if (g_s4cpSock == INVALID_SOCKET || g_s4cpRemotes.empty())
				return;
			for (const auto& [rslot, ua] : g_s4cpRemotes)
				::sendto(g_s4cpSock, reinterpret_cast<const char*>(&pkt), sizeof(pkt), 0,
				         reinterpret_cast<const sockaddr*>(&ua.first), ua.second);
			g_s4cpNextSend = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
		}

		void StartRankedCharPick(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& setup,
		                         int winnerSlot, bool skipStageStrike) noexcept
		{
			CloseS4cpSocket();
			SOCKET sock = INVALID_SOCKET;
			bool isV6 = false;
			std::vector<std::pair<int, UdpAddr>> remotes;
			if (ho.localPort != 0)
			{
				sock = OpenDualStackUdpSocket(ho.localPort, isV6);
				if (sock != INVALID_SOCKET)
				{
					for (const auto& p : ho.players)
					{
						if (p.isLocal || p.isBot)
							continue;
						std::vector<UdpAddr> eps;
						AppendPlayerEndpoints(p, isV6, eps);
						for (auto& ep : eps)
							remotes.emplace_back(p.slot, ep);
					}
					if (remotes.empty())
					{
						closesocket(sock);
						sock = INVALID_SOCKET;
					}
				}
			}
			std::string peerName = "Opponent";
			for (const auto& p : ho.players)
			{
				if (!p.isLocal && !p.displayName.empty())
				{
					peerName = p.displayName;
					break;
				}
			}
			{
				std::lock_guard slk(g_s4cpMtx);
				g_s4cpSock = sock;
				g_s4cpRemotes = std::move(remotes);
				g_s4cpNextSend = std::chrono::steady_clock::now();
			}
			{
				std::lock_guard lk(g_mtx);
				g_activeSetup = setup;
				g_charPickActive = true;
				g_charPickMyLocked = false;
				g_charPickPeerLocked = false;
				g_charPickWinnerSlot = winnerSlot;
				g_charPickPeerFighter = 0xFFu;
				g_charPickPeerCostume = 0u;
				g_charPickPeerName = peerName;
				g_rankedOpponentName = peerName;
				g_charPickDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
				g_charPickHandover = ho;
				g_charPickSkipStageStrike = skipStageStrike;
				g_onlineCssLock = false;
				g_onlineCssTransientError.clear();
				g_cssMsbtRefreshPending = true;
			}
			g_state.store(State::RankedCharPick, std::memory_order_release);
			SendS4cpPacket();
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4S4CP] Entered State::RankedCharPick (localSlot={}, localPort={}, winnerSlot={}, peer='{}')",
				ho.localSlot, ho.localPort, winnerSlot, peerName);
		}

		void StartAfterPreMatch(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& setup,
		                        bool enableCharPick, bool skipStageStrike) noexcept
		{
			{
				std::lock_guard lk(g_mtx);
				g_onlineCssTransientError.clear();
			}
			if (ho.mode == BrawlOnlineCore::SearchMode::Direct)
			{
				std::lock_guard lk(g_mtx);
				g_directPeerConnected = true;
				for (const auto& p : ho.players)
				{
					if (!p.isLocal && !p.displayName.empty())
					{
						g_directOpponentName = p.displayName;
						break;
					}
				}
			}
			else if (ho.mode == BrawlOnlineCore::SearchMode::Ranked)
			{
				std::lock_guard lk(g_mtx);
				for (const auto& p : ho.players)
				{
					if (!p.isLocal && !p.displayName.empty())
					{
						g_rankedOpponentName = p.displayName;
						break;
					}
				}
			}

			if (ho.mode == BrawlOnlineCore::SearchMode::Ranked && enableCharPick)
			{
				StartRankedCharPick(ho, setup, -1, skipStageStrike);
				return;
			}

			bool inRoomNow = false;
			uint8_t roomStageChoice = 0u;
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode;
				roomStageChoice = g_roomRules.stageChoice;
			}
			const bool useStageStrike = !skipStageStrike &&
			                            ((ho.mode == BrawlOnlineCore::SearchMode::Ranked) ||
			                             (inRoomNow && roomStageChoice == 1u));
			if (useStageStrike && g_seqSceneThis >= 0x10000000u && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
			{
				{
					std::lock_guard lk(g_mtx);
					g_hasPendingNetHandover = true;
					g_pendingNetHandover = ho;
				}
				const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
				StartS4ssSocket(ho.localPort, ho.localSlot, ho.players, matchHash);
				cemuLog_log(LogType::Force, "[Smash4Online] Match handover ready (matchId={}, localSlot={}, localPort={}) — entering native StageSelectScene for striking",
					ho.matchId, ho.localSlot, ho.localPort);
				EnterStageSelectForStrike(setup, ho.localSlot, ho.starters, ho.stages, true);
			}
			else
			{
				std::vector<Rollback::GameplayNetPeer> peers;
				peers.reserve(ho.players.size());
				for (const auto& p : ho.players)
				{
					Rollback::GameplayNetPeer gp{};
					gp.slot = p.slot;
					gp.isLocal = p.isLocal;
					gp.host = p.endpointIp;
					gp.port = p.endpointPort;
					gp.host6 = p.endpointIp6;
					gp.port6 = p.endpointPort6;
					gp.name = p.displayName;
					gp.code = p.connectCode;
					peers.push_back(std::move(gp));
				}
				const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
				if (auto err = Rollback::ConfigureGameplayNetHandover(ho.localSlot, ho.localPort, peers, -1, gcMask != 0u, gcMask))
				{
					cemuLog_log(LogType::Force, "[Smash4Online] Match handover netplay configure failed: {}", *err);
					BrawlOnlineCore::NotifyMatchSessionEnded();
					g_state.store(State::LocalCssIdle, std::memory_order_release);
				}
				else
				{
					cemuLog_log(LogType::Force, "[Smash4Online] Matchmaking/Room handover ready (matchId={}, localSlot={}, localPort={}, players={}) — launching match",
						ho.matchId, ho.localSlot, ho.localPort, ho.players.size());
					RequestMatchLaunch(setup);
				}
			}
		}

		void PumpS4pgSocket() noexcept
		{
			bool active = false;
			uint8_t myAns = 0;
			uint8_t peerAns = 0;
			uint32_t measuredMs = 0;
			std::chrono::steady_clock::time_point openedAt{};
			{
				std::lock_guard lk(g_mtx);
				active = g_pingCheckActive;
				myAns = g_pingCheckMyAnswer;
				peerAns = g_pingCheckPeerAnswer;
				measuredMs = g_pingCheckMeasuredMs;
				openedAt = g_pingCheckOpenedAt;
			}
			if (!active)
				return;

			static std::chrono::steady_clock::time_point s_lastPgSend{};
			const auto now = std::chrono::steady_clock::now();
			if (myAns != 0 && now >= s_lastPgSend)
			{
				SendS4pgAnswer(myAns, measuredMs);
				s_lastPgSend = now + std::chrono::milliseconds(50);
			}

			{
				std::lock_guard slk(g_s4pgMtx);
				if (g_s4pgSock != INVALID_SOCKET)
				{
					for (int iter = 0; iter < 16; ++iter)
					{
						PingProbePacket rx{};
						sockaddr_storage from{};
						socklen_t fromLen = sizeof(from);
						const int n = ::recvfrom(g_s4pgSock, reinterpret_cast<char*>(&rx), sizeof(rx), 0,
						                         reinterpret_cast<sockaddr*>(&from), &fromLen);
						if (n != static_cast<int>(sizeof(rx)))
							break;
						if (std::memcmp(rx.magic, "S4PG", 4) != 0 || rx.version != 1 || rx.matchIdHash != g_s4pgMatchHash)
							continue;
						if (rx.kind == 0)
						{
							PingProbePacket pong = rx;
							pong.kind = 1;
							pong.slot = static_cast<uint8_t>(std::clamp(g_s4pgLocalSlot, 0, 3));
							::sendto(g_s4pgSock, reinterpret_cast<const char*>(&pong), sizeof(pong), 0,
							         reinterpret_cast<const sockaddr*>(&from), fromLen);
						}
						else if (rx.kind == 2 && rx.slot != static_cast<uint8_t>(g_s4pgLocalSlot) && (rx.answer == 1 || rx.answer == 2))
						{
							peerAns = rx.answer;
							std::lock_guard lk(g_mtx);
							g_pingCheckPeerAnswer = rx.answer;
						}
					}
				}
			}

			if (myAns == 0 && std::chrono::duration_cast<std::chrono::seconds>(now - openedAt).count() >= 15)
			{
				myAns = 2;
				std::lock_guard lk(g_mtx);
				g_pingCheckMyAnswer = 2;
			}

			if (myAns == 2 || peerAns == 2)
			{
				for (int k = 0; k < 3; ++k)
					SendS4pgAnswer(myAns ? myAns : 2u, measuredMs);
				CloseS4pgSocket();
				{
					std::lock_guard lk(g_mtx);
					g_pingCheckActive = false;
					g_pingCheckMyAnswer = 0;
					g_pingCheckPeerAnswer = 0;
					g_codePrompt = CodePromptKind::None;
					g_codePromptError.clear();
					if (g_pendingNativePopup.purpose == NativePopupPurpose::RankedPingCheck)
						g_pendingNativePopup.valid = false;
					g_onlineCssLock = false;
					g_hasActiveHandover = false;
					g_activeHandover = {};
					SetTransientCssErrorLocked("Match cancelled (high ping)", 4);
				}
				if (g_nativePopupOpen.load(std::memory_order_acquire))
					g_pendingCloseNativePopup.store(true, std::memory_order_release);
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					BrawlOnlineCore::RankedOnPingDeclined();
					BrawlOnlineCore::NotifyMatchSessionEnded();
				}
				const bool requeued = StartMatchmaking(BrawlOnlineCore::SearchMode::Ranked, {});
				{
					std::lock_guard lk(g_mtx);
					if (requeued)
					{
						SetTransientCssErrorLocked("Match cancelled (high ping) - searching again", 4);
					}
					else
					{
						g_onlineCssLock = false;
						SetTransientCssErrorLocked("Match cancelled (high ping)", 4);
					}
				}
				if (!requeued)
					g_state.store(State::LocalCssIdle, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4S4PG] High-ping match cancelled (myAns={}, peerAns={}, rtt={}ms, requeued={})",
					myAns, peerAns, measuredMs, requeued ? 1 : 0);
				return;
			}

			if (myAns == 1 && peerAns == 1)
			{
				for (int k = 0; k < 3; ++k)
					SendS4pgAnswer(1u, measuredMs);
				CloseS4pgSocket();
				BrawlOnlineCore::MatchHandover ho{};
				MatchSetup setup{};
				bool enableCp = false;
				bool skipStrike = false;
				{
					std::lock_guard lk(g_mtx);
					g_pingCheckActive = false;
					g_pingCheckMyAnswer = 0;
					g_pingCheckPeerAnswer = 0;
					g_codePrompt = CodePromptKind::None;
					g_codePromptError.clear();
					if (g_pendingNativePopup.purpose == NativePopupPurpose::RankedPingCheck)
						g_pendingNativePopup.valid = false;
					ho = g_pingCheckHandover;
					setup = g_pingCheckSetup;
					enableCp = g_pingCheckEnableCharPick;
					skipStrike = g_pingCheckSkipStageStrike;
				}
				if (g_nativePopupOpen.load(std::memory_order_acquire))
					g_pendingCloseNativePopup.store(true, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4S4PG] High-ping match accepted by both peers (rtt={}ms) — proceeding", measuredMs);
				StartAfterPreMatch(ho, setup, enableCp, skipStrike);
			}
		}

		void PumpS4cpSocket() noexcept
		{
			bool active = false;
			bool shouldSend = false;
			std::chrono::steady_clock::time_point deadline{};
			{
				std::lock_guard lk(g_mtx);
				active = g_charPickActive;
				deadline = g_charPickDeadline;
			}
			if (!active)
				return;

			const auto now = std::chrono::steady_clock::now();
			{
				std::lock_guard slk(g_s4cpMtx);
				if (now >= g_s4cpNextSend)
					shouldSend = true;
			}
			if (shouldSend)
				SendS4cpPacket();

			bool peerChanged = false;
			{
				std::lock_guard slk(g_s4cpMtx);
				if (g_s4cpSock != INVALID_SOCKET)
				{
					for (int iter = 0; iter < 16; ++iter)
					{
						PreMatchPacket rx{};
						sockaddr_storage from{};
						socklen_t fromLen = sizeof(from);
						const int n = ::recvfrom(g_s4cpSock, reinterpret_cast<char*>(&rx), sizeof(rx), 0,
						                         reinterpret_cast<sockaddr*>(&from), &fromLen);
						if (n != static_cast<int>(sizeof(rx)))
							break;
						if (std::memcmp(rx.magic, "S4MS", 4) != 0 || rx.version != 1 || rx.slot >= 8 || (rx.reserved[1] & 2u) == 0u)
							continue;
						std::lock_guard lk(g_mtx);
						if (rx.slot == static_cast<uint8_t>(g_charPickHandover.localSlot))
							continue;
						const bool locked = (rx.reserved[1] & 1u) != 0u;
						if (locked && (!g_charPickPeerLocked || g_charPickPeerFighter != rx.fighterId || g_charPickPeerCostume != rx.costumeId))
						{
							g_charPickPeerLocked = true;
							g_charPickPeerFighter = rx.fighterId;
							g_charPickPeerCostume = rx.costumeId;
							rx.nametag[sizeof(rx.nametag) - 1] = '\0';
							if (rx.nametag[0] != '\0')
								g_charPickPeerName = rx.nametag;
							peerChanged = true;
							cemuLog_log(LogType::Force, "[Smash4S4CP] Peer slot={} LOCKED fighter={} costume={}", rx.slot, rx.fighterId, rx.costumeId);
						}
					}
				}
			}
			if (peerChanged)
			{
				std::lock_guard lk(g_mtx);
				g_cssMsbtRefreshPending = true;
			}

			bool autoLock = false;
			bool bothLocked = false;
			BrawlOnlineCore::MatchHandover ho{};
			MatchSetup setup{};
			bool skipStrike = false;
			{
				std::lock_guard lk(g_mtx);
				if (!g_charPickMyLocked && now >= deadline)
				{
					const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
					g_charPickMyLocked = true;
					g_onlineCssLock = true;
					g_activeSetup.players[mySlot].fighterId = (g_rememberedFighterId != 0xFFu) ? g_rememberedFighterId : 4u;
					g_activeSetup.players[mySlot].costumeId = g_rememberedCostumeId;
					autoLock = true;
				}
				if (g_charPickMyLocked && g_charPickPeerLocked)
				{
					bothLocked = true;
					ho = g_charPickHandover;
					const int mySlot = std::clamp(ho.localSlot, 0, 7);
					for (const auto& p : ho.players)
					{
						if (!p.isLocal && p.slot >= 0 && p.slot < 8 && g_charPickPeerFighter != 0xFFu)
						{
							g_activeSetup.players[p.slot].fighterId = g_charPickPeerFighter;
							g_activeSetup.players[p.slot].costumeId = g_charPickPeerCostume;
							break;
						}
					}
					(void)mySlot;
					ResolveRandomFighters(g_activeSetup, ho.matchId);
					ResolveColorClashes(g_activeSetup, false);
					setup = g_activeSetup;
					skipStrike = g_charPickSkipStageStrike;
					g_charPickActive = false;
					g_charPickMyLocked = false;
					g_charPickPeerLocked = false;
					g_onlineCssLock = false;
				}
			}
			if (autoLock)
				SendS4cpPacket();
			if (bothLocked)
			{
				for (int k = 0; k < 3; ++k)
					SendS4cpPacket();
				CloseS4cpSocket();
				cemuLog_log(LogType::Force, "[Smash4S4CP] Both players locked — advancing to Stage Select (skipStrike={})", skipStrike ? 1 : 0);
				if (!skipStrike && g_seqSceneThis >= 0x10000000u && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
				{
					{
						std::lock_guard lk(g_mtx);
						g_hasPendingNetHandover = true;
						g_pendingNetHandover = ho;
					}
					const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
					StartS4ssSocket(ho.localPort, ho.localSlot, ho.players, matchHash);
					EnterStageSelectForStrike(setup, ho.localSlot, ho.starters, ho.stages, true);
				}
				else
				{
					std::vector<Rollback::GameplayNetPeer> peers;
					peers.reserve(ho.players.size());
					for (const auto& p : ho.players)
					{
						Rollback::GameplayNetPeer gp{};
						gp.slot = p.slot;
						gp.isLocal = p.isLocal;
						gp.host = p.endpointIp;
						gp.port = p.endpointPort;
						gp.host6 = p.endpointIp6;
						gp.port6 = p.endpointPort6;
						gp.name = p.displayName;
						gp.code = p.connectCode;
						peers.push_back(std::move(gp));
					}
					const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
					if (auto err = Rollback::ConfigureGameplayNetHandover(ho.localSlot, ho.localPort, peers, -1, gcMask != 0u, gcMask))
					{
						cemuLog_log(LogType::Force, "[Smash4S4CP] Post-char-pick netplay configure failed: {}", *err);
						BrawlOnlineCore::NotifyMatchSessionEnded();
						g_state.store(State::LocalCssIdle, std::memory_order_release);
					}
					else
					{
						RequestMatchLaunch(setup);
					}
				}
			}
		}

		// Fast pre-match UDP pick/KeyConfig/controller exchange + S4SK 16-byte setup-key barrier
		// + optional Ranked S4PG ping-check burst on the punched localPort before GekkoNet binds it.
		PreMatchOutcome ExchangePreMatchPicks(const BrawlOnlineCore::MatchHandover& ho, MatchSetup& setup, uint8_t& gcSlotMaskOut,
		                                      bool enforceTeamColors, bool enableCharPick, bool skipPingCheck, bool skipStageStrike) noexcept
		{
			gcSlotMaskOut = 0u;
			const bool localIsGc = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube);
			if (ho.localSlot >= 0 && ho.localSlot < 4 && localIsGc)
				gcSlotMaskOut |= static_cast<uint8_t>(1u << ho.localSlot);

			if (ho.localPort == 0 || ho.players.size() < 2)
			{
				ResolveRandomFighters(setup, ho.matchId);
				ResolveColorClashes(setup, enforceTeamColors);
				g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);
				return PreMatchOutcome::Ok;
			}

			bool hasRemoteHuman = false;
			for (const auto& p : ho.players)
			{
				if (!p.isLocal && !p.isBot &&
				    ((!p.endpointIp.empty() && p.endpointPort != 0) ||
				     (!p.endpointIp6.empty() && p.endpointPort6 != 0)))
				{
					hasRemoteHuman = true;
					break;
				}
			}
			if (!hasRemoteHuman)
			{
				ResolveRandomFighters(setup, ho.matchId);
				ResolveColorClashes(setup, enforceTeamColors);
				g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);
				return PreMatchOutcome::Ok;
			}

			PreMatchPacket localPkt{};
			std::memcpy(localPkt.magic, "S4MS", 4);
			localPkt.version = 1;
			localPkt.slot = static_cast<uint8_t>(std::clamp(ho.localSlot, 0, 7));
			localPkt.fighterId = setup.players[localPkt.slot].fighterId;
			localPkt.costumeId = setup.players[localPkt.slot].costumeId;
			localPkt.hasKeyConfig = setup.players[localPkt.slot].hasKeyConfig ? 1u : 0u;
			localPkt.stageVote = setup.stageId;
			localPkt.reserved[0] = localIsGc ? 1u : 0u;
			if (localPkt.hasKeyConfig)
				std::memcpy(localPkt.keyConfig, setup.players[localPkt.slot].keyConfig.data(), 60);
			std::strncpy(localPkt.nametag, setup.players[localPkt.slot].nametag.c_str(), sizeof(localPkt.nametag) - 1);

			bool isV6 = false;
			SOCKET sock = OpenDualStackUdpSocket(ho.localPort, isV6);
			if (sock == INVALID_SOCKET)
			{
				ResolveRandomFighters(setup, ho.matchId);
				ResolveColorClashes(setup, enforceTeamColors);
				g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);
				return PreMatchOutcome::Ok;
			}
			std::vector<std::pair<int, UdpAddr>> remotes;
			for (const auto& p : ho.players)
			{
				if (p.isLocal || p.isBot)
					continue;
				std::vector<UdpAddr> eps;
				AppendPlayerEndpoints(p, isV6, eps);
				for (auto& ep : eps)
					remotes.emplace_back(p.slot, ep);
			}

			std::array<bool, 8> received{};
			received[localPkt.slot] = true;
			cemuLog_log(LogType::Force, "[Smash4S4MS] Starting pick exchange on UDP {} (localSlot={}, fighter={}, costume={}, kc={}, ctrl={}, name='{}', remotes={})",
				ho.localPort, localPkt.slot, localPkt.fighterId, localPkt.costumeId, localPkt.hasKeyConfig,
				localPkt.reserved[0], localPkt.nametag, remotes.size());
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
			auto nextSend = std::chrono::steady_clock::now();

			while (std::chrono::steady_clock::now() < deadline)
			{
				const auto now = std::chrono::steady_clock::now();
				if (now >= nextSend)
				{
					for (const auto& [rslot, ra] : remotes)
						::sendto(sock, reinterpret_cast<const char*>(&localPkt), sizeof(localPkt), 0,
						         reinterpret_cast<const sockaddr*>(&ra.first), ra.second);
					nextSend = now + std::chrono::milliseconds(50);
				}

				bool allGot = true;
				for (const auto& [rslot, ra] : remotes)
				{
					if (rslot >= 0 && rslot < 8 && !received[rslot])
					{
						allGot = false;
						break;
					}
				}
				if (allGot)
				{
					// Send 3 final courtesy packets so the peer never times out waiting on ours.
					for (int k = 0; k < 3; ++k)
						for (const auto& [rslot, ra] : remotes)
							::sendto(sock, reinterpret_cast<const char*>(&localPkt), sizeof(localPkt), 0,
							         reinterpret_cast<const sockaddr*>(&ra.first), ra.second);
					cemuLog_log(LogType::Force, "[Smash4S4MS] Pick exchange COMPLETE (P1 f={}/c={} kc={}, P2 f={}/c={} kc={}, gcMask=0x{:x})",
						setup.players[0].fighterId, setup.players[0].costumeId, setup.players[0].hasKeyConfig ? 1 : 0,
						setup.players[1].fighterId, setup.players[1].costumeId, setup.players[1].hasKeyConfig ? 1 : 0,
						gcSlotMaskOut);
					break;
				}

				PreMatchPacket rx{};
				sockaddr_storage from{};
				socklen_t fromLen = sizeof(from);
				const int n = ::recvfrom(sock, reinterpret_cast<char*>(&rx), sizeof(rx), 0,
				                         reinterpret_cast<sockaddr*>(&from), &fromLen);
				if (n == static_cast<int>(sizeof(rx)) && std::memcmp(rx.magic, "S4MS", 4) == 0 && rx.version == 1 && rx.slot < 8)
				{
					if (!received[rx.slot])
					{
						received[rx.slot] = true;
						auto& dst = setup.players[rx.slot];
						dst.active = true;
						if (rx.fighterId != 0xFF)
							dst.fighterId = rx.fighterId;
						dst.costumeId = rx.costumeId;
						if (rx.reserved[0] == 1u && rx.slot < 4)
							gcSlotMaskOut |= static_cast<uint8_t>(1u << rx.slot);
						if (rx.hasKeyConfig)
						{
							dst.hasKeyConfig = true;
							std::memcpy(dst.keyConfig.data(), rx.keyConfig, 60);
						}
						rx.nametag[sizeof(rx.nametag) - 1] = '\0';
						if (rx.nametag[0] != '\0')
							dst.nametag = rx.nametag;
						cemuLog_log(LogType::Force, "[Smash4S4MS] Received peer slot={} fighter={} costume={} kc={} ctrl={} name='{}'",
							rx.slot, dst.fighterId, dst.costumeId, rx.hasKeyConfig, rx.reserved[0], dst.nametag);
					}
				}
				else
				{
#if BOOST_OS_LINUX || BOOST_OS_MACOS || BOOST_OS_BSD
					pollfd pfd{ sock, POLLIN, 0 };
					::poll(&pfd, 1, 20);
#endif
				}
			}

			// Canonicalize Random picks, padSlots (GC -> 9+s, VPAD -> 0, KPAD -> s+1), and color clashes before computing S4SK!
			ResolveRandomFighters(setup, ho.matchId);
			for (int s = 0; s < 4; ++s)
			{
				auto& p = setup.players[s];
				if (!p.active || p.isCpu)
					continue;
				if ((gcSlotMaskOut & (1u << s)) != 0u)
					p.padSlot = static_cast<int8_t>(9 + s);
				else
					p.padSlot = (s == 0) ? 0 : static_cast<int8_t>(s + 1);
			}
			ResolveColorClashes(setup, enforceTeamColors);
			g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);

			// S4SK 16-byte setup-key pre-Frame-0 confirmation barrier (closes the socket BEFORE GekkoNet binds localPort).
			struct alignas(8) SetupKeyPacket
			{
				char magic[4];    // "S4SK"
				uint8_t version;  // 1
				uint8_t slot;     // 0..7
				uint8_t reserved[2];
				uint64_t setupKey;
			};
			static_assert(sizeof(SetupKeyPacket) == 16);

			const uint64_t localKey = ComputeMatchSetupKey(setup, gcSlotMaskOut);
			SetupKeyPacket localSk{};
			std::memcpy(localSk.magic, "S4SK", 4);
			localSk.version = 1;
			localSk.slot = localPkt.slot;
			localSk.setupKey = localKey;

			std::array<bool, 8> skGot{};
			skGot[localPkt.slot] = true;
			bool mismatch = false;
			const auto skDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
			auto nextSkSend = std::chrono::steady_clock::now();

			while (std::chrono::steady_clock::now() < skDeadline && !mismatch)
			{
				const auto now = std::chrono::steady_clock::now();
				if (now >= nextSkSend)
				{
					for (const auto& [rslot, ra] : remotes)
						::sendto(sock, reinterpret_cast<const char*>(&localSk), sizeof(localSk), 0,
						         reinterpret_cast<const sockaddr*>(&ra.first), ra.second);
					nextSkSend = now + std::chrono::milliseconds(50);
				}

				bool allSk = true;
				for (const auto& [rslot, ra] : remotes)
				{
					if (rslot >= 0 && rslot < 8 && !skGot[rslot])
					{
						allSk = false;
						break;
					}
				}
				if (allSk)
				{
					for (int k = 0; k < 3; ++k)
						for (const auto& [rslot, ra] : remotes)
							::sendto(sock, reinterpret_cast<const char*>(&localSk), sizeof(localSk), 0,
							         reinterpret_cast<const sockaddr*>(&ra.first), ra.second);
					cemuLog_log(LogType::Force, "[Smash4S4SK] Setup key matched: 0x{:016x}", static_cast<unsigned long long>(localKey));
					break;
				}

				SetupKeyPacket rxSk{};
				sockaddr_storage from{};
				socklen_t fromLen = sizeof(from);
				const int n = ::recvfrom(sock, reinterpret_cast<char*>(&rxSk), sizeof(rxSk), 0,
				                         reinterpret_cast<sockaddr*>(&from), &fromLen);
				if (n == static_cast<int>(sizeof(rxSk)) && std::memcmp(rxSk.magic, "S4SK", 4) == 0 && rxSk.version == 1 && rxSk.slot < 8)
				{
					if (rxSk.setupKey != localKey)
					{
						cemuLog_log(LogType::Force, "[Smash4S4SK] SETUP KEY MISMATCH! local=0x{:016x} peer[slot={}]=0x{:016x}",
							static_cast<unsigned long long>(localKey), rxSk.slot, static_cast<unsigned long long>(rxSk.setupKey));
						mismatch = true;
						break;
					}
					skGot[rxSk.slot] = true;
				}
				else
				{
#if BOOST_OS_LINUX || BOOST_OS_MACOS || BOOST_OS_BSD
					pollfd pfd{ sock, POLLIN, 0 };
					::poll(&pfd, 1, 20);
#endif
				}
			}

			if (!mismatch && ho.mode == BrawlOnlineCore::SearchMode::Ranked && !skipPingCheck && !remotes.empty())
			{
				const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
				std::array<std::chrono::steady_clock::time_point, 8> sentAt{};
				std::array<bool, 8> gotPong{};
				std::vector<uint32_t> rtts;
				rtts.reserve(8);
				uint32_t nextSeq = 0;
				auto nextPing = std::chrono::steady_clock::now();
				const auto burstDeadline = nextPing + std::chrono::milliseconds(600);
				while (std::chrono::steady_clock::now() < burstDeadline)
				{
					const auto now = std::chrono::steady_clock::now();
					if (nextSeq < 8 && now >= nextPing)
					{
						PingProbePacket pg{};
						std::memcpy(pg.magic, "S4PG", 4);
						pg.version = 1;
						pg.kind = 0;
						pg.slot = localPkt.slot;
						pg.matchIdHash = matchHash;
						pg.seq = nextSeq;
						sentAt[nextSeq] = now;
						for (const auto& [rslot, ra] : remotes)
							::sendto(sock, reinterpret_cast<const char*>(&pg), sizeof(pg), 0,
							         reinterpret_cast<const sockaddr*>(&ra.first), ra.second);
						++nextSeq;
						nextPing = now + std::chrono::milliseconds(35);
					}
					if (rtts.size() >= 8)
						break;
					PingProbePacket rx{};
					sockaddr_storage from{};
					socklen_t fromLen = sizeof(from);
					const int n = ::recvfrom(sock, reinterpret_cast<char*>(&rx), sizeof(rx), 0,
					                         reinterpret_cast<sockaddr*>(&from), &fromLen);
					if (n == static_cast<int>(sizeof(rx)) && std::memcmp(rx.magic, "S4PG", 4) == 0 &&
					    rx.version == 1 && rx.matchIdHash == matchHash)
					{
						if (rx.kind == 0)
						{
							PingProbePacket pong = rx;
							pong.kind = 1;
							pong.slot = localPkt.slot;
							::sendto(sock, reinterpret_cast<const char*>(&pong), sizeof(pong), 0,
							         reinterpret_cast<const sockaddr*>(&from), fromLen);
						}
						else if (rx.kind == 1 && rx.seq < 8 && !gotPong[rx.seq])
						{
							gotPong[rx.seq] = true;
							const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
								std::chrono::steady_clock::now() - sentAt[rx.seq]).count();
							const uint32_t rttMs = std::max<uint32_t>(1u, static_cast<uint32_t>((us + 999) / 1000));
							rtts.push_back(rttMs);
						}
					}
					else
					{
#if BOOST_OS_LINUX || BOOST_OS_MACOS || BOOST_OS_BSD
						pollfd pfd{ sock, POLLIN, 0 };
						::poll(&pfd, 1, 10);
#endif
					}
				}
				uint32_t myRtt = 0;
				if (!rtts.empty())
				{
					std::sort(rtts.begin(), rtts.end());
					myRtt = rtts[rtts.size() / 2];
				}
				uint32_t peerRtt = 0;
				bool gotPeerSummary = false;
				PingProbePacket sum{};
				std::memcpy(sum.magic, "S4PG", 4);
				sum.version = 1;
				sum.kind = 2;
				sum.slot = localPkt.slot;
				sum.answer = 0;
				sum.matchIdHash = matchHash;
				sum.reportedRttMs = myRtt;
				auto nextSum = std::chrono::steady_clock::now();
				const auto sumDeadline = nextSum + std::chrono::milliseconds(250);
				while (std::chrono::steady_clock::now() < sumDeadline)
				{
					const auto now = std::chrono::steady_clock::now();
					if (now >= nextSum)
					{
						for (const auto& [rslot, ra] : remotes)
							::sendto(sock, reinterpret_cast<const char*>(&sum), sizeof(sum), 0,
							         reinterpret_cast<const sockaddr*>(&ra.first), ra.second);
						nextSum = now + std::chrono::milliseconds(40);
					}
					if (gotPeerSummary)
						break;
					PingProbePacket rx{};
					sockaddr_storage from{};
					socklen_t fromLen = sizeof(from);
					const int n = ::recvfrom(sock, reinterpret_cast<char*>(&rx), sizeof(rx), 0,
					                         reinterpret_cast<sockaddr*>(&from), &fromLen);
					if (n == static_cast<int>(sizeof(rx)) && std::memcmp(rx.magic, "S4PG", 4) == 0 &&
					    rx.version == 1 && rx.matchIdHash == matchHash)
					{
						if (rx.kind == 0)
						{
							PingProbePacket pong = rx;
							pong.kind = 1;
							pong.slot = localPkt.slot;
							::sendto(sock, reinterpret_cast<const char*>(&pong), sizeof(pong), 0,
							         reinterpret_cast<const sockaddr*>(&from), fromLen);
						}
						else if (rx.kind == 2 && rx.slot != localPkt.slot)
						{
							peerRtt = rx.reportedRttMs;
							gotPeerSummary = true;
							for (int k = 0; k < 2; ++k)
								for (const auto& [rslot, ra] : remotes)
									::sendto(sock, reinterpret_cast<const char*>(&sum), sizeof(sum), 0,
									         reinterpret_cast<const sockaddr*>(&ra.first), ra.second);
						}
					}
					else
					{
#if BOOST_OS_LINUX || BOOST_OS_MACOS || BOOST_OS_BSD
						pollfd pfd{ sock, POLLIN, 0 };
						::poll(&pfd, 1, 10);
#endif
					}
				}
				const uint32_t agreedRtt = std::max(myRtt, peerRtt);
				const uint32_t threshMs = g_pingCheckThresholdMs.load(std::memory_order_acquire);
				cemuLog_log(LogType::Force, "[Smash4S4PG] Ranked ping check: my={}ms peer={}ms agreed={}ms threshold={}ms (samples={})",
					myRtt, peerRtt, agreedRtt, threshMs, rtts.size());
				if (agreedRtt >= threshMs)
				{
					CloseS4pgSocket();
					{
						std::lock_guard slk(g_s4pgMtx);
						g_s4pgSock = sock;
						g_s4pgRemotes.clear();
						for (const auto& [rslot, ra] : remotes)
							g_s4pgRemotes.push_back(ra);
						g_s4pgMatchHash = matchHash;
						g_s4pgLocalSlot = localPkt.slot;
					}
					{
						std::lock_guard lk(g_mtx);
						g_pingCheckActive = true;
						g_pingCheckMeasuredMs = agreedRtt;
						g_pingCheckMyAnswer = 0;
						g_pingCheckPeerAnswer = 0;
						g_pingCheckOpenedAt = std::chrono::steady_clock::now();
						g_pingCheckHandover = ho;
						g_pingCheckSetup = setup;
						g_pingCheckEnableCharPick = enableCharPick;
						g_pingCheckSkipStageStrike = skipStageStrike;
					}
					if (g_hasNativePopup)
						QueueNativePopup(1u, "High Ping (" + std::to_string(agreedRtt) + " ms)\nPlay anyway?", 0u, NativePopupPurpose::RankedPingCheck);
					else
						OpenCodePrompt(CodePromptKind::RankedPingPopup);
					return PreMatchOutcome::PendingPingCheck;
				}
			}

			closesocket(sock);
			return mismatch ? PreMatchOutcome::Mismatch : PreMatchOutcome::Ok;
		}

		// Self-test state (CEMU_SMASH4_GP_TEST=1):
		// Boots to CSS -> captures BaseSnapshot -> launches Game 1 (Mario vs Luigi on Battlefield) ->
		// engages gameplay-only rollback at OnSimStart -> runs 120f -> verifies RAM hash ->
		// triggers Salty Runback (Game 2 via RestoreBaseSnapshot + same seed) -> verifies exact match hash!
		struct SelfTestState
		{
			bool enabled = false;
			int stage = 0; // 0=wait_base, 1=game1_launching, 2=game1_running, 3=game2_launching, 4=game2_running, 5=done
			uint64_t game1ThrPostRestore = 0;
			uint64_t game1HashAt0 = 0;
			uint64_t game1ThrAt0 = 0;
			uint64_t game1VcycAt0 = 0;
			uint64_t game1HashAt60 = 0;
			uint64_t game2HashAt60 = 0;
		};
		SelfTestState g_selfTest;

		uint64_t Fnv1a64(const std::string& s) noexcept
		{
			uint64_t h = 14695981039346656037ULL;
			for (unsigned char c : s)
			{
				h ^= c;
				h *= 1099511628211ULL;
			}
			return h ? h : 0x534D345355533330ULL;
		}

		void EnsureBrawlOnlineCoreInit()
		{
			if (g_coreInited || !BrawlOnlineCore::IsAvailable())
				return;
			g_coreInited = true;

			std::string onlineDir;
			if (const char* envDir = std::getenv("CEMU_BRAWL_ONLINE_DIR"); envDir && envDir[0])
				onlineDir = envDir;
			else if (auto cliDir = LaunchSettings::GetBrawlOnlineDir(); cliDir.has_value() && !cliDir->empty())
				onlineDir = cliDir->string();
			else
				onlineDir = ActiveSettings::GetUserDataPath("brawlonline").string();

			std::string mmHost = "mm.brawlonline.net";
			if (const char* envHost = std::getenv("CEMU_BRAWL_ONLINE_MM_HOST"); envHost && envHost[0])
				mmHost = envHost;

			uint16_t mmPort = 43114;
			if (const char* envPort = std::getenv("CEMU_BRAWL_ONLINE_MM_PORT"); envPort && envPort[0])
			{
				const unsigned long p = std::strtoul(envPort, nullptr, 10);
				if (p > 0 && p <= 65535)
					mmPort = static_cast<uint16_t>(p);
			}

			std::string accountsUrl = "https://accounts.brawlonline.net";
			if (const char* envAcc = std::getenv("CEMU_BRAWL_ONLINE_ACCOUNTS_URL"); envAcc && envAcc[0])
				accountsUrl = envAcc;

			BrawlOnlineCore::HostCallbacks cb{};
			cb.onScreenMessage = [](const std::string& text, uint32_t, uint32_t) {
				cemuLog_log(LogType::Force, "[BrawlOnlineCore] {}", text);
			};
			{
				std::lock_guard lk(g_mtx);
				g_onlineDir = onlineDir;
			}
			BrawlOnlineCore::Init(onlineDir, mmHost, mmPort, accountsUrl, std::move(cb));
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			EnsurePersistedPickLoaded(acc.uid);
		}

		MatchSetup BuildSetupFromHandover(const BrawlOnlineCore::MatchHandover& ho)
		{
			RoomRulesConfig rules{};
			bool inRoom = false;
			BrawlOnlineCore::RoomSnapshot rm{};
			{
				std::lock_guard lk(g_mtx);
				rules = g_roomRules;
				inRoom = g_inRoomSessionMode;
			}
			if (inRoom)
			{
				rm = GetEffectiveRoomSnapshot();
				if (rm.rules.valid)
				{
					rules.stocks = rm.rules.stocks;
					rules.timeMinutes = rm.rules.timeMinutes;
					rules.teamAttack = rm.rules.teamAttack;
				}
			}

			// Refresh live NameTag KeyConfig unless explicitly test-overridden.
			std::array<uint8_t, 60> liveKc{};
			std::string liveTag;
			bool hasLiveKc = false;
			{
				std::lock_guard lk(g_mtx);
				if (g_testKeyConfigOverride)
				{
					hasLiveKc = true;
					liveKc = g_testKeyConfig;
				}
			}
			if (!hasLiveKc)
			{
				hasLiveKc = ReadLocalCssKeyConfig(liveKc, liveTag);
				std::lock_guard lk(g_mtx);
				g_hasRememberedKeyConfig = hasLiveKc;
				if (hasLiveKc)
					g_rememberedKeyConfig = liveKc;
				if (!liveTag.empty())
					g_rememberedNameTag = liveTag;
			}

			MatchSetup s{};
			s.stageId = (!ho.starters.empty() && ho.starters[0] < 0xFF) ? static_cast<uint8_t>(ho.starters[0]) : 1u;
			s.stageForm = 0;
			s.bgmId = 0xFF;
			s.stockCount = inRoom ? rules.stocks : 2u;
			s.timeMinutes = inRoom ? rules.timeMinutes : 6u;
			s.teamBattle = inRoom && (rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa);
			s.teamAttack = inRoom ? rules.teamAttack : true;
			s.pauseEnabled = inRoom ? rules.pauseNormal : false;
			s.autoSkipResults = true;
			s.saltyRunback = inRoom ? (rules.bestOf <= 1u)
				: (ho.mode == BrawlOnlineCore::SearchMode::Unranked || ho.mode == BrawlOnlineCore::SearchMode::Direct);
			s.rankedMode = (!inRoom && ho.mode == BrawlOnlineCore::SearchMode::Ranked);
			s.startNetSession = true;
			s.matchSeed = Fnv1a64(ho.matchId);

			const bool localIsGc = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube);
			uint8_t humanMask = 0u;
			for (const auto& p : ho.players)
			{
				if (p.slot < 0 || p.slot >= 8)
					continue;
				auto& dst = s.players[p.slot];
				dst.active = true;
				dst.isCpu = p.isBot;
				if (!p.isBot && p.slot < 4)
					humanMask |= static_cast<uint8_t>(1u << p.slot);
				if (inRoom && p.slot < static_cast<int>(rm.slots.size()))
					dst.teamId = rm.slots[p.slot].team;
				dst.fighterId = p.isLocal ? g_rememberedFighterId : kDefaultRosterFighterIds[p.slot % 4];
				dst.costumeId = p.isLocal ? g_rememberedCostumeId : 0u;
				if (p.isLocal && hasLiveKc)
				{
					dst.hasKeyConfig = true;
					dst.keyConfig = liveKc;
				}
				if (p.isBot)
					dst.padSlot = -1;
				else if (p.isLocal && localIsGc)
					dst.padSlot = static_cast<int8_t>(9 + p.slot);
				else
					dst.padSlot = (p.slot == 0) ? 0 : static_cast<int8_t>(p.slot + 1); // 0=VPAD0, 2..4=KPAD0..2
				dst.nametag = !p.displayName.empty() ? p.displayName : (!liveTag.empty() && p.isLocal ? liveTag : p.connectCode);
			}
			g_activeHumanSlotMask.store(humanMask, std::memory_order_release);
			return s;
		}

		bool IsSelfTestEnvSet()
		{
			const char* v = std::getenv("CEMU_SMASH4_GP_TEST");
			return v && v[0] && v[0] != '0';
		}

		bool IsGameplayRollbackEnvSet()
		{
			const char* v = std::getenv("CEMU_SMASH4_GP_ROLLBACK");
			if (v && std::strcmp(v, "0") == 0)
				return false;
			return Rollback::IsEnabled() || (v && v[0] && v[0] != '0') || IsSelfTestEnvSet();
		}

		void UpdateSceneNameFromGuestArg(uint32_t strPtr) noexcept
		{
			if (strPtr < 0x02000000u || !memory_isAddressRangeAccessible(strPtr, 4))
				return;
			const char* s = reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(strPtr));
			char buf[96]{};
			size_t len = 0;
			for (; len + 1 < sizeof(buf); ++len)
			{
				const char c = s[len];
				if (c == '\0')
					break;
				if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7F)
					return;
				buf[len] = c;
			}
			if (len < 4)
				return;
			std::lock_guard lk(g_mtx);
			g_currentScene.assign(buf, len);
		}

		// ---- Guest Poyo hooks ----
		PoyoBridge::GuestHookAction HookReturnZero(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookReturnOne(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			ctx.gpr[3] = 1u;
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookReturnVoid(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookMsbtGetTextByLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t overrideVa = LookupMsbtOverrideGuestVa(ctx.gpr[4]);
			if (overrideVa != 0)
			{
				ctx.gpr[3] = overrideVa;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookLumenSetTextUtf16BySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// leaf=true: NEVER call CallGuest here — substitute ctx.gpr[5] in place!
			if (g_inPanelTextWrite || !g_onlineCssSession || !g_onCssLive)
				return PoyoBridge::GuestHookAction::RunOriginal;
			bool inRoom = false;
			uint32_t panelDoc = 0u;
			{
				std::lock_guard lk(g_mtx);
				inRoom = g_inRoomSessionMode;
				panelDoc = g_panelLumenDoc;
			}
			if (panelDoc == 0u || ctx.gpr[3] != panelDoc || ctx.gpr[4] < 11u || ctx.gpr[4] > 14u)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const int slot = static_cast<int>(ctx.gpr[4] - 11u);
			if (!inRoom && slot >= 2)
				return PoyoBridge::GuestHookAction::RunOriginal;
			std::string want;
			if (inRoom)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				bool localReady = false;
				{
					std::lock_guard lk(g_mtx);
					localReady = g_roomLocalReady;
				}
				want = BuildPanelDisplayName(rm, slot, localReady);
			}
			else
			{
				want = BuildNonRoomPanelDisplayName(slot);
			}
			const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slot), want);
			if (poolVa != 0u)
			{
				ctx.gpr[5] = poolVa;
				std::lock_guard lk(g_mtx);
				g_panelTexts[slot] = want;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookLumenSetTextByLabelFmtBySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// leaf=false: safe to call 0x02895AB4 to override panel nameplate (textIdx 11..14)
			if (g_inPanelTextWrite || !g_onlineCssSession || !g_onCssLive)
				return PoyoBridge::GuestHookAction::RunOriginal;
			bool inRoom = false;
			uint32_t panelDoc = 0u;
			{
				std::lock_guard lk(g_mtx);
				inRoom = g_inRoomSessionMode;
				panelDoc = g_panelLumenDoc;
			}
			if (panelDoc == 0u || ctx.gpr[3] != panelDoc || ctx.gpr[4] < 11u || ctx.gpr[4] > 14u)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const int slot = static_cast<int>(ctx.gpr[4] - 11u);
			if (!inRoom && slot >= 2)
				return PoyoBridge::GuestHookAction::RunOriginal;
			std::string want;
			if (inRoom)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				bool localReady = false;
				{
					std::lock_guard lk(g_mtx);
					localReady = g_roomLocalReady;
				}
				want = BuildPanelDisplayName(rm, slot, localReady);
			}
			else
			{
				want = BuildNonRoomPanelDisplayName(slot);
			}
			const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slot), want);
			if (poolVa != 0u)
			{
				g_inPanelTextWrite = true;
				PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, ctx.gpr[3], ctx.gpr[4], poolVa);
				g_inPanelTextWrite = false;
				std::lock_guard lk(g_mtx);
				g_panelTexts[slot] = want;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookLumenSetTextByLabelBySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// leaf=false: override panel nameplate (textIdx 11..14) on Room/1v1/2v2 CSS; keep StageSelect logging intact.
			if (!g_inPanelTextWrite && g_onlineCssSession && g_onCssLive)
			{
				bool inRoom = false;
				uint32_t panelDoc = 0u;
				{
					std::lock_guard lk(g_mtx);
					inRoom = g_inRoomSessionMode;
					panelDoc = g_panelLumenDoc;
				}
				if (panelDoc != 0u && ctx.gpr[3] == panelDoc && ctx.gpr[4] >= 11u && ctx.gpr[4] <= 14u)
				{
					const int slot = static_cast<int>(ctx.gpr[4] - 11u);
					if (inRoom || slot < 2)
					{
						std::string want;
						if (inRoom)
						{
							const auto rm = GetEffectiveRoomSnapshot();
							bool localReady = false;
							{
								std::lock_guard lk(g_mtx);
								localReady = g_roomLocalReady;
							}
							want = BuildPanelDisplayName(rm, slot, localReady);
						}
						else
						{
							want = BuildNonRoomPanelDisplayName(slot);
						}
						const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slot), want);
						if (poolVa != 0u)
						{
							g_inPanelTextWrite = true;
							PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, ctx.gpr[3], ctx.gpr[4], poolVa);
							g_inPanelTextWrite = false;
							std::lock_guard lk(g_mtx);
							g_panelTexts[slot] = want;
							return PoyoBridge::GuestHookAction::Return;
						}
					}
				}
			}
			if (!g_inOnlineStageStrike.load(std::memory_order_acquire) || !g_logMsbtLabels)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t lumen = ctx.gpr[3];
			const uint32_t slot = ctx.gpr[4];
			const uint32_t lblPtr = ctx.gpr[5];
			if (lblPtr >= 0x02000000u && memory_isAddressRangeAccessible(lblPtr, 4))
			{
				char lbuf[64]{};
				std::strncpy(lbuf, reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(lblPtr)), sizeof(lbuf) - 1);
				std::string key = std::to_string(lumen) + ":" + std::to_string(slot) + ":" + lbuf;
				std::lock_guard lk(g_mtx);
				if (g_sssLoggedTitleTexts.size() < 48 && g_sssLoggedTitleTexts.insert(key).second)
					cemuLog_log(LogType::Force, "[Smash4SssText] lumen=0x{:08x} slot={} label='{}'", lumen, slot, lbuf);
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCursorIdxToSlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// CSS::cursorIdxToSlot(cursorIdx) at 0x0290953C.
			// In Room mode with true 1:1 room-slot ordering (entry[slot].field9 == slot), swap cursor 0 <-> localSlot
			// so the single local hand cursor (cursor 0) always drives the local player's true room slot!
			bool inRoom = false;
			bool onCss = false;
			{
				std::lock_guard lk(g_mtx);
				inRoom = g_inRoomSessionMode && g_onlineCssSession;
				onCss = g_onCssLive;
			}
			if (!inRoom || !onCss)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const auto rm = GetEffectiveRoomSnapshot();
			const int localSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
			if (localSlot == 0)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t idx = ctx.gpr[3];
			if (idx == 0u)
			{
				ctx.gpr[3] = static_cast<uint32_t>(localSlot);
				return PoyoBridge::GuestHookAction::Return;
			}
			if (idx == static_cast<uint32_t>(localSlot))
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssOnClickFighter(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// CSS::onClickFighterIcon(r3=cssThis, r4=cursorObj, r5=actionType, r6=playerIdx, r7=fighterId) at 0x0204CC08.
			// Remap cursor 0's playerIdx (r6=0) -> localSlot so clicking a fighter updates entry[localSlot] & drops coin[localSlot].
			bool inRoom = false;
			bool onCss = false;
			{
				std::lock_guard lk(g_mtx);
				inRoom = g_inRoomSessionMode && g_onlineCssSession;
				onCss = g_onCssLive;
			}
			if (inRoom && onCss && ctx.gpr[6] == 0u)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				if (rm.localSlot > 0 && rm.localSlot < 4)
					ctx.gpr[6] = static_cast<uint32_t>(rm.localSlot);
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssUnselectFighter(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// CSS::unselectFighter(r3=cssThis, r4=slot, r5=cursorIdx) at 0x0204CD6C.
			// Inside 0x0204CD6C, holderSlot = sub_0290953C(r5). Pass r5=localSlot when unselecting localSlot via cursor 0
			// so sub_0290953C(localSlot) returns 0 -> CursorManager (0x0289FF94) places coin[localSlot] into cursors[0]!
			bool inRoom = false;
			bool onCss = false;
			{
				std::lock_guard lk(g_mtx);
				inRoom = g_inRoomSessionMode && g_onlineCssSession;
				onCss = g_onCssLive;
			}
			if (inRoom && onCss && ctx.gpr[5] == 0u)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				if (rm.localSlot > 0 && rm.localSlot < 4 && ctx.gpr[4] == static_cast<uint32_t>(rm.localSlot))
					ctx.gpr[5] = static_cast<uint32_t>(rm.localSlot);
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookPanelNametagRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// CSS::panelNametag_refresh(widgetThis) at 0x028B7430.
			const uint32_t widgetThis = ctx.gpr[3];
			if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x38u, 4))
			{
				const uint8_t panelSlot = ReadU8(widgetThis + 0x18u);
				const uint32_t node = ReadBE32(widgetThis + 0x30u);
				const uint32_t doc = (node >= 0x10000000u && memory_isAddressRangeAccessible(node + 0x2Cu, 4))
					? ReadBE32(node + 0x2Cu) : 0u;
				std::lock_guard lk(g_mtx);
				if (panelSlot < 4u)
					g_panelNametagObj[panelSlot] = widgetThis;
				if (doc >= 0x10000000u)
					g_panelLumenDoc = doc;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCpuDialRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// leaf=false: hide "CPU Lv. 3" dial completely on Online CSS so SIT OUT / WATCHING cards stay clean grey.
			bool hide = false;
			{
				std::lock_guard lk(g_mtx);
				hide = g_onlineCssSession && g_onCssLive;
			}
			if (!hide || !g_hasLumenMcCopyHandle || !g_hasLumenMcSetVisible || !g_hasLumenMcReleaseHandle)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t dialThis = ctx.gpr[3];
			if (dialThis >= 0x10000000u && memory_isAddressRangeAccessible(dialThis + 0x24u, 8) &&
			    memory_isAddressRangeAccessible(kVaCpuDialHandleScratch, 8))
			{
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, kVaCpuDialHandleScratch, dialThis + 0x24u);
				PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaCpuDialHandleScratch, 0u);
				PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaCpuDialHandleScratch, 2u);
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCpuDialHitTest(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			std::lock_guard lk(g_mtx);
			if (g_onlineCssSession && g_onCssLive)
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		// ---- Native CSS Lumen polish hooks (btn_08 wrench, panel nothing/ctr, win counter) ----
		int FindPanelWidgetSlot(const std::array<uint32_t, 4>& arr, uint32_t widgetPtr) noexcept
		{
			for (int i = 0; i < 4; ++i)
			{
				if (arr[i] != 0u && arr[i] == widgetPtr)
					return i;
			}
			return -1;
		}

		bool ShouldHidePanelPrompt(int slotIdx, bool inRoom)
		{
			if (slotIdx < 0 || slotIdx >= 4)
				return false;
			if (!inRoom)
			{
				if (slotIdx != 1)
					return false;
				std::lock_guard lk(g_mtx);
				return !g_inTwosPartyMode && !g_charPickActive && !g_directPeerConnected && g_rankedOpponentName.empty();
			}
			const auto rm = GetEffectiveRoomSnapshot();
			if (slotIdx >= static_cast<int>(rm.slots.size()))
				return true;
			const auto& sl = rm.slots[slotIdx];
			if (!sl.occupied && !sl.open)
				return true; // CLOSED
			if (sl.occupied && (sl.sittingOut || sl.watching))
				return true; // SIT OUT / WATCHING
			const int localRoomSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
			if (sl.occupied && slotIdx != localRoomSlot)
				return true; // occupied remote panel
			if (sl.occupied && slotIdx == localRoomSlot)
			{
				std::lock_guard lk(g_mtx);
				return g_localCoinPlaced || g_roomLocalReady;
			}
			return false;
		}

		PoyoBridge::GuestHookAction HookBtn08CustomWidgetRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (ctx.gpr[3] >= 0x10000000u)
				g_btn08Widget.store(ctx.gpr[3], std::memory_order_release);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookPanelNothingCtrCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t w = ctx.gpr[3];
			if (w >= 0x10000000u)
			{
				std::lock_guard lk(g_mtx);
				if (FindPanelWidgetSlot(g_panelNothingCtrWidgets, w) < 0 && g_panelNothingCtrCount < 4u)
					g_panelNothingCtrWidgets[g_panelNothingCtrCount++] = w;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		void HidePanelNothingCtrNative(PoyoBridge::GuestHookContext& ctx, uint32_t w) noexcept
		{
			if (w < 0x10000000u || !g_hasLumenMcSetVisible)
				return;
			const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
			if (g_hasLumenMcCopyHandle && g_hasLumenMcGetChildByPath && g_hasLumenMcReleaseHandle &&
			    memory_isAddressRangeAccessible(w + 0x1Cu, 8u) &&
			    memory_isAddressRangeAccessible(kVaNothingTmpScratch, 8u) &&
			    memory_isAddressRangeAccessible(kVaNothingChildScratch, 8u) &&
			    memory_isAddressRangeAccessible(kVaNothingNameScratch, 16u))
			{
				char* nmDst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(kVaNothingNameScratch));
				std::memcpy(nmDst, "nothing_mc\0", 11u);
				std::memset(memory_getPointerFromVirtualOffset(kVaNothingTmpScratch), 0, 8u);
				std::memset(memory_getPointerFromVirtualOffset(kVaNothingChildScratch), 0, 8u);
				PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, kVaNothingTmpScratch, w + 0x1Cu);
				if (ReadBE32(kVaNothingTmpScratch) != 0u)
				{
					PoyoBridge::CallGuest(ctx, kVaLumenMcGetChildByPath, kVaNothingChildScratch, kVaNothingTmpScratch, kVaNothingNameScratch);
					if (ReadBE32(kVaNothingChildScratch) != 0u)
						PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaNothingChildScratch, 0u);
					PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaNothingChildScratch, 2u);
				}
				PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaNothingTmpScratch, 2u);
			}
			if (memory_isAddressRangeAccessible(w + 0x48u, 8u))
				PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, w + 0x48u, 0u);
			ctx.gpr[3] = sr3;
			ctx.gpr[4] = sr4;
			ctx.gpr[5] = sr5;
			ctx.gpr[6] = sr6;
		}

		PoyoBridge::GuestHookAction HookPanelNothingSetVisible(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t w = ctx.gpr[3];
			int slotIdx = -1;
			if (w >= 0x10000000u && memory_isAddressRangeAccessible(w + 0x18u, 1u))
			{
				const uint8_t s = ReadU8(w + 0x18u);
				if (s < 4u)
					slotIdx = static_cast<int>(s);
			}
			bool active = false;
			bool inRoom = false;
			{
				std::lock_guard lk(g_mtx);
				active = g_onlineCssSession && g_onCssLive;
				inRoom = g_inRoomSessionMode;
				if (slotIdx >= 0 && slotIdx < 4)
					g_panelNothingCtrWidgets[slotIdx] = w;
				else
					slotIdx = FindPanelWidgetSlot(g_panelNothingCtrWidgets, w);
			}
			if (active && slotIdx >= 0 && ShouldHidePanelPrompt(slotIdx, inRoom))
			{
				HidePanelNothingCtrNative(ctx, w);
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookPanelCtrRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t w = ctx.gpr[3];
			int slotIdx = -1;
			if (w >= 0x10000000u && memory_isAddressRangeAccessible(w + 0x18u, 1u))
			{
				const uint8_t s = ReadU8(w + 0x18u);
				if (s < 4u)
					slotIdx = static_cast<int>(s);
			}
			bool active = false;
			bool inRoom = false;
			{
				std::lock_guard lk(g_mtx);
				active = g_onlineCssSession && g_onCssLive;
				inRoom = g_inRoomSessionMode;
				if (slotIdx >= 0 && slotIdx < 4)
					g_panelNothingCtrWidgets[slotIdx] = w;
				else
					slotIdx = FindPanelWidgetSlot(g_panelNothingCtrWidgets, w);
			}
			if (!active || slotIdx < 0 || !g_hasLumenMcSetVisible)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (!ShouldHidePanelPrompt(slotIdx, inRoom))
				return PoyoBridge::GuestHookAction::RunOriginal;
			HidePanelNothingCtrNative(ctx, w);
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookPanelWinCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t w = ctx.gpr[3];
			if (w >= 0x10000000u)
			{
				std::lock_guard lk(g_mtx);
				if (FindPanelWidgetSlot(g_panelWinWidgets, w) < 0 && g_panelWinCount < 4u)
					g_panelWinWidgets[g_panelWinCount++] = w;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookPanelWinRefresh(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			std::lock_guard lk(g_mtx);
			if (g_onlineCssSession && g_inRoomSessionMode && g_onCssLive)
				return PoyoBridge::GuestHookAction::Return;
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		// ---- Native Smash 4 Rules, Stage Switch & Item Switch hooks (RuleSequenceScene) ----
		bool IsRoomModeActive() noexcept
		{
			std::lock_guard lk(g_mtx);
			return g_inRoomSessionMode && g_onlineCssSession;
		}

		PoyoBridge::GuestHookAction HookRuleGuestNoWrite(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			if (!IsRoomModeActive())
				return PoyoBridge::GuestHookAction::RunOriginal;
			const auto rm = GetEffectiveRoomSnapshot();
			if (rm.inRoom && !rm.isHost)
				return PoyoBridge::GuestHookAction::Return;
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookRuleGuestBlockEdit(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			if (!IsRoomModeActive())
				return PoyoBridge::GuestHookAction::RunOriginal;
			const auto rm = GetEffectiveRoomSnapshot();
			if (rm.inRoom && !rm.isHost)
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookRuleViewIsRowEditable(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// Always unlock More Rules (page 0, row 9) and Random Stage Switch (page 1, row 8) in Online Room Rules,
			// even on fresh save files that haven't unlocked all single-player stages!
			if (IsRoomModeActive())
			{
				const uint32_t page = ctx.gpr[5];
				const uint32_t row = ctx.gpr[6];
				if ((page == 0u && row == 9u) || (page == 1u && row == 8u))
				{
					ctx.gpr[3] = 1u;
					return PoyoBridge::GuestHookAction::Return;
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookRuleViewSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!IsRoomModeActive())
				return PoyoBridge::GuestHookAction::RunOriginal;
			PrepareAndEnterNativeRules();
			const uint32_t ruleThis = ctx.gpr[3];
			if (ruleThis >= 0x10000000u && memory_isAddressRangeAccessible(ruleThis + 0x142u, 2u))
			{
				WriteU8(ruleThis + 0x140u, 1u); // Unlock More Rules
				WriteU8(ruleThis + 0x141u, 1u); // Unlock Random Stage Switch
			}
			{
				std::lock_guard lk(g_mtx);
				g_currentScene = "RuleViewRuleScene";
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewRuleScene::onSetupLayout entered (More Rules + Stage Switch unlocked)");
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookRuleViewExitScene(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!IsRoomModeActive())
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t ruleThis = ctx.gpr[3];
			const uint32_t exitMode = (ruleThis >= 0x10000000u && memory_isAddressRangeAccessible(ruleThis + 0x138u, 4u))
				? ReadBE32(ruleThis + 0x138u) : 1u;
			const bool stayingInRuleSubmenu = (exitMode == 2u || exitMode == 3u);
			const auto rm = GetEffectiveRoomSnapshot();
			if (!rm.inRoom || rm.isHost)
			{
				RoomRulesConfig cfg{};
				{
					std::lock_guard lk(g_mtx);
					cfg = g_roomRules;
					if (memory_isAddressRangeAccessible(kVaAppState + kAppRuleLiveOff, 0x11u))
					{
						const uint32_t r = kVaAppState + kAppRuleLiveOff;
						cfg.style = static_cast<uint8_t>(ReadU8(r + 0x00u) % 3u);
						cfg.timeMinutes = std::min<uint8_t>(ReadU8(r + 0x01u), 99u);
						cfg.stocks = std::clamp<uint8_t>(ReadU8(r + 0x02u), 1u, 99u);
						const uint8_t boRow = ReadU8(r + 0x03u);
						cfg.bestOf = (boRow >= 2u) ? 5u : ((boRow == 1u) ? 3u : 1u);
						cfg.damageRatio = std::clamp<uint8_t>(ReadU8(r + 0x04u), 5u, 20u);
						cfg.stageChoice = NativeStageChoiceToRoom(ReadU8(r + 0x05u));
						cfg.dsr = (ReadU8(r + 0x06u) != 0u);
						cfg.teamAttack = (ReadU8(r + 0x0Bu) != 0u);
						cfg.pauseNormal = (ReadU8(r + 0x0Cu) != 0u);
						cfg.scoreDisplay = (ReadU8(r + 0x0Du) != 0u);
						cfg.damageGauge = (ReadU8(r + 0x0Fu) != 0u);
					}
					EnsureValidStrikesForStarters(cfg);
					g_roomRules = cfg;
					g_cssMsbtRefreshPending = true;
				}
				// Reset repurposed rows so Customs/Handicap/StageChoice never leak into matches!
				for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
				{
					WriteU8(kVaAppState + off + 0x03u, 0u);
					WriteU8(kVaAppState + off + 0x05u, 0u);
					WriteU8(kVaAppState + off + 0x06u, 0u);
				}
				PushRoomRulesToWire(cfg, false, true);
			}
			else
			{
				for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
				{
					WriteU8(kVaAppState + off + 0x03u, 0u);
					WriteU8(kVaAppState + off + 0x05u, 0u);
					WriteU8(kVaAppState + off + 0x06u, 0u);
				}
				std::lock_guard lk(g_mtx);
				g_cssMsbtRefreshPending = true;
			}
			if (!stayingInRuleSubmenu)
			{
				g_inNativeRuleFlow.store(false, std::memory_order_release);
				ClearNativeRuleMsbtOverrides();
				UpdateOnlineCssMsbtOverrides();
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewRuleScene::exit_scene synced room rules (isHost={}, exitMode={})",
				rm.isHost ? 1 : 0, exitMode);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookRuleStageSwitchSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!IsRoomModeActive())
				return PoyoBridge::GuestHookAction::RunOriginal;
			g_inNativeRuleFlow.store(true, std::memory_order_release);
			std::vector<uint16_t> starters, counterpicks;
			{
				std::lock_guard lk(g_mtx);
				g_currentScene = "RuleViewStageSwitchScene";
				starters = g_roomRules.starters;
				counterpicks = g_roomRules.counterpicks;
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewStageSwitchScene::onSetupLayout entered ({} starters, {} counterpicks)",
				starters.size(), counterpicks.size());
			WriteStageMask16(kVaAppState + 0xF4u, starters);
			WriteStageMask16(kVaAppState + 0x104u, counterpicks);
			const auto rm = GetEffectiveRoomSnapshot();
			if (rm.inRoom && !rm.isHost)
				WriteU8(ctx.gpr[3] + 0x1DCu, 1u);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookRuleStageSwitchExit(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			if (!IsRoomModeActive())
				return PoyoBridge::GuestHookAction::RunOriginal;
			const auto rm = GetEffectiveRoomSnapshot();
			if (!rm.inRoom || rm.isHost)
			{
				auto starters = ReadStageMask16(kVaAppState + 0xF4u);
				auto counterpicks = ReadStageMask16(kVaAppState + 0x104u);
				if (starters.empty())
					starters.push_back(1u); // Battlefield fallback
				RoomRulesConfig cfg{};
				{
					std::lock_guard lk(g_mtx);
					g_roomRules.starters = std::move(starters);
					g_roomRules.counterpicks = std::move(counterpicks);
					EnsureValidStrikesForStarters(g_roomRules);
					cfg = g_roomRules;
				}
				PushRoomRulesToWire(cfg, true, true);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewStageSwitchScene::onExit synced ({} starters, {} counterpicks)",
					cfg.starters.size(), cfg.counterpicks.size());
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookRuleItemSwitchSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!IsRoomModeActive())
				return PoyoBridge::GuestHookAction::RunOriginal;
			g_inNativeRuleFlow.store(true, std::memory_order_release);
			uint8_t itemFreq = 0u;
			{
				std::lock_guard lk(g_mtx);
				g_currentScene = "RuleViewItemSwitchScene";
				itemFreq = std::min<uint8_t>(g_roomRules.itemFrequency, 3u);
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewItemSwitchScene::onSetupLayout entered");
			WriteU8(kVaAppState + 0xE4u, itemFreq);
			const auto rm = GetEffectiveRoomSnapshot();
			if (rm.inRoom && !rm.isHost)
				WriteU8(ctx.gpr[3] + 0x1A8u, 1u);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookRuleItemSwitchExit(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			if (!IsRoomModeActive())
				return PoyoBridge::GuestHookAction::RunOriginal;
			const auto rm = GetEffectiveRoomSnapshot();
			if (!rm.inRoom || rm.isHost)
			{
				const uint8_t itemFreq = std::min<uint8_t>(ReadU8(kVaAppState + 0xE4u), 3u);
				RoomRulesConfig cfg{};
				{
					std::lock_guard lk(g_mtx);
					g_roomRules.itemFrequency = itemFreq;
					cfg = g_roomRules;
				}
				PushRoomRulesToWire(cfg, false, false);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewItemSwitchScene::onExit synced itemFreq={}",
					static_cast<unsigned>(itemFreq));
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookStageSelectCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const bool striking = g_inOnlineStageStrike.load(std::memory_order_acquire);
			{
				std::lock_guard lk(g_mtx);
				++g_stageSelectCtorHits;
				g_lastObservedStageId = ReadU8(kVaCssSelectionBlock + kCssStageBlockOff);
				g_sssSceneThis = ctx.gpr[3];
				g_sssLastHeaderText.clear();
				g_sssDumpedStageTable = false;
				g_sssBottomBarHiddenCount = 0u;
				if (striking)
					g_currentScene = "StageSelectScene";
			}
			if (striking)
			{
				const auto ss = BrawlOnlineCore::StageSetupCurrent();
				SetMsbtOverride("MmelStage_55", FormatSssBarTitle(ss));
				SetMsbtOverride("MmelRule_36", std::to_string(ss.seconds) + "s");
				g_sssLocksDirty.store(true, std::memory_order_release);
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] StageSelectScene::ctor (0x0223FE40) entered (hits={}, striking={})",
				g_stageSelectCtorHits, striking ? 1 : 0);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookEnterState2(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			cemuLog_log(LogType::Force, "[Smash4Online] EnterState2_StageSelect (0x02176FF0) entered (seqThis=0x{:08x}, striking={})",
				ctx.gpr[3], g_inOnlineStageStrike.load(std::memory_order_acquire) ? 1 : 0);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookShouldEnterStageSelect(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				ctx.gpr[3] = 1u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookStageIconGridSetup(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t gridPtr = ctx.gpr[3];
			const uint32_t vecPtr = ctx.gpr[6];
			{
				std::lock_guard lk(g_mtx);
				g_sssIconGridPtr = gridPtr;
			}
			if (vecPtr >= 0x10000000u && memory_isAddressRangeAccessible(vecPtr + 4u, 8))
			{
				const uint32_t begin = ReadBE32(vecPtr + 4u);
				const uint32_t end = ReadBE32(vecPtr + 8u);
				if (begin >= 0x10000000u && end > begin && (end - begin) <= 128u)
				{
					std::string ids;
					for (uint32_t i = 0; i < (end - begin); ++i)
					{
						if (i) ids += ",";
						ids += std::to_string(ReadU8(begin + i));
					}
					cemuLog_log(LogType::Force, "[Smash4Online] StageIconGrid::setupIcons (grid=0x{:08x} n={}) uiStageIds: [{}]",
						gridPtr, end - begin, ids);
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookStageParamGetMaxPlayers(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t uiStageId = ctx.gpr[4];
			if (g_logMsbtLabels)
			{
				std::lock_guard lk(g_mtx);
				if (g_sssLoggedMaxPIds.size() < 80 && g_sssLoggedMaxPIds.insert(uiStageId).second)
					cemuLog_log(LogType::Force, "[Smash4Online] StageParamMgr::getMaxPlayers queried uiStageId={}", uiStageId);
			}
			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			if (!ss.active)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const bool isLegal = (uiStageId < 256u) && IsStageInList(ss.selectable, static_cast<uint8_t>(uiStageId));
			ctx.gpr[3] = isLegal ? 8u : 0u;
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookStageSelectCanSelect(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t uiStageId = ctx.gpr[4];
			const uint32_t isNormal = ctx.gpr[5]; // verified in sub_022464EC / sub_02245BCC: 1 = Normal, 0 = Omega
			g_s4ssLocalHoverStage.store(static_cast<uint8_t>(uiStageId & 0xFFu), std::memory_order_relaxed);
			g_s4ssLocalIsOmega.store(isNormal == 0u ? 1u : 0u, std::memory_order_relaxed);
			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			const bool allowForm = (isNormal != 0u) || ss.alternateStages;
			const bool isDsr = (uiStageId < 256u) && IsStageInList(ss.dsrLocked, static_cast<uint8_t>(uiStageId));
			const bool ok = ss.active && ss.myTurn && allowForm && !isDsr &&
			                (uiStageId < 256u) && IsStageInList(ss.selectable, static_cast<uint8_t>(uiStageId));
			ctx.gpr[3] = ok ? 1u : 0u;
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookStageSelectDecideStage(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t sssThis = ctx.gpr[3];
			const uint8_t stageId = static_cast<uint8_t>(ctx.gpr[4] & 0xFFu);
			const uint8_t isNormal = static_cast<uint8_t>(ctx.gpr[5] & 0xFFu); // 1 = Normal, 0 = Omega
			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			if (!ss.active)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (ss.decidedStage != 0xFFFF)
			{
				FinishOnlineStageStrike(ss.decidedStage);
				return PoyoBridge::GuestHookAction::Return;
			}
			const bool allowForm = (isNormal != 0u) || ss.alternateStages;
			const bool isDsr = IsStageInList(ss.dsrLocked, stageId);
			const bool isLegal = ss.myTurn && allowForm && !isDsr && IsStageInList(ss.selectable, stageId);
			if (!isLegal)
			{
				{
					std::lock_guard lk(g_mtx);
					++g_sssIllegalClickRejects;
					if (isDsr)
						SetTransientCssErrorLocked("Locked by DSR", 2);
				}
				cemuLog_log(LogType::Force, "[Smash4Online] StageSelectScene::decideStage REJECTED (stage={} isNormal={} dsr={} myTurn={} rejects={})",
					static_cast<unsigned>(stageId), static_cast<unsigned>(isNormal), isDsr ? 1 : 0, ss.myTurn ? 1 : 0, g_sssIllegalClickRejects);
				PlayUiSfx(ctx, 3u); // error SFX
				return PoyoBridge::GuestHookAction::Return;
			}
			{
				std::lock_guard lk(g_mtx);
				g_activeSetup.stageForm = (isNormal == 0u && ss.alternateStages) ? 1u : 0u;
			}
			if (!BrawlOnlineCore::StageSetupAct(stageId))
			{
				PlayUiSfx(ctx, 3u);
				return PoyoBridge::GuestHookAction::Return;
			}
			SendS4ssPacket();
			PlayUiSfx(ctx, 1u); // confirm SFX
			RefreshStageIconLocks(ctx, sssThis);
			const auto next = BrawlOnlineCore::StageSetupCurrent();
			const std::string title = FormatSssBarTitle(next);
			const std::string timer = (next.active && next.decidedStage == 0xFFFF) ? (std::to_string(next.seconds) + "s") : "1v1";
			UpdateSssHeaderNative(ctx, sssThis, next);
			{
				std::lock_guard lk(g_mtx);
				g_sssLastHeaderText = title;
				g_sssLastTimerText = timer;
			}
			cemuLog_log(LogType::Force, "[Smash4Online] StageSelectScene::decideStage ACCEPTED strike/pick stage={} (remaining={}, decided={})",
				static_cast<unsigned>(stageId), next.selectable.size(), next.decidedStage);
			if (next.decidedStage != 0xFFFF)
				FinishOnlineStageStrike(next.decidedStage);
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookStageSelectBlockCancel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookStageSelectUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t sssThis = ctx.gpr[3];
			{
				std::lock_guard lk(g_mtx);
				g_sssSceneThis = sssThis;
			}
			if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
				return PoyoBridge::GuestHookAction::RunOriginal;

			{
				std::lock_guard lk(g_mtx);
				g_currentScene = "StageSelectScene";
			}

			// Hide Smash 4's vanilla bottom bar & "B Go Back (Hold)" button natively on StageSelectScene!
			// Verified against StageSelectScene::onSetupLayout (gen304 shard_0026:17306-17405):
			//   layoutUi = *(sssThis + 0x214);
			//   LayoutWrapper::getMovieClip (0x0309A0B4)(layoutUi, &outHandle, name) -> LumenMC::setVisible(&outHandle, 0) -> release.
			++g_sssBottomBarHiddenCount;
			const bool hideSssNow = (g_sssBottomBarHiddenCount <= 30u || (g_sssBottomBarHiddenCount % 15u) == 0u);
			if (hideSssNow && g_hasLumenMcSetVisible && g_hasLayoutGetMovieClip && g_hasLumenMcReleaseHandle &&
			    sssThis >= 0x10000000u &&
			    memory_isAddressRangeAccessible(kVaSssChildNameScratch, 32u) &&
			    memory_isAddressRangeAccessible(kVaSssHandleScratch, 8u) &&
			    memory_isAddressRangeAccessible(sssThis + 0x214u, 4u))
			{
				const uint32_t layoutUi = ReadBE32(sssThis + 0x214u);
				if (layoutUi >= 0x10000000u)
				{
					const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
					static constexpr const char* kSssHideNames[5] = {
						"btn_group", "btn_group_eight", "btn_group_mymusic",
						"return_btn", "return_btn_2"
					};
					for (const char* name : kSssHideNames)
					{
						char* nmDst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(kVaSssChildNameScratch));
						std::memset(nmDst, 0, 32u);
						std::strncpy(nmDst, name, 31u);
						std::memset(memory_getPointerFromVirtualOffset(kVaSssHandleScratch), 0, 8u);
						PoyoBridge::CallGuest(ctx, kVaLayoutGetMovieClip, layoutUi, kVaSssHandleScratch, kVaSssChildNameScratch);
						if (ReadBE32(kVaSssHandleScratch) != 0u)
							PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaSssHandleScratch, 0u);
						PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaSssHandleScratch, 2u);
					}
					if (g_hasLumenMcGetChildByPath && memory_isAddressRangeAccessible(kVaSssRootHandleScratch, 8u))
					{
						char* nmDst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(kVaSssChildNameScratch));
						std::memset(nmDst, 0, 32u);
						std::strncpy(nmDst, "title_group", 31u);
						std::memset(memory_getPointerFromVirtualOffset(kVaSssRootHandleScratch), 0, 8u);
						PoyoBridge::CallGuest(ctx, kVaLayoutGetMovieClip, layoutUi, kVaSssRootHandleScratch, kVaSssChildNameScratch);
						if (ReadBE32(kVaSssRootHandleScratch) != 0u)
						{
							static constexpr const char* kRetNames[2] = { "return_btn", "return_btn_2" };
							for (const char* rn : kRetNames)
							{
								std::memset(nmDst, 0, 32u);
								std::strncpy(nmDst, rn, 31u);
								std::memset(memory_getPointerFromVirtualOffset(kVaSssHandleScratch), 0, 8u);
								PoyoBridge::CallGuest(ctx, kVaLumenMcGetChildByPath, kVaSssHandleScratch, kVaSssRootHandleScratch, kVaSssChildNameScratch);
								if (ReadBE32(kVaSssHandleScratch) != 0u)
									PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaSssHandleScratch, 0u);
								PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaSssHandleScratch, 2u);
							}
						}
						PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaSssRootHandleScratch, 2u);
					}
					ctx.gpr[3] = sr3;
					ctx.gpr[4] = sr4;
					ctx.gpr[5] = sr5;
					ctx.gpr[6] = sr6;
				}
			}

			if (PumpS4ssSocket())
			{
				g_sssLocksDirty.store(true, std::memory_order_release);
				g_sssPendingSfx.store(1, std::memory_order_release);
			}
			if ((++g_s4ssFrameTick % 4u) == 0u)
				SendS4ssPacket();

			auto ss = BrawlOnlineCore::StageSetupCurrent();
			if (!ss.active)
				return PoyoBridge::GuestHookAction::RunOriginal;

			if (ss.decidedStage != 0xFFFF)
			{
				FinishOnlineStageStrike(ss.decidedStage);
				return PoyoBridge::GuestHookAction::RunOriginal;
			}

			// Enforce turn timeout so Stage Select can never deadlock!
			if (ss.myTurn && ss.seconds == 0 && !ss.selectable.empty())
			{
				const uint8_t autoStage = ss.selectable[0];
				if (BrawlOnlineCore::StageSetupAct(autoStage))
				{
					SendS4ssPacket();
					g_sssLocksDirty.store(true, std::memory_order_release);
					g_sssPendingSfx.store(1, std::memory_order_release);
					cemuLog_log(LogType::Force, "[Smash4Online] Stage strike timeout -> auto-acted stage={}", static_cast<unsigned>(autoStage));
					ss = BrawlOnlineCore::StageSetupCurrent();
					if (ss.decidedStage != 0xFFFF)
					{
						FinishOnlineStageStrike(ss.decidedStage);
						return PoyoBridge::GuestHookAction::RunOriginal;
					}
				}
			}

			const int sfx = g_sssPendingSfx.exchange(-1, std::memory_order_acq_rel);
			if (sfx >= 0)
				PlayUiSfx(ctx, static_cast<uint32_t>(sfx));

			if (g_sssLocksDirty.exchange(false, std::memory_order_acq_rel))
				RefreshStageIconLocks(ctx, sssThis);

			const std::string title = FormatSssBarTitle(ss);
			const std::string timer = (ss.active && ss.decidedStage == 0xFFFF) ? (std::to_string(ss.seconds) + "s") : "1v1";
			bool hdrChanged = false;
			{
				std::lock_guard lk(g_mtx);
				if (title != g_sssLastHeaderText || timer != g_sssLastTimerText)
				{
					g_sssLastHeaderText = title;
					g_sssLastTimerText = timer;
					hdrChanged = true;
				}
			}
			if (hdrChanged)
				UpdateSssHeaderNative(ctx, sssThis, ss);

			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookFriendListCtor(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			std::lock_guard lk(g_mtx);
			++g_friendListCtorHits;
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] WifiViewFriendListScene::ctor (0x0231811C) entered — BrawlOnline Rooms ready (hits={})", g_friendListCtorHits);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		bool IsDisabledOnlineButtonId(uint32_t btnId) noexcept
		{
			// MenuViewWifiScene unsupported Nintendo Online tiles:
			// 15=Spectate, 16=Share, 17=Online Events, 18=Tourney, 19=Events, 20=Internet Options.
			return btnId >= 15u && btnId <= 20u;
		}

		PoyoBridge::GuestHookAction HookIsMenuButtonEnabled(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// sub_0293B030(r3=menuTable, r4=btnId, r5=layoutVariant) -> returns 0 to disable/hide button
			const uint32_t btnId = ctx.gpr[4];
			if (IsDisabledOnlineButtonId(btnId))
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookMenuBtnSeqUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// Track clean return from Online CSS back to MenuButtonSequenceScene (e.g. via Go Back Hold-B)
			// even when SceneManager pops back without calling replaceScene.
			{
				std::lock_guard lk(g_mtx);
				if (g_wasOnCss && g_onCssLive && g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) == 0u)
				{
					g_currentScene = "MenuButtonSequenceScene";
				}
			}
			// MenuButtonSequenceScene::update(r3=menuBtnSeq) at 0x029AD320.
			// Transition natively to MenuButtonSequenceScene's own exit state (0x029AD5C0),
			// which waits for the view exit animation and cleanly runs popScene + header/footer/wallpaper destroy
			// before handing off to MenuSequenceScene::executeTransition (0x02C881D4 -> mode 35 -> CSS).
			if (g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) == kVaMeleeLocalSeqSceneName &&
			    g_hasMenuSeqTransition)
			{
				const uint32_t menuBtnSeq = ctx.gpr[3];
				if (menuBtnSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuBtnSeq + 168u, 4))
				{
					g_pendingReplaceSceneNameVa.store(0u, std::memory_order_release);
					g_pendingMenuSeqToCss.store(true, std::memory_order_release);
					g_pendingMenuViewExit.store(true, std::memory_order_release);
					WriteU8(menuBtnSeq + 152u, 0u);
					WriteBE16(menuBtnSeq + 160u, 0u);
					WriteBE16(menuBtnSeq + 162u, 0xFFFFu);
					WriteBE32(menuBtnSeq + 164u, 0x029AD5C0u);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuButtonSequenceScene -> native exit state (0x029AD5C0) -> CSS");
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssNormalSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// CharacterSelectNormalScene::onSetupLayout(r3=cssThis) at 0x020469A0.
			// When entered via BrawlOnline (For Fun / For Glory / Direct / Room), build a genuine native
			// Smash 4 Online CSS inside ui/lumen/chara + ui/lumen/chara_base instead of offline Smash!
			bool isOnlineCss = false;
			bool inRoom = false;
			{
				std::lock_guard lk(g_mtx);
				isOnlineCss = g_onlineCssSession;
				inRoom = g_inRoomSessionMode;
			}
			if (!isOnlineCss)
				return PoyoBridge::GuestHookAction::RunOriginal;

			const uint32_t cssThis = ctx.gpr[3];
			if (cssThis < 0x10000000u)
				return PoyoBridge::GuestHookAction::RunOriginal;

			g_inNativeRuleFlow.store(false, std::memory_order_release);
			ClearNativeRuleMsbtOverrides();
			g_btn08Widget.store(0u, std::memory_order_release);
			{
				std::lock_guard lk(g_mtx);
				g_panelNothingCtrWidgets.fill(0u);
				g_panelNothingCtrCount = 0u;
				g_panelWinWidgets.fill(0u);
				g_panelWinCount = 0u;
				g_panelLastWins.fill(0xFFFFu);
				g_panelNametagObj.fill(0u);
			}

			ApplyOnlineCssRulesAndAutoJoin(true);
			UpdateOnlineCssMsbtOverrides();

			// Set native 4P Smash sound/mode tag at this + 964 (matching 0x02046A74)
			WriteBE32(cssThis + 964u, 0x00370017u);

			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];

			// Switch title_group/bg_mc to native Online header background ("bg_2")!
			PoyoBridge::CallGuest(ctx, 0x020499B8u, cssThis);

			if (inRoom)
			{
				// 4-Panel Room CSS: 1 local hand cursor (P1), 4 player panels (type_1), native Online bg_2 header,
				// clickable FFA/Teams (btn_02), Room Rules (btn_03 -> native RuleSequenceScene), Room Visibility (btn_08); stepper hidden natively!
				WriteBE32(cssThis + 0x154u, 1u); // 1 local cursor (P1 only!)
				WriteBE32(cssThis + 0x158u, 4u); // 4 panels (Room slots 1-4)
				PoyoBridge::CallGuest(ctx, 0x02047658u, cssThis, 1u); // btn_02 -> Teams mode toggle (hooked in 0x028AD898)
				PoyoBridge::CallGuest(ctx, 0x020479C4u, cssThis);     // btn_03 -> native Smash 4 Rules (hooked in 0x02049DF0)
				PoyoBridge::CallGuest(ctx, 0x02048A78u, cssThis);     // btn_08 -> Room visibility toggle (hooked in 0x028AB1B8)
				PoyoBridge::CallGuest(ctx, 0x0204959Cu, cssThis, 0u); // type_1 -> native 4-panel Room layout!
				{
					std::lock_guard lk(g_mtx);
					g_cssOfflineBtnSuppressedHits += 1; // stepper hidden natively
				}
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native Room CSS layout built (bg_2 + btn_02/03/08 + type_1 4-panel)");
			}
			else
			{
				// 1v1 Modes (Unranked / Ranked / Direct 1v1):
				// Match CharacterSelectInternetScene::ctor (1 local cursor, 2 panels: type_3 P1 + P2),
				// native display-only mode & rules badges (0x0204772C / 0x02047C54), stepper & Customs omitted!
				WriteBE32(cssThis + 0x154u, 1u); // 1 local cursor (P1 only!)
				WriteBE32(cssThis + 0x158u, 2u); // 2 panels (P1 + P2 Opponent)
				WriteU8(cssThis + 0x360u, 1u);
				PoyoBridge::CallGuest(ctx, 0x0204772Cu, cssThis, 1u); // non-clickable btn_02 (Smash)
				PoyoBridge::CallGuest(ctx, 0x02047C54u, cssThis);     // non-clickable btn_03 (Stock)
				PoyoBridge::CallGuest(ctx, 0x02048A78u, cssThis);     // visible top-right btn_08 (Elo/Code + Status; click blocked in HookCssBtn08Click, wrench hidden!)
				PoyoBridge::CallGuest(ctx, 0x0204964Cu, cssThis, 0u); // type_3 -> native 2-panel 1v1 layout (NO P3/P4!)
				{
					std::lock_guard lk(g_mtx);
					g_cssOfflineBtnSuppressedHits += 3; // offline btn_02/03 click, stepper & Custom Fighters all omitted natively
				}
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native 1v1 Online CSS layout built (bg_2 + display-only badges + type_3 2-panel)");
			}

			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			return PoyoBridge::GuestHookAction::Return;
		}

		// Sync native Smash 4 isTeamBattle (appState + 0x458) via Smash 4's own sub_0290D068 helper
		// so all 4 CSS panels & team flags repaint with native Red/Blue/Green backgrounds immediately!
		void SyncNativeTeamMode(PoyoBridge::GuestHookContext& ctx, bool wantTeamBattle) noexcept
		{
			if (!g_hasGetGameState || !g_hasResolveAppState || !g_hasSetTeamRules)
				return;
			if (!memory_isAddressRangeAccessible(kVaTeamRulesScratch, 24))
				return;
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			const uint32_t gs = PoyoBridge::CallGuest(ctx, kVaGetGameState, kVaGlobalGameStateArg);
			const uint32_t appSt = (gs >= 0x10000000u) ? PoyoBridge::CallGuest(ctx, kVaResolveAppState, gs) : 0u;
			if (appSt >= 0x10000000u)
			{
				if (g_liveAppStateVa != appSt)
				{
					g_liveAppStateVa = appSt;
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Resolved live appState=0x{:08x} (kVaAppState=0x{:08x}, kVaCssSelectionBlock=0x{:08x})",
						appSt, kVaAppState, kVaCssSelectionBlock);
				}
			}
			if (appSt >= 0x10000000u && memory_isAddressRangeAccessible(appSt + 0x458u, 24))
			{
				const uint8_t curTeam = ReadU8(appSt + 0x458u);
				const uint8_t wantByte = wantTeamBattle ? 1u : 0u;
				const uint8_t* src = memory_getPointerFromVirtualOffset(appSt + 0x458u);
				uint8_t* dst = memory_getPointerFromVirtualOffset(kVaTeamRulesScratch);
				std::memcpy(dst, src, 24);
				dst[0] = wantByte;
				PoyoBridge::CallGuest(ctx, kVaSetTeamRules, kVaTeamRulesScratch);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native team mode synced via sub_0290D068: {} -> {} (appSt=0x{:08x})",
					curTeam, wantByte, appSt);
			}
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
		}

		PoyoBridge::GuestHookAction HookCssBtn02Click(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			bool isOnline = false;
			bool inRoom = false;
			{
				std::lock_guard lk(g_mtx);
				isOnline = g_onlineCssSession;
				inRoom = g_inRoomSessionMode;
			}
			if (!isOnline)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (inRoom)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				if (rm.inRoom && (!rm.isHost || rm.roomStatus != 0u))
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
					return PoyoBridge::GuestHookAction::Return;
				}
				RoomCycleTeamsMode();
				g_pendingCssSfx.store(1u, std::memory_order_release);
				const auto rmAfter = GetEffectiveRoomSnapshot();
				bool hasOpt = false;
				BrawlOnlineCore::RoomTeamsMode opt = BrawlOnlineCore::RoomTeamsMode::Ffa;
				{
					std::lock_guard lk(g_mtx);
					hasOpt = g_roomOptHasTeams;
					opt = g_roomOptTeamsMode;
				}
				const auto activeTeams = (rmAfter.inRoom && !hasOpt) ? rmAfter.teamsMode : (hasOpt ? opt : rmAfter.teamsMode);
				const bool wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
				SyncNativeTeamMode(ctx, wantTeams);
				{
					std::lock_guard lk(g_mtx);
					g_cssLastTeamModeApplied = wantTeams ? 1 : 0;
				}
				UpdateOnlineCssMsbtOverrides();
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native CSS btn_02 clicked -> cycled Room teams mode (teams={})",
					wantTeams ? 1 : 0);
			}
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookCssBtn08Click(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			bool isOnline = false;
			bool inRoom = false;
			{
				std::lock_guard lk(g_mtx);
				isOnline = g_onlineCssSession;
				inRoom = g_inRoomSessionMode;
			}
			if (!isOnline)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (inRoom)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				if (rm.inRoom && !rm.isHost)
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
					return PoyoBridge::GuestHookAction::Return;
				}
				RoomCycleVisibility();
				g_pendingCssSfx.store(1u, std::memory_order_release);
				UpdateOnlineCssMsbtOverrides();
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native CSS btn_08 clicked -> cycled Room visibility");
			}
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookCssBtn03ClickRules(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			bool isOnline = false;
			bool inRoom = false;
			{
				std::lock_guard lk(g_mtx);
				isOnline = g_onlineCssSession;
				inRoom = g_inRoomSessionMode;
			}
			if (!isOnline)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (!inRoom)
			{
				std::lock_guard lk(g_mtx);
				++g_cssOfflineExitBlockedHits;
				return PoyoBridge::GuestHookAction::Return;
			}
			PrepareAndEnterNativeRules();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native CSS btn_03 (0x02049DF0) clicked -> launching native RuleSequenceScene");
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssBlockOfflineExitReturnZero(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			std::lock_guard lk(g_mtx);
			if (g_onlineCssSession)
			{
				++g_cssOfflineExitBlockedHits;
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssBlockOfflineExitVoid(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			// 0x020523B8 is the native Go Back (Hold) exit back to MeleeLocalSequenceScene state 5 -> menus!
			// Never block it unconditionally; cleanly cancel search/ready and let Smash 4 exit back to menus.
			bool wasOnline = false;
			bool wasLocked = false;
			bool wasInRoom = false;
			{
				std::lock_guard lk(g_mtx);
				wasOnline = g_onlineCssSession;
				wasLocked = g_onlineCssLock || g_roomLocalReady;
				wasInRoom = g_inRoomSessionMode;
			}
			if (!wasOnline)
				return PoyoBridge::GuestHookAction::RunOriginal;
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Go Back (Hold) executed (0x020523B8) -> exiting Online CSS cleanly (wasLocked={}, wasInRoom={})",
				wasLocked ? 1 : 0, wasInRoom ? 1 : 0);
			if (wasLocked)
			{
				if (wasInRoom) RoomSetReady(false);
				else CancelMatchmaking();
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		// ---- Layer C Phase 2: Native 4-Panel Room CSS click handlers & per-slot text/team hooks ----
		PoyoBridge::GuestHookAction HookCssPanelNameClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// "name" widget onClick(widgetThis, cursorObj) at 0x028BB95C, slot = *(int8_t*)(widgetThis + 0x18).
			bool isOnline = false;
			bool inRoom = false;
			{
				std::lock_guard lk(g_mtx);
				isOnline = g_onlineCssSession;
				inRoom = g_inRoomSessionMode;
			}
			if (!isOnline)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (!inRoom)
				return PoyoBridge::GuestHookAction::Return;
			const uint32_t widgetThis = ctx.gpr[3];
			if (widgetThis < 0x10000000u || !memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
				return PoyoBridge::GuestHookAction::Return;
			const int panelIdx = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			const auto rm = GetEffectiveRoomSnapshot();
			const int localSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
			const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
			if (rslot >= 0 && rslot < static_cast<int>(rm.slots.size()))
			{
				const auto& sl = rm.slots[rslot];
				if (rslot == localSlot)
				{
					RoomSetSitOut(rslot, !sl.sittingOut);
					g_pendingCssSfx.store(1u, std::memory_order_release);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room panel P{} name clicked -> sitOut={}", rslot + 1, !sl.sittingOut ? 1 : 0);
				}
				else if (rm.isHost && sl.occupied && rm.roomStatus == 0)
				{
					RoomSetSitOut(rslot, !sl.sittingOut);
					g_pendingCssSfx.store(1u, std::memory_order_release);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Host force sitOut P{} name clicked -> sitOut={}", rslot + 1, !sl.sittingOut ? 1 : 0);
				}
				else if (rm.isHost && !sl.occupied && rm.roomStatus == 0)
				{
					int openCount = 0;
					for (const auto& s : rm.slots) if (s.open) ++openCount;
					if (!sl.open || openCount > 2)
					{
						RoomSetSlot(rslot, !sl.open);
						g_pendingCssSfx.store(1u, std::memory_order_release);
						cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room panel {} (slot {}) name clicked -> open={}",
							panelIdx + 1, rslot, !sl.open ? 1 : 0);
					}
					else
					{
						g_pendingCssSfx.store(3u, std::memory_order_release);
					}
				}
			}
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookCssTeamFlagClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// "team_flag" widget onClick(widgetThis, cursorObj) at 0x028BCD28, slot = *(int8_t*)(widgetThis + 0x18).
			bool isOnline = false;
			bool inRoom = false;
			{
				std::lock_guard lk(g_mtx);
				isOnline = g_onlineCssSession;
				inRoom = g_inRoomSessionMode;
			}
			if (!isOnline)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (!inRoom)
				return PoyoBridge::GuestHookAction::Return;
			const uint32_t widgetThis = ctx.gpr[3];
			if (widgetThis < 0x10000000u || !memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
				return PoyoBridge::GuestHookAction::Return;
			const int panelIdx = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			const auto rm = GetEffectiveRoomSnapshot();
			const int localSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
			if (panelIdx == localSlot && rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa)
			{
				const int rslot = PanelIdxToRoomSlot(rm, localSlot);
				if (rslot >= 0 && rslot < static_cast<int>(rm.slots.size()))
				{
					const uint8_t nextTeam = static_cast<uint8_t>((rm.slots[rslot].team + 1u) % 3u);
					RoomSetTeamColor(nextTeam);
					g_pendingCssSfx.store(1u, std::memory_order_release);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room team_flag clicked -> team={}", nextTeam);
				}
			}
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookCssFace2CollideClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// "face2_rep/collide_area" widget onClick(widgetThis, cursorObj) at 0x028B191C.
			bool isOnline = false;
			bool inRoom = false;
			{
				std::lock_guard lk(g_mtx);
				isOnline = g_onlineCssSession;
				inRoom = g_inRoomSessionMode;
			}
			if (!isOnline)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (!inRoom)
				return PoyoBridge::GuestHookAction::Return;
			const uint32_t widgetThis = ctx.gpr[3];
			if (widgetThis < 0x10000000u || !memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
				return PoyoBridge::GuestHookAction::Return;
			const int panelIdx = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			const auto rm = GetEffectiveRoomSnapshot();
			const int localSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
			const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
			if (rslot >= 0 && rslot < static_cast<int>(rm.slots.size()))
			{
				const auto& sl = rm.slots[rslot];
				if (rslot == localSlot && rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa)
				{
					const uint8_t nextTeam = static_cast<uint8_t>((sl.team + 1u) % 3u);
					RoomSetTeamColor(nextTeam);
					g_pendingCssSfx.store(1u, std::memory_order_release);
				}
				else if (rslot != localSlot && rm.isHost && sl.occupied && rm.roomStatus == 0)
				{
					std::lock_guard lk(g_mtx);
					g_directKickHoldSlot = rslot;
					g_directKickHoldFrames = 1;
				}
				else if (rslot != localSlot && rm.isHost && !sl.occupied && rm.roomStatus == 0)
				{
					int openCount = 0;
					for (const auto& s : rm.slots) if (s.open) ++openCount;
					if (!sl.open || openCount > 2)
					{
						RoomSetSlot(rslot, !sl.open);
						g_pendingCssSfx.store(1u, std::memory_order_release);
					}
					else
					{
						g_pendingCssSfx.store(3u, std::memory_order_release);
					}
				}
			}
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookCssPanelWidgetDispatch(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssRegisterSlotNametag(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssPanelNameRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// Track which panel slot (0..3) is currently refreshing its "name" widget.
			const uint32_t widgetThis = ctx.gpr[3];
			if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
			{
				const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
				if (s >= 0 && s < 4)
				{
					std::lock_guard lk(g_mtx);
					g_activePanelWidgetSlot = s;
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssTeamFlagUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t widgetThis = ctx.gpr[3];
			if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
			{
				const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
				if (s >= 0 && s < 4)
				{
					std::lock_guard lk(g_mtx);
					g_activePanelWidgetSlot = s;
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssPanelFrameUpdateTeam(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t widgetThis = ctx.gpr[3];
			if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
			{
				const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
				if (s >= 0 && s < 4)
				{
					std::lock_guard lk(g_mtx);
					g_activePanelWidgetSlot = s;
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssPanelFrameBuildLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t widgetThis = ctx.gpr[3];
			if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
			{
				const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
				if (s >= 0 && s < 4)
				{
					std::lock_guard lk(g_mtx);
					g_activePanelWidgetSlot = s;
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		// Per-panel MSBT pool slots are declared above (kPanelNamePoolSlotBase = 96u, kPanelStatusPoolSlotBase = 100u).

		PoyoBridge::GuestHookAction HookCssLumenSetTextByLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// Lumen::SetTextByLabel(r3=node, r4=fieldNamePtr, r5=msbtLabelPtr) at 0x0309A41C.
			bool inRoom = false;
			int8_t activeSlot = -1;
			{
				std::lock_guard lk(g_mtx);
				if (!g_onlineCssSession)
					return PoyoBridge::GuestHookAction::RunOriginal;
				inRoom = g_inRoomSessionMode;
				activeSlot = g_activePanelWidgetSlot;
			}
			const uint32_t node = ctx.gpr[3];
			const uint32_t fieldPtr = ctx.gpr[4];
			const uint32_t labelPtr = ctx.gpr[5];
			if (g_logMsbtLabels && node >= 0x10000000u && fieldPtr >= 0x02000000u && labelPtr >= 0x02000000u)
			{
				char fbuf[48]{}, lbuf[48]{};
				if (memory_isAddressRangeAccessible(fieldPtr, 4))
					std::strncpy(fbuf, reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(fieldPtr)), sizeof(fbuf) - 1);
				if (memory_isAddressRangeAccessible(labelPtr, 4))
					std::strncpy(lbuf, reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(labelPtr)), sizeof(lbuf) - 1);
				const uint32_t doc = memory_isAddressRangeAccessible(node + 44u, 4) ? ReadBE32(node + 44u) : 0u;
				std::string key = std::to_string(doc) + ":" + fbuf + ":" + lbuf;
				std::lock_guard lk(g_mtx);
				if (g_loggedCssTextCalls.size() < 64 && g_loggedCssTextCalls.insert(key).second)
					cemuLog_log(LogType::Force, "[Smash4CssText] slot={} doc=0x{:08x} field='{}' label='{}'",
						static_cast<int>(activeSlot), doc, fbuf, lbuf);
			}
			if (inRoom && node >= 0x10000000u && memory_isAddressRangeAccessible(node + 44u, 4) &&
			    labelPtr >= 0x02000000u && memory_isAddressRangeAccessible(labelPtr, 12))
			{
				const char* lbl = reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(labelPtr));
				const bool isNameLbl = (std::strncmp(lbl, "MmelChara_46", 12) == 0);
				const bool isStatusLbl = (std::strncmp(lbl, "MmelChara_57", 12) == 0 ||
				                          std::strncmp(lbl, "MmelChara_176", 13) == 0 ||
				                          std::strncmp(lbl, "MmelChara_47", 12) == 0);
				if ((isNameLbl || isStatusLbl) && activeSlot >= 0 && activeSlot < 4)
				{
					const uint32_t doc = ReadBE32(node + 44u);
					if (doc >= 0x10000000u)
					{
						std::lock_guard lk(g_mtx);
						bool found = false;
						for (auto& b : g_panelLumenBindings)
						{
							if (b.lumenDoc == doc && b.isStatus == isStatusLbl)
							{
								b.panelSlot = activeSlot;
								found = true;
								break;
							}
						}
						if (!found && g_panelLumenBindings.size() < 32)
							g_panelLumenBindings.push_back({ doc, 0u, 0u, activeSlot, isStatusLbl });
					}
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		void TriggerOnlineCssStart()
		{
			bool coinPlaced = false;
			bool inRoom = false;
			bool locked = false;
			bool charPick = false;
			bool inTwos = false;
			int cpWinSlot = -1;
			int cpMySlot = 0;
			uint8_t cpPeerFid = 0xFF;
			uint8_t liveFid = 0xFF;
			uint8_t liveCid = 0;
			BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
			{
				std::lock_guard lk(g_mtx);
				coinPlaced = g_localCoinPlaced;
				inRoom = g_inRoomSessionMode;
				locked = g_onlineCssLock || g_roomLocalReady;
				charPick = g_charPickActive;
				inTwos = g_inTwosPartyMode;
				cpWinSlot = g_charPickWinnerSlot;
				cpMySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
				cpPeerFid = g_charPickPeerFighter;
				liveFid = g_localLiveFighterId;
				liveCid = g_localLiveCostumeId;
				mode = g_activeSearchMode;
			}
			if (locked)
				return;

			// Selection entries stay 1:1 with room slots (localSlot = rm.localSlot in Room mode, 0 in 1v1).
			BrawlOnlineCore::RoomSnapshot rm{};
			int localSlot = 0;
			if (inRoom)
			{
				rm = GetEffectiveRoomSnapshot();
				if (rm.localSlot >= 0 && rm.localSlot < 4)
					localSlot = rm.localSlot;
			}
			const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
			if (memory_isAddressRangeAccessible(sb + 0x18u + 0x08u, 1))
			{
				const uint8_t memFid = ReadU8(sb + 0x18u + 0x02u);
				const uint8_t memCid = ReadU8(sb + 0x18u + 0x04u);
				if (memFid != 0xFFu)
				{
					liveFid = memFid;
					liveCid = memCid;
				}
			}

			bool autoDropped = false;
			if (IsLocalCoinHeldInHand() && liveFid != 0xFFu)
			{
				uint8_t team = 0u;
				if (inRoom)
				{
					bool hasOptTeams = false;
					BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
					{
						std::lock_guard lk(g_mtx);
						hasOptTeams = g_roomOptHasTeams;
						optTeams = g_roomOptTeamsMode;
					}
					const auto activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode : (hasOptTeams ? optTeams : rm.teamsMode);
					const bool wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
					const bool enforceTeamColors = (activeTeams == BrawlOnlineCore::RoomTeamsMode::Teams ||
					                                activeTeams == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
					if (wantTeams && localSlot < static_cast<int>(rm.slots.size()))
						team = rm.slots[localSlot].team;
					if (enforceTeamColors)
						liveCid = PickTeamColorCostume(team, liveCid, CostumeCountForFighter(liveFid));
				}
				WriteU8(sb + 0x18u + 0x02u, liveFid);
				WriteU8(sb + 0x18u + 0x04u, liveCid);
				WriteU8(sb + 0x18u + 0x05u, team);
				WriteU8(sb + 0x18u + 0x06u, 2u);
				WriteU8(sb + 0x18u + 0x07u, liveFid);
				WriteU8(sb + 0x18u + 0x08u, liveCid);
				{
					std::lock_guard lk(g_mtx);
					g_localCoinPlaced = true;
					g_localLiveFighterId = liveFid;
					g_localLiveCostumeId = liveCid;
					g_hasRememberedPick = true;
					g_rememberedFighterId = liveFid;
					g_rememberedCostumeId = liveCid;
					g_restoredPickActive = true;
					g_restoredPickThisVisit = true;
					g_pendingSavePick = true;
					g_pendingSavePickFid = liveFid;
					g_pendingSavePickCid = liveCid;
					g_pendingLocalCommit = true;
					g_pendingLocalCommitSlot = localSlot;
					g_pendingLocalCommitFid = liveFid;
					g_pendingLocalCommitCid = liveCid;
					g_pendingLocalCommitTeam = team;
				}
				coinPlaced = true;
				autoDropped = true;
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] START auto-dropped coin onto slot={} fighter={} costume={} team={}",
					localSlot, static_cast<unsigned>(liveFid), static_cast<unsigned>(liveCid), static_cast<unsigned>(team));
			}
			else if (liveFid == 0xFFu)
			{
				std::lock_guard lk(g_mtx);
				liveFid = g_rememberedFighterId;
				liveCid = g_rememberedCostumeId;
			}

			if (!coinPlaced)
			{
				std::lock_guard lk(g_mtx);
				SetTransientCssErrorLocked("Select your character first", 2);
				return;
			}
			if (charPick)
			{
				if (cpWinSlot >= 0 && cpWinSlot != cpMySlot && cpPeerFid == 0xFFu)
				{
					std::lock_guard lk(g_mtx);
					SetTransientCssErrorLocked("Wait for winner to pick", 2);
					return;
				}
				{
					std::lock_guard lk(g_mtx);
					g_charPickMyLocked = true;
					g_onlineCssLock = true;
					g_activeSetup.players[cpMySlot].fighterId = (liveFid != 0xFFu) ? liveFid : 4u;
					g_activeSetup.players[cpMySlot].costumeId = liveCid;
					g_cssMsbtRefreshPending = true;
				}
				SendS4cpPacket();
				UpdateOnlineCssMsbtOverrides();
				g_pendingCssSfx.store(1u, std::memory_order_release);
				return;
			}
			if (inTwos)
			{
				StartMatchmaking(BrawlOnlineCore::SearchMode::Twos, {});
				return;
			}
			if (inRoom)
			{
				if (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()) &&
				    rm.slots[rm.localSlot].sittingOut)
				{
					RoomSetSitOut(rm.localSlot, false);
					g_pendingCssSfx.store(1u, std::memory_order_release);
				}
				else
				{
					if (!autoDropped && (IsLocalCoinHeldInHand() || ReadU8(sb + 0x1Eu) != 2u))
					{
						g_pendingCssSfx.store(3u, std::memory_order_release);
						return;
					}
					RoomSetReady(true);
					g_pendingCssSfx.store(1u, std::memory_order_release);
				}
			}
			else if (mode == BrawlOnlineCore::SearchMode::Direct)
			{
				{
					std::lock_guard lk(g_mtx);
					g_keypadOpenedFromCss = true;
				}
				OpenCodePrompt(CodePromptKind::DirectConnectCode);
			}
			else
			{
				StartMatchmaking(mode, {});
			}
		}

		PoyoBridge::GuestHookAction HookCssOnReadyBannerPressed(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			// CharacterSelectBaseScene::onReadyBannerPressed(r3=cssThis) at 0x02051A58.
			// When P1 clicks Smash 4's flaming READY TO FIGHT! banner directly with their hand cursor on Online CSS,
			// trigger BrawlOnline matchmaking / Room Ready instead of launching offline Stage Select!
			bool isOnline = false;
			{
				std::lock_guard lk(g_mtx);
				isOnline = g_onlineCssSession;
			}
			if (!isOnline)
				return PoyoBridge::GuestHookAction::RunOriginal;
			TriggerOnlineCssStart();
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookCssIsReadyToFight(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// CSS::isReadyToFight() at 0x0290CD88 (queried every frame by readyObj::updateDisplay at 0x028AED58).
			// In Online CSS, return 1 as soon as P1 drops their coin (and is not locked/searching) so Smash 4
			// natively animates its flaming READY TO FIGHT! banner in & out with zero manual guest calls!
			std::lock_guard lk(g_mtx);
			if (g_onlineCssSession)
			{
				const bool wantBanner = g_localCoinPlaced && !g_onlineCssLock && !g_roomLocalReady;
				ctx.gpr[3] = wantBanner ? 1u : 0u;
				g_cssReadyBannerShown = wantBanner;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssSetReadyBanner(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// CharacterSelectBaseScene::setReadyBanner(r3=cssThis, r4=visible) at 0x02049BC0.
			// In Online CSS, show Smash 4's native flaming banner when P1 has placed their coin and is NOT locked/searching!
			std::lock_guard lk(g_mtx);
			if (g_onlineCssSession)
			{
				const bool wantBanner = g_localCoinPlaced && !g_onlineCssLock && !g_roomLocalReady;
				ctx.gpr[4] = wantBanner ? 1u : 0u;
				g_cssReadyBannerShown = wantBanner;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookLumenSetTextUtf16(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// Lumen::SetTextUtf16(r3=lumenDoc, r4=textId, r5=utf16Ptr) at 0x028954F4.
			// Track every CSS Lumen text box bound to our runtime MSBT override pool so we can live-update it at 60fps!
			const uint32_t doc = ctx.gpr[3];
			const uint32_t textId = ctx.gpr[4];
			const uint32_t ptr = ctx.gpr[5];
			constexpr uint32_t kPoolEnd = kVaMsbtPoolBase + kMsbtPoolMaxSlots * kMsbtPoolSlotBytes;
			// Bind the wide "Stage Select" header bar (MmelStage_55) live in StageSelectScene!
			if (g_inOnlineStageStrike.load(std::memory_order_acquire) && doc >= 0x10000000u &&
			    ptr >= kVaMsbtPoolBase && ptr < kPoolEnd)
			{
				const uint32_t poolSlot = (ptr - kVaMsbtPoolBase) / kMsbtPoolSlotBytes;
				std::lock_guard lk(g_mtx);
				if (poolSlot == g_sssHeaderPoolSlot && g_sssHeaderPoolSlot != UINT32_MAX)
				{
					g_sssHeaderDoc = doc;
					g_sssHeaderTextId = textId;
					g_sssLastHeaderText.clear();
				}
			}
			// Log Lumen::SetTextUtf16 calls for our MSBT pool strings & panel slot docs when CEMU_SMASH4_LOG_MSBT=1
			if (g_logMsbtLabels && doc >= 0x10000000u && ptr >= kVaMsbtPoolBase && ptr < kPoolEnd)
			{
				const uint32_t poolSlot = (ptr - kVaMsbtPoolBase) / kMsbtPoolSlotBytes;
				std::string key = "utf16:" + std::to_string(doc) + ":" + std::to_string(textId) + ":" + std::to_string(poolSlot);
				if (g_loggedCssTextCalls.size() < 96 && g_loggedCssTextCalls.insert(key).second)
					cemuLog_log(LogType::Force, "[Smash4CssUtf16] doc=0x{:08x} textId={} poolSlot={}", doc, textId, poolSlot);
			}
			if (doc >= 0x10000000u && ptr >= kVaMsbtPoolBase && ptr < kPoolEnd)
			{
				std::lock_guard lk(g_mtx);
				if (g_onlineCssSession)
				{
					bool found = false;
					for (auto& b : g_cssBoundLumenTexts)
					{
						if (b.lumenDoc == doc && b.textId == textId)
						{
							b.poolVa = ptr;
							found = true;
							break;
						}
					}
					if (!found && g_cssBoundLumenTexts.size() < 64)
					{
						g_cssBoundLumenTexts.push_back({ doc, textId, ptr });
					}
					// Record exact textId for any bound Room CSS panel nameplate/status doc!
					for (auto& pb : g_panelLumenBindings)
					{
						if (pb.lumenDoc == doc && pb.textId == 0u)
						{
							pb.textId = textId;
							pb.poolVa = ptr;
							break;
						}
					}
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCssUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t cssThis = ctx.gpr[3];
			bool isOnlineCss = false;
			bool inRoom = false;
			bool firstFrame = false;
			bool lockedNow = false;
			uint32_t cssF = 0;
			{
				std::lock_guard lk(g_mtx);
				g_cssSceneThis = cssThis;
				isOnlineCss = g_onlineCssSession;
				inRoom = g_inRoomSessionMode;
				lockedNow = g_onlineCssLock || g_roomLocalReady;
				if (isOnlineCss)
				{
					g_onCssLive = true;
					cssF = ++g_cssUpdateFrame;
					if (!g_cssAutoJoinedThisEntry)
					{
						g_cssAutoJoinedThisEntry = true;
						firstFrame = true;
					}
				}
			}
			if (!isOnlineCss || g_inOnlineStageStrike.load(std::memory_order_acquire))
				return PoyoBridge::GuestHookAction::RunOriginal;

			if (firstFrame)
			{
				{
					std::lock_guard lk(g_mtx);
					g_currentScene = "CharacterSelectNormalScene";
					g_restoredPickThisVisit = false;
					g_restoredPickActive = false;
					g_lastRoomLocalSlot = -1;
					g_roomSlotTransitionFrame = 0;
					g_panelP1McForced = false;
					g_lastCommittedPanel.fill({});
				}
				ApplyOnlineCssRulesAndAutoJoin(true);
				UpdateOnlineCssMsbtOverrides();
				if (inRoom && BrawlOnlineCore::IsAvailable() && g_coreInited)
					BrawlOnlineCore::RoomRequestRulesetList();
			}

			// Refresh native Lumen MSBT strings whenever search timer, transient error, or async room state changes!
			bool needMsbtRefresh = false;
			{
				std::lock_guard lk(g_mtx);
				if (g_cssMsbtRefreshPending)
					needMsbtRefresh = true;
				const bool errAlive = !g_onlineCssTransientError.empty() && std::chrono::steady_clock::now() < g_onlineCssErrorUntil;
				if (errAlive != g_cssHadTransientErrRendered)
					needMsbtRefresh = true;
				if (!inRoom && lockedNow)
				{
					const uint32_t sec = (g_searchStartedAt.time_since_epoch().count() > 0)
						? static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - g_searchStartedAt).count())
						: 0u;
					if (sec != g_cssLastSearchSecRendered)
					{
						g_cssLastSearchSecRendered = sec;
						needMsbtRefresh = true;
					}
				}
			}
			if (inRoom)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				char rkey[192]{};
				std::snprintf(rkey, sizeof(rkey), "%d:%d:%s:%u:%u:%d:%u",
					rm.inRoom ? 1 : 0, rm.joining ? 1 : 0, rm.code.c_str(),
					static_cast<unsigned>(rm.teamsMode), static_cast<unsigned>(rm.visibility),
					rm.inviteOnly ? 1 : 0, static_cast<unsigned>(rm.roomStatus));
				std::lock_guard lk(g_mtx);
				if (g_cssLastRoomRenderKey != rkey)
				{
					g_cssLastRoomRenderKey = rkey;
					if (rm.inRoom && !g_mockRoomActive)
					{
						if (g_roomOptHasTeams && rm.teamsMode == g_roomOptTeamsMode) g_roomOptHasTeams = false;
						if (g_roomOptHasVis && rm.visibility == g_roomOptVisibility) g_roomOptHasVis = false;
					}
					needMsbtRefresh = true;
				}
			}
			if (needMsbtRefresh)
				UpdateOnlineCssMsbtOverrides();

			if (const uint32_t sfx = g_pendingCssSfx.exchange(0u, std::memory_order_acq_rel); sfx != 0u)
				PlayUiSfx(ctx, sfx);

			DrainAndPollNativePopup(ctx);
			if (g_nativePopupOpen.load(std::memory_order_acquire))
				return PoyoBridge::GuestHookAction::Return;

			if (inRoom && g_pendingOpenNativeRules.exchange(false, std::memory_order_acq_rel) &&
			    g_hasCssBtn03ClickRules && cssThis >= 0x10000000u && !g_inNativeRuleFlow.load(std::memory_order_acquire))
			{
				const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
				PrepareAndEnterNativeRules();
				PoyoBridge::CallGuest(ctx, kVaCssBtn03ClickRules, cssThis);
				ctx.gpr[3] = sr3;
				ctx.gpr[4] = sr4;
				ctx.gpr[5] = sr5;
				ctx.gpr[6] = sr6;
			}

			// Read live local selection & coin placement state from 0x1048BDCC + CursorManager (0x102F72C4)
			// In Room mode, use true room slot ordering (localSlot = rm.localSlot).
			int localSlotIdx = 0;
			BrawlOnlineCore::RoomSnapshot rmSlotProbe{};
			bool mockActiveTop = false;
			bool hasOptTeamsTop = false;
			BrawlOnlineCore::RoomTeamsMode optTeamsTop = BrawlOnlineCore::RoomTeamsMode::Ffa;
			if (inRoom)
			{
				rmSlotProbe = GetEffectiveRoomSnapshot();
				if (rmSlotProbe.localSlot >= 0 && rmSlotProbe.localSlot < 4)
					localSlotIdx = rmSlotProbe.localSlot;
				{
					std::lock_guard lk(g_mtx);
					mockActiveTop = g_mockRoomActive;
					hasOptTeamsTop = g_roomOptHasTeams;
					optTeamsTop = g_roomOptTeamsMode;
				}
				// Guarantee joiner (localSlot 1..3) and host (0) transition cleanly on native type_1 4-panel Room CSS.
				if (rmSlotProbe.inRoom && rmSlotProbe.localSlot >= 0 && rmSlotProbe.localSlot < 4)
				{
					int oldLocalSlot = -1;
					bool transitioned = false;
					uint8_t initFid = 0xFFu;
					uint8_t initCid = 0u;
					{
						std::lock_guard lk(g_mtx);
						if (rmSlotProbe.localSlot != g_lastRoomLocalSlot)
						{
							oldLocalSlot = g_lastRoomLocalSlot;
							g_lastRoomLocalSlot = rmSlotProbe.localSlot;
							g_roomSlotTransitionFrame = cssF;
							g_restoredPickThisVisit = false;
							if (oldLocalSlot >= 0 && oldLocalSlot < 4)
								g_lastCommittedPanel[oldLocalSlot] = {};
							g_lastCommittedPanel[rmSlotProbe.localSlot] = {};
							if (g_hasRememberedPick && !mockActiveTop)
							{
								initFid = g_rememberedFighterId;
								initCid = g_rememberedCostumeId;
							}
							transitioned = true;
						}
					}
					if (transitioned)
					{
						const uint32_t sbNew = kVaCssSelectionBlock + static_cast<uint32_t>(rmSlotProbe.localSlot) * kCssSlotStride;
						const uint8_t curNewFid = ReadU8(sbNew + 0x18u + 0x02u);
						if (curNewFid != 0xFFu)
						{
							initFid = curNewFid;
							initCid = ReadU8(sbNew + 0x18u + 0x04u);
						}
						const auto activeTeamsTop = (rmSlotProbe.inRoom && !hasOptTeamsTop) ? rmSlotProbe.teamsMode
							: (hasOptTeamsTop ? optTeamsTop : rmSlotProbe.teamsMode);
						const bool wantTeamsTop = (activeTeamsTop != BrawlOnlineCore::RoomTeamsMode::Ffa);
						const bool enforceTeamsTop = (activeTeamsTop == BrawlOnlineCore::RoomTeamsMode::Teams ||
						                              activeTeamsTop == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
						const uint8_t initTeam = (wantTeamsTop && rmSlotProbe.localSlot < static_cast<int>(rmSlotProbe.slots.size()))
							? rmSlotProbe.slots[rmSlotProbe.localSlot].team : 0u;
						if (enforceTeamsTop && initFid != 0xFFu)
							initCid = PickTeamColorCostume(initTeam, initCid, CostumeCountForFighter(initFid));

						cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room localSlot transitioned {} -> {}",
							oldLocalSlot, rmSlotProbe.localSlot);
						const bool localHeldEmpty = (initFid == 0xFFu);
						if (g_hasCommitSlotEntry && !g_inCommitSlotEntry && memory_isAddressRangeAccessible(kVaSlotEntry92Scratch, 92))
						{
							uint8_t* dst = memory_getPointerFromVirtualOffset(kVaSlotEntry92Scratch);
							const uint32_t savedR3 = ctx.gpr[3];
							const uint32_t savedR4 = ctx.gpr[4];
							g_inCommitSlotEntry = true;
							// Release coin[0] from cursor 0 when local player is in slot 1..3
							if (rmSlotProbe.localSlot > 0)
							{
								PrepareSlotEntry92(dst, 0, false, 1u, 0xFFu, 0u, 0u);
								PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, 0u, kVaSlotEntry92Scratch);
							}
							PrepareSlotEntry92(dst, rmSlotProbe.localSlot, localHeldEmpty, 2u, initFid, initCid, initTeam);
							PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(rmSlotProbe.localSlot), kVaSlotEntry92Scratch);
							g_inCommitSlotEntry = false;
							ctx.gpr[3] = savedR3;
							ctx.gpr[4] = savedR4;
						}
						else
						{
							if (rmSlotProbe.localSlot > 0)
								WriteU8(kVaCssSelectionBlock + 0x18u + 0x03u, 0xFFu);
							WriteU8(sbNew + 0x18u + 0x02u, initFid);
							WriteU8(sbNew + 0x18u + 0x03u, localHeldEmpty ? 0u : 0xFFu);
							WriteU8(sbNew + 0x18u + 0x04u, initCid);
							WriteU8(sbNew + 0x18u + 0x05u, initTeam);
							WriteU8(sbNew + 0x18u + 0x06u, 2u);
							WriteU8(sbNew + 0x18u + 0x07u, initFid);
							WriteU8(sbNew + 0x18u + 0x08u, initCid);
							WriteU8(sbNew + 0x18u + 0x09u, static_cast<uint8_t>(rmSlotProbe.localSlot));
						}
						std::lock_guard lk(g_mtx);
						g_lastCommittedPanel.fill({});
						g_lastCommittedPanel[rmSlotProbe.localSlot] = { 2u, initFid, initCid, initTeam, g_cssMockVersion };
					}
				}
			}

			// Execute any queued local kVaCommitSlotEntry (e.g. START auto-drop or X/Y team-shade cycle).
			{
				bool doCommit = false;
				int cSlot = 0;
				uint8_t cFid = 0xFFu, cCid = 0u, cTeam = 0u;
				{
					std::lock_guard lk(g_mtx);
					if (g_pendingLocalCommit)
					{
						g_pendingLocalCommit = false;
						doCommit = true;
						cSlot = g_pendingLocalCommitSlot;
						cFid = g_pendingLocalCommitFid;
						cCid = g_pendingLocalCommitCid;
						cTeam = g_pendingLocalCommitTeam;
					}
				}
				if (doCommit && cSlot >= 0 && cSlot < 4 && g_hasCommitSlotEntry && !g_inCommitSlotEntry &&
				    memory_isAddressRangeAccessible(kVaSlotEntry92Scratch, 92))
				{
					uint8_t* dst = memory_getPointerFromVirtualOffset(kVaSlotEntry92Scratch);
					PrepareSlotEntry92(dst, cSlot, false, 2u, cFid, cCid, cTeam);
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					g_inCommitSlotEntry = true;
					PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(cSlot), kVaSlotEntry92Scratch);
					g_inCommitSlotEntry = false;
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
					std::lock_guard lk(g_mtx);
					g_lastCommittedPanel[cSlot] = { 2u, cFid, cCid, cTeam, g_cssMockVersion };
				}
			}

			const uint32_t sb0 = kVaCssSelectionBlock + static_cast<uint32_t>(localSlotIdx) * kCssSlotStride;
			uint8_t kind0 = ReadU8(sb0 + 0x18u + 0x06u);
			uint8_t liveFid = ReadU8(sb0 + 0x18u + 0x02u);
			uint8_t liveCid = ReadU8(sb0 + 0x18u + 0x04u);
			const bool coinHeld = IsLocalCoinHeldInHand();

			// Restore remembered fighter/costume natively on BOTH 1v1 and Room CSS re-entry (skip only if mockActive).
			bool doRestorePick = false;
			uint8_t restoreFid = 4u;
			uint8_t restoreCid = 0u;
			uint8_t restoreTeam = 0u;
			{
				std::lock_guard lk(g_mtx);
				const bool inRestoreWin = (cssF >= 26u && cssF <= 120u) ||
					(inRoom && g_roomSlotTransitionFrame > 0u && cssF >= g_roomSlotTransitionFrame && cssF <= g_roomSlotTransitionFrame + 90u);
				if (inRestoreWin && g_hasRememberedPick && !g_restoredPickThisVisit && !mockActiveTop &&
				    kind0 == 2u && (liveFid == 0xFFu || liveFid == g_rememberedFighterId) && coinHeld)
				{
					g_restoredPickThisVisit = true;
					g_restoredPickActive = true;
					doRestorePick = true;
					restoreFid = g_rememberedFighterId;
					restoreCid = g_rememberedCostumeId;
				}
				else if (g_restoredPickActive && (!coinHeld || (liveFid != 0xFFu && liveFid != g_rememberedFighterId)))
				{
					g_restoredPickActive = false;
				}
			}
			if (doRestorePick)
			{
				if (inRoom)
				{
					const auto activeTeamsTop = (rmSlotProbe.inRoom && !hasOptTeamsTop) ? rmSlotProbe.teamsMode
						: (hasOptTeamsTop ? optTeamsTop : rmSlotProbe.teamsMode);
					const bool wantTeamsTop = (activeTeamsTop != BrawlOnlineCore::RoomTeamsMode::Ffa);
					const bool enforceTeamsTop = (activeTeamsTop == BrawlOnlineCore::RoomTeamsMode::Teams ||
					                              activeTeamsTop == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
					if (wantTeamsTop && localSlotIdx < static_cast<int>(rmSlotProbe.slots.size()))
						restoreTeam = rmSlotProbe.slots[localSlotIdx].team;
					if (enforceTeamsTop && restoreFid != 0xFFu)
						restoreCid = PickTeamColorCostume(restoreTeam, restoreCid, CostumeCountForFighter(restoreFid));
				}
				if (g_hasCommitSlotEntry && !g_inCommitSlotEntry && memory_isAddressRangeAccessible(kVaSlotEntry92Scratch, 92))
				{
					uint8_t* dst = memory_getPointerFromVirtualOffset(kVaSlotEntry92Scratch);
					PrepareSlotEntry92(dst, localSlotIdx, false, 2u, restoreFid, restoreCid, restoreTeam);
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					g_inCommitSlotEntry = true;
					PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(localSlotIdx), kVaSlotEntry92Scratch);
					g_inCommitSlotEntry = false;
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
				}
				else
				{
					WriteU8(sb0 + 0x18u + 0x02u, restoreFid);
					WriteU8(sb0 + 0x18u + 0x03u, 0xFFu);
					WriteU8(sb0 + 0x18u + 0x04u, restoreCid);
					WriteU8(sb0 + 0x18u + 0x05u, restoreTeam);
					WriteU8(sb0 + 0x18u + 0x06u, 2u);
					WriteU8(sb0 + 0x18u + 0x07u, restoreFid);
					WriteU8(sb0 + 0x18u + 0x08u, restoreCid);
					WriteU8(sb0 + 0x18u + 0x09u, static_cast<uint8_t>(localSlotIdx));
				}
				kind0 = ReadU8(sb0 + 0x18u + 0x06u);
				liveFid = ReadU8(sb0 + 0x18u + 0x02u);
				liveCid = ReadU8(sb0 + 0x18u + 0x04u);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Restored remembered CSS pick (slot={}, fighter={}, costume={}) at cssF={}",
					localSlotIdx, static_cast<unsigned>(restoreFid), static_cast<unsigned>(restoreCid), cssF);
			}

			bool restoredActive = false;
			{
				std::lock_guard lk(g_mtx);
				restoredActive = g_restoredPickActive;
			}
			const bool coinPlaced = (kind0 == 2u && liveFid != 0xFFu && (!coinHeld || restoredActive));

			const bool wantBanner = coinPlaced && !lockedNow;
			bool needBannerSync = false;
			std::vector<BoundLumenText> textsToFlush;
			{
				std::lock_guard lk(g_mtx);
				g_localCoinPlaced = coinPlaced;
				g_localLiveFighterId = liveFid;
				g_localLiveCostumeId = liveCid;
				if (coinPlaced)
				{
					const bool changedPick = (liveFid != g_rememberedFighterId || liveCid != g_rememberedCostumeId || !g_hasRememberedPick);
					g_hasRememberedPick = true;
					g_restoredPickThisVisit = true;
					g_rememberedFighterId = liveFid;
					g_rememberedCostumeId = liveCid;
					if (changedPick && !mockActiveTop)
					{
						g_pendingSavePick = true;
						g_pendingSavePickFid = liveFid;
						g_pendingSavePickCid = liveCid;
					}
				}
				if (wantBanner != g_cssReadyBannerShown && cssF >= 20u)
				{
					g_cssReadyBannerShown = wantBanner;
					needBannerSync = true;
				}
				if (g_cssLumenTextDirty && !g_cssBoundLumenTexts.empty())
				{
					g_cssLumenTextDirty = false;
					textsToFlush = g_cssBoundLumenTexts;
				}
			}

			// Keep decided slots synced when coin is placed
			if (coinPlaced)
			{
				WriteU8(sb0 + 0x18u + 0x07u, liveFid);
				WriteU8(sb0 + 0x18u + 0x08u, liveCid);
			}

			if (cssF == 40u)
			{
				size_t boundCount = 0;
				{
					std::lock_guard lk(g_mtx);
					boundCount = g_cssBoundLumenTexts.size();
				}
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] CSS frame 40: kind0={}, liveFid={}, coinHeld={}, coinPlaced={}, boundLumenTexts={}",
					static_cast<unsigned>(kind0), static_cast<unsigned>(liveFid), coinHeld ? 1 : 0, coinPlaced ? 1 : 0, boundCount);
			}

			// Trigger readyObj->vtable[9]() (0x028AED58), which queries our hooked CSS::isReadyToFight (0x0290CD88)
			// and natively slides Smash 4's flaming READY TO FIGHT! banner IN when coin is placed and OUT when searching!
			if (needBannerSync && cssThis >= 0x10000000u && memory_isAddressRangeAccessible(cssThis + 468u, 4))
			{
				const uint32_t readyObj = ReadBE32(cssThis + 468u);
				if (readyObj >= 0x10000000u && memory_isAddressRangeAccessible(readyObj + 20u, 4))
				{
					const uint32_t vtbl = ReadBE32(readyObj + 20u);
					const uint32_t updateVisFn = (vtbl >= 0x10000000u && memory_isAddressRangeAccessible(vtbl + 36u, 4))
						? ReadBE32(vtbl + 36u)
						: 0u;
					if (updateVisFn >= 0x02000000u && updateVisFn < 0x05000000u)
						PoyoBridge::CallGuest(ctx, updateVisFn, readyObj, 0u);
				}
			}
			for (const auto& b : textsToFlush)
			{
				if (b.lumenDoc >= 0x10000000u && memory_isAddressRangeAccessible(b.lumenDoc, 16))
					PoyoBridge::CallGuest(ctx, 0x028954F4u, b.lumenDoc, b.textId, b.poolVa);
			}

			// Enforce P2..P4 slots: empty in 1v1 modes; native Smash 4 fighter portraits via sub_0290ADA4,
			// team colors, grey SIT OUT/WATCHING cards (CPU dial hidden!), and per-slot nameplates in 4-panel Room CSS!
			if (inRoom)
			{
				const auto room = GetEffectiveRoomSnapshot();
				bool hasOptTeams = false;
				BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
				int lastTeamApplied = -1;
				bool mockActive = false;
				uint32_t mockVer = 0;
				uint32_t lastMockVer = 0;
				bool localReadyCopy = false;
				uint32_t panelDoc = 0u;
				std::array<uint32_t, 4> panelObjs{};
				std::array<bool, 4> prevOcc{};
				// Mirror server-pushed rules/ruleset onto guests automatically (with toast on change).
				SyncGuestRulesFromRoomSnapshot(room, true);
				{
					std::lock_guard lk(g_mtx);
					hasOptTeams = g_roomOptHasTeams;
					optTeams = g_roomOptTeamsMode;
					lastTeamApplied = g_cssLastTeamModeApplied;
					mockActive = g_mockRoomActive;
					mockVer = g_cssMockVersion;
					lastMockVer = g_cssLastMockVersionApplied;
					localReadyCopy = g_roomLocalReady;
					panelDoc = g_panelLumenDoc;
					panelObjs = g_panelNametagObj;
					prevOcc = g_prevRoomOccupied;
				}
				// Play join/leave SFX when room occupancy transitions.
				if (room.inRoom && cssF >= 20u)
				{
					for (int s = 0; s < 4 && s < static_cast<int>(room.slots.size()); ++s)
					{
						const bool occ = room.slots[s].occupied;
						if (occ != prevOcc[s])
						{
							if (s != room.localSlot)
								g_pendingCssSfx.store(occ ? 1u : 2u, std::memory_order_release);
							std::lock_guard lk(g_mtx);
							g_prevRoomOccupied[s] = occ;
						}
					}
				}

				const auto activeTeams = (room.inRoom && !hasOptTeams) ? room.teamsMode : (hasOptTeams ? optTeams : room.teamsMode);
				const bool wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
				const bool enforceTeamColors = (activeTeams == BrawlOnlineCore::RoomTeamsMode::Teams ||
				                                activeTeams == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
				const bool hideBlind = (room.gameNumber == 1u && room.roomStatus == 0u);
				const int localRoomSlot = (room.localSlot >= 0 && room.localSlot < 4) ? room.localSlot : 0;

				// Commit panel state natively via CSS::commitSlotEntry (0x0290ADA4) ONLY when changed!
				// Mandatory: entry92[0x10..0x15] (equipStats[3]) = 0 so sub_0290AB4C never rejects with customs off.
				auto commitRoomPanel = [&](int slotIdx, uint8_t kind, uint8_t fid, uint8_t cid, uint8_t team) {
					if (slotIdx < 0 || slotIdx >= 4)
						return;
					if (enforceTeamColors && kind == 2u && fid != 0xFFu)
						cid = PickTeamColorCostume(team, cid, CostumeCountForFighter(fid));
					{
						std::lock_guard lk(g_mtx);
						g_panelPortraits[slotIdx] = (kind == 2u) ? fid : 0xFFu;
						auto& prev = g_lastCommittedPanel[slotIdx];
						if (prev.kind == kind && prev.fid == fid && prev.cid == cid && prev.team == team && prev.mockVer == mockVer)
							return;
						prev = { kind, fid, cid, team, mockVer };
					}
					if (g_hasCommitSlotEntry && !g_inCommitSlotEntry && memory_isAddressRangeAccessible(kVaSlotEntry92Scratch, 92))
					{
						uint8_t* dst = memory_getPointerFromVirtualOffset(kVaSlotEntry92Scratch);
						PrepareSlotEntry92(dst, slotIdx, false, kind, fid, cid, team);
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						g_inCommitSlotEntry = true;
						PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(slotIdx), kVaSlotEntry92Scratch);
						g_inCommitSlotEntry = false;
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
					}
					else
					{
						const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride;
						WriteU8(sb + 0x18u + 0x02u, fid);
						WriteU8(sb + 0x18u + 0x03u, 0xFFu);
						WriteU8(sb + 0x18u + 0x04u, cid);
						WriteU8(sb + 0x18u + 0x05u, team);
						WriteU8(sb + 0x18u + 0x06u, kind);
						WriteU8(sb + 0x18u + 0x07u, fid);
						WriteU8(sb + 0x18u + 0x08u, cid);
						WriteU8(sb + 0x18u + 0x09u, static_cast<uint8_t>(slotIdx));
					}
				};

				if (cssF >= 18u)
				{
					for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
					{
						if (slotIdx >= static_cast<int>(room.slots.size()))
						{
							commitRoomPanel(slotIdx, 1u, 0xFFu, 0u, 0u);
							continue;
						}
						const auto& sl = room.slots[slotIdx];
						const uint8_t t = wantTeams ? sl.team : 0u;
						if (sl.occupied && (sl.sittingOut || sl.watching))
						{
							commitRoomPanel(slotIdx, 1u, 0xFFu, 0u, t); // Clean neutral card (NO CPU badge or split!)
						}
						else if (slotIdx == localRoomSlot)
						{
							if (sl.occupied && mockActive && sl.fighterId != 0xFFu && !coinPlaced)
								commitRoomPanel(slotIdx, 2u, sl.fighterId, sl.costumeId, t);
							else if (coinPlaced)
							{
								WriteU8(sb0 + 0x18u + 0x05u, t);
								if (enforceTeamColors && liveFid != 0xFFu)
								{
									const uint8_t teamCid = PickTeamColorCostume(t, liveCid, CostumeCountForFighter(liveFid));
									if (teamCid != liveCid)
									{
										liveCid = teamCid;
										WriteU8(sb0 + 0x18u + 0x04u, teamCid);
										WriteU8(sb0 + 0x18u + 0x08u, teamCid);
										commitRoomPanel(slotIdx, 2u, liveFid, teamCid, t);
										std::lock_guard lk(g_mtx);
										g_localLiveCostumeId = teamCid;
									}
								}
								std::lock_guard lk(g_mtx);
								g_panelPortraits[slotIdx] = liveFid;
							}
							else
							{
								WriteU8(sb0 + 0x18u + 0x05u, t);
								std::lock_guard lk(g_mtx);
								g_panelPortraits[slotIdx] = 0xFFu;
							}
						}
						else if (sl.occupied && sl.fighterId != 0xFFu && !hideBlind)
						{
							commitRoomPanel(slotIdx, 2u, sl.fighterId, sl.costumeId, t);
						}
						else
						{
							commitRoomPanel(slotIdx, 1u, 0xFFu, 0u, t);
						}
					}
				}

				// Trigger native sub_0290D068 repaint whenever team mode OR mock room version changes!
				if (cssF >= 20u && ((wantTeams ? 1 : 0) != lastTeamApplied || mockVer != lastMockVer))
				{
					SyncNativeTeamMode(ctx, wantTeams);
					std::lock_guard lk(g_mtx);
					g_cssLastTeamModeApplied = wantTeams ? 1 : 0;
					g_cssLastMockVersionApplied = mockVer;
				}

				// Push per-panel nameplates into g_panelLumenDoc textIdx = 11..14 AND force nameplate MC visible!
				if (cssF >= 20u && panelDoc >= 0x10000000u && memory_isAddressRangeAccessible(panelDoc, 16))
				{
					for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
					{
						const std::string wantTxt = BuildPanelDisplayName(room, slotIdx, localReadyCopy);
						bool changed = false;
						{
							std::lock_guard lk(g_mtx);
							if (g_panelTexts[slotIdx] != wantTxt || mockVer != lastMockVer)
							{
								g_panelTexts[slotIdx] = wantTxt;
								changed = true;
							}
						}
						if (changed)
						{
							const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slotIdx), wantTxt);
							if (poolVa != 0u)
							{
								const uint32_t savedR3 = ctx.gpr[3];
								const uint32_t savedR4 = ctx.gpr[4];
								const uint32_t savedR5 = ctx.gpr[5];
								g_inPanelTextWrite = true;
								PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, panelDoc, static_cast<uint32_t>(11 + slotIdx), poolVa);
								g_inPanelTextWrite = false;
								if (g_hasLumenMcSetVisible && panelObjs[slotIdx] >= 0x10000000u &&
								    memory_isAddressRangeAccessible(panelObjs[slotIdx] + 0x34u, 8))
								{
									const bool showName = (slotIdx < static_cast<int>(room.slots.size()) && room.slots[slotIdx].occupied);
									PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObjs[slotIdx] + 0x34u, showName ? 1u : 0u);
								}
								ctx.gpr[3] = savedR3;
								ctx.gpr[4] = savedR4;
								ctx.gpr[5] = savedR5;
							}
						}
					}
				}

				// Native Lumen polish on Room CSS: hide btn_08 wrench, hide prompt icons on CLOSED/SIT OUT/WATCHING/remote,
				// force occupied/SIT OUT/WATCHING nameplates visible, and update native per-panel win counters!
				if (cssF >= 20u && g_hasLumenMcSetVisible)
				{
					std::array<uint32_t, 4> nothingWidgets{};
					std::array<uint32_t, 4> winWidgets{};
					std::array<uint16_t, 4> lastWins{};
					{
						std::lock_guard lk(g_mtx);
						nothingWidgets = g_panelNothingCtrWidgets;
						winWidgets = g_panelWinWidgets;
						lastWins = g_panelLastWins;
					}
					const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];

					for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
					{
						const bool occ = (slotIdx < static_cast<int>(room.slots.size()) && room.slots[slotIdx].occupied);
						if (panelObjs[slotIdx] >= 0x10000000u && memory_isAddressRangeAccessible(panelObjs[slotIdx] + 0x34u, 8u))
							PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObjs[slotIdx] + 0x34u, occ ? 1u : 0u);
						if (nothingWidgets[slotIdx] >= 0x10000000u && ShouldHidePanelPrompt(slotIdx, true))
							HidePanelNothingCtrNative(ctx, nothingWidgets[slotIdx]);
						if (winWidgets[slotIdx] >= 0x10000000u && memory_isAddressRangeAccessible(winWidgets[slotIdx] + 0x24u, 8u))
						{
							const uint16_t wins = (occ ? room.slots[slotIdx].wins : 0u);
							PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, winWidgets[slotIdx] + 0x24u, (wins > 0u) ? 1u : 0u);
							if (wins > 0u && wins != lastWins[slotIdx] &&
							    g_hasLumenMcSetLabel && g_hasLumenMcGotoAndStop &&
							    memory_isAddressRangeAccessible(kVaWinLabelScratch, 16u))
							{
								const uint32_t clamped = std::clamp<uint32_t>(wins, 1u, 9u);
								char* wdst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(kVaWinLabelScratch));
								std::memset(wdst, 0, 16u);
								std::snprintf(wdst, 16u, "win_%u", clamped);
								PoyoBridge::CallGuest(ctx, kVaLumenMcSetLabel, winWidgets[slotIdx] + 0x24u, kVaWinLabelScratch);
								PoyoBridge::CallGuest(ctx, kVaLumenMcGotoAndStop, winWidgets[slotIdx] + 0x24u);
								std::lock_guard lk(g_mtx);
								g_panelLastWins[slotIdx] = wins;
							}
							else if (wins == 0u && lastWins[slotIdx] != 0u)
							{
								std::lock_guard lk(g_mtx);
								g_panelLastWins[slotIdx] = 0u;
							}
						}
					}
					ctx.gpr[3] = sr3;
					ctx.gpr[4] = sr4;
					ctx.gpr[5] = sr5;
					ctx.gpr[6] = sr6;
				}

				// Immediate Game 1 live coin-drop broadcast so peers see "Choosing..." right away!
				if (room.inRoom && !mockActive && BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					bool needBroadcast = false;
					{
						std::lock_guard lk(g_mtx);
						if (coinPlaced != g_lastReportedRoomCoinPlaced ||
						    liveFid != g_lastReportedRoomCoinFid ||
						    liveCid != g_lastReportedRoomCoinCid ||
						    localReadyCopy != g_lastReportedRoomReady)
						{
							g_lastReportedRoomCoinPlaced = coinPlaced;
							g_lastReportedRoomCoinFid = liveFid;
							g_lastReportedRoomCoinCid = liveCid;
							g_lastReportedRoomReady = localReadyCopy;
							needBroadcast = true;
						}
					}
					if (needBroadcast)
					{
						const uint8_t repFid = coinPlaced ? liveFid : g_rememberedFighterId;
						const uint8_t repCid = coinPlaced ? liveCid : g_rememberedCostumeId;
						BrawlOnlineCore::RoomSetLocalLock(localReadyCopy, room.gameNumber, repFid, repCid, g_roomRules.stocks);
					}
				}
			}
			else
			{
				for (uint32_t slot = 1; slot < 4; ++slot)
				{
					const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
					WriteU8(sb + 0x18u + 0x06u, 1u); // Empty (blocked from local join)
					WriteU8(sb + 0x18u + 0x02u, 0xFFu);
					WriteU8(sb + 0x18u + 0x07u, 0xFFu);
				}

				// Push real P1 display name onto 1v1 CSS nameplate (textIdx 11) and hide unused P2 prompt/nameplate when idle.
				uint32_t panelDoc = 0u;
				uint32_t panelObj0 = 0u;
				uint32_t panelObj1 = 0u;
				uint32_t nothingWidget1 = 0u;
				bool needMcForce = false;
				{
					std::lock_guard lk(g_mtx);
					panelDoc = g_panelLumenDoc;
					panelObj0 = g_panelNametagObj[0];
					panelObj1 = g_panelNametagObj[1];
					nothingWidget1 = g_panelNothingCtrWidgets[1];
					needMcForce = !g_panelP1McForced;
				}
				if (cssF >= 20u && g_hasLumenMcSetVisible)
				{
					const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
					const bool hideP2 = ShouldHidePanelPrompt(1, false);
					if (hideP2)
					{
						if (nothingWidget1 >= 0x10000000u)
							HidePanelNothingCtrNative(ctx, nothingWidget1);
						if (panelObj1 >= 0x10000000u)
						{
							if (memory_isAddressRangeAccessible(panelObj1 + 0x34u, 8u))
								PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObj1 + 0x34u, 0u);
							if (g_hasLumenMcCopyHandle && g_hasLumenMcReleaseHandle &&
							    memory_isAddressRangeAccessible(panelObj1 + 0x24u, 8u) &&
							    memory_isAddressRangeAccessible(kVaNothingTmpScratch, 8u))
							{
								std::memset(memory_getPointerFromVirtualOffset(kVaNothingTmpScratch), 0, 8u);
								PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, kVaNothingTmpScratch, panelObj1 + 0x24u);
								if (ReadBE32(kVaNothingTmpScratch) != 0u)
									PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaNothingTmpScratch, 0u);
								PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaNothingTmpScratch, 2u);
							}
						}
					}
					else if (panelObj1 >= 0x10000000u && g_hasLumenMcCopyHandle && g_hasLumenMcReleaseHandle &&
					         memory_isAddressRangeAccessible(panelObj1 + 0x24u, 8u) &&
					         memory_isAddressRangeAccessible(kVaNothingTmpScratch, 8u))
					{
						std::memset(memory_getPointerFromVirtualOffset(kVaNothingTmpScratch), 0, 8u);
						PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, kVaNothingTmpScratch, panelObj1 + 0x24u);
						if (ReadBE32(kVaNothingTmpScratch) != 0u)
							PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaNothingTmpScratch, 1u);
						PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, kVaNothingTmpScratch, 2u);
					}
					ctx.gpr[3] = sr3;
					ctx.gpr[4] = sr4;
					ctx.gpr[5] = sr5;
					ctx.gpr[6] = sr6;
				}
				if (cssF >= 20u && panelDoc >= 0x10000000u && memory_isAddressRangeAccessible(panelDoc, 16))
				{
					std::string wantP1 = "Player 1";
					if (BrawlOnlineCore::IsAvailable() && g_coreInited)
					{
						const auto acc = BrawlOnlineCore::GetAccountInfo();
						if (acc.loggedIn && !acc.displayName.empty())
							wantP1 = acc.displayName;
					}
					bool changed = false;
					{
						std::lock_guard lk(g_mtx);
						if (g_panelTexts[0] != wantP1)
						{
							g_panelTexts[0] = wantP1;
							changed = true;
						}
					}
					if (changed)
					{
						const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + 0u, wantP1);
						if (poolVa != 0u)
						{
							const uint32_t savedR3 = ctx.gpr[3];
							const uint32_t savedR4 = ctx.gpr[4];
							const uint32_t savedR5 = ctx.gpr[5];
							g_inPanelTextWrite = true;
							PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, panelDoc, 11u, poolVa);
							g_inPanelTextWrite = false;
							if (g_hasLumenMcSetVisible && panelObj0 >= 0x10000000u &&
							    memory_isAddressRangeAccessible(panelObj0 + 0x34u, 8))
							{
								PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObj0 + 0x34u, 1u);
								std::lock_guard lk(g_mtx);
								g_panelP1McForced = true;
							}
							ctx.gpr[3] = savedR3;
							ctx.gpr[4] = savedR4;
							ctx.gpr[5] = savedR5;
						}
					}
					else if (needMcForce && g_hasLumenMcSetVisible && panelObj0 >= 0x10000000u &&
					         memory_isAddressRangeAccessible(panelObj0 + 0x34u, 8))
					{
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObj0 + 0x34u, 1u);
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
						std::lock_guard lk(g_mtx);
						g_panelP1McForced = true;
					}
				}
			}

			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookMenuSeqTransition(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// MenuSequenceScene::executeTransition(r3=MenuSequenceScene*) at 0x02C881D4.
			// Setting *(this + 140) = 35 (0x23 = Regular 4-Player Smash) makes Smash 4 itself run its native
			// MeleeLocalSequenceScene transition AND cleanly tear down MenuSequenceScene (zero orange banner!).
			if (g_pendingMenuSeqToCss.exchange(false, std::memory_order_acq_rel))
			{
				const uint32_t menuSeq = ctx.gpr[3];
				if (menuSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuSeq + 140u, 4))
				{
					WriteBE32(menuSeq + 140u, 35u);
					WriteBE32(kVaGlobalModeId, 0x01u);
					ApplyOnlineCssRulesAndAutoJoin(true);
					UpdateOnlineCssMsbtOverrides();
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuSequenceScene::executeTransition -> native Online CSS handoff (mode=35, competitive rules + P1 auto-join)");
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		bool TryConsumePendingSceneReplace(PoyoBridge::GuestHookContext& ctx) noexcept
		{
			const uint32_t peekVa = g_pendingReplaceSceneNameVa.load(std::memory_order_acquire);
			if (peekVa == 0)
				return false;
			uint32_t mgr = 0;
			std::string curScene;
			{
				std::lock_guard lk(g_mtx);
				mgr = g_sceneMgrThis;
				curScene = g_currentScene;
			}
			// Let MenuButtonSequenceScene::update handle MenuButtonSequenceScene -> CSS natively (zero orange banner!).
			if (peekVa == kVaMeleeLocalSeqSceneName && curScene == "MenuButtonSequenceScene" &&
			    g_hasMenuBtnSeqUpdate && g_hasMenuSeqTransition)
				return false;

			const uint32_t nextSceneVa = g_pendingReplaceSceneNameVa.exchange(0u, std::memory_order_acq_rel);
			if (nextSceneVa == 0)
				return false;

			const bool acc = memory_isAddressRangeAccessible(kVaSceneReqScratch, 72);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] SceneReplace: mgr=0x{:08x} hasSetName={} acc={} nextSceneVa=0x{:08x}",
				mgr, g_hasSceneReqSetName ? 1 : 0, acc ? 1 : 0, nextSceneVa);
			if (mgr >= 0x01000000u && g_hasSceneReqSetName && acc)
			{
				uint8_t* reqPtr = memory_getPointerFromVirtualOffset(kVaSceneReqScratch);
				std::memset(reqPtr, 0, 72);
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, kVaSceneReqScratch, nextSceneVa);
				PoyoBridge::CallGuest(ctx, kVaSceneManagerReplaceScene, mgr, kVaSceneReqScratch);
				if (g_hasMenuTearDown)
					PoyoBridge::CallGuest(ctx, kVaMenuTearDown);
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				return true;
			}
			return false;
		}

		PoyoBridge::GuestHookAction HookMenuViewAddButtonEntry(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// MenuViewBase::addButtonEntry(r3=viewThis, r4=lumenBtnIdx, r5=isUnlocked, r6=layoutSlot, r7=isEnabled, r8=btnId)
			const uint32_t viewThis = ctx.gpr[3];
			const uint32_t lumenBtnIdx = ctx.gpr[4];
			const uint32_t btnId = ctx.gpr[8];
			if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x54u, 4u) &&
			    ReadBE32(viewThis + 0x54u) == 0x1010F20Cu)
			{
				if (IsDisabledOnlineButtonId(btnId))
				{
					if (lumenBtnIdx < 32u)
						g_wifiHiddenBtnMask.fetch_or(1u << lumenBtnIdx, std::memory_order_acq_rel);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Removed unsupported Online menu tile btnId={} (btn_{:02d})", btnId, lumenBtnIdx);
					return PoyoBridge::GuestHookAction::Return;
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		void HideDisabledWifiMenuTiles(PoyoBridge::GuestHookContext& ctx, uint32_t viewThis) noexcept
		{
			if (!g_hasLayoutCtrlGetRootHandle || !g_hasLumenMcGetChildByPath ||
			    !g_hasLumenMcSetVisible || !g_hasLumenMcDtor)
				return;
			const uint32_t mask = g_wifiHiddenBtnMask.load(std::memory_order_acquire);
			if (mask == 0u || viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x228u, 4u))
				return;
			const uint32_t layoutCtrl = ReadBE32(viewThis + 0x228u);
			if (layoutCtrl < 0x10000000u || !memory_isAddressRangeAccessible(layoutCtrl, 0x20u))
				return;
			if (!memory_isAddressRangeAccessible(kVaSssChildNameScratch, 0x60u))
				return;

			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			const uint32_t savedR5 = ctx.gpr[5];

			WriteBE32(kVaSssRootHandleScratch, 0u);
			WriteBE32(kVaSssRootHandleScratch + 4u, 0u);
			PoyoBridge::CallGuest(ctx, kVaLayoutCtrlGetRootHandle, layoutCtrl, kVaSssRootHandleScratch);
			if (ReadBE32(kVaSssRootHandleScratch) != 0u)
			{
				auto hidePath = [&](const char* path) {
					uint8_t* dst = memory_getPointerFromVirtualOffset(kVaSssChildNameScratch);
					std::memcpy(dst, path, std::strlen(path) + 1u);
					WriteBE32(kVaSssHandleScratch, 0u);
					WriteBE32(kVaSssHandleScratch + 4u, 0u);
					PoyoBridge::CallGuest(ctx, kVaLumenMcGetChildByPath, kVaSssHandleScratch, kVaSssRootHandleScratch, kVaSssChildNameScratch);
					if (ReadBE32(kVaSssHandleScratch) != 0u)
						PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, kVaSssHandleScratch, 0u);
					PoyoBridge::CallGuest(ctx, kVaLumenMcDtor, kVaSssHandleScratch, 2u);
				};
				for (uint32_t idx = 0u; idx < 32u; ++idx)
				{
					if ((mask & (1u << idx)) == 0u)
						continue;
					char path[32]{};
					std::snprintf(path, sizeof(path), "btn_group/btn_%02u", idx);
					hidePath(path);
				}
				// Also hide the stray black connector plate behind the removed bottom-row tiles (Spectate / Internet Options).
				hidePath("menu_bg_mc");
				hidePath("btn_group/menu_bg_mc");
				hidePath("btn_group/bg_mc");
				hidePath("btn_group/base_mc");
			}
			PoyoBridge::CallGuest(ctx, kVaLumenMcDtor, kVaSssRootHandleScratch, 2u);

			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			ctx.gpr[5] = savedR5;
		}

		PoyoBridge::GuestHookAction HookMenuViewUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t viewThis = ctx.gpr[3];
			uint32_t vtbl = 0u;
			if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x54u, 4u))
			{
				vtbl = ReadBE32(viewThis + 0x54u);
				g_activeMenuViewVtbl.store(vtbl, std::memory_order_release);
			}
			if (vtbl == 0x1010F20Cu)
				HideDisabledWifiMenuTiles(ctx, viewThis);
			if (g_pendingMenuViewExit.exchange(false, std::memory_order_acq_rel))
			{
				if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x228u, 4))
				{
					const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
					if (ctrl >= 0x10000000u && memory_isAddressRangeAccessible(ctrl + 0x20u, 4) && ReadBE32(ctrl + 0x20u) <= 3u)
					{
						// Start the view's exit animation if it wasn't already closing (e.g. With Friends modal -> Create Room).
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						PoyoBridge::CallGuest(ctx, 0x029ABF58u, viewThis, 0u);
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
					}
				}
			}
			if (const uint32_t sfx = g_pendingCssSfx.exchange(0u, std::memory_order_acq_rel); sfx != 0u)
				PlayUiSfx(ctx, sfx);
			DrainAndPollNativePopup(ctx);
			(void)TryConsumePendingSceneReplace(ctx);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		bool ShouldKeepMenuOpenOnClick(uint32_t vtable, uint32_t globalButtonId) noexcept
		{
			{
				std::lock_guard lk(g_mtx);
				if (g_codePrompt != CodePromptKind::None)
					return true;
			}
			if (vtable == 0x1010F20Cu && (globalButtonId == 13u || IsDisabledOnlineButtonId(globalButtonId)))
				return true;
			if (vtable == 0x1010F05Cu && (globalButtonId == 23u || globalButtonId == 24u))
			{
				std::string dummy;
				if (ShouldBlockOnlineMenuAction(dummy))
					return true;
			}
			return false;
		}

		PoyoBridge::GuestHookAction HookMenuSetActive(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// MenuViewBase::setActive(r3=viewThis, r4=activate) at 0x029ABF58.
			// When MenuViewBase::update detects A-decide (ctrl+74 != 0), it calls setActive(this, 0)
			// BEFORE calling onDecideSlot(0x029ABBE8), which slides tiles off-screen and tears down ctrl.
			// For buttons we handle in-place (With Friends -> modal, or disabled buttons), skip setActive(this, 0)
			// so the menu stays visible and alive with zero flicker!
			if (ctx.gpr[4] != 0u)
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t viewThis = ctx.gpr[3];
			if (viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x228u, 4))
				return PoyoBridge::GuestHookAction::RunOriginal;
			const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
			if (ctrl < 0x10000000u || !memory_isAddressRangeAccessible(ctrl + 74u, 1) || ReadU8(ctrl + 74u) == 0u)
				return PoyoBridge::GuestHookAction::RunOriginal;

			const uint32_t vtable = ReadBE32(viewThis + 0x54u);
			const uint32_t buttonCount = ReadBE32(viewThis + 0x144u);
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			const uint32_t slotPtr = PoyoBridge::CallGuest(ctx, 0x0299F514u, ctrl);
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			const uint32_t slot = (slotPtr >= 0x10000000u && memory_isAddressRangeAccessible(slotPtr, 4))
				? (ReadBE32(slotPtr) & 0xFFu)
				: 0xFFu;
			const uint32_t globalButtonId = (slot < buttonCount && slot < 16u)
				? ReadBE32(viewThis + 0x1E8u + slot * 4u)
				: 0u;
			if (ShouldKeepMenuOpenOnClick(vtable, globalButtonId))
				return PoyoBridge::GuestHookAction::Return;
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookMenuDecideSlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t viewThis = ctx.gpr[3];
			const uint32_t slot = ctx.gpr[4];
			if (viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x1E8u, 64))
				return PoyoBridge::GuestHookAction::RunOriginal;

			const uint32_t vtable = ReadBE32(viewThis + 0x54u);
			const uint32_t buttonCount = ReadBE32(viewThis + 0x144u);
			const uint32_t globalButtonId = (slot < buttonCount && slot < 16u)
				? ReadBE32(viewThis + 0x1E8u + slot * 4u)
				: 0u;
			const uint32_t localActionId = (slot < buttonCount && slot < 16u)
				? ReadBE32(viewThis + 0x148u + slot * 4u)
				: 0u;
			std::string curScene = GetCurrentSceneName();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuViewBase::onDecideSlot(scene='{}', vtbl=0x{:08x}, btnId={}, actionId={}, slot={}/{})",
				curScene, vtable, globalButtonId, localActionId, slot, buttonCount);

			auto cancelAndKeepMenuIdle = [&]() {
				// Clear MenuViewBase::pendingActionId (+0x138) and reset MenuLayoutController back to its
				// exact active idle input state (0x0299F7A0, verified from 0x0299FAB8-0x0299FAD4).
				// Must clear ctrl+72 (isFinished), ctrl+73 (isCancelling), AND ctrl+74 (isDecided)
				// so MenuViewBase::update does not mistake (72=1, 74=0) for a B-cancel!
				WriteBE32(viewThis + 0x138u, 0u);
				const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
				if (ctrl >= 0x10000000u)
				{
					WriteU8(ctrl + 72u, 0u);
					WriteU8(ctrl + 73u, 0u);
					WriteU8(ctrl + 74u, 0u);
					WriteBE16(ctrl + 92u, 0u);
					WriteBE16(ctrl + 94u, 0xFFFFu);
					WriteBE32(ctrl + 96u, 0x0299F7A0u);
				}
			};

			auto cancelWithoutReopen = [&]() {
				WriteBE32(viewThis + 0x138u, 0u);
				const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
				if (ctrl >= 0x10000000u)
				{
					WriteU8(ctrl + 72u, 0u);
					WriteU8(ctrl + 73u, 0u);
					WriteU8(ctrl + 74u, 0u);
				}
			};

			// Ignore underlying menu clicks while a BrawlOnline modal prompt is open.
			{
				std::lock_guard lk(g_mtx);
				if (g_codePrompt != CodePromptKind::None)
				{
					cancelAndKeepMenuIdle();
					return PoyoBridge::GuestHookAction::Return;
				}
			}

			// 1. Block disabled/non-working options on MenuViewWifiScene (Spectate, Share, Events, Internet Options).
			if (vtable == 0x1010F20Cu && IsDisabledOnlineButtonId(globalButtonId))
			{
				cancelAndKeepMenuIdle();
				{
					std::lock_guard lk(g_mtx);
					++g_disabledBtnBlockHits;
				}
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked disabled Online button btnId={} on MenuViewWifiScene", globalButtonId);
				return PoyoBridge::GuestHookAction::Return;
			}

			// 2. With Friends (btnId=13 on MenuViewWifiScene): skip unnecessary "One Player / Two Players"
			//    AND dead Wii U Friend List -> open BrawlOnline With Friends selector (Direct 1v1 / Create Room / Join Room).
			if (vtable == 0x1010F20Cu && globalButtonId == 13u)
			{
				cancelAndKeepMenuIdle();
				std::string blockBanner;
				if (ShouldBlockOnlineMenuAction(blockBanner))
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
					QueueNativePopup(0u, blockBanner, 0u, NativePopupPurpose::OnlineMenuNotice);
					std::lock_guard lk(g_mtx);
					g_onlineMenuBlockedNotice = true;
					g_onlineMenuBannerText = blockBanner;
					g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked With Friends (btnId=13): {}", blockBanner);
					return PoyoBridge::GuestHookAction::Return;
				}
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] With Friends (btnId=13) -> opening BrawlOnline With Friends menu (Direct 1v1 / Create Room / Join Room)");
				OpenCodePrompt(CodePromptKind::WithFriendsMenu);
				return PoyoBridge::GuestHookAction::Return;
			}

			// 3. With Anyone -> For Fun (btnId=23 on MenuViewWifiOtherScene, vtbl=0x1010F05C):
			//    Skip unnecessary Smash / Team Smash sub-screen -> jump IMMEDIATELY to Unranked 1v1 CSS (IDLE until START)!
			if (vtable == 0x1010F05Cu && globalButtonId == 23u)
			{
				std::string blockBanner;
				if (ShouldBlockOnlineMenuAction(blockBanner))
				{
					cancelAndKeepMenuIdle();
					g_pendingCssSfx.store(3u, std::memory_order_release);
					QueueNativePopup(0u, blockBanner, 0u, NativePopupPurpose::OnlineMenuNotice);
					std::lock_guard lk(g_mtx);
					g_onlineMenuBlockedNotice = true;
					g_onlineMenuBannerText = blockBanner;
					g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked For Fun (btnId=23): {}", blockBanner);
					return PoyoBridge::GuestHookAction::Return;
				}
				cancelWithoutReopen();
				WriteBE32(kVaGlobalModeId, 0x01u);
				{
					std::lock_guard lk(g_mtx);
					g_onlineCssSession = true;
					g_onCssLive = false;
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					g_onlineCssLock = false;
					g_roomBarFocused = false;
					g_roomLocalReady = false;
					g_inRoomSessionMode = false;
					g_activeSearchMode = BrawlOnlineCore::SearchMode::Unranked;
					g_activeConnectCode.clear();
					g_codePrompt = CodePromptKind::None;
					g_codePromptError.clear();
					g_cssBoundLumenTexts.clear();
					g_cssReadyBannerShown = false;
					g_cssLastSearchSecRendered = UINT32_MAX;
				}
				EnsureBrawlOnlineCoreInit();
				UpdateOnlineCssMsbtOverrides();
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] For Fun (btnId=23) -> jumping IMMEDIATELY to BrawlOnline Unranked 1v1 CSS (idle; press START to search)");
				g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
				return PoyoBridge::GuestHookAction::Return;
			}

			// 4. With Anyone -> For Glory (btnId=24 on MenuViewWifiOtherScene, vtbl=0x1010F05C):
			//    Skip unnecessary Smash / Team Smash / 1-on-1 / Records sub-screen -> jump IMMEDIATELY to Ranked 1v1 CSS (IDLE until START)!
			if (vtable == 0x1010F05Cu && globalButtonId == 24u)
			{
				std::string blockBanner;
				if (ShouldBlockOnlineMenuAction(blockBanner))
				{
					cancelAndKeepMenuIdle();
					g_pendingCssSfx.store(3u, std::memory_order_release);
					QueueNativePopup(0u, blockBanner, 0u, NativePopupPurpose::OnlineMenuNotice);
					std::lock_guard lk(g_mtx);
					g_onlineMenuBlockedNotice = true;
					g_onlineMenuBannerText = blockBanner;
					g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked For Glory (btnId=24): {}", blockBanner);
					return PoyoBridge::GuestHookAction::Return;
				}
				cancelWithoutReopen();
				WriteBE32(kVaGlobalModeId, 0x01u);
				{
					std::lock_guard lk(g_mtx);
					g_onlineCssSession = true;
					g_onCssLive = false;
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					g_onlineCssLock = false;
					g_roomBarFocused = false;
					g_roomLocalReady = false;
					g_inRoomSessionMode = false;
					g_activeSearchMode = BrawlOnlineCore::SearchMode::Ranked;
					g_activeConnectCode.clear();
					g_codePrompt = CodePromptKind::None;
					g_codePromptError.clear();
					g_cssBoundLumenTexts.clear();
					g_cssReadyBannerShown = false;
					g_cssLastSearchSecRendered = UINT32_MAX;
				}
				EnsureBrawlOnlineCoreInit();
				UpdateOnlineCssMsbtOverrides();
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] For Glory (btnId=24) -> jumping IMMEDIATELY to BrawlOnline Ranked 1v1 CSS (idle; press START to search)");
				g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
				return PoyoBridge::GuestHookAction::Return;
			}

			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookBootSeqEnterState(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t bootSeq = ctx.gpr[3];
			if (g_bootToOnlinePending.load(std::memory_order_acquire) &&
			    bootSeq >= 0x10000000u && memory_isAddressRangeAccessible(bootSeq + 0x8Cu, 4u))
			{
				const uint32_t st = ReadBE32(bootSeq + 0x8Cu);
				if (st == 5u) // State 5 = BootViewNetworkConfirmScene (SpotPass prompt)
				{
					WriteBE32(bootSeq + 0x8Cu, 6u);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Boot-to-Online: skipped SpotPass prompt (BootSequenceScene state 5 -> 6)");
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookMenuButtonOpenView(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (g_bootToOnlineWantWifiView.load(std::memory_order_acquire) && ctx.gpr[4] == 0u)
			{
				g_bootToOnlineWantWifiView.store(false, std::memory_order_release);
				ctx.gpr[4] = 2u; // MenuViewWifiScene (Online: With Friends / With Anyone)
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Boot-to-Online: opening MenuViewWifiScene (viewId=2) directly");
			}
			g_activeMenuViewId.store(static_cast<int32_t>(ctx.gpr[4]), std::memory_order_release);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookSceneChange(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			// SceneManager::replaceScene(r3=mgr, r4=SceneRequest*) / pushScene(r3=mgr, r4=SceneRequest*)
			// SceneRequest layout (verified from 0x033FD92C): +0x00 hash, +0x04 len, +0x08 char name[64].
			if (ctx.gpr[3] >= 0x01000000u)
			{
				std::lock_guard lk(g_mtx);
				g_sceneMgrThis = ctx.gpr[3];
			}
			if (ctx.gpr[4] >= 0x02000000u)
			{
				UpdateSceneNameFromGuestArg(ctx.gpr[4] + 8u);
				const std::string targetScene = GetCurrentSceneName();
				if (targetScene == "TitleSequenceScene" &&
				    g_bootToOnlinePending.exchange(false, std::memory_order_acq_rel) &&
				    g_hasSceneReqSetName)
				{
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Boot-to-Online: rewriting TitleSequenceScene -> MenuSequenceScene");
					const uint32_t origR3 = ctx.gpr[3];
					const uint32_t origR4 = ctx.gpr[4];
					PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, origR4, kVaMenuSequenceSceneName);
					ctx.gpr[3] = origR3;
					ctx.gpr[4] = origR4;
					UpdateSceneNameFromGuestArg(origR4 + 8u);
					g_bootToOnlineWantWifiView.store(true, std::memory_order_release);
				}
				else if (targetScene == "MeleeViewAnyoneMatchingScene" && g_hasSceneReqSetName)
				{
					BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
					std::string code;
					bool openPrompt = false;
					{
						std::lock_guard lk(g_mtx);
						mode = g_activeSearchMode;
						code = g_activeConnectCode;
						openPrompt = g_pendingDirectPromptOnCss;
						g_pendingOnlineMenuIntent = false;
						g_pendingDirectPromptOnCss = false;
					}
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Rewriting SceneManager::replaceScene('{}' -> 'MeleeLocalSequenceScene') for BrawlOnline mode={}",
						targetScene, static_cast<int>(mode));
					// Ensure GlobalGameContext mode ID is Regular 4P Smash (0x01) when entering local CSS from Online menus!
					WriteBE32(kVaGlobalModeId, 0x01u);
					// Rewrite SceneRequest in-place to "MeleeLocalSequenceScene" so native CSS loads smoothly!
					const uint32_t origR3 = ctx.gpr[3];
					const uint32_t origR4 = ctx.gpr[4];
					PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, origR4, kVaMeleeLocalSeqSceneName);
					ctx.gpr[3] = origR3;
					ctx.gpr[4] = origR4;
					UpdateSceneNameFromGuestArg(origR4 + 8u);
					if (openPrompt)
						OpenCodePrompt(CodePromptKind::DirectConnectCode);
					else
						StartMatchmaking(mode, code);
				}
				else if (targetScene == "MeleeFriendSequenceScene" && g_hasSceneReqSetName)
				{
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Rewriting SceneManager::replaceScene('MeleeFriendSequenceScene' -> 'MeleeLocalSequenceScene') -> creating BrawlOnline Room");
					WriteBE32(kVaGlobalModeId, 0x01u);
					const uint32_t origR3 = ctx.gpr[3];
					const uint32_t origR4 = ctx.gpr[4];
					PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, origR4, kVaMeleeLocalSeqSceneName);
					ctx.gpr[3] = origR3;
					ctx.gpr[4] = origR4;
					UpdateSceneNameFromGuestArg(origR4 + 8u);
					RoomCreate(true, false);
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookEnterState(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t thisPtr = ctx.gpr[3];
			std::lock_guard lk(g_mtx);
			g_seqSceneThis = thisPtr;
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookMainLoopSeam(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			DrainAndPollNativePopup(ctx);
			if (TryConsumePendingSceneReplace(ctx))
				return PoyoBridge::GuestHookAction::RunOriginal;

			if (g_pendingEnterStageSelect.exchange(false, std::memory_order_acq_rel))
			{
				uint32_t sceneThis = 0;
				uint32_t cssThis = 0;
				MatchSetup setupCopy{};
				{
					std::lock_guard lk(g_mtx);
					sceneThis = g_seqSceneThis;
					cssThis = g_cssSceneThis;
					setupCopy = g_activeSetup;
				}
				if (sceneThis >= 0x10000000u && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
				{
					const uint32_t seqMgr = ReadBE32(sceneThis);
					const uint32_t cssMgr = (cssThis >= 0x10000000u && memory_isAddressRangeAccessible(cssThis, 4)) ? ReadBE32(cssThis) : 0u;
					cemuLog_log(LogType::Force, "[Smash4Online] MainLoopSeam: entering native StageSelectScene (seqThis=0x{:08x} seqMgr=0x{:08x} cssThis=0x{:08x} cssMgr=0x{:08x} hasES2={})",
						sceneThis, seqMgr, cssThis, cssMgr, g_hasEnterState2 ? 1 : 0);
					InjectPreBuildMatchSetup(setupCopy);
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					// Use Smash 4's native CSS Ready-To-Fight exit (cssThis+464=1 + banner decide anim) so CSS
					// cleanly tears down & MeleeLocalSequenceScene transitions into StageSelectScene in full color!
					if (cssThis >= 0x10000000u && memory_isAddressRangeAccessible(cssThis + 468u, 4))
					{
						WriteU8(cssThis + 464u, 1u);
						PoyoBridge::CallGuest(ctx, 0x028AE254u, ReadBE32(cssThis + 468u));
						cemuLog_log(LogType::Force, "[Smash4Online] Triggered vanilla CSS exit (cssThis+464=1)");
					}
					else
					{
						if (cssMgr >= 0x10000000u && g_hasPopScene)
							PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, cssMgr);
						PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, sceneThis);
						PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, sceneThis + 0xA0u, 2u);
						if (g_hasEnterState2)
							PoyoBridge::CallGuest(ctx, 0x02176FF0u, sceneThis);
					}
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
					return PoyoBridge::GuestHookAction::RunOriginal;
				}
			}

			if (!g_pendingForceLaunchGuest.load(std::memory_order_acquire)) [[likely]]
				return PoyoBridge::GuestHookAction::RunOriginal;

			uint32_t sceneThis = 0;
			MatchSetup setupCopy{};
			{
				std::lock_guard lk(g_mtx);
				if (!g_pendingForceLaunchGuest.exchange(false, std::memory_order_acq_rel))
					return PoyoBridge::GuestHookAction::RunOriginal;
				sceneThis = g_seqSceneThis;
				setupCopy = g_activeSetup;
			}
			if (sceneThis < 0x10000000u)
				return PoyoBridge::GuestHookAction::RunOriginal;

			const uint32_t seqMgr = memory_isAddressRangeAccessible(sceneThis, 4) ? ReadBE32(sceneThis) : 0u;
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			InjectPreBuildMatchSetup(setupCopy);
			PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, sceneThis);
			if (seqMgr >= 0x01000000u && memory_isAddressRangeAccessible(seqMgr, 0x48u) && g_hasPopScene && g_hasStateStackReplaceTop)
			{
				// Pop CharacterSelectNormalScene cleanly so it is NOT left as a zombie underneath MeleeScene.
				// Replace MeleeLocalSequenceScene's state stack top (1=CSS -> 3=LaunchMelee); once CSS finishes
				// popping, MeleeLocalSequenceScene::EnterState(3) invokes LaunchMelee (0x0217721C), HookLaunchMelee
				// applies ApplyPostBuildMatchSetup once, and exiting MeleeScene transitions natively via
				// State 3 -> State 5 (State5_ReturnToCSS) -> State 1 (PushCSS) with a brand-new CSS instance.
				cemuLog_log(LogType::Force, "[Smash4Online] MainLoopSeam: popping CSS & entering MeleeLocalSequenceScene state 3 (seq=0x{:08x} mgr=0x{:08x})",
					sceneThis, seqMgr);
				g_awaitingEnterState3.store(true, std::memory_order_release);
				PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, seqMgr);
				PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, sceneThis + 0xA0u, 3u);
			}
			else
			{
				cemuLog_log(LogType::Force, "[Smash4Online] MainLoopSeam: fallback launching MeleeScene directly (this=0x{:08x})",
					sceneThis);
				ApplyPostBuildMatchSetup(setupCopy);
				PoyoBridge::CallGuest(ctx, kVaLaunchMelee, sceneThis);
			}
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookSeqUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			{
				std::lock_guard lk(g_mtx);
				g_seqSceneThis = ctx.gpr[3];
			}
			// While waiting for CSS to finish popping after MainLoopSeam set state stack top to 3,
			// prevent MeleeLocalSequenceScene::Update(3) from seeing res=0 and skipping straight to
			// State5_ReturnToCSS -> State1 (PushCSS) before EnterState(3) invokes LaunchMelee.
			if (g_awaitingEnterState3.load(std::memory_order_acquire))
			{
				if (g_state.load(std::memory_order_relaxed) != State::LaunchingMatch)
					g_awaitingEnterState3.store(false, std::memory_order_release);
				else
					return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookLaunchMelee(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			g_awaitingEnterState3.store(false, std::memory_order_release);
			if (g_state.load(std::memory_order_relaxed) == State::LaunchingMatch)
			{
				MatchSetup setupCopy;
				{
					std::lock_guard lk(g_mtx);
					setupCopy = g_activeSetup;
				}
				InjectPreBuildMatchSetup(setupCopy);
				ApplyPostBuildMatchSetup(setupCopy);
				cemuLog_log(LogType::Force, "[Smash4Online] MeleeLocalSequenceScene::LaunchMelee fired (stage={} form={} seed=0x{:016x})",
					setupCopy.stageId, setupCopy.stageForm, setupCopy.matchSeed);
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookOnSimStart(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			g_matchCtrlThis.store(0u, std::memory_order_release);
			if (g_state.load(std::memory_order_relaxed) == State::LaunchingMatch)
			{
				bool deferToUnpaused = false;
				{
					std::lock_guard lk(g_mtx);
					deferToUnpaused = g_activeSetup.startNetSession || Rollback::IsReplayPlaybackActive();
					g_unpausedTickCount = 0;
					if (!deferToUnpaused)
						g_pendingOnSimStartEngage = true;
				}
				Smash4Online::ReseedMatchPrngNow();
				if (!deferToUnpaused)
				{
					cemuLog_log(LogType::Force, "[Smash4Online] BattleScene::OnSimStart (0x02FF69A8) reached at bootFrame={} — arming Frame-0 Local Gameplay Rollback",
						Rollback::GetBootSwapCount());
				}
				else
				{
					cemuLog_log(LogType::Force, "[Smash4Online] BattleScene::OnSimStart (0x02FF69A8) reached at bootFrame={} — waiting for post-load MeleePause::State_Unpaused to arm Network/Replay Rollback",
						Rollback::GetBootSwapCount());
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookSetSlotKeyConfig(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const State st = g_state.load(std::memory_order_relaxed);
			if (st != State::LaunchingMatch && st != State::InMatchRollback)
				return PoyoBridge::GuestHookAction::RunOriginal;

			const uint32_t mapperPtr = ctx.gpr[3];
			const uint32_t slot = ctx.gpr[4];
			if (slot >= 8 || mapperPtr < 0x10000000u)
				return PoyoBridge::GuestHookAction::RunOriginal;

			bool hasKc = false;
			std::array<uint8_t, 60> kc{};
			{
				std::lock_guard lk(g_mtx);
				if (g_activeSetup.players[slot].hasKeyConfig)
				{
					hasKc = true;
					kc = g_activeSetup.players[slot].keyConfig;
				}
			}
			if (!hasKc)
				return PoyoBridge::GuestHookAction::RunOriginal;

			// Copy 60-byte KeyConfig into mapper + slot * 60 AND write derived action9_mask at mapper + 0x2C8 + slot * 4.
			const uint32_t dstAddr = mapperPtr + slot * 60u;
			if (IsGuestWritable(dstAddr, 60))
			{
				uint8_t* dst = memory_getPointerFromVirtualOffset(dstAddr);
				Rollback::EnsureWritable(dst, 60);
				std::memcpy(dst, kc.data(), 60);
			}
			WriteBE32(mapperPtr + 0x2C8u + slot * 4u, ComputeAction9Mask(kc));
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction HookUpdateResult(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			const State st = g_state.load(std::memory_order_relaxed);
			if (st == State::InMatchRollback || st == State::ReturningToCss)
			{
				std::lock_guard lk(g_mtx);
				if (g_activeSetup.autoSkipResults || g_abortingToCss.load(std::memory_order_relaxed))
					return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookIsResultFinished(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const State st = g_state.load(std::memory_order_relaxed);
			if (st == State::InMatchRollback || st == State::ReturningToCss)
			{
				std::lock_guard lk(g_mtx);
				if (g_activeSetup.autoSkipResults || g_abortingToCss.load(std::memory_order_relaxed))
				{
					ctx.gpr[3] = 1u;
					return PoyoBridge::GuestHookAction::Return;
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		void RecordMatchResultFromGuestLocked() noexcept
		{
			const uint32_t gameNum = (g_activeGameNumber == 0u) ? 1u : g_activeGameNumber;
			if (g_abortingToCss.load(std::memory_order_relaxed) || g_desyncDetectedInGame)
				return;
			if (g_recordedResultForGame == gameNum)
				return;
			if (!memory_isAddressRangeAccessible(kVaMatchResult, 0x28u))
				return;

			MatchResultSummary mr{};
			mr.valid = true;
			mr.gameNumber = gameNum;
			mr.isTeamBattle = (ReadU8(kVaMatchResult + 0x02u) != 0u);
			mr.numWinners = ReadU8(kVaMatchResult + 0x12u);
			mr.winnerSlot = ReadU8(kVaMatchResult + 0x22u);
			mr.winnerTeam = ReadU8(kVaMatchResult + 0x23u);
			mr.displayWinnerSlot = ReadU8(kVaMatchResult + 0x24u);
			mr.lastPlaceSlot = ReadU8(kVaMatchResult + 0x25u);

			for (uint32_t s = 0; s < 8u; ++s)
			{
				const uint32_t base = kVaMatchResultPlayers + s * kMatchResultPlayerStride;
				if (!memory_isAddressRangeAccessible(base, 0x2474u))
					break;
				auto& pr = mr.players[s];
				pr.kind = static_cast<int8_t>(ReadU8(base + 0x03u));
				pr.elimFrame = ReadBE32(base + 0x2470u);
				pr.stocks = (pr.elimFrame == 0u) ? ReadBE16(base + 0x0Eu) : 0u;
				pr.rank = ReadU8(base + 0x15u);
				pr.kos = ReadBE32(base + 0x18u);
				pr.falls = ReadBE32(base + 0x1Cu);
				pr.sds = ReadBE16(base + 0x20u);
			}

			g_recordedResultForGame = gameNum;
			g_lastMatchResult = mr;

			const bool validWinner = (mr.winnerSlot < 8u);
			if (validWinner)
				g_setWins[mr.winnerSlot]++;

			if (g_activeSetup.rankedMode && validWinner && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				BrawlOnlineCore::ReportedGameResult rep{};
				rep.end = 0u;
				rep.game = gameNum;
				rep.winner = mr.winnerSlot;
				rep.numPlayers = 2;
				rep.stageId = g_activeSetup.stageId;
				rep.frames = static_cast<uint32_t>(Rollback::GetSimFrame());
				for (int s = 0; s < 4; ++s)
				{
					if (g_activeSetup.players[s].active)
					{
						rep.presentMask |= static_cast<uint8_t>(1u << s);
						rep.stocks[s] = mr.players[s].stocks;
						rep.fighterId[s] = g_activeSetup.players[s].fighterId;
						rep.team[s] = g_activeSetup.players[s].teamId;
						rep.place[s] = mr.players[s].rank;
					}
				}
				BrawlOnlineCore::RankedOnGameResult(rep);
				BrawlOnlineCore::StageSetupOnGameResult(mr.winnerSlot, g_activeSetup.stageId);
				if (!BrawlOnlineCore::StageSetupSetDone())
				{
					g_pendingBo3NextGame = true;
					g_pendingClearHandoverOnReturn = false;
				}
				else
				{
					g_pendingBo3NextGame = false;
					g_pendingClearHandoverOnReturn = true;
				}
			}
			else if (g_inRoomSessionMode && validWinner && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto rm = g_mockRoomActive ? g_mockRoomSnapshot : BrawlOnlineCore::GetRoomSnapshot();
				if (rm.set.active)
				{
					const uint8_t winSide = (mr.winnerSlot == rm.set.sideSlots[1]) ? 1u : 0u;
					BrawlOnlineCore::RoomReportSetGame(rm.set.game, winSide, g_activeSetup.stageId);
				}
			}

			cemuLog_log(LogType::Force,
				"[Smash4Online] MatchResult game={} winnerSlot={} teams={} numWinners={} setWins=[{},{}] ranked={} bo3Next={} stage={}",
				gameNum, mr.winnerSlot, mr.isTeamBattle ? 1 : 0, mr.numWinners,
				g_setWins[0], g_setWins[1], g_activeSetup.rankedMode ? 1 : 0,
				g_pendingBo3NextGame ? 1 : 0, g_activeSetup.stageId);
		}

		void ApplyMeleeAbortFlags(uint32_t meleePausePtr) noexcept
		{
			if (meleePausePtr < 0x10000000u || !memory_isAddressRangeAccessible(meleePausePtr + 0x18Cu, 1))
				return;
			WriteU8(meleePausePtr + 0x18Cu, 0u);
			WriteU8(meleePausePtr + 0x18Au, 1u);
			WriteU8(meleePausePtr + 0x18Bu, 1u);
			if (g_hasStateLrasDone && memory_isAddressRangeAccessible(meleePausePtr + 0x1F4u, 8))
			{
				const uint32_t curStateFn = ReadBE32(meleePausePtr + 0x1F8u);
				if (curStateFn != 0x02FC6300u && curStateFn != 0x02FC6374u && curStateFn != 0x02FC647Cu && curStateFn != 0x02FC6570u)
				{
					WriteBE16(meleePausePtr + 0x1F4u, 0u);
					WriteBE16(meleePausePtr + 0x1F6u, 0xFFFFu);
					WriteBE32(meleePausePtr + 0x1F8u, 0x02FC6300u);
				}
			}
		}

		PoyoBridge::GuestHookAction HookCheckMatchEnd(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (ctx.gpr[3] >= 0x10000000u)
				g_matchCtrlThis.store(ctx.gpr[3], std::memory_order_release);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookFinalizeWinner(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				std::lock_guard lk(g_mtx);
				g_finalizeWinnerSeen = true;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookOnMatchEnd(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				std::lock_guard lk(g_mtx);
				g_matchEndedSeen = true;
				RecordMatchResultFromGuestLocked();
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookCheckLras(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t meleePause = ctx.gpr[3];
			if (meleePause >= 0x10000000u)
				g_battleCtrlThis.store(meleePause, std::memory_order_release);
			if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire) && meleePause >= 0x10000000u)
			{
				ApplyMeleeAbortFlags(meleePause);
				bool expected = false;
				if (g_loggedLrasFadeAbort.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
				{
					cemuLog_log(LogType::Force, "[Smash4Online] State_CheckLRAS applied abort flags (+0x18C=0,+0x18A=1,+0x18B=1) on 0x{:08x}", meleePause);
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookGetQuitState(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t meleePause = ctx.gpr[3];
			if (meleePause >= 0x10000000u && g_battleCtrlThis.load(std::memory_order_relaxed) == 0u)
				g_battleCtrlThis.store(meleePause, std::memory_order_release);
			if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire) && meleePause >= 0x10000000u)
				ApplyMeleeAbortFlags(meleePause);
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookOnExitResult(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			if (g_abortingToCss.load(std::memory_order_relaxed))
				cemuLog_log(LogType::Force, "[Smash4Online] Native LRAS exit: MeleeScene::onExitResult");
			if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				std::lock_guard lk(g_mtx);
				if (g_abortingToCss.load(std::memory_order_relaxed))
				{
					g_pendingSaltyRunback = false;
					g_pendingReturnToCss = true;
				}
				else
				{
					RecordMatchResultFromGuestLocked();
					if (g_pendingBo3NextGame)
						g_pendingReturnToCss = true;
					else if (g_activeSetup.saltyRunback)
						g_pendingSaltyRunback = true;
					else
						g_pendingReturnToCss = true;
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookState5ReturnToCss(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			if (g_abortingToCss.load(std::memory_order_relaxed))
				cemuLog_log(LogType::Force, "[Smash4Online] Native LRAS exit: MeleeLocalSequenceScene::State5_ReturnToCSS");
			if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				std::lock_guard lk(g_mtx);
				if (g_abortingToCss.load(std::memory_order_relaxed))
				{
					g_pendingSaltyRunback = false;
					g_pendingReturnToCss = true;
				}
				else
				{
					RecordMatchResultFromGuestLocked();
					if (g_pendingBo3NextGame)
						g_pendingReturnToCss = true;
					else if (g_activeSetup.saltyRunback)
					{
						g_pendingSaltyRunback = true;
						return PoyoBridge::GuestHookAction::Return;
					}
					else
						g_pendingReturnToCss = true;
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookPushCss(PoyoBridge::GuestHookContext&, void*) noexcept
		{
			g_matchCtrlThis.store(0u, std::memory_order_release);
			g_inNativeRuleFlow.store(false, std::memory_order_release);
			ClearNativeRuleMsbtOverrides();
			g_btn08Widget.store(0u, std::memory_order_release);
			bool isOnlineCss = false;
			{
				std::lock_guard lk(g_mtx);
				g_desyncDetectedInGame = false;
				g_desyncCountdownFrames = 0;
				g_panelNothingCtrWidgets.fill(0u);
				g_panelNothingCtrCount = 0u;
				g_panelWinWidgets.fill(0u);
				g_panelWinCount = 0u;
				g_panelLastWins.fill(0xFFFFu);
				isOnlineCss = g_onlineCssSession;
				if (isOnlineCss)
				{
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					g_onCssLive = false;
					g_lastRoomLocalSlot = -1;
					g_roomSlotTransitionFrame = 0;
					g_panelP1McForced = false;
					g_lastCommittedPanel.fill({});
				}
				if (!g_seenCssEnterState)
				{
					g_seenCssEnterState = true;
					g_cssEnteredBootFrame = Rollback::GetBootSwapCount();
					g_pendingBaseCapture = true;
					cemuLog_log(LogType::Force, "[Smash4Online] MeleeLocalSequenceScene::PushCSS (0x02176FAC) at bootFrame={} (this=0x{:08x}) — arming BaseSnapshot capture",
						g_cssEnteredBootFrame, g_seqSceneThis);
				}
			}
			if (isOnlineCss)
				ApplyOnlineCssRulesAndAutoJoin(true);
			if (g_state.load(std::memory_order_relaxed) == State::ReturningToCss)
			{
				// Restore remembered local player CSS selection on return to local CSS.
				int retSlot = 0;
				bool inRoomNow = false;
				{
					std::lock_guard lk(g_mtx);
					inRoomNow = g_inRoomSessionMode;
				}
				if (inRoomNow)
				{
					const auto rm = GetEffectiveRoomSnapshot();
					if (rm.localSlot >= 0 && rm.localSlot < 4)
						retSlot = rm.localSlot;
				}
				const uint32_t sb0 = kVaCssSelectionBlock + static_cast<uint32_t>(retSlot) * kCssSlotStride;
				WriteU8(sb0 + 0x18u + 0x02u, g_rememberedFighterId);
				WriteU8(sb0 + 0x18u + 0x04u, g_rememberedCostumeId);
				WriteU8(sb0 + 0x18u + 0x07u, g_rememberedFighterId);
				WriteU8(sb0 + 0x18u + 0x08u, g_rememberedCostumeId);
				g_pendingLrasAbort.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_loggedLrasFadeAbort.store(false, std::memory_order_release);
				g_abortingToCss.store(false, std::memory_order_release);
				g_battleCtrlThis.store(0u, std::memory_order_release);
				{
					std::lock_guard lk(g_mtx);
					g_lrasHoldFrames = 0;
					g_lrasLastSimFrame = UINT64_MAX;
					g_peerDisconnectedLatched = false;
					g_disconnectCountdownFrames = 0;
					g_abortReturnDeadlineFrame = 0;
					g_onlineCssLock = false;
					g_roomLocalReady = false;
					g_finalizeWinnerSeen = false;
					g_matchEndedSeen = false;
				}
				g_state.store(State::LocalCssIdle, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4Online] Native return complete: PushCSS entered (state -> local_css_idle)");
				if (isOnlineCss)
					UpdateOnlineCssMsbtOverrides();
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookMeleePauseUnpaused(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			const uint32_t meleePause = ctx.gpr[3];
			if (meleePause >= 0x10000000u)
			{
				g_battleCtrlThis.store(meleePause, std::memory_order_release);
				if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire))
				{
					ApplyMeleeAbortFlags(meleePause);
					bool expected = false;
					if (g_loggedUnpausedAbort.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
					{
						cemuLog_log(LogType::Force, "[Smash4Online] MeleePause::State_Unpaused applied abort flags (+0x18C=0,+0x18A=1,+0x18B=1) on 0x{:08x}", meleePause);
					}
				}
			}
			if (g_state.load(std::memory_order_relaxed) == State::LaunchingMatch)
			{
				bool shouldArmNet = false;
				uint32_t unpausedTick = 0;
				{
					std::lock_guard lk(g_mtx);
					if ((g_activeSetup.startNetSession || Rollback::IsReplayPlaybackActive()) && !g_pendingOnSimStartEngage)
					{
						++g_unpausedTickCount;
						unpausedTick = g_unpausedTickCount;
						if (g_unpausedTickCount >= 12u)
						{
							g_pendingOnSimStartEngage = true;
							shouldArmNet = true;
						}
					}
				}
				if (shouldArmNet)
				{
					Smash4Online::ReseedMatchPrngNow();
					cemuLog_log(LogType::Force, "[Smash4Online] Post-load MeleePause::State_Unpaused tick={} (0x{:08x}) at bootFrame={} loopTopDrained={} — arming Frame-0 Network Rollback!",
						unpausedTick, meleePause, Rollback::GetBootSwapCount(), GX2::IsLoopTopDrained() ? 1 : 0);
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		PoyoBridge::GuestHookAction HookPauseUpdatePaused(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (ctx.gpr[3] >= 0x10000000u && g_battleCtrlThis.load(std::memory_order_relaxed) == 0u)
				g_battleCtrlThis.store(ctx.gpr[3], std::memory_order_release);
			if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				std::lock_guard lk(g_mtx);
				if ((g_activeSetup.rankedMode || g_activeSetup.startNetSession) && !g_activeSetup.pauseEnabled)
					return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		MatchSetup BuildSelfTestSetup()
		{
			MatchSetup s{};
			s.stageId = 1;       // Battlefield (UI stage ID 1)
			s.stageForm = 0;     // Normal
			s.bgmId = 0xFF;
			s.stockCount = 2;
			s.timeMinutes = 6;
			s.pauseEnabled = false;
			s.autoSkipResults = true;
			s.saltyRunback = false;
			s.startNetSession = false;
			s.matchSeed = 0x534D345300000001ULL;
			// Slot 0: Mario (CSS ID 4), Alt 0
			s.players[0].active = true;
			s.players[0].isCpu = false;
			s.players[0].fighterId = 4u;
			s.players[0].costumeId = 0;
			s.players[0].padSlot = 0;
			s.players[0].nametag = "P1TEST";
			// Slot 1: Luigi (CSS ID 12), Alt 0
			s.players[1].active = true;
			s.players[1].isCpu = false;
			s.players[1].fighterId = 12u;
			s.players[1].costumeId = 0;
			s.players[1].padSlot = 1;
			s.players[1].nametag = "P2TEST";
			return s;
		}
	} // namespace

	bool IsGameplayRollbackEnabled()
	{
		return g_enabled.load(std::memory_order_relaxed);
	}

	bool IsGameplayRollbackEligible()
	{
		return g_eligible.load(std::memory_order_relaxed);
	}

	State GetState()
	{
		return g_state.load(std::memory_order_acquire);
	}

	const char* StateToString(State s)
	{
		switch (s)
		{
		case State::Disabled:        return "disabled";
		case State::Booting:         return "booting";
		case State::LocalCssIdle:    return "local_css_idle";
		case State::Searching:       return "searching";
		case State::RankedCharPick:  return "ranked_char_pick";
		case State::StageStriking:   return "stage_striking";
		case State::LaunchingMatch:  return "launching_match";
		case State::InMatchRollback: return "in_match_rollback";
		case State::ReturningToCss:  return "returning_to_css";
		}
		return "unknown";
	}

	bool GetDeterministicCalendarTicks(uint64_t& ticksOut) noexcept
	{
		const State st = g_state.load(std::memory_order_acquire);
		if (st != State::LaunchingMatch && st != State::InMatchRollback)
			return false;
		const uint64_t seed = g_activeMatchSeedAtomic.load(std::memory_order_acquire);
		const uint64_t simSecs = Rollback::GetSimFrame() / 60ULL;
		ticksOut = (834840000ULL + (seed % 86400ULL) + simSecs) * 62156250ULL;
		return true;
	}

	std::string GetCurrentSceneName()
	{
		std::lock_guard lk(g_mtx);
		return g_currentScene;
	}

	void ReseedMatchPrngNow()
	{
		uint64_t matchSeed = 0;
		{
			std::lock_guard lk(g_mtx);
			matchSeed = g_activeSetup.matchSeed;
		}
		const uint32_t sHi = static_cast<uint32_t>((matchSeed >> 32) & 0xFFFFFFFFu);
		const uint32_t sLo = static_cast<uint32_t>(matchSeed & 0xFFFFFFFFu);
		WriteBE32(kVaMasterPrng + 0x00u, sHi ? sHi : 0x12345678u);
		WriteBE32(kVaMasterPrng + 0x04u, sLo ? sLo : 0x9ABCDEF0u);
		WriteBE32(kVaMasterPrng + 0x08u, (sHi ^ 0xA5A55A5Au) | 1u);
		WriteBE32(kVaMasterPrng + 0x0Cu, (sLo ^ 0x5A5AA5A5u) | 1u);
		{
			std::lock_guard lk(g_gpTraceMtx);
			g_lastLoggedChkFrame = -1;
			for (auto& e : g_gpTraceRing)
				e.frame = -1;
		}
	}

	uint32_t ComputeGameplayChecksum(int32_t simFrame)
	{
		std::string desc;
		const uint32_t chk = SnapshotGameplayState(desc);
		bool shouldLog = false;
		{
			std::lock_guard lk(g_gpTraceMtx);
			auto& slot = g_gpTraceRing[static_cast<uint32_t>(simFrame) & 63u];
			slot.frame = simFrame;
			slot.checksum = chk;
			slot.desc = desc;
			if ((simFrame == 0 || simFrame == 60 || simFrame == 180 || simFrame == 240 || simFrame == 300) &&
			    simFrame > g_lastLoggedChkFrame)
			{
				g_lastLoggedChkFrame = simFrame;
				shouldLog = true;
			}
		}
		if (shouldLog)
			cemuLog_log(LogType::Force, "[Smash4GameplayChk] simFrame={} chk=0x{:08x} {}", simFrame, chk, desc);
		return chk;
	}

	std::string DescribeGameplayState()
	{
		std::string desc;
		(void)SnapshotGameplayState(desc);
		return desc;
	}

	std::string LookupGameplayChecksumTrace(int32_t simFrame)
	{
		std::lock_guard lk(g_gpTraceMtx);
		const auto& slot = g_gpTraceRing[static_cast<uint32_t>(simFrame) & 63u];
		if (slot.frame != simFrame)
			return "<missing>";
		char hdr[32];
		std::snprintf(hdr, sizeof(hdr), "chk=0x%08x ", slot.checksum);
		return std::string(hdr) + slot.desc;
	}

	uint8_t GetActiveHumanSlotMask()
	{
		return g_activeHumanSlotMask.load(std::memory_order_acquire);
	}

	uint8_t GetGcSlotMask()
	{
		return g_gcSlotMask.load(std::memory_order_acquire);
	}

	bool IsLocalPreferringGcAdapter()
	{
		return static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube;
	}

	void SetLocalInputDelay(int delay)
	{
		Rollback::SetUserInputDelay(std::clamp(delay, 0, 9));
	}

	void SetTestKeyConfig(bool enabled, const std::array<uint8_t, 60>& kc)
	{
		std::lock_guard lk(g_mtx);
		g_testKeyConfigOverride = enabled;
		if (enabled)
		{
			g_testKeyConfig = kc;
			g_hasRememberedKeyConfig = true;
			g_rememberedKeyConfig = kc;
		}
		else
		{
			g_testKeyConfig.fill(0);
		}
	}

	LocalPadSource GetActiveLocalPadSource()
	{
		return static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
	}

	uint32_t GetActiveLocalGcPort()
	{
		return g_activeLocalGcPort.load(std::memory_order_acquire);
	}

	bool ReadLocalCssPick(uint8_t& fighterIdOut, uint8_t& costumeIdOut)
	{
		int localSlot = 0;
		{
			std::lock_guard lk(g_mtx);
			if (g_inRoomSessionMode)
			{
				const auto rm = g_mockRoomActive ? g_mockRoomSnapshot
					: ((BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{});
				if (rm.localSlot >= 0 && rm.localSlot < 4)
					localSlot = rm.localSlot;
			}
		}
		const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
		if (!memory_isAddressRangeAccessible(sb, kCssSlotStride))
			return false;
		// Prefer live CSS selection (+0x18+0x02 / +0x18+0x04); fall back to decided (+0x18+0x07 / +0x18+0x08).
		const uint8_t kind = ReadU8(sb + 0x18u + 0x06u);
		if (kind == 1u)
			return false;
		uint8_t fid = ReadU8(sb + 0x18u + 0x02u);
		uint8_t cid = ReadU8(sb + 0x18u + 0x04u);
		if (fid == 0xFFu)
		{
			fid = ReadU8(sb + 0x18u + 0x07u);
			cid = ReadU8(sb + 0x18u + 0x08u);
		}
		if (fid == 0xFFu)
			return false;
		fighterIdOut = fid;
		costumeIdOut = cid;
		return true;
	}

	void OnTitleLoaded()
	{
		if (!IsGameplayRollbackEnvSet())
			return;
		if (!PoyoBridge::IsEnabled())
		{
			cemuLog_log(LogType::Force, "[Smash4Online] Gameplay-only rollback requires Poyo JIT — staying disabled");
			return;
		}

		const uint64_t titleId = CafeSystem::GetForegroundTitleId();
		const uint32_t updHash = CafeSystem::GetRPXHashUpdated();
		if (titleId != kSmash4UsaTitleId || updHash != kSmash4UsaV304RpxHash)
		{
			cemuLog_log(LogType::Force, "[Smash4Online] Title/RPX mismatch (titleId={:016x} updHash={:08x}) — failing closed to whole-machine rollback",
				titleId, updHash);
			return;
		}

		// Verify every required sig4 before arming a single hook (4xM / Project 4 safety gate).
		size_t verified = 0;
		for (const auto& h : kV304Hooks)
		{
			if (!PoyoBridge::VerifyGuestSig4(h.va, h.sig4))
			{
				cemuLog_log(LogType::Force, "[Smash4Online] sig4 mismatch at 0x{:08x} ({}) — failing closed to whole-machine rollback",
					h.va, h.name);
				if (h.required)
					return;
			}
			else
			{
				++verified;
			}
		}

		// Install hooks (MainLoopSeam and SceneChange use leaf=false because they invoke guest helpers).
		PoyoBridge::RegisterGuestHook(0x033F3868u, &HookMainLoopSeam, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x033B9F18u, &HookSceneChange, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x033BA034u, &HookSceneChange, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02177468u, &HookEnterState, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02176C80u, &HookSeqUpdate, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x0217721Cu, &HookLaunchMelee, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FF69A8u, &HookOnSimStart, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x030B6B74u, &HookSetSlotKeyConfig, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FBC9F8u, &HookUpdateResult, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FBD100u, &HookIsResultFinished, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FBD1E0u, &HookOnExitResult, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x021773A8u, &HookState5ReturnToCss, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02176FACu, &HookPushCss, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FC5A24u, &HookPauseUpdatePaused, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FC5D54u, { 0x9421FFC0u, 0xBF210024u, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FC5D54u, &HookMeleePauseUnpaused, nullptr, true);
		// Layer A/C Phase 4: MatchResult winner finalization, BattleController end & LRAS/abort hooks
		if (PoyoBridge::VerifyGuestSig4(0x02FD5158u, { 0x7C0802A6u, 0x9421FFE8u, 0x93A1000Cu, 0x93C10010u }))
			PoyoBridge::RegisterGuestHook(0x02FD5158u, &HookFinalizeWinner, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FD6420u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FD6420u, &HookOnMatchEnd, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FD53ACu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FD53ACu, &HookCheckMatchEnd, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FC6300u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasStateLrasDone = true;
		if (PoyoBridge::VerifyGuestSig4(0x02FC6374u, { 0x7C0802A6u, 0x9421FFC0u, 0x93C10038u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FC6374u, &HookCheckLras, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FC577Cu, { 0x8803018Cu, 0x2C000000u, 0x4182000Cu, 0x38600000u }))
			PoyoBridge::RegisterGuestHook(0x02FC577Cu, &HookGetQuitState, nullptr, true);
		// Layer C: Runtime MSBT override + Online menu button hooks (verified above)
		if (PoyoBridge::VerifyGuestSig4(0x0337A100u, { 0x7C0802A6u, 0x9421FFE8u, 0xBF810008u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(0x0337A100u, &HookMsbtGetTextByLabel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x036720BCu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x036720BCu, &HookMsbtGetTextByLabel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029ABBE8u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(0x029ABBE8u, &HookMenuDecideSlot, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029ABDF0u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x029ABDF0u, &HookMenuViewUpdate, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x029ABF58u, { 0x9421FFE0u, 0xBFA10014u, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x029ABF58u, &HookMenuSetActive, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x029AD320u, { 0x9421FFE8u, 0xBFA1000Cu, 0x7C0802A6u, 0x9001001Cu }))
		{
			PoyoBridge::RegisterGuestHook(0x029AD320u, &HookMenuBtnSeqUpdate, nullptr, true);
			g_hasMenuBtnSeqUpdate = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x029ABC68u, { 0x81430144u, 0x554C103Au, 0x7D636214u, 0x7D835214u }))
			PoyoBridge::RegisterGuestHook(0x029ABC68u, &HookMenuViewAddButtonEntry, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaLayoutCtrlGetRootHandle, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C9F2378u }))
			g_hasLayoutCtrlGetRootHandle = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcDtor, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasLumenMcDtor = true;
		if (PoyoBridge::VerifyGuestSig4(0x029ACE04u, { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x029ACE04u, &HookMenuButtonOpenView, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02028920u, { 0x7C0802A6u, 0x9421FF58u, 0x93E100A4u, 0x93A1009Cu }))
			PoyoBridge::RegisterGuestHook(0x02028920u, &HookBootSeqEnterState, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02C881D4u, { 0x9421FF40u, 0xBF2100A4u, 0x7C0802A6u, 0x7C7F1B78u }))
		{
			PoyoBridge::RegisterGuestHook(0x02C881D4u, &HookMenuSeqTransition, nullptr, true);
			g_hasMenuSeqTransition = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x029EE0A0u, { 0x3D80102Fu, 0x818C79E0u, 0x880C0001u, 0x2C000000u }))
			PoyoBridge::RegisterGuestHook(0x029EE0A0u, &HookReturnOne, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EE2A4u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x029EE2A4u, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EB78Cu, { 0x3D801034u, 0x818C08F4u, 0x886C0000u, 0x4E800020u }))
			PoyoBridge::RegisterGuestHook(0x029EB78Cu, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EE0E8u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x029EE0E8u, &HookReturnVoid, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029ED8A8u, { 0x3D830001u, 0x800C3794u, 0x68000001u, 0x7C000034u }))
			PoyoBridge::RegisterGuestHook(0x029ED8A8u, &HookReturnOne, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EE23Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x39600001u }))
			PoyoBridge::RegisterGuestHook(0x029EE23Cu, &HookReturnOne, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0223FE40u, { 0x7C0802A6u, 0x9421FFE0u, 0xBF810010u, 0x7C7F1B79u }))
			PoyoBridge::RegisterGuestHook(0x0223FE40u, &HookStageSelectCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0231811Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B79u }))
			PoyoBridge::RegisterGuestHook(0x0231811Cu, &HookFriendListCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0293B030u, { 0x9421FFD0u, 0xBF61001Cu, 0x7C0802A6u, 0x7CBE2B78u }))
			PoyoBridge::RegisterGuestHook(0x0293B030u, &HookIsMenuButtonEnabled, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02946220u, { 0x80C30000u, 0x38600001u, 0x2C060000u, 0x4D820020u }))
			PoyoBridge::RegisterGuestHook(0x02946220u, &HookIsMenuButtonEnabled, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0301C8F4u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }))
			PoyoBridge::RegisterGuestHook(0x0301C8F4u, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0301C96Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x0301C96Cu, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0301CA00u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }))
			PoyoBridge::RegisterGuestHook(0x0301CA00u, &HookReturnZero, nullptr, true);
		// Layer C: Native Online CSS integration hooks
		if (PoyoBridge::VerifyGuestSig4(0x020469A0u, { 0x9421FFC8u, 0xBF410020u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x020469A0u, &HookCssNormalSetupLayout, nullptr, false);
		// Note: 0x02049D14 is a shared 31-vtable CSS event lookup, NOT btn_03 — never hook/block it!
		if (PoyoBridge::VerifyGuestSig4(kVaCssBtn03ClickRules, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
		{
			PoyoBridge::RegisterGuestHook(kVaCssBtn03ClickRules, &HookCssBtn03ClickRules, nullptr, true);
			g_hasCssBtn03ClickRules = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x028AD898u, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D801049u }))
			PoyoBridge::RegisterGuestHook(0x028AD898u, &HookCssBtn02Click, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028AB1B8u, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D801049u }))
			PoyoBridge::RegisterGuestHook(0x028AB1B8u, &HookCssBtn08Click, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02051650u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02051650u, &HookCssBlockOfflineExitReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x020523B8u, { 0x9421F518u, 0x7C0802A6u, 0xBF610AD4u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x020523B8u, &HookCssBlockOfflineExitVoid, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x020532A4u, { 0x9421FFD8u, 0xBF410010u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x020532A4u, &HookCssUpdate, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02051A58u, { 0x7C0802A6u, 0x9421FFB8u, 0x93C10040u, 0x93A1003Cu }))
			PoyoBridge::RegisterGuestHook(0x02051A58u, &HookCssOnReadyBannerPressed, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0290CD88u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x0290CD88u, &HookCssIsReadyToFight, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02049BC0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }))
			PoyoBridge::RegisterGuestHook(0x02049BC0u, &HookCssSetReadyBanner, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028954F4u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x028954F4u, &HookLumenSetTextUtf16, nullptr, true);
		// Layer C Phase 2: Native 4-Panel Room CSS panel click, nametag & team color hooks
		if (PoyoBridge::VerifyGuestSig4(0x028BB95Cu, { 0x9421FF48u, 0xBEE10094u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BB95Cu, &HookCssPanelNameClick, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BCD28u, { 0x7C0802A6u, 0x9421FF68u, 0x93E10094u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BCD28u, &HookCssTeamFlagClick, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B191Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFC8u, 0x88630018u }))
			PoyoBridge::RegisterGuestHook(0x028B191Cu, &HookCssFace2CollideClick, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8A08u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }))
			PoyoBridge::RegisterGuestHook(0x028B8A08u, &HookCssPanelWidgetDispatch, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0290BB6Cu, { 0x9421FF78u, 0xBF21006Cu, 0x7C0802A6u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x0290BB6Cu, &HookCssRegisterSlotNametag, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BB4E4u, { 0x9421FF50u, 0xBF61009Cu, 0x7C0802A6u, 0x7CBE2B78u }))
			PoyoBridge::RegisterGuestHook(0x028BB4E4u, &HookCssPanelNameRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0309A41Cu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93C10010u }))
			PoyoBridge::RegisterGuestHook(0x0309A41Cu, &HookCssLumenSetTextByLabel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BCE7Cu, { 0x9421FF88u, 0xBF610064u, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BCE7Cu, &HookCssTeamFlagUpdate, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8E98u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028B8E98u, &HookCssPanelFrameUpdateTeam, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8C64u, { 0x9421FF28u, 0xBF2100BCu, 0x7C0802A6u, 0x7C9F2378u }))
			PoyoBridge::RegisterGuestHook(0x028B8C64u, &HookCssPanelFrameBuildLabel, nullptr, true);
		// Layer C Phase 3: Native StageSelectScene stage striking & counterpicking hooks
		if (PoyoBridge::VerifyGuestSig4(0x02176C04u, { 0x7C0802A6u, 0x90010004u, 0x9421FFC8u, 0x38610008u }))
			g_hasBuildMatchFromCss = true;
		if (PoyoBridge::VerifyGuestSig4(kVaStateMachineRequestState, { 0x80030040u, 0x540C103Au, 0x7C8C192Eu, 0x4BFFFFE8u }))
			g_hasStateStackReplaceTop = true;
		if (PoyoBridge::VerifyGuestSig4(0x02176FF0u, { 0x9421FF88u, 0x7C0802A6u, 0xBF410060u, 0x9001007Cu }))
		{
			PoyoBridge::RegisterGuestHook(0x02176FF0u, &HookEnterState2, nullptr, true);
			g_hasEnterState2 = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x0301B858u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x9001001Cu }))
			PoyoBridge::RegisterGuestHook(0x0301B858u, &HookShouldEnterStageSelect, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02246218u, { 0x9421FFE0u, 0xBF810010u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02246218u, &HookStageSelectUpdate, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02245B18u, { 0x9421FF30u, 0xBE210084u, 0xDBE100C0u, 0x13FFFCA0u }))
			PoyoBridge::RegisterGuestHook(0x02245B18u, &HookStageSelectDecideStage, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02245840u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7CBF2B78u }))
			PoyoBridge::RegisterGuestHook(0x02245840u, &HookStageSelectCanSelect, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02244A44u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02244A44u, &HookStageSelectBlockCancel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02244CE0u, { 0x9421FD78u, 0xBFA1027Cu, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02244CE0u, &HookStageSelectBlockCancel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x030A9354u, { 0x280400C7u, 0x81430000u, 0x3920FFFFu, 0x40810040u }))
			PoyoBridge::RegisterGuestHook(0x030A9354u, &HookStageParamGetMaxPlayers, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0298D068u, { 0x9421FCE8u, 0xBDC102D0u, 0x7D1C4378u, 0x7CFB3B78u }))
			PoyoBridge::RegisterGuestHook(0x0298D068u, &HookStageIconGridSetup, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02896360u, { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFFACu }))
			PoyoBridge::RegisterGuestHook(0x02896360u, &HookLumenSetTextByLabelBySlot, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaLumenSetTextUtf16BySlot, { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFF98u }))
		{
			PoyoBridge::RegisterGuestHook(kVaLumenSetTextUtf16BySlot, &HookLumenSetTextUtf16BySlot, nullptr, true);
			g_hasLumenSetTextUtf16BySlot = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x028961FCu, { 0x9421F7E0u, 0xBF61080Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028961FCu, &HookLumenSetTextByLabelFmtBySlot, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaCommitSlotEntry, { 0x9421F5F0u, 0x7C0802A6u, 0xBF0109F0u, 0x7C7E1B79u }))
			g_hasCommitSlotEntry = true;
		// Keep 0x029098C4/0x02909BB4 unhooked (1:1 entry[slot].field9 == slot == visual panel);
		// hook only 0x0290953C + 0x0204CC08 + 0x0204CD6C so local cursor 0 drives entry[localRoomSlot] & coin[localRoomSlot]!
		if (PoyoBridge::VerifyGuestSig4(0x0290953Cu, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x0290953Cu, &HookCursorIdxToSlot, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0204CC08u, { 0x9421FF50u, 0x7C0802A6u, 0xBF410098u, 0x7C9E2378u }))
			PoyoBridge::RegisterGuestHook(0x0204CC08u, &HookCssOnClickFighter, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0204CD6Cu, { 0x7C0802A6u, 0x9421FF90u, 0x93C10068u, 0x93E1006Cu }))
			PoyoBridge::RegisterGuestHook(0x0204CD6Cu, &HookCssUnselectFighter, nullptr, true);
		// Native Smash 4 Rules, Stage Switch & Item Switch (RuleSequenceScene)
		if (PoyoBridge::VerifyGuestSig4(0x021F70C8u, { 0x7C0802A6u, 0x9421FF58u, 0x93810098u, 0x93A1009Cu }))
			PoyoBridge::RegisterGuestHook(0x021F70C8u, &HookRuleViewSetupLayout, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F4A14u, { 0x28050001u, 0x41800010u, 0x41820098u, 0x38600000u }))
			PoyoBridge::RegisterGuestHook(0x021F4A14u, &HookRuleViewIsRowEditable, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F7728u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F7728u, &HookRuleGuestNoWrite, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FA928u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x021FA928u, &HookRuleViewExitScene, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F48FCu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x38A00002u }))
			PoyoBridge::RegisterGuestHook(0x021F48FCu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8348u, { 0x9421FF98u, 0xBF610034u, 0x7C0802A6u, 0xDBC10048u }))
			PoyoBridge::RegisterGuestHook(0x021F8348u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F879Cu, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F879Cu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F88A8u, { 0x9421FFA0u, 0xBF410028u, 0x7C0802A6u, 0xDBE10050u }))
			PoyoBridge::RegisterGuestHook(0x021F88A8u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8B8Cu, { 0x7C0802A6u, 0x9421FFA0u, 0xDBC10040u, 0x13DEF4A0u }))
			PoyoBridge::RegisterGuestHook(0x021F8B8Cu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8F10u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }))
			PoyoBridge::RegisterGuestHook(0x021F8F10u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8FD8u, { 0x7C0802A6u, 0x9421FF60u, 0xDBE10090u, 0x13FFFCA0u }))
			PoyoBridge::RegisterGuestHook(0x021F8FD8u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F9990u, { 0x7C0802A6u, 0x9421FFB0u, 0xDBE10040u, 0x13FFFCA0u }))
			PoyoBridge::RegisterGuestHook(0x021F9990u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FF994u, { 0x9421FF48u, 0x7C0802A6u, 0xBFA100ACu, 0x900100BCu }))
			PoyoBridge::RegisterGuestHook(0x021FF994u, &HookRuleStageSwitchSetupLayout, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x022005D4u, { 0x9421FFA8u, 0x7C0802A6u, 0xBFC10050u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x022005D4u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FFE8Cu, { 0x9421FFB0u, 0xBE010010u, 0x7C0802A6u, 0x7C771B78u }))
			PoyoBridge::RegisterGuestHook(0x021FFE8Cu, &HookRuleGuestNoWrite, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FFDB4u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x021FFDB4u, &HookRuleStageSwitchExit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2944u, { 0x9421FEB0u, 0xBEC10128u, 0x7C0802A6u, 0x90010154u }))
			PoyoBridge::RegisterGuestHook(0x021F2944u, &HookRuleItemSwitchSetupLayout, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F35CCu, { 0x9421FFA8u, 0x7C0802A6u, 0xBFC10050u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F35CCu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2828u, { 0x9421FEB0u, 0x7C0802A6u, 0xBFA10144u, 0x7C9E2378u }))
			PoyoBridge::RegisterGuestHook(0x021F2828u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2F74u, { 0x9421FFD0u, 0xBF210014u, 0x7C0802A6u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F2F74u, &HookRuleGuestNoWrite, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2E8Cu, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F2E8Cu, &HookRuleItemSwitchExit, nullptr, true);
		// Native PopupManager (ui/lumen/popup2)
		g_hasNativePopup =
			PoyoBridge::VerifyGuestSig4(kVaPopupParamCtor, { 0x7C0802A6u, 0x9421FFE8u, 0xBFA1000Cu, 0x7C7F1B79u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerOpen, { 0x9421FE78u, 0xBDE10134u, 0xDBE10178u, 0x13FFFCA0u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerShow, { 0x39800001u, 0x91830AE0u, 0x4E800020u, 0x80630AD8u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerGetResult, { 0x80630AD8u, 0x4E800020u, 0x80630AD4u, 0x4E800020u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerClose, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x7C6A1B78u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerIsBusy, { 0x81630AE0u, 0x396BFFFEu, 0x280B0001u, 0x39800001u }) &&
			PoyoBridge::VerifyGuestSig4(kVaFixedStrDtor, { 0x2C030000u, 0x4D820020u, 0x548007FFu, 0x4D820020u });
		// Native CSS Lumen polish (btn_08 wrench, panel nothing/ctr, win counter)
		if (PoyoBridge::VerifyGuestSig4(0x028AB270u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }))
			PoyoBridge::RegisterGuestHook(0x028AB270u, &HookBtn08CustomWidgetRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BAF80u, { 0x9421FFD8u, 0x7C0802A6u, 0xBF610014u, 0x7C7E1B79u }))
			PoyoBridge::RegisterGuestHook(0x028BAF80u, &HookPanelNothingCtrCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BC764u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BC764u, &HookPanelNothingSetVisible, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028BC824u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BC824u, &HookPanelCtrRefresh, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028B83F8u, { 0x7C0802A6u, 0x9421FFE0u, 0x93C10018u, 0x93E1001Cu }))
			PoyoBridge::RegisterGuestHook(0x028B83F8u, &HookPanelWinCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8508u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93A1000Cu }))
			PoyoBridge::RegisterGuestHook(0x028B8508u, &HookPanelWinRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B7430u, { 0x9421FE60u, 0xBEE1017Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028B7430u, &HookPanelNametagRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B204Cu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }))
			PoyoBridge::RegisterGuestHook(0x028B204Cu, &HookCpuDialRefresh, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028B20E4u, { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x7C9F2378u }))
			PoyoBridge::RegisterGuestHook(0x028B20E4u, &HookCpuDialHitTest, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcCopyHandle, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasLumenMcCopyHandle = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcSetVisible, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			g_hasLumenMcSetVisible = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenGetRoot, { 0x7C0802A6u, 0x9421FFF0u, 0x7C6C1B78u, 0x93E1000Cu }))
			g_hasLumenGetRoot = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenWrapRoot, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93C10010u }))
			g_hasLumenWrapRoot = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenReleaseRawRoot, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasLumenReleaseRawRoot = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcGetChildByPath, { 0x7C0802A6u, 0x9421FF78u, 0xBFA1007Cu, 0x7C7F1B78u }))
			g_hasLumenMcGetChildByPath = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLayoutGetMovieClip, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }))
			g_hasLayoutGetMovieClip = true;
		if (PoyoBridge::VerifyGuestSig4(kVaUiSfxPlay, { 0x80630000u, 0x4BFFFD84u, 0x9421FF70u, 0x7C0802A6u }))
			g_hasUiSfxPlay = true;
		if (PoyoBridge::VerifyGuestSig4(kVaUiSfxRelease, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasUiSfxRelease = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcGetChild, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x7C9F2378u }))
			g_hasLumenMcGetChild = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcSetLabel, { 0x7C0802A6u, 0x9421FFE8u, 0x93810008u, 0x7C9C2378u }))
			g_hasLumenMcSetLabel = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcGotoAndStop, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			g_hasLumenMcGotoAndStop = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcReleaseHandle, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasLumenMcReleaseHandle = true;
		if (PoyoBridge::VerifyGuestSig4(kVaGetGameState, { 0x9421FFE0u, 0xBF410008u, 0x7C0802A6u, 0x90010024u }))
			g_hasGetGameState = true;
		if (PoyoBridge::VerifyGuestSig4(kVaResolveAppState, { 0x7C0802A6u, 0x9421FFE8u, 0xBFA1000Cu, 0x9001001Cu }))
			g_hasResolveAppState = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSetTeamRules, { 0x7C0802A6u, 0x9421FB58u, 0xBFA1049Cu, 0x7C7E1B78u }))
			g_hasSetTeamRules = true;

		if (PoyoBridge::VerifyGuestSig4(0x033FD92Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasSceneReqSetName = true;
		if (PoyoBridge::VerifyGuestSig4(kVaMenuTearDown, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			g_hasMenuTearDown = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSceneManagerPopScene, { 0x81830044u, 0x880C0051u, 0x2C000000u, 0x4C820020u }))
			g_hasPopScene = true;

		if (const char* lm = std::getenv("CEMU_SMASH4_LOG_MSBT"); lm && lm[0] && lm[0] != '0')
			g_logMsbtLabels = true;

		g_selfTest.enabled = IsSelfTestEnvSet();
		bool bootToOnline = true;
		if (const char* bto = std::getenv("CEMU_SMASH4_BOOT_TO_ONLINE"); bto && bto[0] == '0' && bto[1] == '\0')
			bootToOnline = false;
		g_bootToOnlinePending.store(bootToOnline, std::memory_order_release);
		g_bootToOnlineWantWifiView.store(false, std::memory_order_release);
		g_activeMenuViewId.store(-1, std::memory_order_release);
		g_activeMenuViewVtbl.store(0u, std::memory_order_release);
		g_wifiHiddenBtnMask.store(0u, std::memory_order_release);
		g_eligible.store(true, std::memory_order_release);
		g_enabled.store(true, std::memory_order_release);
		g_state.store(State::Booting, std::memory_order_release);
		EnsureBrawlOnlineCoreInit();
		SeedDefaultBrawlOnlineMsbtOverrides();

		cemuLog_log(LogType::Force, "[Smash4Online] Armed Gameplay-Only Rollback for Smash 4 USA v304 ({}/{} sig4 hooks verified, brawl_online_core={}, selfTest={})",
			verified, std::size(kV304Hooks), BrawlOnlineCore::IsAvailable() ? "linked" : "stub",
			g_selfTest.enabled ? 1 : 0);
	}

	bool RequestMatchLaunch(const MatchSetup& setup)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !Rollback::HasBaseSnapshot())
			return false;
		MatchSetup resolved = setup;
		ResolveColorClashes(resolved);
		std::lock_guard lk(g_mtx);
		g_queuedSetup = std::move(resolved);
		g_activeMatchSeedAtomic.store(g_queuedSetup.matchSeed, std::memory_order_release);
		g_pendingLaunch = true;
		return true;
	}

	void RequestReturnToCss()
	{
		CloseS4ssSocket();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			g_abortingToCss.store(true, std::memory_order_release);
			g_loggedUnpausedAbort.store(false, std::memory_order_release);
			g_loggedLrasFadeAbort.store(false, std::memory_order_release);
			g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
			const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
			if (bc >= 0x10000000u)
				ApplyMeleeAbortFlags(bc);
		}
		std::lock_guard lk(g_mtx);
		g_pendingReturnToCss = true;
		g_abortReturnDeadlineFrame = Rollback::GetBootSwapCount() + 300;
	}

	bool StartMatchmaking(BrawlOnlineCore::SearchMode mode, const std::string& connectCode)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		{
			std::lock_guard lk(g_mtx);
			g_activeSearchMode = mode;
			g_activeConnectCode = connectCode;
			g_searchStartedAt = std::chrono::steady_clock::now();
			g_onlineCssSession = true;
			g_onlineCssLock = true;
			g_onlineCssTransientError.clear();
		}
		if (!BrawlOnlineCore::StartSearch(mode, connectCode))
		{
			std::lock_guard lk(g_mtx);
			g_onlineCssLock = false;
			SetTransientCssErrorLocked("Could not start matchmaking (sign in via launcher)");
			return false;
		}
		g_state.store(State::Searching, std::memory_order_release);
		UpdateOnlineCssMsbtOverrides();
		return true;
	}

	void CancelMatchmaking()
	{
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::CancelSearch();
		{
			std::lock_guard lk(g_mtx);
			g_onlineCssLock = false;
			g_onlineCssTransientError.clear();
		}
		if (g_state.load(std::memory_order_acquire) == State::Searching)
			g_state.store(Rollback::HasBaseSnapshot() ? State::LocalCssIdle : State::Booting, std::memory_order_release);
		UpdateOnlineCssMsbtOverrides();
	}

	const std::vector<StageCatalogEntry>& GetStageCatalog()
	{
		static const std::vector<StageCatalogEntry> kCatalog = {
			// Default Starters (5)
			{ 1,  "BF",       "Battlefield",          true,  false },
			{ 2,  "FD",       "Final Destination",    true,  false },
			{ 20, "Lylat",    "Lylat Cruise",         true,  false },
			{ 29, "T&C",      "Town and City",        true,  false },
			{ 30, "SV",       "Smashville",           true,  false },
			// Default Counterpicks (2)
			{ 39, "DuckHunt", "Duck Hunt",            false, true  },
			{ 48, "DL64",     "Dream Land 64",        false, true  },
			// Additional toggleable (14)
			{ 46, "Umbra",    "Umbra Clock Tower",    false, false },
			{ 23, "Halberd",  "Halberd",              false, false },
			{ 5,  "Delfino",  "Delfino Plaza",        false, false },
			{ 26, "CastleSg", "Castle Siege",         false, false },
			{ 11, "Kongo64",  "Kongo Jungle 64",      false, false },
			{ 41, "Miiverse", "Miiverse",             false, false },
			{ 19, "YoshiIsl", "Yoshi's Island",       false, false },
			{ 12, "Skyloft",  "Skyloft",              false, false },
			{ 34, "Wuhu",     "Wuhu Island",          false, false },
			{ 21, "Kalos",    "Kalos Pokemon League", false, false },
			{ 24, "Stadium2", "Pokemon Stadium 2",    false, false },
			{ 3,  "MarioGal", "Mario Galaxy",         false, false },
			{ 8,  "LuigiMan", "Luigi's Mansion",      false, false },
			{ 6,  "MarioCir", "Mario Circuit",        false, false },
		};
		return kCatalog;
	}

	OverlayHudState GetOverlayHudState()
	{
		OverlayHudState out{};
		if (!g_enabled.load(std::memory_order_relaxed))
			return out;
		out.active = true;
		out.state = g_state.load(std::memory_order_acquire);

		const auto netHud = (out.state == State::InMatchRollback) ? Rollback::GetNetHudMetrics() : Rollback::NetHudMetrics{};
		const auto now = std::chrono::steady_clock::now();
		BrawlOnlineCore::SearchMode sm = BrawlOnlineCore::SearchMode::Unranked;
		std::string code;
		std::chrono::steady_clock::time_point searchStart{};
		std::string transientErr;
		{
			std::lock_guard lk(g_mtx);
			sm = g_activeSearchMode;
			code = g_activeConnectCode;
			searchStart = g_searchStartedAt;
			out.searchMode = sm;
			out.onlineCssSession = g_onlineCssSession;
			out.onOnlineCss = g_onlineCssSession && g_onCssLive &&
				!g_inNativeRuleFlow.load(std::memory_order_acquire) &&
				(out.state != State::LaunchingMatch && out.state != State::InMatchRollback && out.state != State::StageStriking);
			out.inRoomMode = g_inRoomSessionMode;
			out.cssLocked = g_onlineCssLock || (out.state == State::Searching) || g_roomLocalReady;
			out.localCoinPlaced = g_localCoinPlaced;
			out.localFighterId = g_localLiveFighterId;
			out.localCostumeId = g_localLiveCostumeId;
			out.targetCode = code;
			out.codePrompt = g_codePrompt;
			out.codePromptError = g_codePromptError;
			out.roomLocalReady = g_roomLocalReady;
			out.roomBarFocused = g_roomBarFocused;
			out.roomBarFocusIdx = g_roomBarFocusIdx;
			if (g_directKickHoldSlot >= 0)
			{
				out.roomKickHoldSlot = g_directKickHoldSlot;
				out.roomKickHoldProgress = std::min(1.0f, static_cast<float>(g_directKickHoldFrames) / 48.0f);
			}
			else
			{
				out.roomKickHoldSlot = g_roomKickHoldSlot;
				out.roomKickHoldProgress = (g_roomKickHoldSlot >= 0) ? std::min(1.0f, static_cast<float>(g_roomKickHoldFrames) / 48.0f) : 0.0f;
			}
			out.roomRules = g_roomRules;
			out.roomRulesTab = g_roomRulesTab;
			out.roomStageSwitchCursor = g_roomStageSwitchCursor;
			if (!g_roomRulesToast.empty() && now < g_roomRulesToastUntil)
				out.roomRulesToast = g_roomRulesToast;
			out.availableRulesets = g_availableRulesets;
			out.selectedRulesetIdx = g_selectedRulesetIdx;
			out.localInputDelay = Rollback::GetEffectiveInputDelay();
			out.withFriendsCursor = g_withFriendsCursor;
			out.roomRulesCursor = g_roomRulesCursor;
			out.pingPopupCursor = g_pingPopupCursor;
			out.pingCheckMySubmitted = (g_pingCheckActive && g_pingCheckMyAnswer != 0u);
			out.pingCheckWaitingPeer = (g_pingCheckActive && g_pingCheckMyAnswer == 1u && g_pingCheckPeerAnswer == 0u);
			out.keypadText = g_keypadText;
			out.keypadGhostSuffix = g_keypadGhostSuffix;
			out.keypadSuggestionFull = g_keypadSuggestionFull;
			out.keypadCursorRow = g_keypadRow;
			out.keypadCursorCol = g_keypadCol;
			out.recentCodes = g_recentCodes;
			out.recentCodeIdx = g_recentCodeIdx;
			if (g_onlineMenuBlockedNotice && now < g_onlineMenuBannerUntil)
			{
				out.onlineMenuBlockedNotice = true;
				out.onlineMenuBannerText = g_onlineMenuBannerText;
			}
			if (out.roomBarFocused)
			{
				static constexpr const char* kBarTips[4] = {
					"Room Rules & Set Format",
					"Cycle Teams Mode (Host)",
					"Cycle Room Visibility (Host)",
					"Toggle Sit Out / Play",
				};
				if (out.roomBarFocusIdx >= 0 && out.roomBarFocusIdx < 4)
					out.roomBarHoverTooltip = kBarTips[out.roomBarFocusIdx];
				else if (out.roomBarFocusIdx >= 4 && out.roomBarFocusIdx < 8)
					out.roomBarHoverTooltip = "P" + std::to_string(out.roomBarFocusIdx - 3) + ": Hold A to Kick / Click to Toggle";
			}
			out.inMatchNet = (out.state == State::InMatchRollback && g_activeSetup.startNetSession);
			out.setGameNumber = std::max<uint32_t>(1u, g_activeGameNumber);
			out.setWinsP1 = g_setWins[0];
			out.setWinsP2 = g_setWins[1];
			out.peerDisconnected = g_peerDisconnectedLatched || netHud.peerDisconnected;
			out.disconnectCountdownFrames = g_disconnectCountdownFrames;
			out.inTwosPartyMode = g_inTwosPartyMode;
			out.directPeerConnected = g_directPeerConnected;
			out.pingCheckRttMs = g_pingCheckMeasuredMs;
			if (g_pingCheckActive)
			{
				const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - g_pingCheckOpenedAt).count();
				out.pingCheckSecondsLeft = static_cast<int>(std::clamp<long long>(15 - elapsed, 0, 15));
			}
			out.charPickActive = g_charPickActive;
			out.charPickMyLocked = g_charPickMyLocked;
			out.charPickPeerLocked = g_charPickPeerLocked;
			if (g_charPickActive)
			{
				const int mySlot = g_charPickHandover.localSlot;
				out.charPickTurnSlot = (g_charPickWinnerSlot < 0) ? mySlot
					: ((g_charPickPeerFighter == 0xFFu) ? g_charPickWinnerSlot : mySlot);
				const auto rem = std::chrono::duration_cast<std::chrono::seconds>(g_charPickDeadline - now).count();
				out.charPickSeconds = static_cast<int>(std::clamp<long long>(rem, 0, 45));
				if (g_charPickPeerFighter != 0xFFu)
					out.charPickWinnerFighter = Smash4FighterName(g_charPickPeerFighter);
			}
			out.desyncDetectedInGame = g_desyncDetectedInGame;
			out.desyncRecoveryCount = g_desyncRecoveryCount;
			out.desyncCountdownFrames = g_desyncCountdownFrames;
			out.pauseQuitHintFrames = g_pauseQuitHintFrames.load(std::memory_order_acquire);
			out.localPadIsGc = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube);
			if (!g_quickChatBanner.empty() && now < g_quickChatUntil)
				out.quickChatBanner = g_quickChatBanner;
			if (!g_onlineCssTransientError.empty() && now < g_onlineCssErrorUntil)
				transientErr = g_onlineCssTransientError;
		}
		if (out.inMatchNet)
		{
			if (!netHud.remoteName.empty())
				out.opponentName = netHud.remoteName;
			if (!netHud.remoteCode.empty())
				out.opponentCode = netHud.remoteCode;
			out.opponentPingMs = netHud.avgPingMs;
			out.rollbackDepth = static_cast<int>(netHud.maxRollbackDepth);
			out.inputDelay = netHud.inputDelay;
		}

		if (out.codePrompt == CodePromptKind::WithFriendsMenu)
		{
			out.codePromptTitle = "BrawlOnline - With Friends";
			out.codePromptHint = "Choose Direct 1v1, Create Room, or Join Room (2-4P Rollback)";
		}
		else if (out.codePrompt == CodePromptKind::DirectConnectCode)
		{
			out.codePromptTitle = "DIRECT 1V1 - CONNECT CODE";
			out.codePromptHint = "Enter opponent connect code (e.g. ABCD#123)";
		}
		else if (out.codePrompt == CodePromptKind::JoinRoomCode)
		{
			out.codePromptTitle = "JOIN ROOM - 4-LETTER CODE";
			out.codePromptHint = "Enter 4-letter room code (no vowels or Y, e.g. KFQB)";
		}
		else if (out.codePrompt == CodePromptKind::RoomRulesModal)
		{
			out.codePromptTitle = "ROOM RULES & SET FORMAT";
			out.codePromptHint = "Configure set format, stage choice, stocks & timer";
		}
		else if (out.codePrompt == CodePromptKind::RankedPingPopup)
		{
			out.codePromptTitle = "HIGH PING WARNING";
			out.codePromptHint = "Connection ping is high. Play anyway or cancel without penalty?";
		}
		else if (out.codePrompt == CodePromptKind::RulesetCode)
		{
			out.codePromptTitle = "RULESET CODE";
			out.codePromptHint = "Enter 6-letter ruleset code (consonants only)";
		}

		BrawlOnlineCore::SearchStatus st{};
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			out.loggedIn = acc.loggedIn;
			out.accountName = acc.displayName;
			out.connectCode = acc.connectCode;
			out.rankedRating = acc.rankedRating;
			out.showRank = acc.showRank;
			const auto rk = BrawlOnlineCore::GetRankedRankInfo();
			out.rankedSetsPlayed = rk.setsPlayed;
			out.rankedRatingReady = (rk.state == 2u);
			if (rk.state == 2u)
			{
				if (rk.rating > 0.0f)
					out.rankedRating = rk.rating;
				out.hasRankedRatingChange = rk.hasChange;
				out.rankedRatingChange = rk.change;
			}
			if (acc.loggedIn)
			{
				out.accountTag = acc.displayName;
				if (!acc.connectCode.empty())
					out.accountTag += " (" + acc.connectCode + ")";
				if (acc.rankedRating > 0.0f)
					out.accountTag += "  " + std::to_string(static_cast<int>(acc.rankedRating + 0.5f)) + " Elo";
			}
			else
			{
				out.accountTag = "BrawlOnline (Sign in via launcher)";
			}

			st = BrawlOnlineCore::GetSearchStatus();
			if (!st.errorMessage.empty())
				out.errorLine = st.errorMessage;
			if (st.match.has_value())
			{
				for (const auto& p : st.match->players)
				{
					if (!p.isLocal)
					{
						out.opponentName = p.displayName;
						out.opponentCode = p.connectCode;
						break;
					}
				}
			}

			// Milestone 3: Room summary (matches docs/design/rooms.md — hides code when Invite-only)
			const auto room = GetEffectiveRoomSnapshot();
			out.roomSnapshot = room;
			if (room.inRoom || room.joining)
			{
				int occ = 0, rdy = 0, openCnt = 0;
				for (const auto& sl : room.slots)
				{
					if (sl.open) ++openCnt;
					if (sl.occupied) { ++occ; if (sl.ready) ++rdy; }
				}
				if (room.inRoom)
				{
					const std::string codeStr = (!room.inviteOnly && !room.code.empty()) ? (" " + room.code) : " (Invite Only)";
					out.roomSummary = "Room" + codeStr + " [" + std::to_string(occ) + "/" + std::to_string(std::max(openCnt, 2)) + ", " + std::to_string(rdy) + " ready]";
					if (!room.statusText.empty())
						out.roomSummary += " — " + room.statusText;
				}
				else
				{
					out.roomSummary = room.statusText.empty() ? "Connecting to room..." : room.statusText;
				}
				if (room.error && !room.statusText.empty())
					out.errorLine = room.statusText;
			}

			// Milestone 3: Stage Striking & Counterpicking line
			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			if (ss.active)
			{
				std::string line = !ss.text.empty() ? ss.text : (ss.myTurn ? "Your turn" : "Opponent's turn");
				if (ss.seconds > 0)
					line += " (" + std::to_string(ss.seconds) + "s)";
				if (!ss.selectable.empty())
				{
					line += " [";
					for (size_t i = 0; i < ss.selectable.size(); ++i)
					{
						if (i > 0) line += ", ";
						line += Smash4StageShortName(ss.selectable[i]);
					}
					line += "]";
				}
				out.stageStrikeLine = std::move(line);
				std::lock_guard lk(g_mtx);
				for (int s = 0; s < 4; ++s)
				{
					const auto& ps = g_activeSetup.players[s];
					if (!ps.active)
						continue;
					out.sssSlotActive[s] = true;
					out.sssPlayerNames[s] = !ps.nametag.empty() ? ps.nametag : ("P" + std::to_string(s + 1));
					out.sssFighterNames[s] = (ps.fighterId != 0xFFu) ? Smash4FighterName(ps.fighterId) : "Random";
				}
				if (!ss.dsrLocked.empty())
				{
					std::string dsr;
					for (size_t i = 0; i < ss.dsrLocked.size(); ++i)
					{
						if (i > 0) dsr += ", ";
						dsr += Smash4StageShortName(ss.dsrLocked[i]);
					}
					out.sssDsrLockedText = "DSR Locked: " + dsr;
				}
				out.sssDsrLockedStages = ss.dsrLocked;
				out.sssStruckStages = ss.struck;
				out.sssRemoteHoverStageId = -1;
				out.sssRemoteHoverSlot = -1;
				std::string hov;
				const int mySssSlot = g_hasActiveHandover ? g_activeHandover.localSlot : -1;
				for (int s = 0; s < 4; ++s)
				{
					if (!g_s4ssRemoteHover[s].valid || g_s4ssRemoteHover[s].stageId == 0xFFu)
						continue;
					if (out.sssRemoteHoverStageId < 0 && s != mySssSlot)
					{
						out.sssRemoteHoverStageId = static_cast<int>(g_s4ssRemoteHover[s].stageId);
						out.sssRemoteHoverSlot = s;
					}
					if (!hov.empty()) hov += "  |  ";
					hov += "P" + std::to_string(s + 1) + ": " + Smash4StageShortName(g_s4ssRemoteHover[s].stageId) +
						(g_s4ssRemoteHover[s].isOmega ? " [Ω]" : "");
				}
				if (out.sssRemoteHoverStageId < 0)
				{
					for (int s = 0; s < 4; ++s)
					{
						if (g_s4ssRemoteHover[s].valid && g_s4ssRemoteHover[s].stageId != 0xFFu)
						{
							out.sssRemoteHoverStageId = static_cast<int>(g_s4ssRemoteHover[s].stageId);
							out.sssRemoteHoverSlot = s;
							break;
						}
					}
				}
				out.sssRemoteHoverText = std::move(hov);
				out.sssLegendText = ss.myTurn
					? (ss.isStriking ? "A: Strike Starter" : (ss.type == BrawlOnlineCore::StageStepType::Ban ? "A: Ban Stage" : "A: Pick Stage"))
					: "Waiting for opponent...";
				if (ss.alternateStages)
					out.sssLegendText += "  |  X: Omega";
			}

			// Milestone 3: QuickChat wheel state & recent chat feed
			std::string sentQc;
			const auto qc = BrawlOnlineCore::QuickChatTick(sentQc);
			out.quickChatSinceMs = qc.sinceMs;
			out.quickChatLastPressMs = qc.lastPressMs;
			out.quickChatNowMs = qc.nowMs;
			out.quickChatOpenMs = qc.openMs;
			out.quickChatPortSlot = static_cast<uint8_t>(std::clamp(out.roomSnapshot.inRoom ? out.roomSnapshot.localSlot : 0, 0, 3));
			out.quickChatErrorNotice = qc.errorNotice;
			if (qc.open && qc.group >= 0 && qc.group < 4 && qc.messages.size() >= 16)
			{
				out.quickChatOpen = true;
				out.quickChatGroup = qc.group;
				for (int i = 0; i < 4; ++i)
					out.quickChatGroupPhrases[i] = qc.messages[static_cast<size_t>(qc.group) * 4 + i];
			}
			{
				bool chatChangedDummy = false;
				const auto cv = BrawlOnlineCore::ChatGetView(0, chatChangedDummy);
				out.recentChatLines = cv.recentLines;
			}

			// Milestone 3: Spectate / RoomWatch status
			const auto sp = BrawlOnlineCore::GetSpectateStatus();
			if (!sp.summary.empty())
				out.spectateLine = sp.summary;
		}
		else
		{
			out.accountTag = "BrawlOnline Rollback";
		}

		if (out.errorLine.empty() && !transientErr.empty())
			out.errorLine = transientErr;

		if (out.inRoomMode)
		{
			out.modeLabel = "ROOM";
		}
		else
		{
			switch (sm)
			{
			case BrawlOnlineCore::SearchMode::Ranked:   out.modeLabel = "RANKED 1V1"; break;
			case BrawlOnlineCore::SearchMode::Unranked: out.modeLabel = "UNRANKED 1V1"; break;
			case BrawlOnlineCore::SearchMode::Direct:   out.modeLabel = "DIRECT 1V1"; break;
			case BrawlOnlineCore::SearchMode::Teams:    out.modeLabel = "ROOM"; break;
			default:                                    out.modeLabel = "ONLINE"; break;
			}
		}

		// Exact BrawlOnline unified status line strings (docs/game-code.md §6 & §14)
		if (out.state == State::LaunchingMatch)
		{
			out.statusLine = "Loading match...";
		}
		else if (out.state == State::InMatchRollback)
		{
			out.statusLine = "Gameplay Rollback Active";
		}
		else if (out.inRoomMode)
		{
			const auto& rm = out.roomSnapshot;
			out.roomSetActive = rm.set.active;
			out.roomSetPaused = rm.set.paused;
			out.roomSetCanResume = rm.set.canResume;
			out.roomSetFinished = rm.set.finished;
			out.roomSetWinner = rm.set.winner;
			out.roomSetScore = { rm.set.score[0], rm.set.score[1] };
			out.roomSetGame = rm.set.game;
			for (int s = 0; s < 4; ++s)
			{
				if (s < static_cast<int>(rm.slots.size()))
				{
					const auto& sl = rm.slots[s];
					out.roomSlotWins[s] = sl.wins;
					out.roomSlotReady[s] = (s == rm.localSlot) ? out.roomLocalReady : sl.ready;
					out.roomSlotSitOut[s] = sl.sittingOut;
					out.roomSlotWatching[s] = sl.watching;
					out.roomSlotTeams[s] = sl.team;
					out.roomSlotOccupied[s] = sl.occupied;
					out.roomSlotOpen[s] = sl.open;
					out.roomSlotIsHost[s] = sl.host;
					out.roomPanelNames[s] = BuildPanelDisplayName(rm, s, out.roomLocalReady);
					out.roomPanelBadges[s] = BuildPanelStatusText(rm, s, out.roomLocalReady, out.localCoinPlaced);
				}
				else
				{
					out.roomPanelNames[s] = "OPEN";
					out.roomPanelBadges[s] = "OPEN";
				}
			}
			const char* boLbl = (out.roomRules.bestOf == 3) ? "Bo3" : (out.roomRules.bestOf == 5 ? "Bo5" : (out.roomRules.bestOf == 7 ? "Bo7" : "Free Play"));
			out.roomRulesSummaryTag = std::string(boLbl) + " · " + std::to_string(out.roomRules.stocks) + "st " +
				std::to_string(out.roomRules.timeMinutes) + "m" +
				(!rm.ruleset.name.empty() ? (" · " + rm.ruleset.name) : "");
			if (rm.hostSlot >= 0 && rm.hostSlot < static_cast<int>(rm.slots.size()) && !rm.slots[rm.hostSlot].name.empty())
				out.roomHostTag = "Host: " + rm.slots[rm.hostSlot].name;
			else if (rm.isHost)
				out.roomHostTag = "Host: You";

			if (!rm.inRoom)
				out.statusLine = rm.statusText.empty() ? "Connecting to room..." : rm.statusText;
			else if (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()) && rm.slots[rm.localSlot].sittingOut)
				out.statusLine = "Sitting out - Press START to play";
			else if (out.roomLocalReady)
				out.statusLine = "Ready - Waiting for players (B/Z: Cancel)";
			else if (!out.localCoinPlaced)
				out.statusLine = "Select your character";
			else if (!rm.statusText.empty() && !rm.error)
				out.statusLine = rm.statusText;
			else
				out.statusLine = "Press START to ready";
		}
		else if (out.state == State::Searching)
		{
			const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now - searchStart).count();
			out.searchElapsedSecs = static_cast<uint32_t>(std::max<long long>(0, secs));
			const long long m = out.searchElapsedSecs / 60;
			const long long s = out.searchElapsedSecs % 60;
			char tbuf[32]{};
			std::snprintf(tbuf, sizeof(tbuf), " (%lld:%02lld)", m, s);
			if (st.state == BrawlOnlineCore::SearchState::OpponentConnecting)
				out.statusLine = !out.opponentName.empty() ? ("Connecting to " + out.opponentName + "...") : "Connecting to opponent...";
			else if (sm == BrawlOnlineCore::SearchMode::Direct && !code.empty())
				out.statusLine = "Searching for " + code + tbuf;
			else
				out.statusLine = std::string("Searching for opponent") + tbuf;
		}
		else if (out.onOnlineCss)
		{
			if (!out.localCoinPlaced)
				out.statusLine = "Select your character";
			else if (sm == BrawlOnlineCore::SearchMode::Direct)
				out.statusLine = "Press START to enter code";
			else
				out.statusLine = "Press START to search";
		}
		else if (out.state == State::LocalCssIdle)
		{
			out.statusLine = "Local CSS ready";
		}
		return out;
	}

	void OpenCodePrompt(CodePromptKind kind)
	{
		if (kind == CodePromptKind::RoomRulesModal)
		{
			bool enterNative = false;
			{
				std::lock_guard lk(g_mtx);
				enterNative = g_inRoomSessionMode && g_onCssLive && g_onlineCssSession;
			}
			if (enterNative)
				g_pendingOpenNativeRules.store(true, std::memory_order_release);
			return;
		}
		if (kind == CodePromptKind::RankedPingPopup && g_hasNativePopup)
		{
			uint32_t rttMs = 0u;
			{
				std::lock_guard lk(g_mtx);
				rttMs = g_pingCheckMeasuredMs;
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
			}
			QueueNativePopup(1u, "High Ping (" + std::to_string(rttMs) + " ms)\nPlay anyway?", 0u, NativePopupPurpose::RankedPingCheck);
			return;
		}
		{
			std::lock_guard lk(g_mtx);
			g_codePrompt = kind;
			g_codePromptError.clear();
			g_resetInputEdgesMask.store(0x07u, std::memory_order_release);
			if (kind == CodePromptKind::WithFriendsMenu)
			{
				g_withFriendsCursor = std::clamp(g_withFriendsCursor, 0, 2);
			}
			else if (kind == CodePromptKind::DirectConnectCode || kind == CodePromptKind::JoinRoomCode || kind == CodePromptKind::RulesetCode)
			{
				g_keypadText.clear();
				g_keypadSuggestionFull.clear();
				g_keypadGhostSuffix.clear();
				g_keypadSuggestIndex = 0u;
				g_keypadRow = 0;
				g_keypadCol = 0;
				if (!IsKeypadCellEnabled(kind, g_keypadRow, g_keypadCol))
				{
					for (int r = 0; r < kKeypadRows; ++r)
					{
						bool found = false;
						for (int c = 0; c < kKeypadCols; ++c)
						{
							if (IsKeypadCellEnabled(kind, r, c))
							{
								g_keypadRow = r;
								g_keypadCol = c;
								found = true;
								break;
							}
						}
						if (found) break;
					}
				}
			}
			else if (kind == CodePromptKind::RankedPingPopup)
			{
				g_pingPopupCursor = 1; // Default to CANCEL
				g_pingPopupGuardFrames = 30;
			}
		}
		if (kind == CodePromptKind::DirectConnectCode)
			UpdateKeypadSuggestion(3u);
	}

	void SetKeypadText(const std::string& text)
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			std::string clean;
			const size_t maxLen = (g_codePrompt == CodePromptKind::JoinRoomCode) ? 4u
				: ((g_codePrompt == CodePromptKind::RulesetCode) ? 6u : 12u);
			for (char raw : text)
			{
				char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
				if (clean.size() >= maxLen)
					break;
				if (g_codePrompt == CodePromptKind::JoinRoomCode || g_codePrompt == CodePromptKind::RulesetCode)
				{
					if (IsRoomCodeCharAllowed(ch))
						clean.push_back(ch);
				}
				else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '#')
				{
					clean.push_back(ch);
				}
			}
			g_keypadText = std::move(clean);
			g_codePromptError.clear();
			isDirect = (g_codePrompt == CodePromptKind::DirectConnectCode);
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void KeypadAppendChar(char raw)
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
			if (g_codePrompt == CodePromptKind::JoinRoomCode)
			{
				if (!IsRoomCodeCharAllowed(ch))
				{
					g_codePromptError = "Room codes use consonants only (no A, E, I, O, U, Y).";
					return;
				}
				if (g_keypadText.size() < 4u)
				{
					g_keypadText.push_back(ch);
					g_codePromptError.clear();
				}
			}
			else if (g_codePrompt == CodePromptKind::RulesetCode)
			{
				if (!IsRoomCodeCharAllowed(ch))
				{
					g_codePromptError = "Ruleset codes use consonants only (no A, E, I, O, U, Y).";
					return;
				}
				if (g_keypadText.size() < 6u)
				{
					g_keypadText.push_back(ch);
					g_codePromptError.clear();
				}
			}
			else if (g_codePrompt == CodePromptKind::DirectConnectCode)
			{
				if (ch == '#' && g_keypadText.find('#') != std::string::npos)
					return;
				if (((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '#') && g_keypadText.size() < 10u)
				{
					g_keypadText.push_back(ch);
					g_codePromptError.clear();
				}
				isDirect = true;
			}
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void KeypadBackspace()
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			if (!g_keypadText.empty())
			{
				g_keypadText.pop_back();
				g_codePromptError.clear();
			}
			isDirect = (g_codePrompt == CodePromptKind::DirectConnectCode);
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void KeypadClear()
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			g_keypadText.clear();
			g_codePromptError.clear();
			isDirect = (g_codePrompt == CodePromptKind::DirectConnectCode);
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void AcceptKeypadSuggestion()
	{
		bool accepted = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_codePrompt == CodePromptKind::DirectConnectCode && !g_keypadSuggestionFull.empty())
			{
				g_keypadText = g_keypadSuggestionFull;
				g_codePromptError.clear();
				accepted = true;
			}
		}
		if (accepted)
		{
			UpdateKeypadSuggestion(3u);
			g_pendingCssSfx.store(1u, std::memory_order_release);
		}
	}

	void CycleKeypadSuggestion(int delta)
	{
		UpdateKeypadSuggestion(delta >= 0 ? 1u : 2u);
	}

	void SetRoomRulesTab(int tab)
	{
		std::lock_guard lk(g_mtx);
		g_roomRulesTab = (tab % 6 + 6) % 6;
		g_roomRulesCursor = 0;
	}

	void SetStageSwitchCursor(int idx)
	{
		const int count = static_cast<int>(GetStageCatalog().size());
		if (count <= 0)
			return;
		std::lock_guard lk(g_mtx);
		g_roomStageSwitchCursor = std::clamp(idx, 0, count - 1);
	}

	void ToggleStageSwitchEntry(uint16_t stageId)
	{
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		RoomRulesConfig cfg{};
		bool refused = false;
		{
			std::lock_guard lk(g_mtx);
			cfg = g_roomRules;
			auto stIt = std::find(cfg.starters.begin(), cfg.starters.end(), stageId);
			auto cpIt = std::find(cfg.counterpicks.begin(), cfg.counterpicks.end(), stageId);
			// Cycle: OFF -> ON (counterpick) -> STR (starter) -> OFF
			if (stIt != cfg.starters.end())
			{
				if (cfg.starters.size() <= 1u)
				{
					g_roomRulesToast = "At least 1 starter required";
					g_roomRulesToastUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
					refused = true;
				}
				else
				{
					cfg.starters.erase(stIt);
				}
			}
			else if (cpIt != cfg.counterpicks.end())
			{
				cfg.counterpicks.erase(cpIt);
				cfg.starters.push_back(stageId);
			}
			else
			{
				cfg.counterpicks.push_back(stageId);
			}
			if (!refused)
			{
				EnsureValidStrikesForStarters(cfg);
				g_roomRules = cfg;
			}
		}
		if (refused)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		g_pendingCssSfx.store(1u, std::memory_order_release);
		PushRoomRulesToWire(cfg, true, true);
	}

	void SelectRulesetByIndex(int idx)
	{
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		std::string code;
		{
			std::lock_guard lk(g_mtx);
			if (g_availableRulesets.empty())
				return;
			const int n = static_cast<int>(g_availableRulesets.size());
			g_selectedRulesetIdx = (idx % n + n) % n;
			code = g_availableRulesets[g_selectedRulesetIdx].code;
		}
		g_pendingCssSfx.store(1u, std::memory_order_release);
		bool mockActive = false;
		{
			std::lock_guard lk(g_mtx);
			mockActive = g_mockRoomActive;
		}
		if (!mockActive && !code.empty() && BrawlOnlineCore::IsAvailable() && g_coreInited)
			(void)BrawlOnlineCore::RoomSetRuleset(code);
	}

	void TriggerRoomSetAction(bool resume)
	{
		bool mockActive = false;
		{
			std::lock_guard lk(g_mtx);
			mockActive = g_mockRoomActive;
		}
		if (!mockActive && BrawlOnlineCore::IsAvailable() && g_coreInited)
			(void)BrawlOnlineCore::RoomSetAction(resume);
		g_pendingCssSfx.store(1u, std::memory_order_release);
	}

	void TriggerRoomBarButton(int idx)
	{
		const auto rm = GetEffectiveRoomSnapshot();
		if (idx == 0)
		{
			bool enterNative = false;
			{
				std::lock_guard lk(g_mtx);
				enterNative = g_inRoomSessionMode && g_onCssLive && g_onlineCssSession;
			}
			if (enterNative)
				g_pendingOpenNativeRules.store(true, std::memory_order_release);
			g_pendingCssSfx.store(1u, std::memory_order_release);
		}
		else if (idx == 1)
		{
			if ((!rm.inRoom || rm.isHost) && rm.roomStatus == 0)
			{
				RoomCycleTeamsMode();
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
			else
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
			}
		}
		else if (idx == 2)
		{
			if (!rm.inRoom || rm.isHost)
			{
				RoomCycleVisibility();
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
			else
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
			}
		}
		else if (idx == 3)
		{
			const int ls = (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size())) ? rm.localSlot : 0;
			if (ls >= 0 && ls < static_cast<int>(rm.slots.size()))
			{
				RoomSetSitOut(ls, !rm.slots[ls].sittingOut);
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
			else
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
			}
		}
	}

	void SetRoomRules(const RoomRulesConfig& rules)
	{
		RoomRulesConfig fixed = rules;
		EnsureValidStrikesForStarters(fixed);
		{
			std::lock_guard lk(g_mtx);
			g_roomRules = fixed;
		}
		ApplyOnlineCssRulesAndAutoJoin(false);
		PushRoomRulesToWire(fixed, true, true);
	}

	void CycleRoomRuleRow(int row, int delta)
	{
		int tab = 0;
		RoomRulesConfig cfg{};
		{
			std::lock_guard lk(g_mtx);
			tab = g_roomRulesTab;
			cfg = g_roomRules;
		}
		if (tab == 5) // LOCAL tab: Input Delay 0..9f (always editable by both host & guest!)
		{
			if (row == 0)
				Rollback::SetUserInputDelay(std::clamp(Rollback::GetEffectiveInputDelay() + delta, 0, 9));
			return;
		}
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		static constexpr uint8_t kBo[] = { 1, 3, 5, 7 };
		auto cycleBo = [&](uint8_t curBo) -> uint8_t {
			int idx = 0;
			for (int i = 0; i < 4; ++i) if (kBo[i] == curBo) idx = i;
			return kBo[(idx + delta + 4) % 4];
		};

		bool pushStages = false;
		bool pushFormat = false;
		if (tab == 0) // RULES tab
		{
			if (row == 0) // Ruleset
			{
				int nextIdx = 0;
				{
					std::lock_guard lk(g_mtx);
					nextIdx = g_selectedRulesetIdx + delta;
				}
				SelectRulesetByIndex(nextIdx);
				return;
			}
			else if (row == 1) // Style: 0=Time, 1=Stock, 2=Coin
				cfg.style = static_cast<uint8_t>((static_cast<int>(cfg.style) + delta + 3) % 3);
			else if (row == 2) // Stocks: 1..99
			{
				int v = static_cast<int>(cfg.stocks) + delta;
				if (v < 1) v = 99;
				else if (v > 99) v = 1;
				cfg.stocks = static_cast<uint8_t>(v);
			}
			else if (row == 3) // Time Limit: 0=Inf, 1..99
			{
				int v = static_cast<int>(cfg.timeMinutes) + delta;
				if (v < 0) v = 99;
				else if (v > 99) v = 0;
				cfg.timeMinutes = static_cast<uint8_t>(v);
			}
			else if (row == 4) // Team Attack
				cfg.teamAttack = !cfg.teamAttack;
			else if (row == 5) // Set Format: Free Play(1)/Bo3(3)/Bo5(5)/Bo7(7)
			{
				cfg.bestOf = cycleBo(cfg.bestOf);
				pushFormat = true;
			}
			else if (row == 6 && rm.set.active) // Set Action
			{
				TriggerRoomSetAction(rm.set.paused && rm.set.canResume);
				return;
			}
		}
		else if (tab == 1) // MORE RULES tab
		{
			if (row == 0) // Damage Ratio: 5..20 (0.5x..2.0x)
				cfg.damageRatio = static_cast<uint8_t>(std::clamp(static_cast<int>(cfg.damageRatio) + delta, 5, 20));
			else if (row == 1) // Pause: Hold/Off vs Normal
				cfg.pauseNormal = !cfg.pauseNormal;
			else if (row == 2) // Score Display
				cfg.scoreDisplay = !cfg.scoreDisplay;
			else if (row == 3) // Damage Gauge
				cfg.damageGauge = !cfg.damageGauge;
			else if (row == 4) // Stock Control
				cfg.stockControl = !cfg.stockControl;
		}
		else if (tab == 2) // MATCH SETUP tab
		{
			if (row == 0) // Set Format
			{
				cfg.bestOf = cycleBo(cfg.bestOf);
				pushFormat = true;
			}
			else if (row == 1) // Stage Choice: 0..4
			{
				cfg.stageChoice = static_cast<uint8_t>((static_cast<int>(cfg.stageChoice) + delta + 5) % 5);
				pushStages = true;
				pushFormat = true;
			}
			else if (row == 2) // Bans: 0..3
			{
				cfg.bans = static_cast<uint8_t>((static_cast<int>(cfg.bans) + delta + 4) % 4);
				pushFormat = true;
			}
			else if (row == 3) // DSR
			{
				cfg.dsr = !cfg.dsr;
				pushFormat = true;
			}
			else if (row == 4) // Strike Pattern (dynamic per starter count)
			{
				const auto patterns = ValidStrikePatternsForCount(cfg.starters.size());
				if (!patterns.empty())
				{
					int idx = 0;
					for (int i = 0; i < static_cast<int>(patterns.size()); ++i)
						if (patterns[i] == cfg.strikes) idx = i;
					idx = (idx + delta + static_cast<int>(patterns.size())) % static_cast<int>(patterns.size());
					cfg.strikes = patterns[idx];
					pushFormat = true;
				}
			}
			else if (row == 5) // Alternate Stages
			{
				cfg.alternateStages = !cfg.alternateStages;
				pushFormat = true;
			}
		}
		else if (tab == 3) // STAGE SWITCH tab
		{
			const auto& cat = GetStageCatalog();
			if (row >= 0 && row < static_cast<int>(cat.size()))
				ToggleStageSwitchEntry(cat[row].stageId);
			return;
		}
		else if (tab == 4) // ITEMS tab
		{
			if (row == 0) // Item Frequency: 0..5
				cfg.itemFrequency = static_cast<uint8_t>((static_cast<int>(cfg.itemFrequency) + delta + 6) % 6);
			else if (row == 1) // Hazards
				cfg.hazards = !cfg.hazards;
		}
		{
			std::lock_guard lk(g_mtx);
			g_roomRules = cfg;
		}
		ApplyOnlineCssRulesAndAutoJoin(false);
		g_pendingCssSfx.store(1u, std::memory_order_release);
		PushRoomRulesToWire(cfg, pushStages, pushFormat);
	}

	void RespondRankedPingCheck(bool accept)
	{
		bool pgActive = false;
		uint32_t measuredMs = 0;
		bool closeNative = false;
		{
			std::lock_guard lk(g_mtx);
			pgActive = g_pingCheckActive;
			measuredMs = g_pingCheckMeasuredMs;
			if (g_pendingNativePopup.purpose == NativePopupPurpose::RankedPingCheck)
				g_pendingNativePopup.valid = false;
			if (g_nativePopupOpen.load(std::memory_order_acquire) &&
			    g_activeNativePopupPurpose == NativePopupPurpose::RankedPingCheck)
				closeNative = true;
			if (pgActive)
			{
				g_pingCheckMyAnswer = accept ? 1u : 2u;
				if (!accept || g_pingCheckPeerAnswer != 0u)
				{
					g_codePrompt = CodePromptKind::None;
					g_codePromptError.clear();
				}
			}
			else
			{
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				if (!accept)
				{
					g_onlineCssLock = false;
					SetTransientCssErrorLocked("Match cancelled due to high ping", 3);
				}
			}
		}
		if (closeNative)
			g_pendingCloseNativePopup.store(true, std::memory_order_release);
		if (pgActive)
		{
			SendS4pgAnswer(accept ? 1u : 2u, measuredMs);
			cemuLog_log(LogType::Force, "[Smash4S4PG] Local player chose {} (rtt={}ms)", accept ? "PLAY" : "CANCEL", measuredMs);
		}
	}

	void SetPingCheckThresholdMs(uint32_t ms)
	{
		g_pingCheckThresholdMs.store(ms, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4S4PG] Ping check threshold set to {}ms", ms);
	}

	void TriggerTestDesync(bool enabled)
	{
		g_testDesyncTrigger.store(enabled, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] Test desync trigger set to {}", enabled ? 1 : 0);
	}

	bool SendChatText(const std::string& text)
	{
		if (text.empty() || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		return BrawlOnlineCore::ChatSend(text);
	}

	void SetRoomBarFocus(bool focused, int idx)
	{
		std::lock_guard lk(g_mtx);
		g_roomBarFocused = focused;
		if (focused)
			g_roomBarFocusIdx = std::clamp(idx, 0, 7);
		g_roomKickHoldFrames = 0;
		g_roomKickHoldSlot = -1;
	}

	void ChooseWithFriendsOption(int optionIndex)
	{
		if (optionIndex == 0)
		{
			// Direct 1v1 (docs/game-code.md §6 & rooms.md §1 #2-3):
			// Jump straight into Direct 1v1 CSS in IDLE (player picks character -> presses START for keypad),
			// unless CEMU_BRAWL_ONLINE_DIRECT_CODE is explicitly set for automation.
			std::string envCode;
			if (const char* dc = std::getenv("CEMU_BRAWL_ONLINE_DIRECT_CODE"); dc && dc[0])
				envCode = dc;
			{
				std::lock_guard lk(g_mtx);
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_roomLocalReady = false;
				g_inRoomSessionMode = false;
				g_inTwosPartyMode = false;
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Direct;
				g_activeConnectCode = envCode;
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
			EnsureBrawlOnlineCoreInit();
			UpdateOnlineCssMsbtOverrides();
			WriteBE32(kVaGlobalModeId, 0x01u);
			if (!envCode.empty())
				StartMatchmaking(BrawlOnlineCore::SearchMode::Direct, envCode);
			g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] With Friends -> Direct 1v1 -> jumping to Direct CSS (idle={})",
				envCode.empty() ? 1 : 0);
		}
		else if (optionIndex == 1)
		{
			// Create Room -> open 4-Panel Room CSS immediately & post ROOM_CREATE (public, slots 1-2 open, 3-4 closed)
			{
				std::lock_guard lk(g_mtx);
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_inRoomSessionMode = true;
				g_inTwosPartyMode = false;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_rulesSigInitialized = false;
				g_lastSyncedRulesSig.clear();
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
			WriteBE32(kVaGlobalModeId, 0x01u);
			RoomCreate(true, false);
			UpdateOnlineCssMsbtOverrides();
			g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] With Friends -> Create Room -> jumping immediately to 4-Panel Room CSS");
		}
		else if (optionIndex == 2)
		{
			// Join Room -> 4-letter Room Code controller keypad (BCDFGHJKLMNPQRSTVWXZ only, no vowels/Y)
			{
				std::lock_guard lk(g_mtx);
				g_inTwosPartyMode = false;
				g_keypadOpenedFromCss = false;
			}
			OpenCodePrompt(CodePromptKind::JoinRoomCode);
		}
	}

	void SubmitCodePrompt(const std::string& code)
	{
		CodePromptKind kind = CodePromptKind::None;
		bool alreadyOnCss = false;
		bool wasInRoom = false;
		{
			std::lock_guard lk(g_mtx);
			kind = g_codePrompt;
			alreadyOnCss = g_onCssLive && g_onlineCssSession;
			wasInRoom = g_inRoomSessionMode;
		}
		if (code.empty())
		{
			std::lock_guard lk(g_mtx);
			g_codePromptError = (kind == CodePromptKind::JoinRoomCode) ? "Enter a 4-letter room code."
				: ((kind == CodePromptKind::RulesetCode) ? "Enter a 6-letter ruleset code." : "Enter a connect code (e.g. ABCD#123).");
			return;
		}
		if (kind == CodePromptKind::DirectConnectCode)
		{
			auto norm = BrawlOnlineCore::NormalizeConnectCode(code);
			if (!norm.has_value())
			{
				std::lock_guard lk(g_mtx);
				g_codePromptError = "Invalid connect code (use e.g. ABCD#123).";
				return;
			}
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				BrawlOnlineCore::RecentCodesAdd(acc.uid, *norm);
				auto list = BrawlOnlineCore::RecentCodesList(acc.uid);
				std::lock_guard lk(g_mtx);
				g_recentCodes = std::move(list);
				g_recentCodeIdx = 0;
			}
			else
			{
				std::string onlineDir;
				std::vector<std::string> codesCopy;
				{
					std::lock_guard lk(g_mtx);
					PushRecentCodeLocked(*norm);
					onlineDir = g_onlineDir;
					codesCopy = g_recentCodes;
				}
				if (!onlineDir.empty())
					(void)Smash4Persistence::SaveDirectCodes(onlineDir, "", codesCopy);
			}
			{
				std::lock_guard lk(g_mtx);
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_keypadSuggestionFull.clear();
				g_keypadGhostSuffix.clear();
				g_inRoomSessionMode = false;
				g_onlineCssSession = true;
			}
			WriteBE32(kVaGlobalModeId, 0x01u);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Submitted Direct Connect Code '{}' -> searching (onCss={})", *norm, alreadyOnCss ? 1 : 0);
			StartMatchmaking(BrawlOnlineCore::SearchMode::Direct, *norm);
			if (!alreadyOnCss)
				g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
		}
		else if (kind == CodePromptKind::JoinRoomCode)
		{
			std::string err;
			if (!BrawlOnlineCore::RoomJoin(code, &err))
			{
				std::lock_guard lk(g_mtx);
				g_codePromptError = err.empty() ? "Room not found." : err;
				return;
			}
			const bool needRebuild = !alreadyOnCss || !wasInRoom;
			{
				std::lock_guard lk(g_mtx);
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
				g_roomLocalReady = false;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_inRoomSessionMode = true;
				g_onlineCssSession = true;
				g_rulesSigInitialized = false;
				g_lastSyncedRulesSig.clear();
				if (needRebuild)
				{
					g_onCssLive = false;
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					g_lastRoomLocalSlot = -1;
					g_roomSlotTransitionFrame = 0;
					g_panelP1McForced = false;
					g_lastCommittedPanel.fill({});
					g_cssBoundLumenTexts.clear();
					g_cssReadyBannerShown = false;
				}
			}
			WriteBE32(kVaGlobalModeId, 0x01u);
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Submitted Join Room Code '{}' -> joining room (rebuildCss={})", code, needRebuild ? 1 : 0);
			if (needRebuild)
				g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
		}
		else if (kind == CodePromptKind::RulesetCode)
		{
			std::string norm;
			norm.reserve(code.size());
			for (char raw : code)
			{
				const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
				if (!IsRoomCodeCharAllowed(ch))
				{
					std::lock_guard lk(g_mtx);
					g_codePromptError = "Ruleset codes use consonants only (no A, E, I, O, U, Y).";
					return;
				}
				norm.push_back(ch);
			}
			if (norm.size() != 6u)
			{
				std::lock_guard lk(g_mtx);
				g_codePromptError = "Enter a 6-letter consonant ruleset code.";
				return;
			}
			bool ok = false;
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				ok = BrawlOnlineCore::RoomSetRuleset(norm);
			if (!ok)
			{
				std::string errMsg = "Invalid or rejected ruleset code.";
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					const auto rm = BrawlOnlineCore::GetRoomSnapshot();
					if (!rm.rulesError.empty())
						errMsg = rm.rulesError;
				}
				std::lock_guard lk(g_mtx);
				g_codePromptError = errMsg;
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return;
			}
			g_pendingCssSfx.store(1u, std::memory_order_release);
			OpenCodePrompt(CodePromptKind::RoomRulesModal);
		}
	}

	void CancelCodePrompt()
	{
		std::lock_guard lk(g_mtx);
		g_codePrompt = CodePromptKind::None;
		g_codePromptError.clear();
	}

	namespace
	{
		constexpr uint32_t kMenuBtnA     = 0x8000u;
		constexpr uint32_t kMenuBtnB     = 0x4000u;
		constexpr uint32_t kMenuBtnX     = 0x2000u;
		constexpr uint32_t kMenuBtnY     = 0x1000u;
		constexpr uint32_t kMenuBtnLeft  = 0x0800u;
		constexpr uint32_t kMenuBtnRight = 0x0400u;
		constexpr uint32_t kMenuBtnUp    = 0x0200u;
		constexpr uint32_t kMenuBtnDown  = 0x0100u;
		constexpr uint32_t kMenuBtnZL    = 0x0080u;
		constexpr uint32_t kMenuBtnZR    = 0x0040u;
		constexpr uint32_t kMenuBtnL     = 0x0020u;
		constexpr uint32_t kMenuBtnR     = 0x0010u;
		constexpr uint32_t kMenuBtnPlus  = 0x0008u;
		constexpr uint32_t kMenuBtnMinus = 0x0004u;

		uint32_t ProButtonsToCanonical(uint32_t p) noexcept
		{
			uint32_t v = 0u;
			if (p & 0x0010u) v |= kMenuBtnA;
			if (p & 0x0040u) v |= kMenuBtnB;
			if (p & 0x0008u) v |= kMenuBtnX;
			if (p & 0x0020u) v |= kMenuBtnY;
			if (p & 0x2000u) v |= kMenuBtnL;
			if (p & 0x0200u) v |= kMenuBtnR;
			if (p & 0x0080u) v |= kMenuBtnZL;
			if (p & 0x0004u) v |= kMenuBtnZR;
			if (p & 0x0400u) v |= kMenuBtnPlus;
			if (p & 0x1000u) v |= kMenuBtnMinus;
			if (p & 0x0001u) v |= kMenuBtnUp;
			if (p & 0x4000u) v |= kMenuBtnDown;
			if (p & 0x0002u) v |= kMenuBtnLeft;
			if (p & 0x8000u) v |= kMenuBtnRight;
			return v;
		}

		uint32_t CanonicalToProButtons(uint32_t v) noexcept
		{
			uint32_t p = 0u;
			if (v & kMenuBtnA)     p |= 0x0010u;
			if (v & kMenuBtnB)     p |= 0x0040u;
			if (v & kMenuBtnX)     p |= 0x0008u;
			if (v & kMenuBtnY)     p |= 0x0020u;
			if (v & kMenuBtnL)     p |= 0x2000u;
			if (v & kMenuBtnR)     p |= 0x0200u;
			if (v & kMenuBtnZL)    p |= 0x0080u;
			if (v & kMenuBtnZR)    p |= 0x0004u;
			if (v & kMenuBtnPlus)  p |= 0x0400u;
			if (v & kMenuBtnMinus) p |= 0x1000u;
			if (v & kMenuBtnUp)    p |= 0x0001u;
			if (v & kMenuBtnDown)  p |= 0x4000u;
			if (v & kMenuBtnLeft)  p |= 0x0002u;
			if (v & kMenuBtnRight) p |= 0x8000u;
			return p;
		}

		uint32_t GcButtonsToCanonical(uint16_t b) noexcept
		{
			uint32_t v = 0u;
			if (b & GameCube::BTN_A)     v |= kMenuBtnA;
			if (b & GameCube::BTN_B)     v |= kMenuBtnB;
			if (b & GameCube::BTN_X)     v |= kMenuBtnX;
			if (b & GameCube::BTN_Y)     v |= kMenuBtnY;
			if (b & GameCube::BTN_L)     v |= kMenuBtnL;
			if (b & GameCube::BTN_R)     v |= kMenuBtnR;
			if (b & GameCube::BTN_Z)     v |= kMenuBtnZR;
			if (b & GameCube::BTN_START) v |= kMenuBtnPlus;
			if (b & GameCube::BTN_UP)    v |= kMenuBtnUp;
			if (b & GameCube::BTN_DOWN)  v |= kMenuBtnDown;
			if (b & GameCube::BTN_LEFT)  v |= kMenuBtnLeft;
			if (b & GameCube::BTN_RIGHT) v |= kMenuBtnRight;
			return v;
		}

		uint16_t CanonicalToGcButtons(uint32_t v) noexcept
		{
			uint16_t b = 0u;
			if (v & kMenuBtnA)     b |= GameCube::BTN_A;
			if (v & kMenuBtnB)     b |= GameCube::BTN_B;
			if (v & kMenuBtnX)     b |= GameCube::BTN_X;
			if (v & kMenuBtnY)     b |= GameCube::BTN_Y;
			if (v & kMenuBtnL)     b |= GameCube::BTN_L;
			if (v & kMenuBtnR)     b |= GameCube::BTN_R;
			if (v & (kMenuBtnZR | kMenuBtnZL)) b |= GameCube::BTN_Z;
			if (v & kMenuBtnPlus)  b |= GameCube::BTN_START;
			if (v & kMenuBtnUp)    b |= GameCube::BTN_UP;
			if (v & kMenuBtnDown)  b |= GameCube::BTN_DOWN;
			if (v & kMenuBtnLeft)  b |= GameCube::BTN_LEFT;
			if (v & kMenuBtnRight) b |= GameCube::BTN_RIGHT;
			return b;
		}

		bool HasActiveCanonicalInput(uint32_t hold, float lx, float ly, float rx, float ry) noexcept
		{
			return hold != 0u || std::fabs(lx) >= 0.35f || std::fabs(ly) >= 0.35f ||
			       std::fabs(rx) >= 0.35f || std::fabs(ry) >= 0.35f;
		}

		bool FilterCanonicalMenuInput(LocalPadSource src, int gcPort,
		                              uint32_t& hold, uint32_t& trig, uint32_t& release,
		                              float& lx, float& ly, float& rx, float& ry)
		{
			if (!g_enabled.load(std::memory_order_relaxed))
				return false;
			if (HasActiveCanonicalInput(hold, lx, ly, rx, ry))
			{
				g_activeLocalSource.store(static_cast<uint8_t>(src), std::memory_order_release);
				if (src == LocalPadSource::GameCube && gcPort >= 0 && gcPort < 4)
					g_activeLocalGcPort.store(static_cast<uint32_t>(gcPort), std::memory_order_release);
			}
			const State curState = g_state.load(std::memory_order_acquire);
			if (curState == State::InMatchRollback || curState == State::LaunchingMatch)
			{
				if (curState == State::InMatchRollback &&
				    static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == src &&
				    (src != LocalPadSource::GameCube || static_cast<uint32_t>(gcPort) == g_activeLocalGcPort.load(std::memory_order_acquire)))
				{
					g_lastInMatchVpadHold.store(hold, std::memory_order_relaxed);
					g_lastPrimaryHoldCanonical.store(hold, std::memory_order_relaxed);
					const uint32_t srcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
					const bool plusNow = (hold & kMenuBtnPlus) != 0u;
					const bool plusEdge = plusNow && !g_prevInMatchPlus[srcIdx];
					g_prevInMatchPlus[srcIdx] = plusNow;
					if (plusEdge)
					{
						bool pauseOn = false;
						{
							std::lock_guard lk(g_mtx);
							pauseOn = g_activeSetup.pauseEnabled;
						}
						if (!pauseOn)
							g_pauseQuitHintFrames.store(180, std::memory_order_release);
					}
				}
				return false;
			}

			constexpr uint32_t kBtnA     = kMenuBtnA;
			constexpr uint32_t kBtnB     = kMenuBtnB;
			constexpr uint32_t kBtnX     = kMenuBtnX;
			constexpr uint32_t kBtnY     = kMenuBtnY;
			constexpr uint32_t kBtnLeft  = kMenuBtnLeft;
			constexpr uint32_t kBtnRight = kMenuBtnRight;
			constexpr uint32_t kBtnUp    = kMenuBtnUp;
			constexpr uint32_t kBtnDown  = kMenuBtnDown;
			constexpr uint32_t kBtnZL    = kMenuBtnZL;
			constexpr uint32_t kBtnZR    = kMenuBtnZR;
			constexpr uint32_t kBtnL     = kMenuBtnL;
			constexpr uint32_t kBtnR     = kMenuBtnR;
			constexpr uint32_t kBtnPlus  = kMenuBtnPlus;
			constexpr uint32_t kBtnMinus = kMenuBtnMinus;
			(void)kBtnY;

			// While striking stages on native StageSelectScene: allow stick/A cursor freely,
			// strip B-cancel so accidental B-presses never leave Stage Select.
			if (curState == State::StageStriking || g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				if ((hold | trig | release) & kBtnB)
				{
					hold &= ~kBtnB;
					trig &= ~kBtnB;
					release &= ~kBtnB;
					return true;
				}
				return false;
			}

			auto zeroAll = [&]() {
				hold = 0u;
				trig = 0u;
				release = 0u;
				lx = ly = rx = ry = 0.0f;
			};

			bool onCss = false;
			bool inRoom = false;
			bool locked = false;
			bool barFocused = false;
			CodePromptKind prompt = CodePromptKind::None;
			{
				std::lock_guard lk(g_mtx);
				onCss = g_onlineCssSession && g_onCssLive;
				inRoom = g_inRoomSessionMode;
				locked = g_onlineCssLock || (curState == State::Searching) || g_roomLocalReady;
				barFocused = g_roomBarFocused;
				prompt = g_codePrompt;
			}

			if (!onCss && prompt == CodePromptKind::None)
				return false;

			// Per-source edge/repeat tracking so idle VPAD polling never swallows KPAD/GC rising edges!
			const uint32_t srcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
			auto& st = g_srcInput[srcIdx];
			const uint8_t bit = static_cast<uint8_t>(1u << srcIdx);
			if ((g_resetInputEdgesMask.fetch_and(static_cast<uint8_t>(~bit), std::memory_order_acq_rel) & bit) != 0u)
			{
				st.prevHold = 0xFFFFFFFFu;
				st.prevDir = 0xFFFFFFFFu;
				st.dirHoldFrames = 0;
			}
			const uint64_t frameNow = Rollback::GetBootSwapCount();
			const bool newFrame = (frameNow != st.lastTickFrame);

			uint32_t dirNow = 0u;
			if ((hold & kBtnUp) || ly >= 0.55f) dirNow |= kBtnUp;
			else if ((hold & kBtnDown) || ly <= -0.55f) dirNow |= kBtnDown;
			if ((hold & kBtnLeft) || lx <= -0.55f) dirNow |= kBtnLeft;
			else if ((hold & kBtnRight) || lx >= 0.55f) dirNow |= kBtnRight;

			uint32_t edgePress = 0u;
			uint32_t edgeRelease = 0u;
			uint32_t dirStep = 0u;
			if (newFrame)
			{
				st.lastTickFrame = frameNow;
				edgePress = hold & ~st.prevHold;
				edgeRelease = ~hold & st.prevHold;
				st.prevHold = hold;

				if (dirNow == 0u)
				{
					st.prevDir = 0u;
					st.dirHoldFrames = 0;
				}
				else if (dirNow != st.prevDir)
				{
					dirStep = dirNow;
					st.prevDir = dirNow;
					st.dirHoldFrames = 0;
				}
				else
				{
					++st.dirHoldFrames;
					if (st.dirHoldFrames >= 18 && ((st.dirHoldFrames - 18) % 5 == 0))
						dirStep = dirNow;
				}
			}

			// ---- PRIORITY 1: Controller-driven BrawlOnline Modals ----
			if (prompt != CodePromptKind::None)
			{
				if (newFrame)
				{
					if (prompt == CodePromptKind::WithFriendsMenu)
					{
						int cur = 0;
						{
							std::lock_guard lk(g_mtx);
							if (dirStep & kBtnUp) g_withFriendsCursor = (g_withFriendsCursor + 2) % 3;
							else if (dirStep & kBtnDown) g_withFriendsCursor = (g_withFriendsCursor + 1) % 3;
							cur = g_withFriendsCursor;
						}
						if (edgePress & (kBtnA | kBtnPlus))
							ChooseWithFriendsOption(cur);
						else if (edgePress & kBtnB)
							CancelCodePrompt();
					}
					else if (prompt == CodePromptKind::DirectConnectCode || prompt == CodePromptKind::JoinRoomCode || prompt == CodePromptKind::RulesetCode)
					{
						auto moveKeypad = [&](int dr, int dc) {
							std::lock_guard lk(g_mtx);
							int r = g_keypadRow;
							int c = g_keypadCol;
							for (int tries = 0; tries < kKeypadRows * kKeypadCols; ++tries)
							{
								r = (r + dr + kKeypadRows) % kKeypadRows;
								c = (c + dc + kKeypadCols) % kKeypadCols;
								if (IsKeypadCellEnabled(prompt, r, c))
								{
									g_keypadRow = r;
									g_keypadCol = c;
									break;
								}
								if (dr != 0 && tries >= kKeypadRows - 1) c = (c + 1) % kKeypadCols;
								else if (dc != 0 && tries >= kKeypadCols - 1) r = (r + 1) % kKeypadRows;
							}
						};
						if (dirStep & kBtnUp) moveKeypad(-1, 0);
						else if (dirStep & kBtnDown) moveKeypad(1, 0);
						if (dirStep & kBtnLeft) moveKeypad(0, -1);
						else if (dirStep & kBtnRight) moveKeypad(0, 1);

						if (prompt == CodePromptKind::DirectConnectCode)
						{
							if (edgePress & kBtnL) CycleKeypadSuggestion(-1);
							else if (edgePress & kBtnR) CycleKeypadSuggestion(1);
							if (edgePress & (kBtnZL | kBtnZR)) AcceptKeypadSuggestion();
						}

						if (edgePress & kBtnA)
						{
							char cell = 0;
							std::string textCopy;
							{
								std::lock_guard lk(g_mtx);
								cell = kKeypadGrid[g_keypadRow][g_keypadCol];
								textCopy = g_keypadText;
							}
							if (cell == '<') KeypadBackspace();
							else if (cell == '!') KeypadClear();
							else if (cell == '+') SubmitCodePrompt(textCopy);
							else if (cell != 0) KeypadAppendChar(cell);
						}
						else if (edgePress & kBtnX) KeypadClear();
						else if (edgePress & kBtnPlus)
						{
							std::string textCopy;
							{
								std::lock_guard lk(g_mtx);
								textCopy = g_keypadText;
							}
							SubmitCodePrompt(textCopy);
						}
						else if (edgePress & kBtnB)
						{
							bool wasEmpty = false;
							bool fromCss = false;
							{
								std::lock_guard lk(g_mtx);
								wasEmpty = g_keypadText.empty();
								fromCss = g_keypadOpenedFromCss;
							}
							if (!wasEmpty) KeypadBackspace();
							else if (prompt == CodePromptKind::RulesetCode) OpenCodePrompt(CodePromptKind::RoomRulesModal);
							else if (fromCss) CancelCodePrompt();
							else OpenCodePrompt(CodePromptKind::WithFriendsMenu);
						}
					}
					else if (prompt == CodePromptKind::RoomRulesModal)
					{
						if (edgePress & (kBtnL | kBtnR))
						{
							int nextTab = 0;
							{
								std::lock_guard lk(g_mtx);
								nextTab = (g_roomRulesTab + ((edgePress & kBtnR) ? 1 : 5)) % 6;
							}
							SetRoomRulesTab(nextTab);
						}
						const auto rm = GetEffectiveRoomSnapshot();
						int tab = 0;
						{
							std::lock_guard lk(g_mtx);
							tab = g_roomRulesTab;
						}
						if (tab == 3) // STAGE SWITCH: 7-column 2D D-pad cursor + A toggle + Y Loser-Picks-From-List
						{
							const auto& cat = GetStageCatalog();
							const int count = static_cast<int>(cat.size());
							if (count > 0)
							{
								constexpr int kCols = 7;
								const int rows = (count + kCols - 1) / kCols;
								int idx = 0;
								{
									std::lock_guard lk(g_mtx);
									idx = std::clamp(g_roomStageSwitchCursor, 0, count - 1);
									int r = idx / kCols;
									int c = idx % kCols;
									if (dirStep & kBtnLeft) c = (c + kCols - 1) % kCols;
									else if (dirStep & kBtnRight) c = (c + 1) % kCols;
									if (dirStep & kBtnUp) r = (r + rows - 1) % rows;
									else if (dirStep & kBtnDown) r = (r + 1) % rows;
									idx = std::clamp(r * kCols + c, 0, count - 1);
									g_roomStageSwitchCursor = idx;
								}
								if (edgePress & kBtnA)
									ToggleStageSwitchEntry(cat[idx].stageId);
							}
							if (edgePress & kBtnY)
							{
								if (rm.inRoom && !rm.isHost)
								{
									g_pendingCssSfx.store(3u, std::memory_order_release);
								}
								else
								{
									RoomRulesConfig cfgCopy{};
									{
										std::lock_guard lk(g_mtx);
										g_roomRules.stageChoice = (g_roomRules.stageChoice == 1u) ? 0u : 1u;
										cfgCopy = g_roomRules;
									}
									g_pendingCssSfx.store(1u, std::memory_order_release);
									PushRoomRulesToWire(cfgCopy, true, true);
								}
							}
						}
						else
						{
							if (tab == 0 && (edgePress & kBtnX))
							{
								OpenCodePrompt(CodePromptKind::RulesetCode);
							}
							else
							{
								int maxRows = 1;
								switch (tab)
								{
								case 0: maxRows = rm.set.active ? 7 : 6; break; // RULES
								case 1: maxRows = 5; break;                     // MORE RULES
								case 2: maxRows = 6; break;                     // MATCH SETUP
								case 4: maxRows = 2; break;                     // ITEMS
								case 5: maxRows = 1; break;                     // LOCAL
								default: maxRows = 1; break;
								}
								int cur = 0;
								{
									std::lock_guard lk(g_mtx);
									if (dirStep & kBtnUp) g_roomRulesCursor = (g_roomRulesCursor + maxRows - 1) % maxRows;
									else if (dirStep & kBtnDown) g_roomRulesCursor = (g_roomRulesCursor + 1) % maxRows;
									g_roomRulesCursor = std::clamp(g_roomRulesCursor, 0, maxRows - 1);
									cur = g_roomRulesCursor;
								}
								if (dirStep & kBtnLeft) CycleRoomRuleRow(cur, -1);
								else if ((dirStep & kBtnRight) || (edgePress & kBtnA)) CycleRoomRuleRow(cur, 1);
							}
						}
						if (edgePress & (kBtnB | kBtnPlus))
							CancelCodePrompt();
					}
					else if (prompt == CodePromptKind::RankedPingPopup)
					{
						int cur = 1;
						int guard = 0;
						{
							std::lock_guard lk(g_mtx);
							if (g_pingPopupGuardFrames > 0)
								--g_pingPopupGuardFrames;
							guard = g_pingPopupGuardFrames;
							if (dirStep & (kBtnLeft | kBtnRight)) g_pingPopupCursor ^= 1;
							cur = g_pingPopupCursor;
						}
						if (guard == 0)
						{
							if (edgePress & (kBtnA | kBtnPlus))
								RespondRankedPingCheck(cur == 0);
							else if (edgePress & kBtnB)
								RespondRankedPingCheck(false);
						}
					}
				}
				st.lastFrameConsumedByModal = true;
				zeroAll();
				return true;
			}

			if (st.lastFrameConsumedByModal)
			{
				if (hold == 0u) st.lastFrameConsumedByModal = false;
				else { zeroAll(); return true; }
			}

			if (g_nativePopupOpen.load(std::memory_order_acquire))
				return false;
			if (g_nativePopupDrainRelease.load(std::memory_order_acquire))
			{
				if (hold == 0u)
					g_nativePopupDrainRelease.store(false, std::memory_order_release);
				else
				{
					zeroAll();
					return true;
				}
			}
			if (g_inNativeRuleFlow.load(std::memory_order_acquire))
				return false;

			// ---- PRIORITY 2: Visible Room Bar & Slot Focus Mode on 4-Panel Room CSS ----
			if (onCss && inRoom && barFocused)
			{
				if (newFrame)
				{
					int idx = 0;
					{
						std::lock_guard lk(g_mtx);
						if (dirStep & kBtnLeft)
						{
							g_roomBarFocusIdx = (g_roomBarFocusIdx < 4) ? ((g_roomBarFocusIdx + 3) % 4) : (4 + ((g_roomBarFocusIdx - 4 + 3) % 4));
							g_roomKickHoldFrames = 0;
						}
						else if (dirStep & kBtnRight)
						{
							g_roomBarFocusIdx = (g_roomBarFocusIdx < 4) ? ((g_roomBarFocusIdx + 1) % 4) : (4 + ((g_roomBarFocusIdx - 4 + 1) % 4));
							g_roomKickHoldFrames = 0;
						}
						else if (dirStep & (kBtnUp | kBtnDown))
						{
							g_roomBarFocusIdx = (g_roomBarFocusIdx < 4) ? (g_roomBarFocusIdx + 4) : (g_roomBarFocusIdx - 4);
							g_roomKickHoldFrames = 0;
						}
						idx = g_roomBarFocusIdx;
					}

					const auto rm = GetEffectiveRoomSnapshot();
					if (edgePress & (kBtnB | kBtnMinus))
					{
						SetRoomBarFocus(false);
					}
					else if (idx < 4)
					{
						if (edgePress & kBtnA)
							TriggerRoomBarButton(idx);
					}
					else
					{
						const int slotIdx = idx - 4;
						if (slotIdx >= 0 && slotIdx < static_cast<int>(rm.slots.size()))
						{
							const auto& sl = rm.slots[slotIdx];
							if (sl.occupied && rm.isHost && slotIdx != rm.localSlot && rm.roomStatus == 0)
							{
								if (hold & kBtnA)
								{
									bool doKick = false;
									{
										std::lock_guard lk(g_mtx);
										g_roomKickHoldSlot = slotIdx;
										if (++g_roomKickHoldFrames >= 48)
										{
											g_roomKickHoldFrames = 0;
											g_roomKickHoldSlot = -1;
											doKick = true;
										}
									}
									if (doKick)
									{
										RoomSetSlot(slotIdx, false);
										g_pendingCssSfx.store(2u, std::memory_order_release);
									}
								}
								else
								{
									std::lock_guard lk(g_mtx);
									g_roomKickHoldFrames = 0;
									g_roomKickHoldSlot = -1;
								}
							}
							else
							{
								{
									std::lock_guard lk(g_mtx);
									g_roomKickHoldFrames = 0;
									g_roomKickHoldSlot = -1;
								}
								if (edgePress & kBtnA)
								{
									if (!sl.occupied && rm.isHost && rm.roomStatus == 0)
									{
										int openCount = 0;
										for (const auto& s : rm.slots) if (s.open) ++openCount;
										if (!sl.open || openCount > 2)
											RoomSetSlot(slotIdx, !sl.open);
										else
											g_pendingCssSfx.store(3u, std::memory_order_release);
									}
									else if (slotIdx == rm.localSlot && rm.teams)
									{
										RoomSetTeamColor(static_cast<uint8_t>((sl.team + 1u) % 3u));
									}
								}
							}
						}
					}
				}
				zeroAll();
				return true;
			}

			// ---- PRIORITY 3: D-Pad QuickChat on Online CSS ----
			bool consumedQuickChat = false;
			if (onCss && newFrame && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				uint16_t gcDpad = 0u;
				if (hold & kBtnLeft)  gcDpad |= 0x0001u;
				if (hold & kBtnRight) gcDpad |= 0x0002u;
				if (hold & kBtnDown)  gcDpad |= 0x0004u;
				if (hold & kBtnUp)    gcDpad |= 0x0008u;
				if (hold & kBtnB)     gcDpad |= 0x0200u;
				const uint16_t beforeQc = gcDpad;
				BrawlOnlineCore::QuickChatFilterPad(0, &gcDpad);
				if ((beforeQc & 0x000Fu) != 0u && (gcDpad & 0x000Fu) == 0u)
				{
					hold &= ~(kBtnLeft | kBtnRight | kBtnDown | kBtnUp);
					trig &= ~(kBtnLeft | kBtnRight | kBtnDown | kBtnUp);
					release &= ~(kBtnLeft | kBtnRight | kBtnDown | kBtnUp);
					consumedQuickChat = true;
				}
				if ((beforeQc & 0x0200u) != 0u && (gcDpad & 0x0200u) == 0u)
				{
					hold &= ~kBtnB;
					trig &= ~kBtnB;
					release &= ~kBtnB;
					consumedQuickChat = true;
				}
			}

			// Tick direct face2 Hold-A kick (48f) in both locked and unlocked Room CSS.
			auto tickDirectKick = [&]() {
				int kickSlot = -1;
				{
					std::lock_guard lk(g_mtx);
					kickSlot = g_directKickHoldSlot;
				}
				if (kickSlot < 0)
					return;
				const auto rm = GetEffectiveRoomSnapshot();
				const bool validTarget = (hold & kBtnA) != 0u && rm.isHost && rm.roomStatus == 0 &&
				                         kickSlot != rm.localSlot && kickSlot < static_cast<int>(rm.slots.size()) &&
				                         rm.slots[kickSlot].occupied;
				if (!validTarget)
				{
					std::lock_guard lk(g_mtx);
					g_directKickHoldSlot = -1;
					g_directKickHoldFrames = 0;
					return;
				}
				bool doKick = false;
				{
					std::lock_guard lk(g_mtx);
					if (++g_directKickHoldFrames >= 48)
					{
						g_directKickHoldFrames = 0;
						g_directKickHoldSlot = -1;
						doKick = true;
					}
				}
				if (doKick)
				{
					RoomSetSlot(kickSlot, false);
					g_pendingCssSfx.store(2u, std::memory_order_release);
				}
			};

			// ---- PRIORITY 4: Locked / Searching State on Online CSS ----
			if (onCss && locked)
			{
				if (newFrame)
				{
					if (inRoom)
						tickDirectKick();
					if (inRoom && (edgePress & kBtnMinus))
					{
						SetRoomBarFocus(true, 0);
					}
					else if (inRoom && (edgePress & kBtnL))
					{
						const auto rm = GetEffectiveRoomSnapshot();
						if (rm.isHost) { RoomCycleVisibility(); g_pendingCssSfx.store(1u, std::memory_order_release); }
						else g_pendingCssSfx.store(3u, std::memory_order_release);
					}
					else if (edgePress & kBtnZR)
					{
						if (inRoom) RoomSetReady(false);
						else CancelMatchmaking();
					}
					else if (hold & kBtnB)
					{
						++st.bHoldFramesWhileLocked;
					}
					else if (edgeRelease & kBtnB)
					{
						if (st.bHoldFramesWhileLocked < 38)
						{
							if (inRoom) RoomSetReady(false);
							else CancelMatchmaking();
						}
						st.bHoldFramesWhileLocked = 0;
					}
					else
					{
						st.bHoldFramesWhileLocked = 0;
					}
				}
				if ((hold & kBtnB) && st.bHoldFramesWhileLocked >= 10)
				{
					hold = kBtnB;
					trig = (st.bHoldFramesWhileLocked == 10) ? kBtnB : 0u;
					release = 0u;
					lx = ly = rx = ry = 0.0f;
				}
				else
				{
					zeroAll();
				}
				return true;
			}

			// ---- PRIORITY 5: Unlocked Online CSS (Choosing Fighter/Costume/Tag) ----
			if (onCss && !locked)
			{
				const bool isPrimary = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == src) &&
				                       (src != LocalPadSource::GameCube || static_cast<uint32_t>(gcPort) == g_activeLocalGcPort.load(std::memory_order_acquire));
				uint32_t cssF = 0;
				uint32_t transF = 0;
				bool hasOptTeams = false;
				BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
				{
					std::lock_guard lk(g_mtx);
					cssF = g_cssUpdateFrame;
					transF = g_roomSlotTransitionFrame;
					hasOptTeams = g_roomOptHasTeams;
					optTeams = g_roomOptTeamsMode;
				}
				BrawlOnlineCore::RoomSnapshot rm{};
				int localSlot = 0;
				if (inRoom)
				{
					rm = GetEffectiveRoomSnapshot();
					if (rm.localSlot >= 0 && rm.localSlot < 4)
						localSlot = rm.localSlot;
				}
				const bool inInitialAutoJoin = (cssF >= 22u && cssF <= 160u);
				const bool inTransitionAutoJoin = (inRoom && transF > 0u && cssF >= transF && cssF <= transF + 120u);
				if (isPrimary && (inInitialAutoJoin || inTransitionAutoJoin) &&
				    ReadU8(kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride + 0x1Eu) != 2u && hold == 0u)
				{
					const uint32_t baseF = inInitialAutoJoin ? 22u : transF;
					const uint32_t phase = (cssF - baseF) % 16u;
					if (phase < 4u)
					{
						hold = kBtnA;
						trig = (phase == 0u) ? kBtnA : 0u;
						release = 0u;
						return true;
					}
				}

				bool consumedXY = false;
				if (inRoom)
				{
					const auto activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode : (hasOptTeams ? optTeams : rm.teamsMode);
					const bool enforceTeamColors = (activeTeams == BrawlOnlineCore::RoomTeamsMode::Teams ||
					                                activeTeams == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
					if (enforceTeamColors && ((hold | trig | release) & (kBtnX | kBtnY)))
						consumedXY = true;

					if (newFrame)
					{
						tickDirectKick();
						if (edgePress & kBtnMinus)
						{
							SetRoomBarFocus(true, 0);
							zeroAll();
							return true;
						}
						if (edgePress & kBtnL)
						{
							if (rm.isHost) { RoomCycleVisibility(); g_pendingCssSfx.store(1u, std::memory_order_release); }
							else g_pendingCssSfx.store(3u, std::memory_order_release);
						}
						if (edgePress & kBtnR)
							g_roomShortcutRBlocked = (hold & (kBtnL | kBtnA | kBtnPlus)) != 0u;
						else if ((hold & kBtnR) && (hold & (kBtnL | kBtnA | kBtnPlus)))
							g_roomShortcutRBlocked = true;
						if (edgeRelease & kBtnR)
						{
							if (!g_roomShortcutRBlocked && rm.isHost && rm.roomStatus == 0)
							{
								RoomCycleTeamsMode();
								g_pendingCssSfx.store(1u, std::memory_order_release);
							}
							g_roomShortcutRBlocked = false;
						}
						if (edgePress & kBtnZL)
						{
							if (rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa && rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()))
							{
								RoomSetTeamColor(static_cast<uint8_t>((rm.slots[rm.localSlot].team + 1u) % 3u));
								g_pendingCssSfx.store(1u, std::memory_order_release);
							}
						}
						if (enforceTeamColors && (edgePress & (kBtnX | kBtnY)))
						{
							const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
							const uint8_t fid = ReadU8(sb + 0x18u + 0x02u);
							if (fid != 0xFFu)
							{
								const uint8_t maxC = CostumeCountForFighter(fid);
								const uint8_t curCid = ReadU8(sb + 0x18u + 0x04u);
								const uint8_t team = (localSlot < static_cast<int>(rm.slots.size())) ? rm.slots[localSlot].team : 0u;
								std::vector<uint8_t> shades;
								for (uint8_t c = 0; c < maxC; ++c)
								{
									const uint8_t sc = PickTeamColorCostume(team, c, maxC);
									if (std::find(shades.begin(), shades.end(), sc) == shades.end())
										shades.push_back(sc);
								}
								if (!shades.empty())
								{
									const int delta = (edgePress & kBtnX) ? 1 : -1;
									int curIdx = 0;
									for (int i = 0; i < static_cast<int>(shades.size()); ++i)
										if (shades[i] == curCid) { curIdx = i; break; }
									const uint8_t nextCid = shades[(curIdx + delta + static_cast<int>(shades.size())) % static_cast<int>(shades.size())];
									WriteU8(sb + 0x18u + 0x04u, nextCid);
									WriteU8(sb + 0x18u + 0x08u, nextCid);
									{
										std::lock_guard lk(g_mtx);
										g_localLiveCostumeId = nextCid;
										g_rememberedCostumeId = nextCid;
										g_pendingLocalCommit = true;
										g_pendingLocalCommitSlot = localSlot;
										g_pendingLocalCommitFid = fid;
										g_pendingLocalCommitCid = nextCid;
										g_pendingLocalCommitTeam = team;
									}
									g_pendingCssSfx.store(1u, std::memory_order_release);
								}
							}
						}
						if (edgePress & kBtnPlus)
							TriggerOnlineCssStart();
					}
				}
				else if (newFrame && (edgePress & kBtnPlus))
				{
					TriggerOnlineCssStart();
				}

				bool modified = consumedQuickChat;
				if (consumedXY)
				{
					hold &= ~(kBtnX | kBtnY);
					trig &= ~(kBtnX | kBtnY);
					release &= ~(kBtnX | kBtnY);
					modified = true;
				}
				if ((hold | trig | release) & kBtnPlus)
				{
					hold &= ~kBtnPlus;
					trig &= ~kBtnPlus;
					release &= ~kBtnPlus;
					modified = true;
				}
				if (modified)
					return true;
			}

			return false;
		}
	} // namespace

	bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (channel != 0)
		{
			bool block = false;
			{
				std::lock_guard lk(g_mtx);
				block = g_onlineCssSession || g_codePrompt != CodePromptKind::None;
			}
			if (block || g_state.load(std::memory_order_acquire) == State::StageStriking ||
			    g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
				return true;
			}
			return false;
		}
		return FilterCanonicalMenuInput(LocalPadSource::Vpad, -1, hold, trig, release, lx, ly, rx, ry);
	}

	bool FilterKpadInput(int channel, uint8_t devType,
	                     uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (channel != 0)
		{
			bool block = false;
			{
				std::lock_guard lk(g_mtx);
				block = g_onlineCssSession || g_codePrompt != CodePromptKind::None;
			}
			if (block || g_state.load(std::memory_order_acquire) == State::StageStriking ||
			    g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
				return true;
			}
			return false;
		}
		(void)devType;
		uint32_t ch = ProButtonsToCanonical(hold);
		uint32_t ct = ProButtonsToCanonical(trig);
		uint32_t cr = ProButtonsToCanonical(release);
		const bool modified = FilterCanonicalMenuInput(LocalPadSource::Kpad, -1, ch, ct, cr, lx, ly, rx, ry);
		if (modified)
		{
			hold = CanonicalToProButtons(ch);
			trig = CanonicalToProButtons(ct);
			release = CanonicalToProButtons(cr);
		}
		return modified;
	}

	void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return;
		const State curState = g_state.load(std::memory_order_acquire);
		if (curState == State::InMatchRollback || curState == State::LaunchingMatch)
		{
			for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
			{
				if (!ports[p].IsConnected())
					continue;
				if (ports[p].buttons != 0u || std::abs(static_cast<int>(ports[p].stickX) - 128) >= 35 ||
				    std::abs(static_cast<int>(ports[p].stickY) - 128) >= 35)
				{
					g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
					g_activeLocalGcPort.store(static_cast<uint32_t>(p), std::memory_order_release);
					g_lastPrimaryHoldCanonical.store(GcButtonsToCanonical(ports[p].buttons), std::memory_order_relaxed);
				}
			}
			return;
		}

		bool blockOthers = false;
		{
			std::lock_guard lk(g_mtx);
			blockOthers = g_onlineCssSession || g_codePrompt != CodePromptKind::None;
		}
		if (curState == State::StageStriking || g_inOnlineStageStrike.load(std::memory_order_acquire))
			blockOthers = true;

		int activePort = static_cast<int>(g_activeLocalGcPort.load(std::memory_order_acquire));
		if (activePort < 0 || activePort >= static_cast<int>(GameCube::kNumPorts) || !ports[activePort].IsConnected())
		{
			for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
			{
				if (ports[p].IsConnected())
				{
					activePort = p;
					g_activeLocalGcPort.store(static_cast<uint32_t>(p), std::memory_order_release);
					break;
				}
			}
		}

		for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
		{
			auto& pad = ports[p];
			if (!pad.IsConnected())
				continue;
			if (p != activePort)
			{
				if (blockOthers)
					pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
				continue;
			}
			uint32_t ch = GcButtonsToCanonical(pad.buttons);
			uint32_t ct = 0u, cr = 0u;
			float lx = std::clamp((static_cast<float>(pad.stickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float ly = std::clamp((static_cast<float>(pad.stickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float rx = std::clamp((static_cast<float>(pad.cStickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float ry = std::clamp((static_cast<float>(pad.cStickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			if (FilterCanonicalMenuInput(LocalPadSource::GameCube, p, ch, ct, cr, lx, ly, rx, ry))
			{
				if (ch == 0u && lx == 0.0f && ly == 0.0f && rx == 0.0f && ry == 0.0f)
				{
					pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
				}
				else
				{
					pad.buttons = CanonicalToGcButtons(ch);
					pad.stickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + lx * 100.0f)), 0, 255));
					pad.stickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + ly * 100.0f)), 0, 255));
					pad.cStickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + rx * 100.0f)), 0, 255));
					pad.cStickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + ry * 100.0f)), 0, 255));
				}
			}
		}
	}

	// ---- Milestone 3: Rooms (matching docs/design/rooms.md), Stage Striking, QuickChat & Spectate APIs ----
	void EnsureOnlineCoreInit()
	{
		EnsureBrawlOnlineCoreInit();
	}

	bool RoomCreate(bool isPublic, bool teams)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		bool wasOn1v1Css = false;
		{
			std::lock_guard lk(g_mtx);
			wasOn1v1Css = g_onCssLive && !g_inRoomSessionMode;
			g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
			g_roomLocalReady = false;
			g_inRoomSessionMode = true;
			g_onlineCssSession = true;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			if (wasOn1v1Css)
			{
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
		}
		if (wasOn1v1Css)
			g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
		return BrawlOnlineCore::RoomCreate(isPublic, teams);
	}

	bool RoomJoin(const std::string& roomCode)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		std::string err;
		if (!BrawlOnlineCore::RoomJoin(roomCode, &err))
			return false;
		bool wasOn1v1Css = false;
		{
			std::lock_guard lk(g_mtx);
			wasOn1v1Css = g_onCssLive && !g_inRoomSessionMode;
			g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
			g_roomLocalReady = false;
			g_inRoomSessionMode = true;
			g_onlineCssSession = true;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			if (wasOn1v1Css)
			{
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
		}
		if (wasOn1v1Css)
			g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
		return true;
	}

	bool RoomLeave()
	{
		{
			std::lock_guard lk(g_mtx);
			g_roomLocalReady = false;
			g_onlineCssLock = false;
			g_roomBarFocused = false;
			g_inRoomSessionMode = false;
			g_inNativeRuleFlow.store(false, std::memory_order_release);
			g_pendingOpenNativeRules.store(false, std::memory_order_release);
			g_lastRoomLocalSlot = -1;
			g_roomSlotTransitionFrame = 0;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			g_directKickHoldSlot = -1;
			g_directKickHoldFrames = 0;
		}
		return BrawlOnlineCore::IsAvailable() ? BrawlOnlineCore::RoomLeave() : false;
	}

	void RoomSetReady(bool ready)
	{
		{
			std::lock_guard lk(g_mtx);
			g_roomLocalReady = ready;
			g_onlineCssLock = ready;
		}
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto snap = BrawlOnlineCore::GetRoomSnapshot();
			BrawlOnlineCore::RoomSetLocalLock(ready, snap.gameNumber, g_rememberedFighterId, g_rememberedCostumeId, g_roomRules.stocks);
		}
		UpdateOnlineCssMsbtOverrides();
	}

	bool RoomSetSlot(int slot0to3, bool open)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive && slot0to3 >= 0 && slot0to3 < static_cast<int>(g_mockRoomSnapshot.slots.size()))
			{
				auto& sl = g_mockRoomSnapshot.slots[slot0to3];
				if (!open && sl.occupied)
				{
					sl.occupied = false;
					sl.ready = false;
					sl.sittingOut = false;
					sl.watching = false;
					sl.fighterId = 0xFF;
					sl.name.clear();
				}
				sl.open = open;
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		return BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetSlot(slot0to3, open) : false;
	}

	bool RoomSetVisibility(BrawlOnlineCore::RoomVisibility vis)
	{
		{
			std::lock_guard lk(g_mtx);
			g_roomOptHasVis = true;
			g_roomOptVisibility = vis;
			if (g_mockRoomActive)
			{
				g_mockRoomSnapshot.visibility = vis;
				g_mockRoomSnapshot.isPublic = (vis == BrawlOnlineCore::RoomVisibility::Public);
				g_mockRoomSnapshot.friendsOnly = (vis == BrawlOnlineCore::RoomVisibility::Friends);
				g_mockRoomSnapshot.inviteOnly = (vis == BrawlOnlineCore::RoomVisibility::Invite);
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				UpdateOnlineCssMsbtOverrides();
				return true;
			}
		}
		const bool ok = BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetVisibility(vis) : false;
		UpdateOnlineCssMsbtOverrides();
		return ok;
	}

	bool RoomCycleVisibility()
	{
		BrawlOnlineCore::RoomVisibility cur = BrawlOnlineCore::RoomVisibility::Public;
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				cur = g_mockRoomSnapshot.visibility;
			else if (g_roomOptHasVis)
				cur = g_roomOptVisibility;
			else if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				cur = BrawlOnlineCore::GetRoomSnapshot().visibility;
		}
		const auto next = static_cast<BrawlOnlineCore::RoomVisibility>((static_cast<uint8_t>(cur) + 1u) % 4u);
		return Smash4Online::RoomSetVisibility(next);
	}

	bool RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode mode)
	{
		{
			std::lock_guard lk(g_mtx);
			g_roomOptHasTeams = true;
			g_roomOptTeamsMode = mode;
			if (g_mockRoomActive)
			{
				g_mockRoomSnapshot.teamsMode = mode;
				g_mockRoomSnapshot.teams = (mode != BrawlOnlineCore::RoomTeamsMode::Ffa);
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				UpdateOnlineCssMsbtOverrides();
				return true;
			}
		}
		const bool ok = BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetTeamsMode(mode) : false;
		UpdateOnlineCssMsbtOverrides();
		return ok;
	}

	bool RoomCycleTeamsMode()
	{
		BrawlOnlineCore::RoomTeamsMode cur = BrawlOnlineCore::RoomTeamsMode::Ffa;
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				cur = g_mockRoomSnapshot.teamsMode;
			else if (g_roomOptHasTeams)
				cur = g_roomOptTeamsMode;
			else if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				cur = BrawlOnlineCore::GetRoomSnapshot().teamsMode;
		}
		const auto next = static_cast<BrawlOnlineCore::RoomTeamsMode>((static_cast<uint8_t>(cur) + 1u) % 5u);
		return Smash4Online::RoomSetTeamsMode(next);
	}

	bool RoomSetTeamColor(uint8_t team0to2)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
			{
				const int ls = (g_mockRoomSnapshot.localSlot >= 0 && g_mockRoomSnapshot.localSlot < static_cast<int>(g_mockRoomSnapshot.slots.size()))
					? g_mockRoomSnapshot.localSlot : 0;
				if (ls < static_cast<int>(g_mockRoomSnapshot.slots.size()))
					g_mockRoomSnapshot.slots[ls].team = static_cast<uint8_t>(team0to2 % 3u);
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		return BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetTeamColor(team0to2) : false;
	}

	bool RoomSetSitOut(int slot0to3, bool sitOut)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive && slot0to3 >= 0 && slot0to3 < static_cast<int>(g_mockRoomSnapshot.slots.size()))
			{
				g_mockRoomSnapshot.slots[slot0to3].sittingOut = sitOut;
				if (sitOut && slot0to3 == g_mockRoomSnapshot.localSlot)
					g_roomLocalReady = false;
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return false;
		const auto snap = BrawlOnlineCore::GetRoomSnapshot();
		if (sitOut && slot0to3 == snap.localSlot)
		{
			std::lock_guard lk(g_mtx);
			g_roomLocalReady = false;
		}
		return BrawlOnlineCore::RoomSetSitOut(slot0to3, sitOut);
	}

	void SetMockRoomState(const BrawlOnlineCore::RoomSnapshot& snap)
	{
		{
			std::lock_guard lk(g_mtx);
			g_mockRoomActive = true;
			g_mockRoomSnapshot = snap;
			g_inRoomSessionMode = true;
			g_roomOptHasTeams = false;
			g_roomOptHasVis = false;
			g_cssLastTeamModeApplied = -1;
			++g_cssMockVersion;
			g_lastPanelNameText.fill({});
			g_lastPanelStatusText.fill({});
			g_cssMsbtRefreshPending = true;
		}
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] Mock room state injected (code='{}', teamsMode={}, vis={}, slots={})",
			snap.code, static_cast<int>(snap.teamsMode), static_cast<int>(snap.visibility), snap.slots.size());
	}

	void ClearMockRoomState()
	{
		{
			std::lock_guard lk(g_mtx);
			g_mockRoomActive = false;
			g_mockRoomSnapshot = {};
			g_cssLastTeamModeApplied = -1;
			g_lastRoomLocalSlot = -1;
			g_roomSlotTransitionFrame = 0;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			g_lastPanelNameText.fill({});
			g_lastPanelStatusText.fill({});
			g_cssMsbtRefreshPending = true;
		}
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] Mock room state cleared");
	}

	void EnterStageSelectForStrike(const MatchSetup& setup, int localPort,
	                               const std::vector<uint16_t>& starters,
	                               const std::vector<uint16_t>& counterpicks,
	                               bool beginSetup)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return;
		EnsureBrawlOnlineCoreInit();
		if (beginSetup)
		{
			bool inRoom = false;
			RoomRulesConfig rr{};
			{
				std::lock_guard lk(g_mtx);
				inRoom = g_inRoomSessionMode;
				rr = g_roomRules;
			}
			if (inRoom && !rr.starters.empty())
			{
				EnsureValidStrikesForStarters(rr);
				BrawlOnlineCore::StageSetupBeginCustom(localPort, rr.bestOf == 1u ? 0u : rr.bestOf,
					starters.empty() ? rr.starters : starters,
					counterpicks.empty() ? rr.counterpicks : counterpicks,
					rr.strikes, rr.bans, rr.dsr, rr.stageChoice == 4u, rr.alternateStages);
			}
			else
			{
				BrawlOnlineCore::StageSetupBegin(localPort, starters, counterpicks);
			}
		}
		if (setup.rankedMode)
			BrawlOnlineCore::RankedOnStageSelect();
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		SetMsbtOverride("MmelStage_55", FormatSssBarTitle(ss));
		SetMsbtOverride("MmelRule_36", std::to_string(ss.seconds) + "s");
		uint32_t hdrSlot = UINT32_MAX;
		{
			std::lock_guard mlk(g_msbtMtx);
			if (auto it = g_msbtOverrides.find("MmelStage_55"); it != g_msbtOverrides.end())
				hdrSlot = it->second.slotIdx;
		}
		{
			std::lock_guard lk(g_mtx);
			g_activeSetup = setup;
			g_sssSceneThis = 0;
			g_sssIconGridPtr = 0;
			g_sssHeaderDoc = 0;
			g_sssHeaderTextId = 0;
			g_sssHeaderPoolSlot = hdrSlot;
			g_sssLastHeaderText.clear();
			g_sssLastTimerText.clear();
			g_sssDumpedStageTable = false;
			g_sssLoggedMaxPIds.clear();
			g_sssLoggedTitleTexts.clear();
			g_sssLoggedUtf16Texts.clear();
			g_sssIllegalClickRejects = 0;
			g_onCssLive = false;
		}
		g_inOnlineStageStrike.store(true, std::memory_order_release);
		g_sssLocksDirty.store(true, std::memory_order_release);
		g_state.store(State::StageStriking, std::memory_order_release);
		g_pendingEnterStageSelect.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] EnterStageSelectForStrike (localPort={}, starters={}, counterpicks={}) -> armed State::StageStriking",
			localPort, starters.size(), counterpicks.size());
	}

	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters,
	                     const std::vector<uint16_t>& counterpicks,
	                     bool enterStageSelect)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return;
		EnsureBrawlOnlineCoreInit();
		if (enterStageSelect && g_seqSceneThis >= 0x10000000u && Rollback::HasBaseSnapshot())
		{
			std::array<uint8_t, 60> liveKc{};
			std::string liveTag;
			bool hasKc = false;
			{
				std::lock_guard lk(g_mtx);
				if (g_testKeyConfigOverride) { hasKc = true; liveKc = g_testKeyConfig; }
			}
			if (!hasKc)
			{
				hasKc = ReadLocalCssKeyConfig(liveKc, liveTag);
				std::lock_guard lk(g_mtx);
				g_hasRememberedKeyConfig = hasKc;
				if (hasKc) g_rememberedKeyConfig = liveKc;
				if (!liveTag.empty()) g_rememberedNameTag = liveTag;
			}
			MatchSetup s{};
			uint8_t fid = g_rememberedFighterId;
			uint8_t cid = g_rememberedCostumeId;
			(void)ReadLocalCssPick(fid, cid);
			s.stageId = 1;
			s.stageForm = 0;
			s.bgmId = 0xFF;
			s.stockCount = 2;
			s.timeMinutes = 6;
			s.pauseEnabled = false;
			s.autoSkipResults = true;
			s.rankedMode = true;
			s.startNetSession = false;
			s.players[0].active = true;
			s.players[0].isCpu = false;
			s.players[0].fighterId = (fid != 0xFFu) ? fid : 4u;
			s.players[0].costumeId = cid;
			s.players[0].padSlot = 0;
			s.players[0].nametag = !liveTag.empty() ? liveTag : "P1";
			if (hasKc) { s.players[0].hasKeyConfig = true; s.players[0].keyConfig = liveKc; }
			s.players[1].active = true;
			s.players[1].isCpu = true;
			s.players[1].cpuLevel = 3;
			s.players[1].fighterId = (s.players[0].fighterId == 4u) ? 12u : 4u;
			s.players[1].costumeId = 0;
			s.players[1].padSlot = -1;
			s.players[1].nametag = "P2";
			{
				std::lock_guard lk(g_mtx);
				g_hasPendingNetHandover = false;
			}
			CloseS4ssSocket();
			EnterStageSelectForStrike(s, localPort, starters, counterpicks);
			return;
		}
		BrawlOnlineCore::StageSetupBegin(localPort, starters, counterpicks);
		cemuLog_log(LogType::Force, "[Smash4Online] StageSetup started (localPort={}, starters={}, counterpicks={}, enterSss={})",
			localPort, starters.size(), counterpicks.size(), enterStageSelect ? 1 : 0);
	}

	bool StageSetupAct(uint8_t stageId)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return false;
		const bool ok = BrawlOnlineCore::StageSetupAct(stageId);
		if (ok && g_inOnlineStageStrike.load(std::memory_order_acquire))
		{
			SendS4ssPacket();
			g_sssLocksDirty.store(true, std::memory_order_release);
			g_sssPendingSfx.store(1, std::memory_order_release);
			const auto next = BrawlOnlineCore::StageSetupCurrent();
			if (next.decidedStage != 0xFFFF)
				FinishOnlineStageStrike(next.decidedStage);
		}
		cemuLog_log(LogType::Force, "[Smash4Online] StageSetupAct(stageId={} [{}]) -> {}",
			stageId, Smash4StageShortName(stageId), ok ? "accepted" : "refused");
		return ok;
	}

	void StageSetupEnd()
	{
		CloseS4ssSocket();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		ClearMsbtOverride("MmelRule_36");
		ClearMsbtOverride("MmelStage_55");
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::StageSetupEnd();
	}

	bool SendQuickChat(uint8_t group, uint8_t dir, std::string& sentTextOut)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		if (!BrawlOnlineCore::QuickChatSendDirect(group, dir, sentTextOut))
			return false;
		{
			std::lock_guard lk(g_mtx);
			g_quickChatBanner = sentTextOut;
			g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
		}
		cemuLog_log(LogType::Force, "[Smash4Online] QuickChat sent (g={}, d={}): '{}'", group, dir, sentTextOut);
		return true;
	}

	void AbortSpectate()
	{
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::SpectateAbortWatch();
	}

	void TriggerLras()
	{
		if (g_state.load(std::memory_order_acquire) != State::InMatchRollback)
			return;
		g_loggedUnpausedAbort.store(false, std::memory_order_release);
		g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
		g_pendingLrasAbort.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] LRAS requested (queued clean abort to CSS)");
	}

	void InjectTestHandover(const BrawlOnlineCore::MatchHandover& ho, bool skipStageStrike,
	                        bool enableCharPick, bool skipPingCheck)
	{
		std::lock_guard lk(g_mtx);
		g_injectedTestHandover = ho;
		g_injectedSkipStageStrike = skipStageStrike;
		g_injectedEnableCharPick = enableCharPick;
		g_injectedSkipPingCheck = skipPingCheck;
		g_hasInjectedTestHandover = true;
		g_activeSearchMode = ho.mode;
		g_inRoomSessionMode = (ho.mode == BrawlOnlineCore::SearchMode::Teams);
		cemuLog_log(LogType::Force, "[Smash4Online] Injected test handover (matchId='{}', mode={}, localSlot={}, localPort={}, players={}, skipStrike={}, charPick={}, skipPing={})",
			ho.matchId, static_cast<int>(ho.mode), ho.localSlot, ho.localPort, ho.players.size(),
			skipStageStrike ? 1 : 0, enableCharPick ? 1 : 0, skipPingCheck ? 1 : 0);
	}

	uint32_t GetSyntheticPrincipalId()
	{
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			if (acc.loggedIn && !acc.uid.empty())
			{
				const uint32_t h = static_cast<uint32_t>(Fnv1a64(acc.uid) & 0x7FFFFFFFu);
				return h ? h : 0x424F0001u;
			}
		}
		return 0x424F0001u;
	}

	std::string GetSyntheticAccountId()
	{
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			if (acc.loggedIn)
			{
				if (!acc.connectCode.empty())
					return acc.connectCode.substr(0, 16);
				if (!acc.displayName.empty())
					return acc.displayName.substr(0, 16);
			}
		}
		return "BrawlOnline";
	}

	void SetMsbtOverride(const std::string& label, const std::string& utf8Text)
	{
		std::lock_guard lk(g_msbtMtx);
		auto it = g_msbtOverrides.find(label);
		if (it != g_msbtOverrides.end())
		{
			it->second.utf8 = utf8Text;
			WriteMsbtPoolUtf16Be(it->second.slotIdx, utf8Text);
			return;
		}
		if (g_msbtNextSlot >= kMsbtPoolMaxSlots)
			return;
		const uint32_t slot = g_msbtNextSlot++;
		g_msbtOverrides.emplace(label, MsbtSlot{ slot, utf8Text });
		WriteMsbtPoolUtf16Be(slot, utf8Text);
	}

	void ClearMsbtOverride(const std::string& label)
	{
		std::lock_guard lk(g_msbtMtx);
		g_msbtOverrides.erase(label);
	}

	void FillHarnessStatusJson(picojson::object& out)
	{
		out["eligible"] = picojson::value(g_eligible.load(std::memory_order_acquire));
		out["enabled"] = picojson::value(g_enabled.load(std::memory_order_acquire));
		out["state"] = picojson::value(std::string(StateToString(GetState())));
		out["scene"] = picojson::value(GetCurrentSceneName());
		out["has_base_snapshot"] = picojson::value(Rollback::HasBaseSnapshot());
		out["mm_available"] = picojson::value(BrawlOnlineCore::IsAvailable());
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			const auto st = BrawlOnlineCore::GetSearchStatus();
			out["mm_logged_in"] = picojson::value(acc.loggedIn);
			out["mm_display_name"] = picojson::value(acc.displayName);
			out["mm_code"] = picojson::value(acc.connectCode);
			out["mm_state"] = picojson::value(static_cast<double>(static_cast<int>(st.state)));
			out["mm_error"] = picojson::value(st.errorMessage);
			out["mm_local_port"] = picojson::value(static_cast<double>(st.localPort));

			// Milestone 3 telemetry: Room (full docs/design/rooms.md fields), Stage Striking, QuickChat & Spectate
			const auto room = GetEffectiveRoomSnapshot();
			picojson::object roomObj;
			roomObj["in_room"] = picojson::value(room.inRoom);
			roomObj["joining"] = picojson::value(room.joining);
			roomObj["code"] = picojson::value(room.inviteOnly ? "" : room.code);
			roomObj["is_host"] = picojson::value(room.isHost);
			roomObj["visibility"] = picojson::value(static_cast<double>(static_cast<int>(room.visibility)));
			roomObj["teams_mode"] = picojson::value(static_cast<double>(static_cast<int>(room.teamsMode)));
			roomObj["invite_only"] = picojson::value(room.inviteOnly);
			roomObj["local_slot"] = picojson::value(static_cast<double>(room.localSlot));
			roomObj["host_slot"] = picojson::value(static_cast<double>(room.hostSlot));
			roomObj["game_number"] = picojson::value(static_cast<double>(room.gameNumber));
			roomObj["status_text"] = picojson::value(room.statusText);
			roomObj["ready"] = picojson::value(g_roomLocalReady);
			picojson::array rSlotsArr;
			for (const auto& sl : room.slots)
			{
				picojson::object so;
				so["open"] = picojson::value(sl.open);
				so["occupied"] = picojson::value(sl.occupied);
				so["host"] = picojson::value(sl.host);
				so["ready"] = picojson::value(sl.ready);
				so["sitting_out"] = picojson::value(sl.sittingOut);
				so["watching"] = picojson::value(sl.watching);
				so["in_game"] = picojson::value(sl.inGame);
				so["team"] = picojson::value(static_cast<double>(sl.team));
				so["fighter_id"] = picojson::value(static_cast<double>(sl.fighterId));
				so["costume_id"] = picojson::value(static_cast<double>(sl.costumeId));
				so["wins"] = picojson::value(static_cast<double>(sl.wins));
				so["display_name"] = picojson::value(sl.name);
				rSlotsArr.emplace_back(so);
			}
			roomObj["slots"] = picojson::value(rSlotsArr);
			picojson::object rRulesObj;
			rRulesObj["valid"] = picojson::value(room.rules.valid);
			rRulesObj["stocks"] = picojson::value(static_cast<double>(room.rules.stocks));
			rRulesObj["time_minutes"] = picojson::value(static_cast<double>(room.rules.timeMinutes));
			rRulesObj["team_attack"] = picojson::value(room.rules.teamAttack);
			rRulesObj["best_of"] = picojson::value(static_cast<double>(room.ruleset.bestOf));
			roomObj["rules"] = picojson::value(rRulesObj);
			out["room"] = picojson::value(roomObj);

			bool chatDummy = false;
			const auto chatView = BrawlOnlineCore::ChatGetView(0, chatDummy);
			picojson::array chatArr;
			for (const auto& ln : chatView.recentLines)
				chatArr.emplace_back(ln.sender.empty() ? ln.text : (ln.sender + ": " + ln.text));
			out["chat_lines"] = picojson::value(chatArr);
			out["recent_chat_count"] = picojson::value(static_cast<double>(chatView.recentLines.size()));
			out["show_rank"] = picojson::value(acc.showRank);
			const auto rkStat = BrawlOnlineCore::GetRankedRankInfo();
			out["ranked_sets_played"] = picojson::value(static_cast<double>(rkStat.setsPlayed));
			out["room_local_slot"] = picojson::value(static_cast<double>(room.localSlot));

			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			picojson::object ssObj;
			ssObj["active"] = picojson::value(ss.active);
			ssObj["step_type"] = picojson::value(static_cast<double>(static_cast<int>(ss.type)));
			ssObj["my_turn"] = picojson::value(ss.myTurn);
			ssObj["is_striking"] = picojson::value(ss.isStriking);
			ssObj["actor_slot"] = picojson::value(static_cast<double>(ss.actorSlot));
			ssObj["count"] = picojson::value(static_cast<double>(ss.count));
			ssObj["seconds"] = picojson::value(static_cast<double>(ss.seconds));
			ssObj["decided_stage"] = picojson::value(static_cast<double>(ss.decidedStage));
			ssObj["text"] = picojson::value(FormatSssHeaderText(ss));
			picojson::array selArr;
			for (uint8_t sid : ss.selectable)
				selArr.emplace_back(static_cast<double>(sid));
			ssObj["selectable"] = picojson::value(selArr);
			picojson::array pageArr;
			for (uint8_t sid : ss.page)
				pageArr.emplace_back(static_cast<double>(sid));
			ssObj["page"] = picojson::value(pageArr);
			picojson::array struckArr;
			for (uint8_t sid : ss.struck)
				struckArr.emplace_back(static_cast<double>(sid));
			ssObj["struck"] = picojson::value(struckArr);
			out["stage_setup"] = picojson::value(ssObj);

			const auto sp = BrawlOnlineCore::GetSpectateStatus();
			picojson::object spObj;
			spObj["watching"] = picojson::value(sp.watching);
			spObj["uploading"] = picojson::value(sp.uploading);
			spObj["summary"] = picojson::value(sp.summary);
			out["spectate"] = picojson::value(spObj);
		}
		const auto netHud = Rollback::GetNetHudMetrics();
		const uint64_t ramHash = Rollback::GetCachedMatchRamHash();
		char ramHashBuf[32]{};
		std::snprintf(ramHashBuf, sizeof(ramHashBuf), "0x%016llx", static_cast<unsigned long long>(ramHash));
		char bcBuf[32]{};
		std::snprintf(bcBuf, sizeof(bcBuf), "0x%08x", g_battleCtrlThis.load(std::memory_order_acquire));
		const uint32_t matchCtrl = g_matchCtrlThis.load(std::memory_order_acquire);
		const uint32_t liveMatchFrame = (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x314u, 4))
			? ReadBE32(matchCtrl + 0x314u)
			: 0u;
		const uint32_t liveRemainingFrames = (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x310u, 4))
			? ReadBE32(matchCtrl + 0x310u)
			: 0u;

		{
			std::lock_guard lk(g_mtx);
			out["in_match_net"] = picojson::value(GetState() == State::InMatchRollback && g_activeSetup.startNetSession);
			out["sim_frame"] = picojson::value(static_cast<double>(netHud.simFrame > 0 ? netHud.simFrame : Rollback::GetSimFrame()));
			out["live_match_frame"] = picojson::value(static_cast<double>(liveMatchFrame));
			out["live_remaining_frames"] = picojson::value(static_cast<double>(liveRemainingFrames));
			out["input_delay"] = picojson::value(static_cast<double>(Rollback::GetEffectiveInputDelay()));
			out["gc_slot_mask"] = picojson::value(static_cast<double>(g_gcSlotMask.load(std::memory_order_acquire)));
			out["has_key_config"] = picojson::value(g_hasRememberedKeyConfig);
			out["key_config_crc32"] = picojson::value(static_cast<double>(g_hasRememberedKeyConfig ? Crc32Bytes(g_rememberedKeyConfig.data(), g_rememberedKeyConfig.size()) : 0u));
			picojson::array ptArr;
			picojson::array ppArr;
			for (int i = 0; i < 4; ++i)
			{
				ptArr.emplace_back(g_panelTexts[i]);
				ppArr.emplace_back(static_cast<double>(g_panelPortraits[i]));
			}
			out["panel_texts"] = picojson::value(ptArr);
			out["panel_portraits"] = picojson::value(ppArr);
			out["ram_hash"] = picojson::value(std::string(ramHashBuf));
			out["desyncs"] = picojson::value(static_cast<double>(netHud.desyncs));
			out["rollbacks"] = picojson::value(static_cast<double>(netHud.rollbacksTriggered));
			out["max_rollback_depth"] = picojson::value(static_cast<double>(netHud.maxRollbackDepth));
			out["ping_ms"] = picojson::value(static_cast<double>(netHud.avgPingMs));
			out["stall_ms"] = picojson::value(static_cast<double>(netHud.stallMs));
			out["peer_disconnected"] = picojson::value(g_peerDisconnectedLatched || netHud.peerDisconnected);
			out["disconnect_countdown_frames"] = picojson::value(static_cast<double>(g_disconnectCountdownFrames));
			out["lras_hold_frames"] = picojson::value(static_cast<double>(g_lrasHoldFrames));
			out["battle_ctrl_ptr"] = picojson::value(std::string(bcBuf));
			out["game_number"] = picojson::value(static_cast<double>(g_activeGameNumber));

			picojson::array winsArr;
			winsArr.emplace_back(static_cast<double>(g_setWins[0]));
			winsArr.emplace_back(static_cast<double>(g_setWins[1]));
			out["set_wins"] = picojson::value(winsArr);

			picojson::array afArr;
			for (uint32_t s = 0; s < 8u; ++s)
			{
				const auto& p = g_activeSetup.players[s];
				if (!p.active)
					continue;
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["fighter_id"] = picojson::value(static_cast<double>(p.fighterId));
				po["costume_id"] = picojson::value(static_cast<double>(p.costumeId));
				po["is_cpu"] = picojson::value(p.isCpu);
				po["stage_id"] = picojson::value(static_cast<double>(g_activeSetup.stageId));
				po["nametag"] = picojson::value(p.nametag);
				afArr.emplace_back(po);
			}
			out["active_setup_fighters"] = picojson::value(afArr);

			picojson::object mrObj;
			mrObj["valid"] = picojson::value(g_lastMatchResult.valid);
			mrObj["is_team_battle"] = picojson::value(g_lastMatchResult.isTeamBattle);
			mrObj["num_winners"] = picojson::value(static_cast<double>(g_lastMatchResult.numWinners));
			mrObj["winner_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.winnerSlot));
			mrObj["winner_team"] = picojson::value(static_cast<double>(g_lastMatchResult.winnerTeam));
			mrObj["display_winner_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.displayWinnerSlot));
			mrObj["last_place_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.lastPlaceSlot));
			mrObj["game_number"] = picojson::value(static_cast<double>(g_lastMatchResult.gameNumber));
			picojson::array mrPlayers;
			for (uint32_t s = 0; s < 8u; ++s)
			{
				const auto& pr = g_lastMatchResult.players[s];
				if (pr.kind == 2)
					continue;
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["kind"] = picojson::value(static_cast<double>(pr.kind));
				po["stocks"] = picojson::value(static_cast<double>(pr.stocks));
				po["rank"] = picojson::value(static_cast<double>(pr.rank));
				po["kos"] = picojson::value(static_cast<double>(pr.kos));
				po["falls"] = picojson::value(static_cast<double>(pr.falls));
				po["sds"] = picojson::value(static_cast<double>(pr.sds));
				po["elim_frame"] = picojson::value(static_cast<double>(pr.elimFrame));
				mrPlayers.emplace_back(po);
			}
			mrObj["players"] = picojson::value(mrPlayers);
			out["last_match_result"] = picojson::value(mrObj);

			out["stage_select_ctor_hits"] = picojson::value(static_cast<double>(g_stageSelectCtorHits));
			out["friend_list_ctor_hits"] = picojson::value(static_cast<double>(g_friendListCtorHits));
			out["disabled_btn_blocks"] = picojson::value(static_cast<double>(g_disabledBtnBlockHits));
			out["css_offline_btn_suppressed"] = picojson::value(static_cast<double>(g_cssOfflineBtnSuppressedHits));
			out["css_offline_exit_blocked"] = picojson::value(static_cast<double>(g_cssOfflineExitBlockedHits));
			out["online_css_session"] = picojson::value(g_onlineCssSession);
			out["on_css_live"] = picojson::value(g_onCssLive);
			out["css_locked"] = picojson::value(g_onlineCssLock);
			out["mock_room_active"] = picojson::value(g_mockRoomActive);
			out["panel_bindings"] = picojson::value(static_cast<double>(g_panelLumenBindings.size()));
			out["coin_placed"] = picojson::value(g_localCoinPlaced);
			out["local_fighter"] = picojson::value(static_cast<double>(g_localLiveFighterId));
			out["local_costume"] = picojson::value(static_cast<double>(g_localLiveCostumeId));
			out["room_bar_focused"] = picojson::value(g_roomBarFocused);
			out["room_bar_focus_idx"] = picojson::value(static_cast<double>(g_roomBarFocusIdx));
			out["with_friends_cursor"] = picojson::value(static_cast<double>(g_withFriendsCursor));
			out["keypad_text"] = picojson::value(g_keypadText);
			out["keypad_ghost"] = picojson::value(g_keypadGhostSuffix);
			out["keypad_suggestion"] = picojson::value(g_keypadSuggestionFull);
			out["code_prompt"] = picojson::value(static_cast<double>(static_cast<int>(g_codePrompt)));
			out["code_prompt_error"] = picojson::value(g_codePromptError);
			out["quickchat_banner"] = picojson::value(g_quickChatBanner);
			const auto nowToast = std::chrono::steady_clock::now();
			out["room_rules_toast"] = picojson::value((!g_roomRulesToast.empty() && nowToast < g_roomRulesToastUntil) ? g_roomRulesToast : std::string());
			out["room_stage_switch_cursor"] = picojson::value(static_cast<double>(g_roomStageSwitchCursor));
			out["room_rulesets_count"] = picojson::value(static_cast<double>(g_availableRulesets.size()));
			out["online_menu_blocked"] = picojson::value(g_onlineMenuBlockedNotice && nowToast < g_onlineMenuBannerUntil);
			out["in_native_rules"] = picojson::value(g_inNativeRuleFlow.load(std::memory_order_acquire));
			out["native_popup_open"] = picojson::value(g_nativePopupOpen.load(std::memory_order_acquire));
			out["menu_view_id"] = picojson::value(static_cast<double>(g_activeMenuViewId.load(std::memory_order_acquire)));
			out["on_online_menu"] = picojson::value(g_currentScene == "MenuButtonSequenceScene" &&
				g_activeMenuViewVtbl.load(std::memory_order_acquire) == 0x1010F20Cu);
			picojson::array stArr, cpArr, strkArr;
			for (uint16_t id : g_roomRules.starters) stArr.emplace_back(static_cast<double>(id));
			for (uint16_t id : g_roomRules.counterpicks) cpArr.emplace_back(static_cast<double>(id));
			for (uint8_t k : g_roomRules.strikes) strkArr.emplace_back(static_cast<double>(k));
			out["room_starters"] = picojson::value(stArr);
			out["room_counterpicks"] = picojson::value(cpArr);
			out["room_bans"] = picojson::value(static_cast<double>(g_roomRules.bans));
			out["room_dsr"] = picojson::value(g_roomRules.dsr);
			out["room_style"] = picojson::value(static_cast<double>(g_roomRules.style));
			out["room_damage_ratio"] = picojson::value(static_cast<double>(g_roomRules.damageRatio));
			out["room_item_freq"] = picojson::value(static_cast<double>(g_roomRules.itemFrequency));
			picojson::object rrObj;
			rrObj["style"] = picojson::value(static_cast<double>(g_roomRules.style));
			rrObj["stocks"] = picojson::value(static_cast<double>(g_roomRules.stocks));
			rrObj["time_minutes"] = picojson::value(static_cast<double>(g_roomRules.timeMinutes));
			rrObj["damage_ratio"] = picojson::value(static_cast<double>(g_roomRules.damageRatio));
			rrObj["team_attack"] = picojson::value(g_roomRules.teamAttack);
			rrObj["pause_normal"] = picojson::value(g_roomRules.pauseNormal);
			rrObj["score_display"] = picojson::value(g_roomRules.scoreDisplay);
			rrObj["damage_gauge"] = picojson::value(g_roomRules.damageGauge);
			rrObj["item_frequency"] = picojson::value(static_cast<double>(g_roomRules.itemFrequency));
			rrObj["hazards"] = picojson::value(g_roomRules.hazards);
			rrObj["stock_control"] = picojson::value(g_roomRules.stockControl);
			rrObj["best_of"] = picojson::value(static_cast<double>(g_roomRules.bestOf));
			rrObj["stage_choice"] = picojson::value(static_cast<double>(g_roomRules.stageChoice));
			rrObj["bans"] = picojson::value(static_cast<double>(g_roomRules.bans));
			rrObj["dsr"] = picojson::value(g_roomRules.dsr);
			rrObj["alternate_stages"] = picojson::value(g_roomRules.alternateStages);
			rrObj["starters"] = picojson::value(stArr);
			rrObj["counterpicks"] = picojson::value(cpArr);
			rrObj["strikes"] = picojson::value(strkArr);
			rrObj["ruleset_code"] = picojson::value(g_roomRules.rulesetCode);
			rrObj["ruleset_name"] = picojson::value(g_roomRules.rulesetName);
			out["room_rules"] = picojson::value(rrObj);
			out["in_online_stage_strike"] = picojson::value(g_inOnlineStageStrike.load(std::memory_order_acquire));
			out["sss_illegal_click_rejects"] = picojson::value(static_cast<double>(g_sssIllegalClickRejects));
			out["offline_rules_saved"] = picojson::value(g_savedOfflineRules.saved);
			out["app_rule_stocks"] = picojson::value(static_cast<double>(ReadU8(kVaAppState + kAppRuleLiveOff + 0x02u)));
			out["app_rule_minutes"] = picojson::value(static_cast<double>(ReadU8(kVaAppState + kAppRuleLiveOff + 0x01u)));
			out["ping_check_active"] = picojson::value(g_pingCheckActive);
			out["ping_check_rtt_ms"] = picojson::value(static_cast<double>(g_pingCheckMeasuredMs));
			out["char_pick_active"] = picojson::value(g_charPickActive);
			{
				const int mySlot = g_charPickHandover.localSlot;
				const int cpTurn = !g_charPickActive ? -1
					: ((g_charPickWinnerSlot < 0) ? mySlot : ((g_charPickPeerFighter == 0xFFu) ? g_charPickWinnerSlot : mySlot));
				out["char_pick_turn_slot"] = picojson::value(static_cast<double>(cpTurn));
				int cpSecs = 0;
				if (g_charPickActive)
				{
					const auto rem = std::chrono::duration_cast<std::chrono::seconds>(
						g_charPickDeadline - std::chrono::steady_clock::now()).count();
					cpSecs = static_cast<int>(std::clamp<long long>(rem, 0, 45));
				}
				out["char_pick_seconds"] = picojson::value(static_cast<double>(cpSecs));
			}
			out["char_pick_my_locked"] = picojson::value(g_charPickMyLocked);
			out["char_pick_peer_locked"] = picojson::value(g_charPickPeerLocked);
			out["desync_detected_in_game"] = picojson::value(g_desyncDetectedInGame);
			out["desync_recovery_count"] = picojson::value(static_cast<double>(g_desyncRecoveryCount));
			out["pause_quit_hint_frames"] = picojson::value(static_cast<double>(g_pauseQuitHintFrames.load(std::memory_order_acquire)));
			out["direct_peer_connected"] = picojson::value(g_directPeerConnected);
			out["in_twos_party_mode"] = picojson::value(g_inTwosPartyMode);
			{
				const auto ss = BrawlOnlineCore::StageSetupCurrent();
				picojson::array dsrArr;
				for (uint8_t sid : ss.dsrLocked)
					dsrArr.emplace_back(static_cast<double>(sid));
				out["sss_dsr_locked"] = picojson::value(dsrArr);
			}
			{
				picojson::array hovArr;
				for (int s = 0; s < 4; ++s)
				{
					if (!g_s4ssRemoteHover[s].valid)
						continue;
					picojson::object ho;
					ho["slot"] = picojson::value(static_cast<double>(s));
					ho["stage"] = picojson::value(static_cast<double>(g_s4ssRemoteHover[s].stageId));
					ho["omega"] = picojson::value(g_s4ssRemoteHover[s].isOmega != 0);
					hovArr.emplace_back(ho);
				}
				out["sss_remote_hovers"] = picojson::value(hovArr);
			}
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				const auto rk = BrawlOnlineCore::GetRankedRankInfo();
				out["ranked_rating"] = picojson::value(static_cast<double>(rk.state == 2u ? rk.rating : acc.rankedRating));
				out["ranked_change"] = picojson::value(static_cast<double>(rk.hasChange ? rk.change : 0.0f));
			}
			{
				bool repRec = false;
				std::string repPath;
				uint32_t repFrames = 0;
				uint32_t specChunks = 0;
				BrawlOnlineCore::ReplayGetStats(repRec, repPath, repFrames, specChunks);
				bool repPlay = false;
				uint32_t repPlayFrames = 0;
				uint32_t repMis = 0;
				Rollback::GetReplayPlaybackStats(repPlay, repPlayFrames, repMis);
				out["last_replay_path"] = picojson::value(repPath);
				out["replay_recording"] = picojson::value(repRec);
				out["replay_playback"] = picojson::value(repPlay);
				out["replay_frames_recorded"] = picojson::value(static_cast<double>(repFrames));
				out["replay_playback_frames"] = picojson::value(static_cast<double>(repPlayFrames));
				out["replay_checksum_mismatches"] = picojson::value(static_cast<double>(repMis));
				out["spectate_chunks_uploaded"] = picojson::value(static_cast<double>(specChunks));
			}
		}
	}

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

	void SetSaltyRunback(bool enabled)
	{
		std::lock_guard lk(g_mtx);
		g_activeSetup.saltyRunback = enabled;
	}

	void SetAutoSkipResults(bool enabled)
	{
		std::lock_guard lk(g_mtx);
		g_activeSetup.autoSkipResults = enabled;
	}

	void OnFrameBoundary(int32_t& coreIndex)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return;

		const uint64_t bootFrame = Rollback::GetBootSwapCount();

		// 1. Capture BaseSnapshot once after CSS settles (~30 frames after EnterState(1)).
		bool doCaptureBase = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingBaseCapture && !Rollback::HasBaseSnapshot() && bootFrame >= g_cssEnteredBootFrame + 30)
			{
				g_pendingBaseCapture = false;
				doCaptureBase = true;
			}
		}
		if (doCaptureBase)
		{
			if (Rollback::CaptureBaseSnapshot(coreIndex))
			{
				{
					std::lock_guard lk(g_mtx);
					g_baseSnapshotSeqSceneThis = g_seqSceneThis;
					g_baseSnapshotSceneMgrThis = g_sceneMgrThis;
					g_baseSnapshotCssSceneThis = g_cssSceneThis;
				}
				// Preserve State::Searching if the user entered CSS from Online -> Ranked/Unranked/Direct!
				State expected = State::Booting;
				g_state.compare_exchange_strong(expected, State::LocalCssIdle, std::memory_order_acq_rel);
				cemuLog_log(LogType::Force, "[Smash4Online] BaseSnapshot captured at bootFrame={} (scene={}, state={}, seq=0x{:08x}) — ready",
					bootFrame, GetCurrentSceneName(), StateToString(g_state.load(std::memory_order_acquire)), g_baseSnapshotSeqSceneThis);
			}
		}

		// Decrement pause-quit hint toast once per frame.
		if (int pf = g_pauseQuitHintFrames.load(std::memory_order_acquire); pf > 0)
			g_pauseQuitHintFrames.store(pf - 1, std::memory_order_release);

		// Remember local CSS pick & live NameTag KeyConfig while idling, searching, or in Ranked char-pick
		const State curState = g_state.load(std::memory_order_relaxed);
		if (curState == State::LocalCssIdle || curState == State::Searching || curState == State::RankedCharPick)
		{
			uint8_t fid = 0xFF, cid = 0;
			if (ReadLocalCssPick(fid, cid))
			{
				g_rememberedFighterId = fid;
				g_rememberedCostumeId = cid;
			}
			bool testOverride = false;
			{
				std::lock_guard lk(g_mtx);
				testOverride = g_testKeyConfigOverride;
			}
			if (!testOverride)
			{
				std::array<uint8_t, 60> liveKc{};
				std::string liveTag;
				const bool hasKc = ReadLocalCssKeyConfig(liveKc, liveTag);
				std::lock_guard lk(g_mtx);
				g_hasRememberedKeyConfig = hasKc;
				if (hasKc)
					g_rememberedKeyConfig = liveKc;
				if (!liveTag.empty())
					g_rememberedNameTag = liveTag;
			}
		}

		// Pump active S4PG high-ping popup and S4CP Ranked character-first pick sockets.
		PumpS4pgSocket();
		if (curState == State::RankedCharPick)
			PumpS4cpSocket();

		// Flush throttled persisted CSS pick and reload if user logged in after initial boot.
		FlushPendingSavedPick();
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto accNow = BrawlOnlineCore::GetAccountInfo();
			if (accNow.loggedIn && !accNow.uid.empty())
				EnsurePersistedPickLoaded(accNow.uid);
		}

		// Milestone 3: Sync Rooms scene/screen + local CSS lock + QuickChat + StageSelectScene striking
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			BrawlOnlineCore::GameAliveBeat();
			const std::string curScene = GetCurrentSceneName();
			if (curScene != g_lastReportedRoomScene)
			{
				g_lastReportedRoomScene = curScene;
				BrawlOnlineCore::RoomSetScene(curScene);
			}
			bool onCssLiveFlag = false;
			{
				std::lock_guard lk(g_mtx);
				onCssLiveFlag = g_onCssLive;
			}
			const bool onCss = (curState == State::LocalCssIdle || curState == State::Searching || curState == State::RankedCharPick) &&
			                   (curScene == "CharacterSelectNormalScene" || onCssLiveFlag);
			const auto room = BrawlOnlineCore::GetRoomSnapshot();
			SyncGuestRulesFromRoomSnapshot(room, true);
			if (room.inRoom && !g_mockRoomActive && onCss)
				RefreshAvailableRulesets();
			const bool inRoomOrJoining = (room.inRoom || room.joining || g_inRoomSessionMode);
			// Screen enum matches Online::Rooms::Screen (1=Menus, 2=OnlineCss, 3=Room, 4=OnlineBusy, 5=Match).
			const bool inNativeRules = g_inNativeRuleFlow.load(std::memory_order_acquire);
			uint8_t screenCode = 1u;
			if (curState == State::InMatchRollback || curState == State::LaunchingMatch)
				screenCode = 5u;
			else if ((onCss || inNativeRules) && inRoomOrJoining)
				screenCode = 3u;
			else if (curState == State::Searching)
				screenCode = 4u;
			else if (onCss)
				screenCode = 2u;
			if (screenCode != g_lastReportedRoomScreen)
			{
				g_lastReportedRoomScreen = screenCode;
				BrawlOnlineCore::RoomSetScreen(screenCode);
			}

			if (onCss)
				g_wasOnCss = true;
			// Leaving Online CSS back to menus automatically cancels search, unlocks CSS, and leaves active room.
			if (g_wasOnCss && curScene == "MenuButtonSequenceScene" &&
			    g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) == 0u &&
			    !g_pendingMenuSeqToCss.load(std::memory_order_acquire) &&
			    !g_pendingMenuViewExit.load(std::memory_order_acquire))
			{
				g_wasOnCss = false;
				ClearOnlineCssMsbtOverrides();
				RestoreOfflineRulesIfSaved();
				CloseS4pgSocket();
				CloseS4cpSocket();
				{
					std::lock_guard lk(g_mtx);
					g_onlineCssSession = false;
					g_onCssLive = false;
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					g_lastRoomLocalSlot = -1;
					g_roomSlotTransitionFrame = 0;
					g_panelP1McForced = false;
					g_rulesSigInitialized = false;
					g_lastSyncedRulesSig.clear();
					g_directKickHoldSlot = -1;
					g_directKickHoldFrames = 0;
					g_onlineCssLock = false;
					g_roomBarFocused = false;
					g_roomLocalReady = false;
					g_inRoomSessionMode = false;
					g_inTwosPartyMode = false;
					g_directPeerConnected = false;
					g_directOpponentName.clear();
					g_rankedOpponentName.clear();
					g_charPickActive = false;
					g_charPickMyLocked = false;
					g_charPickPeerLocked = false;
					g_pingCheckActive = false;
					g_mockRoomActive = false;
					if (g_codePrompt == CodePromptKind::RoomRulesModal ||
					    g_codePrompt == CodePromptKind::RankedPingPopup ||
					    (g_codePrompt == CodePromptKind::DirectConnectCode && g_keypadOpenedFromCss))
					{
						g_codePrompt = CodePromptKind::None;
						g_codePromptError.clear();
					}
				}
				if (curState == State::Searching)
					CancelMatchmaking();
				if (room.inRoom || room.joining)
				{
					cemuLog_log(LogType::Force, "[Smash4Online] Returned to menus — leaving active BrawlOnline room");
					RoomLeave();
				}
			}

			// Launcher hand-off (join-room.json): room join, room create, Direct invite, or Play Unranked/Ranked!
			if (!g_launcherSeqInitialized)
			{
				g_launcherSeqInitialized = true;
				g_lastLauncherJoinSeq = room.launcherJoinSeq;
				g_lastLauncherCreateSeq = room.launcherCreateSeq;
				g_lastLauncherDirectSeq = room.launcherDirectSeq;
			}
			else if (curState != State::InMatchRollback && curState != State::LaunchingMatch && curState != State::StageStriking)
			{
				if (room.launcherJoinSeq != g_lastLauncherJoinSeq || room.launcherCreateSeq != g_lastLauncherCreateSeq)
				{
					g_lastLauncherJoinSeq = room.launcherJoinSeq;
					g_lastLauncherCreateSeq = room.launcherCreateSeq;
					{
						std::lock_guard lk(g_mtx);
						g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
						g_onlineCssSession = true;
						g_onCssLive = false;
						g_cssAutoJoinedThisEntry = false;
						g_cssUpdateFrame = 0;
						g_lastRoomLocalSlot = -1;
						g_roomSlotTransitionFrame = 0;
						g_panelP1McForced = false;
						g_rulesSigInitialized = false;
						g_lastSyncedRulesSig.clear();
						g_lastCommittedPanel.fill({});
						g_cssBoundLumenTexts.clear();
						g_onlineCssLock = false;
						g_roomBarFocused = false;
						g_roomLocalReady = false;
						g_inRoomSessionMode = true;
						g_codePrompt = CodePromptKind::None;
					}
					WriteBE32(kVaGlobalModeId, 0x01u);
					g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
				}
				else if (room.launcherDirectSeq != g_lastLauncherDirectSeq)
				{
					g_lastLauncherDirectSeq = room.launcherDirectSeq;
					const uint8_t q = room.launcherDirectQueue & 0x7Fu;
					BrawlOnlineCore::SearchMode lmode = BrawlOnlineCore::SearchMode::Direct;
					std::string lcode = room.launcherDirectCode;
					if (q == 1u) { lmode = BrawlOnlineCore::SearchMode::Unranked; lcode.clear(); }
					else if (q == 2u) { lmode = BrawlOnlineCore::SearchMode::Ranked; lcode.clear(); }
					{
						std::lock_guard lk(g_mtx);
						g_onlineCssSession = true;
						g_cssAutoJoinedThisEntry = false;
						g_inRoomSessionMode = false;
						g_codePrompt = CodePromptKind::None;
					}
					WriteBE32(kVaGlobalModeId, 0x01u);
					StartMatchmaking(lmode, lcode);
					if (!onCss)
						g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
				}
			}

			// Poll Online::Chat / QuickChat wire messages for toast banner.
			{
				bool chatChanged = false;
				const auto chatSnap = BrawlOnlineCore::ChatGetView(g_lastChatSerial, chatChanged);
				if (chatChanged)
				{
					g_lastChatSerial = chatSnap.serial;
					for (auto it = chatSnap.recentLines.rbegin(); it != chatSnap.recentLines.rend(); ++it)
					{
						if (it->kind == 0u || it->kind == 1u)
						{
							if (it->id != g_lastSeenChatLineId)
							{
								g_lastSeenChatLineId = it->id;
								std::lock_guard lk(g_mtx);
								g_quickChatBanner = it->sender.empty() ? it->text : (it->sender + ": " + it->text);
								g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
							}
							break;
						}
					}
				}
			}

			BrawlOnlineCore::QuickChatSetOnCss(onCss);
			if (onCss)
			{
				std::string sentQc;
				(void)BrawlOnlineCore::QuickChatTick(sentQc);
				if (!sentQc.empty())
				{
					std::lock_guard lk(g_mtx);
					g_quickChatBanner = sentQc;
					g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				}
				if (room.inRoom && !g_mockRoomActive)
				{
					// Report both placed coin (ready=false -> "Choosing...") and locked-in ready (ready=true -> "Ready").
					uint8_t coinFid = 0xFF, coinCid = 0;
					const bool hasCoin = ReadLocalCssPick(coinFid, coinCid);
					const uint8_t reportFid = hasCoin ? coinFid : g_rememberedFighterId;
					const uint8_t reportCid = hasCoin ? coinCid : g_rememberedCostumeId;
					BrawlOnlineCore::RoomSetLocalLock(g_roomLocalReady, room.gameNumber, reportFid, reportCid, g_roomRules.stocks);
				}
			}

			// StageSelectScene "S4SS" fallback pump if update hook hasn't ticked yet (no blind hover-submitting!)
			if (g_inOnlineStageStrike.load(std::memory_order_acquire) && g_sssSceneThis == 0)
			{
				if (PumpS4ssSocket())
				{
					g_sssLocksDirty.store(true, std::memory_order_release);
					const auto ss = BrawlOnlineCore::StageSetupCurrent();
					if (ss.decidedStage != 0xFFFF)
						FinishOnlineStageStrike(ss.decidedStage);
				}
			}
		}

		// 1b. Poll BrawlOnlineCore (or harness test injection) for a completed matchmaking OR 2-4P room handover!
		const bool canTakeHandover = (curState == State::Searching || curState == State::LocalCssIdle) && !g_pingCheckActive;
		if (canTakeHandover && Rollback::HasBaseSnapshot())
		{
			BrawlOnlineCore::MatchHandover ho{};
			bool gotHandover = false;
			bool skipStageStrike = false;
			bool enableCharPick = false;
			bool skipPingCheck = false;
			{
				std::lock_guard lk(g_mtx);
				if (g_hasInjectedTestHandover)
				{
					ho = std::move(g_injectedTestHandover);
					g_hasInjectedTestHandover = false;
					skipStageStrike = g_injectedSkipStageStrike;
					g_injectedSkipStageStrike = false;
					enableCharPick = g_injectedEnableCharPick;
					g_injectedEnableCharPick = false;
					skipPingCheck = g_injectedSkipPingCheck;
					g_injectedSkipPingCheck = false;
					gotHandover = true;
				}
			}
			if (!gotHandover && BrawlOnlineCore::IsAvailable())
				gotHandover = BrawlOnlineCore::TakeCompletedMatch(ho);

			if (gotHandover)
			{
				{
					std::lock_guard lk(g_mtx);
					g_activeMatchId = ho.matchId;
					g_activeGameNumber = 0;
					g_recordedResultForGame = 0;
					g_setWins = {};
					g_lastMatchResult = {};
					g_activeHandover = ho;
					g_hasActiveHandover = true;
					g_pendingBo3NextGame = false;
					g_pendingClearHandoverOnReturn = false;
					g_pendingReenterStageSelectAfterCss = false;
					g_peerDisconnectedLatched = false;
					g_disconnectCountdownFrames = 0;
					g_desyncDetectedInGame = false;
					g_desyncCountdownFrames = 0;
					g_prevLocalNetPlus = false;
					g_desyncRecoveryCount = 0;
					g_lrasHoldFrames = 0;
					g_lrasLastSimFrame = UINT64_MAX;
					g_roomLocalReady = false;
					g_onlineCssLock = false;
					g_onlineCssTransientError.clear();
				}
				if (ho.mode == BrawlOnlineCore::SearchMode::Ranked && BrawlOnlineCore::IsAvailable() && g_coreInited)
					BrawlOnlineCore::RankedOnSessionStart(ho);
				g_abortingToCss.store(false, std::memory_order_release);
				g_pendingLrasAbort.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_matchCtrlThis.store(0u, std::memory_order_release);

				MatchSetup setup = BuildSetupFromHandover(ho);
				bool enforceTeamColors = false;
				{
					std::lock_guard lk(g_mtx);
					if (g_inRoomSessionMode)
					{
						const auto rmNow = g_mockRoomActive ? g_mockRoomSnapshot
							: ((BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{});
						enforceTeamColors = (rmNow.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
						                     rmNow.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
					}
				}
				uint8_t gcMask = 0u;
				const PreMatchOutcome pm = ExchangePreMatchPicks(ho, setup, gcMask, enforceTeamColors,
					enableCharPick, skipPingCheck, skipStageStrike);
				if (pm == PreMatchOutcome::Mismatch)
				{
					std::lock_guard lk(g_mtx);
					SetTransientCssErrorLocked("Match setup mismatch", 5);
					BrawlOnlineCore::NotifyMatchSessionEnded();
					g_state.store(State::LocalCssIdle, std::memory_order_release);
					return;
				}
				if (pm == PreMatchOutcome::PendingPingCheck)
					return;
				StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike);
			}
		}

		// 1c. Bo3 Game 2/3 counterpick: once CSS settles after returning from Game 1/2, re-enter native StageSelectScene!
		{
			bool doReenterStrike = false;
			BrawlOnlineCore::MatchHandover ho{};
			MatchSetup setup{};
			{
				std::lock_guard lk(g_mtx);
				if (g_pendingReenterStageSelectAfterCss && g_hasActiveHandover &&
				    curState == State::LocalCssIdle && g_onCssLive &&
				    g_cssUpdateFrame >= 10u && g_cssSceneThis >= 0x10000000u)
				{
					g_pendingReenterStageSelectAfterCss = false;
					ho = g_activeHandover;
					setup = g_activeSetup;
					g_hasPendingNetHandover = true;
					g_pendingNetHandover = ho;
					doReenterStrike = true;
				}
			}
			if (doReenterStrike)
			{
				const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
				StartS4ssSocket(ho.localPort, ho.localSlot, ho.players, matchHash);
				cemuLog_log(LogType::Force, "[Smash4Online] Bo3 advancing -> re-entering native StageSelectScene for next game (matchId={})", ho.matchId);
				EnterStageSelectForStrike(setup, ho.localSlot, ho.starters, ho.stages, false);
			}
		}

		// 1d. In-Match LRAS (L+R+A+START held 15f) & Peer Disconnect 90f Banner -> clean abort to CSS
		if (curState == State::InMatchRollback && !g_abortingToCss.load(std::memory_order_acquire))
		{
			bool startNet = false;
			std::array<bool, 4> activeHuman{};
			{
				std::lock_guard lk(g_mtx);
				startNet = g_activeSetup.startNetSession;
				for (int s = 0; s < 4; ++s)
					activeHuman[s] = g_activeSetup.players[s].active && !g_activeSetup.players[s].isCpu;
			}

			bool fireAbort = g_pendingLrasAbort.exchange(false, std::memory_order_acq_rel);
			const char* abortReason = fireAbort ? "harness LRAS" : nullptr;

			if (!fireAbort && !Rollback::IsResimulating())
			{
				const uint64_t simF = Rollback::GetSimFrame();
				bool lrasHeldNow = false;
				if (startNet)
				{
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					constexpr uint16_t kGcLrasMask = GameCube::BTN_L | GameCube::BTN_R | GameCube::BTN_A | GameCube::BTN_START;
					for (int s = 0; s < 4; ++s)
					{
						if (!activeHuman[s])
							continue;
						if ((gcMaskNow & (1u << s)) != 0u)
						{
							GameCube::PadStatus gc{};
							if (Rollback::TryGetRollbackGCInput(s, gc) && (gc.buttons & kGcLrasMask) == kGcLrasMask)
							{
								lrasHeldNow = true;
								break;
							}
						}
						else
						{
							Rollback::PadInput p{};
							if (Rollback::TryGetRollbackInput(s, p) && (p.buttons & kBtnLrasMask) == kBtnLrasMask)
							{
								lrasHeldNow = true;
								break;
							}
						}
					}
				}
				else
				{
					lrasHeldNow = (g_lastPrimaryHoldCanonical.load(std::memory_order_relaxed) & kBtnLrasMask) == kBtnLrasMask ||
					              (g_lastInMatchVpadHold.load(std::memory_order_relaxed) & kBtnLrasMask) == kBtnLrasMask;
				}
				std::lock_guard lk(g_mtx);
				if (startNet && !g_activeSetup.pauseEnabled && !lrasHeldNow)
				{
					const int ls = std::clamp(g_activeHandover.localSlot, 0, 3);
					bool plusNow = false;
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					if ((gcMaskNow & (1u << ls)) != 0u)
					{
						GameCube::PadStatus gc{};
						plusNow = Rollback::TryGetRollbackGCInput(ls, gc) && (gc.buttons & GameCube::BTN_START) != 0u;
					}
					else
					{
						Rollback::PadInput p{};
						plusNow = Rollback::TryGetRollbackInput(ls, p) && (p.buttons & 0x0008u) != 0u;
					}
					if (plusNow && !g_prevLocalNetPlus)
						g_pauseQuitHintFrames.store(180, std::memory_order_release);
					g_prevLocalNetPlus = plusNow;
				}
				else if (lrasHeldNow)
				{
					g_prevLocalNetPlus = true;
				}
				if (!startNet || simF != g_lrasLastSimFrame)
				{
					g_lrasLastSimFrame = simF;
					if (lrasHeldNow)
						++g_lrasHoldFrames;
					else
						g_lrasHoldFrames = 0;
					if (g_lrasHoldFrames >= 15)
					{
						fireAbort = true;
						abortReason = "L+R+A+START held 15 frames";
					}
				}
			}

			bool isDesyncAbort = false;
			if (!fireAbort && startNet)
			{
				const auto netHud = Rollback::GetNetHudMetrics();
				const bool testDesync = g_testDesyncTrigger.exchange(false, std::memory_order_acq_rel);
				const bool desyncNow = (netHud.desyncs > 0) || testDesync;
				{
					std::lock_guard lk(g_mtx);
					if (desyncNow && !g_desyncDetectedInGame)
					{
						g_desyncDetectedInGame = true;
						g_desyncCountdownFrames = 90;
						++g_desyncRecoveryCount;
						cemuLog_log(LogType::Force, "[Smash4Online] In-game desync detected (netDesyncs={}, test={}, recoveryCount={}) — displaying banner for 90 frames",
							static_cast<unsigned long long>(netHud.desyncs), testDesync ? 1 : 0, g_desyncRecoveryCount);
					}
					if (g_desyncDetectedInGame)
					{
						if (g_desyncCountdownFrames > 0)
							--g_desyncCountdownFrames;
						if (g_desyncCountdownFrames <= 0)
						{
							fireAbort = true;
							isDesyncAbort = true;
							abortReason = "in-game desync detected (90f banner elapsed)";
						}
					}
				}
				if (!fireAbort)
				{
					const bool disc = netHud.peerDisconnected || (netHud.stallMs > 5000);
					std::lock_guard lk(g_mtx);
					if (disc && !g_peerDisconnectedLatched)
					{
						g_peerDisconnectedLatched = true;
						g_disconnectCountdownFrames = 90;
						cemuLog_log(LogType::Force, "[Smash4Online] Opponent disconnected (peerDisc={}, stallMs={}) — displaying banner for 90 frames",
							netHud.peerDisconnected ? 1 : 0, netHud.stallMs);
					}
					if (g_peerDisconnectedLatched)
					{
						if (g_disconnectCountdownFrames > 0)
							--g_disconnectCountdownFrames;
						if (g_disconnectCountdownFrames <= 0)
						{
							fireAbort = true;
							abortReason = "opponent disconnect timeout (90f banner elapsed)";
						}
					}
				}
			}

			if (fireAbort)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Clean match abort triggered ({}) — setting MeleePause abort flags & returning to CSS",
					abortReason ? abortReason : "abort");
				g_abortingToCss.store(true, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_loggedLrasFadeAbort.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
				const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
				if (bc >= 0x10000000u)
					ApplyMeleeAbortFlags(bc);
				bool replayStage = false;
				uint16_t curStageId = 1u;
				bool rankedNow = false;
				uint32_t gameNumNow = 1u;
				uint32_t recCount = 0u;
				{
					std::lock_guard lk(g_mtx);
					g_activeSetup.saltyRunback = false;
					g_pendingSaltyRunback = false;
					curStageId = g_activeSetup.stageId;
					rankedNow = g_activeSetup.rankedMode;
					gameNumNow = std::max<uint32_t>(1u, g_activeGameNumber);
					recCount = g_desyncRecoveryCount;
					replayStage = isDesyncAbort && (rankedNow || g_inRoomSessionMode) && (recCount < 3u);
					if (replayStage)
					{
						g_pendingBo3NextGame = true;
						g_pendingClearHandoverOnReturn = false;
					}
					else
					{
						g_pendingBo3NextGame = false;
						g_pendingClearHandoverOnReturn = true;
					}
					g_pendingReturnToCss = true;
					g_abortReturnDeadlineFrame = bootFrame + 300;
				}
				if (isDesyncAbort && BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					if (replayStage)
					{
						BrawlOnlineCore::StageSetupOnGameDesyncRestart(curStageId);
					}
					else if (rankedNow)
					{
						BrawlOnlineCore::ReportedGameResult rep{};
						rep.end = 3u;
						rep.game = gameNumNow;
						rep.stageId = curStageId;
						rep.frames = static_cast<uint32_t>(Rollback::GetSimFrame());
						rep.cancelled = (recCount >= 3u);
						BrawlOnlineCore::RankedOnGameResult(rep);
					}
				}
			}
		}

		// Safety fallback: if LRAS/disconnect abort hasn't reached CSS within 300 frames, force scene replace!
		if (curState == State::ReturningToCss && g_abortingToCss.load(std::memory_order_acquire))
		{
			bool forceReplace = false;
			{
				std::lock_guard lk(g_mtx);
				if (g_abortReturnDeadlineFrame > 0 && bootFrame >= g_abortReturnDeadlineFrame)
				{
					g_abortReturnDeadlineFrame = 0;
					forceReplace = true;
				}
			}
			if (forceReplace)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Abort return fallback: forcing scene replace to MeleeLocalSequenceScene");
				g_pendingReplaceSceneNameVa.store(kVaMeleeLocalSeqSceneName, std::memory_order_release);
			}
		}

		// 2. Automated self-test driver (CEMU_SMASH4_GP_TEST=1):
		//    Game 1 -> BaseSnapshot restore -> LaunchMelee -> OnSimStart -> 60f hash ->
		//    Game 2 (Salty Runback) -> BaseSnapshot restore -> identical MatchSetup -> 60f hash == Game 1 hash!
		if (g_selfTest.enabled)
		{
			if (g_selfTest.stage == 0 && g_state.load(std::memory_order_relaxed) == State::LocalCssIdle && Rollback::HasBaseSnapshot())
			{
				g_selfTest.stage = 1;
				cemuLog_log(LogType::Force, "[Smash4OnlineTest] Stage 1: Launching Game 1 via BaseSnapshot restore + LaunchMelee");
				RequestMatchLaunch(BuildSelfTestSetup());
			}
			else if (g_selfTest.stage == 2 && g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				const uint64_t simF = Rollback::GetSimFrame();
				const uint64_t liveFrame = ReadBE32(kVaLiveMatchFrame);
				if (simF > 0 && (simF % 30 == 0))
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 progress: simFrame={} liveFrame={}", simF, liveFrame);
				if (simF >= 90)
				{
					g_selfTest.game1HashAt60 = Rollback::GetCurrentMatchRamHash();
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 reached simFrame={} (liveFrame={}) RAM hash=0x{:016x} — triggering Salty Runback (Game 2)",
						simF, liveFrame, g_selfTest.game1HashAt60);
					g_selfTest.stage = 3;
					RequestMatchLaunch(BuildSelfTestSetup());
				}
			}
			else if (g_selfTest.stage == 4 && g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				const uint64_t simF = Rollback::GetSimFrame();
				const uint64_t liveFrame = ReadBE32(kVaLiveMatchFrame);
				if (simF > 0 && (simF % 30 == 0))
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 2 progress: simFrame={} liveFrame={}", simF, liveFrame);
				if (simF >= 90)
				{
					g_selfTest.game2HashAt60 = Rollback::GetCurrentMatchRamHash();
					const bool exactMatch = (g_selfTest.game1HashAt60 == g_selfTest.game2HashAt60);
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] COMPLETE: Game 1 hash=0x{:016x} vs Game 2 hash=0x{:016x} -> {}!",
						g_selfTest.game1HashAt60, g_selfTest.game2HashAt60,
						exactMatch ? "BIT-EXACT MATCH (0 DRIFT ACROSS SALTY RUNBACK)" : "MISMATCH");
					g_selfTest.stage = 5;
					Rollback::DisengageGameplayMatchRollback();
					g_state.store(State::LocalCssIdle, std::memory_order_release);
					if (const char* ae = std::getenv("CEMU_ROLLBACK_TEST_AUTOEXIT"); ae && ae[0] && ae[0] != '0')
					{
						cemuLog_waitForFlush();
						std::_Exit(exactMatch ? 0 : 1);
					}
				}
			}
		}

		// 3. Process pending Match Launch (or Salty Runback) via atomic BaseSnapshot restore!
		bool doLaunch = false;
		MatchSetup nextSetup{};
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingLaunch)
			{
				g_pendingLaunch = false;
				nextSetup = g_queuedSetup;
				doLaunch = true;
			}
			else if (g_pendingSaltyRunback)
			{
				g_pendingSaltyRunback = false;
				g_activeSetup.matchSeed += 0x9E3779B97F4A7C15ULL;
				nextSetup = g_activeSetup;
				doLaunch = true;
			}
		}
		if (doLaunch)
		{
			if (Rollback::RestoreBaseSnapshot(coreIndex))
			{
				{
					std::lock_guard lk(g_mtx);
					if (g_baseSnapshotSeqSceneThis >= 0x10000000u)
						g_seqSceneThis = g_baseSnapshotSeqSceneThis;
					if (g_baseSnapshotSceneMgrThis >= 0x10000000u)
						g_sceneMgrThis = g_baseSnapshotSceneMgrThis;
					g_cssSceneThis = g_baseSnapshotCssSceneThis;
					g_panelNothingCtrWidgets.fill(0u);
					g_panelNothingCtrCount = 0u;
					g_panelWinWidgets.fill(0u);
					g_panelWinCount = 0u;
					g_panelNametagObj.fill(0u);
					g_panelLumenDoc = 0u;
					g_activeSetup = nextSetup;
					g_activeMatchSeedAtomic.store(nextSetup.matchSeed, std::memory_order_release);
					g_desyncDetectedInGame = false;
					g_desyncCountdownFrames = 0;
					g_prevLocalNetPlus = false;
					g_pendingOnSimStartEngage = false;
					g_unpausedTickCount = 0;
					g_pendingReturnToCss = false;
				}
				g_btn08Widget.store(0u, std::memory_order_release);
				g_inNativeRuleFlow.store(false, std::memory_order_release);
				g_pendingEnterStageSelect.store(false, std::memory_order_release);
				g_abortingToCss.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_pendingForceLaunchGuest.store(true, std::memory_order_release);
				g_state.store(State::LaunchingMatch, std::memory_order_release);
				if (g_selfTest.enabled)
				{
					const uint64_t prThr = coreinit::Rollback_HashThreads();
					if (g_selfTest.stage == 1)
						g_selfTest.game1ThrPostRestore = prThr;
					else if (g_selfTest.stage == 3)
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Post-RestoreBaseSnapshot: thr=0x{:016x} (g1=0x{:016x}) {}",
							prThr, g_selfTest.game1ThrPostRestore, prThr == g_selfTest.game1ThrPostRestore ? "EXACT" : "DIFF!");
				}
				cemuLog_log(LogType::Force, "[Smash4Online] BaseSnapshot restored — armed guest LaunchMelee transition (stage={}, seed=0x{:016x})",
					nextSetup.stageId, nextSetup.matchSeed);
			}
			return;
		}

		// 4. Process BattleScene::OnSimStart -> Engage Frame-0 Gameplay Rollback!
		bool doEngage = false;
		bool startNet = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingOnSimStartEngage)
			{
				g_pendingOnSimStartEngage = false;
				doEngage = true;
				startNet = g_activeSetup.startNetSession;
			}
		}
		if (doEngage)
		{
			if (Rollback::EngageGameplayMatchRollback(coreIndex, startNet))
			{
				g_state.store(State::InMatchRollback, std::memory_order_release);
				if (g_selfTest.enabled)
				{
					const uint64_t h0 = Rollback::GetCurrentMatchRamHash();
					const uint64_t th0 = coreinit::Rollback_HashThreads();
					const uint64_t vc0 = Rollback::GetVirtualCycles();
					if (g_selfTest.stage == 1)
					{
						g_selfTest.stage = 2;
						g_selfTest.game1HashAt0 = h0;
						g_selfTest.game1ThrAt0 = th0;
						g_selfTest.game1VcycAt0 = vc0;
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 OnSimStart: ram=0x{:016x} thr=0x{:016x} vcyc={}",
							h0, th0, vc0);
					}
					else if (g_selfTest.stage == 3)
					{
						g_selfTest.stage = 4;
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 2 OnSimStart: ram=0x{:016x} (g1=0x{:016x}) thr=0x{:016x} (g1=0x{:016x}) vcyc={} (g1={}) {}",
							h0, g_selfTest.game1HashAt0, th0, g_selfTest.game1ThrAt0, vc0, g_selfTest.game1VcycAt0,
							(h0 == g_selfTest.game1HashAt0 && th0 == g_selfTest.game1ThrAt0 && vc0 == g_selfTest.game1VcycAt0) ? "EXACT" : "DIFF!");
					}
				}
				cemuLog_log(LogType::Force, "[Smash4Online] Frame-0 Gameplay Rollback ENGAGED (net={}, liveFrame={})",
					startNet ? 1 : 0, ReadBE32(kVaLiveMatchFrame));
				if (startNet && BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					std::string mid;
					uint32_t gnum = 1;
					MatchSetup curSetup{};
					{
						std::lock_guard lk(g_mtx);
						mid = g_activeMatchId.empty() ? "smash4-match" : g_activeMatchId;
						gnum = ++g_activeGameNumber;
						curSetup = g_activeSetup;
					}
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					picojson::object info;
					info["matchId"] = picojson::value(mid);
					info["game"] = picojson::value(static_cast<double>(gnum));
					info["stageId"] = picojson::value(static_cast<double>(curSetup.stageId));
					info["stockCount"] = picojson::value(static_cast<double>(curSetup.stockCount));
					info["timeMinutes"] = picojson::value(static_cast<double>(curSetup.timeMinutes));
					BrawlOnlineCore::ReplaySessionMeta rmeta{};
					rmeta.matchId = mid;
					rmeta.gameNumber = gnum;
					rmeta.infoJson = picojson::value(info).serialize();
					rmeta.setupJson = SerializeMatchSetupJson(curSetup, gcMaskNow);
					rmeta.listed = true;
					if (!BrawlOnlineCore::ReplayBeginGame(rmeta))
						BrawlOnlineCore::SpectateBeginGame(mid, gnum, true);
				}
			}
			return;
		}

		// 5. Process clean Return-to-CSS disengage!
		bool doReturn = false;
		bool bo3NextGame = false;
		bool clearHandover = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingReturnToCss)
			{
				g_pendingReturnToCss = false;
				doReturn = true;
				bo3NextGame = g_pendingBo3NextGame && (!g_abortingToCss.load(std::memory_order_relaxed) || g_desyncDetectedInGame);
				clearHandover = g_pendingClearHandoverOnReturn || (g_abortingToCss.load(std::memory_order_relaxed) && !bo3NextGame);
				g_pendingBo3NextGame = false;
				g_pendingClearHandoverOnReturn = false;
			}
		}
		if (doReturn)
		{
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				Rollback::FlushReplayRecording();
				const uint32_t lastF = static_cast<uint32_t>(Rollback::GetSimFrame());
				picojson::object endObj;
				endObj["aborted"] = picojson::value(g_abortingToCss.load(std::memory_order_relaxed));
				endObj["lastFrame"] = picojson::value(static_cast<double>(lastF));
				BrawlOnlineCore::ReplayEndGame(picojson::value(endObj).serialize(), lastF);
				BrawlOnlineCore::SpectateEndGame();
				if (!bo3NextGame)
					BrawlOnlineCore::NotifyMatchSessionEnded();
			}
			const auto netMetricsRet = Rollback::GetNetHudMetrics();
			{
				std::lock_guard lk(g_mtx);
				g_roomLocalReady = false;
				if (g_peerDisconnectedLatched && !g_inRoomSessionMode)
				{
					const std::string oppName = !g_directOpponentName.empty() ? g_directOpponentName
						: (!g_rankedOpponentName.empty() ? g_rankedOpponentName
						: (!netMetricsRet.remoteName.empty() ? netMetricsRet.remoteName : "Opponent"));
					SetTransientCssErrorLocked(oppName + " quit", 5);
				}
				if (bo3NextGame)
				{
					g_pendingReenterStageSelectAfterCss = true;
				}
				else if (clearHandover)
				{
					g_hasActiveHandover = false;
					g_activeHandover = {};
					g_pendingReenterStageSelectAfterCss = false;
				}
			}
			if (!bo3NextGame && clearHandover && BrawlOnlineCore::IsAvailable() && g_coreInited)
				BrawlOnlineCore::StageSetupEnd();
			Rollback::DisengageGameplayMatchRollback();
			g_state.store(State::ReturningToCss, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4Online] Gameplay Rollback DISENGAGED — returning to CSS (bo3Next={}, clearHo={})",
				bo3NextGame ? 1 : 0, clearHandover ? 1 : 0);
		}
	}

	void Shutdown()
	{
		FlushPendingSavedPick();
		CloseS4ssSocket();
		CloseS4pgSocket();
		CloseS4cpSocket();
		RestoreOfflineRulesIfSaved();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_inNativeRuleFlow.store(false, std::memory_order_release);
		g_pendingOpenNativeRules.store(false, std::memory_order_release);
		g_nativePopupOpen.store(false, std::memory_order_release);
		g_pendingCloseNativePopup.store(false, std::memory_order_release);
		ClearNativeRuleMsbtOverrides();
		if (g_coreInited)
		{
			BrawlOnlineCore::Shutdown();
			g_coreInited = false;
		}
		g_enabled.store(false, std::memory_order_release);
		g_eligible.store(false, std::memory_order_release);
		g_state.store(State::Disabled, std::memory_order_release);
	}
} // namespace Smash4Online
