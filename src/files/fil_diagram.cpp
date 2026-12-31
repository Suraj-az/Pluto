// Local vector previews. No browser, map tiles, external entities or linked images.
#include "fil_common.h"
#include "fil_zip.h"
#include "core/menu.h"
#include <xmllite.h>
#include <shlwapi.h>
#include <wincrypt.h>
#include <cmath>
#include <fstream>
#include <map>
#include <unordered_map>
#include <wrl/client.h>
#pragma comment(lib, "crypt32.lib")

namespace glimpse {
namespace {
using Microsoft::WRL::ComPtr;
using String = std::wstring;
using Stop = std::function<bool()>;
struct Node {
    String name, text;
    std::map<String,String> attrs;
    int parent = -1;
    const String& Get(const wchar_t* key) const {
        auto i=attrs.find(key);
        static const String empty;
        return i==attrs.end()?empty:i->second;
    }
};
using Tree = std::vector<Node>;

bool ParseXml(const std::string& data, Tree& tree, const Stop& stop) {
    static const auto create = [] {
        HMODULE dll=LoadLibraryExW(L"xmllite.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        return dll ? reinterpret_cast<decltype(&CreateXmlReader)>(GetProcAddress(dll,"CreateXmlReader")) : nullptr;
    }();
    if (!create || data.empty() || data.size()>(12u<<20)) return false;
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(data.data()),UINT(data.size())));
    ComPtr<IXmlReader> xml;
    if (!stream || FAILED(create(IID_PPV_ARGS(&xml),nullptr)) ||
        FAILED(xml->SetProperty(XmlReaderProperty_DtdProcessing,DtdProcessing_Prohibit)) ||
        FAILED(xml->SetProperty(XmlReaderProperty_MaxElementDepth,64)) ||
        FAILED(xml->SetInput(stream.Get()))) return false;
    XmlNodeType type;
    HRESULT hr;
    int parent=-1;
    unsigned count=0, attrs=0;
    while ((hr=xml->Read(&type))==S_OK) {
        if ((++count&255)==0 && stop()) return false;
        const wchar_t* name=nullptr;
        const wchar_t* value=nullptr;
        if (type==XmlNodeType_Element) {
            if (tree.size()>=60000 || xml->GetLocalName(&name,nullptr)!=S_OK) return false;
            Node node;
            node.name=name;
            node.parent=parent;
            if (xml->MoveToFirstAttribute()==S_OK) {
                do {
                    if (++attrs>160000 || xml->GetLocalName(&name,nullptr)!=S_OK ||
                        xml->GetValue(&value,nullptr)!=S_OK) return false;
                    node.attrs.emplace(name,value);
                } while (xml->MoveToNextAttribute()==S_OK);
                xml->MoveToElement();
            }
            if (!xml->IsEmptyElement()) parent=int(tree.size());
            tree.push_back(std::move(node));
        } else if (parent>=0 && type==XmlNodeType_EndElement) parent=tree[parent].parent;
        else if (parent>=0 && (type==XmlNodeType_Text || type==XmlNodeType_CDATA)) {
            if (xml->GetValue(&value,nullptr)!=S_OK) return false;
            tree[parent].text+=value;
        }
    }
    return hr==S_FALSE && parent<0 && !tree.empty() && !stop();
}

bool Number(const wchar_t*& pos, double& out) {
    wchar_t* end=nullptr;
    out=wcstod(pos,&end);
    if (pos==end || !(std::abs(out)<=1e9)) return false;
    pos=end;
    return true;
}
double Value(const String& s,double fallback=0) {
    auto p=s.c_str();
    double d;
    return Number(p,d) && !*p ? d : fallback;
}

struct XY { double x=0,y=0; };
struct Box {
    XY a,b;
    enum Kind { Rect, Round, Oval, Diamond, Text, Unsupported } kind=Rect;
    String label;
    int parent=-1;
};
struct Edge { int from=-1,to=-1; String label; bool arrow=true; };
struct Page {
    String title;
    std::vector<Box> boxes;
    std::vector<Edge> edges;
    std::vector<std::vector<XY>> tracks;
    double left=1e30,top=1e30,right=-1e30,bottom=-1e30, km=0;
    size_t count=0, skipped=0;
    void Extend(XY p) {
        left=std::min(left,p.x); top=std::min(top,p.y);
        right=std::max(right,p.x); bottom=std::max(bottom,p.y);
    }
};

bool Route(const Tree& tree,bool kml,Page& page,const Stop& stop) {
    if (tree.front().name!=(kml?L"kml":L"gpx")) return false;
    std::vector<XY>* track=nullptr;
    int segment=-2;
    double ref=0,latSum=0;
    auto add=[&](double lon,double lat) {
        if (!(std::abs(lon)<=180 && std::abs(lat)<=90)) { track=nullptr; ++page.skipped; return true; }
        if (++page.count>100000) return false;
        if (!track) {
            if (page.tracks.size()>=8192) return false;
            track=&page.tracks.emplace_back();
        }
        if (page.count==1) ref=lon;
        double before=track->empty()?ref:track->back().x;
        lon=before+std::remainder(lon-before,360.);
        latSum+=lat;
        if (!track->empty()) {
            XY prev=track->back();
            double rad=3.141592653589793/180;
            double a=sin((lat-prev.y)*rad/2), b=sin((lon-prev.x)*rad/2);
            page.km+=12742*asin(sqrt(std::clamp(a*a+b*b*cos(prev.y*rad)*cos(lat*rad),0.,1.)));
        }
        track->push_back({lon,lat});
        return true;
    };
    for (const auto& n:tree) {
        if (stop()) return false;
        if (!kml && (n.name==L"trkpt" || n.name==L"rtept" || n.name==L"wpt")) {
            if (segment!=n.parent || n.name==L"wpt") track=nullptr;
            segment=n.name==L"wpt"?-2:n.parent;
            if (!add(Value(n.Get(L"lon"),999),Value(n.Get(L"lat"),999))) return false;
        }
        if (kml && n.name==L"coordinates" && n.parent>=0) {
            const auto& parent=tree[n.parent].name;
            if (parent!=L"LineString" && parent!=L"LinearRing" && parent!=L"Point") continue;
            track=nullptr;
            auto p=n.text.c_str();
            while (*p) {
                while (iswspace(*p)) ++p;
                if (!*p) break;
                double lon,lat,alt;
                if (!Number(p,lon) || *p!=L',') return false;
                ++p;
                if (!Number(p,lat)) return false;
                if (*p==L',') { ++p; if (!Number(p,alt)) return false; }
                if ((*p && !iswspace(*p)) || !add(lon,lat) || ((page.count&1023)==0 && stop())) return false;
            }
        }
    }
    if (!page.count) return false;
    const double ratio=std::max(.001,cos(latSum/page.count*3.141592653589793/180));
    for (auto& line:page.tracks) {
        for (auto& p:line) {
            p.x=(p.x-ref)*ratio; p.y=-p.y;
            page.Extend(p);
        }
    }
    page.title=kml?L"KML":L"GPX";
    return true;
}

String Label(const String& raw) {
    String out;
    bool tag=false;
    for (auto ch:raw) {
        if (ch==L'<') tag=true;
        else if (ch==L'>' && tag) { tag=false; if (!out.empty() && out.back()!=L' ') out+=L' '; }
        else if (!tag) out+=ch;
        if (out.size()>=300) break;
    }
    for (auto [entity,c]:{std::pair{L"&lt;",L'<'}, {L"&gt;",L'>'}, {L"&nbsp;",L' '}, {L"&quot;",L'"'}, {L"&amp;",L'&'}}) {
        size_t pos=0;
        while ((pos=out.find(entity,pos))!=out.npos) out.replace(pos++,wcslen(entity),1,c);
    }
    return out;
}

bool Diagram(const Tree& tree,size_t root,size_t end,Page& page) {
    if (tree[root].name!=L"mxGraphModel") return false;
    std::unordered_map<String,int> ids;
    std::vector<const Node*> cells;
    std::vector<int> geometry(end-root,-1);
    for (size_t i=root+1;i<end;++i)
        if (tree[i].name==L"mxGeometry" && tree[i].parent>=int(root)) geometry[tree[i].parent-root]=int(i);
    for (size_t i=root+1;i<end;++i) {
        auto& cell=tree[i];
        if (cell.name!=L"mxCell" || cell.Get(L"vertex")!=L"1") continue;
        if (cell.parent<int(root) || geometry[i-root]<0) { ++page.skipped; continue; }
        if (cells.size()>=2000) return false;
        const auto& g=tree[geometry[i-root]];
        auto& style=cell.Get(L"style");
        Box b;
        b.a={Value(g.Get(L"x")), Value(g.Get(L"y"))};
        b.b={b.a.x+std::max(1.,Value(g.Get(L"width"),80)),b.a.y+std::max(1.,Value(g.Get(L"height"),40))};
        const auto& owner=tree[cell.parent];
        b.label=Label(cell.Get(L"value").empty()?owner.Get(L"label"):cell.Get(L"value"));
        if (style.find(L"image=")!=style.npos || style.find(L"shape=")!=style.npos) {
            b.kind=Box::Unsupported;
            ++page.skipped;
            if (b.label.empty()) b.label=L"Unsupported shape";
        } else if (style.find(L"ellipse")!=style.npos) b.kind=Box::Oval;
        else if (style.find(L"rhombus")!=style.npos) b.kind=Box::Diamond;
        else if (style.starts_with(L"text;")) b.kind=Box::Text;
        else if (style.find(L"rounded=1")!=style.npos) b.kind=Box::Round;
        const auto& id=cell.Get(L"id").empty()?owner.Get(L"id"):cell.Get(L"id");
        if (id.empty() || !ids.emplace(id,int(cells.size())).second) return false;
        page.boxes.push_back(std::move(b));
        cells.push_back(&cell);
    }
    for (size_t i=0;i<cells.size();++i) {
        auto& b=page.boxes[i];
        auto p=ids.find(cells[i]->Get(L"parent"));
        if (p!=ids.end()) b.parent=p->second;
    }
    auto local=page.boxes;
    for (auto& b:page.boxes) {
        int depth=0;
        for (int i=b.parent;i>=0;i=local[i].parent) {
            if (++depth>32) return false;
            b.a.x+=local[i].a.x; b.a.y+=local[i].a.y;
            b.b.x+=local[i].a.x; b.b.y+=local[i].a.y;
        }
        page.Extend(b.a); page.Extend(b.b);
    }
    for (size_t i=root+1;i<end;++i) {
        const auto& n=tree[i];
        if (n.name!=L"mxCell" || n.Get(L"edge")!=L"1") continue;
        auto a=ids.find(n.Get(L"source")),b=ids.find(n.Get(L"target"));
        if (a==ids.end() || b==ids.end()) { ++page.skipped; continue; }
        if (page.edges.size()>=4000) return false;
        page.edges.push_back({a->second,b->second,Label(n.Get(L"value")),
                              n.Get(L"style").find(L"endArrow=none")==String::npos});
    }
    return !page.boxes.empty();
}

bool Decode(const String& input,std::string& xml,size_t limit) {
    auto first=input.find_first_not_of(L" \t\n\r");
    if (first==input.npos || limit==0) return false;
    if (input[first]==L'<') { xml=WideToUtf8(input); return xml.size()<=limit; }
    DWORD size=0;
    if (!CryptStringToBinaryW(input.c_str(),DWORD(input.size()),CRYPT_STRING_BASE64,nullptr,&size,nullptr,nullptr)) return false;
    std::vector<BYTE> buf(size);
    if (!size || !CryptStringToBinaryW(input.c_str(),DWORD(input.size()),CRYPT_STRING_BASE64,buf.data(),&size,nullptr,nullptr)) return false;
    std::string encoded;
    bool cut=false;
    if (!zip::Inflate(buf.data(),size,encoded,limit,&cut) || cut) return false;
    auto hex=[](char c) { return c>='0' && c<='9'?c-'0': c>='a' && c<='f'?c-'a'+10:c>='A' && c<='F'?c-'A'+10:-1; };
    for (size_t i=0;i<encoded.size();++i) {
        if (encoded[i]!='%') { xml+=encoded[i]; continue; }
        if (i+2>=encoded.size()) return false;
        int a=hex(encoded[i+1]),b=hex(encoded[i+2]);
        if (a<0 || b<0) return false;
        xml+=char(a*16+b);
        i+=2;
    }
    return xml.size()<=limit;
}

struct Document {
    std::vector<Page> pages;
    bool Load(const FileInfo& f,const Stop& stop) {
        if (!f.size || f.size>(12u<<20)) return false;
        std::ifstream stream(f.path.c_str(),std::ios::binary);
        std::string bytes(size_t(f.size),'\0');
        Tree tree;
        if (!stream.read(bytes.data(),bytes.size()) || !ParseXml(bytes,tree,stop)) return false;
        if (f.ext==L"gpx" || f.ext==L"kml") return Route(tree,f.ext==L"kml",pages.emplace_back(),stop);
        if (tree.front().name==L"mxGraphModel") return Diagram(tree,0,tree.size(),pages.emplace_back());
        if (tree.front().name!=L"mxfile") return false;
        size_t budget=16u<<20;
        for (size_t i=1;i<tree.size();) {
            if (tree[i].name!=L"diagram" || tree[i].parent!=0) { ++i; continue; }
            if (stop() || pages.size()>=48) return false;
            size_t end=i+1;
            while (end<tree.size() && tree[end].parent>=int(i)) ++end;
            auto& page=pages.emplace_back();
            page.title=Label(tree[i].Get(L"name"));
            if (end>i+1) {
                if (!Diagram(tree,i+1,end,page)) return false;
            } else {
                std::string expanded;
                Tree inner;
                if (!Decode(tree[i].text,expanded,budget)) return false;
                budget-=expanded.size();
                if (!ParseXml(expanded,inner,stop) || !Diagram(inner,0,inner.size(),page)) return false;
            }
            i=end;
        }
        return !pages.empty();
    }
};

class VectorView final : public Previewer {
    std::shared_ptr<Document> document_;
    size_t page_=0;
    double zoom_=1;
    D2D1_POINT_2F pan_{}, last_{};
    void Show(size_t page) {
        page_=page;
        zoom_=1;
        pan_={};
        auto& p=document_->pages[page];
        String caption=p.count ? Format(L"%zu point%s · %zu segment%s · about %.2f km",p.count,p.count==1?L"":L"s",
                                      p.tracks.size(),p.tracks.size()==1?L"":L"s",p.km)
            : Format(L"Page %zu of %zu · %zu shape%s · %zu connector%s",page+1,document_->pages.size(),
                     p.boxes.size(),p.boxes.size()==1?L"":L"s",p.edges.size(),p.edges.size()==1?L"":L"s");
        if (p.skipped) caption+=Format(L" · %zu unsupported",p.skipped);
        host.SetStatus(caption);
        host.Invalidate();
        host.InfoChanged();
    }
public:
    using Previewer::Previewer;
    void Open(const FileInfo& f) override {
        host.SetContentSize(int(860*host.Scale()),int(600*host.Scale()));
        auto d=std::make_shared<Document>();
        Async([this,f,d] {
            try { if (!d->Load(f,[this]{return Cancelled();})) d->pages.clear(); }
            catch (...) { d->pages.clear(); }
        },[this,d] {
            if (d->pages.empty()) { host.Fail(L"Unsupported or incomplete drawing"); return; }
            document_=d;
            Show(0);
            SetReady();
        });
    }
    void Render(ID2D1DeviceContext* dc,const D2D1_RECT_F& rc) override {
        if (!document_) return;
        const auto& p=document_->pages[page_];
        const auto& th=host.GetTheme();
        ui::Painter paint(dc,th,host.DWrite());
        ComPtr<ID2D1SolidColorBrush> br;
        if (FAILED(dc->CreateSolidColorBrush(th.accent,&br))) return;
        const auto w=rc.right,h=rc.bottom;
        const auto scale=zoom_*std::min(std::max(1.f,w-72)/std::max(1e-7,p.right-p.left),
                                       std::max(1.f,h-112)/std::max(1e-7,p.bottom-p.top));
        auto screen=[&](XY a) {
            return D2D1::Point2F(w/2+pan_.x+float((a.x-(p.right+p.left)/2)*scale),
                                 h/2+pan_.y+float((a.y-(p.top+p.bottom)/2)*scale));
        };
        auto center=[&](int i) {
            const auto& a=p.boxes[i];
            return screen({(a.a.x+a.b.x)/2,(a.a.y+a.b.y)/2});
        };
        auto dot=[&](D2D1_POINT_2F pt,float radius) {
            dc->FillEllipse(D2D1::Ellipse(pt,radius,radius),br.Get());
        };
        for (auto& line:p.tracks) {
            auto start=screen(line.front()), last=start;
            // Collapse sub-pixel changes. Keep segment endpoints distinct.
            for (size_t i=1;i<line.size();++i) {
                auto curr=screen(line[i]);
                if (i+1<line.size() && abs(curr.x-last.x)+abs(curr.y-last.y)<1) continue;
                dc->DrawLine(last,curr,br.Get(),2.5f);
                last=curr;
            }
            dot(start,5);
            dot(last,4);
        }
        // Intersect the centre line with each outline. Drawing centre-to-centre
        // makes connectors show through translucent cards and obscure labels.
        auto radius=[&](int i,float dx,float dy) {
            const auto& box=p.boxes[i];
            const float x=std::abs(dx)/std::max(0.01f,float((box.b.x-box.a.x)*.5*scale));
            const float y=std::abs(dy)/std::max(0.01f,float((box.b.y-box.a.y)*.5*scale));
            return 1.f/(box.kind==Box::Oval?std::hypot(x,y):box.kind==Box::Diamond?x+y:std::max(x,y));
        };
        for (const auto& e:p.edges) {
            auto a=center(e.from),b=center(e.to);
            float dx=b.x-a.x,dy=b.y-a.y,len=std::hypot(dx,dy);
            if (len<1) continue;
            dx/=len; dy/=len;
            const auto start=radius(e.from,dx,dy),end=radius(e.to,dx,dy);
            len-=start+end;
            if (len<1) continue;
            a.x+=dx*start; a.y+=dy*start;
            b.x-=dx*end; b.y-=dy*end;
            dc->DrawLine(a,b,br.Get(),1.8f);
            if (e.arrow && len>12)
                for (float side:{-4.f,4.f})
                    dc->DrawLine(b,{b.x-8*dx-side*dy,b.y-8*dy+side*dx},br.Get(),2);
            if (!e.label.empty() && len>24) {
                float x=(a.x+b.x)/2,y=(a.y+b.y)/2;
                paint.Text(e.label,{x-65,y-28,x+65,y-6},12,th.text,1);
            }
        }
        ComPtr<IDWriteTextFormat> label;
        if (!p.boxes.empty() && SUCCEEDED(host.DWrite()->CreateTextFormat(th.uiFont,nullptr,
                DWRITE_FONT_WEIGHT_NORMAL,DWRITE_FONT_STYLE_NORMAL,DWRITE_FONT_STRETCH_NORMAL,
                float(std::clamp(scale*12.,10.,22.)),L"",&label))) {
            label->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            label->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        for (auto& b:p.boxes) {
            auto a=screen(b.a),z=screen(b.b);
            if (z.x<0 || z.y<0 || a.x>w || a.y>h) continue;
            D2D1_RECT_F rect{a.x,a.y,z.x,z.y};
            const float x=(a.x+z.x)/2,y=(a.y+z.y)/2;
            if (b.kind==Box::Oval) {
                auto oval=D2D1::Ellipse({x,y},(z.x-a.x)/2,(z.y-a.y)/2);
                br->SetColor(th.card);
                dc->FillEllipse(oval,br.Get());
                br->SetColor(th.accent);
                dc->DrawEllipse(oval,br.Get(),1.5f);
            } else if (b.kind==Box::Diamond) {
                D2D1_POINT_2F q[]={{x,a.y},{z.x,y},{x,z.y},{a.x,y}};
                ComPtr<ID2D1Factory> factory;
                dc->GetFactory(&factory);
                ComPtr<ID2D1PathGeometry> shape;
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(factory->CreatePathGeometry(&shape)) && SUCCEEDED(shape->Open(&sink))) {
                    sink->BeginFigure(q[0],D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLines(q+1,3);
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    if (SUCCEEDED(sink->Close())) {
                        br->SetColor(th.card); dc->FillGeometry(shape.Get(),br.Get());
                        br->SetColor(th.accent); dc->DrawGeometry(shape.Get(),br.Get(),1.5f);
                    }
                }
            } else if (b.kind!=Box::Text) {
                float radius=b.kind==Box::Round?8.f:0.f;
                paint.FillRound(rect,radius,th.card);
                paint.StrokeRound(rect,radius,b.kind==Box::Unsupported?th.textDim:th.accent,1.5f);
            }
            if (label && z.x-a.x>22 && z.y-a.y>10 && !b.label.empty()) {
                float inset=b.kind==Box::Diamond?(z.x-a.x)*.22f:b.kind==Box::Oval?(z.x-a.x)*.13f:5.f;
                rect.left+=inset; rect.right-=inset;
                br->SetColor(th.text);
                dc->DrawText(b.label.c_str(),UINT32(b.label.size()),label.Get(),rect,br.Get(),D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
        if (w>230 && h>110) {
            auto hint=p.count?L"Offline route":p.title.empty()?L"Diagram":p.title;
            hint+=L"   ·   "+std::to_wstring(int(zoom_*100))+L"%";
            if (document_->pages.size()>1) hint+=L"   ·   Right-click for pages";
            float width=std::min(w-24,paint.MeasureText(hint,13)+30);
            paint.Card({(w-width)/2,h-46,(w+width)/2,h-12});
            paint.Text(hint,{(w-width)/2+8,h-46,(w+width)/2-8,h-12},13,th.text,1);
        }
    }
    bool OnMouse(UINT msg,D2D1_POINT_2F pt,WPARAM wp) override {
        if (!document_) return false;
        if (msg==WM_LBUTTONDOWN) { last_=pt; return true; }
        if (msg==WM_LBUTTONDBLCLK) Show(page_);
        else if (msg==WM_MOUSEWHEEL) {
            double old=zoom_;
            zoom_=std::clamp(zoom_*pow(1.15,GET_WHEEL_DELTA_WPARAM(wp)/120.),.2,40.);
            auto rc=host.ContentRectPx();
            float factor=float(1-zoom_/old);
            pan_.x+=(pt.x-rc.right/(2*host.Scale())-pan_.x)*factor;
            pan_.y+=(pt.y-rc.bottom/(2*host.Scale())-pan_.y)*factor;
        } else if (msg==WM_MOUSEMOVE && (wp&MK_LBUTTON)) {
            pan_.x+=pt.x-last_.x; pan_.y+=pt.y-last_.y; last_=pt;
        } else return false;
        host.Invalidate();
        return true;
    }
    void BuildMenu(Menu& m) override {
        if (!document_) return;
        m.Add(1,L"Fit to window");
        if (document_->pages.size()>1) {
            auto& pages = m.Sub(Format(L"Page %zu of %zu", size_t(page_)+1, document_->pages.size()));
            for (size_t i=0;i<document_->pages.size();++i)
                pages.Add(UINT(i+2),Format(L"Page %zu",i+1)+L"  "+document_->pages[i].title,nullptr,true,page_==i);
        }
    }
    void OnMenu(UINT id) override {
        if (!document_) return;
        if (id==1) Show(page_);
        else if (id>=2 && id-2<document_->pages.size()) Show(id-2);
    }
    void BuildInfo(std::vector<InfoSection>& out) override {
        if (!document_) return;
        out.push_back({L"View",{{L"Controls",L"Wheel to zoom, drag to pan, double-click to fit."},
                               {L"Drawing",document_->pages[page_].count?L"Approximate distance, no map tiles.":L"Simplified shapes and straight connectors."}}});
    }
};
} // namespace

void RegisterDiagramPreviewers() {
    auto make=[](IHost& h) -> std::shared_ptr<Previewer> {return std::make_shared<VectorView>(h);};
    PreviewerDesc d{L"files.diagram",kPrioSpecific,
        [](const FileInfo& f){return !f.isDir && ExtIn(f.ext,{L"drawio",L"dio"});},make};
    d.category=L"Design files";
    d.exts=L"drawio dio";
    d.about=L"Offline Draw.io diagrams with common shapes and connectors. Right-click to switch pages, drag to move, wheel to zoom.";
    AddPreviewer(d);
    PreviewerDesc r{L"files.route",kPrioSpecific,
        [](const FileInfo& f){return !f.isDir && ExtIn(f.ext,{L"gpx",L"kml"});},make};
    r.category=L"Design files";
    r.exts=L"gpx kml";
    r.about=L"GPX and KML routes with separate segments and approximate distances. Drawn locally without online maps.";
    AddPreviewer(r);
}
} // namespace glimpse
