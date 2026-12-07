/* wasm-rt-impl.c includes <sys/mman.h> unconditionally, but uses it only with guard pages or a
 * signal handler, neither of which the 3DS build has (WASM_RT_USE_MMAP=0, bounds-check mode).
 * newlib for the 3DS has no such header. */
#pragma once
