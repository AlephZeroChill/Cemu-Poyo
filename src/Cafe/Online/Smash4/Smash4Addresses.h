#pragma once

// Verified Super Smash Bros. for Wii U (USA Update v304 / v1.1.7, RPX hash 0xC80DD694)
// guest virtual addresses, 4-instruction big-endian signatures (sig4), CODE_CAVE scratch
// layouts, and canonical fighter/button constants.
//
// Isolating all version-specific addresses here keeps Smash4Online modules ready for
// future EUR / JPN version tables without touching game/UI logic.

#include <array>
#include <cstdint>

namespace Smash4Online::Addresses
{
	// Super Smash Bros. for Wii U (USA Update v304 / v1.1.7)
	constexpr uint64_t kSmash4UsaTitleId = 0x0005000010144F00ULL;
	constexpr uint32_t kSmash4UsaV304RpxHash = 0xC80DD694u;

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
		// Online Training / Waiting Room (PracticeScene) while queuing for Unranked/Ranked
		{ 0x02FDC244u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "PracticeSceneCtrl::updateMatchState", false },
		{ 0x033B9DD4u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }, "SceneManager::replaceSceneIfNamed", false },
		{ 0x030CB384u, { 0x39800000u, 0x91830008u, 0x99830010u, 0x9183000Cu }, "StateQueue::clear", false },
		{ 0x030CB3D0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "StateQueue::push", false },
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

	// Verified USA v304 guest RAM addresses & function VAs
	constexpr uint32_t kVaSceneManagerReplaceScene = 0x033B9F18u;
	constexpr uint32_t kVaSceneManagerReplaceIfNamed = 0x033B9DD4u;
	constexpr uint32_t kVaSceneManagerPushScene = 0x033BA034u;
	constexpr uint32_t kVaSceneManagerPopScene = 0x033BA150u;
	constexpr uint32_t kVaSceneRequestSetName = 0x033FD92Cu;
	constexpr uint32_t kVaStateQueueClear = 0x030CB384u;
	constexpr uint32_t kVaStateQueuePush = 0x030CB3D0u;
	constexpr uint32_t kVaPracticeSceneUpdateMatchState = 0x02FDC244u;
	constexpr uint32_t kVaPracticeSceneName = 0x10020F70u;
	constexpr uint32_t kVaSystemIngameCallSceneName = 0x10020F80u;
	constexpr uint32_t kVaStageInit1 = 0x03014638u;
	constexpr uint32_t kVaStageInit2 = 0x03014E28u;
	constexpr uint32_t kVaStageSetPractice = 0x03014D3Cu;
	constexpr uint32_t kVaStageInit3 = 0x03020B80u;
	constexpr uint32_t kVaMatchFrameCounter = 0x10470D14u;
	constexpr uint32_t kVaFighterForceWaitFromEntry = 0x02E47F70u;
	constexpr uint32_t kVaFighterEnableControls = 0x02E48080u;
	constexpr uint32_t kVaFighterSetActive = 0x02E49F94u;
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
	constexpr uint32_t kVaGlobalModeId = 0x104882A8u; // appState + 0x68; 0x01 = Regular 4P Smash, 0x31 = Special Smash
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

	// Canonical Smash 4 USA v304 ui_character_db.bin IDs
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
} // namespace Smash4Online::Addresses
