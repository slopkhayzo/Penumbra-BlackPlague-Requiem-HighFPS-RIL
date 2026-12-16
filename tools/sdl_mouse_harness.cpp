// Measures SDL 1.2's relative mouse motion against injected motion of known
// size, with the game's own SDL.dll. Usage: sdl_mouse_harness <SDL.dll>
// Takes the mouse for about two minutes; injects only while its own window is
// in the foreground, and stops (exit code 3) when it is not.
// Build from the repository root in an x86 Visual Studio prompt:
//   cl /std:c++20 /O2 /EHsc /MT /DNOMINMAX /DWIN32_LEAN_AND_MEAN /Isrc
//      tools\sdl_mouse_harness.cpp src\sdl_mouse_fix.cpp src\pattern_scan.cpp
//      user32.lib gdi32.lib
#include "sdl_mouse_fix.h"

#include <Windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {
using InitFn = int(__cdecl*)(std::uint32_t);
using SetVideoModeFn = void*(__cdecl*)(int, int, int, std::uint32_t);
using IntFn = int(__cdecl*)(int);
using VoidFn = void(__cdecl*)();
using PollFn = int(__cdecl*)(void*);
using RelFn = std::uint8_t(__cdecl*)(int*, int*);

HMODULE sdl;
template <typename T> T Get(const char* name) {
    auto* p = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(sdl, name)));
    if (!p) { std::printf("missing %s\n", name); std::exit(2); }
    return p;
}
std::int64_t Now() { LARGE_INTEGER v; QueryPerformanceCounter(&v); return v.QuadPart; }
std::int64_t frequency;
std::atomic<long> injected{0};
std::atomic<bool> stop{false}, lost{false};
HWND window;

void Inject(int rate, int countsPerSecond) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const int step = (std::max)(1, countsPerSecond / rate);
    const std::int64_t period = frequency / rate;
    std::int64_t next = Now();
    const std::int64_t begin = next;
    while (!stop) {
        while (Now() < next) YieldProcessor();
        next += period;
        if (GetForegroundWindow() != window) { lost = true; return; }
        const bool left = ((Now() - begin) * 4 / frequency) % 2 != 0;  // turn every 250 ms
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = left ? -step : step;
        in.mi.dwFlags = MOUSEEVENTF_MOVE;
        SendInput(1, &in, sizeof(in));
        injected += in.mi.dx;
    }
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); frequency = f.QuadPart;
    int accel[3]{}, speed = 0;
    SystemParametersInfoW(SPI_GETMOUSE, 0, accel, 0);
    SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0);
    std::printf("pointer speed %d (10 = 1:1), acceleration %d\n", speed, accel[2]);
    sdl = LoadLibraryA(argv[1]);
    if (!sdl) { std::printf("cannot load %s (%lu)\n", argv[1], GetLastError()); return 2; }
    if (Get<InitFn>("SDL_Init")(0x20) != 0) return 2;
    if (!Get<SetVideoModeFn>("SDL_SetVideoMode")(1280, 720, 0, 0x2 /*OPENGL*/ | 0x20 /*NOFRAME*/)) {
        std::printf("no video mode\n"); return 2;
    }
    Get<IntFn>("SDL_ShowCursor")(0);
    Get<IntFn>("SDL_WM_GrabInput")(1);
    const auto pump = Get<VoidFn>("SDL_PumpEvents");
    const auto poll = Get<PollFn>("SDL_PollEvent");
    const auto relative = Get<RelFn>("SDL_GetRelativeMouseState");
    const auto swap = Get<VoidFn>("SDL_GL_SwapBuffers");
    window = GetActiveWindow();
    const DWORD fg = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    AttachThreadInput(GetCurrentThreadId(), fg, TRUE);
    SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(window); SetFocus(window);
    AttachThreadInput(GetCurrentThreadId(), fg, FALSE);
    std::uint64_t event[16];
    for (int i = 0; i < 30; ++i) { while (poll(event)) {} swap(); Sleep(16); }
    if (GetForegroundWindow() != window) { std::printf("not in the foreground\n"); return 3; }

    struct Loop { const char* name; double fps; bool framePump; };
    const Loop loops[] = {{"stock 60", 60, false}, {"mod 120", 120, true}, {"mod 800", 800, true}};
    const int rates[] = {125, 1000, 4000};
    std::printf("%-9s %5s %-4s | %8s %8s %7s | %6s %5s %8s %8s | %s\n", "loop", "Hz", "fix",
                "injected", "SDL", "ratio", "frames", "jumps", "jumps/s", "max err", "input us/frame (drain/hand-over/moves) | reports/motions/warps");
    for (const Loop& loop : loops) for (int rate : rates) for (int fix = 0; fix < 2; ++fix) {
        std::wstring error;
        if (fix && !pbpfps::sdl_mouse::Install(sdl, error)) { std::wprintf(L"fix: %ls\n", error.c_str()); return 4; }
        int x = 0, y = 0;
        for (int i = 0; i < 10; ++i) { while (poll(event)) {} relative(&x, &y); Sleep(10); }
        (void)pbpfps::sdl_mouse::TakeStats();
        injected = 0; stop = false;
        const int countsPerSecond = 8000;
        const double perReport = (std::max)(1, countsPerSecond / rate);
        std::thread injector(Inject, rate, countsPerSecond);
        const std::int64_t begin = Now();
        std::int64_t nextFrame = begin, nextTick = begin;
        std::int64_t inputTicks = 0;
        long previous = 0; long long got = 0, travelled = 0, travelledSdl = 0;
        int frames = 0, jumps = 0; double worst = 0;
        while (Now() - begin < frequency * 4 && !lost) {
            while (Now() < nextFrame) { if (nextFrame - Now() > frequency / 400) Sleep(1); else YieldProcessor(); }
            nextFrame += static_cast<std::int64_t>(frequency / loop.fps);
            int sum = 0;
            const long before = injected;
            const std::int64_t inputBegin = Now();
            if (Now() >= nextTick) {
                nextTick += frequency / 60;
                while (poll(event)) {}
                relative(&x, &y); sum += x;
            }
            if (loop.framePump) { pump(); relative(&x, &y); sum += x; }
            inputTicks += Now() - inputBegin;
            const long now = injected;
            // The reports in flight during the read may land on either side.
            const long low = (std::min)(before, now) - previous, high = (std::max)(before, now) - previous;
            double err = 0;
            if (sum < low) err = low - sum; else if (sum > high) err = sum - high;
            if (frames > 2) { if (err > 2 * perReport + 2) ++jumps; worst = (std::max)(worst, err); }
            travelled += std::labs(now - previous); travelledSdl += std::abs(sum);
            previous = now; got += sum; ++frames;
            swap();
        }
        stop = true; injector.join();
        const auto stats = pbpfps::sdl_mouse::TakeStats();
        if (fix) pbpfps::sdl_mouse::Uninstall();
        if (lost) { std::printf("lost the foreground; stopped\n"); return 3; }
        const auto us = [&](const long long ticks) { return ticks * 1e6 / double(frequency) / frames; };
        std::printf("%-9s %5d %-4s | %8lld %8lld %7.3f | %6d %5d %8.2f %8.0f | %6.1f (%5.1f/%5.1f/%5.1f) | %llu/%llu/%llu\n",
                    loop.name, rate, fix ? "on" : "off", travelled, travelledSdl, double(travelledSdl) / double(travelled),
                    frames, jumps, jumps / 4.0, worst, us(inputTicks), us(stats.drainTicks), us(stats.handOverTicks),
                    us(stats.moveTicks), stats.reports, stats.motions, stats.warps);
        std::fflush(stdout);
    }
    Get<VoidFn>("SDL_Quit")();
    return 0;
}
