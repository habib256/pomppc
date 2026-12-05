#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 VERHILLE Arnaud
"""Compare pixel-for-pixel les sorties PPM P6 des rendus Core Image."""

import argparse
import re
import sys
from pathlib import Path


HEADER_GAP = rb"(?:[ \t\r\n\v\f]|\#[^\r\n]*[\r\n])+"
HEADER = re.compile(
    rb"P6"
    + HEADER_GAP + rb"([0-9]+)"
    + HEADER_GAP + rb"([0-9]+)"
    + HEADER_GAP + rb"0*255[ \t\r\n\v\f]"
)


def read_ppm(path):
    data = path.read_bytes()
    header = HEADER.match(data)
    if header is None:
        raise ValueError(f"{path} : en-tête PPM P6 invalide (maxval attendu : 255)")

    try:
        width, height = (int(value) for value in header.groups())
    except ValueError as error:
        raise ValueError(f"{path} : dimensions PPM invalides") from error
    if width == 0 or height == 0:
        raise ValueError(f"{path} : dimensions PPM nulles")

    # Le séparateur final est un seul octet. Le raster peut commencer par
    # n'importe quelle valeur, y compris un blanc ou un dièse.
    raster = memoryview(data)[header.end():]
    expected_bytes = width * height * 3
    if len(raster) != expected_bytes:
        raise ValueError(
            f"{path} : raster de {len(raster)} octets, {expected_bytes} attendus"
        )
    return (width, height), raster


def compare_rgb(cpu, gpu):
    maximum = 0
    total = 0
    different_pixels = 0
    for offset in range(0, len(cpu), 3):
        red = abs(cpu[offset] - gpu[offset])
        green = abs(cpu[offset + 1] - gpu[offset + 1])
        blue = abs(cpu[offset + 2] - gpu[offset + 2])
        pixel_max = max(red, green, blue)
        maximum = max(maximum, pixel_max)
        total += red + green + blue
        different_pixels += pixel_max != 0
    return maximum, total / len(cpu), different_pixels


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cpu", type=Path, help="image de référence CPU")
    parser.add_argument("gpu", type=Path, help="image OpenGL")
    parser.add_argument(
        "--max-diff",
        type=int,
        default=0,
        metavar="N",
        help="écart maximal autorisé par composante RGB (défaut : %(default)s)",
    )
    args = parser.parse_args()
    if not 0 <= args.max_diff <= 255:
        parser.error("--max-diff doit être compris entre 0 et 255")

    try:
        cpu_size, cpu = read_ppm(args.cpu)
        gpu_size, gpu = read_ppm(args.gpu)
        if cpu_size != gpu_size:
            raise ValueError(f"dimensions différentes : CPU {cpu_size}, GL {gpu_size}")
    except (OSError, ValueError) as error:
        print(f"cicmp : {error}", file=sys.stderr)
        return 2

    maximum, mean, different_pixels = compare_rgb(cpu, gpu)
    width, height = cpu_size
    print(
        f"{width}×{height} | écart RGB max. {maximum} (seuil {args.max_diff}), "
        f"moyen {mean:.6f} | pixels différents {different_pixels}/{width * height}"
    )
    return int(maximum > args.max_diff)


if __name__ == "__main__":
    sys.exit(main())
