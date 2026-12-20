#ifndef PS5DISP_FRONT_BUFFER_RENDERER_H
#define PS5DISP_FRONT_BUFFER_RENDERER_H

#include <android/native_window.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

struct AImageReader;

/*
 * Zero-queue EGL_SINGLE_BUFFER front-buffer renderer for Snapdragon Adreno.
 *
 *   AMediaCodec -> AImageReader (PRIVATE, GPU_SAMPLED_IMAGE, maxImages=4)
 *               -> AHardwareBuffer -> EGLImageKHR -> GL_TEXTURE_EXTERNAL_OES
 *               -> aspect-preserving fullscreen blit -> EGL_SINGLE_BUFFER
 *
 * Falls back cleanly (init() returns false) if the driver rejects
 * EGL_SINGLE_BUFFER on the target ANativeWindow.
 */
class FrontBufferRenderer {
 public:
  FrontBufferRenderer();
  ~FrontBufferRenderer();

  FrontBufferRenderer(const FrontBufferRenderer &) = delete;
  FrontBufferRenderer &operator=(const FrontBufferRenderer &) = delete;

  bool init(ANativeWindow *display_win, int vid_w, int vid_h);
  ANativeWindow *getInputWindow() const { return input_win_; }
  bool isActive() const { return active_.load(std::memory_order_acquire); }
  double consumeBlitAvgMs();
  void destroy();

 private:
  static void onImageAvailable(void *ctx, AImageReader *reader);
  void glThreadMain();

  ANativeWindow *display_win_ = nullptr; /* acquired ref */
  ANativeWindow *input_win_ = nullptr;   /* owned by reader_ */
  AImageReader *reader_ = nullptr;
  int vid_w_ = 1920;
  int vid_h_ = 1080;

  std::mutex mu_;
  std::condition_variable cv_;
  std::condition_variable init_cv_;
  bool init_done_ = false;
  bool init_ok_ = false;
  bool stop_ = false;
  bool frame_pending_ = false;
  std::atomic<bool> active_{false};
  std::thread gl_thread_;

  std::mutex stat_mu_;
  uint64_t blit_sum_us_ = 0;
  uint32_t blit_cnt_ = 0;
};

#endif /* PS5DISP_FRONT_BUFFER_RENDERER_H */
