# Le binaire rapide du PC (`build-fast/`, 06/10/2026)

PC Linux x86-64 seulement. macOS (le M4) n'est pas concerné : rien n'y change.

**État au 01/11/2026** (§7) : `build-fast/` en production est construit le 31/10 à 16 h 04 avec
le profil PGO du 31/10 (`--cible ppc32mt`, mb zen ut d3 en fenêtre), `-O3 -march=native`
(`skylake`), LTO. Le profil réentraîné avec cmr le 01/11 n'est **pas** en production (binaire
gardé dans `~/src/qemu/build-fast-pgo0111cmr/`) ; `pgo-fast/` contient de nouveau le profil du
31/10 depuis la permutation de 12 h 50 (piège du §7). **Depuis la fusion de `tcg/0064`
(`a0e028e`, 01/11), l'empreinte de la série n'est plus celle de `build-fast/`
(`5ad32b79ece3943b`) : le lanceur l'écarte (§5) tant que `build/` et `build-fast/` ne sont pas
reconstruits** (`etat-des-hotes.md` §2).

**04/12/2026 : la base passe à QEMU 11.1.4** (`docs/qemu-11.1.4.md`), la série est rafraîchie,
donc son empreinte change encore. `build-fast/` est reconstruit le même jour à 15 h 52 avec un profil réentraîné (mb, zen, ut, d3
en fenêtre, série `09b3f0c17ae6516c`) : c'est le binaire quotidien du PC. A/B contre le rapide
11.1.2 sans écart prouvé (`docs/qemu-11.1.4.md` §4) ; l'ancien arbre, son `build-fast/` et ses
profils sont gardés dans `~/src/qemu-1112`.

## 1. Pourquoi

La compilation de QEMU est le plus gros levier mesuré sur le PC, sans une ligne de code de
l'émulateur (`docs/vitesse-doom3-x86.md` §5.5, §9, §11) : `-O3 -march=native`, sans les
durcissements de QEMU, LTO et PGO font passer DOOM 3 de ~150 à **115 ms/image (−23 %)**, et les
trois autres jeux de la matrice gagnent 18-19 %, images justes. (01/11 : ces −23 % cumulent la
compilation **et** `x-jit-rel32`, `x-vmx-inline` + `x-vfp-native` et un lot du plugin ; la
compilation seule en vaut ~13 % (`vitesse-doom3-x86.md` §9), et l'A/B à défauts égaux du 06/10
donne au binaire rapide **−9,3 %** sur DOOM 3 (§6).) Jusqu'ici ce binaire restait une
« variante » (`QEMU_OPT`) dans un arbre séparé (`~/src/qemu-d3tcg/build-pgo3`), que le lanceur
ne prenait que par `QEMU_BIN=…`. Il devient le binaire quotidien du PC :

| dossier | compilation | rôle |
|---|---|---|
| `~/src/qemu/build/` | `-O2`, durcissements de QEMU, x86-64 générique | **binaire de référence** : A/B, preuves, bancs, paquet publié |
| `~/src/qemu/build-fast/` | `-O3 -march=native`, sans durcissements, LTO, PGO | **binaire rapide** : ce que `run_tiger.sh` lance au quotidien |

Les deux viennent du même arbre et de la même série de patches, posée une seule fois. La
justesse ne dépend pas des options (ni `-ffast-math` ni rien qui touche au flottant ; les
épreuves de `docs/vitesse-doom3-x86.md` §7 ont tourné sur les deux).

## 2. Construire

    QEMU_FAST=1 ./scripts/build_qemu_qfb.sh      # (ou --fast) build/ PUIS build-fast/
    QEMU_FAST=only ./scripts/build_qemu_qfb.sh   # build-fast/ seulement

`build-fast/` est construit en `QEMU_OPT=native,nohard,lto[,pgo]` (`-Doptimization=3` : un `-O3`
dans les `CFLAGS` serait écrasé par le `-O2` de meson), avec le profil PGO s'il existe :

- **profil** : `PGO_DIR`, par défaut `~/src/qemu/pgo-fast/` (stable, hors du dossier de build ;
  `pomppc-profil.txt` y dit d'où il vient). Absent ⇒ construction **sans PGO, avec un
  avertissement** (−8 % au lieu de −13 % en `-O2` le 03/10,
  `vitesse-doom3-x86.md` §5.5) ; `QEMU_FAST_PGO=use` l'exige,
  `=non` s'en passe ;
- les `.gcda` portent le chemin de l'objet (`#home#…#qemu#build-fast#…`) : un profil d'un autre
  arbre ou d'un autre dossier serait ignoré en silence, le script refuse et renvoie à
  `tools/tcg/pgo-train.sh --importer` ;
- `-Wno-error=coverage-mismatch -fprofile-partial-training` : un profil pris sur des sources un
  peu différentes sert aux fichiers inchangés, les autres sont compilés sans profil ;
- **une seule édition de liens à la fois** (`-Dbackend_max_links=1`, `LTO_JOBS=6` processus
  `ltrans`), et refus si une autre liaison LTO tourne déjà sur la machine (`lto1` ;
  `QEMU_FAST_FORCE=1` pour passer outre).

Le contrôle de capacités (`scripts/caps.sh`) est fait sur `build-fast/` comme sur `build/` :
`bench/build-capabilities-build-fast.txt`, et un **relevé à côté du binaire**,
`build-fast/pomppc-build.txt` (variante, profil, processeur, `-march` résolu, empreinte de la
série de patches, `complet=oui|non`), que lit le lanceur. Les firmwares sont trouvés comme pour
`build/` : chaque dossier de build meson a son `qemu-bundle/`.

**Piège mémoire** (gel du PC le 03/10) : deux liaisons LTO+PGO simultanées, 16 `ltrans`
chacune, ont saturé 40 Go de RAM et le swap. Le script ne lie plus qu'un binaire à la fois, mais
construire sous plafond reste prudent — le noyau tue alors la construction au lieu de geler la
machine :

    systemd-run --user --scope -p MemoryMax=20G -p MemorySwapMax=1G \
        nice -n 10 env QEMU_FAST=1 ./scripts/build_qemu_qfb.sh

(`tools/tcg/pgo-train.sh` le fait tout seul.)

## 3. Ce que lance `run_tiger.sh`

Sur Linux x86-64 (`scripts/qemu_fast.sh`, appelé avant tout sondage) :

1. `QEMU_BIN=…` explicite prime toujours (« binaire imposé (QEMU_BIN) ») ;
2. `QEMU_FAST=0` : binaire de référence, sans rien sonder ;
3. sinon `QEMU_FAST_BIN` (`config.env`, défaut `~/src/qemu/build-fast/qemu-system-ppc`, et son
   `…64` dès SMP ≥ 2, sauf avec `PPC32MT=1` où `qemu-system-ppc` reste lancé) est pris s'il passe **tous** ces contrôles : relevé présent et
   `complet=oui` ; pas l'instrumenté (`pgo-gen`) ; construit sur **ce** processeur (un binaire
   `-march=native` meurt sur SIGILL ailleurs) ; même empreinte de série que les `patches/` du
   dépôt (sinon la référence a été reconstruite sans lui) ; QEMU `POMPPC_QEMU_VERSION` ;
   Screamer, `qgpu-pci` et `-smp N` (MTTCG de `tcg/0050` avec `PPC32MT=1`) sondés sur le
   binaire qui sera lancé ;
4. écarté ⇒ avertissement et binaire de référence ; avec `QEMU_FAST=1`, refus net.

La bannière dit lequel : `▶ Tiger (QEMU <version>, binaire rapide (PGO, -O3, -march=native)) : …`
(ou `binaire rapide (-O3, -march=native, LTO, sans PGO)`, `binaire de référence`, `binaire
imposé (QEMU_BIN)`), suivie de `binaire : <chemin>`.

Restent sur la référence : tous les autres scripts qui lisent `config.env` (bancs, preuves,
`run_os9.sh`, `tests/run-all.sh` §4), et **chaque bras de `tools/tcg/matab.sh`**, qui part avec
`QEMU_FAST=0` : un bras `"ref:"` est la référence, un bras rapide se demande explicitement
(`"fast:QEMU_BIN=~/src/qemu/build-fast/qemu-system-ppc"` ou `"fast:QEMU_FAST=1"`). Un paquet
publié (`bin/` à la racine) garde ses binaires : `scripts/package_release_linux.sh` empaquette
toujours `build/` et refuse un `build/` compilé en natif ou avec un profil.

## 4. Entraîner le profil

    tools/tcg/pgo-train.sh --dry-run    # montre les commandes, ne lance rien
    tools/tcg/pgo-train.sh              # gen, jouer, use

1. **gen** : profil précédent archivé (`pgo-fast.<date>`), `build-fast/` instrumenté
   (`QEMU_FAST=only QEMU_FAST_PGO=gen` : `-fprofile-generate`, `-fprofile-update=prefer-atomic`
   pour MTTCG), puis profil vidé (le contrôle de capacités a lancé l'instrumenté) ;
2. **jouer** : charge MIXTE sur la VM quotidienne, par `tools/tcg/matab.sh` (bras
   `train:QEMU_BIN=<build-fast>`, matrice sans vidage) : Marble Blast, Zenerchi, UT2004 et DOOM 3
   en fenêtre (`--jeux`, `--mode`, `--parties N`). Les `.gcda` s'écrivent quand QEMU quitte :
   matab éteint l'invité proprement. Contrôle : au moins 500 `.gcda` (le 03/10 : 1 356 pour 25 min
   de DOOM 3 seul, la scène jamais atteinte, l'instrumenté étant lent : sans importance pour le
   profil). Hôte au repos : le script refuse cette étape si une autre construction tourne
   (`--force`) ;
3. **use** : `build-fast/` reconstruit avec le profil (`QEMU_FAST_PGO=use`).

Les constructions tournent en `nice -n 10` sous `systemd-run --user --scope -p MemoryMax=20G
-p MemorySwapMax=1G` (`PGO_MEM`), journaux et durée/mémoire max (`/usr/bin/time -v`) dans
`bench/vitesse/pgo-fast/<date>/`.

**Profil d'un arbre voisin** (§5.5 de `docs/vitesse-doom3-x86.md` : réentraîner n'avait rien
apporté de mesurable sur la copie TCG, −0,5 %) :

    tools/tcg/pgo-train.sh --importer ~/src/qemu-d3tcg/pgo-data3   # renomme les .gcda
    tools/tcg/pgo-train.sh --etapes use                            # reconstruit avec

(`--de <préfixe>` si la devinette du dossier de build d'origine se trompe.)

**Quand réentraîner** : à chaque changement notable de la série (nouveau patch du traducteur,
de `target/ppc`, de `tcg/` ou des devices chauds), et au plus tard quand la construction
prévient « profil pris sur une autre série de patches ». Un profil vieilli ne casse rien : les
fichiers changés sont compilés sans profil, le gain s'effrite.

## 5. Après un changement de la série

    QEMU_FAST=1 ./scripts/build_qemu_qfb.sh   # référence puis rapide, avec l'ancien profil

Sans cette reconstruction, le lanceur écarte `build-fast/` (« autre série de patches ») et
retombe sur la référence : jamais un binaire rapide en retard sur la série en silence.

Ce que couvre l'empreinte (`pomppc_serie_hash`, `scripts/qemu_fast.sh`) : le contenu entier,
commentaires compris, des fichiers de `patches/` que `scripts/build_qemu_qfb.sh` nomme par
`"$ROOT"/patches/…` ou `"$ROOT/patches/…"`. N'y entrent pas : `build_qemu_qfb.sh` lui-même (ses
commentaires, mais aussi ce qu'il insère sans patch et ses options de `configure`),
`scripts/caps.sh`, `config.env`, l'OpenBIOS (`.elf`) et les fichiers de `patches/` qu'il ne nomme
pas (`tcg/0060-0063`, `diag/`, `essais/`…). Un changement de `build_qemu_qfb.sh` qui modifie le
binaire sans toucher à un patch nommé ne déclasse donc pas `build-fast/` : le reconstruire à la
main.

## 6. Mesures

**Validation de la mécanique (06/10, arbre voisin `~/src/qemu-opt`, sans toucher à
`~/src/qemu`)** : profil `~/src/qemu-d3tcg/pgo-data3` importé (`--importer`, 1 418 `.gcda`
renommés `#qemu-d3tcg#build-pgo3#` → `#qemu-opt#build-fast#`), série 0021-0028 posée sur l'arbre
par le script, puis `QEMU_SRC=~/src/qemu-opt tools/tcg/pgo-train.sh --etapes use` : **15 min 18 s**
(hôte chargé par deux autres constructions), **1,75 Gio de mémoire max** pour toute la
construction (cgroup, plafond 20 Gio), 1 212 avertissements `-Wcoverage-mismatch` (fichiers
changés depuis le profil, compilés sans lui) et l'avertissement « autre série ». Capacités
toutes présentes (`x-lmw-vector`, `x-jc-word` compris, backend GL), `-M none` démarre, relevé
`complet=oui`, `march=skylake`, et `pomppc_pick_qemu 2` choisit ce binaire en 0,25 s
(« binaire rapide (PGO, -O3, -march=native) »).

**Phase 2, 06/10 (hôte au repos, `~/src/qemu`)** : premier entraînement réel par
`tools/tcg/pgo-train.sh` sur la configuration retenue le jour même (nouveaux défauts de Linux
x86-64 : côté mémoire, `x-jit-rel32`, `x-fp-native-cmp`, `x-vfp-native-cmp`, `x-lmw-vector`,
`x-jc-word`, que portait la bannière du bras d'entraînement). Journaux :
`bench/vitesse/pgo-fast/20261006-1911/`, partie `bench/tcg/ab/pgo-train-20261006-1911`.

| étape | durée | mémoire max (cgroup) | détail |
|---|---|---|---|
| gen | 8 min 04 s | 1 811 Mio | instrumenté complet, profil remis à zéro |
| jouer | 35 min | — | mb, zen, d3, ut en fenêtre sur l'instrumenté (40,2 / 13,2 / 156,1 / 157,5 ms/image), les quatre scènes atteintes ; **1 356 `.gcda`** |
| use | 7 min 46 s | 1 649 Mio | 3 avertissements `-Wcoverage-mismatch` seulement (profil pris sur la série même) |

Relevé `build-fast/pomppc-build.txt` : `variante=native,nohard,lto,pgo`, `complet=oui`,
`march=skylake`, `serie=c9e8afe33871fc49` (celle du dépôt), `pomppc=9e67226` ; profil
`pgo-fast/pomppc-profil.txt` du 06/10 19:55. Capacités (`bench/build-capabilities-build-fast.txt`)
identiques à celles de la référence, 0031-0035 comprises.

**Piège du 07/10 : le binaire rapide écarté sans avoir changé.** L'empreinte `serie` couvrait
tout `patches/` (sauf `essais/` et l'OpenBIOS). L'ajout des pendants arm64 `tcg/0037-0039`
(hors du build) et d'une ligne de `patches/README.md` l'a changée (`3237de0bcd20a983`), et le
lanceur est retombé en silence sur la référence (« construit sur une autre série de patches »,
vu par `tests/run-all.sh`) ; la nuit d'endurance du 07/10 a donc tourné sur `build/`. Depuis,
`pomppc_serie_hash` ne couvre que les fichiers de `patches/` que `scripts/build_qemu_qfb.sh`
nomme (`"$ROOT"/patches/…`) : `753fa973f5eb57ba`, identique sur `9e67226` et sur le dépôt du
07/10. Le relevé du binaire garde l'ancienne valeur tant qu'il n'est pas reconstruit
(`QEMU_FAST=1 ./scripts/build_qemu_qfb.sh`, profil `pgo-fast/` réutilisé) : jusque-là le
lanceur l'écarte encore, et le dit dans sa bannière.

**Même piège le 01/11** : un **commentaire** retouché dans `patches/qgpu/qgpu_proto.h` (fichier
nommé par `build_qemu_qfb.sh`, donc haché, commentaires compris) a fait refuser le binaire
rapide ; l'A/B PRESENTQ lancé ensuite a perdu toutes ses parties (« pas de ssh »). Règle : ne
toucher **aucun** fichier de `patches/` nommé par le constructeur, même un commentaire, tant
que le binaire rapide n'est pas reconstruit ; avant une campagne, vérifier que la bannière de
`run_tiger.sh` annonce bien le binaire rapide (`etat-des-hotes.md` §2, 01/11).

**Reconstruction du 07/10 au matin** (`QEMU_FAST=1`, sous `systemd-run … MemoryMax=20G`,
`build/` 07:00, `build-fast/` 07:03, anciens binaires en `*.avant-0707`) : relevé
`serie=3d7534b0f2217d54`, `pomppc=4c3ce1f`, `complet=oui`, `march=skylake` — et non
`753fa973…` : entre ce calcul et le dépôt du 07/10, `patches/qgpu/qgpu-gl.c` a changé
(`vpimm`, combineurs ATI par NV combine4), et c'est bien un patch appliqué. Le dépôt donne la
même empreinte, le lanceur reprend le binaire rapide (« binaire rapide (PGO, -O3,
-march=native) ») ; avertissement attendu « profil pris sur une autre série »
(`c9e8afe33871fc49`, profil du 06/10, bon). Capacités `bench/build-capabilities*.txt`
identiques à celles du 06/10 ; `tests/run-all.sh` 240 OK, 0 échec, 5 ignorés.


**Vérification du lanceur** (06/10, après la reconstruction) : `POMPPC_FRONTEND=native
./run_tiger.sh` sans `QEMU_BIN` ni `QEMU_FAST` prend `build-fast/qemu-system-ppc64` (« binaire
rapide (PGO, -O3, -march=native) »), avec les nouveaux défauts de Linux x86-64 dans la bannière.

**A/B contre la référence, hôte au repos** (06/10 au soir, `docs/vitesse-doom3-x86.md` §13.5,
`bench/tcg/ab/x86-fast`) : DOOM 3 `d3-fen`, 3 parties par bras, mêmes défauts : référence
122,9 ms/image (121,8..124,6), **binaire rapide 111,5 (108,9..112,9), −9,3 %**. Matrice finale
avec vidage (`vitesse-doom3-x86.md` §13.6, `x86-final`) : Marble Blast 14,9, Zenerchi 5,9,
UT2004 48,7, DOOM 3 111,9, images justes.

## Reconstruction sous Ubuntu 26.04 (14/10/2026)

Après la mise à niveau (GCC 15.2, Python 3.14, en-têtes `-dev` réinstallés : glib, gtk3, sdl2,
pulse, epoxy, gbm, slirp, jpeg, udev, zstd, numa, sndio ; `fdt` par le sous-projet `dtc`) :
`build/` reconstruit (`bench/build-qemu-pc-20261014.log`, capacités toutes vues), `build-fast/`
par `tools/tcg/pgo-train.sh` (profil neuf, 1348 `.gcda`, `use` en 11 min, 2 Gio au plus ;
`serie=e6c1110c795eedcd`, `march=skylake`). `tests/run-all.sh` : **245 OK, 0 échec**. Le backend
gl n'est sur la RTX qu'avec `EGL_PLATFORM=device` (`run_tiger.sh`, `devloop.py`, `matrice.py`,
`run-all.sh`) : sous la session Wayland, l'EGL par défaut est llvmpipe.

Matrice avec vidage sur le nouveau `build-fast/` (`bench/tcg/ab/x86-gcc15-mat`) : **images
justes**, toutes sous leur plancher — Marble Blast 16,8, Zenerchi 6,6, UT2004 53,2, DOOM 3 127,4
ms/image (rouge seulement pour la référence non validée). **Vitesse non concluante** : prise
sous une charge de 3 à 4 (constructions emscripten/`node` d'autres projets en continu) ; l'A/B
DOOM 3 `x86-gcc15-ab` a été arrêté par la barrière après 2 h sans repos. À refaire hôte au
repos avant de comparer aux 111,9 ms/image du 06/10.

## 7. État au 01/11/2026 : profils successifs, ce qui est en production

Le binaire quotidien lance `qemu-system-ppc` en SMP 2 (MTTCG sur la cible 32 bits,
`docs/ppc32-mttcg.md`), d'où `--cible ppc32mt` à l'entraînement depuis le 23/10. Relevés lus
le 01/11 (`pomppc-build.txt`, `pomppc-profil.txt`) :

| dossier | profil | rôle |
|---|---|---|
| `~/src/qemu/build-fast/` | profil du 31/10 02 h 35 (mb, zen, ut, d3 en fenêtre), construit le 31/10 16 h 04, `serie=5ad32b79ece3943b` | **production** |
| `~/src/qemu/pgo-fast/` | **ce même profil du 31/10** (remis à sa place le 01/11 à 12 h 50) | celui qu'une reconstruction prend |
| `~/src/qemu/build-fast-pgo0111cmr/` | profil du 01/11 08 h 09 (`--plein-ecran cmr` en plus) | gardé pour un A/B cmr au repos (`docs/vitesse-doom3-x86.md` §25) |
| `~/src/qemu/pgo-fast-pgo0111cmr/` | le profil du 01/11 avec cmr | `PGO_DIR=~/src/qemu/pgo-fast-pgo0111cmr` pour le reconstruire |

**Depuis le 04/11** : `build-fast/` a le même profil du 31/10, reconstruit sur la série `86a3c4b90be804f8` (sha256 `aa043403de5f28e5`).
Le profil sans cmr du 04/11, neutre, est dans `build-fast-pgo0411diag/` et `pgo-fast-pgo0411diag/` (`vitesse-doom3-x86.md` §26).
`build-fast-pgo0111cmr/` est périmé : son binaire précède la série courante.

**Piège évité le 01/11** : `pgo-train.sh` archive le profil précédent en `pgo-fast.<date>` et
laisse le nouveau dans `pgo-fast/` ; après le réentraînement avec cmr, non retenu, une
reconstruction (`QEMU_FAST=1 ./scripts/build_qemu_qfb.sh`, `pgo-train.sh --etapes use`) aurait
pris le profil cmr. Les deux dossiers ont été permutés : `pgo-fast/` = production. Règle : quand
un réentraînement n'est pas retenu, permuter les dossiers aussitôt. Le binaire du 28/10
(`build-fast-pgo2810/`, cité au §23 de `vitesse-doom3-x86.md`) n'existe plus.

`tools/tcg/pgo-train.sh` joue depuis le 01/11 cmr en plein écran après les quatre jeux en
fenêtre (`--plein-ecran ""` pour s'en passer) ; le binaire instrumenté n'atteint pas la course
en 901 s (`vitesse-doom3-x86.md` §25).
