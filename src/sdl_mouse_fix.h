#pragma once

#include <Windows.h>

#include <string>

// SDL 1.2's windib driver turns every WM_MOUSEMOVE into "position in the
// message minus window centre" and then warps the cursor back to the centre.
// A report that is already queued when the warp happens still carries a
// position measured from before it, so the previous motion is counted again
// and the view jumps. The chance grows with the mouse polling rate and with
// the number of event pumps per second.
//
// No bookkeeping on cursor positions can repair that: Windows sometimes undoes
// a SetCursorPos when a report is in flight, up to 0.2 ms after the new
// position was already visible. So the motion comes from raw input here, and
// the cursor is only kept inside the window. SDL's own handler still runs and
// produces the events, so its absolute position and button state stay
// consistent.
//
// Raw counts are scaled by the Windows pointer speed, as the cursor was.
// Pointer acceleration ("Enhance pointer precision") no longer applies.
namespace pbpfps::sdl_mouse {

// Scaled motion that has not been handed to SDL yet. Fractions are kept.
class Accumulator {
public:
    void Add(long x, long y, double scale) noexcept;
    // Whole counts since the last call; the rest stays for the next one.
    [[nodiscard]] POINT Take() noexcept;
    void Clear() noexcept;

private:
    double x_ = 0.0;
    double y_ = 0.0;
};

// Cursor counts per mouse count for a SPI_GETMOUSESPEED value (1 to 20).
[[nodiscard]] double PointerSpeedScale(int speed) noexcept;

// True when the cursor is far enough from the centre to be warped back.
[[nodiscard]] bool NeedsRecentre(POINT position, POINT centre, int width,
                                 int height) noexcept;

struct Stats {
    unsigned long long reports = 0;  // raw mouse reports with motion
    unsigned long long motions = 0;  // motion events handed to SDL
    unsigned long long warps = 0;    // cursor warps
    POINT warpFrom{};                // the latest one made here
    POINT warpTo{};
    POINT surface{};
    // Time spent, in QueryPerformanceCounter ticks.
    long long drainTicks = 0;     // taking raw reports from the queue
    long long handOverTicks = 0;  // handing motion to SDL
    long long moveTicks = 0;      // handling WM_MOUSEMOVE
};

// Verifies that sdl is the SDL 1.2 build whose handler this fix knows, then
// redirects its PeekMessageA, DispatchMessageA and SetCursorPos imports.
// Changes nothing and returns false when the build is not recognised.
[[nodiscard]] bool Install(HMODULE sdl, std::wstring& error) noexcept;
void Uninstall() noexcept;
[[nodiscard]] Stats TakeStats() noexcept;

} // namespace pbpfps::sdl_mouse
