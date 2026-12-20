// Report every reference to a set of addresses, with the containing function.
//
// This is the question the screen-layer work keeps hitting: "who touches this
// global / who calls this entry point?". Ghidra's reference list is the right
// answer, but the Listing view only shows it one address at a time, and for a
// data address it hides the interesting part (which function owns the code that
// reads or writes it).
//
// Defaults to the screen-layer state:
//   0x291DA0  16-entry widget table (never written at runtime)
//   0x287B10  16 screen-layer records (0x44 bytes each)
//   0x136978  widget-table writer (only self-referential so far)
//   0x137678  widget-table writer (only self-referential so far)
//   0x131510  layer walker (3 callers found)
//   0x131130  per-layer draw path (runs ~28k times per minute at runtime)
//   0x136260  widget/sprite draw (runs ~200 times, draws nothing)
//   0x123368  installs the per-frame callback pair
//
//@category PS2Recomp
//@menupath Tools.PS2Recomp.Report references
//@toolbar

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSpace;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.RefType;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.ReferenceIterator;
import ghidra.program.model.symbol.ReferenceManager;

public class ReportReferences extends GhidraScript
{
	private static final String DEFAULT_TARGETS =
		"0x291DA0,0x287B10,0x136978,0x137678,0x131510,0x131130,0x136260,0x123368";

	@Override
	public void run() throws Exception
	{
		String raw = askString("Targets", "Comma separated addresses:", DEFAULT_TARGETS);
		if (raw == null || raw.trim().isEmpty())
		{
			raw = DEFAULT_TARGETS;
		}

		AddressSpace space = currentProgram.getAddressFactory().getDefaultAddressSpace();
		ReferenceManager referenceManager = currentProgram.getReferenceManager();

		for (String chunk : raw.trim().split("[,\\s]+"))
		{
			if (chunk.isEmpty())
			{
				continue;
			}
			long value;
			try
			{
				String text = chunk.toLowerCase();
				value = Long.parseUnsignedLong(
					text.startsWith("0x") ? text.substring(2) : text, 16);
			}
			catch (NumberFormatException exception)
			{
				println("ignoring unparseable address: " + chunk);
				continue;
			}

			Address target = space.getAddress(value);
			Function owner = getFunctionContaining(target);
			String ownerName = (owner != null) ? owner.getName() : "(not in a function)";
			ReferenceIterator references = referenceManager.getReferencesTo(target);

			println("");
			println(String.format("=== 0x%06X  in %s ===", value, ownerName));
			int total = 0;
			while (references.hasNext())
			{
				Reference reference = references.next();
				Address from = reference.getFromAddress();
				Function caller = getFunctionContaining(from);
				String callerName = (caller != null) ? caller.getName() : "(no function)";
				RefType type = reference.getReferenceType();
				String kind;
				if (type.isCall())
				{
					kind = "CALL";
				}
				else if (type.isJump())
				{
					kind = "JUMP";
				}
				else if (type.isRead())
				{
					kind = "READ";
				}
				else if (type.isWrite())
				{
					kind = "WRITE";
				}
				else
				{
					kind = "DATA";
				}
				println(String.format("  %-5s from 0x%06X in %s   (%s)",
					kind, from.getOffset(), callerName, type.toString()));
				total++;
			}
			if (total == 0)
			{
				println("  no references");
			}
			else
			{
				println(String.format("  %d reference(s)", total));
			}
		}
	}
}
