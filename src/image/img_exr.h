#pragma once
#include "core/previewer.h"
#include "core/thumbs.h"
#include <array>
#include <unordered_map>

namespace glimpse::img {
void RegisterExr();
bool ExrThumb(const std::wstring&, int, const std::function<bool()>&, thumbs::Pixels&);
namespace exr {
using Stop = std::function<bool()>;
struct Channel {
    std::string name;
    int type, offset;  // byte prefix for one pixel across planar channel rows
};
struct Part {
    int x=0,y=0,w=0,h=0,bpp=0,compression=-1,tw=0,th=0;
    std::string name;
    std::vector<Channel> channels;
    std::vector<uint64_t> chunks;
};
struct Layer {
    int part=0;
    std::wstring label;
    std::array<int,4> rgba{-1,-1,-1,-1};
    std::vector<int> channels;
    bool vector=false, depth=false;
    std::vector<std::array<int,4>> ranks;
    std::unordered_map<uint32_t,std::wstring> names;
};
struct Doc {
    std::wstring path;
    std::vector<Part> parts;
    std::vector<Layer> layers;
    bool multipart=false;
    uint64_t size=0, time=0;
};
struct Choice {
    int layer=0, channel=-1;
    uint32_t pick=0;
    int ev=0;
};
struct Frame {
    thumbs::Pixels pixels;
    std::vector<uint32_t> ids;
};
bool Read(const std::wstring&,Doc&,const Stop&);
bool Render(const Doc&,Choice,int,const Stop&,Frame&);
}
}
