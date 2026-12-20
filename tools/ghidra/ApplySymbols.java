// Name the imported SLPS_258.50 functions from the recompiler's function table.
//
// The game ELF is stripped (no .symtab/.strtab), so after import every function
// is FUN_00100xxx. The recompiler already produced a complete address -> function
// map in generated/ee/register_functions.cpp; this script replays it into Ghidra
// so addresses match docs/ and the generated C++ names.
//
// A PS2 ELF is also reached indirectly in places, so auto-analysis finds fewer
// functions than the table contains. Creating the missing ones is what
// disassembles their bodies, which is a prerequisite for FindAddressLoads.java.
//
//@category PS2Recomp
//@menupath Tools.PS2Recomp.Apply recompiled symbols
//@toolbar

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSpace;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.SourceType;

public class ApplySymbols extends GhidraScript
{
	private static final Pattern ENTRY_PATTERN = Pattern.compile(
		"g_ps2RecompiledFunctionTable\\[\\d+\\]\\s*=\\s*(\\w+);\\s*//\\s*(0x[0-9a-fA-F]+)");

	// [kimikiss-recomp] vtables identified while bringing the port up.
	private static final long[][] VTABLES = {
		{ 0x2A7590L, 0 }, // CFile
		{ 0x2A79A0L, 1 }, // stream queue
		{ 0x2A7E20L, 2 }, // object B
		{ 0x2A8388L, 3 }, // object A
		{ 0x2931B8L, 4 }, // HTCI reader
	};

	private static final String[] VTABLE_NAMES = {
		"CFile_vtable",
		"StreamQueue_vtable",
		"ObjectB_vtable",
		"ObjectA_vtable",
		"HtciReader_vtable",
	};

	@Override
	public void run() throws Exception
	{
		File registerFile = pickRegisterFile();
		if (registerFile == null)
		{
			println("no register_functions.cpp selected, nothing to do");
			return;
		}

		Map<String, Long> lowest = new LinkedHashMap<>();
		try (BufferedReader reader = new BufferedReader(new FileReader(registerFile)))
		{
			String line;
			while ((line = reader.readLine()) != null)
			{
				Matcher matcher = ENTRY_PATTERN.matcher(line);
				if (!matcher.find())
				{
					continue;
				}
				String name = matcher.group(1);
				long address = Long.parseUnsignedLong(matcher.group(2).substring(2), 16);
				Long previous = lowest.get(name);
				if (previous == null || address < previous.longValue())
				{
					lowest.put(name, Long.valueOf(address));
				}
			}
		}

		println("parsed " + lowest.size() + " unique recompiled functions from " + registerFile);
		if (lowest.isEmpty())
		{
			println("nothing parsed - is this generated/ee/register_functions.cpp?");
			return;
		}

		AddressSpace space = currentProgram.getAddressFactory().getDefaultAddressSpace();
		List<Map.Entry<String, Long>> entries = new ArrayList<>(lowest.entrySet());
		entries.sort((left, right) -> Long.compare(left.getValue().longValue(), right.getValue().longValue()));

		int created = 0;
		int renamed = 0;
		int skipped = 0;
		int processed = 0;

		for (Map.Entry<String, Long> entry : entries)
		{
			if (monitor.isCancelled())
			{
				break;
			}
			monitor.incrementProgress(1);
			Address address = space.getAddress(entry.getValue().longValue());
			Function existing = getFunctionAt(address);
			try
			{
				if (existing == null)
				{
					Function createdFunction = createFunction(address, entry.getKey());
					if (createdFunction == null)
					{
						skipped++;
					}
					else
					{
						created++;
					}
				}
				else
				{
					existing.setName(entry.getKey(), SourceType.IMPORTED);
					renamed++;
				}
			}
			catch (Exception exception)
			{
				skipped++;
				if (skipped <= 10)
				{
					println("skip " + entry.getKey() + " at 0x" + Long.toHexString(entry.getValue()) +
						": " + exception.getMessage());
				}
			}
			processed++;
			if ((processed % 500) == 0)
			{
				println("... " + processed + "/" + entries.size());
			}
		}

		for (int i = 0; i < VTABLES.length; i++)
		{
			try
			{
				createLabel(space.getAddress(VTABLES[i][0]), VTABLE_NAMES[i], true);
				println("label " + VTABLE_NAMES[i] + " at 0x" + Long.toHexString(VTABLES[i][0]));
			}
			catch (Exception exception)
			{
				println("could not label " + VTABLE_NAMES[i] + ": " + exception.getMessage());
			}
		}

		println("functions created=" + created + " renamed=" + renamed + " skipped=" + skipped);
		println("now run Analysis > Auto Analyze, then FindAddressLoads.java");
	}

	private File pickRegisterFile()
	{
		String configured = System.getenv("KIMIKISS_REGISTER_FUNCTIONS");
		if (configured != null && !configured.isEmpty())
		{
			File candidate = new File(configured);
			if (candidate.isFile())
			{
				return candidate;
			}
			println("KIMIKISS_REGISTER_FUNCTIONS does not point at a file: " + configured);
		}
		try
		{
			return askFile("Select generated/ee/register_functions.cpp", "Open");
		}
		catch (ghidra.util.exception.CancelledException exception)
		{
			return null;
		}
	}
}
