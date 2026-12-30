// Assassin's Creed (2007), the Windows release recompiled (docs/AC1_WINDOWS.md):
// what the Windows loader would do for AssassinsCreed_Dx9.exe, natively. Loads
// its sections into guest memory, fills its import address table with the
// Windows platform layer (platform/win32), sets up the main thread's TEB and
// static TLS on a guest stack, and runs the entry point (the C runtime's
// WinMainCRTStartup, which ends the process through ExitProcess).
//
//   ac1 [PATH/AssassinsCreed_Dx9.exe] [game options...]
//
// The executable defaults to $AC1_EXE (the .exe or its folder), else the
// Ubisoft Connect folder next to the repository (game.cpp). Started from its
// app (AC1.app), the launcher shows first and sets them. The working
// directory becomes the game's folder.
#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#include <strings.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "launcher/launch.h"
#include "scimitar/guest_heap.h"
#include "scimitar/image_loader.h"
#include "scimitar/runtime.h"
#include "win32.h"
#include "win32_window.h"

using namespace scimitar;

namespace {

// The game listens to one input device at a time (PadProxyPC: keyboard and
// mouse profiles in slots 0-3, pads in 4-7) and changes it only from its
// options, so a pad did nothing until it was chosen there. The device in use
// is selected here, as the AC2 port does (games/common/shell_common.mm,
// switch_input), in the field PadManagerNative::SelectPad (0x915f30) sets.
void select_input(bool pad_used, bool keys_used) {
    constexpr uint32_t kPadManager = 0x1a1e1e8, kSelected = 0x504, kSlot = 0x218, kPad = 8;
    static uint32_t keyboard_slot = 0;
    if (!pad_used && !keys_used) return;
    const uint32_t manager = win32::rd(kPadManager);
    const uint32_t data = manager ? win32::rd(manager + 4) : 0;
    const uint32_t proxy = data ? win32::rd(data + 4) : 0;
    if (!proxy) return;
    uint32_t pad_slot = 0;
    for (uint32_t k = 4; k < 8 && !pad_slot; k++)
        if (win32::rd(proxy + kSelected + kSlot * k + kPad)) pad_slot = k;
    if (!pad_slot) return;
    const uint32_t selected = win32::rd(proxy + kSelected);
    uint32_t want = selected;
    if (pad_used && selected < 4) keyboard_slot = selected, want = pad_slot;
    else if (keys_used && !pad_used && selected >= 4) want = keyboard_slot;
    if (want == selected) return;
    win32::trace("input: %s (slot %u)", want == pad_slot ? "pad" : "keyboard and mouse", want);
    win32::wr(proxy + kSelected, want);
}

// SCIMITAR_SKIP_INTRO=1 (the launcher's "Skip intro videos"): the videos before
// the title screen. The game goes on to the next one when it finds no file.
bool intro_video(const std::string& name) {
    const size_t slash = name.find_last_of("\\/");
    const std::string file = slash == std::string::npos ? name : name.substr(slash + 1);
    for (const char* v : {"UBI_LOGO.bik", "Ubisoft_Presents.bik", "Warning_Disclaimer.bik", "DemoIntro.bik"})
        if (strcasecmp(file.c_str(), v) == 0) return true;
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    using game::kInfo;
#ifdef SCIMITAR_APP_NAME
    game::use_app_folders(SCIMITAR_APP_NAME);
#endif
#ifdef SCIMITAR_LAUNCHER_DEFAULT_APP
    // Started from its app: the launcher first, which sets $AC1_EXE and the
    // switches from its settings (games/common/launcher).
    if (!game::run_launcher(argc, argv, SCIMITAR_LAUNCHER_DEFAULT_APP)) return 0;
#endif
    const char* where = std::getenv(kInfo.app_env) ? std::getenv(kInfo.app_env) : kInfo.default_app;
    std::string exe = game::find_game_file(where);
    int first_option = 1;
    if (argc > 1 && std::string(argv[1]).size() > 4 &&
        std::string(argv[1]).compare(std::string(argv[1]).size() - 4, 4, ".exe") == 0)
        exe = argv[1], first_option = 2;
    if (exe.empty() || access(exe.c_str(), R_OK) != 0) {
        std::fprintf(stderr, "ac1: cannot read the game at %s (pass the executable, or set %s to it or its folder)\n",
                     exe.empty() ? where : exe.c_str(), kInfo.app_env);
        return 2;
    }
    char real[4096];
    if (realpath(exe.c_str(), real)) exe = real;

    // At most 60 frames a second. Above that the game's ragdolls fly off and
    // stretch, and hit reactions warp the body (known on Windows too, where
    // players cap it at 60). SCIMITAR_MAX_FPS=0 removes the cap.
    setenv("SCIMITAR_MAX_FPS", "60", 0);

    GuestMemory mem;
    LoadedImage image = load_image(mem, exe);
    if (!image.image->is_pe()) fatal("%s is not a Windows executable", exe.c_str());
    std::vector<std::string> args{exe};
    for (int k = first_option; k < argc; k++) args.push_back(argv[k]);
    win32::load_process(mem, *image.image, exe, args);
    if (chdir(win32::process().host_dir.c_str()) != 0)
        fatal("cannot enter %s", win32::process().host_dir.c_str());

    win32::on_input_used(select_input);
    if (const char* skip = std::getenv("SCIMITAR_SKIP_INTRO"); skip && *skip && std::string(skip) != "0")
        win32::on_file_missing(intro_video);

    // The game creates its window and pumps its messages on an engine thread
    // while its main thread waits, and AppKit only works on the host main
    // thread. So the guest main thread runs on a host thread of its own (with
    // a large host stack for the translated frames), and the host main thread
    // runs the run loop, which serves the AppKit work USER32 sends it
    // (platform/win32/user32.mm, on_main). ExitProcess ends the process.
    struct Start {
        GuestMemory* mem;
        uint32_t entry;
    };
    static Start start{&mem, image.image->entry()};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512u << 20);
    pthread_t thread;
    pthread_create(&thread, &attr, [](void*) -> void* {
        // 16 MB of guest stack (the executable asks for 1 MB).
        constexpr uint32_t kStack = 16u << 20;
        const uint32_t stack = heap::alloc(*start.mem, kStack, 16);
        Context c;
        c.esp = stack + kStack - 64;
        c.fpu.cw = 0x027f;  // as Windows starts a thread: 53-bit precision
        win32::attach_thread(c, stack + kStack, stack);
        call_guest(c, start.entry, {});
        std::fprintf(stderr, "ac1: the entry point returned\n");
        std::exit(0);
    }, nullptr);
    for (;;) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, false);
}
