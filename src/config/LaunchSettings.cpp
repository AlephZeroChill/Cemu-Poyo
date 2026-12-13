#include "LaunchSettings.h"

#include "util/helpers/helpers.h"
#include "Cafe/Account/Account.h"

#include "Cafe/OS/libs/coreinit/coreinit.h"

#include "boost/program_options.hpp"

#include "config/ActiveSettings.h"
#include "config/NetworkSettings.h"
#include "util/crypto/aes128.h"

#include "Cafe/Filesystem/FST/FST.h"
#include "Cafe/TitleList/TitleId.h"
#include "util/helpers/StringHelpers.h"

void requireConsole();

std::optional<int> LaunchSettings::HandleCommandline(const wchar_t* lpCmdLine)
{
	#if BOOST_OS_WINDOWS
	const std::vector<std::wstring> args = boost::program_options::split_winmain(lpCmdLine);
	return HandleCommandline(args);
	#else
	cemu_assert_unimplemented();
	return 1;
	#endif
}

std::optional<int> LaunchSettings::HandleCommandline(int argc, wchar_t* argv[])
{
	std::vector<std::wstring> args;
	args.reserve(argc);
	for(int i = 0; i < argc; ++i)
	{
		args.emplace_back(argv[i]);
	}
	
	return HandleCommandline(args);
}

std::optional<int> LaunchSettings::HandleCommandline(int argc, char* argv[])
{
	std::vector<std::wstring> args;
	args.reserve(argc);
	for(int i = 0; i < argc; ++i)
	{
		args.emplace_back(boost::nowide::widen(argv[i]));
	}
	
	return HandleCommandline(args);
}

std::optional<int> LaunchSettings::HandleCommandline(const std::vector<std::wstring>& args)
{
	namespace po = boost::program_options;
	po::options_description desc{ "Launch options" };
	desc.add_options()
		("help,h", "This help screen")
		("version,v", "Displays the version of Cemu")
#if !BOOST_OS_WINDOWS
		("verbose", "Log to stdout")
#endif

		("game,g", po::wvalue<std::wstring>(), "Path of game to launch")
		("title-id,t", po::value<std::string>(), "Title ID of the title to be launched (overridden by --game)")
		("mlc,m", po::wvalue<std::wstring>(), "Custom mlc folder location")

		("fullscreen,f", po::value<bool>()->implicit_value(true), "Launch games in fullscreen mode")
		("ud,u", po::value<bool>()->implicit_value(true), "Render output upside-down")

		("account,a", po::value<std::string>(), "Persistent id of account")

		("cos-mounts", po::wvalue<std::vector<std::wstring>>()->composing(), "A series of mounts in the form of: (path on host:path within emulated system, e.g. `/tmp:/vol/temporary/`)")
		("forward-console-logging", "Forward OSReport, OSConsoleWrite, etc. to stdout/stderr.")
		("cos-argstr", po::value<std::string>(), "A custom argstr ('file.rpx ....') that overrides the arguments to the first RPX that is launched, and will be unset after the first launch.")

		("force-interpreter", po::value<bool>()->implicit_value(true), "Force interpreter CPU emulation, disables recompiler. Useful for debugging purposes where you want to get accurate memory accesses and stack traces.")
		("force-multicore-interpreter", po::value<bool>()->implicit_value(true), "Force multi-core interpreter CPU emulation, disables recompiler. Only useful for getting stack traces, but slightly faster than the single-core interpreter mode.")
		("enable-gdbstub", po::value<bool>()->implicit_value(true), "Enable GDB stub to debug executables inside Cemu using an external debugger")
		("open-debugger", po::value<bool>()->implicit_value(true), "Open the PPC debugger window on startup")

		("user-dir", po::wvalue<std::wstring>(), "BrawlOnline User directory containing Online/{user.json,mods-request.json,mods-room.json}")
		("online-dir", po::wvalue<std::wstring>(), "Direct path to BrawlOnline Online directory (overrides --user-dir/Online)")
		("mods-room", po::value<std::string>(), "BrawlOnline --mods-room JSON payload (host or join an Other Games room)")
		("machine-session", po::value<std::string>(), "BrawlOnline whole-machine rollback session JSON payload (direct 2-4P P2P)")
		("harness-port", po::value<int>(), "Start BrawlOnline v1 JSON-over-TCP automation harness on 127.0.0.1:<port>")
		("mm-host", po::value<std::string>(), "BrawlOnline matchmaking server host (default mm.brawlonline.net)")
		("mm-port", po::value<int>(), "BrawlOnline matchmaking server UDP/ENet port (default 43113)")
		("use-dev-server", po::value<bool>()->implicit_value(true), "Use local dev BrawlOnline server (127.0.0.1:43113)")
		("input-delay", po::value<int>(), "Rollback input delay in frames (0-9)")
		("resim-opt", po::value<int>(), "Game-specific resim optimization level (0=off, 1=exact visuals, 2=aggressive ResimHide)")
		("rollback-netplay", po::value<bool>()->implicit_value(true), "Enable deterministic rollback + Poyo mode for netplay/harness sessions")
		("boot-to-css", po::value<bool>()->implicit_value(true), "Apply game-specific fast-boot patch to skip intro movie/menus straight to Character Select (e.g. Smash 4 v1.1.7; also defaults competitive rules unless --competitive-rules=false)")
		("competitive-rules", po::value<bool>()->implicit_value(true), "Default match rules to standard competitive singles (Smash 4 v1.1.7: 2 Stock, 6:00, Items Off, Pause Off, Custom Fighters Off, Team Attack On; auto-enabled with --boot-to-css)")
		("mute-audio", po::value<bool>()->implicit_value(true), "Mute host audio output (auto-enabled with --harness-port unless PPR_HARNESS_AUDIO=1)")
		("log-file", po::wvalue<std::wstring>(), "Write Cemu log output to a custom file path");

	po::options_description hidden{ "Hidden options" };
	hidden.add_options()
		("nsight", po::value<bool>()->implicit_value(true), "NSight debugging options")
		("legacy", po::value<bool>()->implicit_value(true), "Intel legacy graphic mode")
		("ppcrec-lower-addr", po::value<std::string>(), "For debugging: Lower address allowed for PPC recompilation")
		("ppcrec-upper-addr", po::value<std::string>(), "For debugging: Upper address allowed for PPC recompilation");

	po::options_description extractor{ "Extractor tool" };
	extractor.add_options()
		("extract,e", po::wvalue<std::wstring>(), "Path to WUD or WUX file for extraction")
		("path,p", po::value<std::string>(), "Path of file to extract (for example meta/meta.xml)")
		("output,o", po::wvalue<std::wstring>(), "Output path for extracted file.");
	
	po::options_description all;
	all.add(desc).add(hidden).add(extractor);

	po::options_description visible;
	visible.add(desc).add(extractor);

	try
	{
		po::wcommand_line_parser parser{ args };
		parser.allow_unregistered().options(all).style(po::command_line_style::allow_long | po::command_line_style::allow_short | po::command_line_style::allow_dash_for_short | po::command_line_style::case_insensitive |
			po::command_line_style::long_allow_next |
			po::command_line_style::short_allow_next |
			po::command_line_style::allow_long_disguise);

		const auto parsed_options = parser.run();

		po::variables_map vm;
		po::store(parsed_options, vm);
		notify(vm);

		if (vm.count("help"))
		{
			requireConsole();
			std::cout << visible << std::endl;
			return 0; // exit in main
		}
		if (vm.count("version"))
		{
			requireConsole();
			std::string versionStr;
#if EMULATOR_VERSION_PATCH == 0
			versionStr = fmt::format("{}.{}{}", EMULATOR_VERSION_MAJOR, EMULATOR_VERSION_MINOR, EMULATOR_VERSION_SUFFIX);
#else
			versionStr = fmt::format("{}.{}-{}{}", EMULATOR_VERSION_MAJOR, EMULATOR_VERSION_MINOR, EMULATOR_VERSION_PATCH, EMULATOR_VERSION_SUFFIX);
#endif
			std::cout << versionStr << std::endl;
			return 0; // exit in main
		}

		if (vm.count("verbose"))
			s_verbose = true;

		if (vm.count("game"))
		{
			std::wstring tmp = vm["game"].as<std::wstring>();
			// workaround for boost command_line_parser not trimming token for short name parameters despite short_allow_adjacent
			if (tmp.size() > 0 && tmp.front() == '=')
				tmp.erase(tmp.begin()+0);
			
			s_load_game_file = tmp;
		}
        if (vm.count("title-id"))
        {
            auto titleParam = vm["title-id"].as<std::string>();
            try {
                if (titleParam.starts_with('='))
                    titleParam.erase(titleParam.begin());
            	TitleId titleId{};
            	if (!TitleIdParser::ParseFromStr(titleParam, titleId))
            		std::cerr << "Invalid title id format";
                s_load_title_id = titleId;
            }
            catch (std::invalid_argument const& e)
            {
                std::cerr << "Expected title_param ID as an unsigned 64-bit hexadecimal string\n";
            }
        }
			
		if (vm.count("mlc"))
		{
			std::wstring tmp = vm["mlc"].as<std::wstring>();
			// workaround for boost command_line_parser not trimming token for short name parameters despite short_allow_adjacent
			if (tmp.size() > 0 && tmp.front() == '=')
				tmp.erase(tmp.begin() + 0);

			s_mlc_path = tmp;
		}

		if (vm.count("account"))
		{
			const auto id = ConvertString<uint32>(vm["account"].as<std::string>(), 16);
			if (id >= Account::kMinPersistendId)
				s_persistent_id = id;
		}
		
		if (vm.count("fullscreen"))
			s_fullscreen = vm["fullscreen"].as<bool>();
		if (vm.count("ud"))
			s_render_upside_down = vm["ud"].as<bool>();
		
		if (vm.count("nsight"))
			s_nsight_mode = vm["nsight"].as<bool>();

		if(vm.count("force-interpreter"))
			s_force_interpreter = vm["force-interpreter"].as<bool>();

		if(vm.count("force-multicore-interpreter"))
			s_force_multicore_interpreter = vm["force-multicore-interpreter"].as<bool>();
		
		if (vm.count("enable-gdbstub"))
			s_enable_gdbstub = vm["enable-gdbstub"].as<bool>();

		if (vm.count("open-debugger"))
			s_open_debugger = vm["open-debugger"].as<bool>();

		if (vm.count("user-dir"))
		{
			std::wstring tmp = vm["user-dir"].as<std::wstring>();
			if (!tmp.empty() && tmp.front() == L'=')
				tmp.erase(tmp.begin());
			s_brawlonline_user_dir = tmp;
		}
		else if (const char* envUser = std::getenv("CEMU_BRAWLONLINE_USER_DIR"); envUser && envUser[0])
		{
			s_brawlonline_user_dir = fs::path(boost::nowide::widen(envUser));
		}

		if (vm.count("online-dir"))
		{
			std::wstring tmp = vm["online-dir"].as<std::wstring>();
			if (!tmp.empty() && tmp.front() == L'=')
				tmp.erase(tmp.begin());
			s_brawlonline_online_dir = tmp;
		}
		else if (const char* envOnline = std::getenv("CEMU_BRAWLONLINE_ONLINE_DIR"); envOnline && envOnline[0])
		{
			s_brawlonline_online_dir = fs::path(boost::nowide::widen(envOnline));
		}

		if (vm.count("mods-room"))
			s_mods_room_json = vm["mods-room"].as<std::string>();
		else if (const char* envMods = std::getenv("PPR_MODS_ROOM"); envMods && envMods[0])
			s_mods_room_json = envMods;

		if (vm.count("machine-session"))
			s_machine_session_json = vm["machine-session"].as<std::string>();
		else if (const char* envMach = std::getenv("PPR_MACHINE_SESSION"); envMach && envMach[0])
			s_machine_session_json = envMach;

		if (vm.count("harness-port"))
		{
			const int p = vm["harness-port"].as<int>();
			if (p > 0 && p <= 65535)
				s_harness_port = static_cast<uint16>(p);
		}
		else if (const char* envHp = std::getenv("PPR_HARNESS_PORT"); envHp && envHp[0])
		{
			const int p = std::atoi(envHp);
			if (p > 0 && p <= 65535)
				s_harness_port = static_cast<uint16>(p);
		}

		if (vm.count("mm-host"))
			s_mm_host = vm["mm-host"].as<std::string>();
		else if (const char* envMmHost = std::getenv("CEMU_MM_HOST"); envMmHost && envMmHost[0])
			s_mm_host = envMmHost;

		if (vm.count("mm-port"))
		{
			const int p = vm["mm-port"].as<int>();
			if (p > 0 && p <= 65535)
				s_mm_port = static_cast<uint16>(p);
		}
		else if (const char* envMmPort = std::getenv("CEMU_MM_PORT"); envMmPort && envMmPort[0])
		{
			const int p = std::atoi(envMmPort);
			if (p > 0 && p <= 65535)
				s_mm_port = static_cast<uint16>(p);
		}

		if (vm.count("use-dev-server"))
			s_use_dev_server = vm["use-dev-server"].as<bool>();

		if (vm.count("input-delay"))
		{
			const int d = vm["input-delay"].as<int>();
			if (d >= 0 && d <= 9)
				s_input_delay = d;
		}

		if (vm.count("resim-opt"))
			s_resim_opt_level = vm["resim-opt"].as<int>();

		if (vm.count("rollback-netplay"))
			s_rollback_netplay = vm["rollback-netplay"].as<bool>();

		if (vm.count("boot-to-css"))
			s_boot_to_css = vm["boot-to-css"].as<bool>();
		else if (const char* envCss = std::getenv("CEMU_SMASH4_BOOT_CSS"); envCss && envCss[0] && envCss[0] != '0')
			s_boot_to_css = true;

		if (vm.count("competitive-rules"))
			s_competitive_rules = vm["competitive-rules"].as<bool>();
		else if (const char* envComp = std::getenv("CEMU_SMASH4_COMPETITIVE_RULES"); envComp && envComp[0])
			s_competitive_rules = (envComp[0] != '0');
		else
			s_competitive_rules = s_boot_to_css;

		if (vm.count("mute-audio"))
			s_mute_audio = vm["mute-audio"].as<bool>();
		else if (s_harness_port.has_value())
		{
			// BrawlOnline harness contract: audio muted by default unless PPR_HARNESS_AUDIO=1.
			const char* ha = std::getenv("PPR_HARNESS_AUDIO");
			s_mute_audio = !(ha && ha[0] && ha[0] != '0');
		}

		if (vm.count("log-file"))
		{
			std::wstring tmp = vm["log-file"].as<std::wstring>();
			if (!tmp.empty() && tmp.front() == L'=')
				tmp.erase(tmp.begin());
			s_log_file = tmp;
		}

		if (vm.count("forward-console-logging"))
		{
			requireConsole();
			s_forward_console_logging = true;
		}

		if (vm.count("cos-argstr")) {
			std::string potential_argstr = vm["cos-argstr"].as<std::string>();

			// Validate our first argument has a '.rpx'; this is a requirement of COS.
			size_t space_pos = potential_argstr.find(' ');
			std::string_view first_arg = (space_pos == std::string_view::npos) ? std::string_view(potential_argstr) : std::string_view(potential_argstr).substr(0, space_pos);
			if (first_arg.length() < 4 || first_arg.substr(first_arg.length() - 4) != ".rpx") {
				std::cout << "--cos-argstr's first argument _must_ be a filename that ends in '.rpx'." << std::endl;
				return 1;
			}
			s_cos_argstr = potential_argstr;
		}

		if (vm.count("cos-mounts"))
		{
			for (const auto& argument : vm["cos-mounts"].as<std::vector<std::wstring>>())
			{
				sint32 winDriveColonOffset = 0;
#if BOOST_OS_WINDOWS
				// on Windows a path may start with \\?\C:\ or C:\ (where C can be an arbitrary drive letter), but the delimiter is also a colon, so filter out the drive colon
				static const std::wregex winDrivePrefixRegex(LR"(^(?:\\\\\?\\)?[A-Za-z]:)");
				std::wsmatch winDrivePrefixMatch;
				if (std::regex_search(argument, winDrivePrefixMatch, winDrivePrefixRegex))
					winDriveColonOffset = static_cast<sint32>(winDrivePrefixMatch.length());
#endif
				size_t colonLocation = argument.find(L':', winDriveColonOffset);
				if (colonLocation == std::wstring::npos)
				{
					std::cerr << "Argument for a mount expects to be in the format: `path on host:path in emulated system`, was not: `" << boost::nowide::narrow(argument) << "`\n";
					continue;
				}

				s_cos_mounts[argument.substr(0, colonLocation)] = argument.substr(colonLocation + 1);
			}
		}

		std::wstring extract_path, log_path;
		std::string output_path;
		if (vm.count("extract"))
			extract_path = vm["extract"].as<std::wstring>();
		if (vm.count("path"))
			output_path = vm["path"].as<std::string>();
		if (vm.count("output"))
			log_path = vm["output"].as<std::wstring>();

		// recompiler range limit for debugging
		if (vm.count("ppcrec-lower-addr"))
		{
			uint32 addr = (uint32)StringHelpers::ToInt64(vm["ppcrec-lower-addr"].as<std::string>());
			ppcRec_limitLowerAddr = addr;
		}
		if (vm.count("ppcrec-upper-addr"))
		{
			uint32 addr = (uint32)StringHelpers::ToInt64(vm["ppcrec-upper-addr"].as<std::string>());
			ppcRec_limitUpperAddr = addr;
		}
		if(ppcRec_limitLowerAddr != 0 && ppcRec_limitUpperAddr != 0)
			cemuLog_log(LogType::Force, "PPCRec range limited to 0x{:08x}-0x{:08x}", ppcRec_limitLowerAddr, ppcRec_limitUpperAddr);

		if(!extract_path.empty())
		{
			ExtractorTool(extract_path, output_path, log_path);
			return 0;
		}

		return std::nullopt;
	}
	catch (const std::exception& ex)
	{
		std::string errorMsg;
		errorMsg.append("Error while trying to parse command line parameter:\n");
		errorMsg.append(ex.what());
		std::cout << errorMsg << std::endl;
		return 1;
	}
	
}

bool LaunchSettings::HasBrawlOnlineRollbackMode()
{
	return s_rollback_netplay || s_mods_room_json.has_value() || s_machine_session_json.has_value();
}

bool LaunchSettings::ExtractorTool(std::wstring_view wud_path, std::string_view output_path, std::wstring_view log_path)
{
	// extracting requires path of file
	if (output_path.empty())
	{
		requireConsole();
		puts("Cannot extract files because no source path was specified (-p)\n");
		return false;
	}
	// mount wud
	AES128_init();
	FSTVolume* srcVolume = FSTVolume::OpenFromDiscImage(fs::path(wud_path));
	if (!srcVolume)
	{
		requireConsole();
		puts(fmt::format("Unable to open \"%s\"\n", fs::path(wud_path).generic_string()).c_str());
		return false;
	}
	bool fileFound = false;
	std::vector<uint8> fileData = srcVolume->ExtractFile(output_path, &fileFound);
	delete srcVolume;
	if (!fileFound)
	{
		requireConsole();
		puts(fmt::format("Unable to read file \"%s\"\n", output_path).c_str());
		return false;
	}
	// output on console (if no output path was specified)
	if (!log_path.empty())
	{
		try
		{
			fs::path filename(std::wstring{ log_path });

			filename /= boost::nowide::widen(std::string(output_path));
			
			fs::path p = filename;
			p.remove_filename();
			
			fs::create_directories(p);
			std::ofstream file(filename, std::ios::out | std::ios::binary);
			file.write((const char*)fileData.data(), fileData.size());
			file.flush();
			file.close();
		}
		catch (const std::exception& ex)
		{
			cemuLog_log(LogType::Force, "can't write file: {}", ex.what());
			puts(fmt::format("can't write file: %s\n", ex.what()).c_str());
		}
	}
	else
	{
		// output to console
		requireConsole();
		printf("%.*s", (int)fileData.size(), fileData.data());
		fflush(stdout);
	}
	
	return true;
}
