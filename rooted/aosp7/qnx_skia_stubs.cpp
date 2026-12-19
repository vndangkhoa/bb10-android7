#include "SkRawCodec.h"
#include "SkRawAdapterCodec.h"
#include "SkStream.h"

class SkDngImage {};

SkCodec* SkRawCodec::NewFromStream(SkStream* stream) {
    delete stream;
    return nullptr;
}

SkRawCodec::SkRawCodec(SkDngImage* dngImage)
    : INHERITED(SkImageInfo(), nullptr), fDngImage(dngImage) {}

SkRawCodec::~SkRawCodec() {}

SkCodec::Result SkRawCodec::onGetPixels(const SkImageInfo&, void*, size_t, const Options&,
                                        SkPMColor*, int*, int*) {
    return kUnimplemented;
}

SkISize SkRawCodec::onGetScaledDimensions(float) const {
    return SkISize::Make(0, 0);
}

bool SkRawCodec::onDimensionsSupported(const SkISize&) {
    return false;
}

SkRawAdapterCodec::SkRawAdapterCodec(SkRawCodec* codec)
    : INHERITED(codec) {}

SkISize SkRawAdapterCodec::onGetSampledDimensions(int) const {
    return SkISize::Make(0, 0);
}

SkCodec::Result SkRawAdapterCodec::onGetAndroidPixels(const SkImageInfo&, void*, size_t,
                                                      const AndroidOptions&) {
    return SkCodec::kUnimplemented;
}

extern "C" {
int android_getCpuFamily(void) { return 1; } /* ANDROID_CPU_FAMILY_ARM */
unsigned long long android_getCpuFeatures(void) { return 0x7ULL; } /* ARMv7 | VFPv3 | NEON */
}
