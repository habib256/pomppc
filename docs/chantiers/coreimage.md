# Core Image sous Tiger

Chantier ouvert sur le PC le 05/12/2026, à la demande de l'utilisateur.
Le statut « Core Image : géré » dans Informations Système n'est pas une preuve
de calcul des filtres sur le GPU. Les animations iTunes et leurs craquements
audio font aussi partie des essais demandés pendant ce chantier.

## État de l’implémentation

[A] PC, 05/12, plugin `20261205-coreimage-r2` : calcul GPU automatique par les
API publiques CGL **et Quartz**, avec l’identité de compatibilité NVIDIA
demandée par l’utilisateur. Programmes ARB natifs, seize images/huit
coordonnées, pbuffers RGBA8 avec conservation et import comme textures.
Aucun framework système modifié ; aucune option privée injectée.
Le chemin accéléré requiert Quartz Extreme et les capacités annoncées par
le backend GL ; sans elles, le nom reste POMPPC et Tiger garde sa sélection logicielle.
La parité M4 reste à éprouver avant installation sur cet hôte.

## Banc et sources

`guest/gltest/citest.m` utilise les API du **SDK 10.4u**, compilées avec gcc-4.0
dans Tiger 10.4.11 (8S165). Il dessine un motif opaque asymétrique en ARGB8,
puis applique identité, `CIColorInvert`, `CISepiaTone`, `CIGaussianBlur` ou
`CISourceOverCompositing` (source prémultipliée à alpha variable sur fond
opaque). Trois modes : bitmap Quartz logiciel explicite (`cpu`), contexte
CGL (`gl`) et bitmap Quartz à sélection automatique (`quartz`). Les sorties PPM ont le même ordre de lignes ;
aucun retournement automatique n'est autorisé dans le comparateur.

```sh
set -e
tools/guest/jobs/stage.sh coreimage /tmp/ci
printf '1\n' > /tmp/ci/screen-mask
DEVDISK=disks/tiger-dev.raw python3 tools/guest/devloop.py run /tmp/ci --timeout 1200
cat bench/devloop/last/out/status.csv
for mode in gl quartz; do
    for scene in identity invert sepia blur composite; do
        tolerance=1
        case "$scene" in identity|invert) tolerance=0 ;; esac
        python3 tools/gl/cicmp.py "bench/devloop/last/out/cpu-$scene.ppm" \
            "bench/devloop/last/out/$mode-$scene.ppm" --max-diff "$tolerance"
    done
done
```

Les sondes de pbuffers et de mappings se relancent séparément :

```sh
tools/guest/jobs/stage.sh coreimage-pbuffers /tmp/ci-pbuffers
DEVDISK=disks/tiger-dev.raw python3 tools/guest/devloop.py run /tmp/ci-pbuffers --timeout 300
cat bench/devloop/last/out/status.csv
```

La VM de développement doit être démarrée en bureau et son relais GUI actif.
Le job ne remplace pas le plugin installé. Son succès indique seulement que
les appels ont abouti et produit des fichiers : **comparer les cinq images dans les deux modes accélérés**
et lire les traces du plugin pour qualifier le moteur réellement employé.
Le comparateur rend un échec au moindre octet différent par défaut, et un
statut distinct pour un fichier invalide ou absent. `status.csv` conserve
les retours de chaque processus, même avec un ancien agent de VM qui ne les
transmet pas à `devloop.py`.

Sources consultées avec **Scrapling 0.5.2 en mode furtif**, installé dans
`~/src/scrapling` le 05/12 ; copies hors Git dans `bench/coreimage-0512/sources/` :

- [B] [Apple ADC, Developing with Core Image, 1er juin 2005](https://web.archive.org/web/20060207232257/http://developer.apple.com/macosx/coreimage.html) : les noyaux peuvent s'exécuter sur AltiVec ou sur le GPU.
- [B] [Apple, QTCarbonCoreImage101, 2006](https://leopard-adc.pepas.com/samplecode/QTCarbonCoreImage101/index.html), minimum Tiger 10.4.4 : `CIDraw.m` emploie `contextWithCGLContext:pixelFormat:options:` et `drawImage:inRect:fromRect:`.
- [B] [Référence CIImage](https://leopard-adc.pepas.com/documentation/GraphicsImaging/Reference/QuartzCoreFramework/Classes/CIImage_Class/Reference/Reference.html) : `imageWithBitmapData:bytesPerRow:size:format:colorSpace:` existe dès 10.4 ; les données doivent être prémultipliées.
- [B] [Apple HT1582](https://web.archive.org/web/20120319172837/http://support.apple.com/kb/HT1582?viewlocale=en_US) : l'ondulation d'un widget Dashboard est un témoin Core Image ; le cube de changement d'utilisateur relève de Quartz Extreme.

## Premier relevé : deux barrières distinctes

[A] Avec le plugin `20261205-pixelzoom`, les quatre images CGL sont identiques
au témoin CPU après normalisation de l'ordre des lignes. Mais la trace ne
contient aucun programme de fragments : Core Image calcule sur le CPU puis
dessine une texture 2D sur qgpu. Preuves : `bench/coreimage-0512/initial/`.

[C] Le binaire `/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore`
de Tiger 10.4.11 (SHA-256 `b195f7a7e5a16c128d78755ea85afe3567a604dd2420b9cdc89e8232bca4a20f`)
contient le code Core Image. Désassemblages avec `tools/re/ppcanno.py`, rangés
dans `bench/coreimage-0512/re/` :

- `_renderer_id_from_gl`, `0x94399b70`, et `_renderer_names`, `0x944d1498`,
  classent les renderers connus. L'identifiant POMPPC `0x27748` reste dans la
  classe inconnue, de score **0** (`_fe_accel_get`, cas 9, table `0x944d1680`).
- `-[CIOpenGLContextImpl createAccelContext]`, `0x94399268`, impose
  `required_speed=15` par défaut, ou 5 si l'option publique logiciel est
  explicitement fausse. `_fe_context_gl_new` rejette le score insuffisant.
- `_accel_load_screen_info`, `0x943758c0`, exige d'abord
  `GL_APPLE_client_storage` et `GL_EXT_texture_rectangle` (table à
  `0x944d15b8`). Il relève séparément les programmes ARB et les pixels float :
  **l'absence de `GL_APPLE_float_pixels` n'est pas le premier refus observé**.

Pour explorer la suite sans déguiser le renderer ni modifier les préférences
système, la sonde accepte `CITEST_REQUIRED_SPEED=0`. Pour le job, placer un
fichier `required-speed` contenant `0` dans son dossier assemblé. C'est une
option privée de diagnostic, pas une activation générale de Core Image.

[A] Avec ce seuil abaissé, avant correction : aucune image dessinée, malgré
un retour normal des API ; message Core Image « ROI is not tilable ».
`GL_MAX_VIEWPORT_DIMS` vaut 4096×4096, mais
`GL_MAX_RECTANGLE_TEXTURE_SIZE` vaut **0**, en entier comme en flottant.
Le relevé gdb montre également des dimensions nulles dans la structure interne.
Preuves : `bench/coreimage-0512/speed0/` et relevés suivants.

[C] La configuration GLEngine expose cette requête publique au **u32 +0xe8**
([table existante](../re/capacites-glengine.md)), tandis que le plugin ne
renseignait que le **u16 +0xc0**. Le correctif publie la même borne à +0xe8,
sans modifier le protocole. [A] `rect` échoue avant (limite 0), puis `rect` et
`rectfp` passent après (2048 dans les trois types),
`bench/coreimage-0512/rectlimit/`. Les quatre filtres en mode normal restent
identiques au témoin CPU à l’octet. **Le mode `required_speed=0` reste sans
dessin avec « ROI is not tilable »** : ce correctif ne suffit pas à activer
Core Image. Le relevé suivant confirme des dimensions internes de 2048×2048,
mais un **budget mémoire de tuile nul** (`_fe_tree_node_push_ROI`, comparaison
à `0x9441b890`). Le refus vient de cette borne mémoire, avant chargement
des textures. Le format hors écran a un masque nul, même avec écran demandé ;
`_fe_cgl_total_vram` appelle `CGLQueryRendererInfo(0)`, erreur 10006, et rend 0.
Preuves : `bench/coreimage-0512/re/vram-zero-mask.txt` et
`bench/coreimage-0512/re/roi-zero-budget.txt`. Les scènes `gltest rect` et `rectfp` vérifient
désormais que les trois lectures entière, flottante et double sont positives
et égales quand l'extension est annoncée.

La sonde accepte aussi `CITEST_NULL_PIXELFORMAT=1` (pour le job, fichier
`null-pixelformat` contenant `1`) : le chemin CGLS de Tiger
emploie alors 64 Mio et dépasse cette barrière. [A] Le filtre invert rend les
pixels CPU exacts, mais annonce « fragment program failed to compile » puis
« falling back to software ». [C] `_fe_gl_load_programs` à `0x943ffd78` lit
`GL_PROGRAM_NATIVE_INSTRUCTIONS_ARB` ; la réponse nulle de `pp_getinfo`,
encore délégué au pilote logiciel Apple, provoque ce refus. Il faut étendre
le protocole pour rapporter les statistiques réelles du compilateur hôte,
et compiler à cette requête si nécessaire, avant le premier dessin.
Ne pas remplacer ce zéro par une valeur inventée.

## iTunes et son

[A] Dix MP3 Kevin MacLeod, sous CC BY 4.0, ont été importés dans **iTunes 6.0.4**
de la VM quotidienne, liste **POMPPC — tests visuels** : 30 min 08 s. Sources,
crédits et traitements dans `~/Music/POMPPC tests/music/MANIFESTE.md` dans
l'invité ; copie hôte `bench/coreimage-0512/music/`. Les dix fichiers ont été
décodés intégralement avec FFmpeg avant import. Ils ne sont pas versionnés.

[A] « Animations iTunes » fonctionne avec cette liste. Le profil de cinq
secondes contient du dessin QuickDraw et aucune fonction Core Image ; ce
prélèvement ne prouve pas l'absence de tout chemin Core Image. Capture et
profil : `bench/coreimage-0512/itunes-01.ppm`, `itunes-sample.txt`.
[B] [SoundSpectrum](https://www.soundspectrum.com/news.html) documente la
licence du visualiseur G-Force à Apple dès 2001 ; l'intégration de compositions
Quartz Composer dans iTunes est présentée comme une nouveauté de Leopard
dans la session Apple WWDC 2007 n°606. Ne pas confondre ces versions avec
l'économiseur « iTunes Artwork » déjà corrigé par `glPixelZoom`.

[A] Craquements signalés par l'utilisateur et capturés sur le PC. Les 49
coupures de la prise instrumentée avec visualiseur (619,82 ms en 26,912 s)
correspondent à l'échantillon près aux zéros lus en mémoire invitée par le DMA.
Sur un extrait commun de « Dark Dance », les prises montrent 82 coupures avec
visualiseur et zéro sans. Une salve se produit aussi sans visualiseur, avant
cet extrait.

[A] La cadence DMA calée sur les demandes du backend donnait des tours de
360,826 à 381,781 ms pour 16 384 trames à 44,1 kHz. Un timer DMA indépendant
de 1 ms, avec crédit calculé à partir du temps virtuel, ramène ces tours entre
370,605 et 372,491 ms. Le prototype donne 76,437 s de PCM sans coupure et
l'utilisateur confirme que le son est propre. Le correctif est intégré au
Screamer et le binaire rapide est reconstruit. Sa prise de production donne
81,483 s sans silence d’au moins 1 ms, animations actives. Les essais, les sources Apple
épinglées et l'hypothèse encore ouverte du watchdog sont détaillés dans
[Audio Tiger](../audio-stabilite.md#craquements-itunes-et-cadence-du-dma-05122026-pc).

## Recette du lot intégré

[A] QEMU 11.1.4 référence et rapide PGO reconstruits sur le PC ; 358 tests OK,
zéro échec, sept ignorés. Les quatre tests du comparateur PPM passent ; le
job final `1796478241195` produit les huit images et les quatre comparaisons
CPU/CGL exactes (`bench/coreimage-0512/final-probe/`). Cela reste une preuve
de pixels, pas de calcul des filtres sur le GPU.

La matrice avant est limitée à mb/zen en fenêtre (`coreimage-0512-avant`),
avec mb vert et zen au-dessus de son seuil (8,1 ms). Une autre VM, suspendue,
était présente : ce n'est pas un A/B de vitesse au repos. Le tour après,
`bench/matrice/coreimage-0512-apres`, tourne avec une seule VM, sans compilation.
Les quatre jeux en fenêtre passent les preuves d'image et ne font aucun repli.
La fenêtre temporelle détectée pour Doom 3 ne représente pas tout le palier
ultérieur : ses 27,8 ms/image ne constituent pas une mesure de vitesse comparable
aux parties historiques. Aucun gain de vitesse n'est revendiqué par ce lot.

[A] Colin McRae a été repris après un passage interactif de l'utilisateur,
puis mesure automatique immobile au départ : **81,7 ms/image, zéro repli**.
Sa preuve d'image reste ouverte : `qgpu_replay` échoue à initialiser OpenGL.
Le journal APT montre une mise à jour NVIDIA entre **18 h 33 min 46 s et
18 h 39 min 33 s** : module chargé **595.99.02**, bibliothèques installées
**595.112.07** (`nvidia-smi` : driver/library version mismatch). Les quatre
premiers rejeux avaient passé avant cette mise à jour (journal
`bench/coreimage-0512/matrice-apres.log`). Une réanalyse après la mise à jour
échoue sur tous les jeux dès l'initialisation : le tableau courant est donc
rouge, sans invalider les preuves antérieures conservées dans le journal.
Après redémarrage du **PC hôte**, relancer seulement :

```sh
python3 tools/matrice/matrice.py --analyse bench/matrice/coreimage-0512-apres
```

Les vidages et captures sont conservés ; aucune nouvelle partie n'est
nécessaire pour cette preuve. La VM quotidienne reste démarrée sur son
processus QEMU existant, qui conserve les anciennes bibliothèques en mémoire.

## Deuxième séance du 05/12 : statistiques et surfaces intermédiaires

[A] Après redémarrage du PC, le rejeu de `coreimage-0512-apres` passe sur les
cinq jeux, y compris CMR. Le module et les bibliothèques NVIDIA sont tous
deux en 595.112.07. Cela clôt le rejeu interrompu, pas une mesure de vitesse.

Le protocole ajoute `QGPU_CAP_PROG_GETINFO` et `PROG_GETINFO` : un compteur
u32 BE du programme ARB compilé par le backend, sans écriture sur erreur.
Le plugin compile dès la première requête, avant tout dessin. La scène
`arbinfo` vérifie les comptes, leur stabilité et le remplacement ALU → TEX,
puis les pixels rouge et vert. [A] Elle passe dans Tiger ; le banc natif
passe sur le GPU NVIDIA et contrôle aussi les refus et les bornes.

[A] `bench/coreimage-proginfo-0512/stats` : avec les options diagnostiques
`required_speed=0` et `pixelFormat=NULL`, identité et inversion sont exactes
au CPU ; sépia diffère au plus de 1 par composante. Le flou ne dessine rien.
Les sources réellement capturées (`trace-null/dump`) utilisent **texture[8]
et texture[9]**, avec les coordonnées 0..5 : ce n'est pas un défaut lexical.
L'extension `QGPU_CAP_ARB16` porte ces unités d'image par les clés déjà
utilisées pour GLSL, sans augmenter les huit coordonnées. [A] Le banc natif
NVIDIA vérifie les images 9/15 et la désactivation/changement de cible,
y compris avec GLSL désactivé. La recette invitée est décrite plus bas.

[C] Le masque GLI est `pixelFormat+0x30`, mais CGL force le masque public à
zéro pour le format hors écran, même avec un écran demandé. Le plugin
publie désormais le masque réel reçu de GLEngine, restreint par la demande.
La sonde `CITEST_SCREEN_MASK=1` choisit un format accéléré lié à l'écran,
puis une destination bitmap via `CGLSetOffScreen`. [A] Dans `context/`,
masque 1 avant/après création, renderer POMPPC accéléré et VRAM 64 Mio ;
identité/inversion/sépia franchissent les barrières précédentes sans
`pixelFormat=NULL`. Le flou reste bloqué par ses surfaces intermédiaires.

[C] Deux refus de pbuffer établis : GLDriver rejette l'attribut de choix 90 ;
`glsAssignDrawable` de libGLSystem rejette l'attachement 90 par 10010
(`0x980db0c0..0x980db0d8`). SHA-256 de libGLSystem :
`e38381a96b9c993e343048bd5e6b12e4f3dc1be01c4a306182bdf599afe4cc6b`.
Le bit public 0x2000, auparavant nommé RI_WINDOW dans le plugin, est en
réalité le bit PBuffer (le bit fenêtre est 1). Sans Quartz Extreme,
le kext refuse de plus le client de surface IOKit avant l'attachement.
La sonde `pbuffertest.c` contrôle les retours API et les pixels A → B → A,
puis la lecture des deux pbuffers comme textures. Son mode diagnostique
`PBTEST_DIAG_NO_PBUFFER_ATTR=1` omet l'attribut 90, sans prétendre prouver
la sélection publique.

[C] Sélection automatique : score POMPPC inconnu 0 ; seuil CGL 15, seuil
Quartz automatique 75. L'option publique logiciel explicitement fausse
abaisse le seuil à 5. Aucun de ces réglages ne reconnaît POMPPC. Les essais
avec `required_speed=0` ne prouvent donc toujours pas l'activation dans les
applications système.

L'étude [Identité du renderer Core Image](../re/coreimage-renderer.md) décrit
la table interne et l'alias de compatibilité demandé par l'utilisateur :
`NVIDIA GeForce 6800 (POMPPC qgpu compatibility)`. Le nom change seulement
si les capacités nécessaires sont présentes ; l'identifiant de routage
GLI/CGL reste POMPPC. `POMPPC_GL_CI_COMPAT=0` permet le témoin sans alias.
La recette automatique sans `required_speed` est décrite plus bas.

[A] Première recette avec alias, `bench/coreimage-proginfo-0512/alias` :
`arbtex9` passe, y compris sampler 9 avec coordonnée 0 interpolée et changement
de liaison. Sans option privée, CGL identité/inversion sont exactes et sépia
reste à écart maximal 1. Le flou et Quartz restent faux à cette étape :
attachement pbuffer refusé, donc ne pas confondre retours API à zéro et rendu.

[A] `surfaces/` : la sonde IOKit `pbuffersurfacetest.c` passe les mappings
réels, initialisation à zéro, alias en lecture seule, isolation entre tâches,
refus d'un double propriétaire, générations après resize, fermeture et
réutilisation du SID, bornes et quota de 64 entrées puis récupération.
[A] `pbuffer-diagnostic/` localise le refus à `IOConnectGetService` :
`kIOReturnUnsupported`. [B] XNU Tiger 792.13.8 `IOUserClient.cpp`,
`IOUserClient::getService` retourne NULL par défaut ; le RPC refuse alors
la requête. Le client surface surcharge désormais cette méthode et renvoie
son fournisseur accélérateur. Le contrôle invité après redémarrage passe
dans `surfaces-service/` et `validation-service/`.

## Recette finale des filtres sur le PC

[A] `bench/coreimage-proginfo-0512/border/`, sans `required_speed`, sans
`pixelFormat=NULL`, format écran public puis destination bitmap :

| Scène | Écart maximal CPU/CGL | CPU/Quartz | Écart moyen CGL (sur 255) |
| --- | ---: | ---: | ---: |
| identité | 0 | 0 | 0 |
| inversion | 0 | 0 | 0 |
| sépia | 1 | 1 | 0,05382 |
| flou gaussien rayon 3 | 1 | 1 | 0,01210 |
| source-over, alpha variable | 1 | 0 | 0,02035 |

[A] Les sources ARB compilées et les dessins du plugin attestent le calcul
GPU. Le flou émet 13 dessins CGL / 11 Quartz, sans rejet de texture ; les
écarts résiduels restent d’un niveau sur 255. Le témoin `aliasoff/` conserve
les capacités mais désactive seulement le nom NVIDIA : zéro programme ARB
compilé, inversion calculée sur CPU puis affichée par CGL ; zéro dessin GPU
pour Quartz. Le statut « Core Image : Supported » seul ne suffirait pas.

[A] Les pbuffers publics passent `pbuffer-alpha/` et `border/` : sélection,
A → B → A, import comme textures, détachement, destruction/recréation avec
une autre taille et conservation de B ; **RGBA exacts**, alpha 0/64/128/255.
`surfaces-service/` ajoute le contrôle du service IOKit réel aux tests de
mappings et de durée de vie. Le défaut d’attachement est donc corrigé.

[A] Le défaut de bordure est reproduit dans `validation-service/` : flou
max 76, moyenne 1,656, intérieur juste. Transmettre `TP_BORDER` des textures
pbuffer comme pour une texture ordinaire ramène le maximum à 1. Core Image
encode un biais dans ses intermédiaires RGBA8 ; la bordure noire implicite
ne représentait pas la valeur demandée. Orientation prouvée par les motifs
asymétriques, sans correction dans le comparateur.

## Régression détectée et correction du chemin CGS

[A] Première matrice `coreimage-0512-complet` : quatre jeux fenêtre verts,
CMR plein écran juste et zéro repli, mais 154,0 ms/image contre 81,7 auparavant
(donc rouge au seuil 105). Les dessins et sommets par échange restent
comparables : 3,07/1 928 contre 3,17/2 003. Les recherches pbuffer ajoutaient
CreateSurface/Control/DestroySurface aux textures CGS ordinaires.
Le processus du banc a reçu SIGTERM au redémarrage final : mesures reconstituées
avec la fenêtre 24 256..24 856 du journal, rejeu des captures conservées ;
aucun seuil changé (`reprise-cmr.txt`).

La révision r2 ne recherche aucun pbuffer avant un MAKE réussi dans ce
processus, et évite ces recherches pour une source connue non-pbuffer.
Le témoin est conservé après détachement pour ne pas perdre l'import de
ses pixels. [A] `bench/coreimage-proginfo-0512/fastpath/`, 06/12 : les dix
comparaisons de filtres gardent **exactement les mêmes écarts**, les tests
RGBA des pbuffers et leur recréation passent. [A] `coreimage-0612-r2/cmr-pe` :
83,2 ms/image, image juste et zéro repli ; la régression est corrigée. Cet
écart au témoin 81,7 ne prouve pas une différence de vitesse. Le verdict est
sauvegardé avant le redémarrage, effectué séparément juste après la cellule.

## Suite et fermeture

- [A] Recette finale `bench/matrice/coreimage-0612-r2` : mb/zen/d3/ut en fenêtre,
  CMR en plein écran, **cinq verts**, images justes et zéro repli mesuré.
  Quotidienne et précompilés alignés sur r2 ; Tiger remis au bureau dans ImGuiDock.
  Aucun gain de vitesse revendiqué par cette recette de non-régression.
- M4 : reconstruire QEMU, installer kext/plugin et redémarrer, reprendre les
  sondes publiques, les cinq comparaisons et la matrice. Aucune preuve M4
  produite sur le PC.
- Observer les effets Dashboard et les applications usuelles ; les sondes
  prouvent les chemins publics CGL/Quartz, pas chaque application.
- Formats flottants : non annoncés et non implémentés par ce lot. Le contrat
  pbuffer est RGBA8 ; ne pas étendre l’annonce sans tests correspondants.
- Son iTunes : correction éprouvée sur le prototype et le binaire intégré ;
  porter la validation sur le M4.
