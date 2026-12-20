#pragma once
#include <string>
#include <vector>
namespace glimpse::tray::components {
struct Item {
    std::wstring name, purpose, status, path;
    bool system=false, ok=false;
};
struct State {
    std::vector<Item> items;
    bool repairable=false, verified=false;
    int issues=0;
};
// Worker only. Regular inspection does no hashing and never starts a tool.
State Inspect(bool verify);
std::wstring Repair(const std::wstring& package);
void Housekeeping();
bool InstalledCopy();   // PlutoSetup installed the running Pluto
}
