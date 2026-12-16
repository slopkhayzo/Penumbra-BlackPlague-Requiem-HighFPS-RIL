#include "sdl_mouse_fix.h"

#include "pattern_scan.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace pbpfps::sdl_mouse {
namespace {

// The relative-mode branch of WinMessage's WM_MOUSEMOVE case in SDL 1.2.11,
// from the read of lParam to the push of SDL_PrivateMouseMotion's arguments.
// '?' marks absolute addresses.
constexpr std::uint8_t kMoveHandlerBytes[] = {
    0x8B, 0x74, 0x24, 0x70,                   // mov esi, [esp+70] (lParam)
    0xA1, 0, 0, 0, 0,                         // mov eax, [mouse_relative]
    0x8B, 0xFE,                               // mov edi, esi
    0xC1, 0xEF, 0x10,                         // shr edi, 16
    0x85, 0xC0,                               // test eax, eax
    0x74, 0x5C,                               // je absolute
    0x8B, 0x85, 0x34, 0x01, 0x00, 0x00,       // mov eax, [ebp+134]
    0x8B, 0x40, 0x08,                         // mov eax, [eax+8]
    0x99,                                     // cdq
    0x2B, 0xC2,                               // sub eax, edx
    0x8B, 0xC8,                               // mov ecx, eax
    0xD1, 0xF9,                               // sar ecx, 1
    0x89, 0x4C, 0x24, 0x10,                   // mov [esp+10], ecx
    0x8B, 0x95, 0x34, 0x01, 0x00, 0x00,       // mov edx, [ebp+134]
    0x2B, 0xF1,                               // sub esi, ecx
    0x8B, 0x42, 0x0C,                         // mov eax, [edx+c]
    0x99,                                     // cdq
    0x2B, 0xC2,                               // sub eax, edx
    0xD1, 0xF8,                               // sar eax, 1
    0x2B, 0xF8,                               // sub edi, eax
    0x89, 0x44, 0x24, 0x14,                   // mov [esp+14], eax
    0x66, 0x85, 0xF6,                         // test si, si
    0x75, 0x05,                               // jne moved
    0x66, 0x85, 0xFF,                         // test di, di
    0x74, 0x3B,                               // je done
    0x8B, 0x0D, 0, 0, 0, 0,                   // mov ecx, [SDL_Window]
    0x8D, 0x44, 0x24, 0x10,                   // lea eax, [esp+10]
    0x50,                                     // push eax
    0x51,                                     // push ecx
    0xFF, 0x15, 0, 0, 0, 0,                   // call [ClientToScreen]
    0x8B, 0x54, 0x24, 0x14,                   // mov edx, [esp+14]
    0x8B, 0x44, 0x24, 0x10,                   // mov eax, [esp+10]
    0x52,                                     // push edx
    0x50,                                     // push eax
    0xFF, 0x15, 0, 0, 0, 0,                   // call [SetCursorPos]
    0x57,                                     // push edi
    0x56,                                     // push esi
    0x6A, 0x01,                               // push 1
};
constexpr char kMoveHandlerMask[] =
    "xxxx" "x????" "xx" "xxx" "xx" "xx"
    "xxxxxx" "xxx" "x" "xx" "xx" "xx" "xxxx"
    "xxxxxx" "xx" "xxx" "x" "xx" "xx" "xx" "xxxx"
    "xxx" "xx" "xxx" "xx"
    "xx????" "xxxx" "x" "x" "xx????"
    "xxxx" "xxxx" "x" "x" "xx????" "x" "x" "xx";
static_assert(sizeof(kMoveHandlerMask) - 1 == sizeof(kMoveHandlerBytes));
constexpr std::size_t kRelativeFlagOperand = 5;
constexpr std::size_t kWindowOperand = 72;
constexpr std::size_t kSetCursorPosOperand = 100;

struct SurfacePrefix {  // SDL_Surface
    std::uint32_t flags;
    void* format;
    int width;
    int height;
};

using PeekMessageFn = BOOL(WINAPI*)(MSG*, HWND, UINT, UINT, UINT);
using DispatchMessageFn = LRESULT(WINAPI*)(const MSG*);
using SetCursorPosFn = BOOL(WINAPI*)(int, int);
using GetVideoSurfaceFn = SurfacePrefix*(__cdecl*)();

PeekMessageFn g_peekMessage = nullptr;
DispatchMessageFn g_dispatchMessage = nullptr;
SetCursorPosFn g_setCursorPos = nullptr;
GetVideoSurfaceFn g_getVideoSurface = nullptr;
std::uintptr_t* g_peekSlot = nullptr;
std::uintptr_t* g_dispatchSlot = nullptr;
std::uintptr_t* g_setCursorPosSlot = nullptr;
const int* g_mouseRelative = nullptr;
HWND const* g_window = nullptr;

// Everything below belongs to the thread that owns the SDL window.
Accumulator g_motion{};
Stats g_stats{};
HWND g_rawWindow = nullptr;  // window raw input is registered for
double g_scale = 1.0;
ULONGLONG g_scaleTime = 0;
bool g_haveAbsolute = false;  // last position of an absolute device
POINT g_lastAbsolute{};
bool g_forwarding = false;  // SDL is handling a move made here
std::int64_t g_lastHandOver = 0;   // QPC time of the last motion event
std::int64_t g_frequency = 0;
int g_movesThisPump = 0;
std::int64_t g_lastPumpEnd = 0;
bool g_inPump = false;
bool g_handedOver = false;  // since the last pause between pumps

BOOL WINAPI SetCursorPosDetour(const int x, const int y) {
    if (g_forwarding) {
        return TRUE;
    }
    ++g_stats.warps;
    return g_setCursorPos(x, y);
}

// Pointer speed, and the desktop scaling Windows applies to the coordinates
// of a program that is not DPI aware.
void RefreshScale() noexcept {
    const ULONGLONG now = GetTickCount64();
    if (g_scaleTime != 0 && now - g_scaleTime < 1000) {
        return;
    }
    g_scaleTime = now;
    int speed = 10;
    if (!SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0)) {
        speed = 10;
    }
    double scale = PointerSpeedScale(speed);
    if (const HDC screen = GetDC(nullptr); screen != nullptr) {
        const int logical = GetDeviceCaps(screen, HORZRES);
        const int physical = GetDeviceCaps(screen, DESKTOPHORZRES);
        ReleaseDC(nullptr, screen);
        if (logical > 0 && physical > 0) {
            scale *= static_cast<double>(logical) / physical;
        }
    }
    g_scale = scale;
}

// Raw motion replaces SDL's while SDL is in relative mode (cursor hidden and
// input grabbed or full screen), its window is in use, and registration
// worked. A minimized window can stay in the foreground and then still gets
// raw input, which SDL's own handling would not have seen.
bool RawMotionActive() noexcept {
    const HWND window = *g_window;
    if (window == nullptr || *g_mouseRelative == 0 || GetFocus() != window ||
        IsIconic(window)) {
        g_motion.Clear();
        g_haveAbsolute = false;
        return false;
    }
    if (g_rawWindow != window) {
        const RAWINPUTDEVICE mouse{0x01, 0x02, 0, window};
        if (!RegisterRawInputDevices(&mouse, 1, sizeof(mouse))) {
            return false;
        }
        g_rawWindow = window;
        g_motion.Clear();
        g_haveAbsolute = false;
    }
    return true;
}

void ReadRawInput(const LPARAM handle) noexcept {
    RAWINPUT input{};
    UINT size = sizeof(input);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(handle), RID_INPUT, &input,
                        &size, sizeof(RAWINPUTHEADER)) ==
            static_cast<UINT>(-1) ||
        input.header.dwType != RIM_TYPEMOUSE) {
        return;
    }
    const RAWMOUSE& mouse = input.data.mouse;
    long x = mouse.lLastX;
    long y = mouse.lLastY;
    double scale = g_scale;
    if ((mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0) {
        // Remote desktops, virtual machines, tablets: 0 to 65535 across the
        // screen, not subject to pointer speed.
        const bool all = (mouse.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
        const POINT position{
            MulDiv(x, GetSystemMetrics(all ? SM_CXVIRTUALSCREEN : SM_CXSCREEN),
                   65535),
            MulDiv(y, GetSystemMetrics(all ? SM_CYVIRTUALSCREEN : SM_CYSCREEN),
                   65535)};
        x = g_haveAbsolute ? position.x - g_lastAbsolute.x : 0;
        y = g_haveAbsolute ? position.y - g_lastAbsolute.y : 0;
        g_lastAbsolute = position;
        g_haveAbsolute = true;
        scale = 1.0;
    }
    if (x != 0 || y != 0) {
        ++g_stats.reports;
        g_motion.Add(x, y, scale);
    }
}

// Runs SDL's WM_MOUSEMOVE case with this motion; SDL subtracts the centre.
LRESULT ForwardMove(MSG message, const POINT delta) noexcept {
    const SurfacePrefix* const surface = g_getVideoSurface();
    if (surface == nullptr) {
        return 0;
    }
    message.message = WM_MOUSEMOVE;
    message.lParam =
        MAKELPARAM(static_cast<WORD>(surface->width / 2 + delta.x),
                   static_cast<WORD>(surface->height / 2 + delta.y));
    g_forwarding = true;
    const LRESULT result = g_dispatchMessage(&message);
    g_forwarding = false;
    return result;
}

void KeepCursorInside() noexcept {
    const SurfacePrefix* const surface = g_getVideoSurface();
    POINT position{};
    if (surface == nullptr || !GetCursorPos(&position)) {
        return;
    }
    POINT centre{surface->width / 2, surface->height / 2};
    if (ClientToScreen(*g_window, &centre) &&
        NeedsRecentre(position, centre, surface->width, surface->height)) {
        ++g_stats.warps;
        g_stats.warpFrom = position;
        g_stats.warpTo = centre;
        g_stats.surface = {surface->width, surface->height};
        g_setCursorPos(centre.x, centre.y);
    }
}

// Takes every queued raw report in one go instead of one per turn of SDL's
// pump, which a mouse at several thousand reports per second keeps busy.
void DrainRawInput() noexcept {
    const HWND window = *g_window;
    MSG message{};
    for (int count = 0; count < 256 &&
         g_peekMessage(&message, window, WM_INPUT, WM_INPUT, PM_REMOVE);
         ++count) {
        ReadRawInput(message.lParam);
        // Releases the report.
        DefWindowProcA(window, WM_INPUT, message.wParam, message.lParam);
    }
}

// Hands the collected motion to SDL as one event however many reports there
// were (SDL's queue holds 128). The game polls until no event is left, and
// every poll pumps, so a fast mouse could keep it there: pumps that follow
// each other directly hand over once. Nothing else is held back, because
// motion that skips a frame and arrives doubled in the next one is judder.
void HandOverMotion() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    g_inPump = false;
    g_lastPumpEnd = now.QuadPart;
    if (g_handedOver && now.QuadPart - g_lastHandOver < g_frequency / 250) {
        return;
    }
    RefreshScale();
    const POINT delta = g_motion.Take();
    if (delta.x == 0 && delta.y == 0) {
        return;
    }
    g_lastHandOver = now.QuadPart;
    g_handedOver = true;
    ++g_stats.motions;
    KeepCursorInside();
    MSG move{};
    move.hwnd = *g_window;
    ForwardMove(move, delta);
}

// SDL's pump asks for the next message until there is none.
BOOL WINAPI PeekMessageDetour(MSG* const message, const HWND window,
                              const UINT first, const UINT last,
                              const UINT remove) {
    if (!RawMotionActive()) {
        return g_peekMessage(message, window, first, last, remove);
    }
    LARGE_INTEGER drainBegin{};
    QueryPerformanceCounter(&drainBegin);
    if (!g_inPump) {
        g_inPump = true;
        if (drainBegin.QuadPart - g_lastPumpEnd > g_frequency / 20000) {  // 50 us
            g_handedOver = false;
        }
        // Once per pump, and only when there is something: a filtered peek
        // costs about 50 us even on an empty queue. Reports that arrive later
        // in the pump come through DispatchMessageA.
        if ((HIWORD(GetQueueStatus(QS_RAWINPUT)) & QS_RAWINPUT) != 0) {
            DrainRawInput();
        }
    }
    LARGE_INTEGER drainEnd{};
    QueryPerformanceCounter(&drainEnd);
    g_stats.drainTicks += drainEnd.QuadPart - drainBegin.QuadPart;
    const BOOL result = g_peekMessage(message, window, first, last, remove);
    // Moves keep coming from a fast mouse; the rest can wait for the next
    // pump. SDL only looks here (PM_NOREMOVE), so nothing is lost.
    const bool enough = result != FALSE && (remove & PM_REMOVE) == 0 &&
                        message != nullptr &&
                        message->message == WM_MOUSEMOVE &&
                        g_movesThisPump >= 2;
    if (result != FALSE && !enough) {
        return result;
    }
    g_movesThisPump = 0;
    HandOverMotion();
    LARGE_INTEGER handOverEnd{};
    QueryPerformanceCounter(&handOverEnd);
    g_stats.handOverTicks += handOverEnd.QuadPart - drainEnd.QuadPart;
    return FALSE;
}

LRESULT WINAPI DispatchMessageDetour(const MSG* const message) {
    if (message == nullptr || message->hwnd == nullptr ||
        message->hwnd != *g_window ||
        (message->message != WM_MOUSEMOVE && message->message != WM_INPUT)) {
        return g_dispatchMessage(message);
    }
    if (!RawMotionActive()) {
        return g_dispatchMessage(message);
    }
    if (message->message == WM_INPUT) {
        ReadRawInput(message->lParam);
        return g_dispatchMessage(message);
    }
    // The same motion as the raw reports. SDL still sees the message, for its
    // tracking of whether the mouse is in the window, but without motion.
    ++g_movesThisPump;
    LARGE_INTEGER begin{};
    QueryPerformanceCounter(&begin);
    const LRESULT result = ForwardMove(*message, {});
    LARGE_INTEGER end{};
    QueryPerformanceCounter(&end);
    g_stats.moveTicks += end.QuadPart - begin.QuadPart;
    return result;
}

std::uintptr_t ReadOperand(const std::uint8_t* const address) noexcept {
    std::uint32_t value = 0;
    std::memcpy(&value, address, sizeof(value));
    return value;
}

std::uintptr_t* FindImportSlot(const std::uint8_t* const base,
                               const IMAGE_NT_HEADERS* const nt,
                               const char* const name) noexcept {
    const IMAGE_DATA_DIRECTORY& directory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress == 0) {
        return nullptr;
    }
    auto* const image = const_cast<std::uint8_t*>(base);
    for (const auto* descriptor = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
             base + directory.VirtualAddress);
         descriptor->Name != 0; ++descriptor) {
        if (descriptor->OriginalFirstThunk == 0) {
            continue;
        }
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA*>(
            base + descriptor->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(
            image + descriptor->FirstThunk);
        for (; names->u1.AddressOfData != 0; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) {
                continue;
            }
            const auto* const import =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                    base + names->u1.AddressOfData);
            if (std::strcmp(import->Name, name) == 0) {
                return reinterpret_cast<std::uintptr_t*>(&slots->u1.Function);
            }
        }
    }
    return nullptr;
}

bool WriteSlot(std::uintptr_t* const slot, const std::uintptr_t value) noexcept {
    DWORD protection = 0;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) {
        return false;
    }
    *slot = value;
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(*slot), protection, &ignored);
    return true;
}

} // namespace

void Accumulator::Add(const long x, const long y, const double scale) noexcept {
    x_ += x * scale;
    y_ += y * scale;
}

POINT Accumulator::Take() noexcept {
    // SDL adds the window centre and works in 16 bits.
    constexpr double kMost = 16000.0;
    const double x = std::clamp(std::trunc(x_), -kMost, kMost);
    const double y = std::clamp(std::trunc(y_), -kMost, kMost);
    x_ -= x;
    y_ -= y;
    return {static_cast<long>(x), static_cast<long>(y)};
}

void Accumulator::Clear() noexcept {
    x_ = 0.0;
    y_ = 0.0;
}

double PointerSpeedScale(const int speed) noexcept {
    if (speed <= 1) {
        return 1.0 / 32.0;
    }
    if (speed == 2) {
        return 1.0 / 16.0;
    }
    if (speed <= 10) {
        return (speed - 2) / 8.0;
    }
    return 1.0 + ((std::min)(speed, 20) - 10) / 4.0;
}

bool NeedsRecentre(const POINT position, const POINT centre, const int width,
                   const int height) noexcept {
    const long dx = position.x - centre.x;
    const long dy = position.y - centre.y;
    return (dx < 0 ? -dx : dx) > width / 8 || (dy < 0 ? -dy : dy) > height / 8;
}

bool Install(const HMODULE sdl, std::wstring& error) noexcept {
    if (g_dispatchSlot != nullptr) {
        error = L"already installed";
        return false;
    }
    if (sdl == nullptr) {
        error = L"SDL.dll is not loaded";
        return false;
    }
    const auto* const base = reinterpret_cast<const std::uint8_t*>(sdl);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        error = L"SDL.dll has no DOS header";
        return false;
    }
    const auto* const nt =
        reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        error = L"SDL.dll has no PE header";
        return false;
    }
    const IMAGE_SECTION_HEADER* const section = IMAGE_FIRST_SECTION(nt);
    if (nt->FileHeader.NumberOfSections == 0 ||
        (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) {
        error = L"SDL.dll's first section is not code";
        return false;
    }
    const std::span<const std::uint8_t> code(base + section->VirtualAddress,
                                             section->Misc.VirtualSize);
    const pattern::UniqueMatch match = pattern::FindUnique(
        code, kMoveHandlerBytes,
        std::string_view(kMoveHandlerMask, sizeof(kMoveHandlerMask) - 1));
    if (match.count != 1) {
        error = L"not the SDL 1.2 build this fix was written for";
        return false;
    }
    const std::uint8_t* const handler = code.data() + match.offset;
    auto* const setCursorPosSlot = FindImportSlot(base, nt, "SetCursorPos");
    auto* const dispatchSlot = FindImportSlot(base, nt, "DispatchMessageA");
    auto* const peekSlot = FindImportSlot(base, nt, "PeekMessageA");
    g_getVideoSurface = reinterpret_cast<GetVideoSurfaceFn>(
        reinterpret_cast<void*>(GetProcAddress(sdl, "SDL_GetVideoSurface")));
    if (setCursorPosSlot == nullptr || dispatchSlot == nullptr ||
        peekSlot == nullptr || g_getVideoSurface == nullptr ||
        reinterpret_cast<std::uintptr_t>(setCursorPosSlot) !=
            ReadOperand(handler + kSetCursorPosOperand)) {
        error = L"SDL.dll's imports do not match its mouse handler";
        return false;
    }
    g_mouseRelative = reinterpret_cast<const int*>(
        ReadOperand(handler + kRelativeFlagOperand));
    g_window =
        reinterpret_cast<HWND const*>(ReadOperand(handler + kWindowOperand));
    g_setCursorPos = reinterpret_cast<SetCursorPosFn>(*setCursorPosSlot);
    g_dispatchMessage = reinterpret_cast<DispatchMessageFn>(*dispatchSlot);
    g_peekMessage = reinterpret_cast<PeekMessageFn>(*peekSlot);
    g_motion.Clear();
    g_stats = {};
    g_rawWindow = nullptr;
    g_scaleTime = 0;
    g_lastHandOver = 0;
    g_movesThisPump = 0;
    g_lastPumpEnd = 0;
    g_inPump = false;
    g_handedOver = false;
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    g_frequency = frequency.QuadPart;
    g_setCursorPosSlot = setCursorPosSlot;
    g_peekSlot = peekSlot;
    g_dispatchSlot = dispatchSlot;
    // Until DispatchMessageA is redirected, the other two only pass through.
    if (!WriteSlot(setCursorPosSlot,
                   reinterpret_cast<std::uintptr_t>(&SetCursorPosDetour)) ||
        !WriteSlot(peekSlot,
                   reinterpret_cast<std::uintptr_t>(&PeekMessageDetour)) ||
        !WriteSlot(dispatchSlot,
                   reinterpret_cast<std::uintptr_t>(&DispatchMessageDetour))) {
        Uninstall();
        error = L"SDL.dll's import table could not be written";
        return false;
    }
    return true;
}

void Uninstall() noexcept {
    if (g_dispatchSlot == nullptr) {
        return;
    }
    WriteSlot(g_dispatchSlot, reinterpret_cast<std::uintptr_t>(g_dispatchMessage));
    WriteSlot(g_peekSlot, reinterpret_cast<std::uintptr_t>(g_peekMessage));
    WriteSlot(g_setCursorPosSlot,
              reinterpret_cast<std::uintptr_t>(g_setCursorPos));
    if (g_rawWindow != nullptr) {
        const RAWINPUTDEVICE mouse{0x01, 0x02, RIDEV_REMOVE, nullptr};
        RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
        g_rawWindow = nullptr;
    }
    g_dispatchSlot = nullptr;
    g_peekSlot = nullptr;
    g_setCursorPosSlot = nullptr;
}

Stats TakeStats() noexcept {
    const Stats result = g_stats;
    g_stats = {};
    return result;
}

} // namespace pbpfps::sdl_mouse
