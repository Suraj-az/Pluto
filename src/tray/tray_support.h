#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace glimpse::tray::support {
struct Logs {
    int files=0, old=0, reports=0, dumps=0;
    uint64_t bytes=0, reclaimable=0;
    std::wstring dir, original, summary, feedback;
    bool incomplete=false;
};
struct Section { std::wstring title, text; };
struct Report {
    std::vector<Section> sections;
    bool sensitive=false;
    std::wstring CopyText() const;
};
enum class Cleanup { None, Logs, Crashes };
std::vector<std::wstring> Areas();
const wchar_t* Level(int level);
Logs Scan(Cleanup operation = Cleanup::None);
Report Collect(const Logs& logs, int area, bool raw);
}
