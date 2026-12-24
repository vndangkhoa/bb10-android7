#pragma once
#include <jni.h>
#include "qnx_yuv_planes.h"

// Optional screen bridge exports. The media library can also run headlessly.
constexpr int kPreviewEdge = 96;
enum BbVideoRange { BB_601, BB_709, BB_FULL };
extern "C" {
bool bb10_yuv_enabled();
void bb10_yuv_queue(JNIEnv*, jobject preview, int width, int height, BbVideoRange,
                    uint8_t* const planes[], const int strides[]);
}
