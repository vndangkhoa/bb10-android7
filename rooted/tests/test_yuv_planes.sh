#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
c++ -std=c++14 -Werror -Wall -Irooted/aosp7 -x c++ - -o "$tmp/yuv" <<'CPP'
#include "qnx_yuv_planes.h"
#include <cassert>

int main() {
    uint8_t y[] = {1,2,3,0,0, 4,5,6,0,0, 7,8,9,0,0};
    uint8_t u[] = {10,11,0, 12,13,0};
    uint8_t v[] = {14,15,16,17};
    uint8_t* planes[] = {y,u,v};
    int strides[] = {5,3,2};
    assert(bb10_yuv_size(3,3,planes,strides) == 17);
    uint8_t data[18] = {};
    bb10_pack_yuv(data,3,3,planes,strides);
    for (int i = 0; i < 17; ++i) assert(data[i] == i+1);
    assert(data[17] == 0);
    assert(bb10_yuv_size(2,2,planes,strides) == 6);
    assert(!bb10_yuv_size(3,1281,planes,strides));
    assert(!bb10_yuv_size(3,-1,planes,strides));
    strides[1] = 1;
    assert(!bb10_yuv_size(3,3,planes,strides));
    strides[1] = 3;
    planes[2] = nullptr;
    assert(!bb10_yuv_size(3,3,planes,strides));
}
CPP
"$tmp/yuv"
echo "YUV plane packing tests passed"
