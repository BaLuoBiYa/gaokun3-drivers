#!/bin/bash
# Start hexagonrpcd for SLPI (sdsp) with the two-phase warm restart required
# by the MateBook E Go Windows-built SLPI firmware so SEE registers sensors.
set -euo pipefail

BIN="/usr/local/bin/hexagonrpcd"
ROOT="/usr/local/share/gaokun3/hexagonrpcd-root"
DEV="/dev/fastrpc-sdsp"

for _ in $(seq 1 30); do
    [ -e "$DEV" ] && break
    sleep 1
done

# First pass: trigger SEE registry initialization, then bounce once.
"$BIN" -f "$DEV" -d sdsp -s -R "$ROOT" &
PID=$!
sleep 8
kill "$PID" 2>/dev/null || true
wait "$PID" 2>/dev/null || true
sleep 2

# Second pass: stay in foreground for systemd supervision.
exec "$BIN" -f "$DEV" -d sdsp -s -R "$ROOT"
