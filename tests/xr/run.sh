#!/bin/bash
# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# run.sh <name> <script> [arguments]: run one test with its own display, OpenXR runtime (Monado
# with a simulated headset) and home folder, so several can run at the same time. See README.md.

name=$1 script=$2; shift 2
here=$(cd "$(dirname "$0")" && pwd)
export BLENDER_SRC=$(cd "$here/../.." && pwd)
blender=${BLENDER:-$BLENDER_SRC/../build/bin/blender}
out=${OUT:-/tmp/xr-tests}
dir=$out/$name

rm -rf "$dir"
mkdir -p "$dir"/{home,tmp,state,run}
chmod 700 "$dir/run"
export HOME=$dir/home TMPDIR=$dir/tmp XR_STATE_DIR=$dir/state XDG_RUNTIME_DIR=$dir/run
# Small images, they are drawn on the CPU. SCALE=100 for screenshots.
export XRT_COMPOSITOR_SCALE_PERCENTAGE=${SCALE:-25} OXR_VIEWPORT_SCALE_PERCENTAGE=${SCALE:-25}
export XR_RUNTIME_JSON=${XR_RUNTIME_JSON:-/usr/share/openxr/1/openxr_monado.json}

# A free display number.
exec 3> "$dir/display"
Xvfb -displayfd 3 -screen 0 1280x800x24 > /dev/null 2>&1 & xvfb=$!
for _ in $(seq 50); do [ -s "$dir/display" ] && break; sleep 0.1; done
export DISPLAY=:$(cat "$dir/display")

# Monado ends when its standard input is closed.
mkfifo "$dir/stdin"
sleep infinity > "$dir/stdin" & input=$!
QWERTY_ENABLE=1 XRT_COMPOSITOR_FORCE_XCB=1 monado-service < "$dir/stdin" > "$dir/monado.log" 2>&1 &
monado=$!
echo $monado > "$dir/run/monado_pid"
sleep 3

timeout "${TIME:-400}" "$blender" --gpu-backend "${GPU:-opengl}" --enable-event-simulate \
  --factory-startup --window-geometry 0 0 1000 700 --python "$here/$script" -- "$@" \
  > "$dir/log.txt" 2>&1
code=$?
kill $input $monado $xvfb 2> /dev/null

errors=$(grep -cE "CHECK.* FAIL|EXCEPTION|Traceback|BLI_assert failed|AddressSanitizer" "$dir/log.txt")
checks=$(grep -cE "CHECK.* OK" "$dir/log.txt")
if [ $code = 0 ] && [ "$errors" = 0 ] && [ "$checks" != 0 ]; then
  echo "passed $name ($checks checks)"
  exit 0
fi
echo "FAILED $name (exit code $code, $checks checks passed, $errors errors), see $dir/log.txt"
grep -E "CHECK.* FAIL|EXCEPTION|Error|BLI_assert failed|AddressSanitizer" "$dir/log.txt" | cut -c1-240 | sort | uniq -c | head -20
exit 1
