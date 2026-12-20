// Find code that materialises a guest address.
//
// Why this exists: our widget-table writers (0x136978, 0x137678) have no
// external caller in the reference list, so the address must be built and stored
// somewhere - a PS2 compiler does that with lui rt, hi + addiu rd, rt, lo. That
// pair never appears as a literal and never as an aligned dword, so grepping the
// recompiled C++ and scanning .data both miss it.
//
// The scan decodes the instruction words itself instead of reading Ghidra's
// operands, because the MIPS-R5900 Constant Reference Analyzer rewrites
// lui/addiu operands into addresses and the scalar is then no longer exposed.
//
//@category PS2Recomp
//@menupath Tools.PS2Recomp.Find address loads
//@toolbar

import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSpace;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.ReferenceIterator;
import ghidra.program.model.symbol.ReferenceManager;

public class FindAddressLoads extends GhidraScript
{
	private static final String DEFAULT_TARGETS = "0x136978,0x137678,0x131510";

	// How far after a lui the low half may appear. Real compiler output puts them
	// next to each other; 12 leaves room for an intervening dependency load.
	private static final int WINDOW = 12;

	private static final int[] REGISTER_NAMES = {
		0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
		16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
	};

	private static long readWord(Memory memory, Address address)
	{
		try
		{
			byte[] bytes = new byte[4];
			if (memory.getBytes(address, bytes) < 4)
			{
				return -1L;
			}
			return ((bytes[0] & 0xFFL)) |
				((bytes[1] & 0xFFL) << 8) |
				((bytes[2] & 0xFFL) << 16) |
				((bytes[3] & 0xFFL) << 24);
		}
		catch (Exception exception)
		{
			return -1L;
		}
	}

	private static long signExtend16(long value)
	{
		long masked = value & 0xFFFFL;
		return ((masked & 0x8000L) != 0L) ? (masked - 0x10000L) : masked;
	}

	private static String reg(int index)
	{
		return "$" + REGISTER_NAMES[index & 0x1F];
	}

	private static class Pending
	{
		Address address;
		long high;
		int position;
	}

	@Override
	public void run() throws Exception
	{
		String raw = askString("Targets", "Comma separated guest addresses:", DEFAULT_TARGETS);
		if (raw == null || raw.trim().isEmpty())
		{
			raw = DEFAULT_TARGETS;
		}

		Set<Long> targets = new LinkedHashSet<>();
		for (String chunk : raw.trim().split("[,\\s]+"))
		{
			if (chunk.isEmpty())
			{
				continue;
			}
			try
			{
				String text = chunk.toLowerCase();
				targets.add(Long.valueOf(Long.parseUnsignedLong(
					text.startsWith("0x") ? text.substring(2) : text, 16)));
			}
			catch (NumberFormatException exception)
			{
				println("ignoring unparseable target: " + chunk);
			}
		}
		if (targets.isEmpty())
		{
			println("no targets");
			return;
		}

		AddressSpace space = currentProgram.getAddressFactory().getDefaultAddressSpace();
		ReferenceManager referenceManager = currentProgram.getReferenceManager();
		for (Long target : targets)
		{
			ReferenceIterator references = referenceManager.getReferencesTo(
				space.getAddress(target.longValue()));
			boolean found = false;
			while (references.hasNext())
			{
				Reference reference = references.next();
				println(String.format("reference to 0x%06X from %s (%s)",
					target, reference.getFromAddress(), reference.getReferenceType()));
				found = true;
			}
			if (!found)
			{
				println(String.format("no static reference to 0x%06X", target));
			}
		}

		Memory memory = currentProgram.getMemory();
		Pending[] pending = new Pending[32];
		int position = 0;
		int scanned = 0;
		int hits = 0;

		InstructionIterator iterator = currentProgram.getListing().getInstructions(true);
		while (iterator.hasNext())
		{
			if (monitor.isCancelled())
			{
				break;
			}
			Instruction instruction = iterator.next();
			position++;
			scanned++;

			long word = readWord(memory, instruction.getAddress());
			if (word < 0)
			{
				continue;
			}
			int opcode = (int) ((word >>> 26) & 0x3FL);
			int rs = (int) ((word >>> 21) & 0x1FL);
			int rt = (int) ((word >>> 16) & 0x1FL);
			long immediate = word & 0xFFFFL;

			if (opcode == 0x0F) // lui rt, imm
			{
				Pending entry = new Pending();
				entry.address = instruction.getAddress();
				entry.high = immediate;
				entry.position = position;
				pending[rt] = entry;
				continue;
			}

			boolean isAddiu = (opcode == 0x09); // addiu
			boolean isDaddiu = (opcode == 0x19); // daddiu
			boolean isOri = (opcode == 0x0D); // ori
			if (isAddiu || isDaddiu || isOri)
			{
				Pending entry = pending[rs];
				if (entry != null && (position - entry.position) <= WINDOW)
				{
					long low = isOri ? (immediate & 0xFFFFL) : signExtend16(immediate);
					long value = ((entry.high << 16) + low) & 0xFFFFFFFFL;
					if (targets.contains(Long.valueOf(value)))
					{
						Function function = getFunctionContaining(instruction.getAddress());
						String name = (function != null) ? function.getName() : "(no function)";
						println(String.format(
							"0x%06X built at %s in %s : lui %s,0x%04X / %s %s,%s,0x%04X",
							value, instruction.getAddress(), name,
							reg(rt), entry.high, instruction.getMnemonicString(),
							reg(rt), reg(rs), immediate));
						hits++;
					}
				}
				pending[rs] = null;
				continue;
			}

			if ((position & 0x3F) == 0)
			{
				for (int index = 0; index < pending.length; index++)
				{
					if (pending[index] != null &&
						(position - pending[index].position) > WINDOW)
					{
						pending[index] = null;
					}
				}
			}
		}

		println("scanned " + scanned + " instructions, " + hits + " hit(s)");
		if (hits == 0)
		{
			println("No lui/addiu pair materialises the targets. Next:");
			println(" * ReportReferences.java on the target to see every reference");
			println(" * the address may be stored through a computed struct field, so");
			println("   check who writes the surrounding object (see the vtables)");
		}
	}
}
