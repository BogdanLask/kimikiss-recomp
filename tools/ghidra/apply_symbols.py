#@category PS2Recomp
#@menupath Tools.PS2Recomp.Apply recompiled symbols
#@toolbar

"""Name the imported SLPS_258.50 functions from the recompiler's function table.

The game ELF is stripped (no .symtab/.strtab), so after import every function is
FUN_00100xxx. The recompiler already produced a complete address -> function map
in generated/ee/register_functions.cpp; this script replays it into Ghidra so the
addresses match docs/ and the generated C++ names.

Usage:
  * Import SLPS_258.50 with the ELF loader (MIPS:LE:32:default, base 0x00100000).
  * Run this script from the Script Manager.
  * Point it at <repo>/generated/ee/register_functions.cpp (or set
    KIMIKISS_REGISTER_FUNCTIONS to that path before launching Ghidra).

The table contains many resume/fallback slots per function; only the lowest
address for each symbol is the entry point, so the script keeps that one.
"""

import os
import re

from ghidra.program.model.symbol import SourceType

PATTERN = re.compile(r"g_ps2RecompiledFunctionTable\[\d+\]\s*=\s*(\w+);\s*//\s*(0x[0-9a-fA-F]+)")

# [kimikiss-recomp] vtables identified while bringing the port up. Labelling the
# slot words makes indirect calls readable immediately.
Vtables = [
    (0x2A7590, "CFile_vtable", "0x177120 0x177160 0x1771F8 0x177210 0x177230"),
    (0x2A79A0, "StreamQueue_vtable", "queue: +0x30 producer 0x17A6A8, +0x34 consumer 0x17A738"),
    (0x2A7E20, "ObjectB_vtable", "single-worker job queue"),
    (0x2A8388, "ObjectA_vtable", "renderer: +0x1C VSync swap 0x17E300"),
    (0x2931B8, "HtciReader_vtable", "archive reader: +0x0C release 0x138D40"),
]


def load_table(path):
    entries = {}
    with open(path, "r") as handle:
        for line in handle:
            match = PATTERN.search(line)
            if not match:
                continue
            name = match.group(1)
            address = int(match.group(2), 16)
            previous = entries.get(name)
            if previous is None or address < previous:
                entries[name] = address
    return entries


def main():
    path = os.environ.get("KIMIKISS_REGISTER_FUNCTIONS")
    if not path or not os.path.exists(path):
        chosen = askFile("Select generated/ee/register_functions.cpp", "Open")
        path = chosen.getAbsolutePath()

    entries = load_table(path)
    print("parsed %d unique recompiled functions from %s" % (len(entries), path))

    space = currentProgram.getAddressFactory().getDefaultAddressSpace()
    created = 0
    renamed = 0
    skipped = 0
    monitor = getMonitor()

    for name, address in sorted(entries.items(), key=lambda item: item[1]):
        monitor.incrementProgress(1)
        if monitor.isCancelled():
            break
        addr = space.getAddress(address)
        existing = getFunctionAt(addr)
        if existing is None:
            function = createFunction(addr, name)
            if function is None:
                skipped += 1
                continue
            created += 1
        else:
            existing.setName(name, SourceType.IMPORTED)
            renamed += 1

    for address, name, note in Vtables:
        createLabel(space.getAddress(address), name, True)
        print("label %s at 0x%X (%s)" % (name, address, note))

    print("functions created=%d renamed=%d skipped=%d" % (created, renamed, skipped))


main()
