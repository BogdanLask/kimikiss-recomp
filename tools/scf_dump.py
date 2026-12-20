#!/usr/bin/env python3
"""Offline dumper for KimiKiss's SCRIPT.IMG (K2_Script SCF image).

The game stores the script image as a 4-byte little-endian decompressed size
followed by the LZSS stream documented in docs/GAME_INTERNALS.md.  This tool
reads the image straight from the ISO at the known LSN, decompresses it, parses
the SCF class blobs and prints class/method summaries and bytecode.

No game data is written to the repository; everything is printed to stdout.

Usage:
  python tools/scf_dump.py --iso "<path to SLPS ISO>" list
  python tools/scf_dump.py --iso "<path>" method GameMain scriptMain
  python tools/scf_dump.py --iso "<path>" class MemoryCard
"""

from __future__ import annotations

import argparse
import struct
import sys

ISO_SECTOR = 2048
SCRIPT_LSN = 0x4B0          # 1200, documented in docs/GAME_INTERNALS.md
SCRIPT_SECTORS = 907
SCRIPT_BYTES = 0x1C5165     # 1,855,749


def decompress_lzss(payload: bytes, out_size: int) -> bytes:
    """Mirror of the game's decoder at 0x1127E0.

    The ring starts at 0x7DE, one flag byte per 8 tokens, low bit first and a
    set bit means "literal".  A match copies (b1 & 0x1F) + 3 bytes from
    ring[(offset + i) & 0x7FF], where offset = b0 | ((b1 & 0xE0) << 3).  Note
    that the source is indexed by the match offset itself, not by the current
    ring write position.
    """
    ring = bytearray(0x800)
    write_pos = 0x7DE
    out = bytearray(out_size)
    out_pos = 0
    src = 0
    flag = 0
    bits = 0

    while out_pos < out_size:
        if bits == 0:
            flag = payload[src]
            src += 1
            bits = 8
        bit = flag & 1
        flag >>= 1
        bits -= 1

        if bit:
            byte = payload[src]
            src += 1
            out[out_pos] = byte
            out_pos += 1
            ring[write_pos] = byte
            write_pos = (write_pos + 1) & 0x7FF
            continue

        b0 = payload[src]
        b1 = payload[src + 1]
        src += 2
        offset = b0 | ((b1 & 0xE0) << 3)
        count = (b1 & 0x1F) + 3
        for i in range(count):
            if out_pos >= out_size:
                break
            byte = ring[(offset + i) & 0x7FF]
            out[out_pos] = byte
            out_pos += 1
            ring[write_pos] = byte
            write_pos = (write_pos + 1) & 0x7FF

    return bytes(out)


def read_script_image(iso_path: str) -> bytes:
    with open(iso_path, "rb") as iso:
        iso.seek(SCRIPT_LSN * ISO_SECTOR)
        raw = iso.read(SCRIPT_BYTES)
    if len(raw) != SCRIPT_BYTES:
        raise SystemExit("short read from ISO: %d bytes" % len(raw))
    out_size = struct.unpack_from("<I", raw, 0)[0]
    image = decompress_lzss(raw[4:], out_size)
    return image


PRIM_NAMES = {
    0x10: "+", 0x11: "-", 0x12: "*", 0x13: "/", 0x14: "%", 0x15: "&",
    0x16: "|", 0x17: "^", 0x18: "=", 0x19: ">", 0x1A: "<", 0x1B: ">=",
    0x1C: "<=", 0x1D: "<>", 0x1E: "-U", 0x1F: "~U",
}

# General opcodes verified from the interpreter dump in GAME_INTERNALS.md.
SIMPLE_OPS = {
    0x00: "nop?",
    0x02: "return",
    0x03: "return2",
    0x05: "drop",
    0x06: "<>",
    0x07: "=",
    0x0C: "and:",
    0x0D: "or:",
}

LITERAL_TAGS = {
    0x00: "nil",
    0x01: "int",
    0x02: "zero2",
    0x03: "float",
    0x04: "true?",
    0x05: "sjis",
    0x06: "ascii",
    0x07: "symbol",
    0x08: "array",
}


class Reader:
    def __init__(self, data: bytes, pos: int = 0):
        self.data = data
        self.pos = pos

    def u8(self) -> int:
        value = self.data[self.pos]
        self.pos += 1
        return value

    def u16(self) -> int:
        value = struct.unpack_from("<H", self.data, self.pos)[0]
        self.pos += 2
        return value

    def u32(self) -> int:
        value = struct.unpack_from("<I", self.data, self.pos)[0]
        self.pos += 4
        return value

    def i32(self) -> int:
        value = struct.unpack_from("<i", self.data, self.pos)[0]
        self.pos += 4
        return value

    def f32(self) -> float:
        value = struct.unpack_from("<f", self.data, self.pos)[0]
        self.pos += 4
        return value

    def string(self) -> str:
        length = self.u16()
        raw = self.data[self.pos:self.pos + length]
        self.pos += length
        return raw.decode("cp932", errors="replace")

    def bytes(self, count: int) -> bytes:
        value = self.data[self.pos:self.pos + count]
        self.pos += count
        return value


class Method:
    def __init__(self, name: str, nargs: int, code: bytes):
        self.name = name
        self.nargs = nargs
        self.code = code


class ScfClass:
    def __init__(self):
        self.name = ""
        self.super_name = ""
        self.version = 0
        self.ivars: list[str] = []
        self.cvars: list[str] = []
        self.instance_methods: list[Method] = []
        self.class_methods: list[Method] = []
        self.literals: list[tuple[int, object]] = []

    def literal_repr(self, index: int) -> str:
        if index >= len(self.literals):
            return "lit%d?" % index
        tag, value = self.literals[index]
        if tag == 0x06 or tag == 0x05:
            return repr(value)
        if tag == 0x07:
            return "#" + str(value)
        if tag == 0x01:
            return str(value)
        if tag == 0x00:
            return "nil"
        if tag == 0x04:
            return "true"
        if tag == 0x03:
            return "%g" % value
        return "%s:%r" % (LITERAL_TAGS.get(tag, hex(tag)), value)


def parse_literal(r: Reader) -> tuple[int, object]:
    tag = r.u8()
    if tag == 0x00:
        return tag, None
    if tag == 0x01:
        return tag, r.i32()
    if tag == 0x02:
        return tag, None
    if tag == 0x03:
        return tag, r.f32()
    if tag == 0x04:
        return tag, None
    if tag in (0x05, 0x06):
        return tag, r.string()
    if tag == 0x07:
        return tag, r.string()
    if tag == 0x08:
        count = r.u16()
        return tag, [parse_literal(r) for _ in range(count)]
    raise ValueError("unknown literal tag 0x%02X at 0x%X" % (tag, r.pos - 1))


def parse_methods(r: Reader) -> list[Method]:
    count = r.u16()
    methods = []
    for _ in range(count):
        name = r.string()
        nargs = r.u16()
        code_len = r.u16()
        code = r.bytes(code_len)
        methods.append(Method(name, nargs, code))
    return methods


def parse_class(data: bytes, offset: int) -> ScfClass:
    r = Reader(data, offset)
    magic = r.bytes(4)
    if magic != b"SCF\x1a":
        raise ValueError("bad SCF magic %r at 0x%X" % (magic, offset))
    cls = ScfClass()
    cls.version = r.u16()
    cls.name = r.string()
    cls.super_name = r.string()
    ivar_count = r.u16()
    for _ in range(ivar_count):
        _type = r.u8()
        cls.ivars.append(r.string())
    cvar_count = r.u16()
    for _ in range(cvar_count):
        _type = r.u8()
        cls.cvars.append(r.string())
    cls.instance_methods = parse_methods(r)
    cls.class_methods = parse_methods(r)
    literal_count = r.u16()
    for _ in range(literal_count):
        cls.literals.append(parse_literal(r))
    return cls


def parse_image(image: bytes) -> list[ScfClass]:
    count = struct.unpack_from("<I", image, 4)[0]
    classes = []
    for i in range(count):
        name_off = struct.unpack_from("<I", image, 8 + i * 4)[0]
        body_off = struct.unpack_from("<I", image, 8 + count * 4 + i * 4)[0]
        name_end = image.index(b"\x00", name_off)
        name = image[name_off:name_end].decode("cp932", errors="replace")
        try:
            cls = parse_class(image, body_off)
        except Exception as exc:  # noqa: BLE001 - diagnostic tool
            print("[scf] %d %s @0x%X: %s" % (i, name, body_off, exc), file=sys.stderr)
            continue
        classes.append(cls)
    return classes


def fmt_bytecode(cls: ScfClass, method: Method) -> list[str]:
    code = method.code
    lines = []
    pc = 0
    while pc < len(code):
        start = pc
        op = code[pc]
        pc += 1
        text = ""
        if op in SIMPLE_OPS:
            text = SIMPLE_OPS[op]
        elif 0x10 <= op <= 0x1F:
            text = "send-special %s" % PRIM_NAMES.get(op, "?")
        elif op == 0x50:
            lit = code[pc]
            pc += 1
            text = "push lit[%d] %s" % (lit, cls.literal_repr(lit))
        elif op == 0x51 and pc + 1 < len(code):
            lit = struct.unpack_from("<H", code, pc)[0]
            pc += 2
            text = "push lit[%d] %s" % (lit, cls.literal_repr(lit))
        elif op in (0x20, 0x21, 0x22, 0x23, 0x24) and pc < len(code):
            operand = code[pc]
            pc += 1
            if op == 0x20:
                text = "push ivar%d" % operand
            elif op == 0x21:
                text = "store ivar%d" % operand
            elif op == 0x22:
                text = "push arg%d" % operand
            elif op == 0x23:
                text = "store arg%d" % operand
            else:
                text = "push int %d" % operand
        elif op == 0x25:
            text = "push nil"
        elif op == 0x26:
            text = "push self"
        elif op == 0x28:
            text = "push true"
        elif op == 0x29:
            text = "push false"
        elif op in (0x30, 0x31) and pc + 1 < len(code):
            argc = code[pc]
            lit = code[pc + 1]
            pc += 2
            text = "send%s argc=%d %s" % ("-super" if op & 1 else "", argc, cls.literal_repr(lit))
        elif op in (0x32, 0x33) and pc + 2 < len(code):
            argc = code[pc]
            lit = struct.unpack_from("<H", code, pc + 1)[0]
            pc += 3
            text = "send%s argc=%d %s" % ("-super" if op & 1 else "", argc, cls.literal_repr(lit))
        elif op == 0x34 and pc < len(code):
            prim = code[pc]
            pc += 1
            text = "primitive %d" % prim
        elif op == 0x40 and pc < len(code):
            rel = struct.unpack_from("<b", code, pc)[0]
            pc += 1
            text = "jump %+d -> 0x%X" % (rel, start + rel)
        elif op == 0x41 and pc + 1 < len(code):
            rel = struct.unpack_from("<h", code, pc)[0]
            pc += 2
            text = "jump16 %+d -> 0x%X" % (rel, start + rel)
        elif op == 0x44 and pc < len(code):
            rel = struct.unpack_from("<b", code, pc)[0]
            pc += 1
            text = "branch-false %+d -> 0x%X" % (rel, start + rel)
        elif op == 0x45 and pc + 1 < len(code):
            rel = struct.unpack_from("<h", code, pc)[0]
            pc += 2
            text = "branch-false16 %+d -> 0x%X" % (rel, start + rel)
        elif op == 0x6C and pc < len(code):
            count = code[pc]
            pc += 1
            text = "push %d nils" % count
        elif op == 0x6D and pc + 1 < len(code):
            value = struct.unpack_from("<H", code, pc)[0]
            pc += 2
            text = "set saved-pc 0x%X" % value
        else:
            text = "op 0x%02X" % op
        lines.append("  %04X: %-28s | %s" % (start, text, code[start:pc].hex(" ")))
    return lines


def cmd_list(classes: list[ScfClass]) -> None:
    print("%d classes" % len(classes))
    for cls in classes:
        print("%-24s super=%-20s ivars=%d im=%d cm=%d lits=%d" % (
            cls.name, cls.super_name, len(cls.ivars),
            len(cls.instance_methods), len(cls.class_methods), len(cls.literals)))


def find_class(classes: list[ScfClass], name: str) -> ScfClass | None:
    for cls in classes:
        if cls.name == name:
            return cls
    return None


def dump_class(classes: list[ScfClass], name: str) -> None:
    cls = find_class(classes, name)
    if cls is None:
        raise SystemExit("class not found: %s" % name)
    print("class %s (version 0x%04X) super=%s" % (cls.name, cls.version, cls.super_name))
    print("ivars: %s" % ", ".join(cls.ivars))
    print("cvars: %s" % ", ".join(cls.cvars))
    print("literals:")
    for i, (tag, value) in enumerate(cls.literals):
        print("  [%d] %s" % (i, cls.literal_repr(i)))
    for kind, methods in (("instance", cls.instance_methods), ("class", cls.class_methods)):
        print("%s methods:" % kind)
        for method in methods:
            print("  %s(%d) %d bytes" % (method.name, method.nargs, len(method.code)))


def dump_method(classes: list[ScfClass], class_name: str, method_name: str) -> None:
    cls = find_class(classes, class_name)
    if cls is None:
        raise SystemExit("class not found: %s" % class_name)
    for kind, methods in (("instance", cls.instance_methods), ("class", cls.class_methods)):
        for method in methods:
            if method.name == method_name:
                print("%s>>%s (%s, %d bytes)" % (cls.name, method.name, kind, len(method.code)))
                print("code: %s" % method.code.hex(" "))
                for line in fmt_bytecode(cls, method):
                    print(line)
                return
    raise SystemExit("method not found: %s>>%s" % (class_name, method_name))


def cmd_find(classes: list[ScfClass], name: str) -> None:
    for cls in classes:
        for kind, methods in (("instance", cls.instance_methods), ("class", cls.class_methods)):
            for method in methods:
                if method.name == name:
                    print("%s>>%s (%s, %d args, %d bytes) code=%s" % (
                        cls.name, method.name, kind, method.nargs,
                        len(method.code), method.code[:16].hex(" ")))


def main() -> None:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001 - best effort on older Python
        pass
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iso", required=True, help="KimiKiss ISO path")
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("list")
    class_p = sub.add_parser("class")
    class_p.add_argument("name")
    find_p = sub.add_parser("find")
    find_p.add_argument("method_name")
    method_p = sub.add_parser("method")
    method_p.add_argument("class_name")
    method_p.add_argument("method_name")
    sub.add_parser("check")
    args = parser.parse_args()

    image = read_script_image(args.iso)
    print("[scf] image %d bytes" % len(image), file=sys.stderr)
    if args.command == "check":
        count = struct.unpack_from("<I", image, 4)[0]
        b0 = struct.unpack_from("<I", image, 8 + count * 4)[0]
        print("size=0x%X count=%d B0=0x%X" % (len(image), count, b0))
        return
    classes = parse_image(image)
    if args.command == "list":
        cmd_list(classes)
    elif args.command == "class":
        dump_class(classes, args.name)
    elif args.command == "find":
        cmd_find(classes, args.method_name)
    elif args.command == "method":
        dump_method(classes, args.class_name, args.method_name)


if __name__ == "__main__":
    main()
