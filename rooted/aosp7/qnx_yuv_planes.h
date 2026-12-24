#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

constexpr int kVideoMaxEdge = 1280;

// Planar 4:2:0 buffers may have different row padding on each plane.
inline size_t bb10_yuv_size(int w, int h, uint8_t* const planes[], const int strides[]) {
    if (w < 2 || h < 2 || w > kVideoMaxEdge || h > kVideoMaxEdge) return 0;
    for (int i = 0; i < 3; ++i) {
        if (!planes[i] || strides[i] < (i ? (w + 1) / 2 : w)) return 0;
    }
    return w * h + 2 * ((w + 1) / 2) * ((h + 1) / 2);
}

inline void bb10_pack_yuv(uint8_t* dst, int w, int h, uint8_t* const planes[], const int strides[]) {
    for (int i = 0; i < 3; ++i) {
        int width = i ? (w + 1) / 2 : w;
        int height = i ? (h + 1) / 2 : h;
        for (int y = 0; y < height; ++y, dst += width)
            memcpy(dst, planes[i] + y * strides[i], width);
    }
}
