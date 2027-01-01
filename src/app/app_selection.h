// Pluto - order the shell's fast item and slower navigation replies on the broker thread.
#pragma once

namespace glimpse::app {

// A key-up may cancel the pending lookup or close precisely the generation
// it opened. A later tap, a different item or a pin invalidates that lease.
struct PreviewPress {
    enum class End { Nothing, CancelLookup, Hide };
    unsigned tick = 0, selection = 0, generation = 0;
    void Opened(unsigned request, unsigned shown) {
        if (selection == request) generation = shown;
    }
    End Release(unsigned down, unsigned elapsed, unsigned request, unsigned shown, bool sameWindow) {
        if (!selection || tick != down) return End::Nothing;
        const auto started = *this;
        *this = {};
        if (elapsed < 500 || elapsed > 60000) return End::Nothing;
        if (!started.generation) return started.selection == request ? End::CancelLookup : End::Nothing;
        return sameWindow && started.generation == shown ? End::Hide : End::Nothing;
    }
};

struct SelectionRequests {
    enum class Result { Ignore, Failed, Act, UpdateList };
    unsigned id = 0;
    bool follow = false, pending = false, finished = true;

    // A navigation hint is advisory. It must not turn a deliberate Space (including
    // a request to close) into a passive refresh. New deliberate presses still win.
    bool Begin(bool passive) {
        if (passive && pending && !follow) return false;
        ++id;
        if (!id) ++id;
        follow = passive;
        pending = true;
        finished = false;
        return true;
    }

    Result Receive(unsigned request, bool valid, bool grid, bool complete) {
        if (request != id || finished) return Result::Ignore;
        finished = complete || !valid;
        if (valid && grid && !complete) return Result::Ignore;
        const bool first = pending;
        pending = false;
        if (!valid) return first ? Result::Failed : Result::Ignore;
        return first ? Result::Act : Result::UpdateList;
    }

    void Cancel() { pending = false; finished = true; }
};

} // namespace glimpse::app
