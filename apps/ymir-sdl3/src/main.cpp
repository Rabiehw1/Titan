#include "app/app.hpp"
#include "power-on.h"
#include "app/session.hpp"

#include <util/os_exception_handler.hpp>
#include <ymir/util/thread_name.hpp>

#include <cxxopts.hpp>
#include <fmt/format.h>

#if defined(__APPLE__)
    #include <objc/message.h>
#endif

#ifdef _WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#endif

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

int main(int argc, char **argv) {
    power_on_args(&argc, argv);
#if defined(_WIN32)
    // NOTE: Setting the main thread name on Linux and macOS replaces the process name displayed on tools like `top`.
    util::SetCurrentThreadName("Main thread");
#endif

    bool showHelp = false;
    bool enableAllExceptions = false;
    std::string logsPath;

    app::CommandLineOptions progOpts{};
    cxxopts::Options options("Titan", "Titan - Sega Saturn emulator");
    options.add_options()("d,disc", "Path to Saturn disc image (.ccd, .chd, .cue, .iso, .mds)",
                          cxxopts::value(progOpts.gameDiscPath));
    options.add_options()("p,profile", "Path to profile directory", cxxopts::value(progOpts.profilePath));
    options.add_options()("u,user", "Force user profile",
                          cxxopts::value(progOpts.forceUserProfile)->default_value("false"));
    options.add_options()("h,help", "Display help text", cxxopts::value(showHelp)->default_value("false"));
    options.add_options()("f,fullscreen", "Start in fullscreen mode",
                          cxxopts::value(progOpts.fullScreen)->default_value("false"));
    options.add_options()("P,paused", "Start paused", cxxopts::value(progOpts.startPaused)->default_value("false"));
    options.add_options()("F,fast-forward", "Start in fast-forward mode",
                          cxxopts::value(progOpts.startFastForward)->default_value("false"));
    options.add_options()("D,debug", "Start with debug tracing enabled",
                          cxxopts::value(progOpts.enableDebugTracing)->default_value("false"));
    options.add_options()("logs-path",
                          "Folder for titan.log and last-session.json (default: $TITAN_LOGS, or <profile>/logs "
                          "when --profile is given)",
                          cxxopts::value(logsPath));
    options.add_options()("E,exceptions", "Capture all unhandled exceptions",
                          cxxopts::value(enableAllExceptions)->default_value("false"));
    options.parse_positional({"disc"});
    options.positional_help("path to disc image");
    options.show_positional_help();

#if !Ymir_LOCAL_BUILD
    try {
#endif
        // Arcadia's shared launcher options (README.md, "Launching, logs and releases"):
        // -config_path is Ymir's --profile, -logs_path is --logs-path.
        bool arcadiaProfile = false;
        bool arcadiaLogs = false;
        std::vector<const char *> args(argv, argv + argc);
        for (auto &arg : args) {
            if (std::string_view{arg} == "-config_path" || std::string_view{arg} == "--config_path") {
                arcadiaProfile = true;
                arg = "--profile";
            } else if (std::string_view{arg} == "-logs_path" || std::string_view{arg} == "--logs_path") {
                arcadiaLogs = true;
                arg = "--logs-path";
            }
        }
        auto result = options.parse(static_cast<int>(args.size()), args.data());
        progOpts.launchedByArcadia = arcadiaProfile && arcadiaLogs && !progOpts.gameDiscPath.empty();
        if (showHelp) {
            fmt::println("{}", options.help());
            return 0;
        }

        util::RegisterExceptionHandler(enableAllExceptions);

        // Session files for launchers (README.md, "Launching, logs and releases").
        std::filesystem::path logsDir = std::filesystem::path{std::u8string{logsPath.begin(), logsPath.end()}};
        if (logsDir.empty()) {
#ifdef _WIN32
            // The narrow CRT environment may already have lost characters.
            const DWORD capacity = GetEnvironmentVariableW(L"TITAN_LOGS", nullptr, 0);
            if (capacity > 1) {
                std::wstring value(capacity, L'\0');
                const DWORD length = GetEnvironmentVariableW(L"TITAN_LOGS", value.data(), capacity);
                if (length > 0 && length < capacity) {
                    value.resize(length);
                    logsDir = value;
                }
            }
#else
            if (const char *env = std::getenv("TITAN_LOGS"); env != nullptr && *env != '\0') {
                const std::string s = env;
                logsDir = std::filesystem::path{std::u8string{s.begin(), s.end()}};
            }
#endif
            if (logsDir.empty() && !progOpts.profilePath.empty()) {
                logsDir = progOpts.profilePath / "logs";
            }
        }
        app::session::Start(logsDir);

        auto app = std::make_unique<app::App>();
        const int exitCode = app->Run(progOpts);
        if (exitCode == 0) {
            app::session::Finish();
        } else {
            app::session::Fail("failed", fmt::format("exited with code {}", exitCode));
        }
        return exitCode;
#if !Ymir_LOCAL_BUILD
    } catch (const cxxopts::exceptions::exception &e) {
        std::string msg = fmt::format("Failed to parse arguments: {}", e.what());
        fmt::println("{}", msg);
        app::session::Fail("failed", msg);
        util::ShowFatalErrorDialog(msg.c_str());
        return -1;
    } catch (const std::system_error &e) {
        std::string msg = fmt::format("System error: {}", e.what());
        fmt::println("{}", msg);
        app::session::Fail("crashed", msg);
        util::ShowFatalErrorDialog(msg.c_str());
        return e.code().value();
    } catch (const std::exception &e) {
        std::string msg = fmt::format("Unhandled exception: {}", e.what());
        fmt::println("{}", msg);
        app::session::Fail("crashed", msg);
        util::ShowFatalErrorDialog(msg.c_str());
        return -1;
    #if defined(__APPLE__)
    } catch (id e) {
        SEL sel_reason = sel_registerName("reason");
        id reason = ((id (*)(id, SEL))objc_msgSend)(e, sel_reason); // NSString

        SEL sel_UTF8String = sel_registerName("UTF8String");
        const char *failureReason = ((const char *(*)(id, SEL))objc_msgSend)(reason, sel_UTF8String);
        util::ShowFatalErrorDialog(failureReason);
        return -1;
    #endif
    } catch (...) {
        std::string msg = "Unspecified exception";
        fmt::println("{}", msg);
        app::session::Fail("crashed", msg);
        util::ShowFatalErrorDialog(msg.c_str());
        return -1;
    }
#endif

    return 0;
}
