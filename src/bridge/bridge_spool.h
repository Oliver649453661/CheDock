#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <esp_heap_caps.h>
#include "lwip/pbuf.h"

namespace PrintBridge {

// Power-of-two 4 MB PSRAM ring buffer with 32 KB internal-SRAM fallback if PSRAM is absent.
// All control metadata (indices, job queue, watermarks) resides strictly in internal DRAM.
class PrintSpooler {
 public:
  static constexpr uint32_t kPsramCapacity = 4u * 1024u * 1024u;  // 4,194,304 B (1 << 22)
  static constexpr uint32_t kSramFallbackCapacity = 32u * 1024u;  // 32,768 B (1 << 15)
  static constexpr uint8_t kMaxJobs = 8;

  struct JobEntry {
    uint64_t endSeq;     // Exclusive byte sequence number where this job ends (valid when sealed).
    uint32_t id;         // Stable even if another PC job arrives while this one drains.
    uint32_t bytesRx;    // Total bytes ingested from PC for this job.
    uint32_t bytesTx;    // Total bytes forwarded to printer for this job.
    uint32_t startedMs;  // PC accept timestamp.
    uint32_t pcDoneMs;   // Timestamp when PC finished sending (0 while still ingesting).
    bool sealed;         // True once PC sent FIN / closed write side.
    bool sentAny;        // True once >=1 byte has been queued to the printer TCP socket.
  };

  bool init() {
    if (buf_) return true;
    buf_ = static_cast<uint8_t*>(heap_caps_malloc(kPsramCapacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buf_) {
      cap_ = kPsramCapacity;
      inPsram_ = true;
    } else {
      buf_ = static_cast<uint8_t*>(heap_caps_malloc(kSramFallbackCapacity, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
      if (!buf_) return false;
      cap_ = kSramFallbackCapacity;
      inPsram_ = false;
    }
    mask_ = cap_ - 1u;
    // Leave >=200 KB headroom in 4 MB PSRAM (>=8 KB in 32 KB fallback), strictly > TCP_WND (5.76 KB),
    // with a 56 KB hysteresis band (4 KB fallback) for smooth backpressure without TCP stalls.
    if (cap_ >= 524288u) {
      highWater_ = cap_ - 204800u;
      lowWater_ = cap_ - 262144u;
    } else {
      highWater_ = cap_ - 8192u;
      lowWater_ = cap_ - 12288u;
    }
    reset();
    return true;
  }

  void reset() {
    writeSeq_ = 0;
    readSeq_ = 0;
    peakUsed_ = 0;
    jobHead_ = 0;
    jobTail_ = 0;
    jobCount_ = 0;
    memset(jobs_, 0, sizeof(jobs_));
  }

  uint32_t capacity() const { return cap_; }
  bool isPsram() const { return inPsram_; }
  uint32_t used() const { return static_cast<uint32_t>(writeSeq_ - readSeq_); }
  uint32_t freeSpace() const { return cap_ - used(); }
  uint32_t peakUsed() const { return peakUsed_; }
  uint8_t fillPercent() const { return cap_ ? static_cast<uint8_t>((static_cast<uint64_t>(used()) * 100u) / cap_) : 0; }
  bool isAboveHighWater() const { return used() >= highWater_; }
  bool isBelowLowWater() const { return used() <= lowWater_; }

  uint8_t jobCount() const { return jobCount_; }
  bool canAcceptJob() const { return buf_ != nullptr && jobCount_ < kMaxJobs && freeSpace() >= 16384u; }
  bool hasActiveJob() const { return jobCount_ > 0; }

  // Begin tracking a new incoming job at the back of the job queue.
  JobEntry* beginJob(uint32_t nowMs, uint32_t id) {
    if (!canAcceptJob() || ingestJob()) return nullptr;
    JobEntry& j = jobs_[jobTail_];
    j.id = id;
    j.endSeq = writeSeq_;
    j.bytesRx = 0;
    j.bytesTx = 0;
    j.startedMs = nowMs;
    j.pcDoneMs = 0;
    j.sealed = false;
    j.sentAny = false;
    jobTail_ = static_cast<uint8_t>((jobTail_ + 1u) % kMaxJobs);
    jobCount_++;
    return &j;
  }

  // Front job is the job currently draining to the printer.
  JobEntry* frontJob() { return jobCount_ > 0 ? &jobs_[jobHead_] : nullptr; }
  const JobEntry* frontJob() const { return jobCount_ > 0 ? &jobs_[jobHead_] : nullptr; }

  // Back job is the job currently ingesting from PC (if unsealed).
  JobEntry* ingestJob() {
    if (jobCount_ == 0) return nullptr;
    uint8_t idx = static_cast<uint8_t>((jobTail_ + kMaxJobs - 1u) % kMaxJobs);
    return jobs_[idx].sealed ? nullptr : &jobs_[idx];
  }

  void sealIngestJob(uint32_t nowMs) {
    JobEntry* j = ingestJob();
    if (!j) return;
    j->endSeq = writeSeq_;
    j->pcDoneMs = nowMs;
    j->sealed = true;
  }

  // An aborted PC connection is not EOF. It owns the unsealed tail only.
  void abortIngestJob() {
    JobEntry* j = ingestJob();
    if (!j) return;
    writeSeq_ -= j->bytesRx - j->bytesTx;
    jobTail_ = static_cast<uint8_t>((jobTail_ + kMaxJobs - 1u) % kMaxJobs);
    jobCount_--;
  }

  void popFrontJob() {
    if (jobCount_ == 0) return;
    jobHead_ = static_cast<uint8_t>((jobHead_ + 1u) % kMaxJobs);
    jobCount_--;
  }

  // Discard remaining unread bytes of the front job and pop it (used on mid-stream error/cancel).
  void abortFrontJob() {
    JobEntry* j = frontJob();
    if (!j) return;
    if (j->sealed && readSeq_ < j->endSeq) {
      readSeq_ = j->endSeq;
    } else if (!j->sealed) {
      readSeq_ = writeSeq_;
    }
    popFrontJob();
  }

  // Copy an entire lwIP pbuf chain directly into the PSRAM ring buffer.
  bool writePbuf(const struct pbuf* p) {
    JobEntry* j = ingestJob();
    if (!buf_ || !p || !j) return false;
    uint32_t len = p->tot_len;
    if (len == 0) return true;
    if (len > freeSpace()) return false;

    for (const struct pbuf* q = p; q != nullptr; q = q->next) {
      if (q->len == 0) continue;
      writeBytes(static_cast<const uint8_t*>(q->payload), q->len);
    }
    j->bytesRx += len;
    j->endSeq = writeSeq_;
    uint32_t u = used();
    if (u > peakUsed_) peakUsed_ = u;
    return true;
  }

  // Bytes available to transmit for the front job only (never crosses a job boundary).
  uint32_t frontAvailable() const {
    const JobEntry* j = frontJob();
    if (!j) return 0;
    uint64_t limit = j->sealed ? j->endSeq : writeSeq_;
    return (limit > readSeq_) ? static_cast<uint32_t>(limit - readSeq_) : 0;
  }

  bool isFrontDrained() const {
    const JobEntry* j = frontJob();
    return j != nullptr && j->sealed && readSeq_ >= j->endSeq;
  }

  // Return contiguous pointer and length for zero-wrap reads from readSeq_.
  const uint8_t* peekFrontContiguous(uint32_t* outLen) const {
    uint32_t avail = frontAvailable();
    if (avail == 0 || !buf_) {
      *outLen = 0;
      return nullptr;
    }
    uint32_t idx = static_cast<uint32_t>(readSeq_) & mask_;
    uint32_t toEnd = cap_ - idx;
    *outLen = (avail < toEnd) ? avail : toEnd;
    return buf_ + idx;
  }

  void consumeFront(uint32_t len) {
    readSeq_ += len;
    JobEntry* j = frontJob();
    if (j && len > 0) {
      j->bytesTx += len;
      j->sentAny = true;
    }
  }

  // Discard all buffered data & queued jobs (called on explicit cancel).
  void flushAll() {
    readSeq_ = writeSeq_;
    jobHead_ = 0;
    jobTail_ = 0;
    jobCount_ = 0;
  }

 private:
  void writeBytes(const uint8_t* src, uint32_t len) {
    uint32_t idx = static_cast<uint32_t>(writeSeq_) & mask_;
    uint32_t first = cap_ - idx;
    if (first >= len) {
      memcpy(buf_ + idx, src, len);
    } else {
      memcpy(buf_ + idx, src, first);
      memcpy(buf_, src + first, len - first);
    }
    writeSeq_ += len;
  }

  uint8_t* buf_ = nullptr;
  uint32_t cap_ = 0;
  uint32_t mask_ = 0;
  uint32_t highWater_ = 0;
  uint32_t lowWater_ = 0;
  bool inPsram_ = false;
  uint64_t writeSeq_ = 0;
  uint64_t readSeq_ = 0;
  uint32_t peakUsed_ = 0;
  JobEntry jobs_[kMaxJobs]{};
  uint8_t jobHead_ = 0;
  uint8_t jobTail_ = 0;
  uint8_t jobCount_ = 0;
};

}  // namespace PrintBridge
