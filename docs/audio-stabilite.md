# Audio Tiger : profil stable

Le carillon ImGuiDock est lu directement par l'hôte (NSSound sur macOS, PulseAudio sur
Linux depuis `StartupChimeLinux.cpp`). Il ne mesure pas la stabilité
du son de Tiger, qui passe par le périphérique Screamer, les DMA/IRQ PowerPC,
le mélangeur QEMU puis CoreAudio.

## Profil du lanceur

Sur macOS, `run_tiger.sh` utilise désormais par défaut :

```
coreaudio,id=snd0,timer-period=5000,out.frequency=44100,out.buffer-length=11610,out.buffer-count=8
```

Le timer demandé passe de 10 à 5 ms. Le nombre de tampons passe de 4 à 8,
soit une capacité nominale d'environ 93 ms au lieu de 46 ms à 44,1 kHz.
CoreAudio peut négocier une autre taille avec le périphérique réel : ces chiffres
ne sont pas une mesure du délai total. Davantage de réserve amortit les retards,
au prix d'une latence potentiellement supérieure ; elle ne répare pas à elle seule
une émulation durablement trop lente. Ni suréchantillonnage ni changement du volume.

Retour réversible aux paramètres audio QEMU précédents :

```sh
POMPPC_AUDIO_PROFILE=default ./run_tiger.sh
```

`POMPPC_AUDIO_PROFILE=stable` est le défaut ; `muet` (`-audiodev none`, Screamer gardé, pour
les bancs sans surveillance de `tools/endurance/`) s'y ajoute ; toute autre valeur est refusée.
Linux conserve son backend PulseAudio et ses réglages précédents. `NOSOUND=1`
reste disponible. Mac OS 9 n'est pas modifié par ce profil spécifique à Tiger.

## Correction Screamer

Le callback ignorait la quantité réellement acceptée par `AUD_write`, puis
retirait **tous** les échantillons demandés de la file. Une écriture partielle ou
nulle pouvait donc perdre du PCM et avancer indûment le compteur d'images audio (depuis le 29/09, ce compteur suit le DMA : voir « Saccades de DOOM 3 »).
Il n'avance désormais que de la quantité acceptée et conserve le reliquat.
Quand un fragment DMA différé est chargé et que la sortie a encore de la place,
il est transmis dans le même callback, sans attendre un nouveau tick.

`python3 tests/screamer_audio_test.py` compile la fonction réelle avec des sorties
audio/DMA simulées : écriture courte, écriture nulle, reprise sans perte ni
duplication, deux fragments consécutifs, file vide, sortie pleine, profils de
lanceur. L'ancien callback échoue sur l'écriture courte ; le nouveau passe.
Depuis le portage à QEMU 11.1.2 (02/10), le device écrit par `audio_be_write(s->audio_be, …)`
et règle le volume par `audio_be_set_volume_out_lr` ; les bouchons du test ont suivi le
07/10 (ils ne compilaient plus) et vérifient en plus que le PCM et le volume vont au backend
du device.
Cela prouve la correction de ces cas, pas que tous les craquements rapportés
étaient causés par eux. Le QEMU quotidien doit être reconstruit puis la VM relancée (fait le
27/09, ci-dessous ; le correctif est dans tous les binaires construits depuis).

Pour diagnostiquer une récidive, `trace-event audio_timer_delayed on` dans HMP
relève les ticks dépassant 1,5 fois la période demandée ; remettre `off` après
la mesure. Ces retards ne sont pas des compteurs de sous-alimentation CoreAudio.
Comparer au repos puis dans la même scène de jeu, sans autre banc lancé en
parallèle. La validation finale des craquements entendus reste une écoute sur
la sortie audio utilisée par l'utilisateur.

Contrôle du 27/09 : QEMU reconstruit (`bench/audio-stable-build.log`), profil
confirmé dans la ligne de commande de la VM, quatre lectures Cocoa dans Tiger
réussies et PCM stéréo 44,1 kHz enregistré (`bench/tiger-audio-stable.wav`).
Cette capture est prise **avant la sortie CoreAudio**, elle ne prouve pas
l'absence de craquements au haut-parleur. Pas de comparaison d'écoute A/B :
la session précédente avait été fermée avant le relevé initial.
Suite générale : 155 tests réussis, zéro échec, quatre ignorés ; les deux tests
frontend (`pointer_policy`, `startup_chime`) passent également.

## Saccades de DOOM 3 (29/09/2026)

**Symptôme.** Le son de DOOM 3 saccade ; les autres jeux, pas ou presque.

**Ce qui se passe pendant une saccade.** Relevé de Mars City (partie
`game/demo_mars_city1`, joueur immobile, VM quotidienne relancée, DOOM 3 premier
jeu lancé) avec l'instrumentation de `patches/screamer/essais/diag-saccades.patch` :

| Mesure | Valeur |
|---|---|
| tampons CoreAudio hôte vides | 0 |
| silence inséré par le Screamer | 0 trame |
| anneau PCM | plein, 8192 trames |
| écart max entre callbacks | 17,8 ms |
| doorbells synchrones qgpu | 0 |
| IOProc de DOOM 3 (`iotrace`) | 4096 trames, 4-6 ms, marge ≥ 72 ms, aucun saut de temps d'échantillon |
| PCM lu par le DMA | **~47 ms de zéros exacts toutes les 92,9 ms** |

Le PCM que le DMA lit dans l'invité contient 84,6 % de trames nulles, soit 776 trous
de 10 ms ou plus en 84 s. Chaque trou finit au début d'un tampon d'E/S du HAL
(`out_st` ≡ 192 mod 4096 dans `iotrace`, fin des trous à 4096k + 192) : c'est la
**seconde moitié de chaque tampon de 4096 trames** qui manque. DOOM 3 calcule et livre
bien ses tampons, et l'hôte joue bien ce qu'il reçoit : c'est l'invité qui efface.

**Mécanisme.** Apple02DBDMAAudio tire sa position de lecture du compteur de trames du
Screamer (registre 5, lu ≈ 11 fois par seconde : la tête d'effacement d'IOAudioEngine,
quatre passages par tour du tampon de 16384 trames ; `CMDPTR` n'est jamais lu).
Elle efface tout ce qui est derrière ce compteur. Deux fautes du Screamer décalaient
ce compteur du DMA :

1. il avançait à la **sortie** de l'anneau (vers `AUD_write`), 8192 trames derrière le
   DMA quand l'anneau est plein, soit exactement la moitié du tampon de Tiger ;
2. l'écriture de 0 que fait le pilote au démarrage du moteur, juste avant de lancer le
   DMA, était **ignorée** (`Unimplemented register write`) : le compteur gardait le
   compte de toutes les lectures depuis le démarrage de la machine.

« Derrière le compteur » tombait donc devant le DMA, à une distance qui dépend du
passé. Au premier jeu après le démarrage (compteur à 0), elle vaut exactement 8192
trames. La tête d'effacement balaie alors [DMA + 4096, DMA + 8192], là où le HAL
d'un client à tampon de 4096 trames vient d'écrire (`out_st` = `now_st` + ~4115). La part
détruite dépend de la phase entre le minuteur d'effacement et l'IOProc. Ces deux
horloges dérivent l'une par rapport à l'autre, si bien que les saccades vont et viennent.

**Pourquoi DOOM 3 et pas les autres.** DOOM 3 (et Prey, même moteur) fixe le tampon
d'E/S à 4096 trames (`setting frame size to: 4096` dans sa console, 32768 octets par
appel dans `iotrace`) et écrit donc 93 à 186 ms devant le DMA. Marble Blast garde le
défaut de 512 trames et écrit ~540 trames devant : hors de la zone effacée pour le
décalage de 8192. Il ne serait touché que pour certains décalages, après d'autres
sessions sans redémarrage. Prey saccade aussi quand il est lancé le premier :
33,7 % de trames nulles, 1694 trous en 164 s. Selon l'historique du compteur, un
lancement de DOOM 3 peut aussi s'en tirer : plein écran, deuxième jeu de la session,
0,1 %.

**Preuve du mécanisme.** Sans toucher au compteur, un anneau de 2048 trames
(`SCREAMER_RING=2048`, décalage ramené à 2048) supprime les trous : 0 trame nulle en
85 s. Avec l'ancien comportement (`SCREAMER_FC_ANCIEN=1 SCREAMER_FCW_IGNORE=1`), les trous
reviennent au premier jeu.

**Correctif** (`patches/screamer/screamer.c`) : le compteur avance dans
`screamer_tx_copy`, c'est-à-dire avec la lecture du DMA, comme sur le matériel dont la
FIFO ne tient que quelques trames ; l'écriture du registre 5 est acceptée. L'anneau
garde ses 8192 trames. Le relevé montre l'ordre : écriture de 0 au démarrage du moteur,
puis début du DMA, dans la même milliseconde.

**Après** (même binaire instrumenté, interrupteurs par défaut) :

| Partie | Trames nulles | Trous ≥ 10 ms | Silence inséré | Tampons hôte vides |
|---|---|---|---|---|
| DOOM 3 fenêtre, premier jeu après démarrage, 272 s | 0,2 % (passages à zéro) | 0 | 0 | 0 |
| DOOM 3 plein écran, premier jeu, 183 s | 0,0 % | 0 | 0 | 0 |
| Prey fenêtre, 204 s | 0,4 % | 3 (chargement) | 0 | 0 |
| Marble Blast fenêtre, 94 s | 0,0 % | 0 | 0 | 0 |

Des extraits de 20 s avant et après, pris dans la même scène, sont rangés dans
`bench/son-doom3/*.wav` pour l'écoute (hors dépôt).
`python3 tests/screamer_audio_test.py` vérifie les deux points ; l'ancien fichier
échoue au test. `tests/run-all.sh` : 162 OK, 0 échec.

**À part.** Il reste un arrêt de la boucle principale de QEMU : 186 ms à la fin de la
cinématique de DOOM 3, avec 0 doorbell synchrone dans la seconde. Il a été vu une fois
en 13 parties et a donné 8 tampons hôte vides, soit 93 ms de silence. Sa cause n'est
pas établie ; ce n'est pas la saccade.

**Outils.**

| Outil | Rôle |
|---|---|
| `tools/guest/jobs/iotrace/iotrace.c` | bibliothèque à insérer (`DYLD_INSERT_LIBRARIES`) qui enveloppe l'IOProc CoreAudio d'une application Tiger : durée, marge, sauts de temps d'échantillon |
| `tools/son/partie.py` | une partie pilotée depuis l'hôte (lanceur `tools/guest/jobs/iotrace/d3son.command` copié en `~/son/d3.command`) |
| `tools/son/resume.py`, `bilan.py`, `zpos.py` | lecture du journal `SCREAMER_DIAG` |
| `tools/son/pcm.py` | trous, creux et sauts du PCM (`SCREAMER_PCM`), extrait WAV |
| `tools/son/iot.py` | résumé d'`iotrace.csv` |

## Craquements iTunes et cadence du DMA (05/12/2026, PC)

[A] Sous Tiger 10.4.11, iTunes 6.0.4 lisant « Dark Dance » produit 303 coupures
stéréo d'au moins 4 ms dans 53,248 s de PCM QEMU, soit 4,072 s hors silence final.
La sortie PipeWire reproduit 146 des 147 coupures à 0,414 ms près, à part le
préfixe silencieux de sa capture. Avec le visualiseur confirmé actif, une
prise instrumentée attribue les 49 coupures (619,82 ms sur 26,912 s) aux zéros
lus par le DMA en mémoire invitée, aux mêmes positions et durées à la trame
près. Screamer n'insère aucun silence pendant cette prise. Le compteur de
trames suit le DMA et sa remise à zéro est effective. Sur un passage commun
du morceau, les prises donnent 82 coupures avec visualiseur et zéro sans.
Une salve se produit aussi sans visualiseur, avant ce passage.

[A] La trace simultanée d'iTunes retrouve, dans une prise de démarrage, 25
trous sur 27 dont le début précède exactement de 512 trames un saut positif
de `out_st`. Vingt et un trous finissent exactement au `out_st` d'après-saut.
Les callbacks d'après-saut appariés gardent entre 6,593 et 12,403 ms de marge.
Cette trace mesure les temps et les positions de l'IOProc, sans mesurer le
contenu du tampon qu'il produit.

[B] Pour Tiger 10.4.11 PowerPC, le pilote date le tour du tampon à l'IRQ DMA
et lit le compteur de trames modulo 16 384. Le calcul du délai du watchdog
prend l'horodatage du dernier tour, la position cible, l'intervalle par trame
et une marge. Quand il doit traiter un tampon absent, son rappel appelle le
traitement de sortie sans données client, avance d'un tampon et réarme le
délai. [Publication Apple 10.4.11 PowerPC](https://github.com/apple-oss-distributions/distribution-macOS/tree/mac-os-x-10411ppc),
[AppleOnboardAudio `d4c5dd0`, pilote DMA](https://github.com/apple-oss-distributions/AppleOnboardAudio/blob/d4c5dd020751c2a95033d8263e5afb5612f673bf/AppleLegacyAudio/AppleDBDMAAudio/Apple02DBDMAAudioDMAEngine.cpp#L40),
[IOAudioFamily `72cd55b`, calcul du délai](https://github.com/apple-oss-distributions/IOAudioFamily/blob/72cd55bec4a0b76538a331bde5991c7ca808b692/IOAudioEngine.cpp#L1899),
[traitement du watchdog](https://github.com/apple-oss-distributions/IOAudioFamily/blob/72cd55bec4a0b76538a331bde5991c7ca808b692/IOAudioEngineUserClient.cpp#L1520).

[F] Une IRQ avancée peut déplacer l'estimation temporelle du HAL et déclencher
le watchdog trop tôt. Les salves mesurées et les sources Apple donnent des
indices distincts pour cette hypothèse. Il manque un relevé des rappels du
watchdog avec leur échéance, leur position PCM et l'IRQ correspondante pour
attribuer les zéros à ce chemin dans iTunes.

[A] Essais instrumentés, QEMU 11.1.4, PC, disque quotidien. À 44,1 kHz, un tour
de 16 384 trames dure nominalement 371,519 ms.

| Réglage | Première IRQ après remise à zéro | Intervalles IRQ suivants, min./médiane/max. | PCM et trace iTunes |
|---|---:|---:|---|
| Anneau 8 192, timer audio 10 ms | 186,817 ms | 360,826 / 371,077 / 381,781 ms | 31 coupures en 104,192 s, toutes au démarrage |
| Anneau 2 048, même timer | 323,769 ms | 360,815 / 371,121 / 382,088 ms | 33 coupures en 102,411 s, dont un saut tardif exactement égal au trou DMA de 525 trames |
| Anneau 8 192 prérempli de silence, même timer | 367,517 ms | 360,792 / 371,076 / 382,001 ms | 610 coupures en 92,971 s, dont 536 après 10 s |
| Anneau 8 192, timer audio ramené à 1 ms | 185,935 ms | 361,937 / 373,116 / 374,604 ms | 528 coupures en 160,757 s, dont 491 après 10 s |
| Horloge DMA indépendante, anneau 8 192, timer audio 10 ms | 372,386 ms | 370,605 / 371,518 / 372,491 ms | Aucune coupure en 76,437 s, trois trames stéréo nulles isolées |

Réduire l'anneau décale la première IRQ et laisse des coupures. L'amorçage
silencieux rapproche cette IRQ de la durée d'un tour et rend les coupures
récurrentes. Dans cet essai aggravé, les 38 salves suivent exactement les 38
tours courts de moins de 366 ms. L'association n'est pas systématique dans
les prises sans amorçage. Le timer audio à 1 ms laisse des tours courts. Les
58 tours courts de cet essai correspondent tous à 15 994 trames acceptées par
le mélangeur, environ 34 groupes de 470,4 trames à 44,1 kHz. Un relevé direct
ultérieur par `pw-top` donne 256 trames à 48 kHz pour la sortie active, soit
235,2 trames à 44,1 kHz. Les groupes de 470,4 équivalent à deux de ces quanta.
Le quantum des premières prises n'a pas été mesuré. Une prise par réglage ne
suffit pas à établir un effet moyen du timer ou de la taille de l'anneau.

Le correctif dans `patches/screamer/screamer.c` et `.h` sépare l'avancement du
DMA de la demande du backend. Le crédit de lecture est calculé à partir du
temps virtuel écoulé et de la fréquence du périphérique. Un timer DMA de 1 ms
relance les transferts différés. L'anneau de 8 192 trames absorbe les demandes
par blocs du backend audio. Dans la prise du prototype avec les animations,
les 205 intervalles IRQ couvrent chacun 16 384 trames et leur médiane atteint
371,518 ms. Le PCM accepté reste livré par blocs, mais le WAV ne contient
aucun silence d'au moins 1 ms. iTunes ne signale qu'un saut initial, au moment
de l'activation du visualiseur, puis aucun sur la suite. [A] L'utilisateur
confirme le résultat à l'écoute. Le binaire rapide du PC a été reconstruit
avec le correctif. Une prise du **binaire rapide de production**, sans instrumentation
ni réglage audio spécial, donne ensuite **81,483 s à 44,1 kHz sans silence
d'au moins 1 ms**, maximum une trame stéréo nulle isolée, animations actives
(`itunes-production-playing.wav`, `production-pcm.txt`). Le harnais donne
358 tests OK, zéro échec, sept ignorés ; `screamer_clock_test.py` éprouve le
crédit temporel, les IRQ malgré les demandes hôte par blocs, la pause/reprise,
la pression de l'anneau et l'absence de dérive d'arrondi. La validation sur
M4 reste à faire.

Captures WAV, journaux de diagnostic, CSV iTunes et relevé `pw-top` dans
`bench/coreimage-0512/`. Rapport et scripts reproductibles dans
`bench/coreimage-0512/audio-analysis/`. Sources Apple épinglées conservées
localement dans `bench/coreimage-0512/sources/audio/`.

Recette jeux du lot : mb/zen/d3/ut en fenêtre, images justes et zéro repli.
CMR : 81,7 ms/image et zéro repli ; son rejeu d'image est bloqué par le
changement de version NVIDIA en séance (module/bibliothèques incompatibles).
Voir `docs/chantiers/coreimage.md`, section « Recette du lot intégré ».
