// Pluto - the setup's confetti, also in Pluto itself: the "Confetti" shortcut (fun.confetti, Settings > Keyboard
// shortcuts) uses the foreground monitor. One implementation for both: PlutoSetup compiles src/setup/setup_confetti.cpp
// directly, Pluto.exe through this file (build.ps1 compiles src/ui/*.cpp; the setup build only takes ui.cpp).
#include "setup/setup_confetti.cpp"
#pragma comment(lib, "dcomp.lib")
