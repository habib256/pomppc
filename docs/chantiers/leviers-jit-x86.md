# Les leviers génériques restants du JIT x86 (PC)

> Fiche de chantier ; index et priorités : [`TODO.md`](../../TODO.md).

Actif sur le PC ; attend le retour sur cet hôte.

- [ ] **[TCG — PC] Les leviers génériques restants du JIT x86** (attendent le retour sur le PC) (`docs/tcg-g4.md` §44-§47) :
  1. **PGO entraîné avec cmr** : réentraîné sans la course le 04/11, neutre (`vitesse-doom3-x86.md` §26), profil du 31/10 gardé.
     **Reste bloqué** : le binaire instrumenté plante sur cmr, dans `tlb_hit_page_mask_anyprot` (`fiabilite.md`), avant la course.
     À ne reprendre que si ce plantage est compris, et seulement pour voir la course : le gain espéré est faible.
  2. **`tcg/0063` `x-dbat-lite`** : témoin cmr sous `TLBPVERIFY=16 RETVERIFY=1` **sans** 0063,
     pour savoir si la panique de délai de verrou du 01/11 vient des vérificateurs ; puis
     rejouer l'A/B en fenêtre à 3 parties (2 parties : d3 −3 %, mb −2,2 %, ut +3,7 %).
  3. **Recherche de blocs** (mb 10 %, zen 14 %, cmr 6 %) : `tcg/0060` x8 (effacement exact, 256
     cases) gagne mb −8,7 % et ut −1,9 % mais **cmr +4,2 %** en course, seule perte propre à
     cmr qui reste inexpliquée. À instruire : compter ce que coûte le parcours exact sous les
     ~2 000 écritures de BAT par seconde de cmr (32 pages chacune), puis essayer **x8 +
     `tcg/0063`** (plus de vidage du cache de sauts sur un DBAT) ; l'un sans l'autre a été
     mesuré, pas les deux.
  4. **Base de temps** : `helper_load_tbu/tbl` 14 % du vCPU sur ut, 3 % sur zen. La boucle
     `0x33f3c-0x33fec` est identifiée le 02/11 **sur le M4** dans `delay_idle`, attente
     active SMP de xnu-792.24.17 (noyau MD5 `def99c6e…`, `docs/re/ut-attente-m4.md`).
     **Vérifier l'empreinte et les octets du noyau sur le PC** avant d'y transférer ce
     résultat (ancien profil : 11,7 % du vCPU d'ut). Instruire alors un sommeil hôte
     respectant les réveils (ut occupe 1,9 cœur sur le PC), puis juger `mftb` en ligne :
     accélérer cette boucle n'est pas en soi un gain utile au jeu (−2,4 % mesuré pour
     helper lent → rapide).
  **Fermeture de chaque levier :** preuve, A/B des cinq jeux, allumé ou archivé avec le chiffre.

## Liste du PC, reprise de `etat-des-hotes.md` §2 (01/11)

Les points 2 et 6 relèvent de [`alleger-plugin.md`](alleger-plugin.md), le point 7 de [`metrologie.md`](metrologie.md).

1. PGO avec cmr : réentraîné le 01/11 (7 h-8 h 20) ; A/B neuf contre ancien neutre en fenêtre,
   cmr +6 % sur 2 parties (une polluée par mes dépouillements de profils, charge 3,1 ; une
   quittée `exit 138`) : **ancien binaire remis** (`build-fast`), nouveau dans
   `~/src/qemu/build-fast-pgo0111cmr/`. À refaire : A/B cmr 3 parties au repos strict avant de
   trancher (`vitesse-doom3-x86.md` §25). Le binaire instrumenté n'atteint pas la course en
   901 s : allonger `delai_scene` pour l'entraînement, ou entraîner cmr sur le binaire -O2.
2. Plugin sur cmr, suite de PACKBITS : profil de la course refait avec packbits
   (`xprof-0111-cmr-pb`, plugin-allegement §8) : plugin 28,2 % du vCPU, coût étalé
   (`geom_draw_client` 3,7 %, `geom_draw_native`, `send_state`, `prog_sync`, `__stub_getrealaddr`
   1-1,5 % chacun). Piste : `texture_unit_ok` ; qualifier d'abord les adresses de
   `__stub_getrealaddr` avant d'en déduire un coût d'appels par pointeur (relevé M4 du 01/11,
   `docs/re/plugin-symboles-tiger.md`).
3. `tcg/0063` : témoin sous `TLBPVERIFY=16 RETVERIFY=1` **sans** 0063 sur cmr. La panique de
   délai de verrou vient-elle des vérificateurs ? A/B en fenêtre mitigé (d3 −3,0 %, mb −2,2 %,
   ut +3,7 %, 2 parties) : à rejouer à 3 parties si le témoin innocente 0063.
4. x8 (0060) : la seule perte propre à cmr qui reste ; à instruire après le point 1.
5. Base de temps en ligne (`mftb` sans helper), gain modeste attendu.
6. Avis borné pour les surfaces non simples (TODO, chantier plugin) : ramener mb-fen sous
   fenêtre posée au niveau d'avant.
7. Les « sans traduction » de `x-ret-verify` en fin de session (`tcg-g4.md` §44) : peut-être
   parents de la rafale « sans PTE » de `tcg/0061` (§45, non reproduite).

## Campagne du 04/12 : x8 (`tcg/0060`) + `x-dbat-lite` (`tcg/0063`), QEMU 11.1.4 (PC)

État au 05/12/2026, 2 h 00 : **éteint, non nommé** (panique de l'invité sous vérificateurs avec les leviers, voir « Suite de la nuit » plus bas ; à 22 h 30 le 04/12 : candidat). Ni `tcg/0060` ni `tcg/0063` ne sont nommés dans
`build_qemu_qfb.sh` (empreinte inchangée).

Binaire : `~/src/qemu-lev/build` (11.1.4 + série + `tcg/0060`-`0063`, -O2, leviers éteints par défaut,
350 tests OK). Quatre bras : `ref` (aucun levier), `x8` (`x-jc-clear-exact=on,x-jc-page-bits=8`), `lite`
(`x-dbat-lite=on`), `x8lite` (les deux). Trois parties par bras, entrelacées, hôte au repos
(`chargehote.py attendre` avant chaque partie), sans vidage.

**Vitesse** [A] (mesure sur l'hôte, `bench/tcg/ab/lev-0412-ab/bilan.txt` et `lev-0412-ab-cmr/bilan.txt` ;
médiane en ms/image, écart au bras `ref`) :

| Jeu | ref | x8 | lite | x8lite | Plages ref / x8lite |
|---|---|---|---|---|---|
| mb-fen | 9,56 | 9,21 (−3,6 %) | 8,78 (−8,1 %) | 8,71 (**−8,8 %**) | 9,34..9,59 / 8,71..8,76 : disjointes |
| zen-fen | 4,91 | 4,82 (−1,8 %) | 4,86 (−1,0 %) | 4,69 (**−4,5 %**) | 4,86..4,92 / 4,66..4,74 : disjointes |
| d3-fen | 84,2 | 83,3 (−1,1 %) | 84,7 (+0,5 %) | 83,0 (−1,4 %) | confondues (dispersion de ref 6,3 %) |
| ut-fen | 42,4 | 40,8 (−3,8 %) | 44,0 (+3,6 %) | 42,6 (+0,5 %) | confondues (dispersion 7 à 10 %) |
| cmr-pe | 85,1 | 85,9 (+0,9 %) | 82,3 (−3,3 %) | 77,9 (−8,5 %) | 81,96..85,26 / 77,45..80,44 : **voir la réserve** |

Ce qui est prouvé : les deux leviers ensemble gagnent sur mb et zen. Ce qui ne l'est pas : d3 et ut (aucun
écart ne sort de la dispersion ; `lite` seul sur ut redonne le +3,6 % du 01/11, sans plus de preuve), et cmr.

**Réserve sur cmr** [F]. Les bras n'ont pas suivi le même parcours avant la course (`frames.csv` de chaque partie) :

| Bras | Course atteinte | Image de la fenêtre | Pauses de chargement |
|---|---|---|---|
| `lite`, `x8lite` (6 parties sur 6) | 176 s | 23 600-24 700 | 65 s, 130 s |
| `ref`, `x8` (6 parties sur 6) | 329 à 470 s | 36 800-51 700 | rafale de 85 à 102 s, puis deux chargements (175-320 s et 283-424 s) |
| binaire rapide 11.1.4 (`v1114-rapide-cmr-0412`) | 176 s | 23 700-25 700 | 66 s, 130 s |
| référence -O2 de `~/src/qemu` (`rec1114-ref-pe-0412`, 1 partie) | ~210 s | 26 900 | 66 s, 168-175 s |

La fenêtre retenue remplit le critère « en course » (`SOMMETS_COURSE`) dans tous les bras, mais sans
`x-dbat-lite` le binaire de `~/src/qemu-lev` passe par un chargement de plus (touche perdue et relance, ou
course relancée : non regardé). Les bras ne mesurent donc pas forcément la même course, et le témoin de
`qemu-lev` ne se comporte pas comme la référence de `~/src/qemu`. Tranché par : un `ref` et un `x8lite` rejoués
avec `MATAB_VIDAGE=1` et `MATRICE_CMR_CAPTURES` (preuve d'image), et surtout l'A/B rapide contre rapide.

**Vérificateurs** (`TLBPVERIFY=16 RETVERIFY=1`, les deux leviers allumés sauf mention) :

| Session | `x-ret-verify` | `x-tlb-precise-verify` |
|---|---|---|
| mb, zen en fenêtre (`lev-0412-verif`) | 0 divergence | 7,8 G accès retraduits, **0 divergence** |
| cmr, **témoin sans levier** (`lev-0412-verif-cmr/v0-1`) | 0 divergence | 20,6 G accès, **2 831 « sans PTE »** (1 860 + 971), 0 « autre page » |
| cmr, leviers (`lev-0412-verif-cmr/v-1`) | 0 divergence | 18,4 G accès, **13 551 « sans PTE »** (8 568 + 4 983), 0 « autre page » |

[F] Les signalements « sans PTE » sont ceux de `tcg-g4.md` §45 (pages d'identité du noyau `0x2b7000`-`0x2e9000`,
`idx 1`, `sr 0x60000000`, entrée du TLB = ea, plus de traduction). Le témoin en a aussi : ils ne viennent pas des
leviers, et ils touchent donc `x-tlb-precise`, allumé par défaut. Le rapport de 4,8 entre les deux sessions ne
prouve rien (une session chacune). **Aucune des deux n'a atteint la course en 903 s** : la course n'a jamais été
vue sous vérificateurs. Tranché par : une trace ordonnée des écritures de PTE et des invalidations sur les deux
vCPU autour d'une rafale (même piste que `tcg-zone-froide-arm64.md`).

Panique de délai de verrou du 01/11 (point 2 de la fiche) : **non reproduite**, ni dans le témoin ni avec les
leviers ; l'invité n'a pas de `/Library/Logs/panic.log`. Cela n'innocente pas `tcg/0063` : une session par bras.

**Reste avant de trancher** (règle de fermeture : preuve, cinq jeux, aucun en perte) :

1. cmr : même parcours dans les deux bras, avec preuve d'image (réserve ci-dessus).
2. Vérificateurs avec leviers sur ut et d3 (seuls mb et zen sont joués), et cmr jusqu'à la course
   (`MATRICE_DELAI_SCENE` allongé), témoin compris.
3. ut et d3 sur 6 parties : 3 ne séparent rien avec 6 à 10 % de dispersion.
4. A/B **rapide contre rapide** : construire le rapide dans `~/src/qemu-lev` (PGO), sans nommer les patches
   dans `build_qemu_qfb.sh` tant que la preuve n'est pas faite (l'empreinte changerait, la quotidienne perdrait
   `build-fast`).
5. Comprendre ou borner les « sans PTE » de cmr : ils sont déjà là sans les leviers.

### Suite de la nuit du 04 au 05/12 (fin à 1 h 55) : les quatre contrôles

| Contrôle | Campagne | Résultat |
|---|---|---|
| Vérificateurs avec leviers, ut et d3 en fenêtre | `lev-0412-verif2` | `x-ret-verify` 0 divergence ; `x-tlb-precise-verify` 40,9 G accès retraduits, **0 divergence** |
| cmr avec preuve d'image et captures des menus (1 partie par bras) | `lev-0412-cmr-image`, `lev-0412-cap/` | les deux **verts**, image juste ; même parcours cette fois (`ref` : une relance d'Entrée, course à 239 s ; `x8lite` : 198 s) ; ref 85,7, x8lite 86,7 (**+1,1 %**, une partie : rien de prouvé) |
| cmr sous vérificateurs, délai de scène 2 700 s, **témoin** | `lev-0412-verif-cmr2/v0-1` | 53,2 G accès, **0 divergence**, pas de panique ; course non atteinte en 2 700 s (image 31 991) |
| cmr sous vérificateurs, **leviers** | `lev-0412-verif-cmr2/v-1` | **panique du noyau invité après 9 min** (image 3 956) ; 1 317 « sans PTE » (1 051 + 266) avant elle |
| ut et d3 sur 6 parties, `ref` contre `x8lite` | `lev-0412-ab2` | d3 83,5 → 82,3 (−1,45 %), ut 40,9 → 40,3 (−1,44 %) ; plages confondues : pas de perte, pas de gain prouvé |

**La panique** [A] (`lev-0412-verif-cmr2/v-1/cmr-pe/gel/kpanic.txt`) : CPU 0, « attempt to interlock mutex
(0x01536ED8) failed on mutex lock », pile `_mlckPatch_isync+0x180` ← `_mach_msg_overwrite_trap+0xd8` ; CPU 1 dans
`_thread_invoke`. C'est la même famille que la panique du 01/11 (délai de verrou, `tcg-g4.md` §47), qui tournait
aussi avec `tcg/0063` sous les mêmes vérificateurs.

Le compte, sur cmr sous `TLBPVERIFY=16 RETVERIFY=1` : **avec `x-dbat-lite`, 2 paniques sur 3 sessions** (01/11,
05/12 ; pas le 04/12 en 903 s) ; **sans, 0 sur 2** (903 s le 04/12, 2 700 s le 05/12). Sans vérificateur, aucune
panique en 12 parties cmr avec `x-dbat-lite` (6 le 04/12, 3 le 01/11, 3 avec x8) ni dans les jeux en fenêtre.

[F] Ce n'est pas une preuve que `tcg/0063` est fautif : trois sessions contre deux, et le 05/12 le bras à
leviers porte aussi x8. Mais la question du point 2 de la fiche a sa réponse provisoire : le témoin sous
vérificateurs ne panique pas, donc les vérificateurs seuls n'expliquent pas la panique. Tranché par : cmr sous
vérificateurs avec `x-dbat-lite` **seul** puis x8 **seul**, trois sessions chacun, et la lecture du verrou
`0x01536ED8` (qui le tient, CPU 1 dans `_thread_invoke`) dans une autopsie avec les deux piles.

**Décision.** Les deux leviers restent **éteints et non nommés**. Le gain prouvé (mb −8,8 %, zen −4,5 %) ne
couvre pas un soupçon de panique du noyau, et le gain de cmr du premier A/B venait du parcours, pas de la
course : sur le même parcours, +1,1 %. `~/src/qemu-lev` est gardé pour la suite. Les points 1 à 3 de « Reste
avant de trancher » sont faits ; il reste le départage ci-dessus, puis seulement l'A/B rapide contre rapide.

Sous-produit : les « sans PTE » de cmr ne sont pas systématiques dans le témoin (2 831 le 04/12, 0 le 05/12 en
trois fois plus d'accès). Ils restent [F].

### Départage du 05/12 (6 h 47 - 9 h 46) : `x-dbat-lite` seul contre x8 seul, cmr sous vérificateurs

`bench/tcg/ab/lev-0512-depart` : trois sessions par bras, entrelacées, `TLBPVERIFY=16 RETVERIFY=1`, délai de
scène 1 500 s, binaire `~/src/qemu-lev/build`. [A] (mesures sur l'hôte.)

| Session | Fin | `x-ret-verify` | `x-tlb-precise-verify` |
|---|---|---|---|
| lite-1 | course atteinte à 1 263 s (552 ms/image sous vérificateurs) | **6 « sans traduction »**, `pc` du noyau `0x305fc`, `0x40424`, `0x604e0`, `0x61000`, `0x6b1f0`, `0xa0ea0` | 2 097 « sans PTE » |
| lite-2 | **le jeu plante** à 5 min (`exit 138`, erreur de bus, `dar 0x40c`, hors du plugin) | 0 | 10 « sans PTE » |
| lite-3 | course non atteinte en 1 513 s | **1 « sans traduction »**, `pc 0xb4174` | 4 134 « sans PTE » |
| x8-1 | course non atteinte en 1 502 s | 0 | 0 |
| x8-2 | course non atteinte en 1 504 s | 0 | 0 |
| x8-3 | course non atteinte en 1 507 s | **1 « sans traduction »**, `pc 0x144be8` | 2 358 « sans PTE » |

Aucune panique du noyau en six sessions, aucune divergence d'une autre classe (0 « autre page », 0 bloc
différent). Dans lite-1, les « sans traduction » suivent immédiatement une rafale de « sans PTE » sur des pages
du noyau (`0x32000`-`0x3a000`).

**Lecture.**
- Le départage **ne sépare pas les leviers** : les anomalies sont dans les deux bras (3 sessions sur 3 pour
  `x-dbat-lite`, 1 sur 3 pour x8), et les « sans PTE » existent aussi sans levier (témoin du 04/12). La panique
  ne s'est pas reproduite avec un levier seul : elle n'a été vue qu'avec `x-dbat-lite` (01/11) et avec les deux
  (05/12).
- Les « sans traduction » à `pc` du noyau, en jeu, sont des **anomalies à instruire** selon la règle de
  `tcg-g4.md` §35 (seuls OpenBIOS et BootX au démarrage sont excusés). Le phénomène commun : des pages
  d'identité du noyau gardées par le TLB (et des blocs par le cache de sauts) alors qu'elles n'ont plus de
  PTE. [F] Deux lectures possibles, non départagées : xnu évince la PTE de la table de hachage sans `tlbie`
  (le TLB d'un vrai 7400 la garderait aussi, tout est correct), ou une invalidation manque à `x-tlb-precise`
  (défaut du réglage par défaut, pas des leviers). Tranché par : la trace ordonnée des écritures de PTE et des
  `tlbie` sur les deux vCPU autour d'une rafale (`essais/0031-retv-diag.patch`, `POMPPC_RV_WATCH`).

**Décision (05/12, 9 h 50).** `tcg/0060` (x8) et `tcg/0063` (`x-dbat-lite`) restent **éteints et non nommés**.
Aucun n'est innocenté, aucun n'est condamné ; le prochain pas n'est plus un A/B mais l'instruction des « sans
PTE » de cmr, qui concerne d'abord `x-tlb-precise`, allumé par défaut.

### Les « sans PTE » de cmr instruits (05/12, 11 h 30 - 14 h 20) : pas un défaut de `x-tlb-precise`

Instruction par trace ordonnée (agent Opus), binaire instrumenté `~/src/qemu-pte/build` (copie de `~/src/qemu`
11.1.4 + série, -O2, trace derrière `POMPPC_PTE_TRACE=1`, diff dans `bench/tcg/ab/pte-0512/instrumentation.diff`).
cmr plein écran sous `TLBPVERIFY=16 RETVERIFY=1`, **sans levier** : `bench/tcg/ab/pte-0512/s1` (6 205 « sans
PTE »), `s2` (65 862, une seule rafale), `s3` (0).

**Verdict : lecture (a).** Aucune invalidation n'est manquée ; c'est xnu qui efface des PTE sans `tlbie`
immédiat, et le vérificateur juge trop tôt.

- [A] (trace, `pte-0512/extrait-trace.txt`, page de texte du noyau `0x34f000`) : l'entrée du TLB est remplie
  depuis une PTE (`0x80000000 0x0034f113`, VSID 0) ; à la divergence, le mot 0 de la PTE est à zéro et le mot 1
  intact ; entre le remplissage et la divergence, **aucun** `tlbie` de la classe de la page, aucun retrait de
  classe, aucun vidage, sur aucun vCPU. Les 800 divergences détaillées de s1 ont cette forme.
- [A] La rafale se termine par 64 `tlbie` consécutifs (`nip 0x9d840`) ; `x-tlb-precise` retire alors toutes
  les classes, et les 278 entrées suivies en s2 sont toutes résolues à ce moment. Les compteurs ne bougent
  plus ensuite.
- [C] (désassemblage de `mach_kernel` 10.4.11, `_hw_rem_map`, chemin bloc `0x9d6c0`-`0x9d870`) : la
  suppression d'un mapping bloc avance par tranches de 128 pages ; pour chaque page, xnu met à zéro le mot 0
  de tous les emplacements « autogen » du PTEG, sans `tlbie` ; seule la dernière tranche fait `hwsync`, 64
  `tlbie`, `tlbsync`. Les PTE d'identité du noyau qui partagent un PTEG avec le bloc sont donc effacées en
  passant, et leur TLB n'est vidé qu'au balayage final.
- [E] Un vrai 7400 garde lui aussi l'entrée jusqu'au balayage (rien ne l'oblige à la retirer avant). Tranché
  par : *PowerPC Programming Environments* ch. 7, non relu ici. La traduction gardée est l'identité, celle
  qu'une faute recréerait.
- Déduit, non observé : le lien « collision de PTEG » (le `stw` qui efface n'a pas été vu directement, les
  PTEG n'ont pas été recalculés) ; l'appelant de `hw_rem_map` (des blocs de 4 096 pages vers `0x81000000`,
  sans doute l'ouverture PCI du GPU).

**Conséquences.**
- `x-tlb-precise` (allumé par défaut) n'est pas en cause : pas de correctif.
- Le vérificateur est à affiner (proposition, non faite) : marquer l'origine de chaque entrée (BAT ou PTE) ;
  une entrée remplie depuis une PTE et sans traduction se compte à part (« PTE retirée, `tlbie` pas encore
  reçu »), une entrée de BAT sans traduction et tout « autre page » restent des divergences (le mutant T5 reste
  attrapé). Cela touche `tcg/0031`, donc l'empreinte : à faire hors campagne.
- **Ce que cela ne règle pas** : les « sans traduction » de `x-ret-verify` à `pc` du noyau (vus avec un
  levier, 0 dans s1-s3 sans levier), le plantage du jeu et la **panique** du noyau avec les leviers. x8 et
  `x-dbat-lite` restent éteints.

