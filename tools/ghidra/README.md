# Ghidra Setup for `SLPS_258.50`

Instructions and helper scripts for inspecting KimiKiss's PS2 EE executable (`SLPS_258.50`) in Ghidra.

## Executable Properties

`SLPS_258.50` is a standard, unencrypted, stripped ELF32 little-endian MIPS III / R5900 binary:

```text
EI_CLASS / EI_DATA : ELF32 / little-endian
e_type / e_machine : ET_EXEC / EM_MIPS (8)
e_entry            : 0x00100134
e_flags            : 0x20920001   (MIPS III / PS2 ABI)
program headers    : 1 PT_LOAD  off 0x1000  vaddr 0x00100000  filesz 0x1BFF08  memsz 0x002EE0F0
section headers    : 15 (stripped: no .symtab/.strtab)
```

| Section | Address | Size | Note |
|---|---|---|---|
| `.text` | `0x00100000` | `0x9A9F8` | Code; entry `0x100134` is `0x134` bytes in |
| `.data` | `0x0019AA80` | `0x113BF8` | Initialized data and vtables |
| `.rodata` | `0x002B1500` | `0xBF88` | Strings and constant tables |
| `.sdata` / `.sbss` | `0x002BD580` / `0x002BFF80` | `0x2988` / `0xF4` | `$gp`-relative small data (`$gp = 0x2C5570`) |
| `.bss` | `0x002C0080` | `0x12E070` | Zero-initialized runtime state |

Always import as **ELF** and leave the image base at `0x00100000` so every address matches `docs/GAME_INTERNALS.md`, `generated/ee/*.cpp`, and runtime traces.

## Required Extension: Ghidra Emotion Engine (R5900)

Stock `MIPS:LE:32:default` cannot decode R5900 MMI instructions (`paddw`, `padduw`, `pcpyld`, `pmfhl`, etc.), stopping disassembly early across most functions (~14k instructions instead of ~150k).

Install [ghidra-emotionengine-reloaded](https://github.com/chaoticgd/ghidra-emotionengine-reloaded/releases) (Apache-2.0):

1. Download a release zip.
2. In Ghidra: `File > Install Extensions...` -> `+` -> select the zip -> restart Ghidra.
3. Import `SLPS_258.50` as **ELF** with language **`r5900:LE:32:default`**.

If decompilation fails on a specific function, disable the `Decompiler Parameter ID` analyzer.

## Import & Script Workflow

1. Import `SLPS_258.50` as **ELF** with language `r5900:LE:32:default` and let auto-analysis finish.
2. Register `<repo>\tools\ghidra` once in *Window > Script Manager -> Script Directories -> Add* (scripts appear under the `PS2Recomp` category).
3. Run **`DiagnoseImport.java`** to verify the import:

```text
executable fmt : Executable and Linking Format (ELF)
language       : r5900:LE:32:default
image base     : 0x00100000
.text          : 0x00100000 .. 0x0019a9f7  init=yes exec=yes
.bss           : 0x002c0080 .. 0x003ee0ef  init=no  exec=no
instructions   : ~150,000
```

4. Run **`ApplySymbols.java`** and point it at `<repo>/generated/ee/register_functions.cpp` (or set `KIMIKISS_REGISTER_FUNCTIONS`). This creates and renames all `~3,140` recompiled functions (`sub_0011D638` style) and labels known vtables.
5. Optional analysis helpers:
   - **`FindAddressLoads.java`**: Scans raw instruction words for `lui`/`addiu` pairs materializing target addresses.
   - **`ReportReferences.java`**: Lists cross-references and owning functions for a set of addresses.

### `.java` vs `.py` Scripts

Ghidra 11.3+ / 12.x no longer bundle Jython. Prefer the **`.java`** scripts (compiled directly by Ghidra's JDK with no extra setup). The `.py` equivalents require launching Ghidra via `<ghidra>\support\pyghidraRun.bat` with Python 3.9–3.13 on `PATH`.
