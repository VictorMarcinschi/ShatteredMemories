// List references to addresses (functions or data). Args: <out file> <0xaddr> [...]
// One line per reference: target, from address, reference type, containing function, instruction;
// data references add the three instructions after them (the field offset used through a loaded pointer).
// Output (game code facts) goes to gamedata/, which is git-ignored.
//@category Recomp
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.symbol.Reference;

import java.io.PrintWriter;

public class Xrefs extends GhidraScript {
  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
      for (int i = 1; i < args.length; ++i) {
        Address a = toAddr(Long.parseLong(args[i].substring(2), 16));
        out.println("// ===== refs to " + a);
        for (Reference r : getReferencesTo(a)) {
          Address from = r.getFromAddress();
          Function f = getFunctionContaining(from);
          Instruction ins = getInstructionAt(from);
          out.println(a + " <- " + from + " " + r.getReferenceType() + " in " +
                      (f == null ? "?" : f.getName() + "@" + f.getEntryPoint()) +
                      (ins == null ? "" : "  " + ins.toString()));
          // Data reads: the next instructions show the field offset used through the loaded pointer.
          if (ins != null && r.getReferenceType().isData()) {
            Instruction n = ins.getNext();
            for (int k = 0; k < 3 && n != null; ++k, n = n.getNext()) out.println("      " + n.getAddress() + "  " + n);
          }
        }
      }
    }
  }
}
