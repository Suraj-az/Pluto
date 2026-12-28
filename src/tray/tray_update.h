// Pluto - when Pluto looks for a new version of itself, and what Settings > About shows about it. The work is in
// core/app_update. The automatic check runs once a day and only tells; a person starts every update.
//
// Settings: update.auto [1]. History: update.last (local "YYYY-MM-DD HH:MM"), update.available ("version|size"),
// update.notified (the version the tray told about), update.pending (the version being installed).
#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace glimpse::tray::update {

enum class Step { Idle, Checking, Downloading, Installing };
struct State {
    Step step = Step::Idle;
    std::wstring version;          // a newer version ("" = none known)
    uint64_t size = 0, done = 0;   // its setup in bytes, and how much has arrived
    std::wstring error;            // why the last check or update ended, in plain words
    bool updating = false;         // ... and that it was an update, not a check
};

// Any thread.
State Now();
bool Supported();                  // this build has an update key
bool CanInstall();                 // PlutoSetup installed this copy
std::wstring LastCheck();          // "Last checked today at 14:05"; "" = never

// UI thread. changed: called from any thread after each change of the state; nullptr = no longer.
void Listen(std::function<void()> changed);
void Check();
void Install();
void Cancel();                     // until the download is complete

void Start();                      // resident start: says how the last update ended
void Tick(bool retry);             // daily check, optionally retried once after DNS recovers
void Announce();                   // kMsgFound arrived
constexpr unsigned kMsgFound = 0x8000 + 25;   // posted to the tray's owner window
constexpr unsigned kMsgRetryDns = 0x8000 + 26;

void SetForTest(const State& s);   // also counts as an installed copy with a key

} // namespace glimpse::tray::update
