# The recompiler

`tools/recomp` reads `main.dol` and writes one C++ function per game function, plus a table for calls through
pointers. No interpreter and no code made at run time: code that was missed stops the game with a message.

- `src/ppc_decode.cpp` decoder, `src/analysis.cpp` finds functions and switch tables, `src/codegen.cpp` writes C++.
- `config/SHLPA4/analysis.txt`: hand-made corrections (data inside code, function starts).
- `config/SHLPA4/hle.txt`: functions replaced by the runtime (thread switch, debug output, DSP start).
- `config/SHLPA4/symbols.txt`: names of library functions the runtime needs.

These files hold addresses, names and hashes, never game code. Generated code uses the addresses the program is
loaded at. It checks for interrupts at the end of every loop pass.

`tools\run_ppc_tests.ps1` compares the C++ of the instructions with a model: 76,631 cases, none differ.
