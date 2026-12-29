#!/bin/bash
# Drive headless runs step by step (SHSM_CMD_FILE). LIVE=<name> picks the run (default "live"), so several can be up.
#   tools/live.sh start <seconds> [exe] [user folder] [game files]   start a bounded run in the background
#   tools/live.sh do "<pad script or command>" [wait seconds] [shot name]
#   tools/live.sh stop                                  stop the run this script started
cd "$(dirname "$0")/.."
N=${LIVE:-live}; CMD=logs/$N.cmd
case "$1" in
  start)
    : > $CMD
    export SHSM_CMD_FILE="$(cygpath -m "$PWD/$CMD")"
    nohup powershell -ExecutionPolicy Bypass -File tools/boot_headless.ps1 -Seconds "$2" -Tag $N -AllowConcurrent ${3:+-Exe $3} ${4:+-User "$(cygpath -w "$PWD/$4")"} ${5:+-ExtraArgs "--gamedata $5"} > logs/$N.out 2>&1 &
    sleep 4; D=$(ls -d logs/runs/$N-2* | tail -1); echo "$D"
    # the process whose command line names this run's own folder
    powershell -NoProfile -Command "(Get-CimInstance Win32_Process | Where-Object { \$_.Name -notlike 'powershell*' -and \$_.CommandLine -like '*$(basename "$D")*' }).ProcessId" | tr -d '\r' | head -1 > logs/$N.pid; cat logs/$N.pid ;;
  do)
    D=$(ls -d logs/runs/$N-2* | tail -1)
    [ -n "$2" ] && printf '%s\n' "$2" >> $CMD
    sleep "${3:-1}"
    if [ -n "$4" ]; then printf 'shot %s\n' "$4" >> $CMD; sleep 0.4; fi
    grep -E "FATAL|fatal|GPU Hang" "$D/game.log" | head -3 ;;
  stop)
    [ -s logs/$N.pid ] && taskkill //PID "$(cat logs/$N.pid)" //F; : > logs/$N.pid ;;
esac
