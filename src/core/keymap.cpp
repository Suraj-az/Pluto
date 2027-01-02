// Pluto - named keyboard shortcuts. See keymap.h.
#include "keymap.h"
#include "config.h"
#include "util.h"
#include <algorithm>

namespace glimpse::keys {
namespace {

// Areas whose actions are live everywhere (they conflict with every other area).
bool GlobalArea(const wchar_t* a) {
    return !wcscmp(a, L"General") || !wcscmp(a, L"Navigation") || !wcscmp(a, L"View");
}

const std::vector<Action> kActions = {
    // ---- General (host)
    {L"close",          L"General", L"Close the preview",            L"Space / Esc"},
    {L"open_default",   L"General", L"Open in the default app",      L"Enter"},
    {L"open_with",      L"General", L"Open with…",              L"Ctrl+Shift+O"},
    {L"quick_edit",     L"General", L"Quick Edit",                   L"E"},
    {L"copy_file",      L"General", L"Copy the file",                L"Ctrl+C", true},
    {L"copy_path",      L"General", L"Copy the path",                L"Ctrl+Shift+C"},
    {L"copy_view",      L"General", L"Copy what the preview shows as an image", L"Shift+C"},
    {L"show_in_folder", L"General", L"Show in folder",               L"Ctrl+Shift+E"},
    {L"properties",     L"General", L"File properties",              L"Alt+Enter"},
    {L"menu",           L"General", L"Open the context menu",        L"Shift+F10 / Apps"},
    {L"settings",       L"General", L"Open Settings",                L"Ctrl+Comma"},
    {L"info.toggle",    L"General", L"Show / hide Info",            L"I / Shift+I"},
    {L"view.on_top",    L"General", L"Keep the preview on top",      L"Ctrl+T"},
    {L"view.focus_controls", L"General", L"Focus preview controls", L"F6"},
    {L"view.center",    L"General", L"Centre the preview window",    L"Ctrl+M"},
    {L"view.follow_selection", L"General", L"Follow Explorer selection", L"Ctrl+Shift+F"},
    {L"view.keep_size", L"General", L"Remember the window size, on / off", L""},
    {L"fun.confetti",   L"General", L"Confetti",                     L"Ctrl+Alt+Shift+F"},
    {L"quick.search", L"General", L"Find a quick action", L"Ctrl+Shift+P"},
    // ---- Navigation (host)
    {L"next",           L"Navigation", L"Next file",                 L"Right / Down"},
    {L"prev",           L"Navigation", L"Previous file",             L"Left / Up"},
    {L"back",           L"Navigation", L"Back (out of a folder or archive)", L"Backspace / Alt+Left"},
    {L"sequence_play",  L"Navigation", L"Play an image sequence",    L"Ctrl+Enter"},
    {L"view.grid",      L"Navigation", L"Grid of the selected files / single file", L"Tab"},
    // ---- View (host: fullscreen; previewers: zoom)
    {L"fullscreen",     L"View", L"Full screen",                     L"F / F11"},
    {L"zoom_in",        L"View", L"Zoom in",                         L"Plus / Ctrl+Plus"},
    {L"zoom_out",       L"View", L"Zoom out",                        L"Minus / Ctrl+Minus"},
    {L"zoom_fit",       L"View", L"Zoom to fit",                     L"0 / Ctrl+0"},
    {L"zoom_100",       L"View", L"Actual size (100%)",              L"1"},
    // ---- Video & audio (media previewer, sequence player)
    {L"media.play_pause",  L"Video & audio", L"Play / pause", L"Space", false, true},
    {L"media.shuttle_back", L"Video & audio", L"Play backwards (again: faster)", L"J"},
    {L"media.stop",        L"Video & audio", L"Stop (hold + J / L: step)", L"K"},
    {L"media.shuttle_fwd", L"Video & audio", L"Play (again: faster)", L"L"},
    {L"media.seek_back",   L"Video & audio", L"Back 10 seconds",     L"Shift+J"},
    {L"media.seek_fwd",    L"Video & audio", L"Forward 10 seconds",  L"Shift+L"},
    {L"media.step_back",   L"Video & audio", L"Back 5 seconds",      L"Ctrl+Left"},
    {L"media.step_fwd",    L"Video & audio", L"Forward 5 seconds",   L"Ctrl+Right"},
    {L"media.frame_prev",  L"Video & audio", L"Previous frame",      L"Comma"},
    {L"media.frame_next",  L"Video & audio", L"Next frame",          L"Period"},
    {L"media.volume_up",   L"Video & audio", L"Volume up",           L"Ctrl+Up"},
    {L"media.volume_down", L"Video & audio", L"Volume down",         L"Ctrl+Down"},
    {L"media.mute",        L"Video & audio", L"Mute",                L"M"},
    {L"media.loop",        L"Video & audio", L"Loop",                L"R"},
    {L"media.start",       L"Video & audio", L"Go to start",         L"Home"},
    {L"media.end",         L"Video & audio", L"Go to end",           L"End"},
    {L"media.copy_frame",  L"Video & audio", L"Copy the current frame", L"Ctrl+C"},
    {L"media.waveform",    L"Video & audio", L"Show / hide the waveform", L"W"},
    {L"media.spectrogram", L"Video & audio", L"Show / hide the spectrogram (music)", L"S"},
    // ---- Images
    {L"image.rotate_right", L"Images", L"Rotate right",              L"R"},
    {L"image.rotate_left",  L"Images", L"Rotate left",               L"Shift+R"},
    {L"image.play_pause",   L"Images", L"Play / pause animation",    L"K"},
    {L"image.prev_frame",   L"Images", L"Previous frame of an animation", L"Comma"},
    {L"image.next_frame",   L"Images", L"Next frame of an animation", L"Period"},
    {L"image.copy",         L"Images", L"Copy the image / selected text", L"Ctrl+C"},
    {L"image.text",         L"Images", L"Select text in the image",  L"T"},
    {L"image.pick",         L"Images", L"Pick a colour (click copies it)", L"C"},
    {L"image.background",   L"Images", L"Background of transparent images", L"B"},
    {L"image.next_plane",   L"Images", L"Next plane or layout (FITS, CAD)", L"N"},
    {L"image.prev_plane",   L"Images", L"Previous plane or layout (FITS, CAD)", L"Shift+N"},
    // ---- Documents (PDF, text, code, CSV, markdown)
    {L"doc.find",        L"Documents", L"Find",                      L"Ctrl+F"},
    {L"doc.find_next",   L"Documents", L"Find next",                 L"F3"},
    {L"doc.find_prev",   L"Documents", L"Find previous",             L"Shift+F3"},
    {L"doc.select_all",  L"Documents", L"Select all",                L"Ctrl+A"},
    {L"doc.copy",        L"Documents", L"Copy the selection",        L"Ctrl+C"},
    {L"doc.goto_page",   L"Documents", L"Go to page (PDF, books)",   L"G / Ctrl+G"},
    {L"doc.two_pages",   L"Documents", L"Two pages side by side (PDF, comics)", L"2"},
    {L"doc.page_up",     L"Documents", L"Page up",                   L"PgUp"},
    {L"doc.page_down",   L"Documents", L"Page down",                 L"PgDn"},
    {L"doc.top",         L"Documents", L"Top",                       L"Home"},
    {L"doc.bottom",      L"Documents", L"Bottom",                    L"End"},
    // ---- 3D models
    {L"model.wireframe", L"3D", L"Wireframe",                        L"W"},
    {L"model.grid",      L"3D", L"Grid",                             L"G"},
    {L"model.turntable", L"3D", L"Turntable (auto-rotate)",          L"T"},
    {L"model.textures",  L"3D", L"Textures on / off",                L"X"},
    {L"model.stats",     L"3D", L"Model statistics",                 L"none"},
    {L"model.anim_play", L"3D", L"Play / pause animation",           L"P"},
    {L"model.anim_prev_frame", L"3D", L"Previous animation frame",   L"Comma"},
    {L"model.anim_next_frame", L"3D", L"Next animation frame",       L"Period"},
    {L"model.full_scene", L"3D", L"Blender: full scene / fast view",  L"S"},
    {L"model.find_links", L"3D", L"Find missing textures",           L"L"},
    {L"model.bones",     L"3D", L"Show bones",                       L"B"},
    {L"model.measure",   L"3D", L"Measure",                          L"M"},
    {L"model.next_part", L"3D", L"Next part on its own",             L"N"},
    {L"model.prev_part", L"3D", L"Previous part on its own",         L"Shift+N"},
    {L"model.all_parts", L"3D", L"Show all parts",                   L"A"},
    {L"model.orbit_left",  L"3D", L"Orbit left",                     L"Ctrl+Left"},
    {L"model.orbit_right", L"3D", L"Orbit right",                    L"Ctrl+Right"},
    {L"model.orbit_up",    L"3D", L"Orbit up",                       L"Ctrl+Up"},
    {L"model.orbit_down",  L"3D", L"Orbit down",                     L"Ctrl+Down"},
    // ---- Image sequences
    {L"seq.fps_up",      L"Image sequences", L"Faster frame rate",   L"Ctrl+Plus"},
    {L"seq.fps_down",    L"Image sequences", L"Slower frame rate",   L"Ctrl+Minus"},
    // ---- Quick Edit windows (all editors)
    {L"edit.save",       L"Editor", L"Save",                         L"Ctrl+S"},
    {L"edit.save_as",    L"Editor", L"Save as…",                L"Ctrl+Shift+S"},
    {L"edit.undo",       L"Editor", L"Undo",                         L"Ctrl+Z"},
    {L"edit.redo",       L"Editor", L"Redo",                         L"Ctrl+Y / Ctrl+Shift+Z"},
    {L"edit.close",      L"Editor", L"Close the editor",             L"Esc"},
    {L"edit.export",     L"Editor", L"Export",                       L"Ctrl+E"},
    {L"edit.cell_newline", L"Editor", L"Workbook: new line in the cell", L"Alt+Enter"},
    {L"edit.rename",     L"Editor", L"Rename (name used when saving)", L"F2"},
    // image editor tools
    {L"edit.image_inspector", L"Editor", L"Image: show or hide properties", L"F4"},
    {L"edit.image_original", L"Editor", L"Image: hold to see original", L"Y"},
    {L"edit.image_zoom_selection", L"Editor", L"Image: zoom to selection", L"Z"},
    {L"edit.tool_select",  L"Editor", L"Tool: select / move",        L"V"},
    {L"edit.tool_crop",    L"Editor", L"Tool: crop",                 L"C"},
    {L"edit.tool_pen",     L"Editor", L"Tool: pen",                  L"P"},
    {L"edit.tool_highlight", L"Editor", L"Tool: highlighter",        L"H"},
    {L"edit.tool_arrow",   L"Editor", L"Tool: arrow",                L"A"},
    {L"edit.tool_rect",    L"Editor", L"Tool: rectangle",            L"B"},
    {L"edit.tool_ellipse", L"Editor", L"Tool: ellipse",              L"O"},
    {L"edit.tool_text",    L"Editor", L"Tool: text",                 L"T"},
    {L"edit.tool_redact",  L"Editor", L"Tool: redact",               L"X"},
    // video/audio editor
    {L"edit.mark_in",      L"Editor", L"Set in point",               L"I"},
    {L"edit.mark_out",     L"Editor", L"Set out point",              L"O"},
    {L"edit.split",        L"Editor", L"Split at the playhead",      L"S / Ctrl+K"},
    {L"edit.delete",       L"Editor", L"Delete the selection",       L"Delete"},
    // video editor: several clips
    {L"edit.add_clips",    L"Editor", L"Add media to the timeline",  L"Ctrl+I"},
    {L"edit.insert_clip",  L"Editor", L"Insert clips at the playhead", L"Ctrl+Shift+I"},
    {L"edit.duplicate",    L"Editor", L"Duplicate selected clips or pages", L"Ctrl+D"},
    {L"edit.pdf_move_up",  L"Editor", L"Move selected PDF pages up",   L"Ctrl+Up"},
    {L"edit.pdf_move_down",L"Editor", L"Move selected PDF pages down", L"Ctrl+Down"},
    {L"edit.clip_copy",  L"Editor", L"Copy selected clips",          L"Ctrl+C"},
    {L"edit.clip_cut",   L"Editor", L"Cut selected clips",           L"Ctrl+X"},
    {L"edit.clip_paste", L"Editor", L"Paste clips at the playhead",  L"Ctrl+V"},
    {L"edit.row_up",     L"Editor", L"Select clip above",            L"Ctrl+Shift+Up"},
    {L"edit.row_down",   L"Editor", L"Select clip below",            L"Ctrl+Shift+Down"},
    {L"edit.snap",         L"Editor", L"Snapping on / off",          L"N"},
    {L"edit.save_draft",   L"Editor", L"Save a draft of the edit",   L"none"},
    {L"edit.open_draft",   L"Editor", L"Open a draft",               L"none"},
    {L"edit.transition",   L"Editor", L"Transition at the nearest joint", L"Ctrl+T"},
    // video editor: clip settings, text, audio, markers, format (2.2 part B)
    {L"edit.tool_clip",    L"Editor", L"Tool: clip (speed, look, motion)", L"Q"},
    {L"edit.clip_faster",  L"Editor", L"Selected clip faster",       L"Ctrl+Shift+Period"},
    {L"edit.clip_slower",  L"Editor", L"Selected clip slower (slow motion)", L"Ctrl+Shift+Comma"},
    {L"edit.reverse",      L"Editor", L"Reverse the selected clip",  L"Ctrl+Shift+R"},
    {L"edit.freeze",       L"Editor", L"Freeze frame at the playhead", L"Shift+F"},
    {L"edit.add_title",    L"Editor", L"Add a title at the playhead", L"Ctrl+Shift+T"},
    {L"edit.import_subs",  L"Editor", L"Import subtitles (.srt / .vtt)", L"none"},
    {L"edit.detach_audio", L"Editor", L"Detach the clip's audio",    L"Ctrl+L"},
    {L"edit.ducking",      L"Editor", L"Auto ducking on / off",      L"Ctrl+Shift+D"},
    {L"edit.voiceover",    L"Editor", L"Record a voice-over at the playhead", L"Ctrl+R"},
    {L"edit.marker",       L"Editor", L"Add / remove a marker",      L"M"},
    {L"edit.marker_next",  L"Editor", L"Next marker",                L"Shift+M"},
    {L"edit.marker_prev",  L"Editor", L"Previous marker",            L"Ctrl+Shift+M"},
    {L"edit.split_markers", L"Editor", L"Split at every marker",     L"Ctrl+Shift+K"},
    {L"edit.aspect",       L"Editor", L"Next project shape (16:9, 9:16 …)", L"Ctrl+Shift+A"},
    {L"edit.safe_area",    L"Editor", L"Safe-area guides on / off",  L"Ctrl+Quote"},
    {L"edit.bleep",        L"Editor", L"Bleep the marked range (or remove the bleep)", L"B"},
};

struct Named { UINT vk; const wchar_t* canon; const wchar_t* display; };
const Named kNames[] = {
    {VK_SPACE, L"Space", L"Space"}, {VK_ESCAPE, L"Esc", L"Esc"}, {VK_RETURN, L"Enter", L"Enter"},
    {VK_BACK, L"Backspace", L"Backspace"}, {VK_TAB, L"Tab", L"Tab"}, {VK_DELETE, L"Delete", L"Delete"},
    {VK_INSERT, L"Insert", L"Insert"}, {VK_HOME, L"Home", L"Home"}, {VK_END, L"End", L"End"},
    {VK_PRIOR, L"PgUp", L"PgUp"}, {VK_NEXT, L"PgDn", L"PgDn"},
    {VK_LEFT, L"Left", L"←"}, {VK_RIGHT, L"Right", L"→"}, {VK_UP, L"Up", L"↑"}, {VK_DOWN, L"Down", L"↓"},
    {VK_APPS, L"Apps", L"Menu key"}, {VK_PAUSE, L"Pause", L"Pause"}, {VK_SNAPSHOT, L"PrtSc", L"PrtSc"},
    {VK_OEM_PLUS, L"Plus", L"+"}, {VK_OEM_MINUS, L"Minus", L"−"}, {VK_OEM_COMMA, L"Comma", L","},
    {VK_OEM_PERIOD, L"Period", L"."}, {VK_OEM_2, L"Slash", L"/"}, {VK_OEM_1, L"Semicolon", L";"},
    {VK_OEM_7, L"Quote", L"'"}, {VK_OEM_4, L"LBracket", L"["}, {VK_OEM_6, L"RBracket", L"]"},
    {VK_OEM_5, L"Backslash", L"\\"}, {VK_OEM_3, L"Backtick", L"`"},
    {VK_MULTIPLY, L"NumMultiply", L"Num *"}, {VK_DIVIDE, L"NumDivide", L"Num /"},
};

// Numpad keys behave like their main-row twins.
UINT Normalize(UINT vk) {
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return '0' + (vk - VK_NUMPAD0);
    if (vk == VK_ADD) return VK_OEM_PLUS;
    if (vk == VK_SUBTRACT) return VK_OEM_MINUS;
    if (vk == VK_DECIMAL) return VK_OEM_PERIOD;
    return vk;
}

std::wstring Trim(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t"), b = s.find_last_not_of(L" \t");
    return a == std::wstring::npos ? L"" : s.substr(a, b - a + 1);
}

UINT ParseKey(const std::wstring& name) {
    std::wstring n = ToLower(Trim(name));
    if (n.empty()) return 0;
    for (auto& k : kNames)
        if (n == ToLower(k.canon) || n == ToLower(k.display)) return k.vk;
    if (n == L"escape") return VK_ESCAPE;
    if (n == L"return") return VK_RETURN;
    if (n == L"del") return VK_DELETE;
    if (n == L"ins") return VK_INSERT;
    if (n == L"pageup") return VK_PRIOR;
    if (n == L"pagedown") return VK_NEXT;
    if (n == L"menu") return VK_APPS;
    if (n == L"-" || n == L"−") return VK_OEM_MINUS;
    if (n == L"=") return VK_OEM_PLUS;
    if (n.size() == 1 && ((n[0] >= L'a' && n[0] <= L'z') || (n[0] >= L'0' && n[0] <= L'9'))) return towupper(n[0]);
    if (n[0] == L'f' && n.size() <= 3) {
        int f = _wtoi(n.c_str() + 1);
        if (f >= 1 && f <= 24) return VK_F1 + f - 1;
    }
    if (n.rfind(L"num", 0) == 0 && n.size() == 4 && iswdigit(n[3])) return VK_NUMPAD0 + (n[3] - L'0');
    return 0;
}

std::wstring KeyText(UINT vk, bool canonical) {
    for (auto& k : kNames) if (k.vk == vk) return canonical ? k.canon : k.display;
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::wstring(1, (wchar_t)vk);
    if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return L"Num" + std::to_wstring(vk - VK_NUMPAD0);
    if (vk == VK_ADD) return canonical ? L"Plus" : L"+";
    if (vk == VK_SUBTRACT) return canonical ? L"Minus" : L"−";
    if (vk == VK_DECIMAL) return canonical ? L"Period" : L".";
    // Layout-specific keys: ask the keyboard layout for the character.
    UINT ch = MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) & 0xFFFF;
    if (ch && !canonical) return std::wstring(1, (wchar_t)towupper((wint_t)ch));
    wchar_t buf[16];
    swprintf_s(buf, L"VK%02X", vk);
    return buf;
}

std::wstring Join(const std::vector<Combo>& cs, bool canonical) {
    std::wstring s;
    for (auto& c : cs) {
        if (c.Empty()) continue;
        if (!s.empty()) s += L" / ";
        s += canonical ? Canonical(c) : Text(c);
    }
    return s;
}

std::wstring IniKey(const std::wstring& id) { return L"key." + id; }

} // namespace

const std::vector<Action>& Actions() { return kActions; }

const Action* Find(const std::wstring& id) {
    for (auto& a : kActions) if (id == a.id) return &a;
    return nullptr;
}

std::vector<std::wstring> Areas() {
    std::vector<std::wstring> r;
    for (auto& a : kActions)
        if (std::find(r.begin(), r.end(), a.area) == r.end()) r.push_back(a.area);
    return r;
}

bool IsModifierKey(UINT vk) {
    switch (vk) {
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
    case VK_MENU: case VK_LMENU: case VK_RMENU: case VK_LWIN: case VK_RWIN: case VK_CAPITAL: case VK_NUMLOCK:
        return true;
    }
    return false;
}

std::wstring KeyName(UINT vk) { return IsModifierKey(vk) ? L"" : KeyText(vk, false); }

bool Parse(const std::wstring& text, Combo& out) {
    out = {};
    std::wstring t = Trim(text);
    if (t.empty()) return false;
    // Split on '+', but a trailing "+" (or "++") is the plus key itself: "Ctrl++".
    std::vector<std::wstring> parts;
    std::wstring cur;
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] == L'+' && !cur.empty()) { parts.push_back(cur); cur.clear(); }
        else cur += t[i];
    }
    if (!cur.empty()) parts.push_back(cur);
    for (size_t i = 0; i < parts.size(); ++i) {
        std::wstring p = ToLower(Trim(parts[i]));
        bool last = i + 1 == parts.size();
        if (!last || parts.size() > 1) {
            if (p == L"ctrl" || p == L"control") { out.ctrl = true; continue; }
            if (p == L"shift") { out.shift = true; continue; }
            if (p == L"alt") { out.alt = true; continue; }
        }
        if (!last) return false;
        out.vk = ParseKey(p == L"+" ? L"plus" : parts[i]);
    }
    return out.vk != 0;
}

std::vector<Combo> ParseList(const std::wstring& text) {
    std::vector<Combo> r;
    std::wstring t = Trim(text);
    if (t.empty() || ToLower(t) == L"none") return r;
    size_t pos = 0;
    while (pos <= t.size()) {
        size_t sep = t.find(L" / ", pos);
        std::wstring one = t.substr(pos, sep == std::wstring::npos ? std::wstring::npos : sep - pos);
        Combo c;
        if (Parse(one, c)) r.push_back(c);
        if (sep == std::wstring::npos) break;
        pos = sep + 3;
    }
    return r;
}

std::wstring Canonical(const Combo& c) {
    if (c.Empty()) return L"";
    std::wstring s;
    if (c.ctrl) s += L"Ctrl+";
    if (c.alt) s += L"Alt+";
    if (c.shift) s += L"Shift+";
    return s + KeyText(c.vk, true);
}

std::wstring Text(const Combo& c) {
    if (c.Empty()) return L"";
    std::wstring s;
    if (c.ctrl) s += L"Ctrl+";
    if (c.alt) s += L"Alt+";
    if (c.shift) s += L"Shift+";
    return s + KeyText(c.vk, false);
}

std::vector<Combo> Defaults(const std::wstring& id) {
    const Action* a = Find(id);
    return a ? ParseList(a->defaults) : std::vector<Combo>{};
}

static std::wstring isolatedEditKeys;
void SetIsolatedEditKeys(const std::wstring& value) { isolatedEditKeys = value; }

std::vector<Combo> Get(const std::wstring& id) {
    if (!isolatedEditKeys.empty() && id == L"quick_edit") return ParseList(isolatedEditKeys);
    std::wstring v = CfgStr(IniKey(id).c_str(), L"");
    if (Trim(v).empty()) return Defaults(id);
    return ParseList(v);   // "none" -> unbound
}

bool IsDefault(const std::wstring& id) { return Get(id) == Defaults(id); }

void Set(const std::wstring& id, const std::vector<Combo>& combos) {
    if (combos == Defaults(id)) { Reset(id); return; }
    std::wstring s = Join(combos, true);
    CfgSet(IniKey(id).c_str(), s.empty() ? L"none" : s);
}

void Reset(const std::wstring& id) { CfgSet(IniKey(id).c_str(), L""); }

void ResetAll() {
    for (auto& a : kActions)
        if (!Trim(CfgStr(IniKey(a.id).c_str(), L"")).empty()) Reset(a.id);
}

namespace {
constexpr int kConfettiBase = 0x4100;
constexpr UINT kConfettiModifiers = MOD_CONTROL | MOD_ALT | MOD_SHIFT;
std::vector<Combo> registeredConfetti;
}

bool ConfettiRegistered(const Combo& binding) {
    return std::find(registeredConfetti.begin(), registeredConfetti.end(), binding) != registeredConfetti.end();
}

void ClearConfettiHotkeys(HWND owner) {
    for (const auto& key : registeredConfetti) UnregisterHotKey(owner, kConfettiBase + key.vk);
    registeredConfetti.clear();
}

void SyncConfettiHotkeys(HWND owner) {
    if (!owner) return;
    auto bindings = Get(L"fun.confetti");
    std::erase_if(registeredConfetti, [&](const Combo& key) {
        if (std::find(bindings.begin(), bindings.end(), key) != bindings.end()) return false;
        UnregisterHotKey(owner, kConfettiBase + key.vk);
        return true;
    });
    for (const auto& key : bindings) {
        if (!key.ctrl || !key.alt || !key.shift || key.Empty() || ConfettiRegistered(key)) continue;
        if (RegisterHotKey(owner, kConfettiBase + key.vk, kConfettiModifiers | MOD_NOREPEAT, key.vk))
            registeredConfetti.push_back(key);
        else {
            DWORD error = GetLastError();
            Log(L"confetti: global shortcut %s unavailable (%lu)", Text(key).c_str(), error);
        }
    }
}

bool IsConfettiHotkey(WPARAM id, LPARAM key) {
    UINT vk = HIWORD(key);
    return id == kConfettiBase + vk && LOWORD(key) == kConfettiModifiers &&
           ConfettiRegistered({vk, true, true, true});
}

Combo Pressed(UINT vk, bool ctrl, bool shift) {
    Combo c;
    c.vk = vk; c.ctrl = ctrl; c.shift = shift;
    c.alt = GetKeyState(VK_MENU) < 0;
    return c;
}

bool Match(const Combo& b, const Combo& p) {
    if (b.Empty() || Normalize(b.vk) != Normalize(p.vk)) return false;
    if (b.ctrl != p.ctrl || b.alt != p.alt) return false;
    if (b.shift != p.shift) {
        // "+" / "-" typed with Shift on many layouts: a Shift-less binding still matches.
        UINT n = Normalize(b.vk);
        if (!(!b.shift && (n == VK_OEM_PLUS || n == VK_OEM_MINUS))) return false;
    }
    return true;
}

bool Is(const wchar_t* id, const Combo& pressed) {
    for (auto& b : Get(id)) if (Match(b, pressed)) return true;
    return false;
}

bool Is(const wchar_t* id, UINT vk, bool ctrl, bool shift) { return Is(id, Pressed(vk, ctrl, shift)); }

bool Held(const wchar_t* id) {
    for (auto& b : Get(id)) if (b.vk && !b.ctrl && !b.alt && GetKeyState(int(b.vk)) < 0) return true;
    return false;
}

std::wstring Text(const std::wstring& id) { return Join(Get(id), false); }

const wchar_t* Context(const std::wstring& id) {
    if (id == L"copy_file") return L"Used when the focused preview has nothing to copy. An Info row takes Ctrl+C first.";
    if (id == L"doc.copy") return L"With text or cells selected. Otherwise the file shortcut applies.";
    if (id == L"image.copy") return L"While reading text, copies selected words or all recognized text.";
    if (id == L"media.copy_frame") return L"Video frames and still images only. Album covers stay with the audio.";
    if (id == L"media.play_pause") return L"Playback takes priority over closing a preview.";
    if (id == L"close") return L"Playback keys take priority. Esc leaves full screen first.";
    return L"";
}

std::wstring First(const std::wstring& id) {
    auto g = Get(id);
    return g.empty() ? L"" : Text(g.front());
}

std::vector<std::wstring> Conflicts(const std::wstring& id, const Combo& c) {
    std::vector<std::wstring> r;
    const Action* me = Find(id);
    if (!me || c.Empty()) return r;
    for (auto& a : kActions) {
        if (id == a.id) continue;
        // A fallback action (Ctrl+C = copy file) only fires when the previewer ignores the key,
        // so previewer actions on the same combo are intended, not conflicts.
        if ((a.fallback || me->fallback) && GlobalArea(a.area) != GlobalArea(me->area)) continue;
        // A shadowing previewer action (Space = play) takes its key from the general one on purpose.
        if ((a.shadows && GlobalArea(me->area)) || (me->shadows && GlobalArea(a.area))) continue;
        bool overlap = !wcscmp(a.area, me->area) || GlobalArea(a.area) || GlobalArea(me->area);
        if (!overlap) continue;
        for (auto& b : Get(a.id))
            if (Match(b, c) || Match(c, b)) { r.push_back(a.id); break; }
    }
    return r;
}

// ---- export / import ------------------------------------------------------------------------------------------
std::wstring ExportText() {
    std::wstring o = L"# Pluto keyboard shortcuts\r\n"
        L"# Import this file in Pluto: Settings > Shortcuts > Import. Lines are the same as in pluto.ini:\r\n"
        L"#   key.<action>=Ctrl+Shift+C / F11     (several shortcuts are separated by \" / \", \"none\" = no shortcut)\r\n"
        L"# Every action is listed; the ones you changed are marked \"changed\" with the default after them.\r\n";
    for (auto& area : Areas()) {
        o += L"\r\n# ---- " + area + L"\r\n";
        for (auto& a : kActions) {
            if (area != a.area) continue;
            std::wstring cur = Join(Get(a.id), true);
            o += L"# " + std::wstring(a.label) + (IsDefault(a.id) ? L"" : L"  (changed; default: " + Join(Defaults(a.id), true) + L")") + L"\r\n";
            o += IniKey(a.id) + L"=" + (cur.empty() ? L"none" : cur) + L"\r\n";
        }
    }
    return o;
}

namespace {
bool WriteAll(const std::wstring& path, const std::string& bytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(h, bytes.data(), (DWORD)bytes.size(), &w, nullptr) && w == bytes.size();
    CloseHandle(h);
    return ok;
}
bool ReadAll(const std::wstring& path, std::wstring& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (sz.QuadPart > 4 * 1024 * 1024) { CloseHandle(h); return false; }   // a shortcuts file is a few KB
    std::string b((size_t)sz.QuadPart, '\0');
    DWORD r = 0;
    bool ok = b.empty() || ReadFile(h, b.data(), (DWORD)b.size(), &r, nullptr);
    CloseHandle(h);
    if (!ok) return false;
    b.resize(r);
    if (b.size() >= 2 && (uint8_t)b[0] == 0xFF && (uint8_t)b[1] == 0xFE) out.assign((const wchar_t*)(b.data() + 2), (b.size() - 2) / 2);
    else if (b.size() >= 3 && (uint8_t)b[0] == 0xEF && (uint8_t)b[1] == 0xBB && (uint8_t)b[2] == 0xBF) out = Utf8ToWide(b.data() + 3, b.size() - 3);
    else out = Utf8ToWide(b.data(), b.size());
    return true;
}
// "a": "b" pairs of a flat JSON object (enough for {"id": "binding"} or {"id": ["Ctrl+S", "F2"]}); false = not JSON.
bool JsonPairs(const std::wstring& t, std::vector<std::pair<std::wstring, std::wstring>>& out) {
    size_t i = t.find_first_not_of(L" \t\r\n");
    if (i == std::wstring::npos || t[i] != L'{') return false;
    auto str = [&](size_t& p, std::wstring& s) {
        s.clear();
        if (p >= t.size() || t[p] != L'"') return false;
        for (++p; p < t.size() && t[p] != L'"'; ++p) {
            if (t[p] == L'\\' && p + 1 < t.size()) { ++p; s += t[p]; }
            else s += t[p];
        }
        ++p;
        return true;
    };
    for (size_t p = i + 1; p < t.size();) {
        p = t.find_first_not_of(L" \t\r\n,", p);
        if (p == std::wstring::npos || t[p] == L'}') break;
        std::wstring k, v;
        if (!str(p, k)) return true;
        p = t.find_first_not_of(L" \t\r\n", p);
        if (p == std::wstring::npos || t[p] != L':') return true;
        p = t.find_first_not_of(L" \t\r\n", p + 1);
        if (p == std::wstring::npos) return true;
        if (t[p] == L'[') {
            for (++p; p < t.size() && t[p] != L']';) {
                p = t.find_first_not_of(L" \t\r\n,", p);
                std::wstring one;
                if (p == std::wstring::npos || !str(p, one)) break;
                v += (v.empty() ? L"" : L" / ") + one;
            }
            if (p < t.size()) ++p;
        } else if (!str(p, v)) {
            while (p < t.size() && t[p] != L',' && t[p] != L'}') ++p;
            continue;
        }
        out.push_back({k, v});
    }
    return true;
}
} // namespace

std::wstring ImportResult::Summary() const {
    if (!ok) return error.empty() ? L"The file couldn't be read" : error;
    std::wstring s = L"Imported " + std::to_wstring(imported) + (imported == 1 ? L" shortcut" : L" shortcuts");
    if (unknown) s += L", " + std::to_wstring(unknown) + L" not recognised";
    if (invalid) s += L", " + std::to_wstring(invalid) + L" invalid";
    if (conflicts) s += L", " + std::to_wstring(conflicts) + (conflicts == 1 ? L" conflict kept" : L" conflicts kept");
    return s;
}

Snapshot TakeSnapshot() {
    Snapshot s;
    for (auto& a : kActions) s.push_back({a.id, CfgStr(IniKey(a.id).c_str(), L"")});
    return s;
}

void RestoreSnapshot(const Snapshot& s) {
    for (auto& p : s) CfgSet(IniKey(p.first).c_str(), p.second);
}

ImportResult ImportText(const std::wstring& text) {
    ImportResult r;
    r.ok = true;
    std::vector<std::pair<std::wstring, std::wstring>> pairs;
    bool json = JsonPairs(text, pairs);
    if (!json) {
        size_t pos = 0;
        while (pos < text.size()) {
            size_t e = text.find(L'\n', pos);
            std::wstring line = Trim(text.substr(pos, e == std::wstring::npos ? std::wstring::npos : e - pos));
            pos = e == std::wstring::npos ? text.size() : e + 1;
            while (!line.empty() && line.back() == L'\r') line.pop_back();
            if (line.empty() || line[0] == L'#' || line[0] == L';' || line[0] == L'[') continue;
            size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) continue;
            pairs.push_back({Trim(line.substr(0, eq)), Trim(line.substr(eq + 1))});
        }
    }
    std::vector<std::wstring> done;
    for (auto& kv : pairs) {
        std::wstring id = kv.first;
        bool keyed = id.rfind(L"key.", 0) == 0;
        if (keyed) id = id.substr(4);
        // In pluto.ini every other setting (theme=dark ...) is not ours; a bare id only counts if it is a known action.
        if (!keyed && !Find(id) && !json) continue;
        if (!Find(id)) { ++r.unknown; continue; }
        std::wstring v = Trim(kv.second);
        if (v.empty()) { Reset(id); ++r.imported; done.push_back(id); continue; }   // empty = default, as in the ini
        std::vector<Combo> combos;
        bool bad = false;
        if (ToLower(v) != L"none") {
            size_t p = 0;
            while (p <= v.size()) {
                size_t sep = v.find(L" / ", p);
                Combo c;
                if (Parse(v.substr(p, sep == std::wstring::npos ? std::wstring::npos : sep - p), c)) combos.push_back(c);
                else bad = true;
                if (sep == std::wstring::npos) break;
                p = sep + 3;
            }
        }
        if (bad) { ++r.invalid; continue; }
        Set(id, combos);
        ++r.imported;
        done.push_back(id);
    }
    for (auto& id : done)
        for (auto& c : Get(id))
            if (!Conflicts(id, c).empty()) { ++r.conflicts; break; }
    return r;
}

bool ExportToFile(const std::wstring& path, std::wstring& err) {
    std::string b = "\xEF\xBB\xBF" + WideToUtf8(ExportText());
    if (WriteAll(path, b)) return true;
    err = L"Couldn't write " + path;
    return false;
}

ImportResult ImportFromFile(const std::wstring& path) {
    std::wstring t;
    if (!ReadAll(path, t)) { ImportResult r; r.error = L"The file couldn't be read"; return r; }
    return ImportText(t);
}

} // namespace glimpse::keys
