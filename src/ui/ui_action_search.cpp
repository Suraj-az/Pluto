#include "ui/ui_action_search.h"
#include "core/util.h"
#include "ui/ui_native_dialog.h"
#include "core/config.h"
#include <algorithm>
#include <commctrl.h>
#include <sstream>

namespace glimpse::ui {
namespace {
constexpr int kQuery = 101, kList = 102, kFavorite = 103;
struct Search {
    NativeDialogLook look;
    std::vector<const qa::Action*> actions;
    std::vector<std::wstring> pins;
    std::vector<const qa::Action*> visible;

    void Collect(const std::vector<qa::Node>& nodes) {
        for (const auto& n : nodes) {
            if (n.act) actions.push_back(n.act);
            else Collect(n.kids);
        }
    }
    bool Pinned(const qa::Action& a) const {
        return std::find(pins.begin(), pins.end(), a.id) != pins.end();
    }
    static std::wstring Label(const qa::Action& a) {
        return a.group ? std::wstring(a.group) + L" " + a.label : a.label;
    }
    static bool Matches(const qa::Action& a, const std::wstring& query) {
        auto words = ToLower(Label(a) + L" " + a.id);
        if (words.find(L"compress") != words.npos || words.find(L"resize") != words.npos) words += L" smaller shrink reduce size";
        if (words.find(L"rotate") != words.npos) words += L" turn orientation";
        if (!wcscmp(a.id,L"image.share")) words += L" send email small remove location camera private";
        if (!wcscmp(a.id,L"pdf.pack")) words += L" join combine merge pages pictures documents";
        std::wistringstream tokens(query);
        std::wstring t;
        while (tokens >> t) if (words.find(t) == words.npos) return false;
        return true;
    }
    const qa::Action* Selected(HWND h) const {
        auto i = SendDlgItemMessageW(h,kList,LB_GETCURSEL,0,0);
        return i >= 0 && size_t(i) < visible.size() ? visible[i] : nullptr;
    }
    void Buttons(HWND h) const {
        auto a = Selected(h);
        bool pinned = a && Pinned(*a);
        EnableWindow(GetDlgItem(h,IDOK), a != nullptr);
        EnableWindow(GetDlgItem(h,kFavorite), a && (pinned || pins.size() < 5));
        SetDlgItemTextW(h,kFavorite,pinned ? L"Remove &favourite" : pins.size() >= 5 ? L"5 favourites saved" : L"Add &favourite");
    }
    void Refresh(HWND h, const qa::Action* keep = nullptr) {
        wchar_t query[161]{};
        GetDlgItemTextW(h,kQuery,query,161);
        auto text = ToLower(query);
        visible.clear();
        SendDlgItemMessageW(h,kList,LB_RESETCONTENT,0,0);
        size_t selected = 0;
        for (bool favorites : {true,false}) for (auto a : actions) {
            if (Pinned(*a) != favorites || !Matches(*a,text)) continue;
            if (a == keep) selected = visible.size();
            visible.push_back(a);
            auto row = (favorites ? L"Favourite: " : L"") + Label(*a);
            SendDlgItemMessageW(h,kList,LB_ADDSTRING,0,LPARAM(row.c_str()));
        }
        if (visible.empty()) SendDlgItemMessageW(h,kList,LB_ADDSTRING,0,LPARAM(L"No matching actions"));
        else SendDlgItemMessageW(h,kList,LB_SETCURSEL,selected,0);
        Buttons(h);
    }
};
LRESULT CALLBACK QueryKeys(HWND edit, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_GETDLGCODE && (w == VK_UP || w == VK_DOWN)) return DLGC_WANTMESSAGE;
    if (msg == WM_KEYDOWN && (w == VK_UP || w == VK_DOWN)) {
        HWND h = GetParent(edit);
        auto s = reinterpret_cast<Search*>(GetWindowLongPtrW(h,DWLP_USER));
        if (s && !s->visible.empty()) {
            int current = int(SendDlgItemMessageW(h,kList,LB_GETCURSEL,0,0));
            int next = std::clamp(current + (w == VK_DOWN ? 1 : -1),0,int(s->visible.size()) - 1);
            SendDlgItemMessageW(h,kList,LB_SETCURSEL,next,0);
            s->Buttons(h);
        }
        return 0;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(edit,QueryKeys,id);
    return DefSubclassProc(edit,msg,w,l);
}
INT_PTR CALLBACK SearchProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto s = reinterpret_cast<Search*>(GetWindowLongPtrW(h,DWLP_USER));
    if (m == WM_INITDIALOG) {
        s = reinterpret_cast<Search*>(l);
        SetWindowLongPtrW(h,DWLP_USER,l);
        SendDlgItemMessageW(h,kQuery,EM_SETLIMITTEXT,160,0);
        s->look.Apply(h);
        SetWindowSubclass(GetDlgItem(h,kQuery),QueryKeys,1,0);
        s->Refresh(h);
        return TRUE;
    }
    if (!s) return FALSE;
    if (auto brush = s->look.Colors(m,w)) return brush;
    if (IsLookChange(m,w,l)) { s->look.Apply(h); return FALSE; }
    if (m != WM_COMMAND) return FALSE;
    int id = LOWORD(w), event = HIWORD(w);
    if (id == kQuery && event == EN_CHANGE) s->Refresh(h);
    else if (id == kList && event == LBN_SELCHANGE) s->Buttons(h);
    else if (id == IDCANCEL) EndDialog(h,0);
    else if (id == IDOK || (id == kList && event == LBN_DBLCLK)) {
        if (auto a = s->Selected(h)) EndDialog(h,1 + (a - qa::Actions().data()));
    } else if (id == kFavorite) {
        if (auto a = s->Selected(h)) {
            auto it = std::find(s->pins.begin(),s->pins.end(),a->id);
            if (it != s->pins.end()) s->pins.erase(it);
            else if (s->pins.size() < 5) s->pins.emplace_back(a->id);
            s->Refresh(h,a);
        }
    } else return FALSE;
    return TRUE;
}
}
std::vector<std::wstring> MatchingQuickActionIds(const std::vector<qa::Node>& menu, const std::wstring& query) {
    Search s;
    s.Collect(menu);
    std::vector<std::wstring> ids;
    auto normalized = ToLower(query);
    for (auto a : s.actions) if (Search::Matches(*a,normalized)) ids.emplace_back(a->id);
    return ids;
}
int FindQuickAction(HWND owner, const std::vector<qa::Node>& menu, std::wstring& favorites) {
    Search s;
    s.Collect(menu);
    std::wistringstream ids(favorites);
    std::wstring id;
    while (s.pins.size() < 5 && ids >> id) {
        auto a = qa::Find(id.c_str());
        if (a && !s.Pinned(*a)) s.pins.push_back(id);
    }
    auto result = DialogBoxParamW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(7100),owner,SearchProc,LPARAM(&s));
    if (result < 0) return -1;
    favorites.clear();
    for (const auto& pin : s.pins) { if (!favorites.empty()) favorites += L' '; favorites += pin; }
    return int(result) - 1;
}
}
