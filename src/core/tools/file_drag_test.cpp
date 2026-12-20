// Standalone regression harness. Keep production internals private to the transfer module.
// A private desktop shares the session clipboard. Capture only the transfer module's
// publications here. Exercise the real HDROP format and Windows folder target below.
#include <windows.h>
#include <shlobj.h>
namespace clipboard_test {
DWORD sequence = 40;
HGLOBAL files = nullptr, effect = nullptr;
int busy = 0;   // another app holds the clipboard for this many tries
BOOL Clear() {
    if (files) GlobalFree(files);
    if (effect) GlobalFree(effect);
    files = effect = nullptr;
    ++sequence;
    return TRUE;
}
HANDLE Publish(UINT format, HANDLE data) {
    if (format == CF_HDROP) files = data;
    else if (format == RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT)) effect = data;
    else return nullptr;
    ++sequence;
    return data;
}
}
#define OpenClipboard(owner) (clipboard_test::busy == 0 || clipboard_test::busy-- < 0)
#define EmptyClipboard() clipboard_test::Clear()
#define SetClipboardData clipboard_test::Publish
#define CloseClipboard() TRUE
#define GetClipboardSequenceNumber() clipboard_test::sequence
#include "../file_drag.cpp"
#undef GetClipboardSequenceNumber
#undef CloseClipboard
#undef SetClipboardData
#undef EmptyClipboard
#undef OpenClipboard
#include "files/fil_zip.h"
#include <filesystem>
#include <fstream>
#include <thread>
#include <cstdio>

using namespace glimpse;
using namespace glimpse::filedrag;
namespace fs = std::filesystem;

void Check(bool ok, const char* what) {
    if (!ok) { fprintf(stderr, "FAIL %s (Windows error %lu)\n", what, GetLastError()); ExitProcess(2); }
}

void CheckGestures() {
    HWND first = CreateWindowW(L"STATIC", nullptr, WS_POPUP | WS_VISIBLE, 0, 0, 32, 32, nullptr, nullptr, nullptr, nullptr);
    HWND second = CreateWindowW(L"STATIC", nullptr, WS_POPUP | WS_VISIBLE, 64, 64, 32, 32, nullptr, nullptr, nullptr, nullptr);
    Check(first && second, "private source windows");
    SetEnvironmentVariableW(L"PLUTO_TEST_DRAG_DIR", L"test");
    for (int i = 0; i < 256; ++i) {
        Ticket pending;
        SetCapture(first);
        Arm(first, {1, 1}, [&](Ticket t) { Check(!pending, "threshold fires once"); pending = t; });
        SendMessageW(first, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(2, 2));
        Check(!pending, "small motion stays a click");
        SendMessageW(first, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(64, 64));
        SendMessageW(first, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(66, 66));
        Check(pending && !pending->cancelled, "one armed transfer");
        SetCapture(second); // a late archive callback must leave its successor alone
        Check(pending->cancelled && GetCapture() == second, "capture loss cancels");
        Files(pending, {L"unused"});
        Check(GetCapture() == second, "stale callback preserves capture");
        ReleaseCapture();

        // Completion of the first transfer may arrive after another press on the very same control.
        SetCapture(first);
        Arm(first, {}, [](Ticket) {});
        Finish(pending);
        Check(GetCapture() == first, "late completion preserves a newer press on the same HWND");
        Cancel(first);
        Check(!GetCapture(), "closing a pending source releases only its own capture");

        SetCapture(first);
        Arm(first, {}, [&](Ticket) { Check(false, "released click started a drag"); });
        SendMessageW(first, WM_LBUTTONUP, 0, 0);
        SendMessageW(first, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(80, 80));
        ReleaseCapture();
    }
    SetEnvironmentVariableW(L"PLUTO_TEST_DRAG_DIR", nullptr);
    // No physical button is down on this desktop. A lost up message must clean up without further mouse input.
    SetCapture(first);
    Arm(first, {}, [](Ticket) { Check(false, "abandoned press started a drag"); });
    ULONGLONG end = GetTickCount64() + 3000;
    while (GetCapture() == first && GetTickCount64() < end) {
        MsgWaitForMultipleObjectsEx(0, nullptr, 100, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
    }
    Check(!GetCapture(), "missing button-up releases source capture");
    auto t = std::make_shared<Gesture>();
    t->source = first;
    Source source(t);
    Check(source.QueryContinueDrag(TRUE, MK_LBUTTON) == DRAGDROP_S_CANCEL, "Escape cancels");
    Check(source.QueryContinueDrag(FALSE, 0) == DRAGDROP_S_DROP, "release completes");
    t->cancelled = true;
    Check(source.QueryContinueDrag(FALSE, MK_LBUTTON) == DRAGDROP_S_CANCEL, "closed source cancels");
    ComPtr<DragData> real;
    real.Attach(new DragData);
    puts("Testing native OLE cancellation on the private desktop"); fflush(stdout);
    for (int i = 0; i < 64; ++i) {
        // OLE waits for input on some Windows builds before calling QueryContinueDrag.
        PostThreadMessageW(GetCurrentThreadId(), WM_MOUSEMOVE, 0, 0);
        DWORD effect = DROPEFFECT_NONE;
        Check(DoDragDrop(real.Get(), &source, DROPEFFECT_COPY, &effect) == DRAGDROP_S_CANCEL,
              "Windows exits a cancelled Pluto source");
        Check(effect == DROPEFFECT_NONE && !GetCapture(), "OLE releases capture after cancellation");
    }
    puts("Native cancellation completed"); fflush(stdout);
    DestroyWindow(first);
    DestroyWindow(second);
    Check(!GetCapture(), "no capture after 256 cycles");
}

void CheckShellCopy(const fs::path& input, const fs::path& output) {
    Check(fs::create_directory(output), "fresh independent copy destination");
    ComPtr<IShellItem> item, folder;
    ComPtr<IDataObject> data;
    ComPtr<IDropTarget> target;
    Check(SUCCEEDED(SHCreateItemFromParsingName(input.c_str(), nullptr, IID_PPV_ARGS(&item))) &&
          SUCCEEDED(item->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data))), "Windows shell source");
    Check(SUCCEEDED(SHCreateItemFromParsingName(output.c_str(), nullptr, IID_PPV_ARGS(&folder))) &&
          SUCCEEDED(folder->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&target))), "independent Windows target");
    DWORD effect = DROPEFFECT_COPY;
    Check(SUCCEEDED(target->DragEnter(data.Get(), MK_CONTROL | MK_LBUTTON, {}, &effect)) && (effect & DROPEFFECT_COPY),
          "independent file drag accepted");
    effect = DROPEFFECT_COPY;
    Check(SUCCEEDED(target->Drop(data.Get(), MK_CONTROL, {}, &effect)), "Windows-to-Windows drop");
    std::ifstream sent(input, std::ios::binary), received(output / input.filename(), std::ios::binary);
    std::string a{std::istreambuf_iterator<char>(sent), {}}, b{std::istreambuf_iterator<char>(received), {}};
    Check(!a.empty() && a == b, "independent copy matches source");
}

void CheckClipboard(const fs::path& zipPath) {
    using namespace clipboard_test;
    zip::Archive archive;
    Check(archive.Open(zipPath.c_str(), 16), "read clipboard fixture");
    const std::vector<DragEntry> entries{{L"café.txt", L"folder/café.txt", false, 7}, {L"empty", {}, true, 0}};
    std::wstring error;
    auto copy = [&](DWORD before, bool cancel) {
        return CopyVirtual(nullptr, entries,
            [&](const DragEntry& entry, const std::wstring& dest, std::wstring&) {
                auto item = archive.Find(entry.raw.c_str());
                return item && archive.CopyToNewFile(*item, dest, [] { return false; });
            }, before, [=] { return cancel; }, error);
    };
    busy = 20;
    Check(copy(sequence, false) && files && effect && !busy && !Copying(), "publish selected files once the clipboard is free");
    auto paths = ReadPaths(static_cast<HDROP>(files));
    Check(paths.size() == 2 && fs::path(paths.front()).filename() == L"café.txt" &&
          fs::is_directory(paths.back()), "clipboard file and empty folder");
    auto value = static_cast<const DWORD*>(GlobalLock(effect));
    Check(value && *value == DROPEFFECT_COPY, "clipboard requests a copy");
    GlobalUnlock(effect);
    const auto staged = fs::path(paths.front());
    const auto root = staged.parent_path().parent_path();
    Check(StillOnClipboard(root.native()), "clipboard keeps staged file alive");
    CheckShellCopy(staged, zipPath.parent_path() / L"paste");
    auto published = files;
    Check(!copy(sequence - 1, false) && files == published, "newer clipboard content wins");
    Check(!copy(sequence, true) && files == published, "superseded copy never publishes");
    fs::last_write_time(root, fs::file_time_type::clock::now() - std::chrono::hours(2));
    SweepDragTemp();
    Check(fs::exists(staged), "current clipboard survives idle sweep");
    Clear();
    SweepDragTemp();
    Check(!fs::exists(root), "expired clipboard can be swept");
    puts("PASS clipboard selection, Windows copy, supersession and lifetime");
}

int wmain(int argc, wchar_t** argv) {
    Check(argc == 3, "expected empty destination directory and ZIP fixture");
    const fs::path dest = argv[1];
    // CreateDesktop does not switch the input desktop. All test HWNDs live here.
    HDESK desktop = CreateDesktopW(Format(L"PlutoDragTest-%lu", GetCurrentProcessId()).c_str(),
                                   nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    Check(desktop && SetThreadDesktop(desktop), "private desktop");
    Check(SUCCEEDED(OleInitialize(nullptr)), "UI STA");
    CheckShellCopy(argv[2], dest.parent_path() / L"before");
    CheckGestures();
    CheckClipboard(argv[2]);
    {
        // A busy drop target blocks the UI thread: the heartbeat must go on without it, and stop with the drag.
        static std::atomic<int> beats{0};
        SetKeepAlive([] { ++beats; });
        { KeepAlive alive; Sleep(2600); }
        int during = beats;
        Sleep(2300);
        Check(during >= 2 && beats == during, "heartbeat while the UI thread is blocked");
        SetKeepAlive(nullptr);
    }

    HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE stop = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    DWORD cookie = 0;
    std::atomic<unsigned> extractions{0};
    std::thread provider([&] {
        Check(SetThreadDesktop(desktop) && SUCCEEDED(OleInitialize(nullptr)), "provider STA");
        {
            ComPtr<DragData> d;
            d.Attach(new DragData);
            d->entries = {{L"folder", {}, true, 0}, {L"folder\\caf\u00e9.txt", {}, false, 7},
                          {L"empty", {}, true, 0}, {L"zero.txt", {}, false, 0}};
            zip::Archive archive;
            Check(archive.Open(argv[2], 16), "read ZIP fixture");
            auto providerId = GetCurrentThreadId();
            d->extract = [&, providerId](const DragEntry& e, const std::wstring& path, std::wstring&) {
                Check(GetCurrentThreadId() == providerId, "materialize on provider STA");
                ++extractions;
                auto raw = e.rel;
                std::replace(raw.begin(), raw.end(), L'\\', L'/');
                const auto* entry = archive.Find(raw.c_str());
                return entry && archive.CopyToNewFile(*entry, path, [] { return false; });
            };
            Registration reg;
            Check(SUCCEEDED(CoCreateInstance(CLSID_StdGlobalInterfaceTable, nullptr, CLSCTX_INPROC_SERVER,
                                             IID_PPV_ARGS(&reg.table))), "provider GIT");
            Check(SUCCEEDED(reg.table->RegisterInterfaceInGlobal(d.Get(), IID_IDataObject, &reg.cookie)), "marshal drag data");
            cookie = reg.cookie;
            SetEvent(ready);
            while (MsgWaitForMultipleObjectsEx(1, &stop, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1) {
                MSG m;
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
            }
        }
        OleUninitialize();
    });
    Check(WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0, "provider ready");
    {
        ComPtr<IGlobalInterfaceTable> git;
        ComPtr<IDataObject> data;
        Check(SUCCEEDED(CoCreateInstance(CLSID_StdGlobalInterfaceTable, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&git))) &&
              SUCCEEDED(git->GetInterfaceFromGlobal(cookie, IID_PPV_ARGS(&data))), "target obtains OLE proxy");
        InitFormats();
        FORMATETC desc{g_cfDesc, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM sm{};
        Check(SUCCEEDED(data->GetData(&desc, &sm)), "descriptors");
        auto* group = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(sm.hGlobal));
        Check(group && group->cItems == 4 && !wcscmp(group->fgd[1].cFileName, L"folder\\caf\u00e9.txt"), "Unicode hierarchy");
        GlobalUnlock(sm.hGlobal);
        ReleaseStgMedium(&sm);
        Check(!extractions, "hover does not unpack");
        FORMATETC stream{g_cfContents, nullptr, DVASPECT_CONTENT, 1, TYMED_ISTREAM};
        Check(SUCCEEDED(data->GetData(&stream, &sm)), "virtual stream");
        char bytes[8]{};
        ULONG read = 0;
        Check(SUCCEEDED(sm.pstm->Read(bytes, sizeof bytes, &read)) && read == 7 && !strcmp(bytes, "payload"), "stream bytes");
        ReleaseStgMedium(&sm);
        FORMATETC files{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        for (int i = 0; i < 8; ++i) {
            Check(SUCCEEDED(data->GetData(&files, &sm)), "path target");
            auto paths = ReadPaths(static_cast<HDROP>(sm.hGlobal));
            Check(paths.size() == 3 && fs::is_directory(paths[1]) && fs::file_size(paths[2]) == 0, "real path list");
            ReleaseStgMedium(&sm);
        }
        ComPtr<IShellItem> folder;
        ComPtr<IDropTarget> target;
        Check(SUCCEEDED(SHCreateItemFromParsingName(dest.c_str(), nullptr, IID_PPV_ARGS(&folder))) &&
              SUCCEEDED(folder->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&target))), "Windows folder target");
        DWORD effect = DROPEFFECT_COPY;
        Check(SUCCEEDED(target->DragEnter(data.Get(), MK_LBUTTON | MK_CONTROL, {}, &effect)) && (effect & DROPEFFECT_COPY), "folder accepts copy");
        effect = DROPEFFECT_COPY;
        Check(SUCCEEDED(target->Drop(data.Get(), MK_CONTROL, {}, &effect)), "Windows folder drop");
        auto child = dest / L"folder" / L"caf\u00e9.txt";
        for (int i = 0; i < 100 && !fs::exists(child); ++i) Sleep(20);
        std::ifstream result(child, std::ios::binary);
        std::string content{std::istreambuf_iterator<char>(result), {}};
        Check(content == "payload" && fs::is_directory(dest / L"empty") && fs::file_size(dest / L"zero.txt") == 0, "destination bytes and folders");
        Check(extractions == 2, "mixed format requests extract each file once");
    }
    SetEvent(stop);
    provider.join();
    CloseHandle(ready); CloseHandle(stop);
    CheckShellCopy(argv[2], dest.parent_path() / L"after");
    OleUninitialize();
    puts("PASS 256 gesture cycles, 64 cancelled OLE loops, cross-apartment virtual streams and paths, Windows folder copy");
    return 0;
}
