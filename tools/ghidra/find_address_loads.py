#@category PS2Recomp
#@menupath Tools.PS2Recomp.Find address loads
#@toolbar

"""Find code that materialises a guest address.

Why this exists: our three unknown callers (0x136978, 0x137678, 0x131510) have
no `jal` to them and no aligned pointer in .data, so the earlier greps came up
empty. A PS2 compiler builds such an address in two instructions instead
(`lui rt, hi` + `addiu rd, rt, lo`), so the value never appears as a literal and
never appears as an aligned dword. Ghidra resolves those pairs into references
for *analysed* code, but a function that auto-analysis never reached was never
disassembled, so its pair was never analysed either.

Run this after apply_symbols.py has created all ~3,095 functions. For every hit
it prints the load address, the pair, and the containing function - the function
that builds the address is the one that registers or calls the target.

Targets default to the three screen-setup addresses; pass your own comma
separated list in the dialog.
"""

import re

from ghidra.program.model.scalar import Scalar

DEFAULT_TARGETS = "0x136978,0x137678,0x131510"
WINDOW = 8  # instructions to look ahead for the low half

LIKE_LOW = ("addiu", "daddiu", "ori", "addi")


def parse_targets(text):
    targets = []
    for chunk in re.split(r"[,\s]+", text.strip()):
        if not chunk:
            continue
        try:
            targets.append(int(chunk, 0) & 0xFFFFFFFF)
        except ValueError:
            print("ignoring unparseable target: %s" % chunk)
    return targets


def signed16(value):
    value &= 0xFFFF
    return value - 0x10000 if value & 0x8000 else value


def low_immediate(ins):
    for index in range(ins.getNumOperands()):
        scalar = ins.getScalar(index)
        if scalar is not None:
            return scalar.getUnsignedValue() & 0xFFFF
    return None


def main():
    raw = askString("Targets", "Comma separated guest addresses:", DEFAULT_TARGETS)
    if raw is None:
        return
    targets = set(parse_targets(raw))
    if not targets:
        print("no targets")
        return
    print("looking for loads of: %s" % ", ".join("0x%06X" % t for t in sorted(targets)))

    listing = currentProgram.getListing()
    space = currentProgram.getAddressFactory().getDefaultAddressSpace()
    referenceManager = currentProgram.getReferenceManager()
    for target in sorted(targets):
        address = space.getAddress(target)
        found = 0
        for reference in referenceManager.getReferencesTo(address):
            print("static reference to 0x%06X from %s (%s)" %
                  (target, reference.getFromAddress(), reference.getReferenceType()))
            found += 1
        if found == 0:
            print("no static reference to 0x%06X" % target)

    instructions = list(listing.getInstructions(True))
    print("scanning %d instructions" % len(instructions))

    hits = 0
    pending = {}  # register name -> (address, high value, instruction)

    for ins in instructions:
        mnemonic = ins.getMnemonicString()
        if mnemonic == "lui":
            register = ins.getRegister(0)
            scalar = ins.getScalar(1)
            if register is not None and scalar is not None:
                pending[register.getName()] = (ins.getAddress(), scalar.getUnsignedValue() & 0xFFFF, ins)
            continue

        if mnemonic in LIKE_LOW and pending:
            source = ins.getRegister(1)
            low = low_immediate(ins)
            if source is not None and low is not None:
                entry = pending.get(source.getName())
                if entry is not None:
                    high = entry[1]
                    target = ((high << 16) + signed16(low)) & 0xFFFFFFFF
                    if target in targets:
                        function = getFunctionContaining(ins.getAddress())
                        name = function.getName() if function else "(no function)"
                        print("0x%06X built at %s (%s) : %s %s | high at %s" %
                              (target, ins.getAddress(), name, mnemonic,
                               ins.toString(), entry[0]))
                        hits += 1
                    pending.pop(source.getName(), None)
            continue

        # Any other write to a half-register invalidates the pending high half.
        destination = ins.getRegister(0)
        if destination is not None:
            pending.pop(destination.getName(), None)

    print("done: %d hit(s)" % hits)
    if hits == 0:
        print("No lui/addiu pair materialises the targets. Next things to try:")
        print(" * References > Show References to on the target (after full disassembly)")
        print(" * look for the value stored into a runtime table instead, e.g. the")
        print("   CRI task table at 0x3CFB20 written by 0x13B688/0x13B6F0")


main()
