// High-speed streaming LZMA1 raw decoder for ESP32-S3 (lc=3, lp=0, pb=0, 32KB dict).
// Zero dynamic allocation; register-resident 100% IRAM hot path (zero Flash IROM calls) +
// 1 KB internal-DRAM burst refill from mmap -> immune to MSPI0 Flash/PSRAM contention.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(ESP_PLATFORM)
#include <esp_attr.h>
#define LZMA_STATIC_IRAM static IRAM_ATTR __attribute__((optimize("O2"), noinline))
#define LZMA_LIKELY(x) __builtin_expect(!!(x), 1)
#define LZMA_UNLIKELY(x) __builtin_expect(!!(x), 0)
#elif defined(__GNUC__) || defined(__clang__)
#define LZMA_STATIC_IRAM static __attribute__((optimize("O2"), noinline))
#define LZMA_LIKELY(x) __builtin_expect(!!(x), 1)
#define LZMA_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define LZMA_STATIC_IRAM static
#define LZMA_LIKELY(x) (x)
#define LZMA_UNLIKELY(x) (x)
#endif

struct LzmaFastState {
  static constexpr uint32_t kDictSize = 32768u;
  static constexpr uint32_t kDictMask = kDictSize - 1u;
  static constexpr uint8_t kLc = 3;
  static constexpr uint8_t kLp = 0;
  static constexpr uint8_t kPb = 0;
  static constexpr uint32_t kProbsCount = 1846u + (768u << (kLc + kLp));
  static constexpr size_t kInBufSize = 1024u;

  static constexpr uint32_t kIsMatch = 0;
  static constexpr uint32_t kIsRep = 192;
  static constexpr uint32_t kIsRepG0 = 204;
  static constexpr uint32_t kIsRepG1 = 216;
  static constexpr uint32_t kIsRepG2 = 228;
  static constexpr uint32_t kIsRep0Long = 240;
  static constexpr uint32_t kPosSlot = 432;
  static constexpr uint32_t kSpecPos = 688;
  static constexpr uint32_t kAlign = 802;
  static constexpr uint32_t kLenCoder = 818;
  static constexpr uint32_t kRepLenCoder = 1332;
  static constexpr uint32_t kLiteral = 1846;

  const uint8_t* memPtr;
  const uint8_t* memEnd;
  size_t inPos;
  size_t inLen;
  uint8_t overread;
  bool ioError;
  bool eos;
  uint32_t range;
  uint32_t code;
  uint32_t state;
  uint32_t rep0, rep1, rep2, rep3;
  uint32_t dictPos;
  uint32_t totalOut;
  uint32_t pendingLen;
  uint8_t inBuf[kInBufSize];
  uint16_t probs[kProbsCount];
  uint8_t dict[kDictSize];
};

// Compact state struct used only on infrequent refill/tree boundaries; hot loops keep
// range/code/inPos/inLen in local CPU registers for zero memory round-trips per bit.
struct LzmaRcRegs {
  uint32_t range;
  uint32_t code;
  const uint8_t* memPtr;
  const uint8_t* memEnd;
  uint8_t* inBuf;
  size_t inPos;
  size_t inLen;
  uint8_t overread;
  bool ioError;
};

LZMA_STATIC_IRAM uint8_t lzmaRefillReadByteIram(LzmaRcRegs* __restrict rc) {
  if (LZMA_LIKELY(rc->memPtr < rc->memEnd)) {
    size_t rem = static_cast<size_t>(rc->memEnd - rc->memPtr);
    size_t chunk = (rem > LzmaFastState::kInBufSize) ? LzmaFastState::kInBufSize : rem;
    memcpy(rc->inBuf, rc->memPtr, chunk);
    rc->memPtr += chunk;
    rc->inPos = 1u;
    rc->inLen = chunk;
    return rc->inBuf[0];
  }
  if (++rc->overread > 8u) rc->ioError = true;
  return 0u;
}

// Inline register-resident normalize & bit decode macros (0 calls, 0 struct reloads per bit).
#define LZMA_NORM_REG(rcPtr, rangeVar, codeVar, inBufVar, inPosVar, inLenVar)       \
  do {                                                                              \
    if (LZMA_UNLIKELY((rangeVar) < 0x01000000u)) {                                  \
      (rangeVar) <<= 8;                                                             \
      uint8_t _nb;                                                                  \
      if (LZMA_LIKELY((inPosVar) < (inLenVar))) {                                   \
        _nb = (inBufVar)[(inPosVar)++];                                             \
      } else {                                                                      \
        (rcPtr)->inPos = (inPosVar);                                                \
        (rcPtr)->inLen = (inLenVar);                                                \
        _nb = lzmaRefillReadByteIram(rcPtr);                                        \
        (inPosVar) = (rcPtr)->inPos;                                                \
        (inLenVar) = (rcPtr)->inLen;                                                \
      }                                                                             \
      (codeVar) = ((codeVar) << 8) | _nb;                                           \
    }                                                                               \
  } while (0)

#define LZMA_BIT_REG(rcPtr, rangeVar, codeVar, inBufVar, inPosVar, inLenVar, probRef, bitOut) \
  do {                                                                                        \
    uint32_t _p = (probRef);                                                                  \
    uint32_t _bound = ((rangeVar) >> 11) * _p;                                                \
    if ((codeVar) < _bound) {                                                                 \
      (rangeVar) = _bound;                                                                    \
      (probRef) = static_cast<uint16_t>(_p + ((2048u - _p) >> 5));                            \
      (bitOut) = 0u;                                                                          \
    } else {                                                                                  \
      (rangeVar) -= _bound;                                                                   \
      (codeVar) -= _bound;                                                                    \
      (probRef) = static_cast<uint16_t>(_p - (_p >> 5));                                      \
      (bitOut) = 1u;                                                                          \
    }                                                                                         \
    LZMA_NORM_REG(rcPtr, rangeVar, codeVar, inBufVar, inPosVar, inLenVar);                    \
  } while (0)

LZMA_STATIC_IRAM uint32_t lzmaDecodeTreeIram(LzmaRcRegs* __restrict rc,
                                             uint16_t* __restrict p,
                                             uint32_t numBits) {
  uint32_t range = rc->range;
  uint32_t code = rc->code;
  uint8_t* __restrict inBuf = rc->inBuf;
  size_t inPos = rc->inPos;
  size_t inLen = rc->inLen;
  uint32_t m = 1u;
  for (uint32_t i = 0; i < numBits; i++) {
    uint32_t bit;
    LZMA_BIT_REG(rc, range, code, inBuf, inPos, inLen, p[m], bit);
    m = (m << 1) | bit;
  }
  rc->range = range;
  rc->code = code;
  rc->inPos = inPos;
  rc->inLen = inLen;
  return m - (1u << numBits);
}

LZMA_STATIC_IRAM uint32_t lzmaDecodeTreeRevIram(LzmaRcRegs* __restrict rc,
                                                uint16_t* __restrict p,
                                                uint32_t numBits) {
  uint32_t range = rc->range;
  uint32_t code = rc->code;
  uint8_t* __restrict inBuf = rc->inBuf;
  size_t inPos = rc->inPos;
  size_t inLen = rc->inLen;
  uint32_t m = 1u, sym = 0u;
  for (uint32_t i = 0; i < numBits; i++) {
    uint32_t bit;
    LZMA_BIT_REG(rc, range, code, inBuf, inPos, inLen, p[m], bit);
    m = (m << 1) | bit;
    sym |= (bit << i);
  }
  rc->range = range;
  rc->code = code;
  rc->inPos = inPos;
  rc->inLen = inLen;
  return sym;
}

LZMA_STATIC_IRAM uint32_t lzmaDecodeLenIram(LzmaRcRegs* __restrict rc, uint16_t* __restrict p) {
  uint32_t range = rc->range;
  uint32_t code = rc->code;
  uint8_t* __restrict inBuf = rc->inBuf;
  size_t inPos = rc->inPos;
  size_t inLen = rc->inLen;
  uint32_t bit;
  LZMA_BIT_REG(rc, range, code, inBuf, inPos, inLen, p[0], bit);
  if (bit == 0u) {
    uint32_t m = 1u;
    uint16_t* tp = p + 2u;
    for (uint32_t i = 0; i < 3u; i++) {
      LZMA_BIT_REG(rc, range, code, inBuf, inPos, inLen, tp[m], bit);
      m = (m << 1) | bit;
    }
    rc->range = range; rc->code = code; rc->inPos = inPos; rc->inLen = inLen;
    return m - 8u;
  }
  LZMA_BIT_REG(rc, range, code, inBuf, inPos, inLen, p[1], bit);
  rc->range = range; rc->code = code; rc->inPos = inPos; rc->inLen = inLen;
  if (bit == 0u) return 8u + lzmaDecodeTreeIram(rc, p + 130u, 3u);
  return 16u + lzmaDecodeTreeIram(rc, p + 258u, 8u);
}

// Register-resident non-COMDAT IRAM hot decoder (~3 KB total IRAM, 0 Flash IROM calls).
LZMA_STATIC_IRAM bool lzmaDecodeFastMemIram(LzmaFastState* __restrict st,
                                            uint8_t* __restrict out,
                                            size_t count) {
  LzmaRcRegs rc{};
  rc.memPtr = st->memPtr;
  rc.memEnd = st->memEnd;
  rc.inBuf = st->inBuf;
  rc.overread = st->overread;
  rc.ioError = st->ioError;

  uint32_t range = st->range;
  uint32_t code = st->code;
  uint8_t* __restrict inBuf = st->inBuf;
  size_t inPos = st->inPos;
  size_t inLen = st->inLen;

  uint32_t state = st->state;
  uint32_t rep0 = st->rep0, rep1 = st->rep1, rep2 = st->rep2, rep3 = st->rep3;
  uint32_t dictPos = st->dictPos;
  uint32_t totalOut = st->totalOut;
  uint32_t pendingLen = st->pendingLen;
  bool eos = st->eos;
  uint16_t* __restrict probs = st->probs;
  uint8_t* __restrict dict = st->dict;

  size_t produced = 0;
  bool ok = true;

  while (produced < count) {
    if (pendingLen > 0u) {
    do_match:
      if (LZMA_UNLIKELY(rep0 >= LzmaFastState::kDictSize || rep0 >= totalOut)) {
        ok = false;
        break;
      }
      size_t take = pendingLen;
      size_t avail = count - produced;
      if (take > avail) take = avail;
      uint32_t src = (dictPos - rep0 - 1u) & LzmaFastState::kDictMask;

      if (rep0 == 0u) {
        uint8_t b = dict[src];
        if (take >= 8u) {
          memset(out + produced, b, take);
          if (LZMA_LIKELY(dictPos + take <= LzmaFastState::kDictSize)) {
            memset(dict + dictPos, b, take);
            dictPos = (dictPos + static_cast<uint32_t>(take)) & LzmaFastState::kDictMask;
          } else {
            size_t first = LzmaFastState::kDictSize - dictPos;
            memset(dict + dictPos, b, first);
            memset(dict, b, take - first);
            dictPos = static_cast<uint32_t>(take - first);
          }
        } else {
          for (size_t i = 0; i < take; i++) {
            out[produced + i] = b;
            dict[dictPos] = b;
            dictPos = (dictPos + 1u) & LzmaFastState::kDictMask;
          }
        }
      } else if (LZMA_LIKELY(src + take <= LzmaFastState::kDictSize &&
                             dictPos + take <= LzmaFastState::kDictSize)) {
        uint32_t diff = (dictPos >= src) ? (dictPos - src) : (src - dictPos);
        if (LZMA_LIKELY(diff >= take)) {
          if (take >= 8u) {
            memcpy(dict + dictPos, dict + src, take);
            memcpy(out + produced, dict + src, take);
          } else {
            const uint8_t* s = dict + src;
            uint8_t* d = dict + dictPos;
            uint8_t* o = out + produced;
            for (size_t i = 0; i < take; i++) {
              uint8_t b = s[i];
              d[i] = b;
              o[i] = b;
            }
          }
          dictPos = (dictPos + static_cast<uint32_t>(take)) & LzmaFastState::kDictMask;
        } else {
          uint8_t* o = out + produced;
          for (size_t i = 0; i < take; i++) {
            uint8_t b = dict[src++];
            dict[dictPos++] = b;
            o[i] = b;
          }
          dictPos &= LzmaFastState::kDictMask;
        }
      } else {
        uint8_t* o = out + produced;
        for (size_t i = 0; i < take; i++) {
          uint8_t b = dict[src];
          src = (src + 1u) & LzmaFastState::kDictMask;
          dict[dictPos] = b;
          dictPos = (dictPos + 1u) & LzmaFastState::kDictMask;
          o[i] = b;
        }
      }
      produced += take;
      totalOut += static_cast<uint32_t>(take);
      pendingLen -= static_cast<uint32_t>(take);
      continue;
    }

    if (LZMA_UNLIKELY(eos || rc.ioError)) {
      ok = false;
      break;
    }

    uint32_t bit;
    LZMA_BIT_REG(&rc, range, code, inBuf, inPos, inLen,
                 probs[LzmaFastState::kIsMatch + (state << 4)], bit);
    if (bit == 0u) {
      uint8_t prev = (totalOut == 0u) ? 0u : dict[(dictPos - 1u) & LzmaFastState::kDictMask];
      uint16_t* lp = probs + LzmaFastState::kLiteral + ((static_cast<uint32_t>(prev >> 5)) * 768u);
      uint32_t sym = 1u;
      if (state >= 7u) {
        uint8_t matchByte = dict[(dictPos - rep0 - 1u) & LzmaFastState::kDictMask];
        do {
          uint32_t matchBit = (matchByte >> 7) & 1u;
          matchByte <<= 1;
          LZMA_BIT_REG(&rc, range, code, inBuf, inPos, inLen,
                       lp[((1u + matchBit) << 8) + sym], bit);
          sym = (sym << 1) | bit;
          if (matchBit != bit) break;
        } while (sym < 0x100u);
      }
      while (sym < 0x100u) {
        LZMA_BIT_REG(&rc, range, code, inBuf, inPos, inLen, lp[sym], bit);
        sym = (sym << 1) | bit;
      }
      if (LZMA_UNLIKELY(rc.ioError)) {
        ok = false;
        break;
      }
      uint8_t b = static_cast<uint8_t>(sym & 0xFFu);
      dict[dictPos] = b;
      dictPos = (dictPos + 1u) & LzmaFastState::kDictMask;
      totalOut++;
      out[produced++] = b;
      state = (state < 4u) ? 0u : ((state < 10u) ? (state - 3u) : (state - 6u));
      continue;
    }

    LZMA_BIT_REG(&rc, range, code, inBuf, inPos, inLen,
                 probs[LzmaFastState::kIsRep + state], bit);
    if (bit == 0u) {
      rep3 = rep2;
      rep2 = rep1;
      rep1 = rep0;
      rc.range = range; rc.code = code; rc.inPos = inPos; rc.inLen = inLen;
      uint32_t len = 2u + lzmaDecodeLenIram(&rc, probs + LzmaFastState::kLenCoder);
      state = (state < 7u) ? 7u : 10u;
      uint32_t lenState = (len - 2u < 4u) ? (len - 2u) : 3u;
      uint32_t posSlot = lzmaDecodeTreeIram(&rc, probs + LzmaFastState::kPosSlot + (lenState << 6), 6u);
      if (posSlot < 4u) {
        rep0 = posSlot;
        range = rc.range; code = rc.code; inPos = rc.inPos; inLen = rc.inLen;
      } else {
        uint32_t numDirect = (posSlot >> 1) - 1u;
        rep0 = (2u | (posSlot & 1u)) << numDirect;
        if (posSlot < 14u) {
          rep0 += lzmaDecodeTreeRevIram(&rc, probs + LzmaFastState::kSpecPos + rep0 - posSlot - 1u, numDirect);
          range = rc.range; code = rc.code; inPos = rc.inPos; inLen = rc.inLen;
        } else {
          range = rc.range; code = rc.code; inPos = rc.inPos; inLen = rc.inLen;
          uint32_t directBits = numDirect - 4u;
          uint32_t direct = 0u;
          for (uint32_t i = 0; i < directBits; i++) {
            range >>= 1;
            direct <<= 1;
            if (code >= range) {
              code -= range;
              direct |= 1u;
            }
            LZMA_NORM_REG(&rc, range, code, inBuf, inPos, inLen);
          }
          rc.range = range; rc.code = code; rc.inPos = inPos; rc.inLen = inLen;
          rep0 += direct << 4;
          rep0 += lzmaDecodeTreeRevIram(&rc, probs + LzmaFastState::kAlign, 4u);
          range = rc.range; code = rc.code; inPos = rc.inPos; inLen = rc.inLen;
          if (LZMA_UNLIKELY(rep0 == 0xFFFFFFFFu)) {
            eos = true;
            ok = false;
            break;
          }
        }
      }
      if (LZMA_UNLIKELY(rc.ioError)) {
        ok = false;
        break;
      }
      pendingLen = len;
      goto do_match;
    } else {
      LZMA_BIT_REG(&rc, range, code, inBuf, inPos, inLen,
                   probs[LzmaFastState::kIsRepG0 + state], bit);
      if (bit == 0u) {
        LZMA_BIT_REG(&rc, range, code, inBuf, inPos, inLen,
                     probs[LzmaFastState::kIsRep0Long + (state << 4)], bit);
        if (bit == 0u) {
          if (LZMA_UNLIKELY(rc.ioError || rep0 >= LzmaFastState::kDictSize || rep0 >= totalOut)) {
            ok = false;
            break;
          }
          state = (state < 7u) ? 9u : 11u;
          uint8_t b = dict[(dictPos - rep0 - 1u) & LzmaFastState::kDictMask];
          dict[dictPos] = b;
          dictPos = (dictPos + 1u) & LzmaFastState::kDictMask;
          totalOut++;
          out[produced++] = b;
          continue;
        }
      } else {
        uint32_t dist;
        LZMA_BIT_REG(&rc, range, code, inBuf, inPos, inLen,
                     probs[LzmaFastState::kIsRepG1 + state], bit);
        if (bit == 0u) {
          dist = rep1;
        } else {
          LZMA_BIT_REG(&rc, range, code, inBuf, inPos, inLen,
                       probs[LzmaFastState::kIsRepG2 + state], bit);
          if (bit == 0u) {
            dist = rep2;
          } else {
            dist = rep3;
            rep3 = rep2;
          }
          rep2 = rep1;
        }
        rep1 = rep0;
        rep0 = dist;
      }
      rc.range = range; rc.code = code; rc.inPos = inPos; rc.inLen = inLen;
      uint32_t len = 2u + lzmaDecodeLenIram(&rc, probs + LzmaFastState::kRepLenCoder);
      range = rc.range; code = rc.code; inPos = rc.inPos; inLen = rc.inLen;
      state = (state < 7u) ? 8u : 11u;
      if (LZMA_UNLIKELY(rc.ioError)) {
        ok = false;
        break;
      }
      pendingLen = len;
      goto do_match;
    }
  }

  st->range = range;
  st->code = code;
  st->memPtr = rc.memPtr;
  st->inPos = inPos;
  st->inLen = inLen;
  st->overread = rc.overread;
  st->ioError = rc.ioError;
  st->state = state;
  st->rep0 = rep0;
  st->rep1 = rep1;
  st->rep2 = rep2;
  st->rep3 = rep3;
  st->dictPos = dictPos;
  st->totalOut = totalOut;
  st->pendingLen = pendingLen;
  st->eos = eos;
  return ok && !rc.ioError;
}

#undef LZMA_BIT_REG
#undef LZMA_NORM_REG

class LzmaStreamDecoder {
public:
  static constexpr uint32_t kDictSize = LzmaFastState::kDictSize;
  static constexpr uint32_t kDictMask = LzmaFastState::kDictMask;
  static constexpr uint8_t kLc = LzmaFastState::kLc;
  static constexpr uint8_t kLp = LzmaFastState::kLp;
  static constexpr uint8_t kPb = LzmaFastState::kPb;
  static constexpr uint32_t kProbsCount = LzmaFastState::kProbsCount;
  static constexpr size_t kInBufSize = LzmaFastState::kInBufSize;

  using ReadFn = bool (*)(void* ctx, uint32_t offset, uint8_t* dst, size_t len);

  // Zero-copy mmap/PSRAM stream with 1 KB internal-DRAM burst refill (zero Flash locks).
  bool initMemory(const uint8_t* data, size_t length) {
    if (!data || length < 5u) return false;
    readFn_ = nullptr;
    readCtx_ = nullptr;
    streamOffset_ = streamEnd_ = streamPos_ = 0;
    resetCoreState();

    size_t chunk = (length > kInBufSize) ? kInBufSize : length;
    memcpy(st_.inBuf, data, chunk);
    st_.memPtr = data + chunk;
    st_.memEnd = data + length;
    st_.inPos = 0u;
    st_.inLen = chunk;

    uint8_t lead = st_.inBuf[st_.inPos++];
    if (lead != 0u) return false;
    uint32_t c = 0;
    c = (c << 8) | st_.inBuf[st_.inPos++];
    c = (c << 8) | st_.inBuf[st_.inPos++];
    c = (c << 8) | st_.inBuf[st_.inPos++];
    c = (c << 8) | st_.inBuf[st_.inPos++];
    st_.code = c;
    return true;
  }

  // Fallback callback-based stream (used only if mmap is unavailable).
  bool init(ReadFn readFn, void* ctx, uint32_t streamOffset, uint32_t streamLength) {
    if (!readFn) return false;
    readFn_ = readFn;
    readCtx_ = ctx;
    streamOffset_ = streamOffset;
    streamEnd_ = streamOffset + streamLength;
    streamPos_ = streamOffset;
    resetCoreState();
    st_.memPtr = nullptr;
    st_.memEnd = nullptr;
    uint8_t lead = readByteSlow();
    if (st_.ioError || lead != 0u) return false;
    for (int i = 0; i < 4; i++) st_.code = (st_.code << 8) | readByteSlow();
    return !st_.ioError;
  }

  bool decode(uint8_t* __restrict out, size_t count) {
    if (LZMA_LIKELY(readFn_ == nullptr)) return lzmaDecodeFastMemIram(&st_, out, count);
    return decodeSlowCb(out, count);
  }

private:
  ReadFn readFn_;
  void* readCtx_;
  uint32_t streamOffset_, streamEnd_, streamPos_;
  LzmaFastState st_;

  void resetCoreState() {
    st_.inPos = 0u;
    st_.inLen = 0u;
    st_.overread = 0u;
    st_.ioError = false;
    st_.eos = false;
    for (uint32_t i = 0; i < kProbsCount; i++) st_.probs[i] = 1024u;
    st_.state = 0u;
    st_.rep0 = st_.rep1 = st_.rep2 = st_.rep3 = 0u;
    st_.dictPos = 0u;
    st_.totalOut = 0u;
    st_.pendingLen = 0u;
    st_.range = 0xFFFFFFFFu;
    st_.code = 0u;
  }

  inline uint8_t readByteSlow() {
    if (st_.inPos >= st_.inLen) {
      if (streamPos_ >= streamEnd_) {
        if (++st_.overread > 8u) st_.ioError = true;
        return 0;
      }
      size_t want = streamEnd_ - streamPos_;
      if (want > kInBufSize) want = kInBufSize;
      if (!readFn_(readCtx_, streamPos_, st_.inBuf, want)) {
        st_.ioError = true;
        return 0;
      }
      streamPos_ += static_cast<uint32_t>(want);
      st_.inPos = 0;
      st_.inLen = want;
    }
    return st_.inBuf[st_.inPos++];
  }

  inline void normalizeSlow() {
    if (st_.range < 0x01000000u) {
      st_.range <<= 8;
      st_.code = (st_.code << 8) | readByteSlow();
    }
  }

  inline uint32_t decodeBitSlow(uint16_t& prob) {
    uint32_t bound = (st_.range >> 11) * prob;
    if (st_.code < bound) {
      st_.range = bound;
      prob += (2048u - prob) >> 5;
      normalizeSlow();
      return 0;
    }
    st_.range -= bound;
    st_.code -= bound;
    prob -= prob >> 5;
    normalizeSlow();
    return 1;
  }

  inline uint32_t decodeDirectBitsSlow(uint32_t numBits) {
    uint32_t result = 0;
    for (uint32_t i = 0; i < numBits; i++) {
      st_.range >>= 1;
      result <<= 1;
      if (st_.code >= st_.range) {
        st_.code -= st_.range;
        result |= 1u;
      }
      normalizeSlow();
    }
    return result;
  }

  inline uint32_t bitTreeDecodeSlow(uint16_t* p, uint32_t numBits) {
    uint32_t m = 1;
    for (uint32_t i = 0; i < numBits; i++) m = (m << 1) | decodeBitSlow(p[m]);
    return m - (1u << numBits);
  }

  inline uint32_t bitTreeReverseDecodeSlow(uint16_t* p, uint32_t numBits) {
    uint32_t m = 1, sym = 0;
    for (uint32_t i = 0; i < numBits; i++) {
      uint32_t bit = decodeBitSlow(p[m]);
      m = (m << 1) | bit;
      sym |= (bit << i);
    }
    return sym;
  }

  uint32_t decodeLengthSlow(uint16_t* p) {
    if (decodeBitSlow(p[0]) == 0) return bitTreeDecodeSlow(p + 2u, 3);
    if (decodeBitSlow(p[1]) == 0) return 8u + bitTreeDecodeSlow(p + 130u, 3);
    return 16u + bitTreeDecodeSlow(p + 258u, 8);
  }

  uint8_t decodeLiteralSlow() {
    uint8_t prev = (st_.totalOut == 0) ? 0 : st_.dict[(st_.dictPos - 1u) & kDictMask];
    uint16_t* lp = st_.probs + LzmaFastState::kLiteral + ((static_cast<uint32_t>(prev >> 5)) * 768u);
    uint32_t sym = 1;
    if (st_.state >= 7u) {
      uint8_t matchByte = st_.dict[(st_.dictPos - st_.rep0 - 1u) & kDictMask];
      do {
        uint32_t matchBit = (matchByte >> 7) & 1u;
        matchByte <<= 1;
        uint32_t bit = decodeBitSlow(lp[((1u + matchBit) << 8) + sym]);
        sym = (sym << 1) | bit;
        if (matchBit != bit) break;
      } while (sym < 0x100u);
    }
    while (sym < 0x100u) sym = (sym << 1) | decodeBitSlow(lp[sym]);
    return static_cast<uint8_t>(sym & 0xFFu);
  }

  bool decodeSlowCb(uint8_t* out, size_t count) {
    size_t produced = 0;
    while (produced < count) {
      if (st_.pendingLen > 0) {
        if (st_.rep0 >= kDictSize || st_.rep0 >= st_.totalOut) return false;
        size_t take = st_.pendingLen;
        if (take > count - produced) take = count - produced;
        uint32_t src = (st_.dictPos - st_.rep0 - 1u) & kDictMask;
        for (size_t i = 0; i < take; i++) {
          uint8_t b = st_.dict[src];
          src = (src + 1u) & kDictMask;
          st_.dict[st_.dictPos] = b;
          st_.dictPos = (st_.dictPos + 1u) & kDictMask;
          out[produced++] = b;
        }
        st_.totalOut += static_cast<uint32_t>(take);
        st_.pendingLen -= static_cast<uint32_t>(take);
        continue;
      }
      if (st_.eos || st_.ioError) return false;
      if (decodeBitSlow(st_.probs[LzmaFastState::kIsMatch + (st_.state << 4)]) == 0) {
        uint8_t b = decodeLiteralSlow();
        if (st_.ioError) return false;
        st_.dict[st_.dictPos] = b;
        st_.dictPos = (st_.dictPos + 1u) & kDictMask;
        st_.totalOut++;
        out[produced++] = b;
        st_.state = (st_.state < 4u) ? 0u : ((st_.state < 10u) ? (st_.state - 3u) : (st_.state - 6u));
        continue;
      }
      if (decodeBitSlow(st_.probs[LzmaFastState::kIsRep + st_.state]) == 0) {
        st_.rep3 = st_.rep2;
        st_.rep2 = st_.rep1;
        st_.rep1 = st_.rep0;
        uint32_t len = 2u + decodeLengthSlow(st_.probs + LzmaFastState::kLenCoder);
        st_.state = (st_.state < 7u) ? 7u : 10u;
        uint32_t lenState = (len - 2u < 4u) ? (len - 2u) : 3u;
        uint32_t posSlot = bitTreeDecodeSlow(st_.probs + LzmaFastState::kPosSlot + (lenState << 6), 6);
        if (posSlot < 4u) {
          st_.rep0 = posSlot;
        } else {
          uint32_t numDirect = (posSlot >> 1) - 1u;
          st_.rep0 = (2u | (posSlot & 1u)) << numDirect;
          if (posSlot < 14u) {
            st_.rep0 += bitTreeReverseDecodeSlow(
                st_.probs + LzmaFastState::kSpecPos + st_.rep0 - posSlot - 1u, numDirect);
          } else {
            st_.rep0 += decodeDirectBitsSlow(numDirect - 4u) << 4;
            st_.rep0 += bitTreeReverseDecodeSlow(st_.probs + LzmaFastState::kAlign, 4);
            if (st_.rep0 == 0xFFFFFFFFu) {
              st_.eos = true;
              return false;
            }
          }
        }
        if (st_.ioError || st_.rep0 >= kDictSize || st_.rep0 >= st_.totalOut) return false;
        st_.pendingLen = len;
      } else {
        if (decodeBitSlow(st_.probs[LzmaFastState::kIsRepG0 + st_.state]) == 0) {
          if (decodeBitSlow(st_.probs[LzmaFastState::kIsRep0Long + (st_.state << 4)]) == 0) {
            if (st_.ioError || st_.rep0 >= kDictSize || st_.rep0 >= st_.totalOut) return false;
            st_.state = (st_.state < 7u) ? 9u : 11u;
            uint8_t b = st_.dict[(st_.dictPos - st_.rep0 - 1u) & kDictMask];
            st_.dict[st_.dictPos] = b;
            st_.dictPos = (st_.dictPos + 1u) & kDictMask;
            st_.totalOut++;
            out[produced++] = b;
            continue;
          }
        } else {
          uint32_t dist;
          if (decodeBitSlow(st_.probs[LzmaFastState::kIsRepG1 + st_.state]) == 0) {
            dist = st_.rep1;
          } else {
            if (decodeBitSlow(st_.probs[LzmaFastState::kIsRepG2 + st_.state]) == 0) {
              dist = st_.rep2;
            } else {
              dist = st_.rep3;
              st_.rep3 = st_.rep2;
            }
            st_.rep2 = st_.rep1;
          }
          st_.rep1 = st_.rep0;
          st_.rep0 = dist;
        }
        uint32_t len = 2u + decodeLengthSlow(st_.probs + LzmaFastState::kRepLenCoder);
        st_.state = (st_.state < 7u) ? 8u : 11u;
        if (st_.ioError || st_.rep0 >= kDictSize || st_.rep0 >= st_.totalOut) return false;
        st_.pendingLen = len;
      }
    }
    return !st_.ioError;
  }
};
