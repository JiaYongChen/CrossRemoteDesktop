#pragma once

#include <cstdint>

namespace Unattended {

// 忽略 GDI 未定义的高字节。桌面可能是纯色，只有实际全黑才视为没有可见画面。
[[nodiscard]] inline bool hasVisiblePixels(const std::uint32_t* pixels, int width, int height, int stride) {
    if (!pixels || width <= 0 || height <= 0 || stride < width) return false;
    for (int y = 0; y < height; ++y, pixels += stride)
        for (int x = 0; x < width; ++x)
            if (pixels[x] & 0x00ffffffu) return true;
    return false;
}

}
