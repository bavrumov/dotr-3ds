#!/usr/bin/env python3
"""Bind the decomp's external symbols to their PS2 addresses in the whole-program LLVM IR.

The decomp references the original executable's data and library routines by name (`gSzGame_gl`,
`data_002921a0`, `func_0019a5c8`, and per-caller views such as `func_001cdeb0_view`). The upstream
build resolves those names with per-function address lists in config/ntsc-u/function-builds.json.
This tool does the same for one linked module (llvm-dis text):

* a declared function whose address has a definition in the module (a decomp function, or a
  platform implementation named for that address) is redirected to that definition, so every
  per-caller view becomes a direct call (mismatched views are adapted by the wasm backend);
* a declared function at an address with no definition gets a generated stub that reports the hit
  (`dotr_stub_hit`) and returns 0; platform code overrides a stub by defining the function;
* an external data symbol becomes the constant address `inttoptr (i32 ADDR to ptr)`;
* `dotr_fnmap`/`dotr_fnmap_count` list (PS2 address, function) for every function with a known
  address, so the runtime can make an indirect call through an original code address work.

usage: bind_symbols.py <decomp-root> <placeholders.txt> <in.ll> <out.ll> [report.txt]
"""
import re
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import decomp_sources  # noqa: E402

IDENT = r'[-a-zA-Z$._][-a-zA-Z$._0-9]*'
DECLARE = re.compile(rf'^declare\b[^@\n]*@({IDENT})\((.*)\).*$', re.M)
DEFINE_HEAD = re.compile(rf'^define\b[^@\n]*?(\S+) @({IDENT})\(', re.M)
EXTERN = re.compile(rf'^@({IDENT}) = external (?:[a-z_]+ )*(?:global|constant) .*$', re.M)
REF = re.compile(rf'@({IDENT})')
SUFFIX = re.compile(r'_([0-9a-f]{8})$')
PLATFORM_FN = re.compile(r'^func_[0-9a-f]{8}$')
CODE_END = 0x290000
# The Sony library and C runtime block: nothing here is decompiled; platform/wasm implements it.
LIBRARY_START, LIBRARY_END = 0x17b48c, 0x1a6c80


def definitions(text):
    """Yield (name, return type, parameter text) for every function definition. Parameters are
    found by matching parentheses: attributes such as captures(none) nest them."""
    for m in DEFINE_HEAD.finditer(text):
        depth, i = 1, m.end()
        while depth and i < len(text):
            depth += text[i] == "("
            depth -= text[i] == ")"
            i += 1
        yield m.group(2), m.group(1), text[m.end():i - 1]


def load_placeholders(path: Path):
    table = {}
    for line in path.read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            name, addr = line.split()
            table[name] = int(addr, 16)
    return table


def main():
    decomp, placeholders, src, dst, *rest = sys.argv[1:]
    report = Path(rest[0]) if rest else None
    syms = decomp_sources.symbols(Path(decomp))
    holders = load_placeholders(Path(placeholders))
    ll = Path(src).read_text()

    defined = {name for name, _, _ in definitions(ll)}
    declared = {m.group(1): m.group(0) for m in DECLARE.finditer(ll)}
    externs = {m.group(1): m.group(0) for m in EXTERN.finditer(ll)}

    def address_of(name):
        if name in syms:
            return syms[name][0]
        if name in holders:
            return holders[name]
        if name + "_merge" in syms:
            return syms[name + "_merge"][0]
        m = SUFFIX.search(name)
        return int(m.group(1), 16) if m else None

    # Address -> the defined function that implements it. Prefer decomp names (their own address),
    # then any other defined name registered at the address.
    impl = {}
    for name in sorted(defined):
        if name in syms:
            addr = syms[name][0]
            if syms[name][1] == "func" or addr not in impl:
                impl[addr] = name
        elif PLATFORM_FN.match(name):  # platform code names an address it implements
            impl.setdefault(int(name[5:], 16), name)

    replace = {}
    stubs = {}
    unresolved = []
    linker = []
    for name in declared:
        if name.startswith("llvm.") or name in defined:
            continue
        addr = address_of(name)
        if addr is None:
            linker.append(name)  # C library or host import: wasm-ld resolves it
            continue
        if addr in impl and LIBRARY_START <= addr < LIBRARY_END and PLATFORM_FN.match(impl[addr]) \
                and not name.startswith("func_") and not SUFFIX.search(name):
            # A C library name (strlen, strcpy, ...) whose PS2 address the platform layer
            # implements by calling that same libc function: binding it to the address would make
            # the platform function call itself. wasi-libc provides it instead.
            linker.append(name)
        elif addr in impl:
            replace[name] = "@" + impl[addr]
        else:
            canon = f"func_{addr:08x}"
            stubs.setdefault(addr, canon)
            if name != canon:
                replace[name] = "@" + canon
    data = {}
    for name in externs:
        addr = address_of(name)
        if addr is None:
            unresolved.append(name)
            continue
        data[name] = addr
        replace[name] = f"inttoptr (i32 {addr} to ptr)"

    # Rewrite.
    out = EXTERN.sub(lambda m: "" if m.group(1) in data else m.group(0), ll)
    out = DECLARE.sub(lambda m: "" if m.group(1) in replace or m.group(1) in stubs.values()
                      else m.group(0), out)
    out = REF.sub(lambda m: replace.get(m.group(1), m.group(0)), out)

    # Direct calls whose type differs from the definition (per-caller views, and `long` meaning
    # 64 bits in EE code but pointer-sized in the headers' host branches) are rewritten to the
    # definition's type with explicit casts. The wasm backend would otherwise turn the i32/i64
    # cases into traps.
    sig = {}
    for name, ret, params in definitions(out):
        sig[name] = (ret, [param_type(p) for p in split_params(params)])
    for addr, canon in stubs.items():
        sig[canon] = ("i32", [])
    out, passed = passthrough(out, sig)
    if passed:
        sig = {}
        for name, ret, params in definitions(out):
            sig[name] = (ret, [param_type(p) for p in split_params(params)])
        for addr, canon in stubs.items():
            sig[canon] = ("i32", [])
    out, v0_report = v0_returns(out, sig)
    out, adapted = adapt_calls(out, sig)

    lines = [out, "", "; ---- generated by bind_symbols.py ----"]
    if "dotr_stub_hit" not in defined:
        lines.append("declare void @dotr_stub_hit(i32)")
    for addr, canon in sorted(stubs.items()):
        lines.append(f"define weak i32 @{canon}() {{\n  call void @dotr_stub_hit(i32 {addr})\n"
                     f"  ret i32 0\n}}")
    mismatches = adapted
    passthrough_report = passed
    fnmap = {addr: name for addr, name in impl.items()}
    for addr, canon in stubs.items():
        fnmap.setdefault(addr, canon)
    entries = ", ".join(f"{{ i32, ptr }} {{ i32 {a}, ptr @{n} }}" for a, n in sorted(fnmap.items()))
    lines.append(f"@dotr_fnmap = constant [{len(fnmap)} x {{ i32, ptr }}] [{entries}]")
    lines.append(f"@dotr_fnmap_count = constant i32 {len(fnmap)}")
    Path(dst).write_text("\n".join(lines) + "\n")

    if report:
        with report.open("w") as f:
            f.write(f"redirected aliases: {sum(1 for v in replace.values() if v.startswith('@'))}\n")
            f.write(f"data symbols bound: {len(data)}\n")
            f.write(f"library stubs generated: {len(stubs)}\n")
            for addr, canon in sorted(stubs.items()):
                names = sorted(n for n in declared if address_of(n) == addr)
                f.write(f"  stub 0x{addr:06x} {' '.join(names)}\n")
            f.write(f"unresolved data: {len(unresolved)} {' '.join(sorted(unresolved))}\n")
            f.write(f"left to the linker: {' '.join(sorted(linker))}\n")
            f.write(f"register pass-through (hidden arguments forwarded): {len(passthrough_report)}\n")
            for x in passthrough_report:
                f.write(f"  {x}\n")
            f.write(f"void definitions returning $v0 (their last call's result): {len(v0_report)}\n")
            for x in v0_report:
                f.write(f"  {x}\n")
            f.write(f"call sites adapted to the definition's type: "
                    f"{sum(len(v) for v in mismatches.values())} to {len(mismatches)} functions\n")
            for t, ms in sorted(mismatches.items()):
                for x in sorted(ms):
                    f.write(f"  {t} <- {x}\n")
    if unresolved:
        sys.stderr.write("unresolved data symbols: " + " ".join(sorted(unresolved)) + "\n")
        sys.exit(1)


def split_params(text):
    depth, cur, out = 0, "", []
    for ch in text:
        if ch in "({[<":
            depth += 1
        elif ch in ")}]>":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur)
    return out


ATTR_WORDS = {"noundef", "signext", "zeroext", "nonnull", "inreg", "returned", "nocapture",
              "readonly", "writeonly", "noalias", "immarg", "nofree", "dead_on_unwind", "writable"}
ATTR_CALLS = ("align", "dereferenceable", "dereferenceable_or_null", "nofpclass", "range",
              "captures", "initializes")
SCALARS = {"i1", "i8", "i16", "i32", "i64", "ptr", "float", "double", "void"}
CALL_LINE = re.compile(rf'^(\s*)(?:(%[-\w.]+) = )?((?:tail |musttail |notail )?call )(.*?)@({IDENT})\(')


def strip_attrs(text):
    """Split an argument or parameter into (type, value) without its attributes."""
    toks = text.strip().split(" ", 1)
    ty, rest = toks[0], (toks[1] if len(toks) > 1 else "")
    while rest:
        word = rest.split(" ", 1)[0]
        base = word.split("(", 1)[0]
        if word in ATTR_WORDS:
            rest = rest[len(word):].lstrip()
        elif base in ATTR_CALLS and "(" in word:
            depth, i = 0, 0
            for i, ch in enumerate(rest):
                depth += ch == "("
                depth -= ch == ")"
                if ch == ")" and depth == 0:
                    break
            rest = rest[i + 1:].lstrip()
        elif base == "align":
            rest = rest.split(" ", 2)[2] if rest.count(" ") >= 2 else ""
        else:
            break
    return ty, rest


def param_type(text):
    return strip_attrs(text)[0]


_tmp = [0]


def tmp():
    _tmp[0] += 1
    return f"%dotr.cast.{_tmp[0]}"


def cast(from_ty, to_ty, value, name, emit):
    """Emit instructions converting value to to_ty; the final one is named `name`."""
    if from_ty == to_ty:
        return value
    bits = {"i1": 1, "i8": 8, "i16": 16, "i32": 32, "i64": 64, "ptr": 32, "float": 32, "double": 64}
    if from_ty == "ptr" and not to_ty.startswith("i"):
        return cast("i32", to_ty, cast("ptr", "i32", value, tmp(), emit), name, emit)
    if to_ty == "ptr" and not from_ty.startswith("i"):
        mid = "i64" if from_ty == "double" else "i32"
        return cast(mid, "ptr", cast(from_ty, mid, value, tmp(), emit), name, emit)
    if from_ty == "ptr" and to_ty.startswith("i"):
        op = "ptrtoint"
    elif to_ty == "ptr" and from_ty.startswith("i"):
        op = "inttoptr"
    elif from_ty.startswith("i") and to_ty.startswith("i"):
        op = "trunc" if bits[from_ty] > bits[to_ty] else "sext"
    elif from_ty in ("float", "double") and to_ty in ("float", "double"):
        op = "fpext" if to_ty == "double" else "fptrunc"
    elif bits[from_ty] == bits[to_ty]:
        op = "bitcast"
    elif from_ty in ("float", "double"):
        mid = "i32" if from_ty == "float" else "i64"
        return cast(mid, to_ty, cast(from_ty, mid, value, tmp(), emit), name, emit)
    else:
        mid = "i32" if to_ty == "float" else "i64"
        return cast(mid, to_ty, cast(from_ty, mid, value, tmp(), emit), name, emit)
    if from_ty == "ptr" and to_ty == "i64":
        t = tmp()
        emit(f"{t} = ptrtoint ptr {value} to i32")
        emit(f"{name} = zext i32 {t} to i64")
        return name
    emit(f"{name} = {op} {from_ty} {value} to {to_ty}")
    return name


def zero(ty):
    return {"ptr": "null", "float": "0.0", "double": "0.0"}.get(ty, "0")


def call_args(line, m):
    """The argument text of the call matched by CALL_LINE at m, and the index just past it."""
    depth, i = 1, m.end()
    while depth and i < len(line):
        depth += line[i] == "("
        depth -= line[i] == ")"
        i += 1
    return line[m.end():i - 1], i - 1


def passthrough(text, sig):
    """Register pass-through for dispatchers declared with too few parameters.

    On the EE, arguments travel in $a0-$a7. A dispatcher such as Ta_ManageHandEffect is written
    (and decompiled) as taking one argument and tail-calling Ta_Eff_Hand_Fusion(eInfo, Temp, ID)
    with that one: in the original binary the callee still receives Temp and ID, because the
    dispatcher's callers put them in $a1/$a2 and nothing overwrites them. Compiled as C, those
    arguments would be lost (the callers' extras dropped, the callee's missing ones zero).

    For each function F whose callers pass more integer-class arguments than F declares, and whose
    body calls a function with fewer integer-class arguments than that one declares, F gets hidden
    parameters for the missing positions (%dotr.pass.N) and forwards them into those calls. Only
    functions without float parameters are changed. Returns the new text and a report list."""
    def is_float(t):
        return t == "float"

    # Integer-class argument counts callers pass to each defined function.
    caller_max = defaultdict(int)
    for line in text.split("\n"):
        m = CALL_LINE.match(line)
        if not m or m.group(5) not in sig:
            continue
        args, _ = call_args(line, m)
        n = sum(1 for a in split_params(args) if not is_float(strip_attrs(a)[0]))
        caller_max[m.group(5)] = max(caller_max[m.group(5)], n)

    lines = text.split("\n")
    report = []
    i = 0
    while i < len(lines):
        head = DEFINE_HEAD.match(lines[i])
        if not head or not lines[i].rstrip().endswith("{"):
            i += 1
            continue
        fname = head.group(2)
        fret, fparams = sig.get(fname, (None, None))
        end = i
        while end < len(lines) and lines[end] != "}":
            end += 1
        if fparams is None or "..." in fparams or any(map(is_float, fparams)) \
                or caller_max[fname] <= len(fparams):
            i = end + 1
            continue
        hidden = {}  # integer position -> (type, name)
        edits = {}
        for k in range(i + 1, end):
            m = CALL_LINE.match(lines[k])
            if not m or m.group(5) not in sig:
                continue
            gret, gparams = sig[m.group(5)]
            if "..." in gparams:
                continue
            args_text, close = call_args(lines[k], m)
            args = [strip_attrs(a) for a in split_params(args_text)]
            if any(is_float(a[0]) for a in args):
                continue
            gint = [t for t in gparams if not is_float(t)]
            if len(args) >= len(gint):
                continue
            extra = []
            for pos in range(len(args), min(len(gint), caller_max[fname])):
                ty = gint[pos]
                if pos < len(fparams):
                    extra.append(f"{fparams[pos]} %{pos}")
                else:
                    hidden.setdefault(pos, (ty, f"%dotr.pass.{pos}"))
                    extra.append(f"{hidden[pos][0]} {hidden[pos][1]}")
            if extra:
                sep = ", " if args_text.strip() else ""
                edits[k] = lines[k][:close] + sep + ", ".join(extra) + lines[k][close:]
        if hidden:
            positions = sorted(hidden)
            if positions == list(range(len(fparams), len(fparams) + len(positions))):
                for k, new in edits.items():
                    lines[k] = new
                d = lines[i]
                pstart = head.end()
                depth, j = 1, pstart
                while depth:
                    depth += d[j] == "("
                    depth -= d[j] == ")"
                    j += 1
                sep = ", " if d[pstart:j - 1].strip() else ""
                lines[i] = d[:j - 1] + sep + ", ".join(f"{hidden[p][0]} {hidden[p][1]}"
                                                       for p in positions) + d[j - 1:]
                report.append(f"{fname}: forwards hidden argument(s) "
                              f"{', '.join(str(p) for p in positions)} ({len(edits)} call(s))")
        i = end + 1
    return "\n".join(lines), report


def v0_returns(text, sig):
    """$v0 pass-through for functions decompiled as void whose callers use a result.

    On the EE the result is whatever is in $v0 at the return. Drawing helpers such as Taku_Obj_Set
    are written as void and end by calling a builder (ExSortPrim_Pipe) that returns the advanced
    packet cursor; nothing touches $v0 after that call, so in the original binary their callers
    receive the cursor. Compiled as C the result is lost (the call adapter would give zero).

    For each void definition some call site reads a value from, every `ret void` returns the result
    of the last call before it in the same block, when that callee returns an integer (or is such
    a void function itself, handled first). Paths with no such call return 0. The definition's
    return type becomes i32; call sites are then adapted as for any other type difference.
    Updates sig in place; returns the new text and a report list."""
    wanted = set()
    for line in text.split("\n"):
        m = CALL_LINE.match(line)
        if not m or not m.group(2) or m.group(5) not in sig:
            continue
        if sig[m.group(5)][0] == "void":
            wanted.add(m.group(5))
    if not wanted:
        return text, []

    lines = text.split("\n")
    bodies = {}  # name -> (define line index, end index)
    i = 0
    while i < len(lines):
        head = DEFINE_HEAD.match(lines[i])
        if head and lines[i].rstrip().endswith("{"):
            end = i
            while end < len(lines) and lines[end] != "}":
                end += 1
            bodies[head.group(2)] = (i, end)
            i = end + 1
        else:
            i += 1

    report = []
    done = {}
    counter = [0]

    def convert(name, stack=()):
        if name in done:
            return done[name]
        if name not in bodies or name in stack or sig[name][0] != "void":
            done[name] = False
            return False
        start, end = bodies[name]
        sources = []
        edits = {}  # line index -> new text, applied only if the function is converted
        for k in range(start + 1, end):
            if lines[k].strip() != "ret void":
                continue
            value = None
            j = k - 1
            while j > start and not lines[j].rstrip().endswith(":") and lines[j].strip():
                m = CALL_LINE.match(lines[j])
                if m and m.group(5).startswith("llvm."):  # lifetime markers and the like
                    j -= 1
                    continue
                if m:
                    callee = m.group(5)
                    cty = sig.get(callee, (None,))[0]
                    if callee in sig and cty == "void" and convert(callee, stack + (name,)):
                        cty = "i32"
                    if cty in ("i32", "ptr", "i16", "i8"):
                        counter[0] += 1
                        res = m.group(2) or f"%dotr.v0.{counter[0]}"
                        call = lines[j]
                        if not m.group(2):
                            call = f"{m.group(1)}{res} = {call[len(m.group(1)):]}"
                        # the call as the definition types it (a void view of a value-returning
                        # callee, or a callee converted above)
                        call = call.replace(f"void @{callee}(", f"{sig[callee][0]} @{callee}(", 1)
                        edits[j] = call
                        value = (cty, res)
                        sources.append(callee)
                    break
                j -= 1
            indent = lines[k][:len(lines[k]) - len(lines[k].lstrip())]
            if value is None:
                edits[k] = f"{indent}ret i32 0"
            elif value[0] == "i32":
                edits[k] = f"{indent}ret i32 {value[1]}"
            else:
                counter[0] += 1
                tmpname = f"%dotr.v0.{counter[0]}"
                op = "ptrtoint" if value[0] == "ptr" else "sext"
                edits[k] = f"{indent}{tmpname} = {op} {value[0]} {value[1]} to i32\n{indent}ret i32 {tmpname}"
        if not sources:
            done[name] = False
            return False
        for k, v in edits.items():
            lines[k] = v
        lines[start] = re.sub(rf"\bvoid (@{re.escape(name)}\()", r"i32 \1", lines[start], count=1)
        sig[name] = ("i32", sig[name][1])
        done[name] = True
        report.append(f"{name} <- {', '.join(sorted(set(sources)))}")
        return True

    for name in sorted(wanted):
        convert(name)
    return "\n".join(lines), report


def adapt_calls(text, sig):
    adapted = defaultdict(set)
    out = []
    counter = 0
    for line in text.split("\n"):
        m = CALL_LINE.match(line)
        if not m or m.group(5) not in sig or m.group(5).startswith("llvm."):
            out.append(line)
            continue
        indent, result, callkw, head, name = m.groups()
        dret, dparams = sig[name]
        variadic = "..." in dparams
        if variadic and "..." in head:  # already a variadic call
            out.append(line)
            continue
        if variadic:
            dparams = [p for p in dparams if p != "..."]
        start = m.end()
        depth, i = 1, start
        while depth and i < len(line):
            depth += line[i] == "("
            depth -= line[i] == ")"
            i += 1
        args_text, tail = line[start:i - 1], line[i:]
        head = head.strip()
        if head.endswith(")"):  # explicit function type: drop it
            head = head[:head.rfind(" (")] if " (" in head else head
        cret = head.split(" ")[-1] if head else "void"
        args = [strip_attrs(a) for a in split_params(args_text)]
        if any(a[0] not in SCALARS for a in args) or cret not in SCALARS or dret not in SCALARS \
                or any(p not in SCALARS for p in dparams) or "byval" in args_text \
                or "sret" in args_text:
            out.append(line)
            continue
        if not variadic and [a[0] for a in args] == dparams and cret == dret:
            out.append(line)
            continue
        counter += 1
        tag = f"%dotr.adapt.{counter}"
        pre = []
        new_args = []
        # Match arguments the way the EE ABI does: float arguments go in FPU registers and all
        # others (ints, pointers, 64-bit values, soft-float doubles) in integer registers, each
        # class numbered on its own. Two prototypes that interleave the classes differently
        # (the headers do this) therefore describe the same call.
        # A variadic callee takes everything positionally (floats promoted, in integer registers).
        pools = {True: [a for a in args if a[0] == "float"],
                 False: [a for a in args if a[0] != "float"]}
        if variadic:
            pools = {True: [], False: list(args)}
        used = {True: 0, False: 0}
        for k, pty in enumerate(dparams):
            cls = pty == "float" and not variadic
            if used[cls] < len(pools[cls]):
                aty, aval = pools[cls][used[cls]]
                used[cls] += 1
                new_args.append(f"{pty} " + cast(aty, pty, aval, f"{tag}.a{k}",
                                                  lambda s: pre.append(indent + s)))
            else:
                new_args.append(f"{pty} {zero(pty)}")
        fnty = dret
        if variadic:
            # A fixed-arity declaration of a variadic definition (sprintf called through a
            # prototype with fixed parameters): pass the rest as variadic arguments, promoted.
            rest = pools[False][used[False]:] + pools[True][used[True]:]
            for k, (aty, aval) in enumerate(rest, start=len(dparams)):
                if aty == "float":
                    aval, aty = cast("float", "double", aval, f"{tag}.v{k}",
                                     lambda s: pre.append(indent + s)), "double"
                elif aty in ("i1", "i8", "i16"):
                    aval, aty = cast(aty, "i32", aval, f"{tag}.v{k}",
                                     lambda s: pre.append(indent + s)), "i32"
                new_args.append(f"{aty} {aval}")
            fnty = f"{dret} ({', '.join(dparams + ['...'])})"
        call = f"{callkw}{fnty} @{name}({', '.join(new_args)}){tail}"
        adapted[name].add(f"({', '.join(a[0] for a in args)}) -> {cret}  as  "
                          f"({', '.join(dparams)}) -> {dret}")
        out.extend(pre)
        if not result or cret == "void":
            # A value-producing instruction must be named, or it shifts the implicit numbering.
            out.append(indent + (call if dret == "void" else f"{tag}.unused = {call}"))
        elif dret == "void":
            # The caller reads a result the definition never produces: give it zero.
            out.append(indent + call)
            out.append(f"{indent}{result} = select i1 true, {cret} {zero(cret)}, {cret} {zero(cret)}")
        elif dret == cret:
            out.append(f"{indent}{result} = {call}")
        else:
            out.append(f"{indent}{tag}.r = {call}")
            cast(dret, cret, f"{tag}.r", result, lambda s: out.append(indent + s))
    return "\n".join(out), adapted


if __name__ == "__main__":
    main()
