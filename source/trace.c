/* trace.c -- trampoline hooks (see trace.h) */

#include <switch.h>
#include <string.h>
#include <malloc.h>

#include "so_util.h"
#include "util.h"
#include "trace.h"

#define TRAMP_SIZE 0x4000

#ifdef __SWITCH2__
// kaiHEN's code mapping (libkaihen, see so_util.c)
Result __nx_jit_map_code(void *rx_addr, void *src_addr, size_t size);
#endif

static uint8_t *g_tramp_src;            // writable heap buffer (trampoline code)
static uint8_t *g_tramp_rx;             // executable alias (valid after trace_finalize)
static size_t   g_tramp_off;
static VirtmemReservation *g_tramp_rv;

void trace_init(void) {
  // writable heap buffer; mapped as code (in trace_finalize) only once all
  // trampoline bytes are written
  g_tramp_src = memalign(0x1000, TRAMP_SIZE);
  memset(g_tramp_src, 0, TRAMP_SIZE);

  virtmemLock();
  g_tramp_rx = virtmemFindCodeMemory(TRAMP_SIZE, 0x1000);
  g_tramp_rv = virtmemAddReservation(g_tramp_rx, TRAMP_SIZE);
  virtmemUnlock();
}

void *trace_hook_raw(uintptr_t base, uintptr_t rx, void *wrapper) {
  if (!g_tramp_src || g_tramp_off + 32 > TRAMP_SIZE)
    return NULL;

  uint8_t *src = g_tramp_src + g_tramp_off;
  uint8_t *trx = g_tramp_rx + g_tramp_off;

  // copy the original 4 prologue instructions, then jump back to insn #5
  memcpy(src, (void *)base, 16);
  uint32_t *t = (uint32_t *)(src + 16);
  t[0] = 0x58000051u; // LDR X17, #8
  t[1] = 0xd61f0220u; // BR X17
  *(uint64_t *)(t + 2) = rx + 16;
  g_tramp_off += 32;

  // redirect the function entry (writable load_base copy) to the wrapper
  hook_arm64(base, (uintptr_t)wrapper);

  return trx; // executable once trace_finalize() has run
}

void trace_finalize(void) {
  if (!g_tramp_src)
    return;
  armDCacheFlush(g_tramp_src, TRAMP_SIZE);
#ifdef __SWITCH2__
  __nx_jit_map_code(g_tramp_rx, g_tramp_src, TRAMP_SIZE);
#else
  svcMapProcessCodeMemory(envGetOwnProcessHandle(), (u64)g_tramp_rx, (u64)g_tramp_src, TRAMP_SIZE);
  svcSetProcessMemoryPermission(envGetOwnProcessHandle(), (u64)g_tramp_rx, TRAMP_SIZE, Perm_Rx);
#endif
  armICacheInvalidate(g_tramp_rx, TRAMP_SIZE);
}
