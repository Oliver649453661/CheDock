// High-speed RGB565 palette blitter & zero-division 32-bit SWAR transition blender (v9.0).
// Non-COMDAT file-static IRAM helpers eliminate Flash ICache stalls under concurrent Print load.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#if defined(ESP_PLATFORM)
#include <esp_attr.h>
#define PET_RENDER_IRAM static IRAM_ATTR __attribute__((optimize("O2"), noinline))
#define PET_RENDER_HOT __attribute__((optimize("O3")))
#elif defined(__GNUC__) || defined(__clang__)
#define PET_RENDER_IRAM static __attribute__((optimize("O2"), noinline))
#define PET_RENDER_HOT __attribute__((optimize("O3")))
#else
#define PET_RENDER_IRAM static
#define PET_RENDER_HOT
#endif

namespace PetRender {

constexpr uint16_t kPetWidth = 128;
constexpr uint16_t kPetHeight = 148;
constexpr size_t kPetPixels = static_cast<size_t>(kPetWidth) * kPetHeight;  // 18,944 px
constexpr size_t kPetBytes = kPetPixels * sizeof(uint16_t);                 // 37,888 B

constexpr uint8_t kTransitionSteps = 12;
constexpr uint32_t kTransitionStepUs = 16667u;  // 60 Hz (~200 ms total crossfade)

// 12-step cubic smoothstep curve (3t^2 - 2t^3) quantized to 0..32 (symmetric ease-in-out).
inline constexpr uint8_t kTransitionAlpha[kTransitionSteps] = {
    1, 2, 5, 8, 12, 16, 20, 24, 27, 30, 31, 32};

inline uint16_t bswap16(uint16_t v) {
  return static_cast<uint16_t>((v >> 8) | (v << 8));
}

inline uint32_t bswap16x2(uint32_t v) {
  return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
}

// Branchless zero-division SWAR blend of one RGB565 LE pixel pair (alpha in 0..32).
inline uint16_t blendPixelSwarLE(uint16_t ca, uint16_t cb, uint32_t alpha, uint32_t inv) {
  uint32_t a = (static_cast<uint32_t>(ca) | (static_cast<uint32_t>(ca) << 16)) & 0x07E0F81Fu;
  uint32_t b = (static_cast<uint32_t>(cb) | (static_cast<uint32_t>(cb) << 16)) & 0x07E0F81Fu;
  uint32_t m = ((a * inv + b * alpha + 0x02008010u) >> 5) & 0x07E0F81Fu;
  return static_cast<uint16_t>(m | (m >> 16));
}

}  // namespace PetRender

#if defined(__GNUC__) || defined(__clang__)
typedef uint32_t __attribute__((may_alias)) pet_u32a_t;
#else
typedef uint32_t pet_u32a_t;
#endif

// Non-COMDAT file-static IRAM blitter (zero Flash ICache / MSPI0 reads; ~180 B IRAM).
PET_RENDER_IRAM void petRenderBlitCropPackedBEIram(const uint8_t* __restrict src,
                                                   uint16_t* __restrict dstBE,
                                                   size_t count,
                                                   const uint16_t* __restrict palBE) {
  pet_u32a_t* dst32 = reinterpret_cast<pet_u32a_t*>(dstBE);
  size_t quads = count >> 2;
  for (size_t i = 0; i < quads; i++) {
    uint32_t p0 = palBE[src[0]];
    uint32_t p1 = palBE[src[1]];
    uint32_t p2 = palBE[src[2]];
    uint32_t p3 = palBE[src[3]];
    dst32[0] = p0 | (p1 << 16);
    dst32[1] = p2 | (p3 << 16);
    src += 4;
    dst32 += 2;
  }
  uint16_t* dstTail = dstBE + (quads << 2);
  size_t rem = count & 3u;
  for (size_t i = 0; i < rem; i++) dstTail[i] = palBE[src[i]];
}

// Non-COMDAT file-static IRAM SWAR transition blender (~360 B IRAM).
PET_RENDER_IRAM void petRenderBlendFullFrameSwarToBEIram(const uint16_t* __restrict fromLE,
                                                         const uint16_t* __restrict toLE,
                                                         uint16_t* __restrict dstBE,
                                                         uint8_t alpha) {
  const pet_u32a_t* a32 = reinterpret_cast<const pet_u32a_t*>(fromLE);
  const pet_u32a_t* b32 = reinterpret_cast<const pet_u32a_t*>(toLE);
  pet_u32a_t* d32 = reinterpret_cast<pet_u32a_t*>(dstBE);
  constexpr size_t kPairs = PetRender::kPetPixels >> 1;  // 9,472 pairs

  if (alpha >= 32u) {
    for (size_t i = 0; i < kPairs; i++) {
      d32[i] = PetRender::bswap16x2(b32[i]);
    }
    return;
  }
  if (alpha == 0u) {
    for (size_t i = 0; i < kPairs; i++) {
      d32[i] = PetRender::bswap16x2(a32[i]);
    }
    return;
  }

  const uint32_t al = alpha;
  const uint32_t inv = 32u - al;

  for (size_t i = 0; i < kPairs; i++) {
    uint32_t pa = a32[i];
    uint32_t pb = b32[i];
    if ((pa | pb) == 0u) {
      d32[i] = 0u;
      continue;
    }
    if (pa == pb) {
      d32[i] = PetRender::bswap16x2(pa);
      continue;
    }

    uint16_t ca0 = static_cast<uint16_t>(pa);
    uint16_t cb0 = static_cast<uint16_t>(pb);
    uint16_t r0 = (ca0 == cb0) ? ca0 : PetRender::blendPixelSwarLE(ca0, cb0, al, inv);

    uint16_t ca1 = static_cast<uint16_t>(pa >> 16);
    uint16_t cb1 = static_cast<uint16_t>(pb >> 16);
    uint16_t r1 = (ca1 == cb1) ? ca1 : PetRender::blendPixelSwarLE(ca1, cb1, al, inv);

    uint32_t packedLE = static_cast<uint32_t>(r0) | (static_cast<uint32_t>(r1) << 16);
    d32[i] = PetRender::bswap16x2(packedLE);
  }
}

namespace PetRender {

// Build dual 256-entry palettes (native LE for SWAR transitions + pre-swapped BE for GDMA).
inline void buildPalettes(const uint16_t* srcLE, uint16_t count,
                          uint16_t palLE[256], uint16_t palBE[256]) {
  uint16_t n = count > 256u ? 256u : count;
  for (uint16_t i = 0; i < n; i++) {
    uint16_t c = srcLE[i];
    palLE[i] = c;
    palBE[i] = bswap16(c);
  }
  for (uint16_t i = n; i < 256u; i++) {
    palLE[i] = 0u;
    palBE[i] = 0u;
  }
}

// Blit contiguous w*h indexed pixels directly into 32-bit aligned BE RGB565 DMA buffer (frames 1..119).
inline void blitCropPackedBE(const uint8_t* __restrict src,
                             uint16_t* __restrict dstBE,
                             size_t count,
                             const uint16_t* __restrict palBE) {
  petRenderBlitCropPackedBEIram(src, dstBE, count, palBE);
}

// Blit cropped indexed frame into full black-padded 128x148 BE RGB565 buffer (boot frame 0).
PET_RENDER_HOT inline void blitFullFrameBE(const uint8_t* __restrict src,
                                           uint16_t* __restrict dstBE,
                                           uint16_t x0, uint16_t y0,
                                           uint16_t w, uint16_t h,
                                           const uint16_t* __restrict palBE) {
  memset(dstBE, 0, kPetBytes);
  for (uint16_t row = 0; row < h; row++) {
    uint16_t* __restrict dst = dstBE + static_cast<size_t>(y0 + row) * kPetWidth + x0;
    uint16_t col = 0;
    for (; col + 3u < w; col += 4u) {
      dst[col + 0] = palBE[src[0]];
      dst[col + 1] = palBE[src[1]];
      dst[col + 2] = palBE[src[2]];
      dst[col + 3] = palBE[src[3]];
      src += 4;
    }
    for (; col < w; col++) dst[col] = palBE[*src++];
  }
}

// Expand cropped indexed frame into full black-padded 128x148 native LE RGB565 buffer (PSRAM).
PET_RENDER_HOT inline void expandFullFrameLE(const uint8_t* __restrict src,
                                             uint16_t* __restrict dstLE,
                                             uint16_t x0, uint16_t y0,
                                             uint16_t w, uint16_t h,
                                             const uint16_t* __restrict palLE) {
  memset(dstLE, 0, kPetBytes);
  for (uint16_t row = 0; row < h; row++) {
    uint16_t* __restrict dst = dstLE + static_cast<size_t>(y0 + row) * kPetWidth + x0;
    uint16_t col = 0;
    for (; col + 3u < w; col += 4u) {
      dst[col + 0] = palLE[src[0]];
      dst[col + 1] = palLE[src[1]];
      dst[col + 2] = palLE[src[2]];
      dst[col + 3] = palLE[src[3]];
      src += 4;
    }
    for (; col < w; col++) dst[col] = palLE[*src++];
  }
}

// Blend full 128x148 native LE PSRAM endpoints into internal-DRAM BE RGB565 DMA buffer (2 px/iter).
inline void blendFullFrameSwarToBE(const uint16_t* __restrict fromLE,
                                   const uint16_t* __restrict toLE,
                                   uint16_t* __restrict dstBE,
                                   uint8_t alpha) {
  petRenderBlendFullFrameSwarToBEIram(fromLE, toLE, dstBE, alpha);
}

}  // namespace PetRender
