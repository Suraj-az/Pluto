// Standalone MSVC test: link user32.lib and ole32.lib.
#include "../shell_clipboard.h"
#include <objbase.h>
#include <cstdio>

namespace {
constexpr wchar_t kMessage[] = L"original selection";
void Require(bool ok, const char* step) {
    if (!ok) { fprintf(stderr, "FAIL %s (%lu)\n", step, GetLastError()); ExitProcess(1); }
}
HGLOBAL TextBlock() {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sizeof(kMessage));
    Require(h != nullptr, "allocate");
    void* data = GlobalLock(h);
    Require(data != nullptr, "lock");
    memcpy(data, kMessage, sizeof(kMessage));
    GlobalUnlock(h);
    return h;
}
LRESULT CALLBACK OwnerProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_RENDERFORMAT && w == CF_UNICODETEXT) {
        Require(SetClipboardData(CF_UNICODETEXT, TextBlock()) != nullptr, "render delayed text");
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
}

int wmain(int argc, wchar_t** argv) {
    using namespace glimpse::shell::detail;
    const auto window = reinterpret_cast<HWND>(1);
    const ClipboardCapture captured{window, 42, 21};
    Require(captured.Matches(window, 42, 21), "original publication");
    Require(!captured.Matches(window, 42, 22), "newer same-manager copy");
    Require(!captured.Matches(window, 51, 21), "another application copied");
    Require(!captured.Matches(reinterpret_cast<HWND>(2), 42, 21), "foreground changed");
    Require(!captured.Matches(window, 0, 21), "unknown owner");
    puts("PASS capture attribution for original, newer copy, foreign owner and focus change");
    if (argc == 2 && !wcscmp(argv[1], L"--attribution")) return 0;
    // Never fall back to clearing a real clipboard just because isolation failed.
    // The session option is for an explicitly authorized, exclusive run.
    if (argc != 2 || wcscmp(argv[1], L"--session-clipboard")) {
        GUID id{};
        wchar_t stationName[40]{};
        Require(SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, stationName, 40), "unique station name");
        DWORD rights = WINSTA_ACCESSCLIPBOARD | WINSTA_ACCESSGLOBALATOMS | WINSTA_CREATEDESKTOP |
                       WINSTA_ENUMDESKTOPS | WINSTA_READATTRIBUTES;
        HWINSTA station = CreateWindowStationW(stationName, 0, rights, nullptr);
        Require(station != nullptr, "create isolated window station");
        Require(station && SetProcessWindowStation(station), "isolate window station");
        USEROBJECTFLAGS flags{};
        DWORD bytes = 0;
        Require(GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof(flags), &bytes) &&
                !(flags.dwFlags & WSF_VISIBLE), "verify private noninteractive station");
        HDESK desktop = CreateDesktopW(L"PlutoTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        Require(desktop && SetThreadDesktop(desktop), "isolate desktop");
    }
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr); wc.lpfnWndProc = OwnerProc; wc.lpszClassName = L"PlutoTestOwner";
    Require(RegisterClassW(&wc) != 0, "register owner");
    HWND owner = CreateWindowW(wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    Require(owner != nullptr, "create owner");
    for (bool delayed : {false, true}) {
        Require(OpenClipboard(owner) && EmptyClipboard(), "seed empty clipboard");
        if (delayed) SetClipboardData(CF_UNICODETEXT, nullptr);
        else Require(SetClipboardData(CF_UNICODETEXT, TextBlock()) != nullptr, "publish plain text");
        CloseClipboard();
        std::vector<Saved> saved;
        DWORD sequence = 0;
        Require(SaveClipboard(owner, saved, sequence) && !saved.empty(), "snapshot");
        Require(OpenClipboard(owner) && EmptyClipboard(), "simulate manager publication");
        RestoreLockedClipboard(saved);
        auto data = GetClipboardData(CF_UNICODETEXT);
        const auto text = static_cast<const wchar_t*>(GlobalLock(data));
        Require(text && !wcscmp(text, kMessage), "restored text");
        GlobalUnlock(data); CloseClipboard();
        printf("PASS %s text snapshot and restore\n", delayed ? "delayed" : "normal");
    }
    Require(OpenClipboard(owner) && EmptyClipboard(), "seed private clipboard format");
    Require(SetClipboardData(CF_PRIVATEFIRST, TextBlock()) != nullptr, "private format");
    CloseClipboard();
    const auto before = GetClipboardSequenceNumber();
    std::vector<Saved> skipped;
    DWORD sequence = 0;
    Require(!SaveClipboard(owner, skipped, sequence) && before == GetClipboardSequenceNumber() &&
            IsClipboardFormatAvailable(CF_PRIVATEFIRST), "reject private format without mutation");
    puts("PASS non-restorable format preserved");
    return 0;
}
