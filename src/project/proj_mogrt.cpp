// Motion Graphics templates (.mogrt): a zip with definition.json (template name, author app, frame size / rate /
// duration in sourceInfoLocalized, the Essential Graphics controls in clientControls), thumb.png, and the source
// project: project.aegraphic (itself a zip holding an .aep - parsed with the AE reader) or project.prgraphic.
#include "proj_doc.h"
#include "core/thumbs.h"
#include "core/util.h"
#include <algorithm>
#include <dwrite_3.h>
#include <set>
#include <wrl/client.h>

namespace glimpse::proj {
namespace {

// Templates name fonts the PostScript way ("Montserrat-Bold"). true when it can't be told.
bool FontHere(const std::wstring& name) {
    using Microsoft::WRL::ComPtr;
    static const ComPtr<IDWriteFontSet> all = [] {
        ComPtr<IDWriteFactory3> f;
        ComPtr<IDWriteFontSet> set;
        if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory3), reinterpret_cast<IUnknown**>(f.GetAddressOf())))) f->GetSystemFontSet(&set);
        return set;
    }();
    if (!all) return true;
    for (const auto id : {DWRITE_FONT_PROPERTY_ID_POSTSCRIPT_NAME, DWRITE_FONT_PROPERTY_ID_FULL_NAME}) {
        const DWRITE_FONT_PROPERTY p{id, name.c_str(), L""};
        ComPtr<IDWriteFontSet> hit;
        if (FAILED(all->GetMatchingFonts(&p, 1, &hit))) return true;
        if (hit->GetFontCount()) return true;
    }
    return false;
}

constexpr double kTicksPerSecond = 254016000000.0;

// en_US entry of an Adobe {"strDB":[{"localeString":..,"str":..}]} string, else the first one.
std::string Localized(const Json& j) {
    const Json& db = j["strDB"];
    if (!db.IsArr() || db.arr.empty()) return j.type == Json::JStr ? j.s : std::string();
    for (auto& e : db.arr) if (e["localeString"].Str() == "en_US") return e["str"].Str();
    return db.arr[0]["str"].Str();
}

// 1, 2, 4, 6, 8 and 14 are verified against installed templates; anything else is named after the value it holds.
std::wstring ControlType(int t, const Json& v) {
    switch (t) {
    case 1: return L"Checkbox";
    case 2: return L"Slider";
    case 4: return L"Color";
    case 6: return L"Text";
    case 14: return L"Media";
    default: return v.type == Json::JNum ? L"Number" : v.type == Json::JBool ? L"Checkbox" : v.type == Json::JStr ? L"Text" : v.IsArr() ? (v.arr.size() == 2 ? L"Point" : L"Values") : L"Control";
    }
}

uint32_t ColorOf(const Json& v) {
    if (!v.IsArr() || v.arr.size() < 3) return 0;
    auto c = [&](size_t i) { return uint32_t(std::clamp(v.arr[i].Number() * 255.0 + 0.5, 0.0, 255.0)); };
    return 0xFF000000u | (c(0) << 16) | (c(1) << 8) | c(2);
}

std::wstring ValueText(int type, const Json& v, uint32_t* swatch) {
    if (type == 4) {
        uint32_t c = ColorOf(v);
        if (!c) return {};
        *swatch = c;
        return Format(L"#%06X", c & 0xFFFFFF);
    }
    if (type == 1) return v.type == Json::JBool ? (v.b ? L"On" : L"Off") : L"";
    if (type == 14) return L"Media placeholder";
    if (v.type == Json::JNum) {
        std::wstring s = Format(L"%.3f", v.n);
        while (s.find(L'.') != std::wstring::npos && (s.back() == L'0' || s.back() == L'.')) { bool dot = s.back() == L'.'; s.pop_back(); if (dot) break; }
        return s;
    }
    if (v.IsArr()) {
        std::wstring s;
        for (size_t i = 0; i < v.arr.size() && i < 4; ++i) s += (i ? L", " : L"") + Format(L"%g", v.arr[i].Number());
        return s;
    }
    std::string s = Localized(v);
    for (auto& ch : s) if (ch == '\r' || ch == '\n') ch = ' ';
    return W(s);
}

} // namespace

bool ParseMogrt(const std::wstring& path, Doc& doc, const Cancelled& cancelled, std::wstring& err) {
    ZipReader z;
    if (!z.OpenFile(path, &err)) return false;
    const ZipEntry* def = z.Find("definition.json");
    if (!def) { err = L"no definition.json - not a Motion Graphics template"; return false; }
    std::string text;
    if (!z.Read(*def, text, 8u << 20)) { err = L"cannot read definition.json"; return false; }
    Json j;
    if (!ParseJson(text, j) || !j.IsObj()) { err = L"definition.json is not valid JSON"; return false; }
    text.clear();

    std::string author = j["authorApp"].Str();
    bool ae = author == "aefx";
    std::wstring app = ae ? L"After Effects" : author == "ppro" ? L"Premiere Pro" : W(author);
    std::string name = Localized(j["capsuleNameLocalized"]);
    if (name.empty()) name = j["capsuleName"].Str();
    doc.badge = L"Mg";
    doc.title = name.empty() ? BaseNameOf(path) : W(name);
    doc.app = L"Motion Graphics template";
    doc.subtitle = L"Motion Graphics template  ·  made in " + (app.empty() ? std::wstring(L"an unknown app") : app);

    // Source info: frame size / rate / duration (en_US first, else any locale).
    const Json* si = nullptr;
    const Json& sil = j["sourceInfoLocalized"];
    if (sil.IsObj()) { si = sil.Get("en_US"); if (!si && !sil.obj.empty()) si = &sil.obj[0].second; }
    std::wstring size, fps, dur;
    double fv = 0;
    if (si) {
        const Json& fs = (*si)["framesize"]["size"];
        if (fs.IsObj()) size = Format(L"%.0f × %.0f", fs["x"].Number(), fs["y"].Number());
        double tpf = (*si)["framerate"]["ticksperframe"].Number();
        if (tpf > 0 && tpf < 1e15) { fv = kTicksPerSecond / tpf; fps = FpsText(fv); }
        const Json& d = (*si)["duration"];
        double sc = d["scale"].Number(), va = d["value"].Number();
        if (sc > 0) dur = DurationText(va / sc, fv);
    }

    // Controls (the Essential Graphics panel): group rows ("Styling") with their controls indented.
    Section ps;
    ps.title = L"Editable properties";
    ps.cols = {{L"Name", 0}, {L"Type", 110}, {L"Default", 220, false, true}};
    std::set<std::wstring> fonts;
    int inGroup = 0;
    size_t controls = 0;
    const Json& cc = j["clientControls"];
    if (cc.IsArr())
        for (auto& c : cc.arr) {
            int t = int(c["type"].Number(-1));
            std::wstring ui = W(Localized(c["uiName"]));
            if (t == 8) {   // group: a named one opens a section, an unnamed one closes it
                inGroup = ui.empty() ? 0 : 1;
                if (ui.empty()) continue;
                Row r;
                r.header = true;
                r.icon = 0xE8B7;
                r.cells = {{ui, kBold}, {L"Group", kDim}, {L""}};
                ps.rows.push_back(std::move(r));
                continue;
            }
            ++controls;
            Row r;
            r.indent = inGroup;
            Cell v;
            v.text = ValueText(t, c["value"], &v.swatch);
            v.style = kDim;
            if (const Json* fe = c.Get("fonteditinfo")) {
                std::string f = (*fe)["fontEditValue"].Str();
                if (!f.empty()) {
                    fonts.insert(W(f));
                    if (v.text.empty()) v.text = W(f);
                }
            }
            r.cells = {{ui.empty() ? L"(unnamed)" : ui}, {ControlType(t, c["value"]), kDim}, v};
            ps.rows.push_back(std::move(r));
        }
    ps.badge = Group(controls);

    // Source project inside: .aegraphic = zip with the .aep (+ footage); .prgraphic = Premiere graphic.
    std::wstring sourceKind, sourceName;
    size_t sourceFiles = 0;
    if (const ZipEntry* ag = z.Find("project.aegraphic")) {
        sourceKind = L"After Effects project";
        doc.warning = L"Template definition inspected. Embedded composition metadata unavailable.";
        std::string blob;
        if (ag->usize <= (64u << 20) && z.Read(*ag, blob, 64u << 20)) {
            ZipReader inner;
            if (inner.OpenMemory(std::move(blob))) {
                for (auto& e : inner.Entries()) {
                    if (e.name.empty() || e.name.back() == '/') continue;
                    if (cancelled && cancelled()) { err = L"cancelled"; return false; }
                    ++sourceFiles;
                    std::string lower = e.name;
                    for (auto& ch : lower) ch = char(tolower(uint8_t(ch)));
                    if (sourceName.empty() && lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".aep") == 0) {
                        sourceName = W(e.name);
                        std::string aep;
                        std::wstring e2;
                        if (!(cancelled && cancelled()) && inner.Read(e, aep, 32u << 20)) {
                            Doc sub;
                            if (ParseAepMemory(aep, sub, cancelled, e2, true)) {
                                doc.warning = sub.warning;
                                // Keep only the comps table; template footage lives inside the template.
                                for (auto& s : sub.sections)
                                    if (s.title.find(L"Compositions") != std::wstring::npos) doc.sections.push_back(std::move(s));
                                for (auto& s : sub.sections)
                                    if (s.title == L"Template project")
                                        for (auto& kv : s.kv) if (kv.first == L"Saved with") sourceKind = L"After Effects project, " + kv.second;
                            }
                        }
                    }
                }
            }
        }
    } else if (z.Find("project.prgraphic")) {
        sourceKind = L"Premiere Pro graphic";
    }

    // Thumbnail: thumb.png (or the first thumb_* image); decoded by the view at display size.
    const ZipEntry* th = z.Find("thumb.png");
    if (!th) th = z.Find("thumb.jpg");
    if (th && th->usize <= (8u << 20)) z.Read(*th, doc.thumb, 8u << 20);

    Section info;
    info.title = L"Template";
    if (!app.empty()) info.kv.push_back({L"Made in", app});
    if (!size.empty()) info.kv.push_back({L"Frame size", size});
    if (!fps.empty()) info.kv.push_back({L"Frame rate", fps});
    if (!dur.empty()) info.kv.push_back({L"Duration", dur});
    std::string apiv = j["apiVersion"].Str();
    if (!apiv.empty()) info.kv.push_back({L"Template format", L"version " + W(apiv)});
    if (!sourceKind.empty()) info.kv.push_back({L"Source", sourceKind + (sourceName.empty() ? L"" : L"  ·  " + sourceName)});
    if (sourceFiles > 1) info.kv.push_back({L"Packed files", Group(sourceFiles)});
    std::wstring away;                            // fonts this PC doesn't have
    size_t awayCount = 0;
    if (!fonts.empty()) {
        std::wstring f;
        for (auto& x : fonts) f += (f.empty() ? L"" : L", ") + x;
        info.kv.push_back({L"Fonts", f});
        for (auto& x : fonts) if (!FontHere(x)) away += (away.empty() ? L"" : L", ") + x, ++awayCount;
        if (awayCount) info.kv.push_back({L"Fonts not installed", away});
    }
    const Json& ps2 = j["platformSupport"];
    if (ps2.IsArr() && !ps2.arr.empty()) {
        std::wstring p;
        for (auto& x : ps2.arr) p += (p.empty() ? L"" : L", ") + (x.Str() == "ppro" ? std::wstring(L"Premiere Pro") : W(x.Str()));
        info.kv.push_back({L"Works in", p});
    }
    // Template info first, then the controls, then the embedded comps.
    std::vector<Section> secs;
    secs.push_back(std::move(info));
    if (!ps.rows.empty()) secs.push_back(std::move(ps));
    for (auto& s : doc.sections) secs.push_back(std::move(s));
    doc.sections = std::move(secs);

    if (awayCount) doc.chips.push_back({Plural(awayCount, L"font not installed", L"fonts not installed"), true});
    if (!size.empty()) doc.chips.push_back({size});
    if (!fps.empty()) doc.chips.push_back({fps});
    if (!dur.empty()) doc.chips.push_back({dur});
    doc.chips.push_back({Plural(controls, L"editable property", L"editable properties")});
    doc.countsStatus = app + (size.empty() ? L"" : L"  ·  " + size) + (fps.empty() ? L"" : L"  ·  " + fps);

    InfoSection is;
    is.title = L"Template";
    is.rows.push_back({L"Name", doc.title});
    if (!app.empty()) is.rows.push_back({L"Made in", app});
    if (!size.empty()) is.rows.push_back({L"Frame size", size});
    if (!fps.empty()) is.rows.push_back({L"Frame rate", fps});
    if (!dur.empty()) is.rows.push_back({L"Duration", dur, true});
    is.rows.push_back({L"Editable properties", Group(controls)});
    if (!fonts.empty()) is.rows.push_back({L"Fonts", Group(fonts.size())});
    if (awayCount) is.rows.push_back({L"Fonts not installed", away});
    doc.info.push_back(std::move(is));
    return true;
}

// The template's own picture (core/thumbs.h).
bool MogrtThumb(IWICImagingFactory* wic, const std::wstring& path, int px, thumbs::Pixels& out) {
    Doc doc;
    std::wstring err;
    if (!ParseMogrt(path, doc, [] { return false; }, err) || doc.thumb.empty()) return false;
    ComPtr<IWICStream> st;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> fr;
    return SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory((BYTE*)doc.thumb.data(), DWORD(doc.thumb.size()))) &&
           SUCCEEDED(wic->CreateDecoderFromStream(st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) && SUCCEEDED(dec->GetFrame(0, &fr)) &&
           thumbs::FromBitmap(fr.Get(), px, wic, out);
}

} // namespace glimpse::proj
