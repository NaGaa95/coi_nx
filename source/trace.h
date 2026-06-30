/* trace.h -- trampoline hooks for tracing/patching engine functions
 *
 * hook_arm64 alone can't log-and-continue (it overwrites the entry). trace_hook
 * builds a trampoline holding the original prologue + a jump back, so a C
 * wrapper can log then call through. Apply hooks BEFORE so_finalize (load_base
 * is still writable); the trampoline jumps to the runtime load_virtbase code.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __TRACE_H__
#define __TRACE_H__

#include <stdint.h>

void trace_init(void);

// base = writable load_base address (pre-finalize), rx = runtime load_virtbase
// address, wrapper = the C function to redirect to. Returns the trampoline
// (call it to run the original). The function's first 16 bytes (4 insns) must
// not be PC-relative.
void *trace_hook_raw(uintptr_t base, uintptr_t rx, void *wrapper);

// map the trampoline buffer as executable. Call after all trace_hook_raw calls
// (and it can be before or after so_finalize), before the game runs.
void trace_finalize(void);

#endif
