#pragma once

// Titan session files for launchers such as Arcadia: the logs folder,
// titan.log and last-session.json (see README.md, "Launching, logs and
// releases").

#include <filesystem>
#include <string>

namespace ymir {
struct Saturn;
}

namespace app::session {

// Starts the session in `logsDir`. The previous titan.log and
// last-session.json are kept as titan.prev.log and last-session.prev.json.
// stdout and stderr go to titan.log from here on, and a crash or an
// unhandled C++ exception is recorded as "crashed". Does nothing if
// `logsDir` is empty.
void Start(const std::filesystem::path &logsDir);

// Whether Start ran with a logs folder.
bool Active();

// Records the disc image that was loaded.
void SetGame(const std::filesystem::path &path);

// Called after every emulated frame. Copies Titan's firmware boot log (in
// low work RAM, firmware/src/debug.h) to titan.log as it grows, and for the
// first two minutes logs where the master CPU is once a second, any CPU
// fault the firmware recorded and the ROM entry points the program called
// through the firmware's traps. Only firmware state and CPU addresses are
// logged, never a game's code. Does nothing without a session.
void Watch(ymir::Saturn &saturn);

// Ends the session as "exited", unless it already failed or crashed.
void Finish();

// Ends the session with `state` ("failed" or "crashed") and a short detail.
// Safe to call from a crash handler.
void Fail(const char *state, const std::string &detail);

} // namespace app::session
