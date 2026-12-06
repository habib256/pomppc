#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 VERHILLE Arnaud
# run-all.sh — harnais de non-régression de POMPPC.
#
#   ./tests/run-all.sh          # tout ce qui ne demande ni disque invité ni X
#   ./tests/run-all.sh --slow   # + les tests qui lancent réellement QEMU :
#                               #   qfb_smoke.py et qgpu_smoke.py (Open Firmware,
#                               #   sans invité), bridge_probe (run_tiger.sh)
#
# Ce qu'il saute selon l'hôte : le binaire rapide et pgo-train.sh --dry-run hors
# PC Linux x86-64 ; le backend audio sondé est coreaudio sur macOS, pa ailleurs.
# Ce qui manque (shellcheck, QEMU, arbre QEMU patché, frontend non construit,
# compilateur C, sources de DarkPlaces) est « ignoré », jamais un échec.
#
# Hors harnais, à la main : tests/fastfp-ppc.sh (qemu-ppc linux-user et
# powerpc-linux-gnu-gcc), tests/tcg_jitblocks_test.py (capstone), et l'outil
# tests/qgpu_replay.c (rejeu natif d'un vidage, construit par la matrice).
#
# Le dépôt est majoritairement du Bash, et les scripts SONT l'interface
# utilisateur : une faute de frappe dans un lanceur est un bug produit. Jusqu'ici
# rien ne lançait tests/qfb_smoke.py ni bridge_probe, et « nettoyage de cohérence »
# voulait dire relecture à l'œil. Ce script rend ces vérifications exécutables.
#
# Code de sortie : 0 si tout passe.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
SLOW=0; [ "${1:-}" = "--slow" ] && SLOW=1

pass=0; fail=0; skip=0
ok()   { echo "  ✔ $*"; pass=$((pass+1)); }
ko()   { echo "  ✘ $*"; fail=$((fail+1)); }
noop() { echo "  – $* (ignoré)"; skip=$((skip+1)); }

echo "=== 1. syntaxe des scripts shell ==="
# Tout ce qui est exécutable et commence par un shebang bash/sh.
# (boucle while plutôt que mapfile : le bash 3.2 de macOS n'a pas mapfile.)
SH=()
while read -r f; do SH+=("$f"); done < <(git ls-files | while read -r f; do
  [ -f "$f" ] || continue
  head -c 2 "$f" 2>/dev/null | grep -q '#!' || continue
  head -1 "$f" | grep -qE 'bash|/bin/sh' && echo "$f"
done)
for f in ${SH[@]+"${SH[@]}"}; do
  if bash -n "$f" 2>/dev/null; then ok "bash -n $f"; else ko "bash -n $f"; fi
done

echo
echo "=== 2. shellcheck (si installé) ==="
if command -v shellcheck >/dev/null 2>&1; then
  for f in ${SH[@]+"${SH[@]}"}; do
    # SC1091 : les 'source' dynamiques (config.env, caps.sh) ne sont pas suivis.
    if shellcheck -e SC1091 -S warning "$f" >/dev/null 2>&1; then ok "shellcheck $f"
    else ko "shellcheck $f  ($(shellcheck -e SC1091 -S warning -f gcc "$f" 2>/dev/null | head -1))"; fi
  done
else
  noop "shellcheck absent (sudo apt-get install -y shellcheck)"
fi

echo
echo "=== 3. syntaxe Python ==="
for f in $(git ls-files '*.py'); do
  if python3 -m py_compile "$f" 2>/dev/null; then ok "py_compile $f"; else ko "py_compile $f"; fi
done
if python3 tests/frame_report_test.py; then ok "frame-time report"; else ko "frame-time report"; fi
if python3 tests/flyby_report_test.py; then ok "fixed-step flyby report"; else ko "fixed-step flyby report"; fi
if python3 tests/matrice_test.py >/dev/null; then ok "matrice de jeux : règles de scène, ppmcmp"; else ko "matrice de jeux (python3 tests/matrice_test.py)"; fi
if python3 tests/endurance_memory_test.py; then ok "endurance : collecte RAM"; else ko "endurance : collecte RAM"; fi
if python3 tests/endurance_launch_test.py; then ok "endurance : arrêt pendant le lancement"; else ko "endurance : arrêt pendant le lancement"; fi
if python3 tests/host_detach_test.py; then ok "VM détachée : survit au groupe du lanceur"; else ko "VM détachée : survit au groupe du lanceur"; fi
if python3 tests/shellcleanup_test.py; then ok "nettoyage des sondes : noms préservés"; else ko "nettoyage des sondes"; fi
if python3 tests/threadbusy_test.py; then ok "sample hôte : coûts et attentes par fil"; else ko "sample hôte : coûts et attentes par fil"; fi
if python3 tests/samplejit_test.py; then ok "sample arm64 : PC invités et appelants sans ambiguïté"; else ko "sample arm64 : PC invités et appelants sans ambiguïté"; fi
if python3 tests/machonm_stubs_test.py; then ok "Mach-O ppc : symboles indirects"; else ko "Mach-O ppc : symboles indirects"; fi
if python3 tests/tiger_launcher_test.py; then ok "lanceur Tiger ImGuiDock"; else ko "lanceur Tiger ImGuiDock"; fi
if python3 tests/os9_cpu_test.py; then ok "profils CPU OS 9"; else ko "profils CPU OS 9"; fi
if python3 tests/chime_extract_test.py; then ok "extraction carillon G4"; else ko "extraction carillon G4"; fi
if python3 tests/cmr_track_projection_test.py; then ok "CMR : copie Track TXP exacte et refus archives"; else ko "CMR : copie Track TXP"; fi
POLLNS_SRC="${QEMU_SRC:-${HOME:-}/src/qemu}"
if [ "$(uname -s)" = Darwin ] && command -v cc >/dev/null 2>&1 &&
   command -v pkg-config >/dev/null 2>&1 && pkg-config --exists glib-2.0 &&
   [ -f "$POLLNS_SRC/util/qemu-timer.c" ] &&
   grep -q POMPPC_POLL_NS "$POLLNS_SRC/util/qemu-timer.c"; then
  if python3 tools/tcg/pollnsproof.py "$POLLNS_SRC"; then ok "POLLNS : contrat de g_poll"; else ko "POLLNS : contrat de g_poll"; fi
else
  noop "POLLNS : macOS, glib de développement et arbre QEMU tcg/0058 requis"
fi
if [ "$(uname -sm)" = "Darwin arm64" ] && command -v cc >/dev/null 2>&1 &&
   [ -f "$POLLNS_SRC/tcg/aarch64/tcg-target.c.inc" ]; then
  if python3 tools/tcg/coldbranchproof.py "$POLLNS_SRC"; then ok "M4 : portes longues exécutées (préparation zone froide)"; else ko "M4 : portes longues"; fi
  if grep -q tcg_out_cold_veneers "$POLLNS_SRC/tcg/aarch64/tcg-target.c.inc"; then
    if python3 tools/tcg/coldzoneproof.py "$POLLNS_SRC"; then ok "M4 : zone froide, relais et pools"; else ko "M4 : zone froide"; fi
  else
    noop "zone froide arm64 : arbre QEMU tcg/0066 requis"
  fi
else
  noop "portes longues : Mac arm64 et sources QEMU requis"
fi
if python3 tests/screamer_audio_test.py; then ok "Screamer et profil audio stable"; else ko "Screamer et profil audio stable"; fi
if python3 tests/screamer_clock_test.py; then ok "Horloge DMA Screamer"; else ko "Horloge DMA Screamer"; fi
if [ -x frontend/build/pointer_test ]; then
  if frontend/build/pointer_test; then ok "souris fenêtre/plein écran"; else ko "souris fenêtre/plein écran"; fi
else
  noop "pointer_test non construit (cmake --build frontend/build)"
fi
if [ -x frontend/build/disks_test ]; then
  if frontend/build/disks_test >/dev/null; then ok "choix des disques du frontal"; else ko "choix des disques du frontal"; fi
else
  noop "disks_test non construit (cmake --build frontend/build)"
fi
if ./tests/disques_test.sh >/dev/null 2>&1; then ok "disques des lanceurs"; else ko "disques des lanceurs"; fi
if [ -x frontend/build/extras_test ]; then
  if frontend/build/extras_test >/dev/null; then ok "fichiers déposés, mémoire, versions"; else ko "fichiers déposés, mémoire, versions"; fi
else
  noop "extras_test non construit (cmake --build frontend/build)"
fi
if [ -x frontend/build/shared_test ]; then
  if frontend/build/shared_test >/dev/null; then ok "dossier partagé"; else ko "dossier partagé"; fi
else
  noop "shared_test non construit (cmake --build frontend/build)"
fi
if [ -x frontend/build/setup_test ]; then
  if frontend/build/setup_test >/dev/null; then ok "assistant de premier lancement"; else ko "assistant de premier lancement"; fi
else
  noop "setup_test non construit (cmake --build frontend/build)"
fi
if [ -x frontend/build/chime_test ]; then
  if frontend/build/chime_test; then ok "carillon : déclenchement et préférences"; else ko "carillon frontend"; fi
else
  noop "chime_test non construit (cmake --build frontend/build)"
fi
rm -rf tests/__pycache__ scripts/__pycache__ 2>/dev/null

echo
echo "=== 3 bis. version, épingles de la CI, paquet ==="
# Les témoins d'abord : un garde qui ne sait plus échouer dirait « passé » sur n'importe quoi.
if bash tools/check_version_strings.sh --self-test >/dev/null 2>&1; then ok "version : témoins"; else ko "version : témoins (bash tools/check_version_strings.sh --self-test)"; fi
if bash tools/check_version_strings.sh >/dev/null; then ok "version : une seule source"; else ko "version ($(bash tools/check_version_strings.sh 2>&1 | head -1))"; fi
if bash packaging/windows/check_windows_package.sh --self-test >/dev/null 2>&1; then ok "paquet Windows : témoins"; else ko "paquet Windows : témoins (bash packaging/windows/check_windows_package.sh --self-test)"; fi
# La ligne de QEMU du paquet Windows se teste ici aussi : le code n'a rien de Windows (LaunchPlan.h).
if command -v g++ >/dev/null 2>&1; then
  _lp="$(mktemp -d)"
  if g++ -std=c++17 -O0 -Ifrontend/src frontend/tests/launchplan_test.cpp frontend/src/LaunchPlan.cpp -o "$_lp/t" >/dev/null 2>&1 && "$_lp/t" >/dev/null 2>&1; then
    ok "paquet Windows : la ligne de QEMU"
  else ko "paquet Windows : la ligne de QEMU (frontend/tests/launchplan_test.cpp)"; fi
  rm -rf "$_lp"
fi
if bash tools/check_workflow_pins.sh --self-test >/dev/null 2>&1; then ok "épingles : témoins"; else ko "épingles : témoins (bash tools/check_workflow_pins.sh --self-test)"; fi
if bash tools/check_workflow_pins.sh >/dev/null; then ok "épingles : actions et images de .github/"; else ko "épingles ($(bash tools/check_workflow_pins.sh 2>&1 | grep -m1 -E 'NON ÉPINGLÉ|ÉCHEC'))"; fi
if bash packaging/check_package_payload.sh --self-test >/dev/null 2>&1; then ok "contenu du paquet : témoins"; else ko "contenu du paquet : témoins"; fi
if [ "$(uname -s)" = Linux ]; then
  if bash tests/apprun_test.sh >/dev/null 2>&1; then ok "démarrage de l'AppImage"
  else ko "démarrage de l'AppImage ($(bash tests/apprun_test.sh 2>&1 | grep -m1 ÉCHEC))"; fi
else noop "démarrage de l'AppImage (Linux seulement)"; fi

echo
echo "=== 4. cohérence doc ↔ binaire ==="
# La classe de bug la plus coûteuse du projet : le README décrivait un binaire
# (avec Screamer, sans slirp) qui ne correspondait plus à celui qui tournait.
# Comparer la doc au dépôt ne l'attrapait pas ; il faut interroger le binaire.
source config.env
source scripts/caps.sh
if [ -x "$QEMU_BIN" ] || command -v "$QEMU_BIN" >/dev/null 2>&1; then
  echo "  binaire : $QEMU_BIN"
  # screamer : sondage MACHINE. Le type peut être compilé sans que le macio
  # l'instancie — cas réellement rencontré, et le sondage par type disait « oui »
  # sur un binaire muet.
  # Code 2 = sondage impossible (≠ capacité absente) : on le signale comme
  # « ignoré » plutôt que comme un échec, sinon un hôte saturé produit un faux
  # rouge — le pendant du faux vert que tout ce dispositif existe pour éviter.
  cap() { # cap <étiquette> <prédicat…>
    "${@:2}"; local rc=$?
    case $rc in
      0) ok "$1" ;;
      2) noop "$1 — sondage impossible" ;;
      *) ko "$1 ABSENT — ./scripts/build_qemu_qfb.sh" ;;
    esac
  }
  cap "screamer instancié dans $MACHINE" qemu_machine_has "$QEMU_BIN" "$MACHINE" screamer
  cap "device qfb-pci"                   qemu_has_device   "$QEMU_BIN" qfb-pci
  cap "device qgpu-pci"                  qemu_has_device   "$QEMU_BIN" qgpu-pci
  cap "slirp"                            qemu_has_netdev   "$QEMU_BIN" user
  if [ "$(uname -s)" = Darwin ]; then
    cap "attente macOS à budget (tcg/0067)" qemu_has_poll_budget "$QEMU_BIN"
  fi
  # SMP : sondé sur le binaire 64 bits, celui que run_tiger.sh lance dès
  # SMP >= 2 — et sur la machine du lanceur, car -smp 2 exige via=pmu. C'était
  # la seule capacité annoncée par le README que rien ne vérifiait.
  if [ -x "${QEMU_BIN}64" ]; then
    cap "-smp 2 sur ${MACHINE} (ppc64)"  qemu_machine_smp_ok "${QEMU_BIN}64" "$MACHINE" 2
  else
    noop "-smp 2 — ${QEMU_BIN}64 absent"
  fi
  # PulseAudio est le backend de référence sur Linux ; sur macOS c'est coreaudio.
  case "$(uname -s)" in
    Darwin) cap "backend audio coreaudio"    qemu_has_audiodev "$QEMU_BIN" coreaudio ;;
    *)      cap "backend audio pa"           qemu_has_audiodev "$QEMU_BIN" pa ;;
  esac
  # Flottant rapide : la propriété de CPU x-fast-fp (patches/fastfp/). Son
  # absence n'est PAS un échec — elle veut dire que le binaire de référence n'a
  # pas encore été reconstruit depuis que le patch existe, et run_tiger.sh le
  # sait (FASTFP=1 prévient et repart en flottant exact). Ce qui serait un bug,
  # c'est que le lanceur l'annonce sans que le binaire l'ait : c'est justement
  # ce que qemu_cpu_has_fastfp interdit, ici comme là-bas.
  qemu_cpu_has_fastfp "$QEMU_BIN" "$MACHINE" "$CPU"; ffp_rc=$?
  case $ffp_rc in
    0) ok   "propriété CPU x-fast-fp (FASTFP=1 utilisable)" ;;
    2) noop "x-fast-fp — sondage impossible" ;;
    *) noop "x-fast-fp absent du binaire de référence (./scripts/build_qemu_qfb.sh)" ;;
  esac
else
  noop "QEMU introuvable ($QEMU_BIN)"
fi
# Binaire RAPIDE du PC (build-fast/, docs/binaire-rapide-x86.md) : run_tiger.sh le
# préfère s'il passe pomppc_fast_ok (relevé, version, processeur, série, caps).
# Présent mais écarté = le lanceur retombe sur la référence : à reconstruire.
source scripts/qemu_fast.sh
if [ "$(uname -s):$(uname -m)" != Linux:x86_64 ]; then
  noop "binaire rapide : PC Linux x86-64 seulement"
elif [ -e "${QEMU_FAST_BIN:-}" ]; then
  echo "  binaire rapide : $QEMU_FAST_BIN"
  if pomppc_fast_ok "$QEMU_FAST_BIN" 2 "$MACHINE"; then
    ok "binaire rapide pris par run_tiger.sh : $(pomppc_fast_label "$QEMU_FAST_BIN")"
  else
    case "$POMPPC_FAST_WHY" in
      *instrumenté*) noop "binaire rapide en cours d'entraînement ($POMPPC_FAST_WHY)" ;;
      *) ko "binaire rapide écarté : $POMPPC_FAST_WHY — QEMU_FAST=1 ./scripts/build_qemu_qfb.sh" ;;
    esac
  fi
else
  noop "binaire rapide absent ($QEMU_FAST_BIN : QEMU_FAST=1 ./scripts/build_qemu_qfb.sh)"
fi
if [ "$(uname -s):$(uname -m)" = Linux:x86_64 ] && [ -d "${QEMU_SRC:-$HOME/src/qemu}" ]; then
  if tools/tcg/pgo-train.sh --dry-run >/dev/null 2>&1; then ok "pgo-train.sh --dry-run"
  else ko "pgo-train.sh --dry-run (tools/tcg/pgo-train.sh --dry-run)"; fi
fi

echo
echo "=== 4 bis. flottant rapide : test différentiel hôte (softfloat) ==="
# tests/fastfp-diff.c compare, pour des millions d'opérandes, le MODE EXACT et
# le MODE RAPIDE de l'objet softfloat que le binaire embarque réellement. Il se
# lie à fpu_softfloat.c.o de l'arbre QEMU : sans cet arbre (ou sans le patch),
# il n'y a rien à tester, et c'est « ignoré », pas un échec.
FFP_SRC="${QEMU_SRC:-$(dirname "$(dirname "$QEMU_BIN")")}"
FFP_OBJ=""; FFP_REL=""
# QEMU 11 compile softfloat dans libcommon ; les anciennes séries le
# rangeaient dans la bibliothèque de cible. Ne pas prendre l'objet d'un test.
for FFP_REL in libcommon.a.p/fpu_softfloat.c.o libqemu-ppc-softmmu.a.p/fpu_softfloat.c.o; do
  if [ -f "$FFP_SRC/build/$FFP_REL" ]; then
    FFP_OBJ="$FFP_SRC/build/$FFP_REL"; break
  fi
done
if ! grep -qs "no_hardfloat" "$FFP_SRC/include/fpu/softfloat-types.h"; then
  noop "arbre QEMU sans le patch fastfp ($FFP_SRC)"
elif [ ! -f "$FFP_OBJ" ] || [ ! -f "$FFP_SRC/build/compile_commands.json" ]; then
  noop "objet softfloat non construit ($FFP_OBJ)"
elif ! command -v cc >/dev/null 2>&1 || ! command -v pkg-config >/dev/null 2>&1; then
  noop "pas de compilateur C ou de pkg-config"
else
  # Les -I/-D de l'objet softfloat, repris tels quels : les en-têtes de QEMU ne
  # se compilent qu'avec eux, et la disposition de float_status doit être LA
  # MÊME des deux côtés du lien.
  FFP_FLAGS="$(python3 - "$FFP_SRC/build/compile_commands.json" "$FFP_REL" <<'PY'
import json, shlex, sys
for e in json.load(open(sys.argv[1])):
    if e['output'].endswith(sys.argv[2]):
        t = shlex.split(e['command']); out = []; i = 0
        while i < len(t):
            if t[i].startswith(('-I', '-iquote', '-isystem', '-D', '-include')):
                out.append(t[i])
                if t[i] in ('-iquote', '-isystem', '-include', '-I', '-D'):
                    i += 1; out.append(t[i])
            i += 1
        print(' '.join(shlex.quote(x) for x in out)); break
PY
)"
  FFP_BIN="${TMPDIR:-/tmp}/fastfp-diff.$$"
  # Compilé DEPUIS le répertoire de build : plusieurs -I/-iquote de QEMU sont
  # relatifs (« -I. », « -I.. », « -iquote . »), et ailleurs ils ne désignent
  # plus rien — le lien passe quand même, mais les en-têtes ne se trouvent pas.
  if [ -z "$FFP_FLAGS" ]; then
    noop "fpu_softfloat.c.o absent de compile_commands.json"
  elif ( cd "$FFP_SRC/build" &&
         eval cc -O2 -Wall -fno-strict-aliasing "$FFP_FLAGS" \
              "$ROOT/tests/fastfp-diff.c" \
              "$FFP_OBJ" -lm "$(pkg-config --libs glib-2.0)" -o "$FFP_BIN" ) 2>/dev/null; then
    if FFP_OUT="$("$FFP_BIN" 60000 2>&1)"; then
      ok "fastfp-diff — $(echo "$FFP_OUT" | sed -n 's/^ *\([0-9]* cas comparés.*\)$/\1/p')"
    else
      ko "fastfp-diff : $(echo "$FFP_OUT" | grep '✘' | head -1)"
    fi
  else
    ko "tests/fastfp-diff.c ne compile pas contre $FFP_SRC"
  fi
  rm -f "$FFP_BIN"
fi

echo
echo "=== 5. le kext et le device partagent le même contrat de registres ==="
# qfb_regs.h (invité) doit refléter hw/display/qfb-pci.c (hôte) au bit près :
# une divergence donne un écran corrompu très difficile à diagnostiquer.
python3 - <<'PY' && ok "registres qfb alignés" || ko "registres qfb DÉSALIGNÉS"
import re, sys
host = open('patches/qfb/qfb-pci.c').read()
guest = open('kext/POMPPCQFB/qfb_regs.h').read()
def regs(txt):
    return {m.group(1): int(m.group(2), 16)
            for m in re.finditer(r'#define\s+(QFB_(?:VERSION|MODE_\w+|PAL_\w+|LUT_\w+|IRQ|IRQ_MASK|CUSTOM_\w+))\s+0x([0-9A-Fa-f]+)', txt)}
h, g = regs(host), regs(guest)
common = set(h) & set(g)
bad = [k for k in sorted(common) if h[k] != g[k]]
if not common:
    print("   aucun registre commun trouvé — parsing cassé"); sys.exit(1)
for k in bad:
    print("   %-20s hôte=0x%02x  invité=0x%02x" % (k, h[k], g[k]))
print("   %d registres comparés" % len(common))
sys.exit(1 if bad else 0)
PY

# Les offsets ne sont que la moitié du contrat. La GÉOMÉTRIE — taille de VRAM,
# résolution maximale, et surtout le PAS DE LIGNE — est l'autre moitié, et
# c'est la seule dont un désaccord donne le fameux « bureau strié » : le kext
# calcule rowBytes avec sa macro, le device parcourt la VRAM avec sa fonction,
# et un octet d'écart décale chaque ligne. Côté hôte c'est une fonction C,
# côté invité une macro : on ne peut pas les comparer texte à texte, on les
# compile toutes les deux et on les évalue sur des largeurs représentatives
# (dont les impaires et les non multiples de 4, où l'arrondi se joue).
python3 - <<'PY' && ok "géométrie qfb alignée (VRAM, max, pas de ligne)" || ko "géométrie qfb DÉSALIGNÉE"
import os, re, shutil, subprocess, sys, tempfile

host = open('patches/qfb/qfb-pci.c').read()
guest = open('kext/POMPPCQFB/qfb_regs.h').read()
bad = 0

# --- constantes : mêmes valeurs, écritures différentes (32 * MiB vs 32UL*1024UL*1024UL)
ENV = {'MiB': 1 << 20, 'KiB': 1 << 10, 'GiB': 1 << 30}
def const(txt, name):
    m = re.search(r'#define\s+%s\s+([^\n]+)' % name, txt)
    if not m:
        return None
    e = m.group(1).split('/*')[0].split('//')[0].strip()
    e = re.sub(r'\b(\d+)[uUlL]+', r'\1', e)          # 32UL -> 32
    try:
        return int(eval(e, {'__builtins__': {}}, ENV))
    except Exception:
        return None

for name in ('QFB_VRAM_SIZE', 'QFB_MAX_WIDTH', 'QFB_MAX_HEIGHT'):
    h, g = const(host, name), const(guest, name)
    if h is None or g is None:
        print("   %-16s hôte=%s invité=%s — introuvable ou non évaluable"
              % (name, h, g)); bad += 1
    elif h != g:
        print("   %-16s hôte=%d  invité=%d" % (name, h, g)); bad += 1

# --- pas de ligne : fonction (hôte) contre macro (invité)
fn = re.search(r'^static uint32_t qfb_calculate_stride\(.*?^\}', host, re.S | re.M)
mac = re.search(r'^#define\s+QFB_STRIDE\([^)]*\)[^\n]*$', guest, re.M)
if not fn or not mac:
    print("   qfb_calculate_stride / QFB_STRIDE introuvable — parsing cassé")
    sys.exit(1)
cc = os.environ.get('CC') or shutil.which('cc')
if not cc:
    print("   (pas de compilateur C : pas de ligne non comparé)")
    sys.exit(1 if bad else 0)
src = """#include <stdio.h>
#include <stdint.h>
@HOST@
@GUEST@
int main(void) {
    static const unsigned W[] = {1, 3, 7, 13, 17, 21, 33, 100, 512, 640, 800,
                                 1023, 1024, 1152, 1280, 1281, 1366, 1440,
                                 1600, 1920, 3840};
    static const unsigned D[] = {8, 16, 24, 32};
    unsigned i, j, bad = 0;
    for (i = 0; i < sizeof(W) / sizeof(W[0]); i++)
        for (j = 0; j < sizeof(D) / sizeof(D[0]); j++) {
            unsigned long long h = qfb_calculate_stride(W[i], D[j]);
            unsigned long long g = QFB_STRIDE(W[i], D[j]);
            if (h != g) {
                printf("   stride %ux%u bpp : hote=%llu invite=%llu\\n",
                       W[i], D[j], h, g);
                bad++;
            }
        }
    printf("   %u largeurs x %u profondeurs comparees\\n",
           (unsigned)(sizeof(W) / sizeof(W[0])), (unsigned)(sizeof(D) / sizeof(D[0])));
    return bad ? 1 : 0;
}
""".replace('@HOST@', fn.group(0)).replace('@GUEST@', mac.group(0))
sys.stdout.flush()          # le binaire écrit sur le même stdout : garder l'ordre
d = tempfile.mkdtemp()
try:
    c, b = os.path.join(d, 's.c'), os.path.join(d, 's')
    open(c, 'w').write(src)
    if subprocess.call([cc, '-O1', '-o', b, c],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL):
        print("   les deux définitions du pas de ligne ne compilent pas ensemble")
        bad += 1
    elif subprocess.call([b]):
        bad += 1
finally:
    shutil.rmtree(d, ignore_errors=True)
sys.exit(1 if bad else 0)
PY

echo
echo "=== 5 bis. contrat qgpu : une seule source de vérité, copiée à l'identique ==="
if python3 scripts/qgpu_contract.py --check; then ok "documentation du contrat qgpu"
else ko "documentation du contrat qgpu périmée"; fi
# Le protocole du GPU paravirtuel n'est PAS relu par regex : le même fichier
# est copié tel quel côté hôte et côté invité, et doit le rester au bit près.
# v19 (chantier A1) : le kext ne reçoit que l'ABI de transport (qgpu_abi.h) ;
# la sémantique (qgpu_proto.h) reste dans patches/qgpu/, partagée par le
# device, ses tests et le plugin, qui la copient à la construction.
if cmp -s patches/qgpu/qgpu_abi.h kext/POMPPCGPU/qgpu_abi.h; then
  ok "qgpu_abi.h identique hôte/kext"
else
  ko "qgpu_abi.h DIVERGE entre patches/qgpu/ et kext/POMPPCGPU/ (cp l'un sur l'autre)"
fi
# Le kext ne doit connaître AUCUN symbole de la sémantique : ni opcode, ni
# limite d'objets, ni plage d'identifiants, ni version du protocole. C'est la
# preuve mécanique que changer qgpu_proto.h ne demande pas de reconstruire le
# kext (le 23/09/2026, un kext d'un autre en-tête a coûté deux plantages).
if [ -e kext/POMPPCGPU/qgpu_proto.h ]; then
  ko "kext/POMPPCGPU/qgpu_proto.h existe : le kext ne doit voir que qgpu_abi.h"
else
  ok "le kext n'a pas de copie de qgpu_proto.h"
fi
# (Les commentaires ont le droit d'en parler : on les retire avant de chercher.)
# Exception nommée (29/10, Quartz Extreme P2-P3) : le kext écrit lui-même
# SURF_PRESENT et TEX_PRESENT, avec ses copies figées de ces opcodes, de leur
# longueur et de QGPU_CMD_HDR (POMPPCGPU.cpp, en tête). Elles sont admises,
# mais chaque valeur copiée doit rester égale à celle de qgpu_proto.h.
LEAK=$(python3 - <<'PY'
import re, sys
strip = lambda t: re.sub(r'/\*.*?\*/', '', t, flags=re.S)
sym = re.compile(r'QGPU_(OP|SK|MAX|CLIENT|CLASS|PROTO|LEN|FMT|VF)_\w*|QGPU_CMD_HDR|qgpu_proto\.h')
QE = {'QGPU_OP_SURF_PRESENT', 'QGPU_OP_TEX_PRESENT', 'QGPU_LEN_SURF_PRESENT', 'QGPU_CMD_HDR'}
proto = dict(re.findall(r'^#define\s+(QGPU_\w+)\s+(\S+)', strip(open('patches/qgpu/qgpu_proto.h').read()), re.M))
for f in ('kext/POMPPCGPU/POMPPCGPU.cpp', 'kext/POMPPCGPU/POMPPCGPU.h', 'kext/POMPPCGPU/qgpu_abi.h'):
    for line in strip(open(f).read()).splitlines():
        line = line.split('//')[0]
        bad = [m.group(0) for m in sym.finditer(line) if m.group(0) not in QE]
        if bad:
            print("%s : %s" % (f, line.strip()[:70])); sys.exit(0)
        d = re.match(r'\s*#define\s+(QGPU_\w+)\s+(\S+)', line)
        if d and d.group(1) in QE and d.group(1) != 'QGPU_CMD_HDR' and proto.get(d.group(1)) != d.group(2):
            print("%s : copie %s = %s, qgpu_proto.h dit %s" % (f, d.group(1), d.group(2), proto.get(d.group(1)))); sys.exit(0)
PY
)
if [ -z "$LEAK" ]; then
  ok "le kext ne nomme aucun symbole de qgpu_proto.h (hors commentaires et copies QE vérifiées)"
else
  ko "le kext nomme la sémantique : $LEAK"
fi

echo "=== 5 ter. cœur qgpu + backends, en natif sur l'hôte ==="
# Compile et exécute tests/qgpu_core_test.c : même flux que qgpu_smoke.py et
# que le programme invité, sans QEMU. Le backend GL est testé s'il démarre ici.
if command -v cc >/dev/null 2>&1; then
  QGPU_BIN="${TMPDIR:-/tmp}/qgpu_core_test.$$"
  case "$(uname -s)" in
    Darwin) QGPU_LIBS=(-framework OpenGL) ;;
    *)      QGPU_LIBS=(); pkg-config --exists egl gl 2>/dev/null && read -r -a QGPU_LIBS <<< "$(pkg-config --libs egl gl)"
            # même plateforme EGL que run_tiger.sh : sous la session Wayland d'Ubuntu 26.04,
            # l'EGL par défaut est llvmpipe, qui mesure l'atténuation des points sur |z| et
            # fait échouer « atténuation c·d² » (14/10/2026, comme tex14 du job gpu)
            export EGL_PLATFORM="${EGL_PLATFORM-device}" ;;
  esac
  if cc -std=gnu11 -O1 -pthread -I patches/qgpu tests/qgpu_core_test.c \
        patches/qgpu/qgpu-core.c patches/qgpu/qgpu-soft.c patches/qgpu/qgpu-gl.c \
        ${QGPU_LIBS[@]+"${QGPU_LIBS[@]}"} -lm -o "$QGPU_BIN" 2>/dev/null; then
    # v21 : les permutations GLSL de DarkPlaces (Nexuiz), si ses sources sont
    # là (non versionnées : .run/jeux/Nexuiz/sources/), compilées et liées par
    # l'hôte.
    DP_ZIP="${QGPU_DP_ZIP:-$ROOT/.run/jeux/Nexuiz/sources/enginesource20091001.zip}"
    DP_DIR=""
    if [ -f "$DP_ZIP" ]; then
      DP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/qgpu-dp.XXXXXX")"
      python3 tests/dp_glsl_extract.py "$DP_ZIP" "$DP_DIR" >/dev/null 2>&1 || DP_DIR=""
    fi
    if QGPU_TEST_DP="$DP_DIR" "$QGPU_BIN" >/dev/null 2>&1; then
      ok "qgpu_core_test (soft + gl si dispo${DP_DIR:+, permutations GLSL de DarkPlaces})"
    else ko "qgpu_core_test ($(QGPU_TEST_DP="$DP_DIR" "$QGPU_BIN" 2>&1 | grep FAIL | head -1))"; fi
    [ -n "$DP_DIR" ] && rm -rf "$DP_DIR"
  else
    ko "qgpu_core_test ne compile pas"
  fi
  rm -f "$QGPU_BIN"
  # STPATCH : helper réellement utilisé dans le plugin contre le décodeur
  # STATE_BLOCK, puis stpatch_try extrait du plugin avec reserve réentrant.
  STP_LOG="${TMPDIR:-/tmp}/pomppc_stpatch_test.$$.log"
  if python3 tests/pomppc_stpatch_integration_test.py > "$STP_LOG" 2>&1; then
    ok "STPATCH (oracle STATE_BLOCK, réserve réentrante et 5 mutants)"
  else
    ko "STPATCH ($(tail -1 "$STP_LOG"))"
  fi
  rm -f "$STP_LOG"
  WS_SCISSOR_LOG="${TMPDIR:-/tmp}/pomppc_ws_scissor_test.$$.log"
  if python3 tests/pomppc_ws_scissor_test.py > "$WS_SCISSOR_LOG" 2>&1; then
    ok "WS SCISSOR (region, bloc/snapshot, oracle reel et 5 mutants)"
  else
    ko "WS SCISSOR ($(tail -1 "$WS_SCISSOR_LOG"))"
  fi
  rm -f "$WS_SCISSOR_LOG"
  QP_LOG="${TMPDIR:-/tmp}/qemupid_test.$$.log"
  if python3 tests/qemupid_test.py > "$QP_LOG" 2>&1; then
    ok "PID de QEMU (shell parent citant le disque ecarte, profil controle)"
  else
    ko "PID de QEMU ($(tail -1 "$QP_LOG"))"
  fi
  rm -f "$QP_LOG"
  TB_LOG="${TMPDIR:-/tmp}/pomppc_texblank_test.$$.log"
  if python3 tests/pomppc_texblank_test.py > "$TB_LOG" 2>&1; then
    ok "TEXBLANK (vraie branche plugin, oracle texels et 3 mutants)"
  else
    ko "TEXBLANK ($(tail -1 "$TB_LOG"))"
  fi
  rm -f "$TB_LOG"
  # v21 : conditions du préprocesseur GLSL faites par le plugin (Tiger se
  # trompe sur les #if imbriqués) — guest/gldriver/pomppc_glslpp.h.
  PP_BIN="${TMPDIR:-/tmp}/glsl_pp_test.$$"
  if cc -std=gnu11 -O1 -I guest/gldriver tests/glsl_pp_test.c -o "$PP_BIN" 2>/dev/null; then
    if "$PP_BIN" >/dev/null 2>&1; then ok "glsl_pp_test (préprocesseur GLSL du plugin)"
    else ko "glsl_pp_test ($("$PP_BIN" 2>&1 | grep FAIL | head -1))"; fi
  else
    ko "glsl_pp_test ne compile pas"
  fi
  rm -f "$PP_BIN"
  # Règles de rastérisation des deux BACKENDS (tests/qgpu_backend_test.c, écrit
  # le 22/09) : mêmes drapeaux que qgpu_core_test. La garde -f reste : un test
  # absent ne doit ni rougir ni faire croire qu'il est passé.
  if [ -f tests/qgpu_backend_test.c ]; then
    QGPU_BE_BIN="${TMPDIR:-/tmp}/qgpu_backend_test.$$"
    if cc -std=gnu11 -O1 -pthread -I patches/qgpu tests/qgpu_backend_test.c \
          patches/qgpu/qgpu-core.c patches/qgpu/qgpu-soft.c patches/qgpu/qgpu-gl.c \
          ${QGPU_LIBS[@]+"${QGPU_LIBS[@]}"} -lm -o "$QGPU_BE_BIN" 2>/dev/null; then
      if "$QGPU_BE_BIN" >/dev/null 2>&1; then ok "qgpu_backend_test"
      else ko "qgpu_backend_test ($("$QGPU_BE_BIN" 2>&1 | grep -i 'fail\|✘' | head -1))"; fi
    else
      ko "qgpu_backend_test ne compile pas"
    fi
    rm -f "$QGPU_BE_BIN"
  fi
else
  noop "pas de compilateur C"
fi

echo
echo "=== 5 quater. plugin OpenGL : sources générées à jour ==="
# gld_tramp.s est produit par tools/gld/gen_tramp.py et livré tel quel à
# l'invité (qui n'a pas Python) : il ne doit jamais diverger du générateur.
if python3 tools/gld/gen_tramp.py | cmp -s - guest/gldriver/gld_tramp.s; then
  ok "gld_tramp.s = sortie de gen_tramp.py"
else
  ko "gld_tramp.s périmé (python3 tools/gld/gen_tramp.py > guest/gldriver/gld_tramp.s)"
fi
# La liste des points d'entrée de pomppc_gld.h (X-macro) doit suivre le même
# ordre que le générateur : c'est l'ordre de la table de GLEngine.
if python3 - <<'PY'
import re, subprocess, sys
gen = subprocess.check_output(["python3", "tools/gld/gen_tramp.py", "--names"]).decode().split()
hdr = re.findall(r"X\((\w+)\)", open("guest/gldriver/pomppc_gld.h").read().split("enum")[0])
sys.exit(0 if gen == hdr else 1)
PY
then ok "GLD_LIST alignée sur le générateur"; else ko "GLD_LIST de pomppc_gld.h désalignée"; fi

echo
if python3 tests/pbuffer_registry_test.py; then ok "registre pbuffer : durée de vie et quotas"
else ko "registre pbuffer : durée de vie et quotas"; fi

echo "=== 5 quinquies. démarrage de POMPPC.app ==="
if [ "$(uname -s)" = Darwin ]; then
  if ./tests/app_wizard_test.sh >/dev/null 2>&1; then ok "démarrage de POMPPC.app"
  else ko "démarrage de POMPPC.app ($(./tests/app_wizard_test.sh 2>&1 | grep -m1 ÉCHEC))"; fi
else noop "démarrage de POMPPC.app (macOS seulement)"; fi

echo "=== 6. device QFB de bout en bout (Open Firmware, sans invité) ==="
if [ "$SLOW" = 1 ]; then
  if python3 tests/qfb_smoke.py; then ok "qfb_smoke.py"; else ko "qfb_smoke.py"; fi
else
  noop "qfb_smoke.py (--slow pour l'exécuter, ~30 s)"
fi

echo
echo "=== 6 bis. device qgpu de bout en bout (Open Firmware, sans invité) ==="
if [ "$SLOW" = 1 ]; then
  if python3 tests/qgpu_smoke.py; then ok "qgpu_smoke.py"; else ko "qgpu_smoke.py"; fi
else
  noop "qgpu_smoke.py (--slow pour l'exécuter, ~3 min)"
fi

echo
echo "=== 7. pont D-Bus de bout en bout ==="
if [ "$SLOW" = 1 ]; then
  if [ -x frontend/build/bridge_probe ]; then
    if frontend/build/bridge_probe "$ROOT/run_tiger.sh" 40 >/dev/null 2>&1; then
      ok "bridge_probe"; else ko "bridge_probe"; fi
  else
    noop "bridge_probe non construit (cmake -S frontend -B frontend/build && cmake --build frontend/build)"
  fi
else
  noop "bridge_probe (--slow pour l'exécuter, ~40 s)"
fi

echo
echo "──────────────────────────────────────────"
printf "  %d OK, %d échec(s), %d ignoré(s)\n" "$pass" "$fail" "$skip"
exit $(( fail > 0 ? 1 : 0 ))
