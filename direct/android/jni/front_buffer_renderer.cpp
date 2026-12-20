#include "front_buffer_renderer.h"

#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/surface_control.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

#define FB_TAG "Ps5DispDirect"
#define FBL_I(...) __android_log_print(ANDROID_LOG_INFO, FB_TAG, __VA_ARGS__)
#define FBL_W(...) __android_log_print(ANDROID_LOG_WARN, FB_TAG, __VA_ARGS__)

namespace {

static uint64_t fb_mono_us() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000ull +
         static_cast<uint64_t>(ts.tv_nsec) / 1000ull;
}

static void fb_pin_big_cores() {
  pthread_setname_np(pthread_self(), "ps5-hwc");
  setpriority(PRIO_PROCESS, 0, -19);
  long ncpus = sysconf(_SC_NPROCESSORS_CONF);
  if (ncpus >= 8) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int c = 4; c < 8; ++c) CPU_SET(c, &set);
    sched_setaffinity(0, sizeof(set), &set);
  }
}

struct TxState {
  std::mutex mu;
  std::condition_variable cv;
  int inflight = 0;
  bool alive = true;
  bool wake_on_release = false;
  FrontBufferRenderer *owner = nullptr;
};

struct TxCompleteCtx {
  std::shared_ptr<TxState> state;
  ASurfaceControl *sc; /* acquired ref via ASurfaceControl_acquire */
  AImage *prev_img;
};

static void on_tx_complete(void *context, ASurfaceTransactionStats *stats) {
  auto *ctx = static_cast<TxCompleteCtx *>(context);
  if (!ctx) return;
  if (ctx->prev_img) {
    int rel_fd = -1;
    if (stats && ctx->sc) {
      rel_fd = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, ctx->sc);
    }
    /* Non-blocking async release: BufferQueue waits on rel_fd without stalling Binder thread. */
    if (rel_fd >= 0) {
      AImage_deleteAsync(ctx->prev_img, rel_fd);
    } else {
      AImage_delete(ctx->prev_img);
    }
  }
  if (ctx->sc) {
    ASurfaceControl_release(ctx->sc);
  }
  if (ctx->state) {
    std::lock_guard<std::mutex> lk(ctx->state->mu);
    ctx->state->inflight--;
    if (ctx->state->inflight <= 0) ctx->state->cv.notify_all();
    if (ctx->state->alive && ctx->state->wake_on_release) {
      ctx->state->wake_on_release = false;
      ctx->state->owner->notifyRetryFromCallback();
    }
  }
  delete ctx;
}

} /* namespace */

FrontBufferRenderer::FrontBufferRenderer() = default;

FrontBufferRenderer::~FrontBufferRenderer() {
  destroy();
}

void FrontBufferRenderer::onImageAvailable(void *ctx, AImageReader * /*reader*/) {
  auto *self = static_cast<FrontBufferRenderer *>(ctx);
  if (!self) return;
  {
    std::lock_guard<std::mutex> lk(self->mu_);
    self->frame_pending_ = true;
  }
  self->cv_.notify_one();
}

void FrontBufferRenderer::notifyRetryFromCallback() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    frame_pending_ = true;
  }
  cv_.notify_one();
}

bool FrontBufferRenderer::init(ANativeWindow *display_win, int vid_w, int vid_h,
                               const FrontBufferVsyncClock *vsync_clock,
                               bool is_hdr) {
  destroy();
  if (!display_win || vid_w <= 0 || vid_h <= 0) return false;
  ANativeWindow_acquire(display_win);
  display_win_ = display_win;
  vsync_clock_ = vsync_clock;
  (void)vsync_clock_;
  vid_w_ = vid_w;
  vid_h_ = vid_h;
  is_hdr_ = is_hdr;
  {
    std::lock_guard<std::mutex> slk(stat_mu_);
    blit_sum_us_ = 0;
    blit_cnt_ = 0;
    wait_sum_us_ = 0;
    wait_cnt_ = 0;
  }

  media_status_t st = AImageReader_newWithUsage(
      vid_w_, vid_h_, AIMAGE_FORMAT_PRIVATE,
      AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
      10, &reader_);
  if (st != AMEDIA_OK || !reader_) {
    FBL_W("FrontBuffer(ModeB): AImageReader_newWithUsage failed status=%d", st);
    destroy();
    return false;
  }
  AImageReader_ImageListener listener{};
  listener.context = this;
  listener.onImageAvailable = &FrontBufferRenderer::onImageAvailable;
  AImageReader_setImageListener(reader_, &listener);

  st = AImageReader_getWindow(reader_, &input_win_);
  if (st != AMEDIA_OK || !input_win_) {
    FBL_W("FrontBuffer(ModeB): AImageReader_getWindow failed status=%d", st);
    destroy();
    return false;
  }

  {
    std::lock_guard<std::mutex> lk(mu_);
    init_done_ = false;
    init_ok_ = false;
    stop_ = false;
    frame_pending_ = false;
  }
  gl_thread_ = std::thread(&FrontBufferRenderer::glThreadMain, this);

  std::unique_lock<std::mutex> lk(mu_);
  init_cv_.wait(lk, [&] { return init_done_; });
  bool ok = init_ok_;
  lk.unlock();
  if (!ok) {
    destroy();
    return false;
  }
  active_.store(true, std::memory_order_release);
  return true;
}

double FrontBufferRenderer::consumeBlitAvgMs() {
  std::lock_guard<std::mutex> lk(stat_mu_);
  if (blit_cnt_ == 0) return 0.0;
  double avg = (static_cast<double>(blit_sum_us_) / static_cast<double>(blit_cnt_)) * 1e-3;
  blit_sum_us_ = 0;
  blit_cnt_ = 0;
  return avg;
}

double FrontBufferRenderer::consumePhaseWaitAvgMs() {
  std::lock_guard<std::mutex> lk(stat_mu_);
  if (wait_cnt_ == 0) return 0.0;
  double avg = (static_cast<double>(wait_sum_us_) / static_cast<double>(wait_cnt_)) * 1e-3;
  wait_sum_us_ = 0;
  wait_cnt_ = 0;
  return avg;
}

void FrontBufferRenderer::destroy() {
  active_.store(false, std::memory_order_release);
  if (reader_) {
    AImageReader_ImageListener empty{};
    AImageReader_setImageListener(reader_, &empty);
  }
  {
    std::lock_guard<std::mutex> lk(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  if (gl_thread_.joinable()) {
    gl_thread_.join();
  }
  if (reader_) {
    AImageReader_delete(reader_);
    reader_ = nullptr;
    input_win_ = nullptr;
  }
  if (display_win_) {
    ANativeWindow_release(display_win_);
    display_win_ = nullptr;
  }
}

void FrontBufferRenderer::glThreadMain() {
  fb_pin_big_cores();

  auto signal_init = [&](bool ok) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      init_ok_ = ok;
      init_done_ = true;
    }
    init_cv_.notify_all();
  };

  int32_t sw = ANativeWindow_getWidth(display_win_);
  int32_t sh = ANativeWindow_getHeight(display_win_);
  if (sw <= 0 || sh <= 0) {
    sw = vid_w_;
    sh = vid_h_;
  }

  ASurfaceControl *sc = ASurfaceControl_createFromWindow(display_win_, "ps5disp-hwc");
  if (!sc) {
    FBL_W("FrontBuffer(ModeB): ASurfaceControl_createFromWindow failed");
    signal_init(false);
    return;
  }

  FBL_I("FrontBufferRenderer ModeB active (zero-queue ASurfaceControl atomic overlay, surf=%dx%d vid=%dx%d hdr=%d)",
        sw, sh, vid_w_, vid_h_, is_hdr_ ? 1 : 0);
  signal_init(true);

  auto state = std::make_shared<TxState>();
  state->owner = this;
  AImage *current_img = nullptr;
  bool logged_first_frame = false;
  uint64_t last_warn_us = 0;
  const enum ADataSpace ds = is_hdr_ ? ADATASPACE_BT2020_PQ : ADATASPACE_BT709;

  while (true) {
    {
      std::unique_lock<std::mutex> lk(mu_);
      /* Finite wait prevents permanent stall if BufferQueue enters onFrameReplaced. */
      cv_.wait_for(lk, std::chrono::milliseconds(16),
                   [&] { return stop_ || frame_pending_; });
      if (stop_) break;
      frame_pending_ = false;
    }

    AImage *img = nullptr;
    int fence_fd = -1;
    media_status_t ar = AImageReader_acquireLatestImageAsync(reader_, &img, &fence_fd);
    if (ar == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) {
      if (fence_fd >= 0) close(fence_fd);
      continue;
    }
    if (ar == AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED) {
      if (fence_fd >= 0) close(fence_fd);
      int infl = 0;
      {
        std::lock_guard<std::mutex> tlk(state->mu);
        state->wake_on_release = true;
        infl = state->inflight;
      }
      uint64_t now = fb_mono_us();
      if (now - last_warn_us >= 1000000ull) {
        last_warn_us = now;
        FBL_W("FrontBuffer(ModeB): MAX_IMAGES_ACQUIRED (inflight=%d), waiting for release", infl);
      }
      continue;
    }
    if (ar != AMEDIA_OK || !img) {
      if (fence_fd >= 0) close(fence_fd);
      uint64_t now = fb_mono_us();
      if (now - last_warn_us >= 1000000ull) {
        last_warn_us = now;
        FBL_W("FrontBuffer(ModeB): acquireLatestImageAsync failed status=%d", ar);
      }
      continue;
    }

    AHardwareBuffer *hb = nullptr;
    if (AImage_getHardwareBuffer(img, &hb) == AMEDIA_OK && hb) {
      int32_t iw = vid_w_, ih = vid_h_;
      AImage_getWidth(img, &iw);
      AImage_getHeight(img, &ih);
      AImageCropRect crop{0, 0, iw, ih};
      AImage_getCropRect(img, &crop);
      if (crop.left < 0) crop.left = 0;
      if (crop.top < 0) crop.top = 0;
      if (crop.right <= crop.left || crop.right > iw) crop.right = iw;
      if (crop.bottom <= crop.top || crop.bottom > ih) crop.bottom = ih;

      int32_t cur_sw = ANativeWindow_getWidth(display_win_);
      int32_t cur_sh = ANativeWindow_getHeight(display_win_);
      if (cur_sw > 0 && cur_sh > 0) {
        sw = cur_sw;
        sh = cur_sh;
      }

      if (!logged_first_frame) {
        logged_first_frame = true;
        AHardwareBuffer_Desc desc{};
        AHardwareBuffer_describe(hb, &desc);
        FBL_I("FrontBuffer ModeB first frame: aimage=%dx%d ahb=%ux%u crop=(%d,%d)-(%d,%d) dst=%dx%d hdr=%d",
              iw, ih, desc.width, desc.height,
              crop.left, crop.top, crop.right, crop.bottom,
              sw, sh, is_hdr_ ? 1 : 0);
      }

      uint64_t t0 = fb_mono_us();
      ASurfaceTransaction *tx = ASurfaceTransaction_create();
      /* Takes ownership of fence_fd when >= 0. */
      ASurfaceTransaction_setBuffer(tx, sc, hb, fence_fd);
      fence_fd = -1;
      ARect src_rect{crop.left, crop.top, crop.right, crop.bottom};
      ARect dst_rect{0, 0, sw, sh};
      ASurfaceTransaction_setGeometry(tx, sc, src_rect, dst_rect, 0);
      ASurfaceTransaction_setBufferTransparency(tx, sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
      ASurfaceTransaction_setBufferDataSpace(tx, sc, ds);
      ASurfaceTransaction_setVisibility(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
      ASurfaceTransaction_setDesiredPresentTime(tx, 0);
      ASurfaceTransaction_setFrameRate(tx, sc, 120.0f, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);

      ASurfaceControl_acquire(sc);
      auto *ctx = new TxCompleteCtx{state, sc, current_img};
      {
        std::lock_guard<std::mutex> tlk(state->mu);
        state->inflight++;
      }
      ASurfaceTransaction_setOnComplete(tx, ctx, on_tx_complete);
      ASurfaceTransaction_apply(tx);
      ASurfaceTransaction_delete(tx);

      current_img = img;
      img = nullptr;
      uint64_t dt = fb_mono_us() - t0;
      {
        std::lock_guard<std::mutex> slk(stat_mu_);
        blit_sum_us_ += dt;
        blit_cnt_++;
      }
    }
    if (fence_fd >= 0) close(fence_fd);
    if (img) AImage_delete(img);
  }

  /* Clean ASurfaceControl teardown: hide & reparent first, releasing current_img via callback. */
  ASurfaceTransaction *rtx = ASurfaceTransaction_create();
  ASurfaceTransaction_setVisibility(rtx, sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
  ASurfaceTransaction_reparent(rtx, sc, nullptr);
  if (current_img) {
    ASurfaceControl_acquire(sc);
    auto *rctx = new TxCompleteCtx{state, sc, current_img};
    {
      std::lock_guard<std::mutex> tlk(state->mu);
      state->inflight++;
    }
    ASurfaceTransaction_setOnComplete(rtx, rctx, on_tx_complete);
    current_img = nullptr;
  }
  ASurfaceTransaction_apply(rtx);
  ASurfaceTransaction_delete(rtx);

  int rem = 0;
  {
    std::unique_lock<std::mutex> tlk(state->mu);
    state->cv.wait_for(tlk, std::chrono::milliseconds(500),
                       [&] { return state->inflight <= 0; });
    state->alive = false;
    rem = state->inflight;
  }
  ASurfaceControl_release(sc);
  FBL_I("FrontBufferRenderer ModeB stopped (inflight=%d)", rem);
}
