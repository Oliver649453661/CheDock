// High-throughput Win11 24H2 (26100.9445+) USB-NCM device class driver for ESP32-S3.
// - Strict NTB16 4B alignment (wNdbIn/OutDivisor=4, zero-gap 36B NDP16 + 48B TX header).
// - Double-buffered 2x3200B RX ping-pong (immediate re-arm before delivery) + lossless USB NAK pause/resume.
// - Double-buffered 2x3200B multi-datagram TX coalescing (up to 6 datagrams/NTB) + event-driven slot wakeups.
#include "tusb_option.h"

#if CFG_TUD_ENABLED && CFG_TUD_NCM

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
#include "class/net/net_device.h"
#include "class/net/ncm.h"

#define NCM_RX_NTB_COUNT   2u
#define NCM_RX_NTB_SIZE    ((uint16_t)CFG_TUD_NCM_OUT_NTB_MAX_SIZE)
#define NCM_TX_NTB_COUNT   2u
#define NCM_TX_NTB_SIZE    ((uint16_t)CFG_TUD_NCM_IN_NTB_MAX_SIZE)
#define NCM_TX_MAX_DGS     6u
#define NCM_TX_NDP_OFFSET  ((uint16_t)sizeof(nth16_t))
#define NCM_TX_NDP_LENGTH  ((uint16_t)(sizeof(ndp16_t) + (NCM_TX_MAX_DGS + 1u) * sizeof(ndp16_datagram_t)))
#define NCM_TX_HDR_SIZE    ((uint16_t)(NCM_TX_NDP_OFFSET + NCM_TX_NDP_LENGTH))  // 12 + 36 = 48 (4B aligned, 0-byte gap)

enum {
  TX_SLOT_EMPTY    = 0,
  TX_SLOT_BUILDING = 1,
  TX_SLOT_READY    = 2,
  TX_SLOT_INFLIGHT = 3
};

static const ntb_parameters_t ntb_parameters = {
  .wLength                 = sizeof(ntb_parameters_t),
  .bmNtbFormatsSupported   = 0x01,  // NTB16 only
  .dwNtbInMaxSize          = NCM_TX_NTB_SIZE,
  .wNdbInDivisor           = 4,
  .wNdbInPayloadRemainder  = 0,
  .wNdbInAlignment         = 4,
  .wReserved               = 0,
  .dwNtbOutMaxSize         = NCM_RX_NTB_SIZE,
  .wNdbOutDivisor          = 4,
  .wNdbOutPayloadRemainder = 0,
  .wNdbOutAlignment        = 4,
  .wNtbOutMaxDatagrams     = CFG_TUD_NCM_OUT_MAX_DATAGRAMS_PER_NTB,
};

typedef struct {
  uint8_t state;
  uint8_t dg_count;
  uint16_t len;
} ncm_tx_slot_t;

typedef struct {
  uint8_t rhport;
  uint8_t itf_comm;
  uint8_t itf_data;
  uint8_t ep_notif;
  volatile uint8_t ep_in;
  uint8_t ep_out;
  uint16_t ep_in_size;
  uint8_t alt_setting;
  volatile bool data_active;
  volatile bool link_up;
  uint8_t notif_stage;  // 0=idle, 1=sent speed, 2=sent conn
  uint16_t tx_seq;
  volatile uint32_t max_ntb_in_size;
  uint16_t max_datagram_size;

  // Double-buffered TX state (guarded by s_tx_mux for short index/state transitions only).
  ncm_tx_slot_t tx_slots[NCM_TX_NTB_COUNT];
  int8_t tx_inflight_idx;
  int8_t tx_queued_idx;
  bool tx_kick_queued;
  uint32_t tx_gen;
  uint16_t tx_last_len;  // Touched only from usbd task.

  // Double-buffered RX state (touched only from usbd task, except atomic resume/pause counters).
  int8_t rx_armed_idx;
  int8_t rx_proc_idx;
  bool rx_ready[NCM_RX_NTB_COUNT];
  uint16_t rx_len[NCM_RX_NTB_COUNT];
  uint16_t rx_ndp_off[NCM_RX_NTB_COUNT];
  uint16_t rx_dg_idx[NCM_RX_NTB_COUNT];
  volatile uint8_t rx_resume_queued;
  volatile uint32_t rx_pause_count;
} ncm_state_t;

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

static portMUX_TYPE s_tx_mux = portMUX_INITIALIZER_UNLOCKED;
static ncm_state_t s_ncm;
static ncm_diag_t s_diag;

CFG_TUD_MEM_SECTION CFG_TUD_MEM_ALIGN static uint8_t s_tx_buf[NCM_TX_NTB_COUNT][NCM_TX_NTB_SIZE];
CFG_TUD_MEM_SECTION CFG_TUD_MEM_ALIGN static uint8_t s_rx_buf[NCM_RX_NTB_COUNT][NCM_RX_NTB_SIZE];
CFG_TUD_MEM_SECTION CFG_TUD_MEM_ALIGN static ncm_notify_t s_notify_buf;
CFG_TUD_MEM_SECTION CFG_TUD_MEM_ALIGN static union {
  uint32_t u32;
  uint16_t u16;
  uint8_t raw[64];
} s_ctrl_buf;

__attribute__((weak)) void ncm_on_tx_slot_freed(void) {}

bool ncm_link_active(void);
void ncm_request_rx_resume(void);
uint32_t ncm_get_rx_pause_count(void);
void ncm_get_diag(ncm_diag_t *out);
bool ncm_try_xmit(void *ref, uint16_t arg);

static void send_notification(uint8_t stage) {
  if (!s_ncm.ep_notif || !__atomic_load_n(&s_ncm.data_active, __ATOMIC_ACQUIRE)) return;
  if (usbd_edpt_busy(s_ncm.rhport, s_ncm.ep_notif)) return;

  memset(&s_notify_buf, 0, sizeof(s_notify_buf));
  if (stage == 0) {
    s_notify_buf.header.bmRequestType = 0xA1;
    s_notify_buf.header.bRequest = 0x2A;
    s_notify_buf.header.wValue = 0;
    s_notify_buf.header.wIndex = s_ncm.itf_comm;
    s_notify_buf.header.wLength = 8;
    uint32_t speed = (tud_speed_get() == TUSB_SPEED_HIGH) ? 480000000u : 12000000u;
    s_notify_buf.downlink = speed;
    s_notify_buf.uplink = speed;
    s_ncm.notif_stage = 1;
    usbd_edpt_xfer(s_ncm.rhport, s_ncm.ep_notif, (uint8_t *)&s_notify_buf, sizeof(tusb_control_request_t) + 8);
  } else if (stage == 1) {
    s_notify_buf.header.bmRequestType = 0xA1;
    s_notify_buf.header.bRequest = 0x00;
    s_notify_buf.header.wValue = __atomic_load_n(&s_ncm.link_up, __ATOMIC_ACQUIRE) ? 1 : 0;
    s_notify_buf.header.wIndex = s_ncm.itf_comm;
    s_notify_buf.header.wLength = 0;
    s_ncm.notif_stage = 2;
    usbd_edpt_xfer(s_ncm.rhport, s_ncm.ep_notif, (uint8_t *)&s_notify_buf, sizeof(tusb_control_request_t));
  }
}

static void reset_rx_state(void) {
  s_ncm.rx_armed_idx = -1;
  s_ncm.rx_proc_idx = -1;
  for (uint8_t i = 0; i < NCM_RX_NTB_COUNT; i++) {
    s_ncm.rx_ready[i] = false;
    s_ncm.rx_len[i] = 0;
    s_ncm.rx_ndp_off[i] = 0;
    s_ncm.rx_dg_idx[i] = 0;
  }
  __atomic_store_n(&s_ncm.rx_resume_queued, 0u, __ATOMIC_RELEASE);
}

// Cap TX NTB assembly below dwNtbInMaxSize and off MPS boundaries so +4B tail zero-pad guarantees
// every Bulk IN transfer ends with a short USB packet (zero ZLPs, never exact dwNtbInMaxSize).
static inline uint32_t tx_usable_max(uint32_t max_in, uint16_t mps) {
  uint32_t cap = (max_in > 4u) ? ((max_in - 4u) & ~3u) : max_in;
  if (mps >= 8u && cap >= mps && (cap % mps) == 0u) {
    cap -= 4u;
  }
  return cap;
}

static void reset_tx_state(bool active) {
  portENTER_CRITICAL(&s_tx_mux);
  s_ncm.tx_gen++;
  s_ncm.data_active = active;
  s_ncm.tx_inflight_idx = -1;
  s_ncm.tx_queued_idx = -1;
  s_ncm.tx_kick_queued = false;
  for (uint8_t i = 0; i < NCM_TX_NTB_COUNT; i++) {
    if (s_ncm.tx_slots[i].state != TX_SLOT_BUILDING) {
      s_ncm.tx_slots[i].state = TX_SLOT_EMPTY;
      s_ncm.tx_slots[i].len = 0;
      s_ncm.tx_slots[i].dg_count = 0;
    }
  }
  portEXIT_CRITICAL(&s_tx_mux);
  s_ncm.tx_last_len = 0;
}

static void try_arm_rx(void) {
  if (!__atomic_load_n(&s_ncm.data_active, __ATOMIC_ACQUIRE) || !s_ncm.ep_out || s_ncm.rx_armed_idx >= 0) return;
  if (usbd_edpt_busy(s_ncm.rhport, s_ncm.ep_out)) return;

  int8_t cand = -1;
  for (int8_t i = 0; i < (int8_t)NCM_RX_NTB_COUNT; i++) {
    if (i != s_ncm.rx_proc_idx && !s_ncm.rx_ready[i]) {
      cand = i;
      break;
    }
  }
  if (cand < 0) return;

  s_ncm.rx_armed_idx = cand;
  if (!usbd_edpt_xfer(s_ncm.rhport, s_ncm.ep_out, s_rx_buf[cand], NCM_RX_NTB_SIZE)) {
    s_ncm.rx_armed_idx = -1;
  }
}

static bool process_rx_slot(int8_t idx) {
  uint8_t *buf = s_rx_buf[idx];
  uint16_t rx_len = s_ncm.rx_len[idx];

  while (s_ncm.rx_ndp_off[idx] != 0) {
    uint16_t ndp_off = s_ncm.rx_ndp_off[idx];
    if (ndp_off + sizeof(ndp16_t) > rx_len) {
      s_ncm.rx_ndp_off[idx] = 0;
      break;
    }
    const ndp16_t *ndp = (const ndp16_t *)(buf + ndp_off);
    if ((ndp->dwSignature != NDP16_SIGNATURE_NCM0 && ndp->dwSignature != NDP16_SIGNATURE_NCM1) ||
        ndp->wLength < sizeof(ndp16_t) + sizeof(ndp16_datagram_t) ||
        ndp_off + ndp->wLength > rx_len) {
      s_ncm.rx_ndp_off[idx] = 0;
      break;
    }
    uint16_t max_entries = (uint16_t)((ndp->wLength - sizeof(ndp16_t)) / sizeof(ndp16_datagram_t));
    const ndp16_datagram_t *dgs = (const ndp16_datagram_t *)(buf + ndp_off + sizeof(ndp16_t));

    while (s_ncm.rx_dg_idx[idx] < max_entries) {
      uint16_t dg_off = dgs[s_ncm.rx_dg_idx[idx]].wDatagramIndex;
      uint16_t dg_len = dgs[s_ncm.rx_dg_idx[idx]].wDatagramLength;
      if (dg_off == 0 || dg_len == 0) {
        s_ncm.rx_dg_idx[idx] = max_entries;
        break;
      }
      if ((uint32_t)dg_off + (uint32_t)dg_len <= rx_len) {
        if (!tud_network_recv_cb(buf + dg_off, dg_len)) {
          __atomic_fetch_add(&s_ncm.rx_pause_count, 1u, __ATOMIC_RELAXED);
          return false;  // Paused mid-NTB; hardware NAK holds USB until freeRxSlab wakes us.
        }
      }
      s_ncm.rx_dg_idx[idx]++;
    }

    uint16_t next_ndp = ndp->wNextNdpIndex;
    if (next_ndp <= ndp_off) {
      s_ncm.rx_ndp_off[idx] = 0;
    } else {
      s_ncm.rx_ndp_off[idx] = next_ndp;
      s_ncm.rx_dg_idx[idx] = 0;
    }
  }
  return true;
}

static void drain_rx_ntbs(void) {
  while (__atomic_load_n(&s_ncm.data_active, __ATOMIC_ACQUIRE)) {
    if (s_ncm.rx_proc_idx < 0) {
      for (int8_t i = 0; i < (int8_t)NCM_RX_NTB_COUNT; i++) {
        if (s_ncm.rx_ready[i]) {
          s_ncm.rx_proc_idx = i;
          break;
        }
      }
      if (s_ncm.rx_proc_idx < 0) break;
    }

    int8_t cur = s_ncm.rx_proc_idx;
    if (!process_rx_slot(cur)) {
      return;  // Still paused on backpressure; keep cur locked in rx_proc_idx.
    }

    s_ncm.rx_ready[cur] = false;
    s_ncm.rx_proc_idx = -1;
    try_arm_rx();  // Immediately hand freed buffer back to DWC2 OUT if unarmed.

    int8_t other = (int8_t)(cur ^ 1);
    if (s_ncm.rx_ready[other]) {
      s_ncm.rx_proc_idx = other;
    }
  }
  try_arm_rx();
}

static void rx_resume_deferred(void *param) {
  (void)param;
  __atomic_store_n(&s_ncm.rx_resume_queued, 0u, __ATOMIC_RELEASE);
  if (!__atomic_load_n(&s_ncm.data_active, __ATOMIC_ACQUIRE)) return;
  drain_rx_ntbs();
}

void ncm_request_rx_resume(void) {
  if (!__atomic_load_n(&s_ncm.data_active, __ATOMIC_ACQUIRE)) return;
  if (__atomic_exchange_n(&s_ncm.rx_resume_queued, 1u, __ATOMIC_ACQ_REL) == 0u) {
    usbd_defer_func(rx_resume_deferred, NULL, false);
  }
}

bool ncm_link_active(void) {
  return __atomic_load_n(&s_ncm.data_active, __ATOMIC_ACQUIRE) &&
         __atomic_load_n(&s_ncm.link_up, __ATOMIC_ACQUIRE);
}

uint32_t ncm_get_rx_pause_count(void) {
  return __atomic_load_n(&s_ncm.rx_pause_count, __ATOMIC_RELAXED);
}

void ncm_get_diag(ncm_diag_t *out) {
  if (!out) return;
  out->set_itf     = __atomic_load_n(&s_diag.set_itf, __ATOMIC_RELAXED);
  out->ctrl_reqs   = __atomic_load_n(&s_diag.ctrl_reqs, __ATOMIC_RELAXED);
  out->out_cb      = __atomic_load_n(&s_diag.out_cb, __ATOMIC_RELAXED);
  out->out_ok      = __atomic_load_n(&s_diag.out_ok, __ATOMIC_RELAXED);
  out->out_fail    = __atomic_load_n(&s_diag.out_fail, __ATOMIC_RELAXED);
  out->in_cb       = __atomic_load_n(&s_diag.in_cb, __ATOMIC_RELAXED);
  out->in_tx       = __atomic_load_n(&s_diag.in_tx, __ATOMIC_RELAXED);
  out->in_fail     = __atomic_load_n(&s_diag.in_fail, __ATOMIC_RELAXED);
  out->max_in_sz   = __atomic_load_n(&s_ncm.max_ntb_in_size, __ATOMIC_ACQUIRE);
  uint8_t ep_in = 0;
  uint8_t rhport = 0;
  portENTER_CRITICAL(&s_tx_mux);
  out->tx_inf      = s_ncm.tx_inflight_idx;
  out->tx_q        = s_ncm.tx_queued_idx;
  out->tx_s0       = s_ncm.tx_slots[0].state;
  out->tx_s1       = s_ncm.tx_slots[1].state;
  out->tx_kick     = s_ncm.tx_kick_queued ? 1u : 0u;
  out->data_active = s_ncm.data_active ? 1u : 0u;
  ep_in            = s_ncm.ep_in;
  rhport           = s_ncm.rhport;
  portEXIT_CRITICAL(&s_tx_mux);
  out->tx_last_len = __atomic_load_n(&s_ncm.tx_last_len, __ATOMIC_RELAXED);
  out->ep_in_busy  = (ep_in != 0 && usbd_edpt_busy(rhport, ep_in)) ? 1u : 0u;
  out->rx_armed    = (s_ncm.rx_armed_idx >= 0) ? 1u : 0u;
}

static void tx_kick_deferred(void *param);

static void tx_try_submit_from_usbd(bool clear_kick_flag) {
  int8_t idx = -1;
  uint16_t block_len = 0;
  uint16_t seq = 0;
  uint8_t ep_in = 0;
  uint32_t max_in = NCM_TX_NTB_SIZE;
  uint16_t mps = 64;

  portENTER_CRITICAL(&s_tx_mux);
  if (clear_kick_flag) {
    s_ncm.tx_kick_queued = false;
  }
  if (s_ncm.data_active && s_ncm.ep_in != 0 && s_ncm.tx_inflight_idx < 0) {
    if (s_ncm.tx_queued_idx >= 0 && s_ncm.tx_slots[s_ncm.tx_queued_idx].state == TX_SLOT_READY) {
      idx = s_ncm.tx_queued_idx;
    } else {
      for (int8_t i = 0; i < (int8_t)NCM_TX_NTB_COUNT; i++) {
        if (s_ncm.tx_slots[i].state == TX_SLOT_READY) {
          idx = i;
          break;
        }
      }
    }
    if (idx >= 0) {
      s_ncm.tx_slots[idx].state = TX_SLOT_INFLIGHT;
      s_ncm.tx_inflight_idx = idx;
      int8_t other = (int8_t)(idx ^ 1);
      s_ncm.tx_queued_idx = (s_ncm.tx_slots[other].state == TX_SLOT_READY) ? other : -1;
      block_len = s_ncm.tx_slots[idx].len;
      seq = s_ncm.tx_seq++;
      ep_in = s_ncm.ep_in;
      max_in = s_ncm.max_ntb_in_size;
      mps = s_ncm.ep_in_size;
    }
  }
  portEXIT_CRITICAL(&s_tx_mux);

  if (idx < 0 || block_len == 0) return;

  // Avoid ZLP and exact dwNtbInMaxSize by adding 4 trailing zero bytes when block_len % mps == 0.
  if (mps > 0u && (block_len % mps) == 0u && (uint32_t)block_len + 4u <= max_in) {
    memset(s_tx_buf[idx] + block_len, 0, 4u);
    block_len = (uint16_t)(block_len + 4u);
  }

  nth16_t *nth = (nth16_t *)s_tx_buf[idx];
  nth->wBlockLength = block_len;
  nth->wSequence = seq;
  __atomic_store_n(&s_ncm.tx_last_len, block_len, __ATOMIC_RELAXED);

  if (usbd_edpt_xfer(s_ncm.rhport, ep_in, s_tx_buf[idx], block_len)) {
    __atomic_fetch_add(&s_diag.in_tx, 1u, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&s_diag.in_fail, 1u, __ATOMIC_RELAXED);
    bool kick_other = false;
    portENTER_CRITICAL(&s_tx_mux);
    s_ncm.tx_slots[idx].state = TX_SLOT_EMPTY;
    s_ncm.tx_slots[idx].len = 0;
    s_ncm.tx_slots[idx].dg_count = 0;
    if (s_ncm.tx_inflight_idx == idx) {
      s_ncm.tx_inflight_idx = -1;
    }
    if (s_ncm.tx_queued_idx >= 0 && !s_ncm.tx_kick_queued) {
      s_ncm.tx_kick_queued = true;
      kick_other = true;
    }
    portEXIT_CRITICAL(&s_tx_mux);
    if (kick_other) {
      usbd_defer_func(tx_kick_deferred, NULL, false);
    }
    ncm_on_tx_slot_freed();
  }
}

static void tx_kick_deferred(void *param) {
  (void)param;
  tx_try_submit_from_usbd(true);
}

void netd_init(void) {
  portENTER_CRITICAL(&s_tx_mux);
  uint32_t next_gen = s_ncm.tx_gen + 1u;
  memset((void *)&s_ncm, 0, sizeof(s_ncm));
  s_ncm.tx_gen = next_gen;
  s_ncm.max_ntb_in_size = NCM_TX_NTB_SIZE;
  s_ncm.max_datagram_size = CFG_TUD_NET_MTU;
  s_ncm.link_up = true;
  s_ncm.tx_inflight_idx = -1;
  s_ncm.tx_queued_idx = -1;
  s_ncm.rx_armed_idx = -1;
  s_ncm.rx_proc_idx = -1;
  portEXIT_CRITICAL(&s_tx_mux);
}

bool netd_deinit(void) {
  netd_init();
  return true;
}

void netd_reset(uint8_t rhport) {
  (void)rhport;
  reset_tx_state(false);
  reset_rx_state();
  s_ncm.alt_setting = 0;
  s_ncm.notif_stage = 0;
  ncm_on_tx_slot_freed();
}

uint16_t netd_open(uint8_t rhport, tusb_desc_interface_t const *itf_desc, uint16_t max_len) {
  if (itf_desc->bInterfaceClass != TUSB_CLASS_CDC ||
      itf_desc->bInterfaceSubClass != CDC_COMM_SUBCLASS_NETWORK_CONTROL_MODEL) {
    return 0;
  }

  s_ncm.rhport = rhport;
  s_ncm.itf_comm = itf_desc->bInterfaceNumber;
  s_ncm.itf_data = (uint8_t)(itf_desc->bInterfaceNumber + 1);
  __atomic_store_n(&s_ncm.max_ntb_in_size, NCM_TX_NTB_SIZE, __ATOMIC_RELEASE);
  s_ncm.max_datagram_size = CFG_TUD_NET_MTU;
  __atomic_store_n(&s_ncm.link_up, true, __ATOMIC_RELEASE);

  uint16_t drv_len = sizeof(tusb_desc_interface_t);
  uint8_t const *p_desc = tu_desc_next(itf_desc);

  while (drv_len < max_len) {
    uint8_t dlen = tu_desc_len(p_desc);
    uint8_t dtype = tu_desc_type(p_desc);
    if (dlen == 0 || dtype == TUSB_DESC_INTERFACE) break;
    if (dtype == TUSB_DESC_ENDPOINT) {
      tusb_desc_endpoint_t const *ep = (tusb_desc_endpoint_t const *)p_desc;
      if (!usbd_edpt_open(rhport, ep)) return 0;
      s_ncm.ep_notif = ep->bEndpointAddress;
    }
    drv_len += dlen;
    p_desc = tu_desc_next(p_desc);
  }

  while (drv_len < max_len) {
    uint8_t dlen = tu_desc_len(p_desc);
    uint8_t dtype = tu_desc_type(p_desc);
    if (dlen == 0) break;
    if (dtype == TUSB_DESC_INTERFACE) {
      tusb_desc_interface_t const *data_itf = (tusb_desc_interface_t const *)p_desc;
      if (data_itf->bInterfaceClass != TUSB_CLASS_CDC_DATA) break;
      s_ncm.itf_data = data_itf->bInterfaceNumber;
      drv_len += dlen;
      p_desc = tu_desc_next(p_desc);
      if (data_itf->bNumEndpoints == 2) {
        uint8_t ep_out = 0, ep_in = 0;
        if (!usbd_open_edpt_pair(rhport, p_desc, 2, TUSB_XFER_BULK, &ep_out, &ep_in)) {
          return 0;
        }
        s_ncm.ep_out = ep_out;
        __atomic_store_n(&s_ncm.ep_in, ep_in, __ATOMIC_RELEASE);
        tusb_desc_endpoint_t const *ep0 = (tusb_desc_endpoint_t const *)p_desc;
        s_ncm.ep_in_size = tu_edpt_packet_size(ep0);
        if (s_ncm.ep_in_size == 0) s_ncm.ep_in_size = 64;
        drv_len += 2 * sizeof(tusb_desc_endpoint_t);
        p_desc += 2 * sizeof(tusb_desc_endpoint_t);
      }
      continue;
    }
    break;
  }

  return drv_len;
}

bool netd_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request) {
  if (request->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD) {
    if (request->bRequest == TUSB_REQ_GET_INTERFACE && request->wIndex == s_ncm.itf_data) {
      if (stage == CONTROL_STAGE_SETUP) {
        s_ctrl_buf.raw[0] = s_ncm.alt_setting;
        return tud_control_xfer(rhport, request, s_ctrl_buf.raw, 1);
      }
      return true;
    }
    if (request->bRequest == TUSB_REQ_SET_INTERFACE && request->wIndex == s_ncm.itf_data && request->wValue < 2) {
      if (stage == CONTROL_STAGE_SETUP) {
        s_ncm.alt_setting = (uint8_t)request->wValue;
        bool active = (request->wValue == 1);
        reset_tx_state(active);
        reset_rx_state();
        ncm_on_tx_slot_freed();
        if (active) {
          __atomic_fetch_add(&s_diag.set_itf, 1u, __ATOMIC_RELAXED);
          tud_network_init_cb();
          send_notification(0);
          try_arm_rx();
        }
        return tud_control_status(rhport, request);
      }
      return true;
    }
    return false;
  }

  if (request->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS) {
    return false;
  }
  if (stage == CONTROL_STAGE_SETUP) {
    __atomic_fetch_add(&s_diag.ctrl_reqs, 1u, __ATOMIC_RELAXED);
  }

  switch (request->bRequest) {
    case NCM_GET_NTB_PARAMETERS:
      if (stage == CONTROL_STAGE_SETUP) {
        return tud_control_xfer(rhport, request, (void *)&ntb_parameters, sizeof(ntb_parameters));
      }
      return true;

    case NCM_GET_NTB_INPUT_SIZE:
      if (stage == CONTROL_STAGE_SETUP) {
        s_ctrl_buf.u32 = __atomic_load_n(&s_ncm.max_ntb_in_size, __ATOMIC_ACQUIRE);
        return tud_control_xfer(rhport, request, &s_ctrl_buf.u32, sizeof(s_ctrl_buf.u32));
      }
      return true;

    case NCM_SET_NTB_INPUT_SIZE:
      if (stage == CONTROL_STAGE_SETUP) {
        return tud_control_xfer(rhport, request, &s_ctrl_buf.u32, sizeof(s_ctrl_buf.u32));
      } else if (stage == CONTROL_STAGE_DATA) {
        uint32_t sz = s_ctrl_buf.u32;
        if (sz < 2048u) sz = 2048u;
        if (sz > NCM_TX_NTB_SIZE) sz = NCM_TX_NTB_SIZE;
        __atomic_store_n(&s_ncm.max_ntb_in_size, sz, __ATOMIC_RELEASE);
      }
      return true;

    case NCM_GET_NTB_FORMAT:
      if (stage == CONTROL_STAGE_SETUP) {
        s_ctrl_buf.u16 = 0;  // NTB16
        return tud_control_xfer(rhport, request, &s_ctrl_buf.u16, sizeof(s_ctrl_buf.u16));
      }
      return true;

    case NCM_SET_NTB_FORMAT:
      if (stage == CONTROL_STAGE_SETUP) {
        if (request->wValue != 0) return false;
        return tud_control_status(rhport, request);
      }
      return true;

    case NCM_GET_CRC_MODE:
      if (stage == CONTROL_STAGE_SETUP) {
        s_ctrl_buf.u16 = 0;
        return tud_control_xfer(rhport, request, &s_ctrl_buf.u16, sizeof(s_ctrl_buf.u16));
      }
      return true;

    case NCM_SET_CRC_MODE:
      if (stage == CONTROL_STAGE_SETUP) {
        if (request->wValue != 0) return false;
        return tud_control_status(rhport, request);
      }
      return true;

    case NCM_GET_MAX_DATAGRAM_SIZE:
      if (stage == CONTROL_STAGE_SETUP) {
        s_ctrl_buf.u16 = s_ncm.max_datagram_size;
        return tud_control_xfer(rhport, request, &s_ctrl_buf.u16, sizeof(s_ctrl_buf.u16));
      }
      return true;

    case NCM_SET_MAX_DATAGRAM_SIZE:
      if (stage == CONTROL_STAGE_SETUP) {
        return tud_control_xfer(rhport, request, &s_ctrl_buf.u16, sizeof(s_ctrl_buf.u16));
      } else if (stage == CONTROL_STAGE_DATA) {
        uint16_t sz = s_ctrl_buf.u16;
        if (sz > CFG_TUD_NET_MTU) sz = CFG_TUD_NET_MTU;
        if (sz >= 64) s_ncm.max_datagram_size = sz;
      }
      return true;

    case NCM_SET_ETHERNET_MULTICAST_FILTERS:
      if (stage == CONTROL_STAGE_SETUP) {
        uint16_t len = request->wLength;
        if (len == 0) return tud_control_status(rhport, request);
        if (len > sizeof(s_ctrl_buf.raw)) len = sizeof(s_ctrl_buf.raw);
        return tud_control_xfer(rhport, request, s_ctrl_buf.raw, len);
      }
      return true;

    case NCM_SET_ETHERNET_PACKET_FILTER:
      if (stage == CONTROL_STAGE_SETUP) {
        return tud_control_status(rhport, request);
      }
      return true;

    default:
      return false;
  }
}

bool netd_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
  (void)rhport;
  if (ep_addr == s_ncm.ep_notif) {
    if (s_ncm.notif_stage == 1) {
      send_notification(1);
    } else {
      s_ncm.notif_stage = 0;
    }
    return true;
  }

  uint8_t ep_in = __atomic_load_n(&s_ncm.ep_in, __ATOMIC_ACQUIRE);
  if (ep_addr == ep_in) {
    __atomic_fetch_add(&s_diag.in_cb, 1u, __ATOMIC_RELAXED);
    if (result != XFER_RESULT_SUCCESS || xferred_bytes != s_ncm.tx_last_len) {
      __atomic_fetch_add(&s_diag.in_fail, 1u, __ATOMIC_RELAXED);
    }
    portENTER_CRITICAL(&s_tx_mux);
    int8_t done = s_ncm.tx_inflight_idx;
    s_ncm.tx_inflight_idx = -1;
    if (done >= 0 && done < (int8_t)NCM_TX_NTB_COUNT) {
      s_ncm.tx_slots[done].state = TX_SLOT_EMPTY;
      s_ncm.tx_slots[done].len = 0;
      s_ncm.tx_slots[done].dg_count = 0;
    }
    portEXIT_CRITICAL(&s_tx_mux);

    // Back-to-back zero-gap submit of coalesced second TX buffer before waking producer.
    tx_try_submit_from_usbd(false);
    ncm_on_tx_slot_freed();
    return true;
  }

  if (ep_addr == s_ncm.ep_out) {
    __atomic_fetch_add(&s_diag.out_cb, 1u, __ATOMIC_RELAXED);
    int8_t done = s_ncm.rx_armed_idx;
    s_ncm.rx_armed_idx = -1;
    if (done < 0 || done >= (int8_t)NCM_RX_NTB_COUNT) {
      try_arm_rx();
      return true;
    }

    if (result == XFER_RESULT_SUCCESS && xferred_bytes >= sizeof(nth16_t)) {
      const nth16_t *nth = (const nth16_t *)s_rx_buf[done];
      if (nth->dwSignature == NTH16_SIGNATURE && nth->wHeaderLength == sizeof(nth16_t) &&
          nth->wBlockLength <= xferred_bytes && nth->wBlockLength <= NCM_RX_NTB_SIZE &&
          nth->wNdpIndex >= sizeof(nth16_t) &&
          nth->wNdpIndex + sizeof(ndp16_t) <= nth->wBlockLength) {
        __atomic_fetch_add(&s_diag.out_ok, 1u, __ATOMIC_RELAXED);
        s_ncm.rx_len[done] = nth->wBlockLength;
        s_ncm.rx_ndp_off[done] = nth->wNdpIndex;
        s_ncm.rx_dg_idx[done] = 0;
        s_ncm.rx_ready[done] = true;
        // Re-arm the alternate RX buffer BEFORE delivering datagrams so USB OUT overlaps memcpy/lwIP.
        try_arm_rx();
        drain_rx_ntbs();
        return true;
      }
      __atomic_fetch_add(&s_diag.out_fail, 1u, __ATOMIC_RELAXED);
    } else {
      __atomic_fetch_add(&s_diag.out_fail, 1u, __ATOMIC_RELAXED);
    }
    try_arm_rx();
    return true;
  }

  return true;
}

void tud_network_recv_renew(void) {}

bool tud_network_can_xmit(uint16_t size) {
  if (size == 0) return false;
  bool can = false;
  portENTER_CRITICAL(&s_tx_mux);
  if (s_ncm.data_active && s_ncm.ep_in != 0) {
    uint32_t usable_max = tx_usable_max(s_ncm.max_ntb_in_size, s_ncm.ep_in_size);
    if (s_ncm.tx_queued_idx >= 0) {
      const ncm_tx_slot_t *q = &s_ncm.tx_slots[s_ncm.tx_queued_idx];
      if (q->state == TX_SLOT_READY && q->dg_count < NCM_TX_MAX_DGS &&
          (((uint32_t)q->len + size + 3u) & ~3u) <= usable_max) {
        can = true;
      }
    }
    if (!can && (((uint32_t)NCM_TX_HDR_SIZE + size + 3u) & ~3u) <= usable_max) {
      for (uint8_t i = 0; i < NCM_TX_NTB_COUNT; i++) {
        if (s_ncm.tx_slots[i].state == TX_SLOT_EMPTY) {
          can = true;
          break;
        }
      }
    }
  }
  portEXIT_CRITICAL(&s_tx_mux);
  return can;
}

bool ncm_try_xmit(void *ref, uint16_t arg) {
  if (arg == 0) return false;

  int8_t idx = -1;
  uint16_t write_off = 0;
  uint8_t dg_idx = 0;
  uint32_t usable_max = 0;
  uint32_t gen = 0;

  portENTER_CRITICAL(&s_tx_mux);
  if (s_ncm.data_active && s_ncm.ep_in != 0) {
    usable_max = tx_usable_max(s_ncm.max_ntb_in_size, s_ncm.ep_in_size);
    gen = s_ncm.tx_gen;
    // Prefer coalescing into an already-queued READY slot while the other slot is on the USB wire.
    if (s_ncm.tx_queued_idx >= 0) {
      ncm_tx_slot_t *q = &s_ncm.tx_slots[s_ncm.tx_queued_idx];
      if (q->state == TX_SLOT_READY && q->dg_count < NCM_TX_MAX_DGS &&
          (((uint32_t)q->len + arg + 3u) & ~3u) <= usable_max) {
        idx = s_ncm.tx_queued_idx;
        q->state = TX_SLOT_BUILDING;
        write_off = q->len;
        dg_idx = q->dg_count;
      }
    }
    if (idx < 0 && (((uint32_t)NCM_TX_HDR_SIZE + arg + 3u) & ~3u) <= usable_max) {
      for (int8_t i = 0; i < (int8_t)NCM_TX_NTB_COUNT; i++) {
        if (s_ncm.tx_slots[i].state == TX_SLOT_EMPTY) {
          idx = i;
          s_ncm.tx_slots[i].state = TX_SLOT_BUILDING;
          s_ncm.tx_slots[i].len = NCM_TX_HDR_SIZE;
          s_ncm.tx_slots[i].dg_count = 0;
          write_off = NCM_TX_HDR_SIZE;
          dg_idx = 0;
          break;
        }
      }
    }
  }
  portEXIT_CRITICAL(&s_tx_mux);

  if (idx < 0) return false;

  uint8_t *buf = s_tx_buf[idx];
  if (dg_idx == 0) {
    memset(buf, 0, NCM_TX_HDR_SIZE);
  }

  uint16_t copied = tud_network_xmit_cb(buf + write_off, ref, arg);
  uint32_t padded_end = ((uint32_t)write_off + copied + 3u) & ~3u;
  if (copied == 0 || padded_end > usable_max) {
    bool kick_prev = false;
    portENTER_CRITICAL(&s_tx_mux);
    if (!s_ncm.data_active || gen != s_ncm.tx_gen || dg_idx == 0) {
      s_ncm.tx_slots[idx].state = TX_SLOT_EMPTY;
      s_ncm.tx_slots[idx].len = 0;
      s_ncm.tx_slots[idx].dg_count = 0;
    } else {
      s_ncm.tx_slots[idx].state = TX_SLOT_READY;
      if (s_ncm.tx_inflight_idx < 0 && !s_ncm.tx_kick_queued) {
        s_ncm.tx_kick_queued = true;
        kick_prev = true;
      }
    }
    portEXIT_CRITICAL(&s_tx_mux);
    if (kick_prev) {
      usbd_defer_func(tx_kick_deferred, NULL, false);
    }
    return false;
  }

  if (padded_end > (uint32_t)write_off + copied) {
    memset(buf + write_off + copied, 0, padded_end - ((uint32_t)write_off + copied));
  }

  nth16_t *nth = (nth16_t *)buf;
  nth->dwSignature   = NTH16_SIGNATURE;
  nth->wHeaderLength = sizeof(nth16_t);
  nth->wBlockLength  = (uint16_t)padded_end;
  nth->wNdpIndex     = NCM_TX_NDP_OFFSET;

  ndp16_t *ndp = (ndp16_t *)(buf + NCM_TX_NDP_OFFSET);
  ndp->dwSignature   = NDP16_SIGNATURE_NCM0;
  ndp->wLength       = NCM_TX_NDP_LENGTH;
  ndp->wNextNdpIndex = 0;

  ndp16_datagram_t *dgs = (ndp16_datagram_t *)(buf + NCM_TX_NDP_OFFSET + sizeof(ndp16_t));
  dgs[dg_idx].wDatagramIndex  = write_off;
  dgs[dg_idx].wDatagramLength = copied;
  dgs[dg_idx + 1u].wDatagramIndex  = 0;
  dgs[dg_idx + 1u].wDatagramLength = 0;

  bool need_kick = false;
  bool accepted = false;
  portENTER_CRITICAL(&s_tx_mux);
  if (s_ncm.data_active && gen == s_ncm.tx_gen) {
    s_ncm.tx_slots[idx].dg_count = (uint8_t)(dg_idx + 1u);
    s_ncm.tx_slots[idx].len = (uint16_t)padded_end;
    s_ncm.tx_slots[idx].state = TX_SLOT_READY;
    if (s_ncm.tx_queued_idx < 0) {
      s_ncm.tx_queued_idx = idx;
    }
    if (s_ncm.tx_inflight_idx < 0 && !s_ncm.tx_kick_queued) {
      s_ncm.tx_kick_queued = true;
      need_kick = true;
    }
    accepted = true;
  } else {
    s_ncm.tx_slots[idx].state = TX_SLOT_EMPTY;
    s_ncm.tx_slots[idx].len = 0;
    s_ncm.tx_slots[idx].dg_count = 0;
  }
  portEXIT_CRITICAL(&s_tx_mux);

  if (need_kick) {
    usbd_defer_func(tx_kick_deferred, NULL, false);
  }
  return accepted;
}

void tud_network_xmit(void *ref, uint16_t arg) {
  (void)ncm_try_xmit(ref, arg);
}

static void link_state_deferred(void *param) {
  (void)param;
  send_notification(0);
}

void tud_network_link_state(uint8_t rhport, bool is_up) {
  (void)rhport;
  __atomic_store_n(&s_ncm.link_up, is_up, __ATOMIC_RELEASE);
  usbd_defer_func(link_state_deferred, NULL, false);
}

#endif
