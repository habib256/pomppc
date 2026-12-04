# QEMU 11.1.4 : passage de la base (04/12/2026)

Le 04/12/2026, sur le PC Linux x86-64, la base QEMU de POMPPC passe de **v11.1.2** à **v11.1.4**
(`POMPPC_QEMU_VERSION=11.1.4` dans `config.env`, que lit `scripts/build_qemu_qfb.sh`). Deux
publications correctives de la même branche stable, 252 commits amont (`git rev-list --count
v11.1.2..v11.1.4`). L'ancien arbre est gardé sur le PC dans `~/src/qemu-1112` (témoin) ;
`~/src/qemu` est en 11.1.4.

**Prouvé sur le PC seulement.** Ni le M4, ni la CI (AppImage, paquet Windows), ni le binaire
rapide n'ont encore tourné sur 11.1.4 (§4).

## 1. Ce qui a changé dans la série

- **`tcg/0048-tcg-tier2`** : seul patch dont des hunks étaient refusés. Ses deux hunks de
  `target/ppc/translate.c` (test de `CF_NO_GOTO_PTR` dans `tb->flags` au lieu de
  `tb_cflags()`, dans `gen_lookup_and_goto_ptr` et `ppc_tr_tb_stop`) sont **retirés** : l'amont
  a corrigé le même défaut indépendamment (§2, `26935e83be`). Ce défaut avait été trouvé par le
  vérificateur du second niveau (`docs/plan-traducteur-rapide.md` §9.2).
- **Onze patches** n'ont que des numéros de ligne recalés, corps des hunks identiques à l'octet :
  `tcg/0008`, `0011`, `0012`, `0014`, `0022`, `0026`, `0043`, `0046`, `0052`, `0064`,
  `usbhid/0002`.
- Les autres fichiers de `patches/` ne changent pas. Le patch SMP (`--fuzz=0`) passe tel quel :
  [D] `hw/intc/openpic.c`, `hw/misc/macio/gpio.c` et `hw/ppc/mac_newworld.c` sont identiques
  entre v11.1.2 et v11.1.4.
- **L'empreinte de la série change** (`pomppc_serie_hash`, `docs/binaire-rapide-x86.md` §5) :
  un profil PGO ou un `build-fast/` pris sur l'ancienne série est écarté par le lanceur.

## 2. Correctifs amont qui concernent POMPPC

[D] QEMU, commits de la branche stable, messages lus @ v11.1.4. La colonne « POMPPC » dit
seulement quelle partie de notre série ou de notre configuration touche le même code ; aucun de
ces défauts n'a été observé chez nous.

| Commit | Dans | Objet | POMPPC |
|---|---|---|---|
| `66463e0734` | v11.1.4 | accel/tcg: Do not flush and retry in place in tb_gen_code. Tampon de code plein en contexte série : la retraduction sur place laissait `cpu_exec_loop` chaîner un `last_tb` libéré, d'où un plantage à l'invalidation ; le vidage repasse par `cpu_loop_exit`, avec le nettoyage de `cpu_loop_exit` et `cpu_exec_longjmp_cleanup` | `accel/tcg/translate-all.c` et la boucle d'exécution sont touchés par plusieurs patches `tcg/` (chaînage, cache de sauts, `0048`) ; c'est aussi le chemin du défaut [F] du §3 |
| `3edfef095f` | v11.1.3 | tcg/optimize: Do not derive s_mask from rotated s_mask. Après une rotation par constante, le masque de signe déduit était faux et un `sextract` suivant pouvait être supprimé à tort | le G4 émulé passe par `tcg_optimize` ; [D] `target/ppc/translate.c` @ v11.1.4 : `gen_rlwimi`, `gen_rlwinm` et `gen_rlwnm` émettent des rotations 32 bits (`tcg_gen_rotli_i32`, `tcg_gen_rotl_i32`) dans certains cas |
| `26935e83be` | v11.1.4 | target/ppc: Test CF_NO_GOTO_PTR in cflags, not in TB flags (Philippe Mathieu-Daudé / Richard Henderson, 17/11/2026, Reported-by Matt Turner, cherry-pick de `da70db241d`) | remplace nos deux hunks de `tcg/0048` (§1) |
| `64c20eeb99` | v11.1.3 | hw/display/vga: fix OOB writes after external surface resize. `vga_draw_blank` et `vga_draw_graphic` se fiaient à une géométrie en cache contre une surface remplacée par un autre rendu | `qgpu-pci` présente sur le framebuffer VGA de `mac99` (`SURF_PRESENT`, `scanout=auto`) |
| `e118248d9c` | v11.1.3 | hw/usb/hcd-ohci: Fail iso packets sent to non-iso endpoints and vice-versa. Un descripteur dont le bit F ne correspond pas au point de sortie pouvait atteindre une assertion | contrôleur OHCI de `mac99`, que touche `usbhid/0002` |

## 3. Défaut relevé à la lecture, non corrigé

[F] Limité à `x-tier2-verify` (éteint par défaut). Dans la boucle de rejeu de `t2_verify`
(`accel/tcg/cpu-exec.c`, `tcg/0048`), `tb_gen_code` est appelé avec `t2_vrun == 0` alors que les
registres sont à l'état du rejeu. Si le tampon de code est plein, `cpu_loop_exit` passe par
`cpu_exec_longjmp_cleanup`, qui ne restaure l'état réel que si `t2_vrun` est non nul : le vCPU
repartirait sur l'état d'un rejeu partiel. Non reproduit. Piste : `t2_vrun = 2` autour de
l'appel. Tranché par : une reproduction en VM avec un tampon de code petit sous
`x-tier2-verify`. Aussi noté dans `docs/plan-traducteur-rapide.md` §9.2.

## 4. Preuves et ce qui reste

Fait le 04/12/2026 sur le PC, binaire de **référence** 11.1.4 (`~/src/qemu/build/`) :

- [A] construction de la référence, capacités sondées par `build_qemu_qfb.sh` ;
- [A] `tests/run-all.sh` sans `--slow` : **350 OK, 0 échec, 14 ignorés** ;
- [A] matrice avec preuves d'image : mb, zen, ut, d3 en fenêtre et mb, ut, d3, cmr en plein
  écran, **8/8 vertes** (`bench/tcg/ab/rec1114-ref-0412`, `bench/tcg/ab/rec1114-ref-pe-0412`).

Fait le même jour, binaire **rapide** 11.1.4 (`~/src/qemu/build-fast/`, sha256 `f5c3a86275f65fd9…`) :

- [A] profil PGO réentraîné sur la nouvelle série (`tools/tcg/pgo-train.sh --plein-ecran ""` : mb,
  zen, ut, d3 en fenêtre, une partie, 1 255 `.gcda`, série `09b3f0c17ae6516c`). Aucune faute du
  binaire instrumenté, aucune MCE (`rasdaemon`) pendant l'entraînement ;
- [A] `tests/run-all.sh` : **357 OK, 0 échec, 7 ignorés** ;
- [A] matrice avec preuves d'image sur la VM quotidienne : **8/8 vertes** (mb, d3, ut en fenêtre
  et plein écran, zen en fenêtre, cmr en plein écran ; `bench/matrice/20261204-1732`) ;
- [A] **A/B entrelacé de vitesse**, rapide 11.1.2 (`~/src/qemu-1112/build-fast`, profil du 31/10)
  contre rapide 11.1.4, hôte au repos, trois parties par bras
  (`bench/tcg/ab/v1114-rapide-0412`, `v1114-rapide-cmr-0412`, `v1114-rapide-mb2-0412`) :

  | jeu | 11.1.2 (ms/image, médiane) | 11.1.4 | écart |
  |---|---:|---:|---:|
  | d3-fen | 80,76 | 79,09 | −2,1 % |
  | ut-fen | 40,57 | 39,94 | −1,5 % |
  | zen-fen | 4,55 | 4,50 | −1,1 % |
  | cmr-pe | 80,23 | 79,16 | −1,3 % |
  | mb-fen (six parties) | 8,15 | 8,42 | +3,3 % |

  **Aucun écart prouvé** : tous sous 3 % sauf mb, dont les plages se confondent (7,91-8,82
  contre 7,81-8,99, dispersion de 9 à 14 % dans un même bras). [F] mb reste à surveiller ; ce
  qui le trancherait : douze parties par bras, ou un profil `perf` des deux binaires sur mb.
  L'A/B compare deux binaires **et** deux profils PGO : il ne sépare pas la version du profil.

Reste à prouver :

- **endurance** sur 11.1.4 : non faite ;
- **M4** : rien n'est construit ni prouvé sur arm64 en 11.1.4 (§5) ;
- **CI et paquets** : aucune AppImage (`docs/publier-linux.md`), aucun paquet Windows
  (`docs/publier-windows.md`), aucun paquet macOS construit sur 11.1.4 ;
- le défaut [F] du §3.

## 5. Sur l'autre hôte (M4)

Marche à suivre, **jamais encore exécutée** sur le M4 :

1. `git pull` (le dépôt porte `POMPPC_QEMU_VERSION=11.1.4` et la série rafraîchie).
2. Arrêter tout QEMU qui utilise `~/src/qemu/build` (VM quotidienne) ; ne jamais supprimer
   `.run/tiger.lock`.
3. **Écarter l'ancien arbre.** Avec `~/src/qemu` encore en 11.1.2, `scripts/build_qemu_qfb.sh`
   compare `~/src/qemu/VERSION` au tag visé et **refuse** (code 1) :
   `⚠ …/qemu est QEMU 11.1.2, la série de patches vise 11.1.4.`, en proposant
   `QEMU_SRC=<autre dossier>` ou `QEMU_TAG=`. Ne **pas** forcer par `QEMU_TAG=v11.1.2` : ce serait
   reconstruire l'ancienne version avec la nouvelle série. Comme sur le PC, renommer l'arbre en
   témoin : `mv ~/src/qemu ~/src/qemu-1112` (ses diffs non commités éventuels partent avec lui).
   Une remise en place par `git checkout` dans l'arbre existant n'a pas été éprouvée : ne pas
   compter dessus.
4. Reconstruire : sans `.git` dans `~/src/qemu`, le script fait
   `git clone --depth 1 --branch v11.1.4 https://gitlab.com/qemu-project/qemu.git ~/src/qemu`,
   pose la série, construit `build/` et sonde chaque capacité. Sur macOS, avec un Python qui a
   `tomli` et `distlib` : `PYTHON=<venv>/bin/python3 ./scripts/build_qemu_qfb.sh` (le M4 a
   `~/src/qemu-venv`, `docs/etat-des-hotes.md` §3).
5. `./tests/run-all.sh`, puis la **parité** (`docs/parite-m4-2510.md`) : les patches arm64 et
   les preuves de la série sur le M4 doivent tenir au même niveau qu'avant.
6. **Matrice** (`tools/matrice/matrice.py`, `docs/matrice-jeux.md`) en fenêtre et en plein
   écran, avec preuves d'image, contre les références du M4 ; puis A/B de vitesse au repos et
   endurance, comme sur le PC.
7. Consigner le résultat dans `docs/etat-des-hotes.md` §3 et dans cette page (§4).
