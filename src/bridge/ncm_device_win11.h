#pragma once

#include <stdbool.h>
#include <stdint.h>

// Shared ABI between the TinyUSB class driver and the C++ network adapter.
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint32_t set_itf;
  uint32_t ctrl_reqs;
  uint32_t out_cb;
  uint32_t out_ok;
  uint32_t out_fail;
  uint32_t in_cb;
  uint32_t in_tx;
  uint32_t in_fail;
  uint32_t max_in_sz;
  uint16_t tx_last_len;
  int8_t tx_inf;
  int8_t tx_q;
  uint8_t tx_s0;
  uint8_t tx_s1;
  uint8_t tx_kick;
  uint8_t ep_in_busy;
  uint8_t data_active;
  uint8_t rx_armed;
} ncm_diag_t;

bool ncm_link_active(void);
void ncm_request_rx_resume(void);
uint32_t ncm_get_rx_pause_count(void);
void ncm_get_diag(ncm_diag_t* out);
bool ncm_try_xmit(void* ref, uint16_t arg);
void ncm_on_tx_slot_freed(void);

#ifdef __cplusplus
}
#endif
