#pragma once
#include <stdint.h>

namespace PrintBridge {

// Sampled by bridge_ctrl. A quiet link, host suspend, and ordinary backpressure
// are all normal. Only retry after repeated TX timeouts on the SAME stuck IN.
class NcmRecovery {
 public:
  static constexpr uint32_t kStallMs = 3500;
  static constexpr uint32_t kCooldownMs = 60000;

  bool sample(uint32_t now, bool ready, bool blocked, uint32_t completions,
              uint32_t timeouts, uint32_t generation) {
    if (cooling_ && now - lastReset_ >= kCooldownMs) cooling_ = false;
    if (cooling_ || !ready || !blocked) {
      watching_ = false;
      return false;
    }
    if (!watching_ || generation != generation_ || completions != completions_) {
      watching_ = true;
      generation_ = generation;
      completions_ = completions;
      firstTimeouts_ = timeouts;
      since_ = now;
      return false;
    }
    if (now - since_ < kStallMs || timeouts - firstTimeouts_ < 2u) return false;
    resetAt(now);
    return true;
  }

  void resetAt(uint32_t now) {
    lastReset_ = now;
    cooling_ = true;
    watching_ = false;
  }

 private:
  bool watching_ = false;
  bool cooling_ = false;
  uint32_t since_ = 0;
  uint32_t lastReset_ = 0;
  uint32_t generation_ = 0;
  uint32_t completions_ = 0;
  uint32_t firstTimeouts_ = 0;
};

}  // namespace PrintBridge
