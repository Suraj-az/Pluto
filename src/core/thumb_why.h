// Pluto - Settings > General > "Check a file": why File Explorer shows an icon instead of a picture. Reads only: no registration
// change, no download of an online-only file, no thumbnail cache. Header-only like thumb_reg.h, so the tests use private registry files.
#pragma once
#include "thumb_reg.h"

namespace glimpse::thumbs {

struct WhyFacts {
    std::wstring ext;             // lower case, no dot
    bool folder = false, missing = false, online = false;   // online: kept online only, opening it would download it
    bool running = false;         // Pluto sits in the tray
    int drawn = -1;               // 1 = Pluto drew it just now, 0 = it found no picture, -1 = not tried
};
struct WhyReport {
    std::wstring title, body;
    std::wstring details;         // to copy: the type and the settings, never the file's name or folder
};

template <class F> WhyReport Explain(const WhyFacts& f, F mode, const std::wstring& classes = L"Software\\Classes") {
    WhyReport r;
    auto say = [&](const wchar_t* title, const std::wstring& body) { if (r.title.empty()) { r.title = title; r.body = body; } };
    const std::wstring dot = L"." + f.ext;
    const Draw how = DrawOf(f.ext);
    const Group* group = nullptr;
    for (auto& t : Types())
        if (t.group)
            for (auto& e : Split(t.exts))
                if (e == f.ext) for (auto& g : Groups()) if (!wcscmp(g.key, t.group)) group = &g;
    const Mode m = group ? mode(group->key) : Mode::Off;
    Entry e{f.ext, false, L"", nullptr, Why::Off};
    if (group) {
        for (auto& p : Plan([&](const wchar_t* k) { return wcscmp(k, group->key) ? Mode::Off : m; }, classes)) if (p.ext == f.ext) e = p;
    }
    const std::wstring other = ProviderName(e.foreign);
    const bool entry = group && SameText(RegStr(g_user, HandlerKey(classes, f.ext)), kClsid);
    const std::wstring dll = RegStr(g_user, ClsidKey(classes) + L"\\InprocServer32");
    const bool ready = entry && !dll.empty() && GetFileAttributesW(dll.c_str()) != INVALID_FILE_ATTRIBUTES;
    const bool icons = RegNum(g_user, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", L"IconsOnly") != 0;
    const std::wstring policy = PolicyBlocks();

    if (f.missing) say(L"Pluto can't find this file", L"It may have been moved or deleted, or its drive is not connected.");
    if (f.folder) say(L"Windows draws the pictures of folders", L"Pluto adds pictures for files only.");
    if (how == Draw::None)
        say(L"Pluto draws no picture for this type", L"Text, code and archives keep their icon on purpose, because a tiny picture of them says little. "
            L"Other types may simply not be supported. Space may still open a preview.");
    if (!group)
        say(L"This type has a picture inside Pluto only", dot + L" files show one in Pluto's grid and folder view. In File Explorer they keep their icon, "
            L"because other kinds of files use the same ending or Windows handles them itself.");
    if (!policy.empty()) say(L"A Windows policy is in the way", policy + L". Only the person who manages this PC can change that.");
    if (icons) say(L"File Explorer is set to show icons only", L"In File Explorer's Options, on the View tab, turn off \u201cAlways show icons, never thumbnails\u201d.");
    if (m == Mode::Off) say(L"Thumbnails are off for this type", std::wstring(L"Turn on \u201c") + (group ? group->label : L"") + L"\u201d under File Explorer thumbnails.");
    if (e.why == Why::DefaultApp) say(L"The default app draws this type", other + L" belongs to the app that opens " + dot + L" files, and Windows always asks it first. "
                                      L"If the picture is missing, that app didn't draw one.");
    if (e.why == Why::TakenBack) say(L"Another program took this type back", (other.empty() ? std::wstring(L"Another program") : other) + L" changed the entry after Pluto had it. Choose \u201c" +
                                     group->label + L"\u201d again to give it back to Pluto.");
    if (e.why == Why::Kept) say(L"Another program draws this type", other + L" draws " + dot + L" files, so Pluto stays out of the way. If its picture is missing, set \u201c" +
                                group->label + L"\u201d to \u201cAlways use Pluto\u201d.");
    if (!entry) say(L"Pluto is not registered for this type yet", L"Start the installed Pluto once, or turn \u201c" + std::wstring(group ? group->label : L"") + L"\u201d off and on again.");
    if (!ready) say(L"Part of Pluto is missing", L"File Explorer can't find Pluto's thumbnail file. Installing Pluto again puts it back.");
    if (f.online) say(L"This file is only online", L"Pluto never downloads a file for a thumbnail. Open it once, or choose \u201cAlways keep on this device\u201d.");
    if (!f.running) say(L"Pluto isn't running", L"File Explorer gets new pictures from Pluto only while it sits in the notification area.");
    if (f.drawn == 0) say(L"Pluto found no picture in this file", how == Draw::Saved || how == Draw::Office
                          ? L"The program that made it didn't save a preview picture inside. Many programs have a setting for that."
                          : L"The file may be damaged, empty or a variant Pluto can't read yet.");
    if (f.drawn > 0) say(L"Pluto can draw this file", L"Everything is set up. If File Explorer still shows an icon, it remembers an earlier try: it asks again when the file changes, "
                         L"or after Windows' Disk Cleanup has removed the saved thumbnails.");
    say(L"Everything is set up for this type", L"Pluto didn't try to draw this file.");

    auto yes = [](bool v) { return v ? L"yes" : L"no"; };
    r.details = L"Pluto thumbnail check\r\nType: " + dot + L"\r\nResult: " + r.title + L"\r\nGroup: " + (group ? group->label : L"none") + L"\r\nSetting: " +
                (m == Mode::Always ? L"always use Pluto" : m == Mode::Fill ? L"fill missing" : L"off") + L"\r\nPlan: " + WhyText(e.why) +
                L"\r\nOther provider: " + (other.empty() ? L"none" : other) + L"\r\nRegistered: " + yes(ready) + L"\r\nIn the tray: " + yes(f.running) +
                L"\r\nOnline only: " + yes(f.online) + L"\r\nIcons only: " + yes(icons) + L"\r\nPolicy: " + (policy.empty() ? L"none" : policy) +
                L"\r\nDrawn now: " + (f.drawn < 0 ? L"not tried" : yes(f.drawn != 0)) + L"\r\n";
    return r;
}

} // namespace glimpse::thumbs
