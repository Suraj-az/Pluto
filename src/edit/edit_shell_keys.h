// Pluto - the editor window without a mouse: moving through its buttons, tools, properties and status bar with the keyboard, and the
// same list for screen readers (ui/ui_tree.h). Part of edit_shell.cpp.
//
//   F6 / Shift+F6   next / previous area: file commands, tools, the content, properties, view buttons
//   Tab / Shift+Tab next / previous control; arrows inside a group and on a slider; Space or Enter presses; Esc goes back to the content
//
// A press goes through Mouse(), so the keyboard, a screen reader and the mouse run the same code.
#pragma once

namespace {
enum : int { kIdUndo = 1, kIdRedo, kIdMore, kIdCopy, kIdSave, kIdRename, kIdCancel, kIdContent = 10, kIdJob = 11, kIdNote = 12, kIdFile = 13,
             kIdTool = 100, kIdMoreTools = 299, kIdStatus = 300, kIdPanel = 1000, kIdPanelTitle = 999 };
constexpr int kParts = 64;

std::wstring OptionWords(const std::wstring& option) {
    const OptParts o = SplitOption(option);
    return o.hint.empty() ? o.name : o.name + L", " + o.hint;
}
bool Reachable(const ui::Node& n) {
    return n.enabled && n.role != ui::NodeRole::Text && n.role != ui::NodeRole::Separator && n.role != ui::NodeRole::Progress;
}
int AreaOf(int id) { return id >= kIdPanel ? 3 : id >= kIdStatus ? 4 : id >= kIdTool ? 1 : id == kIdContent ? 2 : 0; }
} // namespace

void EditorWindow::Describe(std::vector<ui::Node>& out) {
    using ui::NodeRole;
    auto add = [&](int id, NodeRole role, const std::wstring& name, const D2D1_RECT_F& r) -> ui::Node& {
        out.push_back({});
        ui::Node& n = out.back();
        n.id = id;
        n.role = role;
        n.name = name;
        n.rect = ui::NodeRect(r, scale_);
        n.focused = m_->keyAt == id;
        return n;
    };
    if (job_ && m_->jobFlags != JobFlags::Quiet) {   // only this can be used while it runs
        ui::Node& n = add(kIdJob, NodeRole::Progress, m_->jobTitle, m_->canvas);
        n.high = 100;
        n.now = std::round(job_->Fraction() * 100);
        n.value = job_->Text();
        if (m_->jobFlags != JobFlags::NoCancel) {
            ui::Node& c = add(kIdCancel, NodeRole::Button, L"Cancel", m_->cancelB.rect);
            c.enabled = job_->CanCancel();
            c.focused = true;
            c.keys = L"Esc";
        }
        return;
    }
    auto button = [&](int id, const std::wstring& name, const ui::Button& b, const wchar_t* action = nullptr) {
        if (b.rect.bottom <= b.rect.top) return;
        ui::Node& n = add(id, NodeRole::Button, name, b.rect);
        n.enabled = b.enabled;
        if (action) n.keys = keys::First(action);
    };
    if (!m_->canvasOnly) {
        if (m_->renaming) {
            ui::Node& n = add(kIdRename, NodeRole::Edit, L"File name", m_->rnRect);
            n.value = m_->rnText;
            n.focused = true;
        } else if (CanRename()) button(kIdRename, L"Rename " + DisplayName(), m_->renameB, L"edit.rename");
        else add(kIdFile, NodeRole::Text, DisplayName(), m_->nameRect);
        button(kIdUndo, undo_.CanUndo() ? L"Undo " + undo_.UndoLabel() : L"Undo", m_->undoB, L"edit.undo");
        button(kIdRedo, undo_.CanRedo() ? L"Redo " + undo_.RedoLabel() : L"Redo", m_->redoB, L"edit.redo");
        button(kIdMore, L"More commands", m_->commandsB);
        button(kIdCopy, m_->copyText, m_->saveAsB, L"edit.save_as");
        button(kIdSave, m_->saveText, m_->saveB, L"edit.save");
        for (size_t i = 0; i < m_->toolList.size() && i < m_->toolB.size() && i < 190; ++i) {
            if (m_->toolB[i].rect.bottom <= m_->toolB[i].rect.top) continue;
            ui::Node& n = add(kIdTool + int(i), NodeRole::Choice, m_->toolList[i].label, m_->toolB[i].rect);
            n.on = m_->toolList[i].id == tool_;
            n.enabled = m_->toolB[i].enabled;
            if (m_->toolList[i].action) n.keys = keys::First(m_->toolList[i].action);
        }
        button(kIdMoreTools, L"All tools", m_->moreTools, L"menu");
    }
    {
        ui::Node& n = add(kIdContent, NodeRole::Content, FileName(), m_->canvas);
        n.value = ContentText();
        n.help = m_->hint;
        n.focused = !m_->keyAt && m_->focusLabel.empty() && !m_->renaming;
    }
    if (m_->hasPanel && !m_->canvasOnly) {
        EnsurePanelLayout();
        const D2D1_RECT_F pr = m_->panel;
        if (!m_->panelTitle.empty()) add(kIdPanelTitle, NodeRole::Text, m_->panelTitle, {pr.left, pr.top, pr.right, pr.top + 42}).heading = 1;
        for (size_t i = 0; i < m_->pdata.items.size(); ++i) {
            PanelItem& it = *m_->pdata.items[i];
            const int base = kIdPanel + int(i) * kParts;
            auto part = [&](int k, NodeRole role, const std::wstring& name, const D2D1_RECT_F& r) -> ui::Node& {
                ui::Node& n = add(base + k, role, name, r);
                n.hidden = r.bottom <= pr.top || r.top >= pr.bottom;
                return n;
            };
            switch (it.kind) {
            case PanelItem::Section: part(0, NodeRole::Text, it.label, it.ctl).heading = 2; break;
            case PanelItem::Label: part(0, NodeRole::Text, it.label, it.ctl); break;
            case PanelItem::Readouts:
                for (size_t k = 0; k < it.values.size() && k < it.sub.size() && k < kParts; ++k)
                    part(int(k), NodeRole::Text, it.values[k].first + L": " + it.values[k].second, it.sub[k]);
                break;
            case PanelItem::Slider: {
                ui::Node& n = part(0, NodeRole::Slider, it.label, it.slider.rect);
                n.low = it.vmin; n.high = it.vmax; n.now = it.value;
                n.step = it.step > 0 ? it.step : (it.vmax - it.vmin) / 100;
                n.value = it.fmt ? it.fmt(it.value) : Format(L"%.0f", it.value);
                break;
            }
            case PanelItem::Toggle: part(0, NodeRole::Toggle, it.label, it.toggle.rect).on = it.toggle.on; break;
            case PanelItem::Dropdown:
                part(0, NodeRole::Combo, it.label, it.ctl).value = it.sel >= 0 && it.sel < (int)it.options.size() ? OptionWords(it.options[it.sel]) : L"";
                break;
            case PanelItem::Segmented:
                for (size_t k = 0; k < it.segs.size() && k < it.btns.size() && k < kParts; ++k) {
                    const std::wstring& own = it.segs[k].text.empty() ? it.segs[k].tip : it.segs[k].text;
                    ui::Node& n = part(int(k), NodeRole::Choice, it.label.empty() ? own : own + L", " + it.label, it.btns[k].rect);
                    n.on = it.sel == int(k);
                    if (!it.segs[k].text.empty()) n.help = it.segs[k].tip;
                }
                break;
            case PanelItem::Buttons:
                for (size_t k = 0; k < it.buttons.size() && k < it.btns.size() && k < kParts; ++k) {
                    ui::Node& n = part(int(k), NodeRole::Button, it.buttons[k].text.empty() ? it.buttons[k].tip : it.buttons[k].text, it.btns[k].rect);
                    n.enabled = it.buttons[k].enabled;
                    if (!it.buttons[k].text.empty()) n.help = it.buttons[k].tip;
                }
                break;
            case PanelItem::Swatches:
                for (size_t k = 0; k < it.sub.size() && k < kParts; ++k) {
                    const bool own = k == it.colors.size();
                    ui::Node& n = part(int(k), own ? NodeRole::Button : NodeRole::Choice,
                                       (own ? std::wstring(L"Custom colour") : Format(L"Colour #%06X", ToRgb(it.colors[k]))) + (it.label.empty() ? L"" : L", " + it.label), it.sub[k]);
                    n.on = !own && ToRgb(it.colors[k]) == ToRgb(it.color);
                }
                break;
            case PanelItem::Numbers:
                for (size_t k = 0; k < it.nums.size() && k < it.sub.size() && k < kParts; ++k) {
                    const Panel::Num& f = it.nums[k];
                    ui::Node& n = part(int(k), NodeRole::Edit, f.unit.empty() ? f.label : f.label + L", " + f.unit, it.sub[k]);
                    const bool typing = m_->focusLabel == f.label;
                    n.value = typing ? m_->editText : f.isText ? f.text : Format(L"%.*f", f.decimals, f.value);
                    n.focused = typing || m_->keyAt == n.id;
                    n.help = f.placeholder;
                }
                break;
            default: break;
            }
        }
    }
    if (!m_->canvasOnly) {
        if (!m_->note.empty()) add(kIdNote, NodeRole::Text, m_->note, m_->status);
        for (size_t i = 0; i < m_->statusList.size() && i < m_->statusB.size(); ++i) {
            const auto& s = m_->statusList[i];
            ui::Node& n = add(kIdStatus + int(i), NodeRole::Button, s.tip.empty() ? s.text : s.text.empty() ? s.tip : s.text + L", " + s.tip, m_->statusB[i].rect);
            n.enabled = m_->statusB[i].enabled;
        }
    }
}

// Scroll the properties so the control is in view.
void EditorWindow::ShowInPanel(int id) {
    if (id < kIdPanel || !m_->hasPanel) return;
    EnsurePanelLayout();
    const size_t i = size_t(id - kIdPanel) / kParts;
    if (i >= m_->pdata.items.size()) return;
    const PanelItem& it = *m_->pdata.items[i];
    const float top = it.y - 12, bottom = it.y + it.h + 12;
    if (top < m_->panel.top) m_->panelScroll += top - m_->panel.top;
    else if (bottom > m_->panel.bottom) m_->panelScroll += std::min(bottom - m_->panel.bottom, top - m_->panel.top);
    else return;
    m_->panelDirty = true;
    EnsurePanelLayout();
}

void EditorWindow::LeaveField() {
    if (m_->focusLabel.empty()) return;
    for (auto& it : m_->pdata.items)
        for (auto& f : it->nums)
            if (f.label == m_->focusLabel && m_->editText == (f.isText ? f.text : Format(L"%.*f", f.decimals, f.value))) {
                m_->focusLabel.clear();
                Invalidate();
                return;
            }
    Key(VK_RETURN, false, false);
}

void EditorWindow::KeyboardAt(int id) {
    LeaveField();
    m_->keyAt = id == kIdContent ? 0 : id;
    if (m_->keyAt >= kIdPanel) {
        ShowInPanel(m_->keyAt);
        const size_t i = size_t(m_->keyAt - kIdPanel) / kParts, k = size_t(m_->keyAt - kIdPanel) % kParts;
        if (i < m_->pdata.items.size() && k < m_->pdata.items[i]->nums.size()) {
            const Panel::Num& f = m_->pdata.items[i]->nums[k];
            m_->focusLabel = f.label;
            m_->editText = f.isText ? f.text : Format(L"%.*f", f.decimals, f.value);
            m_->editSelectAll = true;
        }
    }
    Invalidate();
}

void EditorWindow::PressAt(int id) {
    if (id == kIdCancel) {
        if (job_ && job_->CanCancel()) job_->Cancel();
        Invalidate();
        return;
    }
    ShowInPanel(id);
    std::vector<ui::Node> all;
    Describe(all);
    for (auto& n : all) {
        if (n.id != id || !Reachable(n) || id == kIdContent) continue;
        const D2D1_POINT_2F at{(n.rect.left + n.rect.right) / 2 / scale_, (n.rect.top + n.rect.bottom) / 2 / scale_};
        const auto alive = m_->alive;
        m_->fromKeys = true;
        Mouse(WM_LBUTTONDOWN, at, MK_LBUTTON);
        if (!*alive) return;
        Mouse(WM_LBUTTONUP, at, 0);   // a menu, a dialog or a save can run here
        if (!*alive) return;
        Mouse(WM_MOUSELEAVE, {-1e6f, -1e6f}, 0);
        m_->fromKeys = false;
        return;
    }
}

void EditorWindow::ActOn(int id, ui::NodeAct act, double number, const std::wstring& text) {
    if (act == ui::NodeAct::Focus) { KeyboardAt(id); return; }
    if (act == ui::NodeAct::Press) {
        const bool toContent = id == kIdContent;
        KeyboardAt(id);
        if (!toContent) PressAt(id);
        return;
    }
    if (id < kIdPanel) return;
    const size_t i = size_t(id - kIdPanel) / kParts, k = size_t(id - kIdPanel) % kParts;
    if (i >= m_->pdata.items.size()) return;
    PanelItem& it = *m_->pdata.items[i];
    if (act == ui::NodeAct::SetNumber && it.kind == PanelItem::Slider) {
        float v = std::clamp(float(number), it.vmin, it.vmax);
        if (it.step > 0) v = std::clamp(std::round(v / it.step) * it.step, it.vmin, it.vmax);
        it.value = v;
        it.slider.value = (v - it.vmin) / (it.vmax - it.vmin);
        if (auto f = it.onSlide) f(v, true);
        Invalidate();
    } else if (act == ui::NodeAct::SetText && k < it.nums.size()) {
        KeyboardAt(id);
        m_->editText = text;
        m_->editSelectAll = false;
        Key(VK_RETURN, false, false);
    }
}

// True when the key belonged to the controls.
bool EditorWindow::ControlKey(UINT vk, bool ctrl, bool shift) {
    if (m_->canvasOnly) return false;
    const bool area = keys::Is(L"view.focus_controls", vk, ctrl, false);
    const bool typed = !m_->focusLabel.empty();
    if (!area && !m_->keyAt && !(typed && vk == VK_TAB && !ctrl)) return false;
    std::vector<ui::Node> all;
    Describe(all);
    if (typed && !m_->keyAt) for (auto& n : all) if (n.focused) m_->keyAt = n.id;   // a field chosen with the mouse: Tab goes on from it
    all.erase(std::remove_if(all.begin(), all.end(), [](const ui::Node& n) { return !Reachable(n); }), all.end());
    if (all.empty()) return false;
    const int now = m_->keyAt ? m_->keyAt : int(kIdContent), n = (int)all.size();
    int at = -1;
    for (int i = 0; i < n; ++i) if (all[i].id == now) at = i;
    if (at < 0) {   // the control went away with a rebuild: the nearest one after it
        for (int i = 0; i < n && at < 0; ++i) if (all[i].id > now) at = i;
        if (at < 0) at = 0;
        if (!area) m_->keyAt = all[at].id == kIdContent ? 0 : all[at].id;
        if (!area && !m_->keyAt) return false;
    }
    if (area) {
        const int from = AreaOf(all[at].id);
        int i = at;
        do i = (i + (shift ? -1 : 1) + n) % n; while (i != at && AreaOf(all[i].id) == from);
        while (shift && AreaOf(all[(i - 1 + n) % n].id) == AreaOf(all[i].id) && i > 0) --i;   // backwards: the first one of that area
        KeyboardAt(all[i].id);
        return true;
    }
    const bool typing = !m_->focusLabel.empty();
    if (vk == VK_TAB && !ctrl) {
        const int next = all[(at + (shift ? -1 : 1) + n) % n].id;
        KeyboardAt(next);
        return true;
    }
    if (typing) return false;   // the field has the rest
    const ui::Node& me = all[at];
    auto beside = [&](int d) {
        const int i = at + d;
        if (i < 0 || i >= n || AreaOf(all[i].id) != AreaOf(me.id)) return;
        if (me.id >= kIdPanel && (all[i].id - kIdPanel) / kParts != (me.id - kIdPanel) / kParts) return;
        KeyboardAt(all[i].id);
    };
    switch (vk) {
    case VK_ESCAPE: KeyboardAt(kIdContent); return true;
    case VK_RETURN: case VK_SPACE:
        if (ctrl) return false;
        if (me.role == ui::NodeRole::Edit) KeyboardAt(me.id);
        else if (me.role != ui::NodeRole::Slider) PressAt(me.id);
        return true;
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: {
        const int d = vk == VK_RIGHT || vk == VK_DOWN ? 1 : -1;
        if (me.role == ui::NodeRole::Slider) ActOn(me.id, ui::NodeAct::SetNumber, me.now + (vk == VK_RIGHT || vk == VK_UP ? 1 : -1) * me.step * (shift ? 10 : 1), {});
        else if (me.role == ui::NodeRole::Combo && (vk == VK_UP || vk == VK_DOWN)) PressAt(me.id);
        else beside(d);
        return true;
    }
    case VK_HOME: case VK_END:
        if (me.role != ui::NodeRole::Slider) return true;
        ActOn(me.id, ui::NodeAct::SetNumber, vk == VK_HOME ? me.low : me.high, {});
        return true;
    }
    // Shortcuts with Ctrl and the function keys still work; a letter must not reach the content behind the focused button.
    return !ctrl && !(vk >= VK_F1 && vk <= VK_F24) && GetKeyState(VK_MENU) >= 0;
}

void EditorWindow::DrawKeyboardFocus(ui::Painter& p) {
    if (!m_->keyAt || !m_->focusLabel.empty() || (job_ && m_->jobFlags != JobFlags::Quiet)) return;
    std::vector<ui::Node> all;
    Describe(all);
    for (auto& n : all) {
        if (n.id != m_->keyAt || n.hidden) continue;
        D2D1_RECT_F r{n.rect.left / scale_, n.rect.top / scale_, n.rect.right / scale_, n.rect.bottom / scale_};
        const bool panel = n.id >= kIdPanel;
        if (panel) dc_->PushAxisAlignedClip(m_->panel, D2D1_ANTIALIAS_MODE_ALIASED);
        p.FocusRing(r, ui::Tok::RadiusSm);
        if (panel) dc_->PopAxisAlignedClip();
        return;
    }
}
