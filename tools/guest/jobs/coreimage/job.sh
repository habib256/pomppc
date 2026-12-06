#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 VERHILLE Arnaud
# Sonde dans la VM de developpement en mode bureau. Ne remplace pas le plugin.
# stage.sh coreimage /tmp/ci ; devloop.py run /tmp/ci
# Un fichier required-speed contenant 0 active le diagnostic prive Tiger.
# Un fichier null-pixelformat contenant 1 active le diagnostic CGLS.
# Un fichier screen-mask contenant 1 choisit le format accéléré de l’écran.
# Les images sont comparees SUR L'HOTE avec tools/gl/cicmp.py ; le succes
# de ce job ne prouve ni l'identite des pixels ni le calcul des filtres par GPU.
. ./lib.sh
. ./guilib.sh
gcc-4.0 -arch ppc -O1 -Wall -isysroot "$SDK" -o citest \
    "$SRC/guest/gltest/citest.m" -framework Cocoa -framework QuartzCore \
    -framework OpenGL > "$OUT/build.txt" 2>&1 || exit 1
extra=
if [ -f required-speed ]; then
    case "$(cat required-speed)" in
        0) extra=CITEST_REQUIRED_SPEED=0 ;;
        *) echo "required-speed : seule la valeur de diagnostic 0 est admise"; exit 2 ;;
    esac
fi
if [ -f null-pixelformat ]; then
    case "$(cat null-pixelformat)" in
        1) extra="$extra CITEST_NULL_PIXELFORMAT=1" ;;
        *) echo "null-pixelformat : seule la valeur de diagnostic 1 est admise"; exit 2 ;;
    esac
fi
if [ -f screen-mask ]; then
    case "$(cat screen-mask)" in
        1) extra="$extra CITEST_SCREEN_MASK=1" ;;
        *) echo "screen-mask : seule la valeur 1 est admise"; exit 2 ;;
    esac
fi
failed=0
printf 'mode,scene,rc\n' > "$OUT/status.csv"
for mode in cpu gl quartz; do
    for scene in identity invert sepia blur composite; do
        gui_run "env $extra CITEST_REQUIRE=POMPPC POMPPC_GL_STATS=1 POMPPC_GL_NOTE=$PWD/note-$mode-$scene.txt ./citest $mode $scene $PWD/$mode-$scene.ppm" \
            120 > "$OUT/$mode-$scene.txt" 2>&1
        rc=$?
        printf '%s,%s,%s\n' "$mode" "$scene" "$rc" >> "$OUT/status.csv"
        [ "$rc" = 0 ] || failed=1
        if [ -f "$mode-$scene.ppm" ]; then
            cp "$mode-$scene.ppm" "$OUT/" || failed=1
        else
            failed=1
        fi
        [ ! -f "note-$mode-$scene.txt" ] || cp "note-$mode-$scene.txt" "$OUT/" || failed=1
    done
done
cp citest "$OUT/" || failed=1
cat "$OUT/status.csv"
exit "$failed"
