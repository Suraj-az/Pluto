// Pluto - Quick Edit registry. See editor.h.
#include "editor.h"

namespace glimpse {
namespace {
std::vector<EditorDesc>& Editors() {
    static std::vector<EditorDesc> v;
    return v;
}
} // namespace

void RegisterEditor(EditorDesc desc) { Editors().push_back(std::move(desc)); }

const std::vector<EditorDesc>& AllEditors() { return Editors(); }

namespace { std::function<void()>& LastClosed() { static std::function<void()> f; return f; } }
void SetLastEditorClosedCallback(std::function<void()> f) { LastClosed() = std::move(f); }
void NotifyLastEditorClosed() { if (LastClosed()) LastClosed()(); }

const EditorDesc* FindEditor(const FileInfo& f) {
    if (f.path.empty()) return nullptr;   // folders too: edit.folder (batch rename) takes them
    for (auto& e : Editors()) {
        try { if (e.match && e.match(f)) return &e; } catch (...) {}
    }
    return nullptr;
}

} // namespace glimpse
