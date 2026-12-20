// Report what Ghidra actually imported, so a bad import can be spotted in one run.
//
// Symptom this exists for: almost every function shows halt_baddata /
// halt_unimplemented and the whole program contains only ~14,000 instructions
// where .text alone holds ~158,334. That means the bytes are not being decoded
// as MIPS III - either the program was imported as Raw Binary (Ghidra then asks
// for a language and never sees the ELF headers), the image base is wrong, or
// the language is a different ISA variant (16e / R6 / micro / 64-32addr).
//
// What a correct import looks like for SLPS_258.50:
//   executable format : Executable and Linking Format (ELF)
//   language          : MIPS:LE:32:default
//   image base        : 0x00100000
//   .text             : 0x00100000 .. 0x0019a9f7  initialized, executable
//   .bss              : 0x002c0080 .. 0x003ee0ef  uninitialized
//   0x136978          : 3C020029 27BDFFE0 8C43F948 24040001
//                       lui v0,0x29 / addiu sp,sp,-0x20 / lw v1,-0x6b8(v0) / ...
//
//@category PS2Recomp
//@menupath Tools.PS2Recomp.Diagnose import
//@toolbar

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSpace;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionManager;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;

public class DiagnoseImport extends GhidraScript
{
	private static final long[] PROBES = { 0x100134L, 0x136978L, 0x137678L, 0x131510L, 0x100000L };

	@Override
	public void run() throws Exception
	{
		println("=== program ===");
		println("name           : " + currentProgram.getName());
		println("executable fmt : " + currentProgram.getExecutableFormat());
		println("language       : " + currentProgram.getLanguageID());
		println("compiler spec  : " + currentProgram.getCompilerSpec().getCompilerSpecID());
		println("image base     : " + currentProgram.getImageBase());

		Memory memory = currentProgram.getMemory();
		println("=== memory blocks ===");
		for (MemoryBlock block : memory.getBlocks())
		{
			println(String.format("%-18s %s .. %s  size=0x%X  init=%s exec=%s write=%s",
				block.getName(), block.getStart(), block.getEnd(), block.getSize(),
				block.isInitialized() ? "yes" : "no",
				block.isExecute() ? "yes" : "no",
				block.isWrite() ? "yes" : "no"));
		}

		println("=== contents ===");
		int instructions = 0;
		InstructionIterator iterator = currentProgram.getListing().getInstructions(true);
		while (iterator.hasNext())
		{
			iterator.next();
			instructions++;
			if ((instructions % 50000) == 0)
			{
				monitor.incrementProgress(1);
			}
		}
		FunctionManager functions = currentProgram.getFunctionManager();
		println("functions      : " + functions.getFunctionCount());
		println("instructions   : " + instructions + "   (.text alone should give ~158,334)");

		AddressSpace space = currentProgram.getAddressFactory().getDefaultAddressSpace();
		for (long probe : PROBES)
		{
			Address address = space.getAddress(probe);
			MemoryBlock block = memory.getBlock(address);
			String blockName = (block != null) ? block.getName() : "(no block)";
			StringBuilder words = new StringBuilder();
			try
			{
				byte[] bytes = new byte[16];
				int read = memory.getBytes(address, bytes);
				for (int index = 0; index + 4 <= read; index += 4)
				{
					long word = ((bytes[index + 3] & 0xFFL) << 24) |
						((bytes[index + 2] & 0xFFL) << 16) |
						((bytes[index + 1] & 0xFFL) << 8) |
						(bytes[index] & 0xFFL);
					words.append(String.format("%08X ", word));
				}
			}
			catch (Exception exception)
			{
				words.append("<cannot read: ").append(exception.getMessage()).append("> ");
			}

			Instruction instruction = getInstructionAt(address);
			String mnemonic = (instruction != null) ? instruction.toString() : "(not disassembled)";
			println(String.format("0x%06X  block=%-10s words=%s | %s", probe, blockName, words.toString().trim(), mnemonic));
		}

		Function probeFunction = getFunctionAt(space.getAddress(0x136978L));
		println("function at 0x136978: " + ((probeFunction != null) ? probeFunction.getName() : "(none)"));
		println("=== expected: fmt=ELF, language=MIPS:LE:32:default, image base=0x00100000, .text initialized+executable ===");
	}
}
