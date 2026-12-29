# The recompiler

`tools/recomp` reads `main.dol` and writes one C++ function per game function, plus a table for calls through
pointers. No interpreter and no code made at run time: code that was missed stops the game with a message.

- `src/ppc_decode.cpp` decoder, `src/analysis.cpp` finds functions and switch tables, `src/codegen.cpp` writes C++.
- `config/<disc>/`, one folder for each disc (SHLPA4 Europe, R5WEA4 USA), chosen by the set-up:
- `config/<disc>/analysis.txt`: hand-made corrections (data inside code, function starts).
- `config/<disc>/hle.txt`: functions replaced by the runtime (thread switch, debug output, DSP start).
- `config/<disc>/symbols.txt`: names of library functions the runtime needs, and the places in the game its fixes use.

These files hold addresses, names and hashes, never game code. Generated code uses the addresses the program is
loaded at. It checks for interrupts at the end of every loop pass.

## Registers

A function works on local copies of the registers it uses, which the compiler can keep in the PC's registers. Changed
ones are written back before calls, returns, interrupt checks and helpers that see the whole processor; afterwards those
still needed are read again. The stack pointer is written through at once. Loads and stores relative to r1, r2 and r13 skip the
test for hardware registers.

## Tests

`tools\run_ppc_tests.ps1` compares the C++ of the instructions with a model: 76,631 cases, none differ.

`tests/recomp/lockstep.py` compares two translations of the whole program: it runs every function on made-up registers
and memory and compares what each leaves behind. The change to local registers was checked with it: 83,232 runs over
13,998 functions, none differ. 11,843 of the functions reached their end at least once; the others were stopped in a
loop or by an address that leads nowhere, and only what they had written until then was compared (nothing after a fault).
