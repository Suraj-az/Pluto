// Read a bounded EXR header, then one scanline block or tile at a time.
// The project module already provides streaming DEFLATE and a bounded JSON parser.
#ifdef GLIMPSE_WITH_PROJECT
#include "img_exr.h"
#include "project/proj_io.h"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <map>
#include <DirectXPackedVector.h>
#include <emmintrin.h>

namespace glimpse::img::exr {
namespace {
struct File {
    HANDLE h;
    uint64_t size=0, time=0;
    explicit File(const std::wstring& path) {
        h=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        if (h!=INVALID_HANDLE_VALUE && GetFileInformationByHandle(h,&info)) {
            size=(uint64_t(info.nFileSizeHigh)<<32)|info.nFileSizeLow;
            time=(uint64_t(info.ftLastWriteTime.dwHighDateTime)<<32)|info.ftLastWriteTime.dwLowDateTime;
        }
    }
    ~File() { if (h!=INVALID_HANDLE_VALUE) CloseHandle(h); }
    bool Read(uint64_t at,void* dst,size_t n) const {
        return at<=size && n<=size-at && proj::ReadFileRange(h,at,dst,n);
    }
};
int32_t I(const char* p) { int32_t v; memcpy(&v,p,4); return v; }
bool Str(std::string_view& s,std::string& out) {
    size_t n=s.find('\0');
    if (n>255) return false;
    out.assign(s.data(),n);
    s.remove_prefix(n+1);
    return true;
}

struct Meta { std::string name, manifest; };
std::wstring Lower(std::string_view s) { return ToLower(proj::W(s)); }
void Groups(Doc& doc,int index,const std::map<std::string,Meta>& metadata) {
    auto& part=doc.parts[index];
    std::map<std::string,Layer> passes;
    for (int i=0;i<int(part.channels.size());++i) {
        const auto& name=part.channels[i].name;
        auto dot=name.rfind('.');
        auto key=dot==name.npos ? std::string() : name.substr(0,dot);
        auto component=Lower(name.substr(dot+1));
        // A root Z, motion or ID pass must never replace the blue channel.
        if (key.empty() && component!=L"r" && component!=L"g" && component!=L"b" && component!=L"a" &&
            component!=L"red" && component!=L"green" && component!=L"blue" && component!=L"alpha") key=name;
        auto& pass=passes[key];
        pass.part=index;
        pass.channels.push_back(i);
        int c=component==L"r"||component==L"red"||component==L"x"?0:
              component==L"g"||component==L"green"||component==L"y"?1:
              component==L"b"||component==L"blue"||component==L"z"?2:
              component==L"a"||component==L"alpha"?3:-1;
        if (c>=0) pass.rgba[c]=i;
        if (component==L"x") pass.vector=true;
    }
    // Metadata is authoritative. Recognise common unlabeled sequences as
    // well, but never treat an unnumbered display RGB pass as ID data.
    std::map<std::string,std::string> sets;
    for (auto& [k,m]:metadata) if (!m.name.empty()) sets[m.name]=m.manifest;
    for (auto& [key,l]:passes) if (key.ends_with("00") && Lower(key).find(L"crypto")!=std::wstring::npos)
        sets.try_emplace(key.substr(0,key.size()-2));
    std::wstring prefix=doc.multipart? (part.name.empty()?L"Part "+std::to_wstring(index+1):proj::W(part.name))+L" / ":L"";
    // Match passes by their original names, including the part, even if the next
    // frame adds a pass, reorders parts or calls a separate named layer "Beauty".
    // Hex keeps arbitrary EXR strings out of the line-oriented sequence manifest.
    auto identity=[&](const std::string& key, bool ids) {
        std::wstring token=ids?L"c":L"p";
        if (doc.multipart && part.name.empty()) token+=std::to_wstring(index);
        for (std::string_view field:{std::string_view(part.name),std::string_view(key)}) {
            token+=L"-";
            for (unsigned char c:field) {
                constexpr wchar_t hex[]=L"0123456789abcdef";
                token+=hex[c>>4]; token+=hex[c&15];
            }
        }
        return token;
    };
    // PXR24 is lossy for FLOAT ID bits and cannot give reliable names.
    if (part.compression==5) sets.clear();
    for (const auto& [name,manifest]:sets) {
        Layer group;
        group.part=index;
        group.label=prefix+proj::W(name);
        group.key=identity(name,true);
        for (int rank=0;rank<64;++rank) {
            auto it=passes.find(name+(rank<10?"0":"")+std::to_string(rank));
            if (it==passes.end()) break;
            auto rgba=it->second.rgba;
            if (std::any_of(rgba.begin(),rgba.end(),[&](int c) { return c<0 || part.channels[c].type!=2; })) break;
            group.ranks.push_back(rgba);
            passes.erase(it);
        }
        if (group.ranks.empty()) continue;
        // Some writers also include an ordinary RGB preview of the ID map.
        // Keep it independently selectable alongside the interactive ranks.
        if (passes.contains(name)) group.label+=L" (IDs)";
        proj::Json names;
        if (!manifest.empty() && proj::ParseJson(manifest,names,4)) {
            for (auto& [key,value]:names.obj) {
                uint32_t id=0;
                if (group.names.size()>=50000) break;
                if (value.s.size()!=8 || key.size()>1024 ||
                    std::from_chars(value.s.data(),value.s.data()+8,id,16).ptr!=value.s.data()+8) continue;
                unsigned exp=(id>>23)&255;
                if (!exp || exp==255) id^=1u<<23;
                group.names.emplace(id,proj::W(key));
            }
        }
        doc.layers.push_back(std::move(group));
    }
    for (auto& [key,l]:passes) {
        auto& rgb=l.rgba;
        bool color=rgb[0]>=0 && rgb[1]>=0 && rgb[2]>=0;
        l.label=prefix+(key.empty()?(color?L"Beauty":proj::W(part.channels[l.channels[0]].name)):proj::W(key));
        l.key=identity(key,false);
        if (!key.empty() && key=="Beauty" && passes.contains("")) l.label+=L" (layer)";
        auto low=ToLower(l.label);
        l.depth=!color && (low==L"z" || low.ends_with(L".z") || low.ends_with(L" / z") || low.find(L"depth")!=low.npos);
        l.vector=color && (l.vector || low.find(L"normal")!=low.npos);
        if (!color) rgb={l.channels[0],l.channels[0],l.channels[0],-1};
        doc.layers.push_back(std::move(l));
    }
}

bool Header(std::string_view& s,Doc& doc,int index,bool readNames) {
    Part p;
    std::map<std::string,Meta> meta;
    int count=-1;
    for (int a=0;;++a) {
        std::string name,type;
        if (a>4096 || !Str(s,name)) return false;
        if (name.empty()) break;
        if (!Str(s,type) || s.size()<4) return false;
        auto n=uint32_t(I(s.data())); s.remove_prefix(4);
        if (n>s.size()) return false;
        auto v=s.substr(0,n); s.remove_prefix(n);
        auto b=v.data();
        if (name=="dataWindow" && n==16) {
            p.x=I(b); p.y=I(b+4);
            int64_t w=int64_t(I(b+8))-p.x+1,h=int64_t(I(b+12))-p.y+1;
            if (w<1 || w>65536 || h<1 || h>65536 || w*h>256000000) return false;
            p.w=int(w); p.h=int(h);
        } else if (name=="compression" && n==1) p.compression=uint8_t(*b);
        else if (name=="name" && n<=255) p.name=v;
        else if (name=="chunkCount" && n==4) count=I(b);
        else if (name=="type" && v!="scanlineimage" && v!="tiledimage") return false;
        else if (name=="tiles" && n==9) {
            p.tw=I(b); p.th=I(b+4);
            if (p.tw<1 || p.th<1 || p.tw>8192 || p.th>8192 || (doc.multipart && (b[8]&15))) return false;
        } else if (name=="channels") {
            if (!p.channels.empty()) return false;
            while (!v.empty()) {
                std::string key;
                if (!Str(v,key)) return false;
                if (key.empty()) break;
                if (v.size()<16 || p.channels.size()>=512) return false;
                int t=I(v.data());
                if (t<0 || t>2 || I(v.data()+8)!=1 || I(v.data()+12)!=1) return false;
                p.channels.push_back({key,t,p.bpp});
                p.bpp+=t==1?2:4;
                v.remove_prefix(16);
            }
        } else if (name.starts_with("cryptomatte/")) {
            auto j=name.rfind('/');
            if (meta.size()>64) return false;
            auto& m=meta[name.substr(0,j)];
            if (name.substr(j)=="/name" && n<256) m.name=v;
            if (readNames && name.substr(j)=="/manifest" && n<=(2u<<20)) m.manifest=v;
        }
    }
    if (!p.w || !p.h || !p.bpp || p.compression<0) return false;
    // A multipart file can mix codecs. Its per-part chunk count lets us skip an
    // unsupported part's table without losing independently readable passes.
    if (p.compression>5) {
        if (!doc.multipart || count<=0 || count>131072) return false;
        p.chunks.resize(size_t(count));
        doc.parts.push_back(std::move(p));
        return true;
    }
    uint64_t chunks=p.tw ? uint64_t((p.w+p.tw-1)/p.tw)*((p.h+p.th-1)/p.th) :
                           (p.compression==4?(p.h+31)/32:p.compression>=3?(p.h+15)/16:p.h);
    if (!chunks || chunks>131072 || (doc.multipart && int(chunks)!=count)) return false;
    p.chunks.resize(size_t(chunks));
    doc.parts.push_back(std::move(p));
    Groups(doc,index,meta);
    return doc.layers.size()<=512;
}

#include "img_exr_piz.h"

// InflateRaw consumes the DEFLATE payload only. Verify the wrapper as well
// so damaged pixels cannot silently turn into different Cryptomatte IDs.
bool InflateBlock(const std::vector<uint8_t>& bytes,std::string& tmp,size_t need) {
    const size_t n=bytes.size();
    tmp.clear();
    if (n<6 || (bytes[0]&15)!=8 || (bytes[0]>>4)>7 || (bytes[1]&32) || ((bytes[0]<<8)|bytes[1])%31 ||
        !proj::InflateRaw(bytes.data()+2,n-6,tmp,need) || tmp.size()!=need) return false;
    uint32_t a=1,b=0;
    for (size_t start=0;start<need;start+=5552) {
        size_t end=std::min(need,start+5552);
        for (size_t i=start;i<end;++i) { a+=uint8_t(tmp[i]); b+=a; }
        a%=65521; b%=65521;
    }
    return b==uint32_t(bytes[n-4]*256+bytes[n-3]) && a==uint32_t(bytes[n-2]*256+bytes[n-1]);
}

// PXR24 stores a row of deltas as byte planes. Float channels omit the
// low eight bits. Keep the raw uncompressed block exception shared with ZIP.
bool Pxr(const Part& p,int width,int height,const std::vector<uint8_t>& bytes,std::string& raw,std::string& tmp) {
    int stride=0;
    for (auto& c:p.channels) stride+=c.type==1?2:c.type==2?3:4;
    size_t need=size_t(width)*height*stride;
    if (!InflateBlock(bytes,tmp,need)) return false;
    auto src=reinterpret_cast<const unsigned char*>(tmp.data());
    char* dst=raw.data();
    for (int y=0;y<height;++y) for (auto& c:p.channels) {
        int n=c.type==1?2:c.type==2?3:4;
        uint32_t sum=0;
        for (int x=0;x<width;++x) {
            uint32_t delta=0;
            for (int k=0;k<n;++k) delta=(delta<<8)|src[x+k*width];
            sum+=c.type==2?delta<<8:delta;
            int len=c.type==1?2:4;
            memcpy(dst,&sum,len); dst+=len;
        }
        src+=n*width;
    }
    return true;
}

// OpenEXR ZIP and RLE first difference the even and odd bytes. Undo the
// prefix sum in 16-byte lanes before interleaving, bounded by one chunk.
bool Unpack(int mode,const std::vector<uint8_t>& bytes,std::string& raw,std::string& tmp) {
    const auto n=bytes.size(), size=raw.size();
    if (n==size) { memcpy(raw.data(),bytes.data(),n); return true; }
    tmp.clear();
    if (mode==1) {
        for (size_t pos=0;pos<n;) {
            int run=int8_t(bytes[pos++]);
            size_t k=run<0?-run:run+1;
            if (k>size-tmp.size() || pos==n) return false;
            if (run<0) {
                if (k>n-pos) return false;
                tmp.append(reinterpret_cast<const char*>(bytes.data()+pos),k); pos+=k;
            } else tmp.append(k,char(bytes[pos++]));
        }
    } else {
        if (!mode || !InflateBlock(bytes,tmp,size)) return false;
    }
    if (tmp.size()!=size) return false;
    auto ptr=reinterpret_cast<unsigned char*>(tmp.data());
    size_t i=0;
    unsigned char last=128;
    for (;i+16<=size;i+=16) {
        auto a=_mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr+i));
        a=_mm_sub_epi8(a,_mm_set1_epi8(char(128)));
        a=_mm_add_epi8(a,_mm_slli_si128(a,1)); a=_mm_add_epi8(a,_mm_slli_si128(a,2));
        a=_mm_add_epi8(a,_mm_slli_si128(a,4)); a=_mm_add_epi8(a,_mm_slli_si128(a,8));
        a=_mm_add_epi8(a,_mm_set1_epi8(char(last)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(ptr+i),a);
        last=ptr[i+15];
    }
    for (;i<size;++i) last=ptr[i]=uint8_t(last+ptr[i]-128);
    for (size_t k=0;k<size/2;++k) { raw[k*2]=ptr[k]; raw[k*2+1]=ptr[size/2+k]; }
    return true;
}
} // namespace

bool Read(const std::wstring& path,Doc& doc,const Stop& stop,bool readNames) {
    File file(path);
    if (file.size<16 || stop()) return false;
    std::string header(size_t(std::min<uint64_t>(file.size,128u<<10)),0);
    if (!file.Read(0,header.data(),header.size()) || I(header.data())!=20000630) return false;
    int flags=I(header.data()+4);
    if ((flags&255)!=2 || (flags&~0x1602)) return false;
    doc.multipart=(flags&4096)!=0;
    doc.path=path; doc.size=file.size; doc.time=file.time;
    // Most single-part headers are tiny. Only grow for large attribute
    // lists and manifests, with a total limit across all parts.
    auto parse=[&]() -> uint64_t {
        std::string_view s(header);
        s.remove_prefix(8);
        do {
            if (stop() || doc.parts.size()>=32 || !Header(s,doc,int(doc.parts.size()),readNames)) return 0;
        } while (doc.multipart && !s.empty() && s.front());
        if (doc.multipart && s.empty()) return 0;
        return header.size()-s.size()+doc.multipart;
    };
    uint64_t pos=parse();
    if (!pos && !stop() && file.size>header.size()) {
        doc.parts.clear(); doc.layers.clear();
        auto first=header.size();
        header.resize(size_t(std::min<uint64_t>(file.size,4u<<20)));
        if (!file.Read(first,header.data()+first,header.size()-first)) return false;
        pos=parse();
    }
    if (!pos) return false;
    for (auto& p:doc.parts) {
        size_t bytes=p.chunks.size()*8;
        if (!file.Read(pos,p.chunks.data(),bytes)) return false;
        pos+=bytes;
    }
    auto priority=[](const Layer& l) {
        auto name=ToLower(l.label);
        if (name==L"beauty" || name.ends_with(L"combined") || name.ends_with(L"beauty")) return 0;
        if (!l.ranks.empty()) return 1;
        return 2;
    };
    std::stable_sort(doc.layers.begin(),doc.layers.end(),[&](auto& a,auto& b) { return priority(a)<priority(b); });
    return !doc.layers.empty();
}

SIZE RenderSize(int width,int height,int edge) {
    double scale=std::min(1.,double(std::clamp(edge,1,4096))/std::max(width,height));
    scale=std::min(scale,std::sqrt(4194304./(double(width)*height)));
    return {std::max(1,int(width*scale+.5)),std::max(1,int(height*scale+.5))};
}

bool Render(const Doc& doc,Choice q,int px,const Stop& stop,Frame& out) {
    auto& l=doc.layers.at(q.layer);
    auto& p=doc.parts[l.part];
    if (q.channel>=int(p.channels.size()) || stop()) return false;
    File file(doc.path);
    if (file.size!=doc.size || file.time!=doc.time || stop()) return false;
    const bool crypto=!l.ranks.empty();
    const auto size=RenderSize(p.w,p.h,px);
    auto& pic=out.pixels;
    int w=pic.w=size.cx,h=pic.h=size.cy;
    pic.bgra.resize(size_t(w)*h*4);
    if (!q.pixelsOnly && crypto && !q.pick) out.ids.resize(size_t(w)*h);
    bool depth=q.channel<0 && l.depth;
    const bool light=!crypto && !depth && !l.vector && q.channel<0, one=!crypto && q.channel>=0;
    // Playback has fixed exposure. Convert each row directly, saving three floats
    // per pixel and two full-frame passes on every decoder thread.
    const bool direct=light && q.pixelsOnly && !q.autoEv && !q.ev;
    std::vector<float> values(direct || crypto || (l.vector && !one)?0:size_t(w)*h*(light?3:1));
    float lo=FLT_MAX,hi=0;
    auto rgba=l.rgba;
    if (q.channel>=0) rgba={q.channel,q.channel,q.channel,-1};
    pic.alpha=!crypto && rgba[3]>=0;
    auto val=[](float x) { return uint8_t(!(x>0)?0:x>=1.f?255:x*255+.5f); };
    std::string raw,tmp;
    std::vector<uint8_t> data;
    std::vector<bool> seen(p.chunks.size());
    const int tw=p.tw?p.tw:p.w,th=p.th?p.th:p.compression==4?32:p.compression>=3?16:1,nx=(p.w+tw-1)/tw;
    auto bound=[](int pos,int total,int dst) { return int((int64_t(pos)*dst+total-1)/total); };
    for (auto off:p.chunks) {
        if (stop()) return false;
        char block[24];
        int len=(doc.multipart?4:0)+(p.tw?20:8);
        if (!file.Read(off,block,len) || (doc.multipart && I(block)!=l.part)) return false;
        char* hdr=block+(doc.multipart?4:0);
        int bx=0,by=0;
        if (p.tw) {
            int tx=I(hdr),ty=I(hdr+4);
            if (tx<0 || tx>=nx || ty<0 || ty>=(p.h+th-1)/th || I(hdr+8) || I(hdr+12)) return false;
            bx=tx*tw; by=ty*th;
        } else {
            auto y=int64_t(I(hdr))-p.y;
            if (y<0 || y>=p.h || y%th) return false;
            by=int(y);
        }
        size_t slot=size_t(by/th)*nx+bx/tw;
        if (seen[slot]) return false;
        seen[slot]=true;
        int dx=std::min(tw,p.w-bx),dy=std::min(th,p.h-by);
        int x0=bound(bx,p.w,w),x1=bound(bx+dx,p.w,w),y0=bound(by,p.h,h),y1=bound(by+dy,p.h,h);
        if (x0==x1 || y0==y1) continue;
        size_t need=size_t(dx)*dy*p.bpp;
        int bytes=I(block+len-4);
        if (need>(256u<<20) || bytes<=0 || size_t(bytes)>need) return false;
        raw.resize(need); data.resize(bytes);
        if (!file.Read(off+len,data.data(),bytes)) return false;
        if (p.compression==4 && data.size()!=need) {
            if (!Piz(p,dx,dy,data,raw,stop)) return false;
        } else if (p.compression==5 && data.size()!=need) {
            if (!Pxr(p,dx,dy,data,raw,tmp)) return false;
        } else if (!Unpack(p.compression,data,raw,tmp)) return false;
        for (int y=y0;y<y1;++y) {
            if (stop()) return false;
            int row=int(int64_t(y)*p.h/h)-by;
            auto line=raw.data()+size_t(row)*dx*p.bpp;
            for (int x=x0;x<x1;++x) {
                int u=int(int64_t(x)*p.w/w)-bx;
                auto address=[&](int c) { auto& ch=p.channels[c]; return line+ch.offset*dx+u*(ch.type==1?2:4); };
                auto read=[&](int c) -> float {
                    auto a=address(c);
                    if (p.channels[c].type==1) {
                        uint16_t bits; memcpy(&bits,a,2);
                        return DirectX::PackedVector::XMConvertHalfToFloat(bits);
                    }
                    return p.channels[c].type==2?std::bit_cast<float>(I(a)):float(uint32_t(I(a)));
                };
                size_t i=size_t(y)*w+x;
                auto dst=pic.bgra.data()+i*4;
                dst[3]=255;
                if (crypto) {
                    if (q.pick) {
                        float coverage=0;
                        for (auto& pair:l.ranks) {
                            if (uint32_t(I(address(pair[0])))==q.pick) coverage+=read(pair[1]);
                            if (uint32_t(I(address(pair[2])))==q.pick) coverage+=read(pair[3]);
                        }
                        dst[0]=dst[1]=dst[2]=val(coverage);
                    } else {
                        auto first=l.ranks.front();
                        auto id=read(first[1])>0?uint32_t(I(address(first[0]))):0;
                        if (!out.ids.empty()) out.ids[i]=id;
                        auto hash=id*0x9e3779b9u;
                        hash^=hash>>16;
                        for (int j=0;j<3;++j) dst[j]=id?uint8_t(48+((hash>>(8*j))&191)):0;
                    }
                } else if (depth) {
                    float z=read(rgba[0]);
                    values[i]=z;
                    if (z>0 && z<1e25f) { lo=std::min(lo,z); hi=std::max(hi,z); }
                } else if (one) {
                    values[i]=read(rgba[0]);
                } else {
                    float alpha=pic.alpha ? std::clamp(read(rgba[3]),0.f,1.f):1.f;
                    dst[3]=val(alpha);
                    for (int j=0;j<3;++j) {
                        float v=read(rgba[j]);
                        if (direct) dst[2-j]=val(range::Light(alpha>0?v/alpha:0,1.f,q.soft)*(dst[3]/255.f));
                        else if (light) values[i*3+j]=alpha>0?v/alpha:0;
                        else dst[2-j]=val(std::clamp(v*.5f+.5f,0.f,1.f)*alpha);
                    }
                }
            }
        }
    }
    if (!values.empty()) {
        auto& s=out.levels;
        s.min=FLT_MAX; s.max=-FLT_MAX;
        double total=0,glow=0;
        uint64_t lit=0;
        for (size_t i=0;i<values.size();++i) {
            const float v=values[i];
            if (!std::isfinite(v) || std::abs(v)>=1e25f) { ++s.none; continue; }   // renderers write 1e30 where there is nothing
            s.min=std::min<double>(s.min,v); s.max=std::max<double>(s.max,v); total+=v; ++s.count;
            if (light && i%3==0) {
                const float y=.2126f*v+.7152f*values[i+1]+.0722f*values[i+2];
                if (y>0 && y<1e25f) { glow+=std::log(double(y)); ++lit; }
            }
        }
        if (s.count) s.mean=total/double(s.count); else s.min=s.max=0;
        s.glow=lit?float(std::exp(glow/double(lit))):0;
    }
    if (light && !direct) {
        out.ev=q.autoEv?range::AutoExposure(out.levels):q.ev;
        const float gain=std::exp2(float(out.ev));
        for (size_t i=0;i<size_t(w)*h;++i) {
            auto dst=pic.bgra.data()+i*4;
            for (int j=0;j<3;++j) dst[2-j]=val(range::Light(values[i*3+j],gain,q.soft)*(dst[3]/255.f));
        }
    }
    if (one) {
        auto drawn=values;
        for (auto& v:drawn) if (!(std::abs(v)<1e25f)) v=std::numeric_limits<float>::quiet_NaN();
        range::Percentiles(drawn,out.levels);
        const bool plain=out.levels.min>=0 && out.levels.max<=1;
        out.how=q.chosen?q.how:plain?range::Stretch::Stored:range::Stretch::Middle;
        out.curve=range::MakeCurve(out.levels,out.how,0,1);
        for (size_t i=0;i<values.size();++i) {
            auto dst=pic.bgra.data()+i*4;
            dst[0]=dst[1]=dst[2]=drawn[i]==drawn[i]?val(out.curve(drawn[i])):0;
        }
    }
    if (depth) for (size_t i=0;i<values.size();++i) {
        auto z=values[i];
        auto gray=val(z>0 && z<=hi ? hi>lo?(hi-z)/(hi-lo):1.f:0.f);
        auto dst=pic.bgra.data()+i*4;
        dst[0]=dst[1]=dst[2]=gray;
    }
    return !stop();
}
} // namespace glimpse::img::exr
#endif
