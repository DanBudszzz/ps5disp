#include "ps5disp_proto.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__aarch64__) && defined(__linux__)
#include <arm_acle.h>
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

static const uint32_t g_crc_nibble[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

uint32_t ps5disp_crc32_nibble(const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  uint32_t crc = 0xffffffffu;
  for (size_t i = 0; i < len; ++i) {
    crc ^= p[i];
    crc = (crc >> 4) ^ g_crc_nibble[crc & 0x0fu];
    crc = (crc >> 4) ^ g_crc_nibble[crc & 0x0fu];
  }
  return ~crc;
}

static uint32_t g_crc_s8[8][256];
static int g_crc_init_state = 0; /* 0 = uninit, 1 = initializing, 2 = ready */

static void crc_init_tables(void) {
  if (__atomic_load_n(&g_crc_init_state, __ATOMIC_ACQUIRE) == 2) return;
  int expected = 0;
  if (__atomic_compare_exchange_n(&g_crc_init_state, &expected, 1, 0,
                                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    for (uint32_t i = 0; i < 256u; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k)
        c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      g_crc_s8[0][i] = c;
    }
    for (int t = 1; t < 8; ++t) {
      for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t prev = g_crc_s8[t - 1][i];
        g_crc_s8[t][i] = (prev >> 8) ^ g_crc_s8[0][prev & 0xffu];
      }
    }
    __atomic_store_n(&g_crc_init_state, 2, __ATOMIC_RELEASE);
  } else {
    while (__atomic_load_n(&g_crc_init_state, __ATOMIC_ACQUIRE) != 2) {
      /* Spin briefly while another thread completes table init. */
    }
  }
}

static uint32_t crc32_slice8(const uint8_t *p, size_t len) {
  crc_init_tables();
  uint32_t crc = 0xffffffffu;
  while (len && (((uintptr_t)p & 7u) != 0u)) {
    crc = (crc >> 8) ^ g_crc_s8[0][(crc ^ *p++) & 0xffu];
    len--;
  }
  while (len >= 8u) {
    uint32_t lo, hi;
    memcpy(&lo, p, 4);
    memcpy(&hi, p + 4, 4);
    crc ^= lo;
    crc = g_crc_s8[7][crc & 0xffu] ^ g_crc_s8[6][(crc >> 8) & 0xffu] ^
          g_crc_s8[5][(crc >> 16) & 0xffu] ^ g_crc_s8[4][(crc >> 24) & 0xffu] ^
          g_crc_s8[3][hi & 0xffu] ^ g_crc_s8[2][(hi >> 8) & 0xffu] ^
          g_crc_s8[1][(hi >> 16) & 0xffu] ^ g_crc_s8[0][(hi >> 24) & 0xffu];
    p += 8;
    len -= 8;
  }
  while (len--) {
    crc = (crc >> 8) ^ g_crc_s8[0][(crc ^ *p++) & 0xffu];
  }
  return ~crc;
}

#if defined(__aarch64__) && defined(__linux__) && defined(HWCAP_CRC32)
__attribute__((target("+crc"))) static uint32_t crc32_armv8(const uint8_t *p,
                                                            size_t len) {
  uint32_t crc = 0xffffffffu;
  while (len && (((uintptr_t)p & 7u) != 0u)) {
    crc = __crc32b(crc, *p++);
    len--;
  }
  /* Note: __crc32d/__crc32w/__crc32h/__crc32b are IEEE 802.3; *c variants are Castagnoli. */
  while (len >= 8u) {
    uint64_t v;
    memcpy(&v, p, 8);
    crc = __crc32d(crc, v);
    p += 8;
    len -= 8;
  }
  if (len >= 4u) {
    uint32_t v;
    memcpy(&v, p, 4);
    crc = __crc32w(crc, v);
    p += 4;
    len -= 4;
  }
  if (len >= 2u) {
    uint16_t v;
    memcpy(&v, p, 2);
    crc = __crc32h(crc, v);
    p += 2;
    len -= 2;
  }
  if (len) {
    crc = __crc32b(crc, *p);
  }
  return ~crc;
}

static int has_hw_crc32(void) {
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
  if (v < 0) {
    unsigned long hwcap = getauxval(AT_HWCAP);
    v = (hwcap & HWCAP_CRC32) ? 1 : 0;
    __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
  }
  return v;
}
#endif

uint32_t ps5disp_crc32(const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  if (!len) return 0u;
#if defined(__aarch64__) && defined(__linux__) && defined(HWCAP_CRC32)
  if (has_hw_crc32()) return crc32_armv8(p, len);
#endif
  return crc32_slice8(p, len);
}
