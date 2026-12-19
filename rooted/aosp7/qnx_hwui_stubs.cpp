#include <stdint.h>
#include <stddef.h>

#include "AnimationContext.h"
#include "Caches.h"
#include "DeferredLayerUpdater.h"
#include "PathCache.h"
#include "RenderNode.h"
#include "ResourceCache.h"
#include "VectorDrawable.h"
#include "renderthread/RenderProxy.h"
#include "utils/Blur.h"

class SkBitmap;
class SkColorFilter;
class SkPath;
struct SkRect;

namespace android {

using namespace uirenderer;
ANDROID_SINGLETON_STATIC_INSTANCE(ResourceCache);

class Canvas;

namespace uirenderer {

Caches* Caches::sInstance = nullptr;

void TextureCache::releaseTexture(uint32_t) {}

void PathCache::removeDeferred(const SkPath*) {}

ResourceCache::ResourceCache() : mCache(nullptr) {}
ResourceCache::~ResourceCache() {}
void ResourceCache::destructor(Res_png_9patch* res) { free(res); }

float Blur::convertRadiusToSigma(float radius) {
    return radius > 0 ? 0.57735f * radius + 0.5f : 0.0f;
}

AnimationHandle::AnimationHandle(AnimationContext& ctx)
    : mContext(ctx), mPreviousHandle(nullptr), mNextHandle(nullptr) {}
AnimationHandle::~AnimationHandle() {}

AnimationContext::AnimationContext(renderthread::TimeLord& clock)
    : mClock(clock)
    , mCurrentFrameAnimations(*this)
    , mNextFrameAnimations(*this)
    , mFrameTimeMs(0) {}
AnimationContext::~AnimationContext() {}
void AnimationContext::startFrame(TreeInfo::TraversalMode) {}
void AnimationContext::runRemainingAnimations(TreeInfo&) {}
void AnimationContext::callOnFinished(BaseRenderNodeAnimator*, AnimationListener*) {}
void AnimationContext::destroy() {}

namespace renderthread {

namespace {
class DummyRenderThread {};
RenderThread& dummyThread() {
    static DummyRenderThread t;
    return *reinterpret_cast<RenderThread*>(&t);
}
}  // namespace

RenderProxy::RenderProxy(bool, RenderNode*, IContextFactory*)
    : mRenderThread(dummyThread()), mContext(nullptr) {}
RenderProxy::~RenderProxy() {}
DrawFrameTask::DrawFrameTask()
    : mRenderThread(nullptr), mContext(nullptr), mSyncResult(0)
    , mSyncQueued(0), mObserver(nullptr) {}
DrawFrameTask::~DrawFrameTask() {}
void DrawFrameTask::run() {}
void RenderProxy::setSwapBehavior(SwapBehavior) {}
bool RenderProxy::loadSystemProperties() { return false; }
void RenderProxy::initialize(const sp<Surface>&) {}
void RenderProxy::updateSurface(const sp<Surface>&) {}
void RenderProxy::setup(int, int, float, uint8_t, uint8_t) {}
void RenderProxy::setLightCenter(const Vector3&) {}
int64_t* RenderProxy::frameInfo() { return nullptr; }
int RenderProxy::syncAndDrawFrame(TreeObserver*) { return 0; }
void RenderProxy::prepareToDraw(const SkBitmap&) {}

}  // namespace renderthread

}  // namespace uirenderer
}  // namespace android
