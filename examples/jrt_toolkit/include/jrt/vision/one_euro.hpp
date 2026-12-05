// =============================================================================
// jrt/vision/one_euro.hpp   1-Euro filter (Casiez, Roussel, Vogel, CHI 2012)
// =============================================================================
// Adaptive low-pass for noisy real-time signals: smooths hard when the signal
// is slow (kills jitter) and opens its cutoff when the signal moves fast
// (kills lag). Used here on per-track range so an overlay's distance readout
// is steady without trailing a closing object.
//   min_cutoff (Hz): lower = more smoothing at rest
//   beta           : speed coupling; higher = less lag in motion
//   dcutoff (Hz)   : cutoff of the derivative estimate
// =============================================================================
#pragma once
#include <cmath>

namespace jrt::vision {

struct OneEuro {
    float min_cutoff = 1.0f, beta = 0.0f, dcutoff = 1.0f;
    bool init = false;
    float x_prev = 0.f, dx_prev = 0.f;

    static float alpha(float cutoff, float dt) {
        const float tau = 1.0f / (6.28318530718f * (cutoff > 1e-6f ? cutoff : 1e-6f));
        return 1.0f / (1.0f + tau / dt);
    }
    void reset() { init = false; }
    float filter(float x, float dt) {
        if (!(dt > 0.f)) dt = 1e-3f;
        if (!init) {
            init = true;
            x_prev = x;
            dx_prev = 0.f;
            return x;
        }
        const float dx = (x - x_prev) / dt;
        const float ad = alpha(dcutoff, dt);
        const float edx = ad * dx + (1.f - ad) * dx_prev;
        const float a = alpha(min_cutoff + beta * std::fabs(edx), dt);
        const float xf = a * x + (1.f - a) * x_prev;
        x_prev = xf;
        dx_prev = edx;
        return xf;
    }
};

}  // namespace jrt::vision
