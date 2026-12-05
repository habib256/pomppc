# Core Image sous Tiger

Chantier ouvert sur le PC le 05/12/2026, à la demande de l'utilisateur.
Le statut « Core Image : géré » dans Informations Système n'est pas une preuve
de calcul des filtres sur le GPU. Les animations iTunes et leurs craquements
audio font aussi partie des essais demandés pendant ce chantier.

## Banc et sources

`guest/gltest/citest.m` utilise les API du **SDK 10.4u**, compilées avec gcc-4.0
dans Tiger 10.4.11 (8S165). Il dessine un motif opaque asymétrique en ARGB8,
puis applique identité, `CIColorInvert`, `CISepiaTone` ou `CIGaussianBlur`.
Deux destinations : bitmap Quartz avec `kCIContextUseSoftwareRenderer=YES`,
ou contexte CGL hors écran. Les sorties PPM ont le même ordre de lignes ;
aucun retournement automatique n'est autorisé dans le comparateur.

```sh
set -e
tools/guest/jobs/stage.sh coreimage /tmp/ci
DEVDISK=disks/tiger-dev.raw python3 tools/guest/devloop.py run /tmp/ci --timeout 1200
cat bench/devloop/last/out/status.csv
for scene in identity invert sepia blur; do
    python3 tools/gl/cicmp.py "bench/devloop/last/out/cpu-$scene.ppm" \
        "bench/devloop/last/out/gl-$scene.ppm"
done
```

La VM de développement doit être démarrée en bureau et son relais GUI actif.
Le job ne remplace pas le plugin installé. Son succès indique seulement que
les appels ont abouti et produit des fichiers : **comparer les quatre images**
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

## Suite et fermeture

- Limite rectangle corrigée et éprouvée ; poursuivre les statistiques natives
  des programmes ARB pour franchir le prochain obstacle du chemin accéléré.
- Établir le contrat des pbuffers et formats intermédiaires effectivement
  demandés, puis étendre le protocole si nécessaire. Ne pas annoncer les
  pixels float sur la seule foi de la prise en charge du GPU hôte.
- Résoudre la sélection du renderer inconnu sans masquer une lacune de
  capacité ; éprouver aussi le contexte Quartz automatique et Dashboard.
- Son iTunes : correction éprouvée sur le prototype et le binaire intégré ;
  porter la validation sur le M4.
- Fermeture Core Image : filtres simples et multipasses justes, programmes
  réellement exécutés sur qgpu, applications système et matrice sans
  régression, puis mêmes preuves sur le M4.
