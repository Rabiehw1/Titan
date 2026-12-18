#include "session.hpp"

#include <ymir/sys/saturn.hpp>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <exception>
#include <fstream>
#include <mutex>
#include <system_error>

#ifdef _WIN32
    #include <io.h>
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <process.h>
    #include <windows.h>
#else
    #include <unistd.h>
#endif

#ifndef Titan_VERSION
    #define Titan_VERSION "unknown"
#endif
#ifndef Titan_COMMIT
    #define Titan_COMMIT ""
#endif

namespace fs = std::filesystem;

namespace app::session {

namespace {

    std::mutex g_lock;
    fs::path g_logsDir;
    std::string g_game;
    std::string g_started;
    std::string g_state;
    std::string g_detail;

    std::string Now() {
        const std::time_t t = std::time(nullptr);
        std::tm tm{};
#ifdef _WIN32
        gmtime_s(&tm, &t);
#else
        gmtime_r(&t, &tm);
#endif
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
        return buf;
    }

    std::string Utf8(const fs::path &p) {
        const auto u = p.u8string();
        return std::string(u.begin(), u.end());
    }

    std::string Quote(const std::string &s) {
        std::string out = "\"";
        for (const unsigned char c : s) {
            switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
            }
        }
        return out + "\"";
    }

    int ProcessId() {
#ifdef _WIN32
        return _getpid();
#else
        return getpid();
#endif
    }

    // Writes last-session.json through a temporary file, so a reader never
    // sees half of it. Called with g_lock held (or from a crash handler).
    void WriteStatus(const std::string &ended) {
        if (g_logsDir.empty()) {
            return;
        }
        const std::string body = "{\n"
                                 "  \"schema\": 1,\n"
                                 "  \"version\": " +
                                 Quote(Titan_VERSION) + ",\n  \"commit\": " + Quote(Titan_COMMIT) +
                                 ",\n  \"pid\": " + std::to_string(ProcessId()) + ",\n  \"started\": " +
                                 Quote(g_started) + ",\n  \"ended\": " + (ended.empty() ? "null" : Quote(ended)) +
                                 ",\n  \"state\": " + Quote(g_state) + ",\n  \"detail\": " + Quote(g_detail) +
                                 ",\n  \"game\": " + Quote(g_game) + ",\n  \"log\": \"titan.log\"\n}\n";
        const fs::path path = g_logsDir / "last-session.json";
        const fs::path tmp = g_logsDir / "last-session.json.new";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            if (!f) {
                return;
            }
            f.write(body.data(), static_cast<std::streamsize>(body.size()));
        }
        std::error_code ec;
        fs::rename(tmp, path, ec);
    }

    void Rotate(const char *name, const char *prevName) {
        std::error_code ec;
        const fs::path from = g_logsDir / name;
        if (!fs::exists(from, ec)) {
            return;
        }
        fs::remove(g_logsDir / prevName, ec);
        fs::rename(from, g_logsDir / prevName, ec);
    }

    // Sends stdout and stderr to titan.log. Titan is a Windows GUI program,
    // so they lead nowhere otherwise.
    void RedirectOutput(const fs::path &log) {
#ifdef _WIN32
        // _wfreopen_s opens files unshared, so titan.log can't be opened a
        // second time for stderr: that open fails and leaves stderr closed,
        // and the next _dup(_fileno(stderr)) (Ymir's MIDI setup) stops Titan
        // with an invalid-parameter fast fail. Give stderr a valid stream on
        // NUL, then point its descriptor at titan.log's.
        FILE *f = nullptr;
        if (_wfreopen_s(&f, log.c_str(), L"a", stdout) != 0) {
            return;
        }
        if (_wfreopen_s(&f, L"NUL", L"w", stderr) == 0) {
            _dup2(_fileno(stdout), _fileno(stderr));
        }
#else
        (void)std::freopen(log.c_str(), "a", stdout);
        (void)std::freopen(log.c_str(), "a", stderr);
#endif
        // Unbuffered, so a crash doesn't lose the last lines.
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        std::setvbuf(stderr, nullptr, _IONBF, 0);
    }

#ifdef _WIN32
    LPTOP_LEVEL_EXCEPTION_FILTER g_previousFilter = nullptr;

    LONG WINAPI CrashFilter(EXCEPTION_POINTERS *info) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "exception %08lx at %p",
                      static_cast<unsigned long>(info->ExceptionRecord->ExceptionCode),
                      info->ExceptionRecord->ExceptionAddress);
        Fail("crashed", buf);
        return g_previousFilter != nullptr ? g_previousFilter(info) : EXCEPTION_CONTINUE_SEARCH;
    }
#endif

    std::terminate_handler g_previousTerminate = nullptr;

    void OnTerminate() {
        Fail("crashed", "unhandled C++ exception");
        if (g_previousTerminate != nullptr) {
            g_previousTerminate();
        }
        std::abort();
    }

} // namespace

void Start(const fs::path &logsDir) {
    std::lock_guard lk{g_lock};
    if (logsDir.empty() || !g_logsDir.empty()) {
        return;
    }
    std::error_code ec;
    fs::create_directories(logsDir, ec);
    if (!fs::is_directory(logsDir, ec)) {
        return;
    }
    g_logsDir = logsDir;
    Rotate("titan.log", "titan.prev.log");
    Rotate("last-session.json", "last-session.prev.json");
    RedirectOutput(g_logsDir / "titan.log");
    g_started = Now();
    g_state = "running";
    WriteStatus("");
    std::printf("Titan %s, logs in %s\n", Titan_VERSION, Utf8(g_logsDir).c_str());
#ifdef _WIN32
    g_previousFilter = SetUnhandledExceptionFilter(CrashFilter);
#endif
    g_previousTerminate = std::set_terminate(OnTerminate);
}

bool Active() {
    std::lock_guard lk{g_lock};
    return !g_logsDir.empty();
}

void SetGame(const fs::path &path) {
    std::lock_guard lk{g_lock};
    g_game = Utf8(path);
    if (g_state == "running") {
        WriteStatus("");
    }
}

void Watch(ymir::Saturn &saturn) {
    if (g_logsDir.empty()) {
        return;
    }
    // Watch runs on the emulator thread. Discard every cursor, including
    // one-shot fault reporting, even if a reset loads the same ROM.
    static const ymir::Saturn *owner = nullptr;
    static uint64_t generation = 0;
    static uint64_t frame = 0;
    static uint32_t logPrinted = 0;
    static uint32_t trapsPrinted = 0;
    static bool gameStarted = false;
    static bool faultReported = false;
    static bool titan = false;
    const auto currentGeneration = saturn.GetBootGeneration();
    if (owner != &saturn || generation != currentGeneration) {
        owner = &saturn;
        generation = currentGeneration;
        frame = logPrinted = trapsPrinted = 0;
        gameStarted = faultReported = false;
#ifdef Titan_IPL_HASH
        titan = ymir::ToString(saturn.GetIPLHash()) == Titan_IPL_HASH;
#endif
    }
    frame++;
    // Where the master CPU is, once a second for two minutes.
    if (frame % 60 == 0 && frame <= 60 * 120) {
        auto &probe = saturn.masterSH2.GetProbe();
        const uint32_t pc = probe.PC();
        std::printf("[cpu] %3us master PC=%08X PR=%08X SP=%08X%s\n", static_cast<unsigned>(frame / 60), pc, probe.PR(),
                    probe.R(15), (pc & 0x0FFFFFFF) < 0x00080000 ? " (firmware)" : "");
    }
    if (!titan || frame % 30 != 0) {
        return;
    }
    auto &bus = saturn.mainBus;

    // The firmware's boot log: a length word at 0x002FC000 and text after it.
    // A shorter length means the firmware restarted. Once the firmware hands
    // over to the game, the game owns that memory, so stop reading it.
    if (!gameStarted) {
        const uint32_t length = bus.Peek<uint32_t>(0x002FC000);
        if (length <= 0x3FFC) {
            if (length < logPrinted) {
                logPrinted = 0;
                std::printf("[firmware] restarted\n");
            }
            std::string text;
            for (uint32_t i = logPrinted; i < length; i++) {
                const char c = static_cast<char>(bus.Peek<uint8_t>(0x002FC004 + i));
                text += (c == '\n' || (c >= 0x20 && c < 0x7F)) ? c : '?';
            }
            logPrinted = length;
            size_t pos = 0;
            while (pos < text.size()) {
                const size_t end = text.find('\n', pos);
                const std::string line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                if (!line.empty()) {
                    std::printf("[firmware] %s\n", line.c_str());
                    if (line.rfind("start ", 0) == 0) {
                        gameStarted = true;
                    }
                }
                if (end == std::string::npos) {
                    break;
                }
                pos = end + 1;
            }
        }
    }

    // A CPU fault the firmware's halt handler recorded (firmware/src/start.S).
    if (!faultReported) {
        const uint32_t sp = bus.Peek<uint32_t>(0x06000CF0);
        if (sp != 0) {
            faultReported = true;
            std::printf("[firmware] CPU fault: PC=%08X SR=%08X SP=%08X\n", bus.Peek<uint32_t>(0x06000CF4),
                        bus.Peek<uint32_t>(0x06000CF8), sp);
        }
    }

    // BIOS entry points the program called through the firmware's traps
    // (firmware/src/services.c): a count at 0x06000D00, then up to 16
    // entries of (entry address, caller, first argument, second argument).
    {
        const uint32_t count = bus.Peek<uint32_t>(0x06000D00);
        if (count < trapsPrinted) {
            trapsPrinted = 0; // the firmware restarted
        }
        if (count <= 16) {
            for (; trapsPrinted < count; trapsPrinted++) {
                const uint32_t e = 0x06000D04 + trapsPrinted * 16;
                std::printf("[firmware] unimplemented BIOS entry %08X called from %08X (r4=%08X r5=%08X)\n",
                            bus.Peek<uint32_t>(e), bus.Peek<uint32_t>(e + 4), bus.Peek<uint32_t>(e + 8),
                            bus.Peek<uint32_t>(e + 12));
            }
        }
    }
}

void Finish() {
    std::lock_guard lk{g_lock};
    if (g_state != "running") {
        return;
    }
    g_state = "exited";
    WriteStatus(Now());
}

void Fail(const char *state, const std::string &detail) {
    // May run inside a crash handler: don't wait forever on the lock.
    std::unique_lock lk{g_lock, std::try_to_lock};
    if (g_state != "running") {
        return;
    }
    g_state = state;
    g_detail = detail;
    std::fprintf(stderr, "Titan %s: %s\n", state, detail.c_str());
    WriteStatus(Now());
}

} // namespace app::session
