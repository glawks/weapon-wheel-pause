// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 glawks
// Match OpenRAC's native keyboard-mouse Quick Select's direction, dead zone and
// stick encoding (sdk-v1.42.0, port/game/common/keyboard_mouse/kbm.hpp).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace gc_weapon_wheel {
class MouseWheelPointer {
    float x_ = 0.f, y_ = 0.f;
    std::uint32_t last_tick_ = 0;
    bool sampled_ = false;

    static std::uint8_t axis_byte(float v) {
        if (v == 0.f) return 0x80;
        const float distance = 49.f + 75.f * std::min(std::fabs(v), 1.f);
        return static_cast<std::uint8_t>(std::clamp(
            std::round(127.f + std::copysign(distance, v)), 0.f, 255.f));
    }
public:
    void reset() { x_ = y_ = 0.f; sampled_ = false; }
    // The port can read the pad several times within one input tick.
    void sample(std::uint32_t tick, float dx, float dy, float dead_zone,
                bool keyboard_direction = false) {
        // Explicit keyboard input wins immediately, even over a previously
        // selected mouse direction. Consume this tick's motion so repeated
        // pad polls cannot reapply it behind the keyboard's back.
        if (keyboard_direction) {
            x_ = y_ = 0.f;
            last_tick_ = tick;
            sampled_ = true;
            return;
        }
        if (sampled_ && tick == last_tick_) return;
        last_tick_ = tick;
        sampled_ = true;
        if (!std::isfinite(dx) || !std::isfinite(dy)) return;
        x_ += dx;
        y_ += dy;
        const float length = std::hypot(x_, y_);
        const float limit = 2.f * std::max(dead_zone, 1.f);
        if (!std::isfinite(length)) { x_ = y_ = 0.f; return; }
        if (length > limit) { x_ *= limit / length; y_ *= limit / length; }
    }
    // No mouse direction yet: preserve the keyboard/controller's existing stick.
    bool stick(float dead_zone, std::uint8_t& x, std::uint8_t& y) const {
        const float length = std::hypot(x_, y_);
        if (length <= dead_zone || length == 0.f) return false;
        x = axis_byte(x_ / length);
        y = axis_byte(y_ / length);
        return true;
    }
};
}
