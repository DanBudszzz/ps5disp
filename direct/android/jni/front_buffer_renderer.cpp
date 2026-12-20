#include "front_buffer_renderer.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <cmath>
#include <cstring>

#define FB_TAG "Ps5DispDirect"
#define FBL_I(...) __android_log_print(ANDROID_LOG_INFO, FB_TAG, __VA_ARGS__)
#define FBL_W(...) __android_log_print(ANDROID_LOG_WARN, FB_TAG, __VA_ARGS__)

#ifndef EGL_MUTABLE_RENDER_BUFFER_BIT_KHR
#define EGL_MUTABLE_RENDER_BUFFER_BIT_KHR 0x1000
#endif
#ifndef EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID
#define EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID 0x314C
#endif
#ifndef EGL_NATIVE_BUFFER_ANDROID
#define EGL_NATIVE_BUFFER_ANDROID 0x3140
#endif
#ifndef EGL_IMAGE_PRESERVED_KHR
#define EGL_IMAGE_PRESERVED_KHR 0x30D2
#endif
#ifndef EGL_CONTEXT_PRIORITY_LEVEL_IMG
#define EGL_CONTEXT_PRIORITY_LEVEL_IMG 0x3100
#endif
#ifndef EGL_CONTEXT_PRIORITY_HIGH_IMG
#define EGL_CONTEXT_PRIORITY_HIGH_IMG 0x3101
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_FD_ANDROID
#define EGL_SYNC_NATIVE_FENCE_FD_ANDROID 0x3145
#endif
#ifndef EGL_NO_SYNC_KHR
#define EGL_NO_SYNC_KHR ((EGLSyncKHR)0)
#endif

namespace {

static int64_t fb_mono_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL +
         static_cast<int64_t>(ts.tv_nsec);
}

static uint64_t fb_mono_us() {
  return static_cast<uint64_t>(fb_mono_ns() / 1000LL);
}

static void fb_pin_big_cores() {
  pthread_setname_np(pthread_self(), "ps5-gl");
  setpriority(PRIO_PROCESS, 0, -19);
  long ncpus = sysconf(_SC_NPROCESSORS_CONF);
  if (ncpus >= 8) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int c = 4; c < 8; ++c) CPU_SET(c, &set);
    sched_setaffinity(0, sizeof(set), &set);
  }
}

static bool has_ext(const char *exts, const char *needle) {
  if (!exts || !needle) return false;
  const char *p = std::strstr(exts, needle);
  if (!p) return false;
  size_t len = std::strlen(needle);
  bool left_ok = (p == exts || p[-1] == ' ');
  bool right_ok = (p[len] == '\0' || p[len] == ' ');
  return left_ok && right_ok;
}

static const char *kVertSrc = R"GLSL(#version 300 es
out vec2 vUv;
void main() {
  vec2 pos;
  if (gl_VertexID == 0) pos = vec2(-1.0, -1.0);
  else if (gl_VertexID == 1) pos = vec2(3.0, -1.0);
  else pos = vec2(-1.0, 3.0);
  gl_Position = vec4(pos, 0.0, 1.0);
  vec2 uv = pos * 0.5 + 0.5;
  vUv = vec2(uv.x, 1.0 - uv.y);
}
)GLSL";

static const char *kFragSrc = R"GLSL(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
in vec2 vUv;
uniform samplerExternalOES uTex;
uniform vec4 uCrop;  /* x0, y0, scale_x, scale_y */
uniform vec4 uClamp; /* u_min, v_min, u_max, v_max */
out vec4 fragColor;
void main() {
  vec2 uv = clamp(uCrop.xy + vUv * uCrop.zw, uClamp.xy, uClamp.zw);
  fragColor = vec4(texture(uTex, uv).rgb, 1.0);
}
)GLSL";

static GLuint compile_shader(GLenum type, const char *src) {
  GLuint s = glCreateShader(type);
  if (!s) return 0;
  glShaderSource(s, 1, &src, nullptr);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetShaderInfoLog(s, sizeof(log), nullptr, log);
    FBL_W("FrontBuffer shader compile failed: %s", log);
    glDeleteShader(s);
    return 0;
  }
  return s;
}

static GLuint create_program() {
  GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertSrc);
  GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragSrc);
  if (!vs || !fs) {
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    return 0;
  }
  GLuint prog = glCreateProgram();
  glAttachShader(prog, vs);
  glAttachShader(prog, fs);
  glLinkProgram(prog);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
    FBL_W("FrontBuffer program link failed: %s", log);
    glDeleteProgram(prog);
    return 0;
  }
  return prog;
}

static void compute_viewport(int sw, int sh, int vw, int vh,
                             int *ox, int *oy, int *ow, int *oh) {
  if (sw <= 0 || sh <= 0 || vw <= 0 || vh <= 0) {
    *ox = 0;
    *oy = 0;
    *ow = sw > 0 ? sw : 1;
    *oh = sh > 0 ? sh : 1;
    return;
  }
  double sa = static_cast<double>(sw) / static_cast<double>(sh);
  double va = static_cast<double>(vw) / static_cast<double>(vh);
  if (sa > va) {
    *oh = sh;
    *ow = static_cast<int>(std::llround(static_cast<double>(sh) * va));
    if (*ow > sw) *ow = sw;
    *ox = (sw - *ow) / 2;
    *oy = 0;
  } else {
    *ow = sw;
    *oh = static_cast<int>(std::llround(static_cast<double>(sw) / va));
    if (*oh > sh) *oh = sh;
    *ox = 0;
    *oy = (sh - *oh) / 2;
  }
}

using FnGetNativeClientBufferANDROID = EGLClientBuffer (*)(const AHardwareBuffer *);
using FnCreateImageKHR = EGLImageKHR (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
using FnDestroyImageKHR = EGLBoolean (*)(EGLDisplay, EGLImageKHR);
using FnEGLImageTargetTexture2DOES = void (*)(GLenum, GLeglImageOES);
using FnCreateSyncKHR = EGLSyncKHR (*)(EGLDisplay, EGLenum, const EGLint *);
using FnDestroySyncKHR = EGLBoolean (*)(EGLDisplay, EGLSyncKHR);
using FnWaitSyncKHR = EGLint (*)(EGLDisplay, EGLSyncKHR, EGLint);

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

bool FrontBufferRenderer::init(ANativeWindow *display_win, int vid_w, int vid_h,
                               const FrontBufferVsyncClock *vsync_clock) {
  destroy();
  if (!display_win || vid_w <= 0 || vid_h <= 0) return false;
  ANativeWindow_acquire(display_win);
  display_win_ = display_win;
  vsync_clock_ = vsync_clock;
  vid_w_ = vid_w;
  vid_h_ = vid_h;
  {
    std::lock_guard<std::mutex> slk(stat_mu_);
    blit_sum_us_ = 0;
    blit_cnt_ = 0;
    wait_sum_us_ = 0;
    wait_cnt_ = 0;
  }

  media_status_t st = AImageReader_newWithUsage(
      vid_w_, vid_h_, AIMAGE_FORMAT_PRIVATE,
      AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 4, &reader_);
  if (st != AMEDIA_OK || !reader_) {
    FBL_W("FrontBuffer: AImageReader_newWithUsage failed status=%d", st);
    destroy();
    return false;
  }
  AImageReader_ImageListener listener{};
  listener.context = this;
  listener.onImageAvailable = &FrontBufferRenderer::onImageAvailable;
  AImageReader_setImageListener(reader_, &listener);

  st = AImageReader_getWindow(reader_, &input_win_);
  if (st != AMEDIA_OK || !input_win_) {
    FBL_W("FrontBuffer: AImageReader_getWindow failed status=%d", st);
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

  EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, nullptr, nullptr)) {
    FBL_W("FrontBuffer: eglInitialize failed err=0x%x", eglGetError());
    signal_init(false);
    return;
  }

  const char *exts = eglQueryString(dpy, EGL_EXTENSIONS);
  if (!has_ext(exts, "EGL_KHR_mutable_render_buffer") ||
      !has_ext(exts, "EGL_ANDROID_front_buffer_auto_refresh")) {
    FBL_W("FrontBuffer: required EGL single-buffer extensions missing");
    eglTerminate(dpy);
    signal_init(false);
    return;
  }

  auto fnGetNCB = reinterpret_cast<FnGetNativeClientBufferANDROID>(
      eglGetProcAddress("eglGetNativeClientBufferANDROID"));
  auto fnCreateImg = reinterpret_cast<FnCreateImageKHR>(
      eglGetProcAddress("eglCreateImageKHR"));
  auto fnDestroyImg = reinterpret_cast<FnDestroyImageKHR>(
      eglGetProcAddress("eglDestroyImageKHR"));
  auto fnTargetTex = reinterpret_cast<FnEGLImageTargetTexture2DOES>(
      eglGetProcAddress("glEGLImageTargetTexture2DOES"));
  bool has_native_fence = has_ext(exts, "EGL_ANDROID_native_fence_sync") &&
                          has_ext(exts, "EGL_KHR_wait_sync");
  auto fnCreateSync = has_native_fence
      ? reinterpret_cast<FnCreateSyncKHR>(eglGetProcAddress("eglCreateSyncKHR"))
      : nullptr;
  auto fnDestroySync = has_native_fence
      ? reinterpret_cast<FnDestroySyncKHR>(eglGetProcAddress("eglDestroySyncKHR"))
      : nullptr;
  auto fnWaitSync = has_native_fence
      ? reinterpret_cast<FnWaitSyncKHR>(eglGetProcAddress("eglWaitSyncKHR"))
      : nullptr;
  if (!fnCreateSync || !fnDestroySync || !fnWaitSync) {
    has_native_fence = false;
  }
  if (!fnGetNCB || !fnCreateImg || !fnDestroyImg || !fnTargetTex) {
    FBL_W("FrontBuffer: EGLImage proc lookup failed");
    eglTerminate(dpy);
    signal_init(false);
    return;
  }

  const EGLint cfg_attrs[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_MUTABLE_RENDER_BUFFER_BIT_KHR,
      EGL_RED_SIZE, 8,
      EGL_GREEN_SIZE, 8,
      EGL_BLUE_SIZE, 8,
      EGL_ALPHA_SIZE, 8,
      EGL_NONE,
  };
  EGLConfig cfg = nullptr;
  EGLint ncfg = 0;
  if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
    FBL_W("FrontBuffer: no EGLConfig with EGL_MUTABLE_RENDER_BUFFER_BIT_KHR");
    eglTerminate(dpy);
    signal_init(false);
    return;
  }

  bool has_prio = has_ext(exts, "EGL_IMG_context_priority");
  const EGLint ctx_attrs_hi[] = {
      EGL_CONTEXT_CLIENT_VERSION, 3,
      EGL_CONTEXT_PRIORITY_LEVEL_IMG, EGL_CONTEXT_PRIORITY_HIGH_IMG,
      EGL_NONE,
  };
  const EGLint ctx_attrs_std[] = {
      EGL_CONTEXT_CLIENT_VERSION, 3,
      EGL_NONE,
  };
  EGLContext ctx = eglCreateContext(
      dpy, cfg, EGL_NO_CONTEXT, has_prio ? ctx_attrs_hi : ctx_attrs_std);
  if (ctx == EGL_NO_CONTEXT && has_prio) {
    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs_std);
  }
  if (ctx == EGL_NO_CONTEXT) {
    FBL_W("FrontBuffer: eglCreateContext failed err=0x%x", eglGetError());
    eglTerminate(dpy);
    signal_init(false);
    return;
  }

  const EGLint surf_attrs[] = {
      EGL_RENDER_BUFFER, EGL_SINGLE_BUFFER,
      EGL_NONE,
  };
  EGLSurface surf = eglCreateWindowSurface(dpy, cfg, display_win_, surf_attrs);
  if (surf == EGL_NO_SURFACE) {
    FBL_W("FrontBuffer: eglCreateWindowSurface(SINGLE_BUFFER) failed err=0x%x", eglGetError());
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);
    signal_init(false);
    return;
  }

  if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
    FBL_W("FrontBuffer: eglMakeCurrent failed err=0x%x", eglGetError());
    eglDestroySurface(dpy, surf);
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);
    signal_init(false);
    return;
  }

  eglSurfaceAttrib(dpy, surf, EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID, EGL_TRUE);
  eglSwapInterval(dpy, 0);

  EGLint rb = EGL_BACK_BUFFER;
  EGLBoolean q_ok = eglQuerySurface(dpy, surf, EGL_RENDER_BUFFER, &rb);
  if (q_ok != EGL_TRUE || rb != EGL_SINGLE_BUFFER) {
    FBL_W("FrontBuffer: driver returned render_buffer=0x%x (expected EGL_SINGLE_BUFFER=0x%x); falling back",
          rb, EGL_SINGLE_BUFFER);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(dpy, surf);
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);
    signal_init(false);
    return;
  }

  GLuint prog = create_program();
  if (!prog) {
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(dpy, surf);
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);
    signal_init(false);
    return;
  }
  GLint loc_tex = glGetUniformLocation(prog, "uTex");
  GLint loc_crop = glGetUniformLocation(prog, "uCrop");
  GLint loc_clamp = glGetUniformLocation(prog, "uClamp");
  GLuint vao = 0, tex = 0;
  glGenVertexArrays(1, &vao);
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  glUseProgram(prog);
  glBindVertexArray(vao);
  glUniform1i(loc_tex, 0);
  glActiveTexture(GL_TEXTURE0);
  glDisable(GL_SCISSOR_TEST);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glFinish();
  /* Hand initial front buffer to HWC so auto-refresh latches directly from it. */
  eglSwapBuffers(dpy, surf);

  EGLint sw = 0, sh = 0;
  eglQuerySurface(dpy, surf, EGL_WIDTH, &sw);
  eglQuerySurface(dpy, surf, EGL_HEIGHT, &sh);
  FBL_I("FrontBufferRenderer active (EGL_SINGLE_BUFFER=1 auto_refresh=1 surf=%dx%d vid=%dx%d prio_hi=%d fence_sync=%d vsync_phase=%d)",
        sw, sh, vid_w_, vid_h_, has_prio ? 1 : 0, has_native_fence ? 1 : 0,
        (vsync_clock_ != nullptr) ? 1 : 0);
  signal_init(true);

  int last_sw = -1, last_sh = -1;
  int vp_x = 0, vp_y = 0, vp_w = sw, vp_h = sh;
  bool logged_first_frame = false;
  int64_t blit_ema_ns = 2500000LL;
  const EGLint img_attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};

  while (true) {
    {
      std::unique_lock<std::mutex> lk(mu_);
      cv_.wait(lk, [&] { return stop_ || frame_pending_; });
      if (stop_) break;
      frame_pending_ = false;
    }

    AImage *img = nullptr;
    int fence_fd = -1;
    media_status_t ar = AImageReader_acquireLatestImageAsync(reader_, &img, &fence_fd);
    if (ar != AMEDIA_OK || !img) {
      if (fence_fd >= 0) close(fence_fd);
      continue;
    }

    AHardwareBuffer *hb = nullptr;
    if (AImage_getHardwareBuffer(img, &hb) == AMEDIA_OK && hb) {
      int32_t iw = vid_w_, ih = vid_h_;
      AImage_getWidth(img, &iw);
      AImage_getHeight(img, &ih);
      AHardwareBuffer_Desc desc{};
      AHardwareBuffer_describe(hb, &desc);
      int buf_w = (desc.width > 0) ? static_cast<int>(desc.width) : iw;
      int buf_h = (desc.height > 0) ? static_cast<int>(desc.height) : ih;
      if (buf_w <= 0) buf_w = vid_w_;
      if (buf_h <= 0) buf_h = vid_h_;

      AImageCropRect crop{0, 0, iw, ih};
      AImage_getCropRect(img, &crop);
      if (crop.left < 0) crop.left = 0;
      if (crop.top < 0) crop.top = 0;
      if (crop.right <= crop.left || crop.right > buf_w) crop.right = (iw > 0 && iw <= buf_w) ? iw : buf_w;
      if (crop.bottom <= crop.top || crop.bottom > buf_h) crop.bottom = (ih > 0 && ih <= buf_h) ? ih : buf_h;

      float x0 = static_cast<float>(crop.left) / static_cast<float>(buf_w);
      float y0 = static_cast<float>(crop.top) / static_cast<float>(buf_h);
      float sx = static_cast<float>(crop.right - crop.left) / static_cast<float>(buf_w);
      float sy = static_cast<float>(crop.bottom - crop.top) / static_cast<float>(buf_h);
      float u_min = (static_cast<float>(crop.left) + 1.0f) / static_cast<float>(buf_w);
      float u_max = (static_cast<float>(crop.right) - 1.0f) / static_cast<float>(buf_w);
      float v_min = (static_cast<float>(crop.top) + 1.0f) / static_cast<float>(buf_h);
      float v_max = (static_cast<float>(crop.bottom) - 1.0f) / static_cast<float>(buf_h);
      if (u_min > u_max) { u_min = x0; u_max = x0 + sx; }
      if (v_min > v_max) { v_min = y0; v_max = y0 + sy; }

      bool do_vsync_phase = (vsync_clock_ != nullptr &&
                             vsync_clock_->valid.load(std::memory_order_acquire));

      if (fence_fd >= 0) {
        if (!do_vsync_phase && has_native_fence) {
          EGLint sync_attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence_fd, EGL_NONE};
          EGLSyncKHR sync = fnCreateSync(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, sync_attrs);
          if (sync != EGL_NO_SYNC_KHR) {
            /* EGL takes ownership of fence_fd on success. */
            fence_fd = -1;
            fnWaitSync(dpy, sync, 0);
            fnDestroySync(dpy, sync);
          }
        }
        if (fence_fd >= 0) {
          struct pollfd pfd{};
          pfd.fd = fence_fd;
          pfd.events = POLLIN;
          poll(&pfd, 1, 16);
          close(fence_fd);
          fence_fd = -1;
        }
      }

      EGLClientBuffer cbuf = fnGetNCB(hb);
      EGLImageKHR eimg = cbuf
          ? fnCreateImg(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cbuf, img_attrs)
          : EGL_NO_IMAGE_KHR;
      if (eimg != EGL_NO_IMAGE_KHR) {
        eglQuerySurface(dpy, surf, EGL_WIDTH, &sw);
        eglQuerySurface(dpy, surf, EGL_HEIGHT, &sh);
        if (sw != last_sw || sh != last_sh) {
          last_sw = sw;
          last_sh = sh;
          glDisable(GL_SCISSOR_TEST);
          glViewport(0, 0, sw, sh);
          glClear(GL_COLOR_BUFFER_BIT);
          int cw = crop.right - crop.left;
          int ch = crop.bottom - crop.top;
          compute_viewport(sw, sh, cw, ch, &vp_x, &vp_y, &vp_w, &vp_h);
        }
        if (!logged_first_frame) {
          logged_first_frame = true;
          FBL_I("FrontBuffer first frame: aimage=%dx%d ahb=%ux%u stride=%u crop=(%d,%d)-(%d,%d) vp=(%d,%d %dx%d) fence_sync=%d vsync_phase=%d",
                iw, ih, desc.width, desc.height, desc.stride,
                crop.left, crop.top, crop.right, crop.bottom,
                vp_x, vp_y, vp_w, vp_h, has_native_fence ? 1 : 0,
                do_vsync_phase ? 1 : 0);
        }
        glEnable(GL_SCISSOR_TEST);
        glScissor(vp_x, vp_y, vp_w, vp_h);
        glViewport(vp_x, vp_y, vp_w, vp_h);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
        fnTargetTex(GL_TEXTURE_EXTERNAL_OES, reinterpret_cast<GLeglImageOES>(eimg));
        glUniform4f(loc_crop, x0, y0, sx, sy);
        glUniform4f(loc_clamp, u_min, v_min, u_max, v_max);

        /* VSYNC-phased draw: time the ~2.4 ms blit to finish ~0.8 ms before HW-VSYNC. */
        if (do_vsync_phase) {
          int64_t P = vsync_clock_->period_ns.load(std::memory_order_relaxed);
          if (P < 4000000LL || P > 34000000LL) P = 8333333LL;
          int64_t v_target = vsync_clock_->present_ns.load(std::memory_order_relaxed);
          int64_t lead = blit_ema_ns + 800000LL;
          if (lead < 2000000LL) lead = 2000000LL;
          if (lead > P - 1500000LL) lead = P - 1500000LL;
          int64_t now = fb_mono_ns();
          if (v_target - lead < now) {
            int64_t k = ((now - (v_target - lead)) + P - 1) / P;
            v_target += k * P;
          } else {
            while ((v_target - P) - lead >= now) {
              v_target -= P;
            }
          }
          int64_t target_start = v_target - lead;
          int64_t wait_ns = target_start - now;
          if (wait_ns > P) {
            wait_ns = P;
            target_start = now + wait_ns;
          }
          if (wait_ns >= 150000LL) {
            struct timespec ts;
            ts.tv_sec = static_cast<time_t>(target_start / 1000000000LL);
            ts.tv_nsec = static_cast<long>(target_start % 1000000000LL);
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
            int64_t waited_us = (fb_mono_ns() - now) / 1000LL;
            if (waited_us > 0 && waited_us < 50000LL) {
              std::lock_guard<std::mutex> slk(stat_mu_);
              wait_sum_us_ += static_cast<uint64_t>(waited_us);
              wait_cnt_++;
            }
          } else {
            std::lock_guard<std::mutex> slk(stat_mu_);
            wait_cnt_++;
          }
        }

        uint64_t t0 = fb_mono_us();
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFinish();
        uint64_t dt = fb_mono_us() - t0;
        int64_t dt_ns = static_cast<int64_t>(dt) * 1000LL;
        blit_ema_ns = (blit_ema_ns * 3LL + dt_ns) / 4LL;
        if (blit_ema_ns < 500000LL) blit_ema_ns = 500000LL;
        if (blit_ema_ns > 6000000LL) blit_ema_ns = 6000000LL;
        {
          std::lock_guard<std::mutex> slk(stat_mu_);
          blit_sum_us_ += dt;
          blit_cnt_++;
        }
        fnDestroyImg(dpy, eimg);
      }
    }
    if (fence_fd >= 0) close(fence_fd);
    AImage_delete(img);
  }

  glDeleteTextures(1, &tex);
  glDeleteVertexArrays(1, &vao);
  glDeleteProgram(prog);
  eglSurfaceAttrib(dpy, surf, EGL_FRONT_BUFFER_AUTO_REFRESH_ANDROID, EGL_FALSE);
  eglSurfaceAttrib(dpy, surf, EGL_RENDER_BUFFER, EGL_BACK_BUFFER);
  eglSwapBuffers(dpy, surf);
  eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroySurface(dpy, surf);
  eglDestroyContext(dpy, ctx);
  eglTerminate(dpy);
  FBL_I("FrontBufferRenderer stopped");
}
