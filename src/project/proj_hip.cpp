// A HIP is a sequence of records. Read only the timeline, version, node
// definitions and explicitly named preview art. Never evaluate an expression.
#include "proj_doc.h"
#include "core/thumbs.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>

namespace glimpse::proj {
namespace {
struct Hip {
    std::string version, fps, range, art;
    std::vector<std::pair<std::wstring,std::wstring>> nodes;
    unsigned total=0;
    bool limited=false;
};
struct Input {
    HANDLE h;
    ~Input() { if (h!=INVALID_HANDLE_VALUE) CloseHandle(h); }
};
bool Number(const char* s,int n,int base,uint64_t& v) {
    auto r=std::from_chars(s,s+n,v,base);
    return r.ec==std::errc{} && r.ptr==s+n;
}
std::string Digits(const std::string& data,const std::string& key) {
    auto at=data.find(key);
    if (at==data.npos) return {};
    at=data.find_first_not_of(" ='\t\"",at+key.size());
    if (at==data.npos) return {};
    auto value=data.substr(at,std::min<size_t>(40,data.find_first_not_of("0123456789.- ",at)-at));
    while (!value.empty() && value.back()==' ') value.pop_back();
    return value;
}
bool Inspect(const std::wstring& path,Hip& hip,const Cancelled& stop,bool thumbnail) {
    Input f{CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr)};
    LARGE_INTEGER bytes{};
    if (f.h==INVALID_HANDLE_VALUE || !GetFileSizeEx(f.h,&bytes)) return false;
    uint64_t end=bytes.QuadPart,at=0,read=0;
    bool start=false;
    unsigned entries=0;
    auto until=GetTickCount64()+(thumbnail?240:1200);
    while (at<end) {
        if (stop && stop()) return false;
        if (++entries>20000 || read>(8u<<20) || GetTickCount64()>until) { hip.limited=true; break; }
        char h[110];
        if (end-at<76 || !ReadFileRange(f.h,at,h,76)) return false;
        bool old=!memcmp(h,"070707",6);
        if (!old && memcmp(h,"070701",6) && memcmp(h,"070702",6)) return false;
        if (!old && !ReadFileRange(f.h,at+76,h+76,34)) return false;
        uint64_t len=0,n=0;
        if (!Number(h+(old?59:94),old?6:8,old?8:16,len) ||
            !Number(h+(old?65:54),old?11:8,old?8:16,n) || !len || len>4096) return false;
        at+=old?76:110;
        std::string name(size_t(len),0);
        if (!ReadFileRange(f.h,at,name.data(),len) || name.back()) return false;
        name.pop_back();
        at+=len; read+=len;
        if (!old) at=(at+3)&~3ull;
        if (at>end || n>end-at) return false;
        if (name=="TRAILER!!!") break;
        bool init=name.ends_with(".init");
        bool art=name==".thumbnail" || name==".preview" || name=="thumbnail.png" || name==".thumbnail.jpg";
        if (name==".start" || name==".variables" || init || (art && n<=(2u<<20))) {
            size_t take=size_t(std::min<uint64_t>(n,init?512:art?2u<<20:65536));
            std::string data(take,0);
            if (!ReadFileRange(f.h,at,data.data(),take)) return false;
            read+=take;
            if (name==".start") {
                start=true;
                hip.fps=Digits(data,"\nfps ");
                hip.range=Digits(data,"\nfrange ");
            } else if (name==".variables") hip.version=Digits(data,"HIP_SAVEVERSION");
            else if (init) {
                ++hip.total;
                if (hip.nodes.size()<(thumbnail?1u:512u)) {
                    auto i=data.find("type = ");
                    std::string type;
                    if (i!=data.npos) {
                        i+=7;
                        type=data.substr(i,std::min<size_t>(128,data.find_first_of("\r\n",i)-i));
                    }
                    name.resize(name.size()-5);
                    hip.nodes.emplace_back(W(name),W(type));
                }
            } else if (data.starts_with("\x89PNG\r\n\x1a\n") || data.starts_with("\xff\xd8\xff")) hip.art=std::move(data);
        }
        at+=n;
        if (!old) at=(at+3)&~3ull;
    }
    return start || hip.total>0;
}
std::wstring Count(const Hip& h) {
    return std::to_wstring(h.total)+(h.limited?L"+":L"")+(h.total==1 && !h.limited?L" node":L" nodes");
}

std::wstring FrameRange(const Hip& hip) {
    auto range=W(hip.range);
    auto gap=range.find(L' ');
    if (gap!=range.npos) range.replace(gap,range.find_first_not_of(L' ',gap)-gap,L"–");
    return range;
}

// A type-labelled summary for files without embedded art. This is intentionally
// a card, so there is no implication the simulation has been cooked.
bool Card(const Hip& hip,int px,thumbs::Pixels& out) {
    px=std::clamp(px,1,512);
    BITMAPINFO bi{};
    bi.bmiHeader={sizeof(BITMAPINFOHEADER),px,-px,1,32,BI_RGB};
    std::wstring title=L"HIP";
    auto count=Count(hip);
    auto timing=hip.fps.empty()?std::wstring{}:W(hip.fps)+L" fps";
    if (px>=96 && !hip.range.empty()) {
        if (!timing.empty()) timing+=L" · ";
        timing+=FrameRange(hip);
    }
    out.bgra.resize(size_t(px)*px*4);
    void* data=nullptr;
    HDC dc=CreateCompatibleDC(nullptr);
    if (!dc) return false;
    auto dib=CreateDIBSection(dc,&bi,DIB_RGB_COLORS,&data,nullptr,0);
    if (!dib) { DeleteDC(dc); return false; }
    auto prev=SelectObject(dc,dib);
    RECT box{0,0,px,px};
    FillRect(dc,&box,GetSysColorBrush(COLOR_WINDOW));
    box.bottom=px<48?px:px*52/100;
    FillRect(dc,&box,GetSysColorBrush(COLOR_HIGHLIGHT));
    SetBkMode(dc,TRANSPARENT);
    auto line=[&](const std::wstring& text,int font,int color) {
        auto face=CreateFontW(-std::max(1,font),0,0,0,FW_SEMIBOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
            0,0,ANTIALIASED_QUALITY,0,L"Segoe UI");
        auto old=SelectObject(dc,face);
        SetTextColor(dc,GetSysColor(color));
        DrawTextW(dc,text.c_str(),-1,&box,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX|DT_END_ELLIPSIS);
        SelectObject(dc,old); DeleteObject(face);
    };
    line(title,px/3,COLOR_HIGHLIGHTTEXT);
    if (px>=48) {
        box.top=box.bottom; box.bottom=px*78/100;
        line(count,px/7,COLOR_WINDOWTEXT);
        box.top=box.bottom; box.bottom=px;
        if (!timing.empty()) line(timing,timing.size()>9?px/10:px/8,COLOR_WINDOWTEXT);
    }
    GdiFlush();
    memcpy(out.bgra.data(),data,out.bgra.size());
    SelectObject(dc,prev); DeleteObject(dib); DeleteDC(dc);
    for (size_t i=3;i<out.bgra.size();i+=4) out.bgra[i]=255;
    out.w=out.h=px; out.alpha=false;
    return true;
}
} // namespace

bool ParseHip(const std::wstring& path,Doc& doc,const Cancelled& stop,std::wstring& err) {
    Hip hip;
    if (!Inspect(path,hip,stop,false)) { err=L"No readable Houdini scene directory"; return false; }
    doc.filePath=path; doc.title=BaseNameOf(path); doc.badge=L"H";
    doc.app=L"Houdini";
    if (!hip.version.empty()) doc.app+=L" "+W(hip.version);
    doc.subtitle=doc.app+L" · Saved scene information";
    doc.countsStatus=Count(hip);
    doc.chips.push_back({doc.countsStatus});
    if (!hip.fps.empty()) doc.chips.push_back({W(hip.fps)+L" fps"});
    if (!hip.range.empty()) doc.chips.push_back({L"Frames "+FrameRange(hip)});
    if (hip.limited) doc.warning=L"Showing a partial scene directory.";
    Section s;
    s.title=L"Scene nodes"; s.badge=Count(hip);
    s.cols={{L"Node path"},{L"Operator",200}};
    for (auto& [node,type]:hip.nodes) s.rows.push_back({{{node},{type,kDim}}});
    s.hiddenRows=hip.total-hip.nodes.size();
    if (!s.rows.empty()) doc.sections.push_back(std::move(s));
    doc.thumb=std::move(hip.art);
    InfoSection details{L"Houdini"};
    details.rows.push_back({L"Scene",doc.app});
    details.rows.push_back({L"Directory",doc.countsStatus});
    if (!hip.range.empty()) details.rows.push_back({L"Frame range",W(hip.range)});
    if (!hip.fps.empty()) details.rows.push_back({L"Frame rate",W(hip.fps)});
    details.rows.push_back({L"Mode",L"Saved data only · no simulation"});
    doc.info.push_back(std::move(details));
    return true;
}

bool HipThumb(IWICImagingFactory* wic,const std::wstring& path,int px,const Cancelled& stop,thumbs::Pixels& out) {
    Hip hip;
    if (!Inspect(path,hip,stop,true)) return false;
    if (!hip.art.empty()) {
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> frame;
        UINT w=0,h=0;
        if (SUCCEEDED(wic->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromMemory((BYTE*)hip.art.data(),DWORD(hip.art.size()))) &&
            SUCCEEDED(wic->CreateDecoderFromStream(stream.Get(),nullptr,WICDecodeMetadataCacheOnDemand,&dec)) &&
            SUCCEEDED(dec->GetFrame(0,&frame)) && SUCCEEDED(frame->GetSize(&w,&h)) && uint64_t(w)*h<=64000000 &&
            thumbs::FromBitmap(frame.Get(),px,wic,out)) return true;
    }
    return Card(hip,px,out);
}
} // namespace glimpse::proj
