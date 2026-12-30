// Starting a port as an app (launch.h).
#include "launch.h"

#include <mach-o/dyld.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "launcher.h"

namespace game {

void use_app_folders(const char* name) {
    const char* home = std::getenv("HOME");
    if (!home) return;
    setenv("SCIMITAR_SUPPORT_DIR", (std::string(home) + "/Library/Application Support/" + name + "/saves").c_str(), 0);
    // The Finder gives an app /dev/null; a terminal or `open --stderr` wins.
    struct stat now, null;
    if (fstat(STDERR_FILENO, &now) != 0 || stat("/dev/null", &null) != 0 || !S_ISCHR(now.st_mode) ||
        now.st_rdev != null.st_rdev)
        return;
    const std::string log = std::string(home) + "/Library/Logs/" + name + ".log";
    std::rename(log.c_str(), (log + ".old").c_str());
    if (!std::freopen(log.c_str(), "w", stderr)) return;
    std::setvbuf(stderr, nullptr, _IOLBF, 0);
    setenv("SCIMITAR_HITCH_MS", "50", 0);  // the log names each frame slower than this
}

bool run_launcher(int argc, char** argv, const char* default_app) {
    char path[4096];
    uint32_t size = sizeof path;
    if (argc > 1 || _NSGetExecutablePath(path, &size) != 0 || !std::strstr(path, ".app/Contents/MacOS/")) return true;
    if (std::getenv("SCIMITAR_NO_LAUNCHER") || std::getenv("SCIMITAR_HIDDEN")) return true;
    const int play = scimitar_launcher_run(kInfo.id, kInfo.title, kInfo.app_env, kInfo.app_name, default_app,
                                           kInfo.game_file, kInfo.launcher_settings ? kInfo.launcher_settings : "");
    if (!play) return false;
    if (play == 2) {
        // The launcher's window was up: the game starts in a fresh image of
        // this process (its choices are in the environment), so that nothing
        // the launcher set up in AppKit (its application, window and modal
        // session) is in the game's way. After it, the game's full-screen
        // window stayed black until the application was activated again.
        setenv("SCIMITAR_NO_LAUNCHER", "1", 1);
        execv(path, argv);
        std::fprintf(stderr, "%s: cannot restart for the game (%s); starting it here\n", kInfo.id,
                     std::strerror(errno));
    }
    return true;
}

std::string find_game_file(const std::string& location) {
    struct stat st;
    if (stat(location.c_str(), &st) != 0) return "";
    if (!S_ISDIR(st.st_mode)) return location;
    for (const char* p = kInfo.game_file; *p;) {
        const char* e = std::strchr(p, '|');
        if (!e) e = p + std::strlen(p);
        const std::string file = location + "/" + std::string(p, e);
        if (access(file.c_str(), R_OK) == 0) return file;
        p = *e ? e + 1 : e;
    }
    return "";
}

}  // namespace game
