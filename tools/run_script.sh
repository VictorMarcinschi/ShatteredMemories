#!/bin/bash
# Headless scripted run + contact sheet: tools/run_script.sh <tag> <seconds> <pad script> [from frame] [every] [exe]
cd "$(dirname "$0")/.."
export SHSM_SHOT_EVERY=${5:-60} SHSM_PAD_SCRIPT="$3"
powershell -ExecutionPolicy Bypass -File tools/boot_headless.ps1 -Seconds $2 -Tag $1 ${6:+-Exe $6} | grep -E "^(exit|elapsed|warn)|fatal"
D=$(ls -d logs/runs/$1-2*|tail -1); echo $D
grep -iE "fatal|crash|GPU Hang|skipped|not implemented| ERR " $D/game.log | grep -v "thread\|host:" | cut -c1-220 | head -8
powershell -ExecutionPolicy Bypass -File tools/contact_sheet.ps1 -Dir $D/shots -Out logs/$1.png -From ${4:-0}
