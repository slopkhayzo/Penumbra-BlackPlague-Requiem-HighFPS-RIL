#include "sdl_mouse_fix.h"

#include <iostream>

using pbpfps::sdl_mouse::Accumulator;
using pbpfps::sdl_mouse::NeedsRecentre;
using pbpfps::sdl_mouse::PointerSpeedScale;

namespace {

int Fail(const char* message) {
    std::cerr << "FAIL: " << message << '\n';
    return 1;
}

bool Is(const POINT value, const long x, const long y) {
    return value.x == x && value.y == y;
}

} // namespace

// With a path to the game's SDL.dll, also checks that the fix recognises it.
int wmain(const int argc, wchar_t** const argv) {
    Accumulator motion;
    motion.Add(8, -3, 1.0);
    motion.Add(2, 1, 1.0);
    if (!Is(motion.Take(), 10, -2) || !Is(motion.Take(), 0, 0)) {
        return Fail("reports must be handed over once, as one motion");
    }
    // Fractions add up in both directions instead of being dropped.
    long x = 0;
    long y = 0;
    for (int i = 0; i < 8; ++i) {
        motion.Add(1, -1, 0.375);
        const POINT part = motion.Take();
        x += part.x;
        y += part.y;
    }
    if (x != 3 || y != -3) {
        return Fail("fractions of a count were lost");
    }
    motion.Add(20000, 0, 1.0);
    if (!Is(motion.Take(), 16000, 0) || !Is(motion.Take(), 4000, 0)) {
        return Fail("motion beyond SDL's range was lost");
    }
    motion.Add(5, 5, 1.0);
    motion.Clear();
    if (!Is(motion.Take(), 0, 0)) {
        return Fail("cleared motion came back");
    }
    if (PointerSpeedScale(10) != 1.0 || PointerSpeedScale(1) != 0.03125 ||
        PointerSpeedScale(2) != 0.0625 || PointerSpeedScale(3) != 0.125 ||
        PointerSpeedScale(6) != 0.5 || PointerSpeedScale(14) != 2.0 ||
        PointerSpeedScale(20) != 3.5) {
        return Fail("pointer speed scale");
    }

    if (NeedsRecentre({400, 300}, {400, 300}, 800, 600) ||
        NeedsRecentre({500, 225}, {400, 300}, 800, 600) ||
        !NeedsRecentre({501, 300}, {400, 300}, 800, 600) ||
        !NeedsRecentre({400, 224}, {400, 300}, 800, 600)) {
        return Fail("recentre threshold");
    }

    std::wstring error;
    if (pbpfps::sdl_mouse::Install(nullptr, error) || error.empty()) {
        return Fail("a missing SDL.dll was accepted");
    }
    if (pbpfps::sdl_mouse::Install(GetModuleHandleW(nullptr), error)) {
        return Fail("a module that is not SDL was accepted");
    }
    if (argc > 1) {
        const HMODULE sdl = LoadLibraryW(argv[1]);
        if (sdl == nullptr) {
            return Fail("the game's SDL.dll could not be loaded");
        }
        if (!pbpfps::sdl_mouse::Install(sdl, error)) {
            std::wcerr << error << L'\n';
            return Fail("the game's SDL.dll was not recognised");
        }
        pbpfps::sdl_mouse::Uninstall();
        std::cout << "game SDL.dll recognised\n";
    }
    std::cout << "sdl_mouse_fix_tests: PASS\n";
    return 0;
}
