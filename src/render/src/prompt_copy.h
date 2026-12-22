#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace ff7vr::render::prompt_copy {
// Publish only the last successful fixed projection. Never retain UE widget pointers.
// A single atomic keeps position and time together across game/render threads.
class Signal {
    std::atomic<std::uint64_t> value_{0};
public:
    void publish(float x, float y, std::uint64_t ms) {
        if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1)) return;
        const auto px = static_cast<std::uint64_t>(std::lround(x * 65535.0f));
        const auto py = static_cast<std::uint64_t>(std::lround(y * 65535.0f));
        value_.store((ms << 32) | (px << 16) | py, std::memory_order_relaxed);
    }
    void clear() { value_.store(0, std::memory_order_relaxed); }
    struct Crop { int x{}, y{}; unsigned side{}; };
    Crop crop(std::uint64_t now, unsigned w, unsigned h, unsigned units) const {
        const auto v = value_.load(std::memory_order_relaxed);
        // Only fresh HUD textures are sampled. Allow for one or two frames of pipeline delay.
        if (!v || static_cast<std::uint32_t>(now - (v >> 32)) > 100u ||
            !w || !h || w > 16384 || h > 16384) return {};
        const unsigned side = (h * std::clamp(units, 64u, 600u) + 540u) / 1080u;
        if (!side || side > w || side > h) return {};
        const int x = static_cast<int>((((v >> 16) & 65535u) * w + 32767u) / 65535u) - static_cast<int>(side / 2);
        const int y = static_cast<int>(((v & 65535u) * h + 32767u) / 65535u) - static_cast<int>(side / 2);
        if (x < 0 || y < 0 || static_cast<unsigned>(x) + side > w || static_cast<unsigned>(y) + side > h) return {};
        return {x, y, side};
    }
};
}  // namespace ff7vr::render::prompt_copy
