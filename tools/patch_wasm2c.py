#!/usr/bin/env python3
"""Adjust wasm2c's generated game-impl.h for the PS2 port (the generated file, not upstream code).

* No call type check on indirect calls: the decomp calls through function-pointer types that
  differ from the callee's (as the original MIPS code may), which arm64 tolerates.
* An indirect call to a table slot with no function (an overlay address at 0x01e00000, or any
  address without a function) goes to the host's dotr_indirect_fallback, which records it.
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
#define DO_CALL_INDIRECT(table, t, x, ...)                                        \\
  ((t)(LIKELY((x) < table.size && table.data[x].func) ? (void *)table.data[x].func \\
                                                       : dotr_indirect_fallback(x)))(__VA_ARGS__)""")
path.write_text(text)
