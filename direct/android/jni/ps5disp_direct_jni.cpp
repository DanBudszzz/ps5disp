#include "ps5disp_direct_proto.h"

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <arpa/inet.h>
#include <errno.h>
#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define LOG_TAG "Ps5DispDirect"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

static uint64_t mono_us() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000ull +
         static_cast<uint64_t>(ts.tv_nsec / 1000ull);
}

/* Lock-free SPSC ring buffer for 48 kHz stereo INT16 PCM (4 bytes/frame). */
struct PcmRing {
  static constexpr uint32_t kCapFrames = 8192; /* ~170 ms max storage */
  static constexpr uint32_t kCapMask = kCapFrames - 1;
  static constexpr uint32_t kMaxBufferedFrames = 1200; /* cap at 25 ms */

  int16_t buf[kCapFrames * 2];
  std::atomic<uint32_t> write_idx{0};
  std::atomic<uint32_t> read_idx{0};

  void reset() {
    read_idx.store(write_idx.load(std::memory_order_relaxed),
                   std::memory_order_relaxed);
  }

  void push(const int16_t *samples, uint32_t frames) {
    if (frames == 0) return;
    if (frames > kMaxBufferedFrames) {
      samples += (frames - kMaxBufferedFrames) * 2;
      frames = kMaxBufferedFrames;
    }
    uint32_t w = write_idx.load(std::memory_order_relaxed);
    uint32_t r = read_idx.load(std::memory_order_acquire);
    uint32_t used = w - r;
    if (used + frames > kMaxBufferedFrames) {
      uint32_t skip = (used + frames) - kMaxBufferedFrames;
      if (skip > used) skip = used;
      read_idx.store(r + skip, std::memory_order_release);
    }
    for (uint32_t i = 0; i < frames; ++i) {
      uint32_t p = ((w + i) & kCapMask) * 2;
      buf[p] = samples[i * 2];
      buf[p + 1] = samples[i * 2 + 1];
    }
    write_idx.store(w + frames, std::memory_order_release);
  }

  uint32_t pop(int16_t *out, uint32_t frames) {
    uint32_t r = read_idx.load(std::memory_order_relaxed);
    uint32_t w = write_idx.load(std::memory_order_acquire);
    uint32_t avail = w - r;
    uint32_t n = std::min(avail, frames);
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t p = ((r + i) & kCapMask) * 2;
      out[i * 2] = buf[p];
      out[i * 2 + 1] = buf[p + 1];
    }
    read_idx.store(r + n, std::memory_order_release);
    if (n < frames) {
      std::memset(out + n * 2, 0, (frames - n) * 2 * sizeof(int16_t));
    }
    return n;
  }
};

struct DirectState {
  std::atomic<bool> running{false};
  std::atomic<bool> connected{false};
  std::atomic<bool> keyframe_req{false};
  std::atomic<int> sock_fd{-1};

  ANativeWindow *window = nullptr;
  std::string host = "127.0.0.1";
  int port = static_cast<int>(PS5DISP_DIRECT_TCP_PORT);

  std::thread net_thread;

  /* Decoder lifecycle protected by codec_mu */
  std::mutex codec_mu;
  AMediaCodec *codec = nullptr;
  std::thread out_thread;
  std::atomic<bool> out_stop{false};
  std::atomic<uint32_t> codec_gen{0};
  bool cfg_hevc = true;
  uint32_t cfg_w = 0;
  uint32_t cfg_h = 0;
  uint32_t cfg_fps = 60;
  std::vector<uint8_t> cfg_csd;
  std::atomic<bool> awaiting_keyframe{true};
  std::atomic<uint64_t> last_kf_req_us{0};

  /* Audio */
  PcmRing pcm_ring;
  AAudioStream *audio_stream = nullptr;
  uint32_t audio_sr = 0;
  uint32_t audio_ch = 0;
  std::atomic<uint64_t> audio_cbs{0};

  /* Stats */
  std::atomic<uint64_t> bytes_rx{0};
  std::atomic<uint64_t> frames_rendered{0};
  std::atomic<uint64_t> drops{0};
  std::atomic<uint64_t> last_rtt_us{0};

  std::mutex dec_mu;
  std::vector<uint32_t> dec_samples_us;

  std::mutex hud_mu;
  std::string hud_text = "PS5 Direct: starting...";

  void record_dec_us(uint32_t us) {
    if (us > 500000u) return;
    std::lock_guard<std::mutex> lk(dec_mu);
    if (dec_samples_us.size() >= 256) dec_samples_us.erase(dec_samples_us.begin());
    dec_samples_us.push_back(us);
  }

  void compute_dec_stats(double *avg_ms, double *p95_ms) {
    std::vector<uint32_t> snap;
    {
      std::lock_guard<std::mutex> lk(dec_mu);
      snap.swap(dec_samples_us);
    }
    if (snap.empty()) {
      *avg_ms = 0.0;
      *p95_ms = 0.0;
      return;
    }
    double sum = 0.0;
    for (uint32_t v : snap) sum += static_cast<double>(v);
    std::sort(snap.begin(), snap.end());
    size_t idx95 = (snap.size() * 95) / 100;
    if (idx95 >= snap.size()) idx95 = snap.size() - 1;
    *avg_ms = (sum / static_cast<double>(snap.size())) * 1e-3;
    *p95_ms = static_cast<double>(snap[idx95]) * 1e-3;
  }
};

static std::mutex g_state_mu;
static DirectState *g_state = nullptr;

static aaudio_data_callback_result_t on_audio_data(AAudioStream * /*stream*/,
                                                   void *user_data,
                                                   void *audio_data,
                                                   int32_t num_frames) {
  auto *st = static_cast<DirectState *>(user_data);
  if (!st || num_frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
  st->pcm_ring.pop(static_cast<int16_t *>(audio_data),
                   static_cast<uint32_t>(num_frames));
  st->audio_cbs.fetch_add(1, std::memory_order_relaxed);
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void close_audio(DirectState *st) {
  if (st->audio_stream) {
    AAudioStream_requestStop(st->audio_stream);
    AAudioStream_close(st->audio_stream);
    st->audio_stream = nullptr;
    st->audio_sr = 0;
    st->audio_ch = 0;
  }
}

static void ensure_audio(DirectState *st, uint32_t sr, uint32_t ch) {
  if (sr == 0) sr = 48000;
  if (ch == 0) ch = 2;
  if (st->audio_stream && st->audio_sr == sr && st->audio_ch == ch) return;
  close_audio(st);

  AAudioStreamBuilder *b = nullptr;
  if (AAudio_createStreamBuilder(&b) != AAUDIO_OK || !b) return;
  AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
  AAudioStreamBuilder_setSampleRate(b, static_cast<int32_t>(sr));
  AAudioStreamBuilder_setChannelCount(b, static_cast<int32_t>(ch));
  AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_EXCLUSIVE);
  AAudioStreamBuilder_setDataCallback(b, on_audio_data, st);

  AAudioStream *stream = nullptr;
  aaudio_result_t rc = AAudioStreamBuilder_openStream(b, &stream);
  AAudioStreamBuilder_delete(b);
  if (rc != AAUDIO_OK || !stream) {
    LOGW("AAudio open failed rc=%d (%s)", rc, AAudio_convertResultToText(rc));
    return;
  }
  int32_t bpc = AAudioStream_getFramesPerBurst(stream);
  if (bpc > 0) AAudioStream_setBufferSizeInFrames(stream, bpc * 2);
  rc = AAudioStream_requestStart(stream);
  if (rc != AAUDIO_OK) {
    LOGW("AAudio start failed rc=%d", rc);
    AAudioStream_close(stream);
    return;
  }
  st->audio_stream = stream;
  st->audio_sr = sr;
  st->audio_ch = ch;
  LOGI("AAudio live: %u Hz %u ch burst=%d sharing=%d perf=%d", sr, ch, bpc,
       AAudioStream_getSharingMode(stream),
       AAudioStream_getPerformanceMode(stream));
}

/* Split Annex-B H.264 CSD into SPS (NAL 7) and PPS (NAL 8). */
static void split_avc_csd(const uint8_t *csd, size_t len,
                          std::vector<uint8_t> &sps,
                          std::vector<uint8_t> &pps) {
  sps.clear();
  pps.clear();
  struct Nal { size_t start; size_t end; uint8_t type; };
  std::vector<Nal> nals;
  size_t i = 0;
  while (i + 3 < len) {
    size_t sc = 0;
    if (csd[i] == 0 && csd[i + 1] == 0 && csd[i + 2] == 1) sc = 3;
    else if (i + 4 < len && csd[i] == 0 && csd[i + 1] == 0 && csd[i + 2] == 0 &&
             csd[i + 3] == 1) sc = 4;
    if (sc > 0) {
      if (!nals.empty()) nals.back().end = i;
      size_t ns = i + sc;
      if (ns < len) nals.push_back({i, len, static_cast<uint8_t>(csd[ns] & 0x1fu)});
      i = ns + 1;
      continue;
    }
    i++;
  }
  for (const auto &n : nals) {
    if (n.type == 7 && sps.empty()) sps.assign(csd + n.start, csd + n.end);
    else if (n.type == 8 && pps.empty()) pps.assign(csd + n.start, csd + n.end);
  }
}

static void stop_decoder_locked(DirectState *st) {
  st->out_stop.store(true, std::memory_order_release);
  st->codec_gen.fetch_add(1, std::memory_order_release);
  AMediaCodec *c = st->codec;
  st->codec = nullptr;
  if (st->out_thread.joinable()) {
    st->codec_mu.unlock();
    st->out_thread.join();
    st->codec_mu.lock();
  }
  if (c) {
    AMediaCodec_stop(c);
    AMediaCodec_delete(c);
  }
}

static void decoder_output_loop(DirectState *st, AMediaCodec *codec,
                                uint32_t gen) {
  LOGI("decoder output thread started gen=%u", gen);
  while (st->running.load(std::memory_order_acquire) &&
         !st->out_stop.load(std::memory_order_acquire) &&
         st->codec_gen.load(std::memory_order_acquire) == gen) {
    AMediaCodecBufferInfo info;
    ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 10000);
    if (idx >= 0) {
      uint64_t now = mono_us();
      if (info.presentationTimeUs > 0 &&
          now >= static_cast<uint64_t>(info.presentationTimeUs)) {
        st->record_dec_us(static_cast<uint32_t>(
            now - static_cast<uint64_t>(info.presentationTimeUs)));
      }
      AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(idx), true);
      st->frames_rendered.fetch_add(1, std::memory_order_relaxed);
    } else if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
      AMediaFormat *fmt = AMediaCodec_getOutputFormat(codec);
      if (fmt) {
        int32_t w = 0, h = 0;
        AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, &w);
        AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, &h);
        LOGI("output format changed: %dx%d", w, h);
        AMediaFormat_delete(fmt);
      }
    } else if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
      continue;
    }
  }
  LOGI("decoder output thread exited gen=%u", gen);
}

static bool configure_decoder(DirectState *st, bool is_hevc, uint32_t w,
                              uint32_t h, uint32_t fps,
                              const std::vector<uint8_t> &csd) {
  std::lock_guard<std::mutex> lk(st->codec_mu);
  if (!st->window || w == 0 || h == 0) return false;
  if (st->codec && st->cfg_hevc == is_hevc && st->cfg_w == w &&
      st->cfg_h == h && st->cfg_csd == csd) {
    return true;
  }
  stop_decoder_locked(st);

  const char *mime = is_hevc ? "video/hevc" : "video/avc";
  AMediaCodec *codec = AMediaCodec_createDecoderByType(mime);
  if (!codec) {
    LOGE("createDecoderByType(%s) failed", mime);
    return false;
  }

  AMediaFormat *fmt = AMediaFormat_new();
  AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, static_cast<int32_t>(w));
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, static_cast<int32_t>(h));
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_PRIORITY, 0);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_OPERATING_RATE, 240);
#ifdef AMEDIAFORMAT_KEY_LOW_LATENCY
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_LOW_LATENCY, 1);
#else
  AMediaFormat_setInt32(fmt, "low-latency", 1);
#endif
  AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-low-latency.enable", 1);
  AMediaFormat_setInt32(fmt, "vendor.rtc-ext-dec-low-latency.enable", 1);

  if (!csd.empty()) {
    if (is_hevc) {
      AMediaFormat_setBuffer(fmt, "csd-0", csd.data(), csd.size());
    } else {
      std::vector<uint8_t> sps, pps;
      split_avc_csd(csd.data(), csd.size(), sps, pps);
      if (!sps.empty()) AMediaFormat_setBuffer(fmt, "csd-0", sps.data(), sps.size());
      else AMediaFormat_setBuffer(fmt, "csd-0", csd.data(), csd.size());
      if (!pps.empty()) AMediaFormat_setBuffer(fmt, "csd-1", pps.data(), pps.size());
    }
  }

  media_status_t st_cfg =
      AMediaCodec_configure(codec, fmt, st->window, nullptr, 0);
  AMediaFormat_delete(fmt);
  if (st_cfg != AMEDIA_OK) {
    LOGE("AMediaCodec_configure(%s %ux%u) failed status=%d", mime, w, h, st_cfg);
    AMediaCodec_delete(codec);
    return false;
  }

  media_status_t st_start = AMediaCodec_start(codec);
  if (st_start != AMEDIA_OK) {
    LOGE("AMediaCodec_start failed status=%d", st_start);
    AMediaCodec_delete(codec);
    return false;
  }

  st->codec = codec;
  st->cfg_hevc = is_hevc;
  st->cfg_w = w;
  st->cfg_h = h;
  st->cfg_fps = fps ? fps : 60;
  st->cfg_csd = csd;
  st->awaiting_keyframe.store(true, std::memory_order_release);
  st->out_stop.store(false, std::memory_order_release);
  uint32_t gen = st->codec_gen.load(std::memory_order_relaxed);
  st->out_thread = std::thread(decoder_output_loop, st, codec, gen);
  LOGI("AMediaCodec live: %s %ux%u@%u csd=%zuB (low-latency + QTI vendor)",
       mime, w, h, st->cfg_fps, csd.size());
  return true;
}

static bool send_ctrl(int fd, uint8_t op, uint32_t seq, uint32_t aux,
                      uint64_t pts_us) {
  if (fd < 0) return false;
  uint8_t buf[PS5DISP_DIRECT_HDR_SIZE];
  size_t n = ps5disp_direct_append(buf, 0, sizeof(buf), op, 0, seq, aux, pts_us,
                                   nullptr, 0);
  if (n == 0) return false;
  return send(fd, buf, n, MSG_NOSIGNAL) == static_cast<ssize_t>(n);
}

static void submit_au(DirectState *st, int fd, const uint8_t *au, size_t len,
                      bool is_key) {
  if (len == 0) return;
  if (st->awaiting_keyframe.load(std::memory_order_acquire) && !is_key) {
    st->drops.fetch_add(1, std::memory_order_relaxed);
    uint64_t now = mono_us();
    uint64_t prev = st->last_kf_req_us.load(std::memory_order_relaxed);
    if (now - prev >= 500000ull) {
      st->last_kf_req_us.store(now, std::memory_order_relaxed);
      send_ctrl(fd, DIRECT_OP_KEYFRAME_REQ, 0, 1, now);
    }
    return;
  }

  std::lock_guard<std::mutex> lk(st->codec_mu);
  if (!st->codec) {
    st->drops.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  ssize_t in_idx = AMediaCodec_dequeueInputBuffer(st->codec, 10000);
  if (in_idx < 0) {
    st->drops.fetch_add(1, std::memory_order_relaxed);
    st->awaiting_keyframe.store(true, std::memory_order_release);
    send_ctrl(fd, DIRECT_OP_KEYFRAME_REQ, 0, 2, mono_us());
    return;
  }
  size_t cap = 0;
  uint8_t *dst = AMediaCodec_getInputBuffer(st->codec,
                                            static_cast<size_t>(in_idx), &cap);
  if (!dst || len > cap) {
    LOGW("AU too large (%zu > %zu)", len, cap);
    AMediaCodec_queueInputBuffer(st->codec, static_cast<size_t>(in_idx), 0, 0,
                                 0, 0);
    st->drops.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  std::memcpy(dst, au, len);
  uint32_t flags = is_key ? AMEDIACODEC_BUFFER_FLAG_KEY_FRAME : 0;
  media_status_t rc = AMediaCodec_queueInputBuffer(
      st->codec, static_cast<size_t>(in_idx), 0, len, mono_us(), flags);
  if (rc == AMEDIA_OK && is_key) {
    st->awaiting_keyframe.store(false, std::memory_order_release);
  }
}

static int connect_loopback(const std::string &host, int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  int rcvbuf = 4 * 1024 * 1024;
  int sndbuf = 256 * 1024;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  struct timeval tv;
  tv.tv_sec = 0;
  tv.tv_usec = 200000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  struct sockaddr_in sin;
  std::memset(&sin, 0, sizeof(sin));
  sin.sin_family = AF_INET;
  sin.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_pton(AF_INET, host.c_str(), &sin.sin_addr) != 1) {
    close(fd);
    return -1;
  }
  if (connect(fd, reinterpret_cast<struct sockaddr *>(&sin), sizeof(sin)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static size_t find_magic(const uint8_t *buf, size_t len) {
  const uint8_t m[4] = {0x56, 0x35, 0x53, 0x50}; /* LE "PS5V" */
  for (size_t i = 0; i + 4 <= len; ++i) {
    if (std::memcmp(buf + i, m, 4) == 0) return i;
  }
  return len;
}

static void net_loop(DirectState *st) {
  std::vector<uint8_t> rx(256 * 1024);
  size_t rx_len = 0;
  std::vector<uint8_t> au(2 * 1024 * 1024);
  size_t au_len = 0;
  uint32_t au_seq = 0;
  bool au_active = false;
  bool au_key = false;

  uint64_t stat_t0 = mono_us();
  uint64_t stat_b0 = 0;
  uint64_t stat_f0 = 0;
  uint64_t last_ping_us = 0;
  uint32_t ping_seq = 0;

  while (st->running.load(std::memory_order_acquire)) {
    int fd = connect_loopback(st->host, st->port);
    if (fd < 0) {
      st->connected.store(false, std::memory_order_release);
      {
        std::lock_guard<std::mutex> lk(st->hud_mu);
        st->hud_text = "PS5 Direct: connecting to " + st->host + ":" +
                       std::to_string(st->port) + "...";
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      continue;
    }

    st->sock_fd.store(fd, std::memory_order_release);
    st->connected.store(true, std::memory_order_release);
    rx_len = 0;
    au_active = false;
    au_len = 0;
    st->awaiting_keyframe.store(true, std::memory_order_release);
    send_ctrl(fd, DIRECT_OP_KEYFRAME_REQ, 0, 1, mono_us());
    last_ping_us = 0;
    LOGI("connected to %s:%d", st->host.c_str(), st->port);

    while (st->running.load(std::memory_order_acquire)) {
      uint64_t now = mono_us();
      if (now - last_ping_us >= 500000ull) {
        last_ping_us = now;
        send_ctrl(fd, DIRECT_OP_PING, ++ping_seq, 0, now);
      }
      if (st->keyframe_req.exchange(false, std::memory_order_acq_rel)) {
        st->awaiting_keyframe.store(true, std::memory_order_release);
        send_ctrl(fd, DIRECT_OP_KEYFRAME_REQ, 0, 3, now);
      }

      if (rx_len == rx.size()) {
        rx.resize(rx.size() * 2);
      }
      ssize_t n = recv(fd, rx.data() + rx_len, rx.size() - rx_len, 0);
      if (n == 0) {
        LOGW("daemon closed connection");
        break;
      }
      if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
          /* fall through to stats tick */
        } else {
          LOGW("recv error: %s", strerror(errno));
          break;
        }
      } else {
        rx_len += static_cast<size_t>(n);
        st->bytes_rx.fetch_add(static_cast<uint64_t>(n),
                               std::memory_order_relaxed);
      }

      size_t off = 0;
      while (off + PS5DISP_DIRECT_HDR_SIZE <= rx_len) {
        struct ps5disp_direct_hdr h;
        if (ps5disp_direct_decode_hdr(rx.data() + off, &h) != 0) {
          size_t next = find_magic(rx.data() + off + 1, rx_len - off - 1);
          off += 1 + next;
          continue;
        }
        size_t rec_len = PS5DISP_DIRECT_HDR_SIZE + static_cast<size_t>(h.payload_len);
        if (off + rec_len > rx_len) break;
        const uint8_t *payload = rx.data() + off + PS5DISP_DIRECT_HDR_SIZE;

        if (h.op == DIRECT_OP_CONFIG) {
          bool is_hevc = (h.flags & DIRECT_CFG_HEVC) != 0;
          uint32_t w = (h.aux >> 16) & 0xffffu;
          uint32_t ht = h.aux & 0xffffu;
          uint32_t fps = static_cast<uint32_t>((h.pts_us >> 32) & 0xffffu);
          std::vector<uint8_t> csd(payload, payload + h.payload_len);
          configure_decoder(st, is_hevc, w, ht, fps, csd);
        } else if (h.op == DIRECT_OP_VIDEO_AU) {
          bool first = (h.flags & DIRECT_VFLAG_FIRST_CHUNK) != 0;
          bool last = (h.flags & DIRECT_VFLAG_LAST_CHUNK) != 0;
          bool is_key = (h.flags & DIRECT_VFLAG_KEYFRAME) != 0;
          if (first) {
            if (au_active) st->drops.fetch_add(1, std::memory_order_relaxed);
            au_active = true;
            au_len = 0;
            au_seq = h.seq;
            au_key = is_key;
          } else if (!au_active || h.seq != au_seq) {
            if (au_active) st->drops.fetch_add(1, std::memory_order_relaxed);
            au_active = false;
            au_len = 0;
            off += rec_len;
            continue;
          }
          if (au_len + h.payload_len <= au.size()) {
            std::memcpy(au.data() + au_len, payload, h.payload_len);
            au_len += h.payload_len;
          } else {
            au_active = false;
            au_len = 0;
            st->drops.fetch_add(1, std::memory_order_relaxed);
          }
          if (au_active && last) {
            submit_au(st, fd, au.data(), au_len, au_key || is_key);
            au_active = false;
            au_len = 0;
          }
        } else if (h.op == DIRECT_OP_AUDIO_PCM) {
          uint32_t sr = (h.aux >> 16) & 0xffffu;
          uint32_t ch = h.aux & 0xffffu;
          if (ch == 0) ch = 2;
          ensure_audio(st, sr ? sr : 48000, ch);
          uint32_t frames = h.payload_len / (ch * sizeof(int16_t));
          if (ch == 2 && frames > 0) {
            st->pcm_ring.push(reinterpret_cast<const int16_t *>(payload), frames);
          }
        } else if (h.op == DIRECT_OP_PONG) {
          uint64_t t_now = mono_us();
          if (h.pts_us > 0 && t_now >= h.pts_us && t_now - h.pts_us < 2000000ull) {
            st->last_rtt_us.store(t_now - h.pts_us, std::memory_order_relaxed);
          }
        }
        off += rec_len;
      }
      if (off > 0 && off < rx_len) {
        std::memmove(rx.data(), rx.data() + off, rx_len - off);
        rx_len -= off;
      } else if (off >= rx_len) {
        rx_len = 0;
      }

      now = mono_us();
      if (now - stat_t0 >= 1000000ull) {
        double dt = static_cast<double>(now - stat_t0) * 1e-6;
        uint64_t b = st->bytes_rx.load(std::memory_order_relaxed);
        uint64_t f = st->frames_rendered.load(std::memory_order_relaxed);
        double mbps = static_cast<double>(b - stat_b0) * 8.0 / dt / 1e6;
        double fps = static_cast<double>(f - stat_f0) / dt;
        double dec_avg = 0.0, dec_p95 = 0.0;
        st->compute_dec_stats(&dec_avg, &dec_p95);
        double rtt_ms = static_cast<double>(
                            st->last_rtt_us.load(std::memory_order_relaxed)) *
                        1e-3;
        uint64_t acb = st->audio_cbs.load(std::memory_order_relaxed);
        uint64_t drp = st->drops.load(std::memory_order_relaxed);
        const char *cname = st->cfg_hevc ? "HEVC" : "H264";
        char line[256];
        std::snprintf(
            line, sizeof(line),
            "%s %ux%u | %.1f fps | %.2f Mbps | dec=%.2f/%.2f ms (avg/p95) | "
            "usb_rtt=%.2f ms | audio_cb=%llu | drops=%llu",
            cname, st->cfg_w, st->cfg_h, fps, mbps, dec_avg, dec_p95, rtt_ms,
            static_cast<unsigned long long>(acb),
            static_cast<unsigned long long>(drp));
        LOGI("%s", line);
        {
          std::lock_guard<std::mutex> lk(st->hud_mu);
          st->hud_text = line;
        }
        stat_t0 = now;
        stat_b0 = b;
        stat_f0 = f;
      }
    }

    st->sock_fd.store(-1, std::memory_order_release);
    st->connected.store(false, std::memory_order_release);
    close(fd);
    if (st->running.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
  }
}

static void stop_global_state() {
  DirectState *st = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_state_mu);
    st = g_state;
    g_state = nullptr;
  }
  if (!st) return;
  st->running.store(false, std::memory_order_release);
  int fd = st->sock_fd.load(std::memory_order_acquire);
  if (fd >= 0) shutdown(fd, SHUT_RDWR);
  if (st->net_thread.joinable()) st->net_thread.join();
  {
    std::lock_guard<std::mutex> lk(st->codec_mu);
    stop_decoder_locked(st);
  }
  close_audio(st);
  if (st->window) {
    ANativeWindow_release(st->window);
    st->window = nullptr;
  }
  delete st;
}

} /* namespace */

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_MainActivity_nativeStart(JNIEnv *env, jclass /*cls*/,
                                                 jobject surface, jstring jhost,
                                                 jint jport) {
  stop_global_state();
  ANativeWindow *win = ANativeWindow_fromSurface(env, surface);
  if (!win) {
    LOGE("ANativeWindow_fromSurface returned null");
    return;
  }
  auto *st = new DirectState();
  st->window = win;
  if (jhost) {
    const char *cs = env->GetStringUTFChars(jhost, nullptr);
    if (cs) {
      st->host = cs;
      env->ReleaseStringUTFChars(jhost, cs);
    }
  }
  st->port = static_cast<int>(jport);
  st->running.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(g_state_mu);
    g_state = st;
  }
  st->net_thread = std::thread(net_loop, st);
  LOGI("nativeStart host=%s port=%d", st->host.c_str(), st->port);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_MainActivity_nativeStop(JNIEnv * /*env*/,
                                                jclass /*cls*/) {
  stop_global_state();
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_MainActivity_nativeRequestKeyframe(JNIEnv * /*env*/,
                                                           jclass /*cls*/) {
  std::lock_guard<std::mutex> lk(g_state_mu);
  if (g_state) g_state->keyframe_req.store(true, std::memory_order_release);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_ps5disp_direct_MainActivity_nativeGetStats(JNIEnv *env,
                                                    jclass /*cls*/) {
  std::string out = "PS5 Direct: idle";
  {
    std::lock_guard<std::mutex> lk(g_state_mu);
    if (g_state) {
      std::lock_guard<std::mutex> hlk(g_state->hud_mu);
      out = g_state->hud_text;
    }
  }
  return env->NewStringUTF(out.c_str());
}
