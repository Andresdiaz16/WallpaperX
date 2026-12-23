#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs one tst_*.qml file, so that WALLPAPERX_TEST_PHASE picks its cases by name as it picks the phases of
# the C++ tests (control_run.sh --phase, test_phases.sh). Unset, the whole file runs.
#
#   qml_phase_entry.sh <program> <file.qml>
set -u
program="$1" file="$2"
[ -n "${WALLPAPERX_TEST_PHASE-}" ] || exec "$program" -input "$file"

suite=$(sed -n 's/^    name: "\([A-Za-z]*\)"$/\1/p' "$file")
offered=$(sed -n 's/^    function \(test_[A-Za-z0-9_]*\)(.*/\1/p' "$file" | grep -v '_data$')
if [ -z "$suite" ] || [ -z "$offered" ]; then
    echo "FAIL (harness): no suite name or no cases were found in $file"
    exit 1
fi
chosen=$(printf '%s\n' "$offered" | grep -P -e "$WALLPAPERX_TEST_PHASE")
if [ -z "$chosen" ]; then
    echo "FAIL (harness): WALLPAPERX_TEST_PHASE='$WALLPAPERX_TEST_PHASE' matches none of the cases in $file"
    printf '  offered phase: %s\n' $offered
    exit 1
fi
set --
for name in $chosen; do
    echo "phase '$name' runs (WALLPAPERX_TEST_PHASE='$WALLPAPERX_TEST_PHASE')"
    set -- "$@" "$suite::$name"
done
"$program" -input "$file" "$@"
status=$?
echo "WALLPAPERX_TEST_PHASE='$WALLPAPERX_TEST_PHASE' ran $# of $(printf '%s\n' "$offered" | wc -l) cases"
exit "$status"
