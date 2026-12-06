#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 VERHILLE Arnaud
# Recette du pilote installé ; ne compile ni n'installe le kext/plugin.
. ./lib.sh
. ./guilib.sh
failed=0
printf 'probe,rc\n' > "$OUT/status.csv"
for probe in pbuffertest pbuffersurfacetest; do
    case "$probe" in
        pbuffertest) frameworks='-framework OpenGL' ;;
        *) frameworks='-framework IOKit -framework CoreFoundation' ;;
    esac
    gcc-4.0 -arch ppc -O1 -Wall -isysroot "$SDK" -o "$probe" \
        "$SRC/guest/gltest/$probe.c" $frameworks > "$OUT/build-$probe.txt" 2>&1 || exit 1
    gui_run "PBTEST_REQUIRE=POMPPC ./$probe" 120 > "$OUT/$probe.txt" 2>&1
    rc=$?
    printf '%s,%s\n' "$probe" "$rc" >> "$OUT/status.csv"
    [ "$rc" = 0 ] || failed=1
    cp "$probe" "$OUT/" || failed=1
done
cat "$OUT/status.csv"
exit "$failed"
