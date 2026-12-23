#include "ui_accessible.h"
#include "flyout.h"
#include <UIAutomation.h>
#include <oleacc.h>
#include <commctrl.h>
#include <wrl/implements.h>
#include <atomic>
#include <cmath>
#include <algorithm>
#include <mutex>

namespace glimpse::ui {
namespace {
// Load the system automation library on the first accessibility request.
struct AutomationApi {
    HMODULE module = LoadLibraryExW(L"UIAutomationCore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    decltype(&UiaReturnRawElementProvider) returnProvider = module
        ? reinterpret_cast<decltype(returnProvider)>(GetProcAddress(module, "UiaReturnRawElementProvider")) : nullptr;
    decltype(&UiaHostProviderFromHwnd) hostProvider = module
        ? reinterpret_cast<decltype(hostProvider)>(GetProcAddress(module, "UiaHostProviderFromHwnd")) : nullptr;
    static const AutomationApi& Get() { static const AutomationApi api; return api; }
};

// The default HWND provider exposes subclassed controls as panes on some Windows clients.
class ButtonProvider final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IRawElementProviderSimple, IInvokeProvider, IToggleProvider, IRangeValueProvider> {
public:
    static constexpr UINT kInvoke = WM_APP + 1;
    ButtonProvider(HWND window, const std::wstring& label, AccessibleRole role, int value)
        : window_(window), label_(label), role_(role), value_(value) {}
    void Update(int value) { value_.store(value); }
    void Rename(const std::wstring& name) { std::lock_guard lock(mx_); label_ = name; }
    void Disconnect() { window_.store(nullptr); }
    IFACEMETHODIMP get_ProviderOptions(ProviderOptions* options) override {
        *options = ProviderOptions_ServerSideProvider;
        return S_OK;
    }
    IFACEMETHODIMP GetPatternProvider(PATTERNID id, IUnknown** result) override {
        *result = nullptr;
        if (role_ == AccessibleRole::Toggle && id == UIA_TogglePatternId)
            return QueryInterface(__uuidof(IToggleProvider), reinterpret_cast<void**>(result));
        if (role_ == AccessibleRole::Percent && id == UIA_RangeValuePatternId)
            return QueryInterface(__uuidof(IRangeValueProvider), reinterpret_cast<void**>(result));
        if (role_ == AccessibleRole::Button && id == UIA_InvokePatternId)
            return QueryInterface(__uuidof(IInvokeProvider), reinterpret_cast<void**>(result));
        return S_OK;
    }
    IFACEMETHODIMP GetPropertyValue(PROPERTYID id, VARIANT* value) override {
        VariantInit(value);
        if (!window_.load()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (id == UIA_ControlTypePropertyId) {
            value->vt = VT_I4;
            value->lVal = role_ == AccessibleRole::Percent ? UIA_SliderControlTypeId :
                role_ == AccessibleRole::Toggle ? UIA_CheckBoxControlTypeId : UIA_ButtonControlTypeId;
        } else if (id == UIA_NamePropertyId) {
            value->vt = VT_BSTR;
            std::lock_guard lock(mx_);
            value->bstrVal = SysAllocString(label_.c_str());
            if (!value->bstrVal) return E_OUTOFMEMORY;
        }
        return S_OK;
    }
    IFACEMETHODIMP get_HostRawElementProvider(IRawElementProviderSimple** result) override {
        *result = nullptr;
        HWND h = window_.load();
        const auto getHost = AutomationApi::Get().hostProvider;
        return h && getHost ? getHost(h, result) : UIA_E_ELEMENTNOTAVAILABLE;
    }
    IFACEMETHODIMP Invoke() override { return Queue(0); }
    IFACEMETHODIMP Toggle() override { return Queue(0); }
    IFACEMETHODIMP get_ToggleState(ToggleState* v) override { *v = value_.load() ? ToggleState_On : ToggleState_Off; return S_OK; }
    IFACEMETHODIMP get_Value(double* v) override { *v = value_.load(); return S_OK; }
    IFACEMETHODIMP get_Minimum(double* v) override { *v = 0; return S_OK; }
    IFACEMETHODIMP get_Maximum(double* v) override { *v = 100; return S_OK; }
    IFACEMETHODIMP get_SmallChange(double* v) override { *v = 1; return S_OK; }
    IFACEMETHODIMP get_LargeChange(double* v) override { *v = 10; return S_OK; }
    IFACEMETHODIMP get_IsReadOnly(BOOL* v) override { *v = FALSE; return S_OK; }
    IFACEMETHODIMP SetValue(double v) override {
        if (!std::isfinite(v) || v < 0 || v > 100) return E_INVALIDARG;
        return Queue(static_cast<int>(std::lround(v)) + 1);
    }
private:
    HRESULT Queue(int command) {
        HWND h = window_.load();
        if (!h) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!IsWindowEnabled(h)) return UIA_E_ELEMENTNOTENABLED;
        return PostMessageW(h, kInvoke, reinterpret_cast<WPARAM>(this), command) ? S_OK : UIA_E_ELEMENTNOTAVAILABLE;
    }
private:
    std::atomic<HWND> window_;
    std::mutex mx_;   // questions arrive on other threads
    std::wstring label_;
    AccessibleRole role_;
    std::atomic<int> value_;
};


struct ButtonState {
    std::wstring label;
    AccessibleRole role;
    int value;
    Microsoft::WRL::ComPtr<ButtonProvider> provider;
};

LRESULT CALLBACK AccessibleProc(HWND h, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR ref) {
    auto* state = reinterpret_cast<ButtonState*>(ref);
    if (msg == WM_GETOBJECT && static_cast<LONG>(l) == UiaRootObjectId) {
        const auto respond = AutomationApi::Get().returnProvider;
        if (respond) {
            if (!state->provider) state->provider = Microsoft::WRL::Make<ButtonProvider>(h, state->label, state->role, state->value);
            if (state->provider) return respond(h, w, l, state->provider.Get());
        }
    }
    if (msg == ButtonProvider::kInvoke && state->provider && w == reinterpret_cast<WPARAM>(state->provider.Get())) {
        if (IsWindowEnabled(h) && IsWindowVisible(h)) {
            if (state->role == AccessibleRole::Percent) {
                if (l >= 1 && l <= 101) SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(h), l), reinterpret_cast<LPARAM>(h));
            } else SendMessageW(h, BM_CLICK, 0, 0);
        }
        return 0;
    }
    if (msg == WM_NCDESTROY) {
        if (state->provider) state->provider->Disconnect();
        RemoveWindowSubclass(h, AccessibleProc, 1);
        delete state;
    }
    // The parent owns pointer input and paints these same bounds through Direct2D.
    if (msg == WM_PAINT) { ValidateRect(h, nullptr); return 0; }
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) InvalidateRect(GetParent(h), nullptr, FALSE);
    // A list opened from this button owns the keyboard (the parent routes it there). A click of our own would close it and open it again.
    static bool listKey = false;   // the release of that key still belongs to the list
    if (msg == WM_KEYDOWN && Flyout::IsOpen()) { listKey = true; return SendMessageW(GetParent(h), msg, w, l); }
    if (msg == WM_KEYDOWN) listKey = false;
    if (msg == WM_KEYUP && listKey) { listKey = false; return 0; }
    if (msg == WM_KEYDOWN && state->role == AccessibleRole::Percent && (w == VK_UP || w == VK_DOWN)) {
        int value = std::clamp(state->value + (w == VK_UP ? 1 : -1), 0, 100);
        SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(h), value + 1), reinterpret_cast<LPARAM>(h));
        return 0;
    }
    if (msg == WM_KEYDOWN && w == VK_RETURN) { SendMessageW(h, BM_CLICK, 0, 0); return 0; }
    // Ctrl+Space doesn't press a button: it can be the preview key.
    if (msg == WM_KEYDOWN && (w != VK_SPACE || GetKeyState(VK_CONTROL) < 0)) return SendMessageW(GetParent(h), msg, w, l);
    return DefSubclassProc(h, msg, w, l);
}
}

HWND CreateAccessibleButton(HWND parent, const wchar_t* label, int id, AccessibleRole role) {
    HWND b = CreateWindowExW(WS_EX_TRANSPARENT, L"BUTTON", label, WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
        0, 0, 0, 0, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
    if (!b) return nullptr;
    auto* state = new (std::nothrow) ButtonState{label, role, 0, {}};
    if (!state || !SetWindowSubclass(b, AccessibleProc, 1, reinterpret_cast<DWORD_PTR>(state))) {
        delete state;
        DestroyWindow(b);
        return nullptr;
    }
    return b;
}
void SetAccessibleName(HWND control, const std::wstring& name) {
    DWORD_PTR ref = 0;
    if (!GetWindowSubclass(control, AccessibleProc, 1, &ref)) return;
    auto* state = reinterpret_cast<ButtonState*>(ref);
    if (name == state->label) return;
    state->label = name;
    SetWindowTextW(control, name.c_str());
    if (state->provider) {
        state->provider->Rename(name);
        NotifyWinEvent(EVENT_OBJECT_NAMECHANGE, control, OBJID_CLIENT, CHILDID_SELF);
    }
}
void SetAccessibleValue(HWND control, int value) {
    DWORD_PTR ref = 0;
    if (!GetWindowSubclass(control, AccessibleProc, 1, &ref)) return;
    auto* state = reinterpret_cast<ButtonState*>(ref);
    if (value == state->value) return;
    state->value = value;
    if (state->provider) {
        state->provider->Update(value);
        NotifyWinEvent(EVENT_OBJECT_VALUECHANGE, control, OBJID_CLIENT, CHILDID_SELF);
    }
}
} // namespace glimpse::ui
