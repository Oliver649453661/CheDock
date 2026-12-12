#pragma once

#include <esp_heap_caps.h>
#include "lwip/pbuf.h"
#include "lwip/tcp.h"

namespace PrintBridge {

// One receive window per direction. Owned by lwIP's TCP/IP thread. Release the
// incoming pbuf (and its USB slab) immediately, but return receive credit only
// for bytes accepted by the opposite TCP send queue.
class TcpRelay {
 public:
  bool init() {
    if (!buf_) {
      buf_ = static_cast<uint8_t*>(heap_caps_malloc(kCapacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (!buf_) buf_ = static_cast<uint8_t*>(heap_caps_malloc(kCapacity, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    return buf_ != nullptr;
  }

  uint16_t pending() const { return size_; }

  // On failure retain no part of p. lwIP can retry the entire callback.
  bool append(const pbuf* p) {
    if (!buf_ || !p || p->tot_len > kCapacity - size_) return false;
    uint16_t at = (head_ + size_) % kCapacity;
    uint16_t first = (p->tot_len < kCapacity - at) ? p->tot_len : kCapacity - at;
    if (pbuf_copy_partial(p, buf_ + at, first, 0) != first) return false;
    uint16_t rest = p->tot_len - first;
    if (rest && pbuf_copy_partial(p, buf_, rest, first) != rest) return false;
    size_ += p->tot_len;
    return true;
  }

  uint16_t pump(tcp_pcb* src, tcp_pcb* dst) {
    if (!dst || !size_) return 0;
    uint16_t sent = 0;
    while (size_ && tcp_sndbuf(dst)) {
      uint16_t n = (size_ < kCapacity - head_) ? size_ : kCapacity - head_;
      if (n > tcp_sndbuf(dst)) n = tcp_sndbuf(dst);
      if (tcp_write(dst, buf_ + head_, n, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
      head_ = (head_ + n) % kCapacity;
      size_ -= n;
      sent += n;
    }
    if (sent) {
      if (src) tcp_recved(src, sent);
      tcp_output(dst);
    }
    if (!size_) head_ = 0;
    return sent;
  }

  void reset() { head_ = size_ = 0; }

 private:
  static_assert(TCP_WND > 0 && TCP_WND <= UINT16_MAX, "CheDock requires an unscaled lwIP receive window");
  static constexpr uint16_t kCapacity = TCP_WND;
  uint8_t* buf_ = nullptr;
  uint16_t head_ = 0;
  uint16_t size_ = 0;
};

}  // namespace PrintBridge
