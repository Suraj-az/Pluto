// Pluto "model" module - tool paths: what a 3D printer or a milling machine is told to do (G-code), as lines in space.
// Read only: nothing here talks to a machine or runs a command.
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace glimpse::model {

struct PathSeg {          // one straight move, as the graphics card reads it
    float a[3], b[3];
    uint16_t w, h;        // width and height of the line (half floats); 0 = a thin line of constant width on screen
    uint32_t rgba;
};
static_assert(sizeof(PathSeg) == 32);

struct Toolpath {
    struct Run {                       // moves of one part (Scene::parts), in the order of the program
        int part = 0;
        bool flat = false;             // plain colour, no light on it (travel, milling)
        std::vector<PathSeg> segs;
        std::vector<uint32_t> end;     // per step: how many of the moves belong to it and the steps before
        uint32_t count = 0;            // segs.size(), also once the moves are only on the graphics card
    };
    struct Step { float z = 0; uint32_t line = 0; };   // a layer, or a stretch of a milling program that ends at this line
    std::vector<Run> runs;
    std::vector<Step> steps;
    bool print = false;                // material is laid down: the steps are layers
    int travel = -1;                   // the part with the moves that do no work
};

inline bool IsPathExt(const std::wstring& e) {
    for (const wchar_t* x : {L"gcode", L"gco", L"bgcode", L"nc", L"ngc", L"cnc", L"tap"}) if (e == x) return true;
    return false;
}

} // namespace glimpse::model
