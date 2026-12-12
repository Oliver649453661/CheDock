#include <cassert>
#include <cstdio>
#include "../src/bridge/ncm_recovery.h"

using PrintBridge::NcmRecovery;

int main() {
  NcmRecovery monitor;
  // Actual stopped trace: 39,200 IN completions, both slots occupied.
  assert(!monitor.sample(0, true, true, 39200, 278, 1));
  assert(!monitor.sample(3499, true, true, 39200, 307, 1));
  assert(monitor.sample(3500, true, true, 39200, 307, 1));
  for (uint32_t t = 3501; t < 63500; t += 100)
    assert(!monitor.sample(t, true, true, 39200, 339, 1));
  assert(!monitor.sample(63500, true, true, 39200, 340, 1));
  assert(!monitor.sample(67000, true, true, 39200, 341, 1));  // single timeout
  assert(!monitor.sample(67500, true, true, 39201, 342, 1));  // progress
  assert(!monitor.sample(71500, true, true, 39201, 344, 2));  // new interface
  assert(!monitor.sample(77000, false, true, 39201, 360, 2)); // host suspend
  assert(!monitor.sample(85000, true, true, 39201, 400, 2));
  assert(!monitor.sample(88600, true, false, 39201, 410, 2)); // queue drained
  for (uint32_t i = 0; i < 50000; ++i)
    assert(!monitor.sample(89000 + i * 200, true, true, i, i, 2));
  NcmRecovery wrap;
  assert(!wrap.sample(UINT32_MAX - 1000, true, true, 4, UINT32_MAX - 1, 2));
  assert(!wrap.sample(2498, true, true, 4, 0, 2));
  assert(wrap.sample(2499, true, true, 4, 0, 2));
  std::puts("PASS: stuck IN, timeout threshold, cooldown, progress, re-enumeration, suspend and wrap");
}
