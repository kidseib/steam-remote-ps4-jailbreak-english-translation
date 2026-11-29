#pragma once

#include <cstdint>

namespace steamlink {

struct TouchContact {
    bool active = false;
    std::uint8_t id = 0;
    int x = 0, y = 0;
    bool multiple = false;
};

struct TouchpadMotion {
    int dx = 0, dy = 0;
    bool tap = false;
    int wheel = 0;
    bool right_click = false;
};

class TouchpadMouse {
public:
    TouchpadMotion update(TouchContact contact, std::uint64_t now, bool enabled,
                         bool pressed, int sensitivity) {
        if (!enabled || pressed) {
            previous_ = {};
            two_fingers_ = false;
            blocked_ = contact.active;
            return {};
        }
        if (blocked_) {
            blocked_ = contact.active;
            return {};
        }
        if (contact.multiple || two_fingers_) {
            if (!contact.active) {
                const bool right_click = two_fingers_ && !moved_ && now - started_ <= 180000;
                two_fingers_ = false;
                previous_ = {};
                return {0, 0, false, 0, right_click};
            }
            // A finger lifted first. Wait for the entire gesture to end.
            if (!contact.multiple) {
                both_down_ = false;
                return {};
            }
            if (!two_fingers_) {
                two_fingers_ = both_down_ = true;
                moved_ = false;
                started_ = now;
                start_ = previous_ = contact;
                scroll_distance_ = 0;
                return {};
            }
            if (!both_down_) {
                both_down_ = true;
                moved_ = true;
                previous_ = contact;
                return {};
            }
            const int x = contact.x - start_.x, y = contact.y - start_.y;
            if (!moved_ && x >= -6 && x <= 6 && y >= -6 && y <= 6) return {};
            moved_ = true;
            scroll_distance_ += contact.y - previous_.y;
            previous_ = contact;
            constexpr int distance_per_notch = 48;
            const int wheel = scroll_distance_ / distance_per_notch;
            scroll_distance_ %= distance_per_notch;
            return {0, 0, false, wheel, false};
        }
        if (!contact.active) {
            const bool tap = previous_.active && !moved_ && now - started_ <= 180000;
            previous_ = {};
            return {0, 0, tap};
        }
        if (!previous_.active || previous_.id != contact.id) {
            previous_ = contact;
            start_ = contact;
            started_ = now;
            fraction_x_ = fraction_y_ = 0;
            moved_ = false;
            return {};
        }
        const int x = contact.x - start_.x, y = contact.y - start_.y;
        if (!moved_ && x >= -6 && x <= 6 && y >= -6 && y <= 6 && x * x + y * y <= 36) return {};
        moved_ = true;
        fraction_x_ += (contact.x - previous_.x) * sensitivity;
        fraction_y_ += (contact.y - previous_.y) * sensitivity;
        previous_ = contact;
        const TouchpadMotion result{fraction_x_ / 100, fraction_y_ / 100, false};
        fraction_x_ %= 100;
        fraction_y_ %= 100;
        return result;
    }

private:
    TouchContact previous_, start_;
    std::uint64_t started_ = 0;
    int fraction_x_ = 0, fraction_y_ = 0;
    int scroll_distance_ = 0;
    bool blocked_ = false, moved_ = false;
    bool two_fingers_ = false, both_down_ = false;
};

} // namespace steamlink
