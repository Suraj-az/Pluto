#pragma once

namespace glimpse {

// Optional worker-local diagnostics for --broker-bench. All times are in
// milliseconds. Show and target creation can nest, so do not add them up.
struct PaintTiming {
    double showAt = -1, showDuration = -1;
    double titleSetup = 0, canvasSetup = 0;
    double paintAt = -1, endDraw = -1, submittedAt = -1;
};

} // namespace glimpse
