// Pluto - protocol between Pluto (shell_dialog.cpp) and the hook DLL loaded into another process
// (src/shellhook/glimpse_hook.cpp, built as PlutoHook64.dll and PlutoHook32.dll).
//
// Why a DLL at all: a common Open / Save dialog (and its item view) lives inside the application that
// opened it, not in Explorer, so it is not in IShellWindows. Its IShellBrowser is only reachable from inside
// that process (CWM_GETISHELLBROWSER = WM_USER + 7 returns a raw pointer). Pluto installs a WH_GETMESSAGE
// hook on the dialog's thread only, posts a request message to the dialog, and the hook procedure answers
// on the dialog's own UI thread with WM_COPYDATA. Nothing else in the target process is touched; the DLL
// unloads after Pluto unhooks.
//
// Header only, no dependencies: included by both sides (and by 32-bit builds).
#pragma once
#include <stdint.h>

namespace glimpse::dlgproto {

// RegisterWindowMessageW name of the request (posted to the dialog's top-level HWND).
//   wParam = (kind << 24) | (id & 0xFFFFFF)
//   lParam = the HWND that receives the WM_COPYDATA reply (HWNDs are 32-bit values on both architectures)
constexpr wchar_t kRequestMessage[] = L"Pluto.DialogRequest.v1";
// Exported hook procedure name in the DLL.
constexpr char kHookProc[] = "PlutoGetMsgProc";
// Select requests read the path to select from this file mapping (UTF-16, NUL-terminated).
constexpr wchar_t kArgMapping[] = L"Local\\Pluto.DialogArg.v1";
constexpr uint32_t kArgMappingBytes = 65536;

enum Kind : uint32_t {
    kSelection = 1,   // focused/selected item + navigation list (selection when 2+, else the whole view)
    kPoll = 2,        // focused index + selection count only (cheap; "follow the selection")
    kSelect = 3,      // select + focus + scroll to the item named in the arg mapping
};

constexpr uintptr_t kCopyDataTag = 0x474C4450;   // COPYDATASTRUCT::dwData ('GLDP')
constexpr uint32_t kMagic = 0x31504C47;          // 'GLP1'
constexpr uint32_t kMaxItems = 200000;            // cap on the navigation list

enum Flags : uint32_t {
    kOk = 1,          // the view was found and the request was carried out
    kCut = 2,         // the list was cut at kMaxItems
};

// WM_COPYDATA payload: header, then `count` NUL-terminated UTF-16 strings (full paths, view order).
struct Reply {
    uint32_t magic;
    uint32_t kind;
    uint32_t id;
    uint32_t flags;
    int32_t focus;    // focused item index in the view (-1 none)
    int32_t nSel;     // number of selected items
    int32_t index;    // position of the focused/selected item in the list (-1 if not in it)
    int32_t count;    // number of strings that follow
};

// ---- 32-bit helper (PlutoHook32.exe <glimpse pid>): message-only window found by class + title.
constexpr wchar_t kHelperClass[] = L"PlutoHook32Server";
constexpr wchar_t kHelperTitle[] = L"Pluto.Hook32.";   // + Pluto's pid
constexpr uintptr_t kHelperTag = 0x47483332;               // 'GH32'
// WM_COPYDATA payload sent to the helper: hook `tid`, then post the request to `dialog`.
struct HelperRequest {
    uint32_t tid;
    uint32_t dialog;   // HWND
    uint32_t wParam;   // request wParam (kind << 24 | id)
    uint32_t reply;    // HWND that receives the answer
};

} // namespace glimpse::dlgproto
