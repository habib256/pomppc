# Banc d'endurance de session (`tools/endurance/`)

Un outil qui enchaîne seul des démarrages de Tiger, et en option des cycles de lancement
et d'arrêt d'un jeu. Il détecte les paniques et les gels, range un dossier par incident
et calcule le taux de chaque type d'incident avec son intervalle de confiance.
Premier client : la « panique AppleUSBOHCI au démarrage SMP=2 » (§6).

## 1. Ce qu'il ne touche jamais

- **La VM quotidienne** (`disks/tiger.qcow2`, `.run/tiger.lock`, `.run/mon.sock`, port 2222).
  Chaque instance démarre sur un **recouvrement qcow2 neuf**
  (`.run/endurance/<campagne>-<i>/disque.qcow2`) posé sur `disks/tiger-endurance.qcow2`,
  laissé en lecture seule. Chaque démarrage à froid repart donc du même disque.
- Chaque instance a son répertoire d'exécution `POMPPC_SCRATCH=.run/endurance/<campagne>-<i>`,
  qui contient le verrou, le moniteur, `tiger.mon` et `tiger.sshport`. Son port ssh vaut
  2240 + 10·i ; `run_tiger.sh` le décale si le port est pris, et le banc lit le port
  réellement publié.
- Les instances tournent en `HEADLESS=1` (`-display none`, aucune fenêtre) avec
  `POMPPC_AUDIO_PROFILE=muet`. Ce nouveau profil de `scripts/tiger_audio.sh` passe par
  `-audiodev none` : le Screamer reste présent, la RAM reste à 768 Mo, et aucun carillon ne
  sonne. Réglages communs : `TABLET=1` (comme sous ImGuiDock), `WEBPROXY=0`, `GLISO=0`.
- `run_tiger.sh` est celui du worktree. Le QEMU par défaut est celui que choisit le
  lanceur : `~/src/qemu/build` (config.env) sur le M4, le binaire rapide
  `~/src/qemu/build-fast` sur le PC (scripts/qemu_fast.sh) ; on le lance sans le modifier.
  `--qemu` en désigne un autre, par exemple une copie d'essai dans `~/src/qemu-endurance`.

## 2. Préparation (une fois)

1. **Base** : `cp -c disks/tiger.qcow2 disks/tiger-endurance-brut.qcow2`, puis
   `qemu-img check` sur le clone. Le clone du 29/09 a été pris pendant que le QEMU quotidien
   tournait en écriture ; `qemu-img check` n'a trouvé aucune erreur. Un premier démarrage
   rejoue le journal HFS+, un `shutdown -h` propre suit, puis on renomme en
   `tiger-endurance.qcow2` et on fait `chmod a-w`.
2. **Symboles**, rangés dans `bench/endurance/invite/`, hors dépôt :
   - `mach_kernel` : `TSSH_PORT=<port> tools/guest/tssh.sh 'cat /mach_kernel' > …/mach_kernel`
     (10.4.6, xnu-792.6.70) ;
   - `endurance-syms/` : `tools/endurance/invite-syms.sh`, exécuté dans l'invité sous sudo.
     Il lance `kextload -n -s DIR -A` pour chaque kext chargé et produit un `.sym` par kext,
     lié aux adresses du démarrage courant, plus `kextstat.txt`, qui donne ces adresses de
     référence.

### 2 bis. Sur le PC Linux (porté le 06/10/2026)

Ce qui changeait sous Linux, et ce que le banc fait désormais :

- **Symboles.** Le `nm` de binutils ne lit pas le Mach-O (« file format not recognized ») et
  rendait une table **vide sans erreur** : `panicstr` introuvable, aucune panique vue, rien de
  symbolisé. `symbolise.py` et `tools/re/kpanic.py` lisent maintenant la table de symboles
  en Python (`tools/re/machonm.py -n`, même sortie que `nm -n` d'Apple) ; `nm` reste le repli.
- **Un dossier de symboles par noyau.** La VM du PC est en 10.4.11 (Darwin 8.11.0) ; le banc
  du M4 a pris le 10.4.6 (01/11 : le M4 a aussi une base 10.4.11 depuis le 27/10, §9). `--invite DOSSIER` ou `ENDURANCE_INVITE` (défaut
  `bench/endurance/invite/`) ; au premier démarrage, le banc compare `uname -v` de l'invité
  au noyau des symboles et **arrête la campagne** s'ils diffèrent. `kpanic.py` compare de
  même la chaîne `version` en mémoire à celle du fichier et refuse un faux noyau (la copie
  `.run/mach_kernel` de la matrice du PC était restée celle du 10.4.6 :
  `tools/matrice/hote.py` la reprend désormais quand elle n'est plus celle de l'invité).
- **Rien n'est en dur dans le noyau** sauf ce que lit `kpanic.py` dans le cadre de `panic()`
  (arguments à `r1+0x9c`, format dans `r24` sur le 10.4.6) : ces deux valeurs sont maintenant
  **décodées dans le prologue de `_panic`** du noyau donné (`stw r4,d(r1)`, `mr rN,r3`), et
  la sortie dit si elles ont été lues ou supposées.
- **Panique vue même quand `panicstr` est retombé à 0.** `panic()` le remet à zéro au retour
  de `Debugger()`, avant sa boucle finale (`kpanic.py`) : le banc tient aussi pour panique un
  vCPU dont le PC est dans `panic()` (de `_panic` au symbole suivant). Sans cela, une panique
  passait pour un gel.
- **Texte de la panique.** Sans boot-arg de débogage, Tiger n'alloue pas `debug_buf` :
  `panique.txt` reste vide. Chaque collecte lance donc `kpanic.py` VM arrêtée
  (`kpanic.txt` : texte reconstitué, appelant, pile, fin du msgbuf) ; le texte va dans
  `incident.md` et dans le résumé du rapport.
- **Image** : `ecran.png` par Pillow, sinon ImageMagick (`sips` sous macOS).
- **Binaire.** Sur le PC, `run_tiger.sh` prend le binaire **rapide** `build-fast/` (PGO), pas
  `build/` : le banc lit la bannière du lanceur (`binaire : …`, ligne `▶ Tiger …` avec les
  leviers allumés, backend qgpu) et range binaire, empreinte et leviers dans chaque cycle.
- **ssh sans connexion maîtresse** (`TSSH_MUX=0`) : une maîtresse restée sur un invité qui
  redémarre ou qui gèle fait attendre chaque ssh, et `tssh.sh` la range dans `.run/` du dépôt
  principal.
- **Affichage.** `HEADLESS=1` (`-display none`) : le backend GL de qgpu ouvre son propre
  contexte EGL (pbuffer 1×1, `eglGetDisplay(EGL_DEFAULT_DISPLAY)`), indépendant de
  l'affichage de QEMU, et la présentation écrit dans l'écran VGA, que `screendump` lit. Le
  sondage du lanceur se fait déjà en `-display none`. Une campagne de jeu **s'arrête** si le
  backend annoncé n'est pas `gl` ; `--fenetre` est le repli (fenêtre QEMU native).
- **Verrous** : `flock` (scripts/hostcompat.sh), un par instance dans son
  `.run/endurance/<campagne>-<i>/`. Jamais de suppression d'un verrou.

**Base sur le PC** (ext4, pas de clone) : VM quotidienne **arrêtée**, puis
`cp --sparse=always disks/tiger.qcow2 disks/tiger-endurance-brut.qcow2` (~8,8 Go),
`~/src/qemu/build/qemu-img check`, un démarrage (`SNAPSHOT=` vide, `DISK=` la copie), vérifier
`pmset -g` (sleep, displaysleep, disksleep à 0 : l'invité 10.4.11 s'endort sinon), arrêt propre,
renommage en `tiger-endurance.qcow2`, `chmod a-w`. Symboles : `cat /mach_kernel` de cet invité
dans `bench/endurance/invite-10.4.11/mach_kernel`, `invite-syms.sh` dans
`…/invite-10.4.11/endurance-syms/`.

## 3. Lancer

    python3 tools/endurance/endurance.py demarrages -n 100 --instances 2 --mode reboot --nom ma-campagne
    python3 tools/endurance/endurance.py demarrages -n 100 --mode froid --qemu ~/src/qemu-endurance/build/qemu-system-ppc64
    python3 tools/endurance/endurance.py jeu --jeu mb -n 20 --duree 90      # cycles lancement/arrêt
    python3 tools/endurance/endurance.py jeu --jeu d3 -n 10 --redemarre jamais   # kCGLBadDisplay
    python3 tools/endurance/endurance.py jeu --jeu mb,zen,ut,d3 --instances 2 -n 999 --jusqua 07:00 \
        --invite bench/endurance/invite-10.4.11 --nom pc-jeux        # le PC, toute une nuit
    python3 tools/endurance/endurance.py rapport bench/endurance/ma-campagne
    python3 tools/endurance/endurance.py compare bench/endurance/A bench/endurance/B --depart reboot   # bras, Wilson et Fisher
    python3 tools/endurance/endurance.py collecte <socket moniteur> <dossier>   # à la main

- `--jusqua HH:MM` : aucun cycle ne commence après cette heure ; `touch
  bench/endurance/<campagne>/ARRET` arrête proprement. Relancer avec le même `--nom` **ajoute**
  des cycles (tranches) ; le banc refuse d'y mêler un autre bras.
- `--anciens-defauts` : le bras témoin d'avant le 06/10 sur le PC (`QEMU_FAST=0` et les leviers
  TCG de ce jour-là à 0) ; `--env K=V` passe toute autre variable à `run_tiger.sh`.
- Jeux : `--jeu` prend une liste, jouée à tour de rôle ; réglages préparés comme la matrice
  (`preparer`, `lance.command`, `POMPPC_GL_STATS/NOTE/FRAMES`) ; durée par jeu (mb 150 s,
  zen 120, ut 300, d3 600). `--redemarre toujours` (défaut) fait `shutdown -r` entre deux
  cycles et compte ce redémarrage comme un démarrage ; un client du kext resté ouvert
  redémarre toujours. États d'un cycle : ok, panique, gel, `jeu-fige` (frames.csv immobile,
  l'invité répond), `sortie-du-jeu` (état de sortie, stdout et rapport de CrashReporter dans
  `jeu.txt`), `pas-lance`, qemu-mort. Après panique, gel ou jeu figé : QEMU neuf.
- La charge de l'hôte (1 min) et le nombre de QEMU mac99 sont relevés toutes les 10 s
  (`charge.csv`) et rangés avec chaque cycle (début, max, fin).
- Autres options : `--jeu-mode pe` (plein écran ; défaut `fen`), `--slot N` (première instance,
  port 2240 + 10·N ; défaut 0 pour `demarrages`, 5 pour `jeu`), `--extra` (`EXTRA_ARGS` de
  `run_tiger.sh`), `--gpu-quelconque` (accepte un backend qgpu autre que `gl`), `--garde`
  (`demarrages` : garde les dossiers des cycles réussis).

- `--mode froid` lance un QEMU neuf sur un disque neuf à chaque démarrage. `--mode reboot`
  fait `shutdown -r now` dans l'invité, dans le même QEMU, comme la matrice après DOOM 3
  (01/11 : depuis le 29/09, après Colin McRae ou un client du kext resté ouvert).
  `--mode reset` passe par `system_reset` au moniteur.
- Un démarrage est **ok** quand le ssh répond, que `hw.ncpu` vaut `--smp` et que l'invité
  répond encore `--repos` secondes (20 par défaut) plus tard. C'est une **panique** dès que
  `panicstr` ≠ 0 dans la mémoire de l'invité. C'est un **gel** sans ssh au bout de
  `--delai` s (360 par défaut). Restent **qemu-mort** et **cpu** (nombre de processeurs
  faux).
- Résultats dans `bench/endurance/<campagne>/` : `cycles.jsonl` (une ligne par cycle),
  `rapport.md` (taux par type, intervalle de Wilson à 95 %), `incidents/<n°>-<type>/`.

## 4. Ce que contient un dossier d'incident

VM arrêtée (`stop`) pendant la collecte :

- `ecran.png` : screendump.
- `registres.txt` : `info registers -a`, tous les vCPU.
- `ram.bin`, `mtree.txt`, `memoire.json` : vidage de la RAM physique par `pmemsave`
  (`tools/endurance/memoire.py`), juste après les registres et avant tout `cont` (§8.7).
- `registres-2.txt` : même relevé 3 s après `cont`, pour voir si les vCPU avancent.
- `echantillons.json` : 20 relevés de NIP, LR, SRR0/1, DAR, DSISR et MSR, à 0,1 s
  d'intervalle.
- `qemu-int.log` : 0,3 s de `log int,mmu` de QEMU.
- `panique.txt` : le texte complet de la panique, lu dans `debug_buf`, c'est-à-dire ce
  que l'invité écrirait en NVRAM (vide sans boot-arg de débogage). `panicstr` figure dans
  `incident.json`.
- `kpanic.txt` : `tools/re/kpanic.py`, VM arrêtée — texte reconstitué depuis la pile de
  `panic()`, appelant, pile symbolisée, fin du msgbuf.
- `kmods.txt` : la liste `kmod` du noyau lue en mémoire (nom, base, taille). Les kexts
  chargés au démarrage sont V=R, donc leur `kmod_info` se lit en physique.
- `vues.txt` : les registres de l'OHCI vus côté device (`xp` sur sa BAR) et, pour chaque
  vCPU, la page de son DAR traduite par sa table de pages (`gva2gpa`, `x`).
- `pci.txt`, `qemu.log`.
- `panic.log` : après la collecte, `system_reset`, puis lecture de
  `/Library/Logs/panic.log` au démarrage suivant (`--sans-panic-log` pour s'en passer).
- `incident.md` : le résumé. PC, LR, SRR0, CTR et la chaîne des cadres (`r1`) de chaque
  vCPU y sont symbolisés, ainsi que toutes les adresses du texte de panique.

Symbolisation (`tools/endurance/symbolise.py`) : une adresse du noyau se cherche avec
`nm -n` sur `mach_kernel`. Une adresse dans un kext se traduit en décalage depuis la base
du kext **lors de l'incident** (liste `kmod`), puis en symbole à la base de référence plus ce
décalage dans le `.sym`. Les bases varient d'un démarrage à l'autre, parce que l'ordre de
chargement suit l'appariement IOKit.

    python3 tools/endurance/symbolise.py 0x46cd7c --kmods bench/endurance/X/incidents/Y/kmods.txt

## 5. Campagnes du 29/09/2026

SMP=2, base du 29/09, hôte partagé (deux autres VM). Journaux hors dépôt, dans
`bench/endurance/<campagne>/` (`rapport.md`, `cycles.jsonl`, `incidents/`).

| Campagne | QEMU | mode | n | incidents | taux (IC 95 %) |
|---|---|---|---|---|---|
| `ref-smp2-a` | référence 15:10 (avant OpenPIC) | froid | 100 | 0 | 0 % (0–3,7) |
| `ref-smp2-reboot` | référence 15:10 | reboot | 100 | 2 gels OHCI (#44, #74) | 2,0 % (0,6–7,0) |
| `ancien-smp2-reboot` | patch SMP d'avant M1 (888f45d^) | reboot | 42 | 0 | 0 % (0–8,4) |
| `trace-openpic-reboot` | 15:10 + trace OpenPIC | reboot | 85 | 1 gel OHCI (#78) | 1,2 % (0,2–6,4) |
| `avant-trace-reset` | 15:10 + trace OpenPIC | reset | 32 | 0 | 0 % (0–10,7) |
| `apres-openpic-reboot` | référence 17:35:50 (correctif OpenPIC, sha256 b9ccbfa7…) | reboot | 150 | 0 gel OHCI ; 1 « gel après ssh » (#40), faux positif probable ¹ | 0 % (0–2,5) |
| `apres-trace-reboot` | correctif OpenPIC + trace | reboot | 103 | 0 (2 déclencheurs « IRQ 28 pending au reset » traversés) | 0 % (0–3,6) |

¹ #40 : le bureau est intact (capture) et les deux vCPU sont au repos, avec des appels
système qui passent (`qemu-int.log`). Aucune tempête d'interruptions : un seul ssh de 20 s
s'est perdu sur un hôte chargé. Depuis a87b764, un gel après le bureau exige trois ssh ratés.

Cycles de jeu (`jeu --jeu mb`, 2 cycles de 60 s) : lancement, jeu vu, arrêt, Terminal
fermé, sans incident. C'est la vérification de l'outil, pas encore une campagne.

## 6. Le « panique AppleUSBOHCI au démarrage » : un gel, et sa cause

**Ce qu'on voit.** Le démarrage à froid ne le montre jamais (0/100). Le redémarrage
dans le même QEMU (`shutdown -r`, ce que fait la matrice) le montre environ une fois sur
50 à 80. Aucune panique (`panicstr` = 0) ; l'invité se fige au démarrage :

- CPU 0, EE coupé (MSR 0x1030), tourne entre `AppleUSBOHCI::FilterInterrupt` (+0x24 à
  +0x3c) et `AppleMPICInterruptController::handleInterrupt`. La pile passe par
  `IOFilterInterruptEventSource::disableInterruptOccurred`, `IOCPUInterruptController::handleInterrupt`,
  `interrupt`, puis `IOInterruptController::enableInterrupt` ← `IOWorkLoop::enableAllInterrupts` :
  l'interruption arrive au moment même où le pilote OHCI s'active.
- CPU 1 au repos (`machine_idle`).
- Registres lus par le filtre : `HcInterruptEnable` = MIE seul, `HcInterruptStatus` = RHSC.
  L'OHCI ne demande donc rien, le filtre rend « pas pour moi », et l'IRQ 28 revient
  aussitôt, sans fin.

**La cause, dans QEMU (`hw/intc/openpic.c`).** `openpic_reset()` ne remet pas
`src->pending` à zéro et repasse chaque source en front (`ivpr_reset` de KeyLargo). Au
reset machine, le sous-arbre de macio, donc l'OpenPIC, est remis à zéro **avant** le
bus PCI. `pcibus_reset_hold()` baisse ensuite la ligne INTx de l'OHCI, mais sur une source
désormais en front la baisse est ignorée et `pending` reste à 1. Si la ligne OHCI était
haute à l'instant du `shutdown -r`, le Tiger suivant repasse la source 28 au niveau, la
démasque, et elle reste active pour toujours.

**Preuve.** Campagne tracée (`trace-openpic-reboot`, `fprintf` dans `openpic_reset` et
`openpic_set_irq`), 85 redémarrages. La séquence « `IRQ 28 pending=1 level=1` au reset,
puis `IRQ 28 baissée, source en front, pending reste 1` » apparaît **une seule fois**,
dans l'instance 1, juste avant son unique gel (#78, même signature). L'instance 0 n'a
ni cette séquence ni gel. Le même mécanisme, après une panique suivie d'un `system_reset`
(« using 1966 buffer headers »), a été établi en parallèle par l'agent DOOM 3.

**Correctif.** `patches/openpic/0001-openpic-reset-niveau.patch` (branche de l'agent
DOOM 3, étape « 1 bis » de `scripts/build_qemu_qfb.sh`) : `pending` repasse à 0 au reset,
et une source de niveau reprend l'état réel de sa ligne (`input`) quand l'invité la
repasse au niveau. Le banc a d'abord écrit le même correctif (la seule remise à zéro),
puis l'a retiré au profit de celui-là.

**Contrôle après correction.** `apres-openpic-reboot` : 0 gel OHCI sur 150 redémarrages
(IC 0–2,5 %) ; `apres-trace-reboot` (correctif + la même trace) : 0 gel sur 103 redémarrages, alors que la condition de déclenchement, « IRQ 28 pending=1 level=1 » au reset, s'y est produite **deux fois**. Les deux redémarrages suivants ont atteint le bureau. Avant correction, cette condition avait donné un gel dans le seul cas observé (1 sur 1). Au total, avant correction : 3 gels sur 185 `shutdown -r` ; après : 0 sur 253 (IC 0–1,5 %).

**Et la « panique » d'origine ?** Le 24/09, elle était notée « panique au boot
(AppleUSBOHCI, cpu 1) ». Hypothèse, non reproduite ici : même tempête sur le CPU 0, et le
CPU 1 qui attend un verrou simple tenu par le CPU 0 finit en `simple lock deadlock` /
`Lock timeout` au nom d'AppleUSBOHCI. Les 42 redémarrages sous l'ancien patch SMP (d'avant
M1) n'ont donné ni panique ni gel : M1 n'explique pas le « 1 sur 10 » d'alors. La
fréquence de l'époque (un sur dix au lieu d'un sur 50 à 80) peut venir de la VM quotidienne
(ImGuiDock, son, tablette, redémarrage juste après un jeu qui laisse l'OHCI occupé) ;
non mesuré.

**À savoir.** `info pic` n'est pas disponible pour l'OpenPIC de mac99 dans ce QEMU
(« Interrupt controller information not available »). L'état de la source 28 se lit donc
par la trace ci-dessus, ou dans `vues.txt` (registres de l'OHCI côté device).

## 7. PC Linux, nuit du 06 au 07/10/2026 : la configuration par défaut du 06/10

**Cadre.** i7-10700F, 16 fils, 39 Go, RTX 4060 Ti (EGL/NVIDIA). Base
`disks/tiger-endurance.qcow2`, copiée le 07/10 à 02:33 de la VM quotidienne arrêtée
(`qemu-img check` sans erreur), **Tiger 10.4.11** (Darwin 8.11.0, xnu-792.24.17), `pmset` à 0,
symboles dans `bench/endurance/invite-10.4.11/` (`mach_kernel` et 54 `.sym` de kexts).
SMP=2, `HEADLESS=1` : le backend GL de qgpu a pris `gl` sur la RTX dans toutes les instances,
sans fenêtre (`--fenetre` n'a pas servi). Banc au commit 954c452, puis 108e339 (sonde ssh) à
partir de 03:21. Journaux dans `bench/endurance/{pc-reboot,pc-reboot-temoin,pc-jeux}/`, plus
`charge-etrangere-0707.txt` (tools/tcg/chargehote.py) et `thermique-0707.txt`.

**Les deux bras.**

- **Défaut** : binaire **rapide** `build-fast/` (PGO, 06/10 19:57, sha256 4dd53b13…) et tous
  les leviers du lanceur (TLB-PRÉCIS, LMW-EN-LIGNE, DCBZ-EN-LIGNE, JIT À 2 GIO, comparaisons
  natives scalaires et AltiVec, LMW-STMW-VECTEUR, CACHE DE SAUTS PPC, plus les plus anciens). Le
  binaire a dû être **imposé** (`--qemu`) : voir « Surprises ».
- **Témoin** (`--anciens-defauts`) : binaire de référence `build/` (06/10 15:58) et les leviers
  du 06/10 éteints (`QEMU_FAST=0 TLBPRECISE=0 LMWINLINE=0 DCBZINLINE=0 JITREL32=0
  FPNATIVECMP=0 VFPNATIVECMP=0 LMWVEC=0 JCWORD=0`).

**Déroulé.** Essai court à 02:35 (3 redémarrages, 2 parties mb et d3, sans incident), puis, de
02:51 à 06:52, en parallèle : 3 instances de redémarrages (`shutdown -r` dans l'invité) en
tranches alternées (défaut 02:51-03:21, témoin 03:21-04:15, défaut 04:15-05:10, témoin
05:11-06:00, défaut 06:00-06:45), et 2 instances de jeux (mb, zen, ut, d3 à tour de rôle,
`shutdown -r` entre deux parties, bras défaut seulement). Cinq VM ensemble : charge 1 min
médiane 9,4 à 9,9 (maximum 16,7), charge étrangère médiane 0,04 cœur (maximum 6,5 : un
`qgpu_replay` d'une autre session vers 04:49). Pas de tranche à froid : pas le temps.

**Durées réelles.** Démarrage jusqu'au ssh, médiane **35 s** (15 à 160 s) ; un cycle de
redémarrage complet prend environ 1 min ; environ 120 redémarrages par heure sur 3 instances en
défaut, environ 140 en témoin. Partie : mb 150 s, zen 120 s, ut 300 s, d3 600 s, plus environ
1 min de redémarrage, soit environ 16 parties par heure sur 2 instances.

### Résultats

| campagne | bras | cycles | incidents | taux | IC 95 % (Wilson) |
|---|---|---|---|---|---|
| `pc-reboot` | défaut | 241 démarrages (228 reboot, 13 à froid) | 4 « gel » (ssh refusé, §7.1) | 1,7 % | 0,6 – 4,2 % |
| `pc-jeux` | défaut | 64 démarrages (59 reboot, 5 à froid) | 1 « gel » (ssh refusé, §7.1) | 1,6 % | 0,3 – 8,3 % |
| `pc-jeux` | défaut | **62 parties** | 0 | 0 % | 0 – 5,8 % |
| `pc-reboot-temoin` | témoin | 238 démarrages (231 reboot, 7 à froid) | 1 panique (§7.2) | 0,4 % | 0,1 – 2,3 % |

Par jeu (défaut, 0 incident chacun) : DOOM 3 15 parties (IC 0 – 20,4 %), Marble Blast 16
(0 – 19,4 %), UT2004 15 (0 – 20,4 %), Zenerchi 16 (0 – 19,4 %). Aucune panique, aucun gel,
aucune sortie de jeu (`exit 139` compris) et aucun jeu figé en 62 parties.

Paniques, tous démarrages du bras défaut : **0 sur 305** (IC 0 – 1,2 %).

**Comparaison des bras, redémarrages seulement** (`endurance.py compare --depart reboot`) :
défaut 4/228 (1,8 %, IC 0,7 – 4,4 %) contre témoin 1/231 (0,4 %, IC 0,1 – 2,4 %). Fisher
exact bilatéral **p = 0,21** (0,37 tous départs confondus). Les intervalles se recouvrent :
**rien ne permet de dire que le taux a bougé avec les leviers du 06/10**. Ce n'est pas non plus
la preuve qu'il n'a pas bougé : avec environ 230 cycles par bras, on ne distinguait guère que
5 % contre 0 %. Et les incidents des deux bras ne sont pas de la même nature (ci-dessous).

### 7.1 Les cinq « gels » du bras défaut : invité vivant, sshd muet

Les cinq ont la même signature : `pc-reboot` #42, #49, #83 et #202, `pc-jeux` d0022, chacun
après un `shutdown -r`, sur trois instances différentes.

- Aucun ssh en 360 s, mais le **bureau est intact** (Finder, horloge à l'heure de la collecte).
- Les **deux vCPU sont au repos** (`_machine_idle+0x194`, EE=1, 20 relevés sur 20), sans panique
  (`panicstr` = 0, aucun vCPU dans `panic()`).
- Le msgbuf finit normalement (chargement de POMPPCFsqrt).
- **La sonde** (#83, #202, d0022, à partir du commit 108e339) : la connexion au port redirigé
  aboutit (NAT de QEMU), puis se ferme **sans bannière** ; un ssh de 90 s échoue aussi. Le port 22
  de l'invité ne répond donc pas, alors que sa pile IP vit (`info usernet` : trafic mDNS de
  10.0.2.15).
- `system.log` du démarrage figé, relu après le reset : rien d'anormal ; il s'arrête au
  chargement de POMPPCFsqrt, comme un démarrage normal (sshd, lancé à la demande par launchd,
  n'y écrit rien).
- Un `system_reset` rend le ssh en 45 à 85 s.
- Charge pendant ces cycles : 10,1 à 14,4.

**Ce que c'est, et ce que ce n'est pas.** Ce n'est pas une panique ni un gel du noyau. Ce n'est
pas non plus le gel OHCI du §6, dont la signature est un vCPU qui tourne, EE coupé, dans
`AppleUSBOHCI::FilterInterrupt`. C'est un démarrage **sans service ssh**, l'interface restant
vivante. La cause est **inconnue** : `launchd` qui n'arme pas son socket de sshd ? un
redémarrage à chaud dans le même QEMU ? Le banc ne voit l'invité que par ssh ; pour trancher, il
faudrait un second canal (console série, ou un service témoin sur un autre port). Ce type
d'incident compte bien pour un utilisateur (« le Mac démarre mais la session à distance ne
répond pas »), mais il ne relève pas des « plantages en jeu sans cause ». Ce sont 5 cas sur 305
démarrages du bras défaut, 0 sur 238 du témoin (Fisher p ≈ 0,07 sur ce seul type). C'est la
piste la plus nette de la nuit, et rien de plus qu'une piste.

### 7.2 La panique du bras témoin : appel par un pointeur nul pendant le démarrage

`pc-reboot-temoin` #160, binaire de référence `build/`, leviers du 06/10 éteints, 20 s après
le `shutdown -r`. Détectée alors que `panicstr` était déjà retombé à 0 : le vCPU 0 était dans
`panic()`. Texte, relu par `kpanic.py` et sur l'écran :

    panic: 0x400 - Inst access
    Exception state: PC=0x00000000 MSR=0x40008030 DAR=0x01672000 DSISR=0x40000000
                     LR=0x002DFED4 R1=0x11E3B9D0 XCP=0x00000010 (0x400 - Inst access)
    IOPlatformExpert::CheckSubTree+0x12c ← CheckSubTree+0x304 (×2)
      ← Core99PE::PMRegisterDevice+0x5c (AppleCore99PE)
      ← IOSCSIProtocolInterface::InitializePowerManagement+0x58
      ← IOSCSIProtocolServices::InitializePowerManagement+0x2c
      ← IOATAPIProtocolTransport::start+0x3ec ← IOService::startCandidate ← probeCandidates
      ← doServiceMatch ← _IOConfigThread::main
    panic: We are hanging here...

C'est un saut à l'adresse 0 depuis `CheckSubTree` pendant l'appariement IOKit du lecteur ATAPI
(enregistrement auprès de la gestion d'énergie). Une seule occurrence en 543 démarrages des deux
bras. Ce n'est **ni un LockTimeOut, ni le gel OHCI**, et ce n'est pas sur la configuration par
défaut. Dossier complet dans `incidents/0160-panique/` (`kpanic.txt`, `ecran.png`, pile
symbolisée avec les kexts).

### 7.3 Ce que ça dit, et pas plus

- Bras défaut (binaire rapide et leviers du 06/10) :
  - **0 panique sur 305 démarrages** (IC 0 – 1,2 %) ;
  - **0 incident sur 62 parties** (IC 0 – 5,8 % ; par jeu, 0 sur 15 ou 16, IC jusqu'à 20 %) ;
  - 5 démarrages sans ssh, soit 1,6 % (IC 0,7 – 3,8 %).
- Bras témoin : 1 panique sur 238 démarrages (0,4 %, IC 0,1 – 2,3 %), 0 démarrage sans ssh.
- Aucun LockTimeOut et aucun `exit 139` de DOOM 3 cette nuit : le banc ne les a pas reproduits
  en 15 parties de DOOM 3 et 543 démarrages. « Plantages en jeu sans cause » reste ouvert, sans
  nouveau témoin.
- La nuit ne dit pas si les leviers du 06/10 changent le taux d'incident : différence non
  significative (p = 0,21), incidents de natures différentes d'un bras à l'autre.

### 7.4 Surprises

- **Le lanceur ne prend plus le binaire rapide depuis le 06/10 vers 22:07.** `scripts/qemu_fast.sh`
  l'écarte parce que la série de patches a changé depuis sa construction (75bb094, tcg/0037-0039
  ajoutés après 19:57) : « construit sur une autre série de patches que ce dépôt ». Il retombe
  alors sur `build/`, qui date de 15:58, plus vieux encore et sans relevé de construction. Toute
  session lancée depuis `main` après 22:07 tourne donc sur la référence, malgré « build-fast par
  défaut ». Cette nuit, le bras défaut a imposé `build-fast` par `--qemu`. À faire :
  reconstruire `build-fast` (ou `build/`) sur la série courante. (01/11 : fait depuis ; §10, §14
  et §15 tournent sur des `build-fast` reconstruits les 27, 30 et 31/10.)
- **Thermique.** Le paquet du processeur est resté à **97-100 °C** toute la nuit, avec une
  fréquence moyenne vers 3,9 GHz (relevé minute par minute). Les images par partie baissent au
  fil de la nuit (d3 : 7 517 images en 600 s à l'essai court, charge 3,5, puis une médiane de
  3 453 sous une charge d'environ 10 et jusqu'à 1 894), même sur un QEMU tout juste relancé.
  Charge et thermique se mêlent : ce n'est pas une mesure de vitesse.
- **Liste `kmod` sur le 10.4.11** : la tête de liste (POMPPCFsqrt, chargé en dernier) se lit en
  physique, le maillon suivant non. La lecture par la MMU (108e339) ne marche que si le vCPU
  choisi est dans le contexte du noyau. Pendant la panique #160, 28 kexts ont été lus et la pile
  est symbolisée ; pendant les « gels », un seul kext.
- Le banc a vu la panique #160 grâce au PC dans `panic()` : `panicstr` valait déjà 0. Le banc
  du M4 l'aurait comptée comme un gel, sans texte.

## 8. PC Linux, 07/10/2026 : console série et cause des « pas de ssh »

### 8.1 Le second canal : un UART 16550 sur PCI, un getty dans une base dédiée

- **Le port série de mac99 ne sert pas.** L'ESCC de macio est bien dans l'arbre de l'invité
  (`escc@13000/ch-a`), mais Tiger 10.4.11 n'y attache aucun nœud `/dev/tty.*`, et le noyau
  n'écrit rien sur `-serial` avec `serial=3` en boot-args (seul OpenBIOS y parle). Au passage :
  `EXTRA_ARGS` est découpé aux espaces, un `-prom-env 'boot-args=-v serial=3'` n'y passe pas.
- **Ce qui marche : `-device pci-serial`** (UART 16550 de QEMU, classe PCI 0x0700).
  `Apple16X50Serial.kext`, livré avec Tiger, l'apparie sur sa classe (`IOPCIClassMatch
  0x07000000&0xFFFF0000`) et publie `/dev/tty.pci-serialNN`, NN = numéro de fente.
  **Fente imposée `addr=0x12`** (IRQ 29, seule) : à la fente libre par défaut (0x11), l'UART
  partageait l'**IRQ 28 de l'OHCI** et ne recevait rien (l'émission marchait, la réception non).
  Côté hôte : `-chardev socket,id=serie0,path=…/serie.sock,server=on,wait=off`.
- **Base `disks/tiger-endurance-serie.qcow2`** (07/10 08:39, lecture seule) : copie de
  `tiger-endurance.qcow2` (`cp --sparse=always`, `qemu-img check` sans erreur), un démarrage
  avec l'UART, **une seule modification** : une ligne ajoutée à `/etc/ttys` (copie d'origine en
  `/etc/ttys.avant-serie`) —

      tty.pci-serial18 "/usr/libexec/getty std.115200" vt100 on secure

  puis `kill -HUP 1` (launchd relit `/etc/ttys` et lance le getty), arrêt propre par la console
  (`shutdown -h now`), `chmod a-w`. Même noyau (10.4.11), mêmes symboles
  (`bench/endurance/invite-10.4.11/`). L'ancienne base et la VM quotidienne n'ont pas bougé.
- **`tools/endurance/serie.py`** : ouvre une session sur le socket (`tiger` / `tiger974`),
  pose une invite neutre (`PS1='@> '`, `stty -echo`) et délimite chaque sortie par une marque
  de fin. Piège : `login` coupe l'écho par un `tcsetattr(TCSAFLUSH)` **après** avoir écrit
  « Password: » ; un mot de passe envoyé aussitôt est jeté (« Login incorrect ») — on attend
  1,5 s. Usage manuel :

      python3 tools/endurance/serie.py .run/endurance/<inst>/serie.sock 'netstat -an' 'ifconfig -a'
      python3 tools/endurance/serie.py .run/endurance/<inst>/serie.sock --releve DOSSIER

- **Dans le banc : `--serie`** (démarrages et jeux) ajoute l'UART à chaque instance
  (`.run/endurance/<campagne>-<i>/serie.sock`) et prend la base à getty (sauf
  `ENDURANCE_BASE`) ; c'est un autre bras (`campagne.json`). À chaque gel, **VM en marche,
  avant la collecte et tout reset** : relevé par la console dans `serie.txt` (`date`,
  `ifconfig -a`, `netstat -an`, `netstat -rn`, `arp -an`, `ipconfig getpacket en0`, le port 22
  essayé de l'intérieur par `nc`, `ps`, `launchctl list`, `lsof -i`, `dmesg`, `system.log`,
  `scutil`), trace brute dans `serie-brut.txt`, résumé dans `incident.md` (port 22 à
  l'écoute ?, sshd dans launchd ?, IPv4/IPv6 de lo0 et en0, erreurs `in6_` du msgbuf). Si la
  sonde n'a pas eu de bannière : `launchctl unload/load` de `ssh.plist` par la console, puis
  nouvelle sonde (`ssh_apres_rechargement`). Après le `system_reset`, le même relevé par ssh
  dans `apres-reset.txt`. `--releve-sain N` fait le relevé sur un démarrage sain sur N
  (référence, rangée dans `cycles/NNNN/`). Chaque démarrage sain note aussi l'échec éventuel
  d'`in6_ifattach` (`in6_lo0_errno` dans `cycles.jsonl`). `collecte --serie SOCKET` pour une
  collecte à la main.

### 8.2 Campagne `pc-reboot-serie` (07/10, 08:52-10:20)

Bras défaut **actuel** : binaire rapide `build-fast/` reconstruit le 07/10 à 07:03 (sha256
0bc504fa…, choisi par le lanceur lui-même, sans `--qemu`), leviers du lanceur, `--serie`, 3
instances, `--mode reboot`, `--releve-sain 20`. Charge 1 min de l'hôte : 3 à 10 (VM quotidienne
de l'utilisateur et un QEMU d'un autre agent en même temps). Arrêtée par `ARRET` au départ de
l'utilisateur, avant la borne (~3 h / 400) : **168 démarrages** (161 redémarrages, 7 à froid ; rapport :
`bench/endurance/pc-reboot-serie/rapport.md`).

- **1 « pas de ssh »** (#7, instance 0, 7ᵉ démarrage), même signature que les cinq de la nuit
  (bureau, vCPU au repos, sonde « connecté, fermé sans bannière »).
- **1 panique** (#76), d'une autre nature, §8.4.
- Démarrages sains : 0 échec d'`in6_ifattach` relevé (`in6_lo0_errno`) ; relevés par la
  console tous les 20 cycles : port 22 à l'écoute en IPv4 et IPv6 (tenu par `launchd`, `lsof`),
  `::1` sur lo0, aucun message `in6_`.

### 8.3 Ce que l'invité montrait au moment du cas (#7, par la console, avant tout reset)

`incidents/0007-gel/serie.txt` :

- **Rien n'écoute sur le port 22**, ni en IPv4 ni en IPv6 (`netstat -an`, `lsof -i`) ; `nc` vers
  `127.0.0.1:22` et `10.0.2.15:22` **depuis l'invité** : refusé. Le défaut n'est donc ni dans le
  NAT de QEMU ni dans le chemin réseau : il est dans l'invité, au-dessus de la pile IP.
- `launchctl list` contient bien **`com.openssh.sshd`**, mais `launchd` ne tient **aucun**
  socket pour lui (sur un démarrage sain : `launchd … TCP *:22 (LISTEN)` en IPv6 puis IPv4).
- **lo0 sans IPv6** : `inet 127.0.0.1` seulement, pas de `::1` ni de `fe80::1%lo0`. Dans le
  msgbuf : `in6_ifattach_loopback: failed to configure the loopback address on lo0 (errno=17)`
  (EEXIST ; les cinq cas de la nuit avaient le même message avec errno=55, ENOBUFS — relu dans
  leurs `kpanic.txt`). `mDNSResponder` n'a que ses sockets IPv4 (`bind error … errno 49`,
  `getsockname v6 error 9` dans `system.log`, comme dans les cas de la nuit).
- en0 normal : 10.0.2.15 par DHCP, passerelle 10.0.2.2 dans la table ARP, IPv6 de lien et
  `fec0::` présents (attachés plus tard), horloge juste.

**Mécanisme (lu dans les sources d'Apple, xnu-792.24.17 et launchd-106).**

1. Au démarrage, l'attachement IPv6 de lo0 (`in6_ifattach` → `in6_ifattach_loopback` →
   `in6_update_ifa`) échoue ; `in6_ifattach` rend alors la main sans rien poser sur lo0.
2. `/etc/rc` lance `launchctl load /Library/LaunchDaemons /System/Library/LaunchDaemons
   /etc/mach_init.d` tôt, avant la configuration d'en0 : à cet instant **aucune adresse IPv6
   n'existe** dans le système.
3. `launchctl` crée les sockets de `ssh.plist` (`SockServiceName ssh`, sans famille) par
   `getaddrinfo` : `::` d'abord, puis `0.0.0.0`. `in6_pcbbind()` commence par
   `if (!in6_ifaddrs) return (EADDRNOTAVAIL);` — le `bind()` IPv6 échoue, et
   `sock_dict_edit_entry()` fait **`return` au premier échec** : le socket IPv4 n'est jamais
   créé. Le job est chargé sans socket : sshd ne sera jamais lancé.
4. `system_reset` (ou un autre redémarrage) refait un démarrage où lo0 s'attache : ssh revient.

Pourquoi lo0 échoue n'est pas établi : deux acteurs peuvent l'attacher (le `timeout` noyau
`ip6_init2`, et `in6_if_up` sur ioctl `SIOCLL_START` depuis l'espace utilisateur), avec un
test « `::1` existe-t-il ? » puis un ajout non atomiques ; EEXIST ou ENOBUFS selon le perdant.
C'est une **course dans l'invité**, rendue visible par deux vCPU réellement parallèles (MTTCG)
et par le minutage du binaire. **Aucune cause QEMU** : ni slirp (le NAT relaie, l'invité
refuse lui-même), ni la carte réseau (en0 vivante, DHCP fait), ni l'horloge. Une nuance : un
démarrage de la nuit (instance 0, 06:18:54) avait le même message `in6_` et un ssh normal ; le
message n'est donc pas suffisant, ce qui va avec une course dont l'issue dépend du perdant.

**Non vérifié :** le rechargement de `ssh.plist` par la console (`launchctl unload/load`)
n'a pas tourné sur #7 (condition fautive, corrigée après coup) ; on s'attend à ce qu'il échoue
tant que lo0 n'a pas d'IPv6, et réussisse une fois en0 en IPv6 (`in6_ifaddrs` non vide).

**Corrections possibles (non faites).** Côté invité, pour le banc et pour la VM de
l'utilisateur : (a) `SockFamily IPv4` dans `ssh.plist` (launchctl ne fait plus de `bind` IPv6) ;
(b) un LaunchDaemon du paquet invité qui, une fois en0 configurée, recharge `ssh.plist` si rien
n'écoute sur 22. Côté QEMU : rien à corriger.

### 8.4 Surprise : une panique sur le binaire du 07/10, pendant un relevé par la console

Relu le 13/10 (`incidents/0076-panique/`, `cycles/0060/serie.txt`, désassemblage de
`bench/endurance/invite-10.4.11/mach_kernel`). Le rapport du 07/10 disait « juste après le
`shutdown -r` », et les deux vCPU en « Data access » : c'était faux.

**Établi.**
- **Quand :** vers 09:31, pendant le relevé sain par la console du **cycle 60** (instance 2,
  ~2 min après le démarrage). `date`, `ifconfig`, `netstat`, `arp`, `nc` répondent, puis toutes
  les commandes à partir de `ps` reviennent vides ; « fin du relevé en 433 s » (13-20 s pour les
  autres). Le msgbuf va jusqu'à `POMPPCFsqrt`, l'écran montre le bureau figé à 09:31. Le banc a
  noté le cycle 60 « ok » ; le cycle 76 n'a fait que constater la panique (ssh du `shutdown -r`
  raté, `panic()` vu). Corrigé : le banc relève la durée du relevé (`serie_s`, `serie_suspect`
  au-delà de 60 s) et cherche une panique juste après (`pendant_releve`).
- **CPU 0 :** « 0x300 - Data access », DAR = `0x0d60696f` (impair, non mappé), DSISR = 0x40000000
  (lecture, pas de traduction), dans `zalloc_canblock` (`kalloc_canblock+0xd4` est le retour du
  `bl _zalloc_canblock`) appelé par `OSCollectionIterator::isValid` → `kalloc(4)` : zone
  **kalloc.16**.
- **CPU 1 :** « **0x700 - Program** » (son r24, format de `panic()`, vaut 0x311868 = cette chaîne),
  dans un appel virtuel `eventSource->checkForWork()` de `IOWorkLoop::threadMain`.
  `kpanic.py` réutilisait le format de CPU 0 pour tous les CPU : corrigé (format par CPU).
- `pci-serial` est un UART en E/S programmées : il ne fait pas de DMA.

**Probable.** La liste libre de kalloc.16 est corrompue : seul `lwz r0,0(r31)` du chemin rapide
de `zalloc` fait défaut sur la base exacte d'un pointeur impair, donc `free_elements` valait
`0x0d60696f`, écrit dans le mot 0 d'un élément libre (écriture après libération, ou élément à
deux propriétaires). La valeur ressemble à un curseur d'octets du noyau (page de `kernel_map`
rendue), pas à un mot de descripteur DMA (OHCI, DBDMA). Une seule corruption de tas explique les
deux CPU (objet IOKit à vtable écrasée → appel sauvage → 0x700), même classe de symptôme que la
panique du bras témoin (§7.2). Le relevé par la console est fortement suspect comme déclencheur
(1 relevé sur 9 ; ~1 % du temps invité ; p ≈ 0,01 a posteriori) : getty, IRQ 29 et workloop
d'`Apple16X50Serial` actifs.

**Inconnu.** Le PC exact des deux fautes (savearea non lu, pas de vidage mémoire), l'auteur de
l'écriture, invité (course SMP dans `Apple16X50Serial`) ou émulateur (cohérence des TLB entre
vCPU sous MTTCG : `x-sr-tlb`, `x-tlb-precise`).

**Épreuves, par coût :** (1) lire le savearea de la trappe d'origine (r28 de `trap()` à
`r1_panic+0x70`, `save_srr0` à `ssp+0x180`) et ajouter un `pmemsave` de la RAM à la collecte
d'une panique ; (2) reproduction accélérée : stress de la console série (`--releve-sain 1`) avec
`ioreg -l`/`kextstat` en boucle ; (3) une fois un taux connu, A/B par ~30 essais : relevé par ssh
au lieu de la console, SMP=1, **`-accel tcg,thread=single`** (le plus discriminant : MTTCG ou
invité), `x-sr-tlb=off`, leviers témoins puis vérificateurs.

### 8.5 Gardien ssh du paquet invité (13/10)

Correction (b) du §8.3, sans toucher à `ssh.plist` d'Apple : l'élément de démarrage
`POMPPCSshGarde` (`guest/package/StartupItems/`, posé par `install.sh`, `Requires Network`)
tourne en tâche de fond ~2 min ; si `com.openssh.sshd` est chargé et que rien n'écoute sur 22, il
attend une adresse IPv6 puis fait `launchctl unload/load` de `ssh.plist`. Trace : syslog et
`/var/run/POMPPCSshGarde` (vidé à chaque démarrage), relevée par le banc sur chaque démarrage
sain (`sshgarde` dans `cycles.jsonl`).

**Épreuve dans la VM (13/10, base `disks/tiger-endurance-garde.qcow2`)** : toutes les adresses
IPv6 retirées, `launchctl load ssh.plist` → `bind(): Can't assign requested address`, sshd chargé,
port 22 fermé : **le défaut du §8.3 reproduit à la demande**. Gardien lancé : il attend tant
qu'aucune IPv6 n'existe, puis, `::1` rendu, recharge et le port 22 écoute (IPv4 et IPv6). Ce qui
était « non vérifié » au §8.3 l'est donc : le rechargement échoue sans IPv6 et réussit avec.

**Base `disks/tiger-endurance-garde.qcow2`** (13/10, lecture seule) : copie de
`tiger-endurance-serie.qcow2` + `/Library/StartupItems/POMPPCSshGarde`, arrêt propre. Série à
jouer : `ENDURANCE_BASE=disks/tiger-endurance-garde.qcow2`, `--serie` (console pour les
incidents) **sans** `--releve-sain` (§8.4 : le relevé périodique est suspect).

### 8.6 Campagne `pc-reboot-garde` (14/10, 00:14-04:10, base au gardien)

Base `tiger-endurance-garde.qcow2` (§8.5), binaire rapide du 07/10 (sha256 0bc504fa…), défauts
du lanceur, `--serie` sans `--releve-sain`, 3 instances, `--mode reboot`, **450 démarrages**
(445 redémarrages, 5 à froid). Hôte : Ubuntu 26.04 (noyau 7.0), charge 1 min médiane 8,1, max
15 (deux agents travaillaient en même temps). Rapport : `bench/endurance/pc-reboot-garde/rapport.md`.

- **0 « pas de ssh »** (6 sur 473 avant : nuit du 07/10 et `pc-reboot-serie`). Mais le gardien
  n'a **jamais** eu à agir (aucune ligne `sshgarde`), et aucun échec d'`in6_ifattach` n'est relevé
  sur les 448 démarrages sains : la course de lo0 ne s'est pas produite cette nuit. Ce zéro ne
  prouve donc pas le gardien (sa preuve reste l'épreuve en VM du §8.5) ; il dit que la course a
  été plus rare ici (hôte, noyau ou minutage différents).
- **#98, vraie panique** (01:00, instance 1, ~20 s après le `shutdown -r`) : **la même que #160 du
  bras témoin (§7.2)** — « 0x400 - Inst access », saut à 0 depuis
  `IOPlatformExpert::CheckSubTree+0x12c` ← `CheckSubTree+0x304` (×2) ← kexts ←
  `IOService::startCandidate` ← `probeCandidates` ← `doServiceMatch` ← `_IOConfigThread::main`.
  Ce défaut n'est donc **pas propre aux anciens défauts** : 1 sur 450 sur la configuration par
  défaut. Deux occurrences en ~1 400 démarrages des deux bras, toujours à l'appariement IOKit
  du démarrage.
- **#411, fausse panique du banc** : `panicstr` lu non nul 57 s après le `shutdown -r` (noyau
  pas encore installé, mémoire encore à BootX) ; aucun vCPU dans `panic()`, `panicstr` à 0 à la
  collecte, bureau sain, ssh vivant. Corrigé : `panicstr` doit pointer dans le noyau, vers un
  texte imprimable, et garder sa valeur 2 s plus tard (`panicstr_valide`).

Taux de la configuration par défaut sur le PC (07/10 nuit + `pc-reboot-serie` + cette série,
binaire rapide) : paniques vraies 2 sur 923 (#76, #98), gels « pas de ssh » 6 sur 923.

### 8.7 Conserver la RAM avant tout redémarrage (20/10)

La collecte écrit désormais `ram.bin` **juste après `stop` et les registres**, avant la
capture d'écran et `kpanic.py`, puis avant tout `cont` ou reset. `info mtree` donne la plage
exacte de `ppc_core99.ram` ; `pmemsave` ne parcourt que cette RAM, sans lire les périphériques.
Le fichier brut commence à l'adresse physique 0 : un décalage dans le fichier est donc une
adresse physique de l'invité. Taille habituelle : 768 Mio pour 768 Mio de RAM configurée.
`mtree.txt` conserve la carte ; `memoire.json` et `incident.json` donnent la taille attendue,
la taille écrite, la durée et le verdict `complet`. Un vidage incomplet reste signalé comme
tel ; espace insuffisant (RAM + 64 Mio de marge), plage inconnue ou erreur HMP ne bloquent
pas les autres diagnostics. Un `ram.bin` préexistant est préservé, sans écrasement.

**Preuve locale :** `python3 tests/endurance_memory_test.py` — transfert réel de 32 Mio
sur QEMU système mac99, CPU arrêté sans Tiger ni disque ; taille exacte et motif chargé en
RAM relu à son adresse physique, chemin avec espaces et guillemets. Les tests couvrent aussi
le disque plein, le transfert tronqué, l'erreur/délai HMP et la poursuite de la collecte après
un échec de capture d'écran. Cela valide le transfert, pas une reproduction de panique.

**Reste du §8.4 :** décoder le savearea de la trappe depuis le noyau exact de l'incident,
puis accélérer la reproduction par stress série. Les décalages du 10.4.11 cités au §8.4
ne sont pas encore appliqués automatiquement aux autres noyaux ; le vidage conserve les
données pour cette analyse hors ligne.

## 9. M4 : nouveaux défauts, Tiger 10.4.11 (27/10/2026)

Première tranche après la parité M4 (§5 de `docs/parite-m4-2510.md`) :
20 démarrages à froid, 40 démarrages de campagne `reboot`, puis 16 cycles de jeux
`mb,zen,ut,d3`, deux instances. Les deux premiers démarrages de la campagne
`reboot` sont froids ; ils ne comptent pas comme des `shutdown -r`.

Base **distincte** `disks/tiger-endurance-m4-1011-2710.qcow2`, clone APFS de la VM
quotidienne **arrêtée proprement**, vérifiée sans erreur par `qemu-img check`,
puis mise en lecture seule. L'ancienne base Tiger 10.4.6 n'est pas remplacée.
Symboles du noyau 8.11.0 et des kexts chargés conservés dans
`bench/endurance/invite-m4-1011-2710/`. Veille système et disque désactivée.
Le gardien `POMPPCSshGarde` est **absent** de cette base : cette tranche éprouve
cet état, sans mélanger avec une installation du gardien.

Configuration : QEMU 11.1.2 de référence, SHA256
`890442d11254d510480d5555a69e9b79f3d00807e17307de22802a40c528b20c`,
SMP 2, 768 Mio, tous les défauts de production, `x-tier2` éteint, backend GL Apple
M4, sans fenêtre et audio muet. Ce profil du banc ne couvre pas encore le son
ni les manipulations dans ImGuiDock. Chaque instance écrit dans son propre
recouvrement qcow2 ; la base et le disque quotidien ne reçoivent pas ces écritures.

Pilotage et préparation : `bench/endurance/m4-2710/suite.py`, métadonnées dans
`base.json` et `invite.txt`. Journaux par campagne : `m4-2710-froids`,
`m4-2710-reboots`, `m4-2710-jeux`, sous `bench/endurance/`.

Le compteur de QEMU du banc utilisait `ps comm`, tronqué au milieu du chemin
absolu sur macOS : les valeurs `qemu_max=0` de la campagne froide sont fausses.
Le champ `ucomm` corrige le relevé pour les campagnes suivantes. La charge
`l1` et les verdicts de santé des invités restent indépendants de ce compteur.
Cette première tranche ne ferme pas l'objectif d'une nuit complète sur le M4.

Résultats des démarrages (05:38–06:04, heure locale) :

| Campagne | Froids | Reboots internes | Incidents | SSH médian (min–max) |
|---|---:|---:|---:|---|
| `m4-2710-froids` | 20 | 0 | 0/20 | 15 s (15–15) |
| `m4-2710-reboots` | 2 | 38 | 0/40 | 20 s (15–21) |

**60 démarrages sains**, dont 22 froids et 38 `shutdown -r`. La campagne froide
recrée QEMU et le recouvrement à chaque cycle ; la campagne reboot conserve
chacune de ses deux instances. Charge hôte sur une minute : maximum 3,6 puis
3,4. Ce zéro sur 60 garde une borne supérieure de Wilson à 95 % de **6,0 %** :
il ne suffit pas à exclure les paniques rares déjà vues sur le PC.

Campagne de jeux terminée à 06:58 (durées observées, contrôle toutes les dix
secondes ; lancement et chargement compris) :

| Jeu | Cycles sains | Durée par cycle | Images par cycle |
|---|---:|---|---|
| Marble Blast | 4/4 | 150–157 s | 15 818–19 099 |
| Zenerchi | 4/4 | 129–131 s | 22 098–25 543 |
| UT2004 | 4/4 | 305–310 s | 8 185–8 851 |
| DOOM 3 | 4/4 | 603–608 s | 17 471–18 492 |

**0 incident sur 16 cycles**, sans sortie inattendue ni arrêt des présentations.
Le banc observe les jeux, puis les arrête volontairement entre les cycles.
Captures dans `bench/endurance/m4-2710/captures/` : Marble Blast en niveau et
DOOM 3 dans Mars City Hangar, HUD visible. Ces contrôles d'endurance ne refont
pas la comparaison d'images de la matrice et ne mesurent pas la vitesse : deux
VM tournent en parallèle, charge hôte maximale 4,7.

Les 18 démarrages de cette campagne (2 froids, 16 reboots, y compris après les
deux derniers jeux) sont également sains, SSH médian 20 s, maximum 35 s.
**Total des trois campagnes : 78 démarrages, 24 froids et 54 reboots internes,
aucun incident.** Borne supérieure de Wilson à 95 % : 4,7 % pour les démarrages,
19,4 % pour les jeux réunis, **49,0 % par jeu** (quatre cycles seulement).

`bench/endurance/m4-2710/validation-finale.json` vérifie les effectifs, les quatre
cycles par jeu, les verdicts, le backend GL et l'identité du binaire, inchangée.
Base toujours en lecture seule, nouveau `qemu-img check` sans erreur. Toutes les
instances d'endurance sont arrêtées ; Tiger quotidien restauré dans ImGuiDock,
SSH de nouveau disponible. Une nuit plus longue reste à jouer sur le M4 (jouée les 28-29/10,
§11).

## 10. PC Linux, nuit du 27 au 28/10/2026 : nouveaux défauts, base 2810

Binaire rapide PGO du 27/10 (`build-fast`, sha256 `ad46927a679d68ac`, série 0001-0055),
défauts du lanceur (MTTCG 32 bits, SMP 2, tous les leviers allumés par défaut : fp-known,
lfs-known, tlb-base…), Tiger 10.4.11. Base `disks/tiger-endurance-2810.qcow2` : copie de la
VM quotidienne arrêtée proprement, `qemu-img check` sans erreur, en lecture seule ; chaque
instance tourne sur son propre recouvrement. Deux instances en parallèle, `--invite
bench/endurance/invite-10.4.11`.

| Campagne | Démarrages | Incidents | Borne haute (Wilson 95 %) | SSH médian (max) | Charge hôte max |
|---|---:|---:|---:|---|---:|
| `pc-froid-2810` (`--mode froid`) | 400 | 0 | 1,0 % | 15 s (30 s) | 2,8 |
| `pc-reboot-2810` (`--mode reboot`) | 283 (2 froids, 281 reboots) | 0 | 1,3 % | 20 s (35 s) | 3,5 |

**683 démarrages, 0 gel, 0 panique, 0 « pas de ssh »** (borne haute réunie : 0,6 %). La
seconde campagne a été arrêtée à 05:50 (SIGINT : les instances finissent leur cycle) pour
libérer l'hôte au profil aux compteurs matériels, au lieu de 07:00. La tranche de démarrages à
froid demandée au point (3) du TODO est faite. La course IPv6 de `ssh.plist` (§8) ne s'est
pas manifestée : le banc ne note pas l'action du gardien, et aucun démarrage n'a dépassé 35 s.

## 11. M4, nuit du 28 au 29/10/2026 : nouveaux défauts, base 1011-2710

La nuit complète que le §9 laissait à jouer. Même base isolée qu'au §9
(`disks/tiger-endurance-m4-1011-2710.qcow2`, en lecture seule, gardien `POMPPCSshGarde`
absent), mêmes symboles (`bench/endurance/invite-m4-1011-2710`). Binaire de référence
reconstruit le 28/10 à 18:45 (`~/src/qemu/build/qemu-system-ppc`, sha256
`621ae07fcb1dd3ec`, TEX_READBACK par bandes compris), défauts du lanceur, SMP 2, 768 Mio,
backend GL Apple, sans fenêtre, audio muet. Deux instances, chacune sur son recouvrement.
Pilotage : `bench/endurance/m4-2810/suite.py` (non versionné, comme tout `bench/`) : il
arrête proprement la VM quotidienne, enchaîne les trois campagnes, vérifie la base par
`qemu-img check` (sans erreur) et relance Tiger quotidien dans ImGuiDock à la fin.

| Campagne | Horaires | Démarrages | Incidents | Borne haute (Wilson 95 %) | SSH médian (min–max) | Charge hôte max |
|---|---|---:|---:|---:|---|---:|
| `m4-2810-froids` (`--mode froid`) | 21:21–22:00 | 100 | 0 | 3,7 % | 15 s (15–15) | 3,7 |
| `m4-2810-reboots` (`--mode reboot`) | 22:00–23:24 | 200 (2 froids, 198 reboots) | 0 | 1,9 % | 20 s (15–30) | 4,1 |
| `m4-2810-jeux` (`mb,zen,ut,d3`) | 23:24–01:32 | 42 (2 froids, 40 reboots) | 0 | 8,4 % | 20 s (15–35) | 5,6 |

| Jeu | Cycles sains | Images par cycle (médiane) |
|---|---:|---:|
| DOOM 3 | 10/10 | 18 189 |
| Marble Blast | 10/10 | 18 047 |
| UT2004 | 10/10 | 8 754 |
| Zenerchi | 10/10 | 30 546 |

**342 démarrages (104 froids, 238 `shutdown -r`) et 40 cycles de jeu, aucun gel, aucune
panique, aucun « pas de ssh »**. Bornes hautes réunies : **1,1 %** pour les démarrages,
8,8 % pour les jeux, 27,8 % par jeu. Avec le §9, le M4 cumule 420 démarrages et 56 cycles
de jeu sans incident (borne haute 0,9 % et 6,4 %).

Réserve : de 23:50 à 00:20 environ, une VM jetable de mise au point de Quartz Extreme
(`SNAPSHOT=1`) tournait en parallèle ; c'est elle qui porte la charge hôte à 5,6 pendant les
jeux. Elle n'ajoute pas d'incident, mais les durées de cette tranche ne sont pas comparables.

## 12. M4, 29/10/2026 : Quartz Extreme allumé (base m4-qe-2910)

Tranche courte pour P3 de Quartz Extreme (`docs/quartz-extreme.md`). Base
`disks/tiger-endurance-m4-qe-2910.qcow2` : clone du disque quotidien, kext et plugin du
commit `2439f3a` installés avec `QE=1`, en lecture seule, `qemu-img check` sans erreur avant
et après. Binaire de référence du 29/10 08:58 (sha256 `ee87ad8e67fb6b27`, TEX_PRESENT
compris), défauts du lanceur, SMP 2, 768 Mio, sans fenêtre. Deux instances. Symboles
`bench/endurance/invite-m4-1011-2710`. Pilotage : `bench/endurance/m4-2910-qe/suite.py`
(non versionné), qui relance la VM quotidienne sous ImGuiDock à la fin.

| Campagne | Démarrages | Incidents | Borne haute (Wilson 95 %) | SSH médian | Charge hôte max |
|---|---:|---:|---:|---|---:|
| `m4-2910-qe-froids` (`--mode froid`) | 30 | 0 | 11,4 % | 75 s | 5,6 |
| `m4-2910-qe-reboots` (`--mode reboot`) | 60 (2 froids, 58 reboots) | 0 | 6,0 % | 35 s | 3,4 |
| `m4-2910-qe-jeux` (`mb,zen,ut,d3`, en fenêtre) | 18 (2 froids, 16 reboots) | 0 | 19,4 % | 20 s | 4,5 |

| Jeu | Cycles sains | Images par cycle (médiane) |
|---|---:|---:|
| DOOM 3 | 4/4 | 20 763 |
| Marble Blast | 4/4 | 22 233 |
| UT2004 | 4/4 | 8 061 |
| Zenerchi | 4/4 | 35 468 |

**108 démarrages et 16 cycles de jeu sous QE, aucun gel, aucune panique.** Les bornes sont
larges (tranche courte) : elle montre que QE n'introduit pas de défaut grossier, pas un taux
fin. Le SSH plus lent au froid (75 s à chaque cycle, contre 15 s au §11) n'est pas
expliqué : à mesurer à part avant de comparer des durées entre ces bases.

## 13. M4, 29/10/2026 soir : Quartz Extreme par défaut, chemin direct (base m4-qed-2910)

Tranche de contrôle du défaut final de Quartz Extreme (`docs/quartz-extreme.md`, P3) : le jeu
présente son échange par le noyau sans passer par le WindowServer. Base
`disks/tiger-endurance-m4-qed-2910.qcow2` : clone du disque quotidien, kext et plugin du commit
`c792464` installés sans `QE` (personnalité « auto »), QE allumé par l'hôte (`qe=on`, posé par
`run_tiger.sh` sur Darwin:arm64), lecture seule, `qemu-img check` sans erreur avant et après.
QEMU reconstruit le 29/10 à 19 h (`QGPU_CAP_QE_DEFAULT`), défauts du lanceur, SMP 2, 768 Mio,
sans fenêtre, deux instances. Pilotage : `bench/endurance/m4-2910-qed/suite.py` (non versionné).

| Campagne | Démarrages | Incidents | Borne haute (Wilson 95 %) | SSH médian (min–max) | Charge hôte max |
|---|---:|---:|---:|---|---:|
| `m4-2910-qed-reboots` (`--mode reboot`) | 30 | 0 | 11,4 % | 20 s (15–21) | 3,3 |
| `m4-2910-qed-jeux` (`mb,zen,ut,d3`, en fenêtre) | 18 (2 froids, 16 reboots) | 0 | 17,6 % | 20 s (15–35) | 4,4 |

| Jeu | Cycles sains | Images par cycle (médiane) |
|---|---:|---:|
| DOOM 3 | 4/4 | 22 519 |
| Marble Blast | 4/4 | 21 887 |
| UT2004 | 4/4 | 9 513 |
| Zenerchi | 4/4 | 40 961 |

**48 démarrages et 16 cycles de jeu, aucun gel, aucune panique.** Avec le §12, Quartz
Extreme cumule sur le M4 156 démarrages et 32 cycles de jeu en fenêtre sans incident. Plus
d'images par cycle qu'au §12 (Zenerchi 40 961 contre 35 468, DOOM 3 22 519 contre 20 763) :
le jeu n'attend plus le WindowServer. La VM quotidienne a reçu le même kext et le même plugin
le 29/10 à 21 h (QE actif, « recommandé par l'hôte »).

## 14. PC Linux, 30/10/2026 soir : Quartz Extreme (base pc-qe-3010)

Tranche de contrôle de Quartz Extreme sur le PC x86-64, avant de l'allumer par défaut
(`docs/quartz-extreme.md`, journal du 30/10). Base `disks/tiger-endurance-pc-qe-3010.qcow2` :
clone du disque quotidien du PC, kext (curseur contourné) et plugin (`pomppc_qe_same`) du
commit `f01d2d7`, plugin GA, installés depuis le job `prebuilt` ; lecture seule, `qemu-img check`
sans erreur avant et après. `QE=1 QEMU_FAST=1` (binaire rapide du 30/10, 13 h 14), défauts du
lanceur, SMP 2, 768 Mio, deux instances. Pilotage : `bench/endurance/pc-qe-3010.sh` (non versionné).

| Campagne | Démarrages | Incidents | Borne haute (Wilson 95 %) | SSH médian (min–max) | Charge hôte max |
|---|---:|---:|---:|---|---:|
| `pc-3010-qe-reboots` (`--mode reboot`) | 30 | 0 | 11,4 % | 20 s (20–45) | 3,3 |
| `pc-3010-qe-jeux` (`mb,zen,ut,d3`, en fenêtre) | 18 (2 froids, 16 reboots) | 0 | 17,6 % | 20 s (15–51) | 4,3 |

| Jeu | Cycles sains | Images par cycle (médiane) |
|---|---:|---:|
| DOOM 3 | 4/4 | 9 224 |
| Marble Blast | 4/4 | 17 674 |
| UT2004 | 4/4 | 4 499 |
| Zenerchi | 4/4 | 22 977 |

**48 démarrages et 16 cycles de jeu, aucun gel, aucune panique** : même niveau de preuve que
le §13 du M4. Moins d'images par cycle que sur le M4 : le PC émule plus lentement
(`docs/vitesse-doom3-x86.md`). QE est allumé par défaut sur Linux x86-64 le 30/10 au soir.

## 15. PC Linux, 31/10/2026 matin : zone froide par défaut (base pc-qe-3010)

Tranche de contrôle de `x-tcg-cold` (tcg/0056, `docs/vitesse-doom3-x86.md` §23), allumé par
défaut sur Linux x86-64 le 31/10. Même base que le §14 (`disks/tiger-endurance-pc-qe-3010.qcow2`,
lecture seule, `qemu-img check` propre avant et après), `QEMU_FAST=1` : binaire rapide reconstruit
le 31/10 à 2 h 43 (profil PGO réentraîné, zone froide comprise), défauts du lanceur (QE, zone
froide), SMP 2, deux instances. Pilotage : `bench/cold-3110/chaine4.sh` (non versionné).

| Campagne | Démarrages | Incidents | Borne haute (Wilson 95 %) | SSH médian (min–max) | Charge hôte max |
|---|---:|---:|---:|---|---:|
| `pc-3110-cold-jeux` (`mb,zen,ut,d3`, en fenêtre) | 10 (2 froids, 8 reboots) | 0 | 27,8 % | 20 s (15–35) | 4,1 |

| Jeu | Cycles sains | Images par cycle (médiane) |
|---|---:|---:|
| DOOM 3 | 2/2 | 10 211 |
| Marble Blast | 2/2 | 18 715 |
| UT2004 | 2/2 | 4 540 |
| Zenerchi | 2/2 | 23 112 |

Colin McRae, où la zone froide avait gelé l'invité une fois le 28/10, n'est pas piloté par
l'endurance : il reste dans ses menus. Il a donc été rejoué par la matrice, **en course** (01/11 :
la fenêtre de mesure de ces parties tombait sur la transition d'avant la course,
`vitesse-doom3-x86.md` §25 ; le décompte des gels n'en dépend pas). Avec la
zone froide, il compte 20 parties pilotées, dont 6 cold de la chasse et 8 de l'A/B du profil PGO,
zone froide dans les deux bras. Bilan : **1 gel en 20 parties, aucun dans les 17 qui ont suivi
le gel**.

## 16. M4, nuit du 01 au 02/11 : bundle `20261101-ombre` et arrêt du banc

Base fraîche `disks/tiger-endurance-m4-ombre-0111n.qcow2`, clone APFS de la quotidienne
arrêtée, sous verrou, ensuite mise en lecture seule. Kext du 01/11, plugin `20261101-ombre`
et GA ; noyau 10.4.11 copié dans `bench/endurance/invite-10.4.11-nuit/`.
Provenance : `bench/endurance/base-ombre-0111n.json`.

[A] `m4-ombre-0111n-dem`, 22 h 57–23 h 05 : **10 démarrages à froid, 0 incident**,
une instance, défauts du lanceur, QEMU de 22 h 31 (`977c844cd5d8b18b`). SSH à 15 s dans
chaque cycle ; charge max 4,7. Borne haute d'incident Wilson à 95 % : **27,8 %**.
Le début tourne avec un autre agent actif sur l'hôte ; aucun A/B de vitesse n'en est tiré.

**Défaut du banc reproduit à l'arrêt de la phase de jeu suivante.** `lance_instances` attendait
l'écart entre départs avant d'entrer dans son `try`, même avec une seule instance. Un Ctrl-C
pendant ces 60 s terminait le processus principal (`KeyboardInterrupt`), sans laisser le
`finally` du travailleur fermer sa VM. Instance résiduelle fermée par ssh (`shutdown -h now`),
sans toucher au disque quotidien ni supprimer de verrou. Journaux de ce premier essai :
`.run/endurance-nuit-0111.log`, `bench/endurance/m4-ombre-0111n-jeux/` ; aucun cycle de jeu
achevé n'est revendiqué pour cet essai.

**Corrigé** : protéger aussi les lancements et leur échelonnement, attendre seulement entre
deux départs, signaler l'arrêt aux travailleurs actifs et joindre tous ceux qui ont réellement
démarré, y compris en cas d'échec de lancement. Quatre tests hors VM passent.
Contrôle réel `m4-ombre-0111n-interruption` : deux instances prévues, Ctrl-C envoyé après
5 s pendant l'échelonnement ; seule la première démarre, finit son cycle et rend la main,
code 0, **aucun QEMU résiduel**. Journal `bench/endurance/interruption-0111n-validation.log`.

[A] `m4-ombre-0111n-jeux-corr`, 23 h 11–23 h 36 : **5 démarrages (1 froid, 4 reboots)
et 4 cycles de jeu, aucun incident**, binaire de 23 h 07 (`b8921ddf205e6b22`), correctif de
contrat de `POLLNS` compilé et toujours éteint. SSH médian 20 s (15–20), charge max 4,6.
Borne haute d'incident Wilson à 95 % : 43,4 % pour les démarrages, 49,0 % pour les jeux.

| jeu | cycles sains | images du cycle |
|---|---:|---:|
| mb | 1/1 | 25 557 |
| zen | 1/1 | 43 401 |
| ut | 1/1 | 10 405 |
| d3 | 1/1 | 22 723 |

Le cinquième démarrage est celui effectué après le dernier jeu avant la clôture du banc.
Avec les dix froids précédents : **15 démarrages de contrôle et 4 cycles de jeu sains** ;
les contrôles d'interruption restent séparés de ces totaux. Le disque de base reste sans
erreur à `qemu-img check` (`bench/endurance/base-ombre-0111n-check.txt`).

Les campagnes de contrôle d'interruption et de jeux ont démarré sur les corrections du banc
encore non committées : leur rapport garde donc le HEAD de lancement `aca7459`. Le code
exécuté du banc est celui ensuite committé sous `04574f7` ; copie et empreinte dans
`source-precision.json` et `endurance-source-04574f7.py` de leurs dossiers. Ne pas attribuer
ces corrections au seul HEAD indiqué par le rapport.

## 17. M4, 02/11 au matin : contrôle final du binaire et de la restauration

[A — hôte] Même base immuable que le §16 ; binaire reconstruit à 1 h 58,
SHA-256 `8568ff593add448f6fbedf719213ab54aa58795291b09bec6cb9c0c9c6997da6`.
Contrat de 0058 corrigé et variante 0065 compilée, **tous deux éteints**.
Une instance, leviers du lanceur par défaut, banc sans frontal. Pilotage
`.run/nuit-fin-0211.sh`, journal `.run/nuit-fin-0211.log`.

- `m4-nuit-0211-fin-dem`, 4 h 50–5 h 28 : **50 démarrages froids, aucun incident**.
  SSH à 15 s sur les 50, charge hôte max 4,0 ; borne haute Wilson 95 % : 7,1 %.
- `m4-nuit-0211-fin-jeux`, 5 h 28–5 h 53 : **5 démarrages** (1 froid, 4 reboots)
  et **4 jeux sains**, SSH médian 20 s (15–20), charge max 2,8. Bornes hautes
  Wilson : 43,4 % pour les démarrages, 49,0 % pour les jeux.

| jeu | cycles sains | images |
|---|---:|---:|
| mb | 1/1 | 25 583 |
| zen | 1/1 | 45 785 |
| ut | 1/1 | 10 395 |
| d3 | 1/1 | 24 455 |

Fin de tranche : **55 démarrages et 4 jeux sans incident**, aucun QEMU résiduel,
base sans erreur à `qemu-img check` (`base-ombre-0211-fin-check.txt`). Avec le
§16, la nuit compte **70 démarrages de contrôle et 8 jeux sains**, répartis entre
les binaires qui y sont indiqués ; les interruptions volontaires ne sont pas
ajoutées à ces totaux. Ce n'est pas un A/B de vitesse.

**Défaut de restauration découvert ensuite.** `matab.sh --restore` annonçait la
VM relancée et SSH répondait, mais le frontal et QEMU ne survivaient pas à la
fin du groupe du lanceur. Sur le M4, `nohup` ne crée pas de session distincte.
Reproduction hors VM : les deux tests de `host_detach_test.py` échouent avant
correction (SID hérité), puis passent après, y compris quand le groupe parent
reçoit SIGTERM. Les arguments contenant espaces et caractères de shell restent
intacts. Journaux `.run/host-detach-{avant,apres}-0211.log`.

`host_detach` utilise désormais `os.setsid` puis `exec` sur l'hôte sans
`setsid(1)` ; `matab.sh` l'emploie avec une entrée standard fermée. Le chemin
Linux conserve l'utilitaire `setsid`. Restauration réelle contrôlée à 5 h 59 :
frontal dans son propre groupe, vivant après le départ du lanceur, QEMU et SSH
actifs. Noyau invité MD5 `def99c6e…`, kext chargé. Aucun verrou supprimé.

[A — hôte] **Contrôle prolongé jusqu'à 6 h 40** : frontal et QEMU vivants après
le départ du lanceur, SSH disponible, invité démarré depuis 42 minutes. Les 48
relevés de 6 h 04 à 6 h 40 ne voient aucun échec SSH ni disparition de processus
(`bench/endurance/restauration-finale-0211.jsonl`). Un seul QEMU à la clôture,
celui de la VM quotidienne sous ImGuiDock ; elle reste ouverte. Ce suivi n'ajoute
aucun démarrage aux totaux d'endurance ci-dessus.

## 18. PC Linux, 04/11 au matin : bundle `20261102-modes` (base pc-0411)

Tranche de contrôle du lot 0.4.2, décidée par l'utilisateur le 04/11 (`docs/etat-des-hotes.md` §2). Base
`disks/tiger-endurance-pc-0411.qcow2`, copiée du disque quotidien arrêté, en lecture seule, `qemu-img check` propre
avant et après. `QEMU_FAST=1` : binaire rapide du 04/11 à 1 h 34 (sha256 `aa043403de5f28e5`), défauts du lanceur,
SMP 2, deux instances, 10.4.11. Pilotage : `bench/endurance/pc-0411.sh` (non versionné).

| Campagne | Démarrages | Incidents | Borne haute (Wilson 95 %) | SSH médian (min–max) | Charge hôte max |
|---|---:|---:|---:|---|---:|
| `pc-0411-froid` | 30 froids | 0 | 11,4 % | 15 s (15–30) | 2,4 |
| `pc-0411-reboots` | 30 (2 froids, 28 reboots) | 0 | 11,4 % | 20 s (15–35) | 2,6 |
| `pc-0411-jeux` (`mb,zen,ut,d3`, en fenêtre) | 18 (2 froids, 16 reboots) | 0 | 17,6 % | 20 s (15–45) | 4,4 |
| **Total** | **78** | **0** | **4,7 %** | | |

| Jeu | Cycles sains | Images par cycle (médiane) |
|---|---:|---:|
| DOOM 3 | 4/4 | 9 398 |
| Marble Blast | 4/4 | 17 658 |
| UT2004 | 4/4 | 4 536 |
| Zenerchi | 4/4 | 22 871 |

Les 16 cycles de jeu donnent une borne haute de 19,4 % à eux seuls, 49 % par jeu : ils ne prouvent pas un taux, ils
écartent un défaut fréquent.

**Ce que cette tranche ne couvre pas.** Elle tourne sur le binaire rapide, pas sur le QEMU générique du paquet, et elle
ne pilote pas Colin McRae, resté dans ses menus (§15). Le QEMU du paquet a joué les cinq jeux dans l'A/B du 04/11
(`bench/tcg/ab/generique-imgui-0411-*`), sans campagne d'endurance.

## 19. PC Linux, 05/12 : QEMU 11.1.4 et plugin `20261105-ws-scissor` (base pc-0512)

Tranche de contrôle après le passage à QEMU 11.1.4 (`docs/qemu-11.1.4.md`). Base
`disks/tiger-endurance-pc-0512.qcow2`, copiée du disque quotidien arrêté, en lecture seule, `qemu-img check` propre
avant et après. `QEMU_FAST=1` : binaire rapide 11.1.4 réentraîné le 04/12 (sha256 `f5c3a86275f65fd9`), défauts du
lanceur, SMP 2, deux instances, 10.4.11. Pilotage : `bench/endurance/pc-0512.sh` (non versionné, copie de `pc-0411.sh`).
Le 05/12, de 9 h 51 à 11 h 18. [A] (mesure sur l'hôte.)

| Campagne | Démarrages | Incidents | Borne haute (Wilson 95 %) | SSH médian (min–max) |
|---|---:|---:|---:|---|
| `pc-0512-froid` | 30 froids | 0 | 11,4 % | 15 s (15–45) |
| `pc-0512-reboots` | 30 (2 froids, 28 reboots) | 0 | 11,4 % | 20 s (15–35) |
| `pc-0512-jeux` (`mb,zen,ut,d3`, en fenêtre) | 18 (2 froids, 16 reboots) | 0 | 17,6 % | 20 s (15–51) |
| **Total** | **78** | **0** | **4,7 %** | |

| Jeu | Cycles sains | Images par cycle (médiane) |
|---|---:|---:|
| DOOM 3 | 4/4 | 8 632 |
| Marble Blast | 4/4 | 16 493 |
| UT2004 | 4/4 | 4 203 |
| Zenerchi | 4/4 | 21 881 |

Même résultat qu'au §18 sur 11.1.2 : 0 incident sur 78 démarrages et 16 cycles de jeu. Les images par cycle sont
de 4 à 8 % sous celles du §18 ; ce n'est pas une mesure de vitesse (deux instances en parallèle, charge de l'hôte
jusqu'à 4,1), l'A/B au repos du 04/12 ne montre aucun écart prouvé.

**Ce que cette tranche ne couvre pas**, comme au §18 : le QEMU générique du paquet, et Colin McRae.

