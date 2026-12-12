#!/usr/bin/env python3
"""Adjust wasm2c's generated game-impl.h for the PS2 port (the generated file, not upstream code).

* No call type check on indirect calls: the decomp calls through function-pointer types that
  differ from the callee's (as the original MIPS code may), which arm64 tolerates.
* An indirect call through a PS2 code address goes to the function placed there (dotr_code,
  one pointer per 4-byte address instead of a wasm table slot per byte address). One with no
  function (an overlay address at 0x01e00000, or any other) goes to the host's
  dotr_indirect_fallback, which records it.
* Linear memory is addressed through the host's 16 MB segment table (platform/host/segmem.h)
  instead of one flat block, and wasm2c's own bounds checks are dropped (DOTR_SEG_CHECK builds
  check every access against the mapped regions instead).
* The calls in the generated game_N.c files pass `table.data[x].module_instance`, which reads past
  the table for such an index before the call is made. There is one module, so that is always
  `instance`.

usage: patch_wasm2c.py <game-impl.h> [game_N.c ...]
"""
import re
import sys
from pathlib import Path

MODULE_INSTANCE = re.compile(r"instance->(\w+)\.data\[[^\]]+\]\.module_instance")
for c in sys.argv[2:]:
    cpath = Path(c)
    ctext, n = MODULE_INSTANCE.subn("instance", cpath.read_text())
    cpath.write_text(ctext)

path = Path(sys.argv[1])
text = path.read_text()
check = """#define CHECK_CALL_INDIRECT(table, ft, x)                       \\
  (LIKELY((x) < table.size && ft == table.data[x].func_type) || \\
   func_types_eq_slowpath(&(table), ft, x))"""
do = "#define DO_CALL_INDIRECT(table, t, x, ...) ((t)table.data[x].func)(__VA_ARGS__)"
if check not in text or do not in text:
    sys.exit("patch_wasm2c.py: unexpected wasm2c output (CALL_INDIRECT macros changed)")
text = text.replace(check, "#define CHECK_CALL_INDIRECT(table, ft, x) 0")
text = text.replace(do, """void *dotr_indirect_fallback(uint32_t index);
/* Functions with a PS2 address, indexed by address / 4 (filled by the host from dotr_fnmap). */
extern void **dotr_code;
extern uint32_t dotr_code_limit;
static inline void *dotr_indirect_target(const wasm_rt_funcref_table_t *table, uint32_t x) {
  if (LIKELY(x < table->size && table->data[x].func))
    return (void *)table->data[x].func;
  if (LIKELY(!(x & 3) && x < dotr_code_limit && dotr_code[x >> 2]))
    return dotr_code[x >> 2];
  return dotr_indirect_fallback(x);
}
#define DO_CALL_INDIRECT(table, t, x, ...) ((t)dotr_indirect_target(&(table), (x)))(__VA_ARGS__)""")
anchor = "// When using guard pages, reads have to be immediately consumed"
if anchor not in text:
    sys.exit("patch_wasm2c.py: unexpected wasm2c output (memory check macros changed)")
text = text.replace(anchor, """/* dotr: PS2 addresses go through the segment table (platform/host/segmem.h). */
#include "segmem.h"
#undef MEM_ADDR
#undef MEM_ADDR_MEMOP
#undef RANGE_CHECK
#undef MEMCHECK_DEFAULT32
#undef MEMCHECK_GENERAL
#define MEM_ADDR(mem, addr, n) DOTR_SEG_ADDR(addr, n)
#define MEM_ADDR_MEMOP(mem, addr, n) DOTR_SEG_ADDR(addr, n)
#define RANGE_CHECK(mem, offset, len)
#define MEMCHECK_DEFAULT32(mem, local_memory_size, a, t)
#define MEMCHECK_GENERAL(mem, a, t)

""" + anchor, 1)
# dotr: every store and bulk write flags its RAM page (segmem.h dotr_dirty)
store_old = """    wasm_rt_memcpy(MEM_ADDR_MEMOP(mem, addr, sizeof(t1)), &wrapped,    \\
                   sizeof(t1));                                        \\
"""
store_new = """    wasm_rt_memcpy(MEM_ADDR_MEMOP(mem, addr, sizeof(t1)), &wrapped,    \\
                   sizeof(t1));                                        \\
    DOTR_DIRTY(addr);                                                  \\
"""
if text.count(store_old) != 1:
    sys.exit("patch_wasm2c.py: unexpected wasm2c output (DEFINE_STORE changed)")
text = text.replace(store_old, store_new, 1)
fill_old = "  memset(MEM_ADDR(mem, d, n), val, n);"
copy_old = "  memmove(MEM_ADDR(dest, dest_addr, n), MEM_ADDR(src, src_addr, n), n);"
if text.count(fill_old) != 1 or text.count(copy_old) != 1:
    sys.exit("patch_wasm2c.py: unexpected wasm2c output (memory_fill/copy changed)")
text = text.replace(fill_old, "  dotr_mark((uint32_t)d, (uint32_t)n);\n" + fill_old, 1)
text = text.replace(copy_old, "  dotr_mark((uint32_t)dest_addr, (uint32_t)n);\n" + copy_old, 1)
path.write_text(text)
