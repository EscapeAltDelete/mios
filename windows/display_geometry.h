#pragma once
#include <windows.h>
#include <algorithm>
#include <cstdint>

inline RECT displayRect(unsigned width, unsigned height, unsigned outputWidth, unsigned outputHeight, unsigned rotation, bool stretch) {
    unsigned orientedWidth = rotation % 2 ? height : width, orientedHeight = rotation % 2 ? width : height;
    double scale = (std::min)(static_cast<double>(outputWidth) / orientedWidth, static_cast<double>(outputHeight) / orientedHeight);
    LONG w = stretch ? static_cast<LONG>(outputWidth) : static_cast<LONG>(orientedWidth * scale);
    LONG h = stretch ? static_cast<LONG>(outputHeight) : static_cast<LONG>(orientedHeight * scale);
    LONG x = (static_cast<LONG>(outputWidth) - w) / 2, y = (static_cast<LONG>(outputHeight) - h) / 2;
    return {x, y, x + w, y + h};
}

inline bool displayPoint(const RECT &rect, unsigned rotation, LONG x, LONG y, uint16_t &u, uint16_t &v, bool clamp) {
    LONG w = rect.right - rect.left, h = rect.bottom - rect.top;
    if (w < 2 || h < 2 || (!clamp && (x < rect.left || x >= rect.right || y < rect.top || y >= rect.bottom))) return false;
    uint16_t a = static_cast<uint16_t>(static_cast<uint64_t>((std::clamp)(x - rect.left, 0L, w - 1)) * 65535 / static_cast<unsigned>(w - 1));
    uint16_t b = static_cast<uint16_t>(static_cast<uint64_t>((std::clamp)(y - rect.top, 0L, h - 1)) * 65535 / static_cast<unsigned>(h - 1));
    switch (rotation % 4) {
        case 0: u = a; v = b; break;
        case 1: u = b; v = static_cast<uint16_t>(65535 - a); break;
        case 2: u = static_cast<uint16_t>(65535 - a); v = static_cast<uint16_t>(65535 - b); break;
        case 3: u = static_cast<uint16_t>(65535 - b); v = a; break;
    }
    return true;
}

inline LONG pinchLimit(const RECT &rect, POINT &center) {
    LONG width = rect.right - rect.left;
    LONG margin = (std::clamp)(width / 12, 1L, 24L);
    center.x = (std::clamp)(center.x, rect.left + margin, rect.right - 1 - margin);
    return (std::min)(center.x - rect.left, rect.right - 1 - center.x);
}
