"""Loaded automatically by Python when this directory is on PYTHONPATH (see docker/README).

Swaps the DOTR decomp's pinned x86-64 tools for ones that run on arm64 Linux (Docker on Apple
Silicon). The decomp fingerprints its pinned files, so those stay in place untouched; only the
process launch is redirected:
  .../wibo-1.2.0-x86_64               -> qemu-i386 /opt/wibo-i686   (runs mwccps2.exe)
  .../mips-binutils/usr/bin/mipsel-*  -> /usr/bin/mipsel-*          (Ubuntu arm64 build, same 2.38)
Byte-identical `match`/`rebuild` output is what validates the substitution.
"""
import os
import subprocess

_QEMU = os.environ.get("DOTR3DS_QEMU", "qemu-i386")
_WIBO = os.environ.get("DOTR3DS_WIBO", "/opt/wibo-i686")
_Popen = subprocess.Popen


class _Popen(_Popen):
    def __init__(self, args, *a, **kw):
        if isinstance(args, (list, tuple)) and args:
            exe = str(args[0])
            if exe.endswith("wibo-1.2.0-x86_64"):
                args = [_QEMU, _WIBO, *args[1:]]
            elif "/mips-binutils/usr/bin/mipsel-linux-gnu-" in exe:
                args = ["/usr/bin/" + os.path.basename(exe), *args[1:]]
        super().__init__(args, *a, **kw)


subprocess.Popen = _Popen
