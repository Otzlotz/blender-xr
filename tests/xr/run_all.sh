#!/bin/bash
# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# run_all.sh [pattern]: run the tests in tests.txt whose line matches the pattern (all without),
# JOBS (default 3) at the same time. The ones marked with "alone" run at the end, one by one.

here=$(cd "$(dirname "$0")" && pwd)
export here
run() {
  IFS='|' read -r name time script env args <<< "$1"
  # shellcheck disable=SC2086
  env ${env/alone/} TIME=$time bash "$here/run.sh" $name $script $args
}
export -f run
list=$(grep -vE '^(#|$)' "$here/tests.txt" | grep -E "${1:-.}")
code=0
grep -v '|alone' <<< "$list" | xargs -r -P "${JOBS:-3}" -d '\n' -I{} bash -c 'run "$1"' _ {} || code=1
grep '|alone' <<< "$list" | xargs -r -P 1 -d '\n' -I{} bash -c 'run "$1"' _ {} || code=1
exit $code
