// Pluto - what a screen reader sees of a window that draws its own controls: menus, dialogs, Settings, the Guide, editors, Setup.
// The window hands over the list of what it shows. Nothing is built until a screen reader or another assistive tool asks.
//
//   ui::DescribeWindow(hwnd, {L"Settings", ui::TreeKind::Window,
//       [this](std::vector<ui::Node>& out) { ... },                       // called on the window's own thread
//       [this](int id, ui::NodeAct act, double number, const std::wstring& text) { ... }});   // later, from the message loop
//   ui::DescriptionChanged(hwnd);   // after painting: tells about the focus, new values and new content
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <functional>
#include <string>
#include <vector>

namespace glimpse::ui {

enum class NodeRole { Text, Button, Link, Toggle, Slider, Progress, Edit, Combo, Choice, MenuItem, Separator, Content };

struct Node {
    int id = 0;                 // unique in the window; the same control keeps its id while it exists
    NodeRole role = NodeRole::Text;
    std::wstring name, value;   // value: a combo's choice, a field's text, a slider's reading
    RECT rect{};                // client pixels
    bool enabled = true;
    bool on = false;            // Toggle: on; Choice and MenuItem: chosen / checked
    bool focused = false;
    bool hidden = false;        // scrolled out of view: still listed
    bool popup = false;         // MenuItem that opens another menu
    int heading = 0;            // Text: heading level 1..3
    double now = 0, low = 0, high = 0, step = 1;   // Slider, Progress
    std::wstring keys, help;
};

enum class NodeAct { Press, Focus, SetNumber, SetText };
enum class TreeKind { Window, Dialog, Menu };

struct Description {
    std::wstring name;
    TreeKind kind = TreeKind::Window;
    std::function<void(std::vector<Node>&)> fill;
    std::function<void(int id, NodeAct act, double number, const std::wstring& text)> act;
};

// A Direct2D rectangle (DIPs) as client pixels
template <class R> RECT NodeRect(const R& r, float scale, float dx = 0, float dy = 0) {
    return {LONG((r.left + dx) * scale), LONG((r.top + dy) * scale), LONG((r.right + dx) * scale + 0.5f), LONG((r.bottom + dy) * scale + 0.5f)};
}

void DescribeWindow(HWND h, Description d);
void DescriptionChanged(HWND h);
void Announce(HWND h, const std::wstring& text);   // read out once: "Saved photo.png", an error
void ScreenReaderAsked();                          // another window of Pluto was asked for its controls
bool ScreenReaderSeen();                           // something asked for a description, or Windows says a screen reader runs

// For tests: one line per item, and what is wrong with it (no name, twice the same id, outside the window, two with the focus).
std::vector<std::wstring> DescriptionLines(HWND h, std::vector<std::wstring>& problems);
std::vector<std::wstring> NodeLines(const std::vector<Node>& nodes, SIZE window, std::vector<std::wstring>& problems);

} // namespace glimpse::ui
