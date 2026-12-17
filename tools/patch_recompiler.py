#!/usr/bin/env python3
"""Haven-local fixes to PS2Recomp's code generator (ps2xRecomp). Idempotent; run by recompile.sh, which then
rebuilds ps2_recomp (ninja does nothing when this script changed nothing).

1. Every parallel (128-bit) MMI instruction is emitted as a call to the runtime's lane-exact implementation
   (tools/haven_mmi.inl, installed by apply_runtime_patches.py patch 26):
       { extern void havenMmiExec(R5900Context *, uint32_t); havenMmiExec(ctx, 0x714B6709u); }
   PS2Recomp's own translations got many of them wrong (PMULTH/PMADDH summed everything into one value,
   PEXEW/PEXEH/PROT3W/PREVH/PINTH/PINTEH moved the wrong lanes, ...). Haven's weather/light colour code
   uses them, which is why the TT mascot and all lit models came out green.
   The plain non-parallel MMI ops (MADD, MULT1, DIV1, MFHI1, ...) keep PS2Recomp's translation.
"""
import sys
from pathlib import Path

root = Path(__file__).resolve().parent / "PS2Recomp" / "ps2xRecomp" / "src" / "lib"
p = root / "mmi_translator.cpp"
s = p.read_text(encoding="utf-8")
nl = "\r\n" if "\r\n" in s else "\n"
MARK = "// haven-local: lane-exact MMI"
anchor = "        uint8_t sa = inst.sa;" + nl + "        switch (function)" + nl
if MARK not in s:
    if s.count(anchor) != 1:
        sys.exit("patch_recompiler: mmi_translator.cpp changed - update tools/patch_recompiler.py")
    block = nl.join([
        "        " + MARK + " (tools/haven_mmi.inl via apply_runtime_patches.py)",
        "        switch (function)",
        "        {",
        "        case MMI_PLZCW: case MMI_PSLLH: case MMI_PSRLH: case MMI_PSRAH: case MMI_PSLLW: case MMI_PSRLW: case MMI_PSRAW:",
        "        case MMI_MMI0: case MMI_MMI1: case MMI_MMI2: case MMI_MMI3: case MMI_PMFHL: case MMI_PMTHL:",
        '            return fmt::format("{{ extern void havenMmiExec(R5900Context *, uint32_t); havenMmiExec(ctx, 0x{:08X}u); }}", inst.raw);',
        "        default:",
        "            break;",
        "        }",
        ""])
    s = s.replace(anchor, "        uint8_t sa = inst.sa;" + nl + block + "        switch (function)" + nl, 1)
    p.write_text(s, encoding="utf-8", newline="")
    print("  patch_recompiler: MMI instructions -> havenMmiExec (recompiler will be rebuilt)")
else:
    print("  patch_recompiler: already applied")
