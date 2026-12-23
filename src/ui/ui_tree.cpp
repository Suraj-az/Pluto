// Pluto - UI Automation for windows that draw their own controls. See ui_tree.h.
#include "ui_tree.h"
#include <UIAutomation.h>
#include <oleacc.h>
#include <commctrl.h>
#include <wrl/implements.h>
#include <algorithm>
#include <cmath>
#include <memory>

namespace glimpse::ui {
namespace {
using Microsoft::WRL::ComPtr;

struct Api {   // loaded with the first question, so nothing is paid without a screen reader
    HMODULE m = LoadLibraryExW(L"UIAutomationCore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#define PLUTO_UIA(f) decltype(&::f) f = m ? reinterpret_cast<decltype(&::f)>(GetProcAddress(m, #f)) : nullptr
    PLUTO_UIA(UiaReturnRawElementProvider);
    PLUTO_UIA(UiaHostProviderFromHwnd);
    PLUTO_UIA(UiaRaiseAutomationEvent);
    PLUTO_UIA(UiaRaiseAutomationPropertyChangedEvent);
    PLUTO_UIA(UiaRaiseStructureChangedEvent);
    PLUTO_UIA(UiaRaiseNotificationEvent);   // Windows 10 1709
    PLUTO_UIA(UiaDisconnectProvider);
#undef PLUTO_UIA
    static const Api& Get() { static const Api a; return a; }
};
bool g_seen = false;
UINT DoMessage() { static const UINT m = RegisterWindowMessageW(L"Pluto.Describe.Act"); return m; }
struct Todo { int id; NodeAct act; double number; std::wstring text; };

void SetText(VARIANT* v, const std::wstring& s) { v->vt = VT_BSTR; v->bstrVal = SysAllocString(s.c_str()); }
void SetBool(VARIANT* v, bool b) { v->vt = VT_BOOL; v->boolVal = b ? VARIANT_TRUE : VARIANT_FALSE; }
void SetInt(VARIANT* v, long n) { v->vt = VT_I4; v->lVal = n; }

struct Window {   // lives as long as a provider holds it; h goes null with the window
    HWND h = nullptr;
    Description d;
    std::vector<Node> nodes;
    ULONGLONG at = 0;
    void Refresh(bool force = false) {
        if (!h || (!force && at && GetTickCount64() - at < 40)) return;
        std::vector<Node> n;
        try { if (d.fill) d.fill(n); } catch (...) {}
        nodes = std::move(n);
        at = GetTickCount64();
    }
    const Node* Find(int id) {
        Refresh();
        for (auto& n : nodes) if (n.id == id) return &n;
        return nullptr;
    }
    HRESULT Post(int id, NodeAct act, double number = 0, std::wstring text = {}) {
        const Node* n = Find(id);
        if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!n->enabled || !IsWindowEnabled(h)) return UIA_E_ELEMENTNOTENABLED;
        auto* t = new Todo{id, act, number, std::move(text)};
        if (PostMessageW(h, DoMessage(), 0, reinterpret_cast<LPARAM>(t))) return S_OK;
        delete t;
        return UIA_E_ELEMENTNOTAVAILABLE;
    }
};
using WindowPtr = std::shared_ptr<Window>;

// Calls arrive on the window's thread (ProviderOptions_UseComThreading), so the lists need no lock.
class Item final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    IRawElementProviderSimple, IRawElementProviderFragment, IRawElementProviderFragmentRoot, IInvokeProvider, IToggleProvider,
    IRangeValueProvider, IValueProvider, IExpandCollapseProvider, ISelectionItemProvider> {
public:
    Item(WindowPtr w, int id, bool root) : w_(std::move(w)), id_(id), root_(root) {}
    static ComPtr<Item> Root(const WindowPtr& w) { return Microsoft::WRL::Make<Item>(w, 0, true); }

    IFACEMETHODIMP QueryInterface(REFIID id, void** out) override {   // only the window itself is a fragment root
        if (!root_ && id == __uuidof(IRawElementProviderFragmentRoot)) { *out = nullptr; return E_NOINTERFACE; }
        return RuntimeClass::QueryInterface(id, out);
    }
    IFACEMETHODIMP get_ProviderOptions(ProviderOptions* o) override {
        *o = ProviderOptions(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }
    IFACEMETHODIMP get_HostRawElementProvider(IRawElementProviderSimple** out) override {
        *out = nullptr;
        if (!w_->h) return UIA_E_ELEMENTNOTAVAILABLE;
        return root_ && Api::Get().UiaHostProviderFromHwnd ? Api::Get().UiaHostProviderFromHwnd(w_->h, out) : S_OK;
    }
    IFACEMETHODIMP GetPatternProvider(PATTERNID p, IUnknown** out) override {
        *out = nullptr;
        if (root_) return S_OK;
        const Node* n = w_->Find(id_);
        if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
        const NodeRole r = n->role;
        const bool yes =
            (p == UIA_InvokePatternId && (r == NodeRole::Button || r == NodeRole::Link || (r == NodeRole::MenuItem && !n->popup))) ||
            (p == UIA_TogglePatternId && r == NodeRole::Toggle) ||
            (p == UIA_RangeValuePatternId && (r == NodeRole::Slider || r == NodeRole::Progress)) ||
            (p == UIA_ValuePatternId && (r == NodeRole::Edit || r == NodeRole::Combo || r == NodeRole::Slider || r == NodeRole::Content)) ||
            (p == UIA_ExpandCollapsePatternId && (r == NodeRole::Combo || n->popup)) ||
            (p == UIA_SelectionItemPatternId && r == NodeRole::Choice);
        if (!yes) return S_OK;
        const IID& iid = p == UIA_InvokePatternId ? __uuidof(IInvokeProvider) : p == UIA_TogglePatternId ? __uuidof(IToggleProvider)
            : p == UIA_RangeValuePatternId ? __uuidof(IRangeValueProvider) : p == UIA_ValuePatternId ? __uuidof(IValueProvider)
            : p == UIA_ExpandCollapsePatternId ? __uuidof(IExpandCollapseProvider) : __uuidof(ISelectionItemProvider);
        return QueryInterface(iid, reinterpret_cast<void**>(out));
    }
    IFACEMETHODIMP GetPropertyValue(PROPERTYID p, VARIANT* v) override {
        VariantInit(v);
        if (!w_->h) return UIA_E_ELEMENTNOTAVAILABLE;
        if (root_) {
            if (p == UIA_NamePropertyId && !w_->d.name.empty()) SetText(v, w_->d.name);
            else if (p == UIA_ControlTypePropertyId)
                SetInt(v, w_->d.kind == TreeKind::Menu ? UIA_MenuControlTypeId : UIA_WindowControlTypeId);
            else if (p == UIA_IsDialogPropertyId && w_->d.kind == TreeKind::Dialog) SetBool(v, true);
            return S_OK;
        }
        const Node* n = w_->Find(id_);
        if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
        const NodeRole r = n->role;
        const bool passive = r == NodeRole::Text || r == NodeRole::Separator || r == NodeRole::Progress;
        switch (p) {
        case UIA_NamePropertyId: SetText(v, n->name); break;
        case UIA_ControlTypePropertyId: {
            static constexpr long kType[] = {UIA_TextControlTypeId, UIA_ButtonControlTypeId, UIA_HyperlinkControlTypeId, UIA_CheckBoxControlTypeId,
                UIA_SliderControlTypeId, UIA_ProgressBarControlTypeId, UIA_EditControlTypeId, UIA_ComboBoxControlTypeId, UIA_RadioButtonControlTypeId,
                UIA_MenuItemControlTypeId, UIA_SeparatorControlTypeId, UIA_CustomControlTypeId};
            SetInt(v, kType[int(r)]);
            break;
        }
        case UIA_LocalizedControlTypePropertyId: if (r == NodeRole::Content) SetText(v, L"content"); break;
        case UIA_IsEnabledPropertyId: SetBool(v, n->enabled); break;
        case UIA_IsKeyboardFocusablePropertyId: SetBool(v, !passive && n->enabled); break;
        case UIA_HasKeyboardFocusPropertyId: SetBool(v, n->focused); break;
        case UIA_IsOffscreenPropertyId: SetBool(v, n->hidden); break;
        case UIA_IsControlElementPropertyId: case UIA_IsContentElementPropertyId: SetBool(v, true); break;
        case UIA_HelpTextPropertyId: if (!n->help.empty()) SetText(v, n->help); break;
        case UIA_AcceleratorKeyPropertyId: if (!n->keys.empty()) SetText(v, n->keys); break;
        case UIA_AutomationIdPropertyId: SetText(v, std::to_wstring(n->id)); break;
        case UIA_HeadingLevelPropertyId: if (n->heading) SetInt(v, HeadingLevel_None + n->heading); break;
        case UIA_ToggleToggleStatePropertyId: if (r == NodeRole::MenuItem) SetInt(v, n->on ? ToggleState_On : ToggleState_Off); break;
        case UIA_ItemStatusPropertyId: if (r == NodeRole::MenuItem && n->on) SetText(v, L"checked"); break;
        }
        return S_OK;
    }

    // ---- place in the tree: one level below the window
    IFACEMETHODIMP Navigate(NavigateDirection dir, IRawElementProviderFragment** out) override {
        *out = nullptr;
        if (!w_->h) return UIA_E_ELEMENTNOTAVAILABLE;
        w_->Refresh();
        auto& all = w_->nodes;
        if (root_) {
            if (dir != NavigateDirection_FirstChild && dir != NavigateDirection_LastChild) return S_OK;   // its parent: the host provider knows
            if (all.empty()) return S_OK;
            return Give((dir == NavigateDirection_FirstChild ? all.front() : all.back()).id, out);
        }
        if (dir == NavigateDirection_Parent) return Root(w_).CopyTo(out);
        if (dir != NavigateDirection_NextSibling && dir != NavigateDirection_PreviousSibling) return S_OK;
        for (size_t i = 0; i < all.size(); ++i) {
            if (all[i].id != id_) continue;
            if (dir == NavigateDirection_NextSibling) return i + 1 < all.size() ? Give(all[i + 1].id, out) : S_OK;
            return i ? Give(all[i - 1].id, out) : S_OK;
        }
        return UIA_E_ELEMENTNOTAVAILABLE;
    }
    IFACEMETHODIMP GetRuntimeId(SAFEARRAY** out) override {
        *out = nullptr;
        if (root_) return S_OK;
        int part[2] = {UiaAppendRuntimeId, id_};
        SAFEARRAY* a = SafeArrayCreateVector(VT_I4, 0, 2);
        if (!a) return E_OUTOFMEMORY;
        for (LONG i = 0; i < 2; ++i) SafeArrayPutElement(a, &i, &part[i]);
        *out = a;
        return S_OK;
    }
    IFACEMETHODIMP get_BoundingRectangle(UiaRect* r) override {
        *r = {};
        if (root_) return S_OK;
        const Node* n = w_->Find(id_);
        if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
        POINT p{n->rect.left, n->rect.top};
        ClientToScreen(w_->h, &p);
        if (!n->hidden) *r = {double(p.x), double(p.y), double(n->rect.right - n->rect.left), double(n->rect.bottom - n->rect.top)};
        return S_OK;
    }
    IFACEMETHODIMP GetEmbeddedFragmentRoots(SAFEARRAY** out) override { *out = nullptr; return S_OK; }
    IFACEMETHODIMP SetFocus() override { return root_ ? S_OK : w_->Post(id_, NodeAct::Focus); }
    IFACEMETHODIMP get_FragmentRoot(IRawElementProviderFragmentRoot** out) override { return Root(w_).CopyTo(out); }
    IFACEMETHODIMP ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** out) override {
        *out = nullptr;
        if (!w_->h) return UIA_E_ELEMENTNOTAVAILABLE;
        w_->Refresh();
        POINT p{LONG(x), LONG(y)};
        ScreenToClient(w_->h, &p);
        const Node* best = nullptr;
        for (auto& n : w_->nodes)   // a control wins over the text it sits on
            if (!n.hidden && PtInRect(&n.rect, p) && (!best || n.role != NodeRole::Text)) best = &n;
        return best ? Give(best->id, out) : S_OK;
    }
    IFACEMETHODIMP GetFocus(IRawElementProviderFragment** out) override {
        *out = nullptr;
        if (!w_->h) return UIA_E_ELEMENTNOTAVAILABLE;
        w_->Refresh();
        for (auto& n : w_->nodes) if (n.focused) return Give(n.id, out);
        return S_OK;
    }

    // ---- what it can do
    IFACEMETHODIMP Invoke() override { return w_->Post(id_, NodeAct::Press); }
    IFACEMETHODIMP Toggle() override { return w_->Post(id_, NodeAct::Press); }
    IFACEMETHODIMP get_ToggleState(ToggleState* s) override { return With([&](const Node& n) { *s = n.on ? ToggleState_On : ToggleState_Off; }); }
    IFACEMETHODIMP SetValue(double v) override {
        const Node* n = w_->Find(id_);
        if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
        if (n->role != NodeRole::Slider) return UIA_E_INVALIDOPERATION;
        if (!std::isfinite(v) || v < n->low || v > n->high) return E_INVALIDARG;
        return w_->Post(id_, NodeAct::SetNumber, v);
    }
    IFACEMETHODIMP get_Value(double* v) override { return With([&](const Node& n) { *v = n.now; }); }
    IFACEMETHODIMP get_Minimum(double* v) override { return With([&](const Node& n) { *v = n.low; }); }
    IFACEMETHODIMP get_Maximum(double* v) override { return With([&](const Node& n) { *v = n.high; }); }
    IFACEMETHODIMP get_SmallChange(double* v) override { return With([&](const Node& n) { *v = n.step; }); }
    IFACEMETHODIMP get_LargeChange(double* v) override { return With([&](const Node& n) { *v = n.step * 10; }); }
    IFACEMETHODIMP SetValue(LPCWSTR s) override {
        const Node* n = w_->Find(id_);
        if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
        return n->role == NodeRole::Edit ? w_->Post(id_, NodeAct::SetText, 0, s ? s : L"") : UIA_E_INVALIDOPERATION;
    }
    IFACEMETHODIMP get_Value(BSTR* s) override { *s = nullptr; return With([&](const Node& n) { *s = SysAllocString(n.value.c_str()); }); }
    IFACEMETHODIMP get_IsReadOnly(BOOL* b) override { return With([&](const Node& n) { *b = n.role != NodeRole::Edit && n.role != NodeRole::Slider; }); }
    IFACEMETHODIMP Expand() override { return w_->Post(id_, NodeAct::Press); }
    IFACEMETHODIMP Collapse() override { return S_OK; }
    IFACEMETHODIMP get_ExpandCollapseState(ExpandCollapseState* s) override { *s = ExpandCollapseState_Collapsed; return S_OK; }
    IFACEMETHODIMP Select() override { return w_->Post(id_, NodeAct::Press); }
    IFACEMETHODIMP AddToSelection() override { return w_->Post(id_, NodeAct::Press); }
    IFACEMETHODIMP RemoveFromSelection() override { return UIA_E_INVALIDOPERATION; }
    IFACEMETHODIMP get_IsSelected(BOOL* b) override { return With([&](const Node& n) { *b = n.on; }); }
    IFACEMETHODIMP get_SelectionContainer(IRawElementProviderSimple** out) override { return Root(w_).CopyTo(out); }

private:
    HRESULT Give(int id, IRawElementProviderFragment** out) { return Microsoft::WRL::Make<Item>(w_, id, false).CopyTo(out); }
    template <class F> HRESULT With(F f) {
        const Node* n = w_->Find(id_);
        if (!n) return UIA_E_ELEMENTNOTAVAILABLE;
        f(*n);
        return S_OK;
    }
    WindowPtr w_;
    int id_;
    bool root_;
};

struct Attached {
    WindowPtr w = std::make_shared<Window>();
    std::vector<Node> told;   // what was last reported
    bool asked = false;
};

LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR ref) {
    auto* a = reinterpret_cast<Attached*>(ref);
    if (m == WM_GETOBJECT && static_cast<LONG>(l) == UiaRootObjectId && Api::Get().UiaReturnRawElementProvider) {
        g_seen = true;
        if (!a->asked) { a->asked = true; a->w->Refresh(true); a->told = a->w->nodes; }
        if (auto root = Item::Root(a->w)) return Api::Get().UiaReturnRawElementProvider(h, w, l, root.Get());
    }
    if (m == DoMessage()) {
        std::unique_ptr<Todo> t(reinterpret_cast<Todo*>(l));
        auto keep = a->w;
        const Node* n = keep->Find(t->id);
        if (n && n->enabled && IsWindowEnabled(h) && keep->d.act) {
            auto act = keep->d.act;
            act(t->id, t->act, t->number, t->text);   // may close the window
            keep->at = 0;
            if (keep->h) DescriptionChanged(keep->h);
        }
        return 0;
    }
    if (m == WM_NCDESTROY) {
        MSG left;   // actions that never ran
        while (PeekMessageW(&left, h, DoMessage(), DoMessage(), PM_REMOVE)) delete reinterpret_cast<Todo*>(left.lParam);
        a->w->h = nullptr;
        a->w->d.fill = nullptr;
        a->w->d.act = nullptr;
        if (g_seen && Api::Get().UiaReturnRawElementProvider) Api::Get().UiaReturnRawElementProvider(h, 0, 0, nullptr);
        RemoveWindowSubclass(h, Proc, 7);
        delete a;
    }
    return DefSubclassProc(h, m, w, l);
}
Attached* Of(HWND h) {
    DWORD_PTR ref = 0;
    return h && GetWindowSubclass(h, Proc, 7, &ref) ? reinterpret_cast<Attached*>(ref) : nullptr;
}
} // namespace

void ScreenReaderAsked() { g_seen = true; }

bool ScreenReaderSeen() {
    if (g_seen) return true;
    static ULONGLONG at = 0;
    static BOOL on = FALSE;
    if (!at || GetTickCount64() - at > 2000) { at = GetTickCount64(); SystemParametersInfoW(SPI_GETSCREENREADER, 0, &on, 0); }
    return on != FALSE;
}

void DescribeWindow(HWND h, Description d) {
    if (!h) return;
    if (auto* a = Of(h)) { a->w->d = std::move(d); a->w->at = 0; return; }
    auto* a = new Attached;
    a->w->h = h;
    a->w->d = std::move(d);
    if (!SetWindowSubclass(h, Proc, 7, reinterpret_cast<DWORD_PTR>(a))) delete a;
}

void DescriptionChanged(HWND h) {
    if (!ScreenReaderSeen()) return;
    auto* a = Of(h);
    if (!a) return;
    const Api& api = Api::Get();
    if (!api.UiaRaiseAutomationEvent || !api.UiaRaiseAutomationPropertyChangedEvent || !api.UiaRaiseStructureChangedEvent) return;
    auto w = a->w;
    w->Refresh(true);
    std::vector<Node> old = std::move(a->told);
    a->told = w->nodes;
    const std::vector<Node> now = a->told;   // raising an event can run other code: a may be gone after the first one
    const bool first = !a->asked;
    a->asked = true;
    auto item = [&](int id) { return Microsoft::WRL::Make<Item>(w, id, false); };
    auto focusOf = [](const std::vector<Node>& v) { for (auto& n : v) if (n.focused) return n.id; return 0; };
    bool same = old.size() == now.size();
    for (size_t i = 0; same && i < now.size(); ++i) same = old[i].id == now[i].id && old[i].role == now[i].role;
    if (first && w->d.kind == TreeKind::Menu) api.UiaRaiseAutomationEvent(Item::Root(w).Get(), UIA_MenuOpenedEventId);
    if (!same && !first) api.UiaRaiseStructureChangedEvent(Item::Root(w).Get(), StructureChangeType_ChildrenInvalidated, nullptr, 0);
    const int f = focusOf(now);
    if (f && (first || f != focusOf(old) || !same)) api.UiaRaiseAutomationEvent(item(f).Get(), UIA_AutomationFocusChangedEventId);
    if (!same || first) return;
    for (size_t i = 0; i < now.size(); ++i) {
        const Node &o = old[i], &n = now[i];
        auto tell = [&](PROPERTYID p, auto set) {
            VARIANT before, after;
            VariantInit(&before); VariantInit(&after);
            set(&before, o); set(&after, n);
            api.UiaRaiseAutomationPropertyChangedEvent(item(n.id).Get(), p, before, after);
            VariantClear(&before); VariantClear(&after);
        };
        if (o.name != n.name) tell(UIA_NamePropertyId, [](VARIANT* v, const Node& x) { SetText(v, x.name); });
        if (o.enabled != n.enabled) tell(UIA_IsEnabledPropertyId, [](VARIANT* v, const Node& x) { SetBool(v, x.enabled); });
        if (o.on != n.on && n.role == NodeRole::Toggle) tell(UIA_ToggleToggleStatePropertyId, [](VARIANT* v, const Node& x) { SetInt(v, x.on); });
        if (o.on != n.on && n.role == NodeRole::Choice) tell(UIA_SelectionItemIsSelectedPropertyId, [](VARIANT* v, const Node& x) { SetBool(v, x.on); });
        if (o.value != n.value) tell(UIA_ValueValuePropertyId, [](VARIANT* v, const Node& x) { SetText(v, x.value); });
        if (o.now != n.now) tell(UIA_RangeValueValuePropertyId, [](VARIANT* v, const Node& x) { v->vt = VT_R8; v->dblVal = x.now; });
    }
}

void Announce(HWND h, const std::wstring& text) {
    if (text.empty() || !ScreenReaderSeen()) return;
    const Api& api = Api::Get();
    if (!h || !api.UiaRaiseNotificationEvent) return;
    ComPtr<IRawElementProviderSimple> from;
    if (auto* a = Of(h)) from = Item::Root(a->w);
    else if (!api.UiaHostProviderFromHwnd || FAILED(api.UiaHostProviderFromHwnd(h, &from))) return;
    if (!from) return;
    BSTR t = SysAllocString(text.c_str()), id = SysAllocString(L"Pluto.Status");
    api.UiaRaiseNotificationEvent(from.Get(), NotificationKind_ActionCompleted, NotificationProcessing_MostRecent, t, id);
    SysFreeString(t);
    SysFreeString(id);
}
std::vector<std::wstring> DescriptionLines(HWND h, std::vector<std::wstring>& problems) {
    auto* a = Of(h);
    if (!a) { problems.push_back(L"not described"); return {}; }
    a->w->Refresh(true);
    RECT c{};
    GetClientRect(h, &c);
    return NodeLines(a->w->nodes, {c.right, c.bottom}, problems);
}

std::vector<std::wstring> NodeLines(const std::vector<Node>& nodes, SIZE window, std::vector<std::wstring>& problems) {
    std::vector<std::wstring> lines;
    static const wchar_t* roles[] = {L"Text", L"Button", L"Link", L"Toggle", L"Slider", L"Progress", L"Edit", L"Combo", L"Choice", L"MenuItem", L"Separator", L"Content"};
    const RECT c{-2, -2, window.cx + 2, window.cy + 2};
    std::vector<int> ids;
    int focused = 0;
    for (const Node& n : nodes) {
        std::wstring line = std::wstring(roles[int(n.role)]) + L" | " + n.name + L" | " + n.value;
        if (n.role == NodeRole::Toggle || n.role == NodeRole::Choice) line += n.on ? L" | on" : L" | off";
        if (n.role == NodeRole::Slider || n.role == NodeRole::Progress) { wchar_t t[96]; swprintf_s(t, L" | %g in %g..%g", n.now, n.low, n.high); line += t; }
        if (!n.enabled) line += L" | disabled";
        if (n.focused) line += L" | FOCUS";
        if (!n.keys.empty()) line += L" | " + n.keys;
        if (!n.hidden) { wchar_t t[80]; swprintf_s(t, L" | @%ld,%ld,%ld,%ld", n.rect.left, n.rect.top, n.rect.right, n.rect.bottom); line += t; }
        auto bad = [&](const wchar_t* why) { problems.push_back(std::wstring(why) + L": " + line); };
        if (n.name.empty() && n.role != NodeRole::Separator) bad(L"no name");
        for (wchar_t ch : n.name + n.value) if (ch < 32 && ch != L'\n' && ch != L'\r' && ch != L'\t') { bad(L"control character"); break; }
        if (std::find(ids.begin(), ids.end(), n.id) != ids.end()) bad(L"id used twice");
        ids.push_back(n.id);
        focused += n.focused;
        if (!n.hidden && n.role != NodeRole::Separator) {
            RECT both{};
            if (n.rect.right <= n.rect.left || n.rect.bottom <= n.rect.top) bad(L"no area");
            else if (!IntersectRect(&both, &n.rect, &c)) bad(L"outside the window");
        }
        if ((n.role == NodeRole::Slider || n.role == NodeRole::Progress) && (n.high < n.low || n.now < n.low - 1e-3 || n.now > n.high + 1e-3)) bad(L"number out of range");
        lines.push_back(std::move(line));
    }
    if (focused > 1) problems.push_back(L"several items with the focus");
    return lines;
}
} // namespace glimpse::ui
