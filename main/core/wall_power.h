#pragma once
#include <math.h>

namespace wall_power {
inline bool valid(bool enabled, float in1, float ac1, float in2, float ac2)
{
    return enabled && isfinite(in1) && isfinite(in2) &&
           isfinite(ac1) && isfinite(ac2) &&
           in1 >= 5 && in2 >= 5 && ac1 >= in1 && ac2 >= in2 &&
           in2 >= in1 + 15 && ac2 > ac1 && ac1 < 5000 && ac2 < 5000;
}

inline float estimate(float input_w, bool enabled, float in1, float ac1,
                      float in2, float ac2)
{
    if (!isfinite(input_w) || input_w <= 0) return 0;
    if (!valid(enabled, in1, ac1, in2, ac2)) return input_w;
    // Two-point calibration; extrapolate only a small distance. Outside the
    // measured range keep the nearest point's ratio instead of inventing a
    // potentially unbounded wall-power estimate.
    if (input_w < in1) return input_w * ac1 / in1;
    if (input_w > in2) return input_w * ac2 / in2;
    return ac1 + (input_w - in1) * (ac2 - ac1) / (in2 - in1);
}
} // namespace wall_power
