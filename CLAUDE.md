# Notes for working on this project

Rules:
- Nothing from the disc is committed or packaged: `gamedata/`, `generated*/`, `build*/`, `out/`, `logs/`, `userdata/` stay ignored.
- No keys, no decryption. Patches and names are addresses and hashes; every patch checks the bytes it expects first.
- Native code only: no interpreter or run-time code generation. Missed code must stop loudly.
- No GPL code. Facts from public documents are fine, with the source named.
- Test runs: headless, muted, with a time limit and low priority. Ask before one that opens a window.
- New picture options start switched off.
- Publish or push nothing without being asked.

Build: `powershell -ExecutionPolicy Bypass -File tools\build.ps1 -Config Release`.
Instruction tests: `tools\run_ppc_tests.ps1 -Config Release`. Part tests: `shsm_game.exe --selftest <name> --gamedata <folder>`.
Settings and actions are listed twice, in code and in `recomplauncher.json`: change both.
State and open points: `docs/STATUS.md`.
