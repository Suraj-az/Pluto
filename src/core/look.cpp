// Pluto - feeds the look settings (style, accent, animations) from pluto.ini to the UI kit (ui::Look).
// A separate file so tools that link config.cpp without the UI kit keep building; PlutoSetup has neither and gets the defaults.
#include "core/config.h"
#include "core/util.h"
#include "ui/ui.h"

namespace glimpse {
namespace {

ui::LookPrefs ReadLook() {
    ui::LookPrefs p;
    std::wstring s = ToLower(CfgStr(L"style", L"mica"));
    p.style = s == L"solid" ? ui::Style::Solid : ui::Style::Auto;   // "mica" (default) and the old "glass" = Automatic
    p.accentWindows = CfgBool(L"accent.windows", true);
    UINT32 rgb = 0;
    if (ui::ParseHexColor(CfgStr(L"accent", L""), &rgb)) p.accent = rgb;
    std::wstring a = ToLower(CfgStr(L"animations", L"auto"));
    p.animations = a == L"on" ? 1 : a == L"off" ? 2 : 0;
    return p;
}

const bool g_installed = (ui::SetLookSource(&ReadLook), true);

} // namespace
} // namespace glimpse
