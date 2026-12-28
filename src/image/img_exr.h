#pragma once
#include "core/previewer.h"
#include "core/thumbs.h"
#include "img_range.h"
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
    std::wstring label, key; // display name and stable, manifest-safe identity across frames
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
    bool autoEv=false, soft=false;
    range::Stretch how=range::Stretch::Auto;   // of one channel; until one is chosen, numbers from 0 to 1 stay as they are
    bool chosen=false;
    bool pixelsOnly=false; // playback needs no pick buffer or automatic exposure analysis
};
struct Frame {
    thumbs::Pixels pixels;
    std::vector<uint32_t> ids;
    range::Levels levels;     // of the numbers drawn, not for ID maps
    range::Curve curve;       // of one channel
    int ev=0;
    range::Stretch how=range::Stretch::Auto;
};
// Share the exact rounding and working-set caps with the sequence cache.
SIZE RenderSize(int width, int height, int edge);
bool Read(const std::wstring&,Doc&,const Stop&,bool readNames=true);
bool Render(const Doc&,Choice,int,const Stop&,Frame&);
}
}
