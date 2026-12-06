# Identité de compatibilité Core Image Tiger

Étude du 05/12/2026, hôte Linux x86-64. L'utilisateur autorise explicitement
une identité de GPU reconnu pour la sélection automatique. Aucun adaptateur
de lancement, option privée injectée ou remplacement du framework n'est requis.

## Preuve et choix

[C] Binaire `bench/coreimage-0512/re/CoreImage`, Tiger 10.4.11,
SHA-256 `b195f7a7e5a16c128d78755ea85afe3567a604dd2420b9cdc89e8232bca4a20f`.
`_renderer_id_from_gl` (`0x94399b70`) ne reconnaît pas l'identifiant POMPPC
`0x27748`. `_accel_load_screen_info` (`0x94375ac4–0x94375b24`) essaie ensuite
les préfixes `GL_RENDERER` de `_renderer_names` (`0x944d1498`). Il suffit donc
de changer la chaîne ; conserver l'identifiant CGL public et le routage GLD.
Le préfixe reconnu est sensible à la casse et comporte un espace terminal.

| Préfixe | Classe | Score |
| --- | ---: | ---: |
| inconnu | 0 | 0 |
| Generic-fragment program | 1 | 1 |
| Generic | 2 | 1 |
| ATI Radeon | 3 | 100 |
| NVIDIA GeForce FX / NVIDIA NV34 | 4 | 10 |
| NVIDIA GeForce / NVIDIA Quadro | 5 | 200 |
| Intel | 6 | 50 |
| ATI Radeon X1 | 7 | 200 |

[C] `_gpu_speeds` (`0x944d1680`), lu par `_fe_accel_get` cas 9
(`0x94399d68–0x94399d7c`). Seuil CGL par défaut : 15 ; chemin Quartz : 75
dans `-[CICGContextImpl _feContext]` (`0x943c00b0`). L'alias proposé est
**`NVIDIA GeForce 6800 (POMPPC qgpu compatibility)`**, classe 5. Le nom 6800
n'ajoute aucune différence dans cette table : seul le préfixe est consulté.
Le framework inscrit alors son identifiant interne `0x22400` et la classe 5
dans son objet (`0x94375a24–0x94375a30`), sans changer l'identifiant public.

## Pourquoi cette classe, et limites

[C] Le test `GL_APPLE_float_pixels` (`0x94375aa4–0x94375abc`) commande
le bit `0x20000000`. La classe 5 n'ajoute pas de capacité de format dans
`0x94375b28–0x94375b84`. Sans cette extension, elle garde le bit
`0x08000000` du chemin sans float, comme la classe inconnue. Les classes
ATI 3 et 7 ajoutent en revanche `0x10000000` ; FX 4 réduit les dimensions
utilisables. Ces alternatives sont donc moins conservatrices ici.

[C] L'alias change aussi une table de blending : `_blendable_formats`
(`0x944d1640`) vaut `0x0000000081c00000` pour la classe 5, contre zéro
pour l'inconnu. `_fe_gl_set_blend` (`0x944002d4–0x94400304`) utilise cette
table pour autoriser le blending des formats internes 22, 23, 24 et 31.
`_emulated_linear_formats` (`0x944d1600`) reste zéro dans les deux classes.
[F] La compatibilité de tous ces formats n'est pas établie par le seul alias ;
ne pas annoncer de float et refuser les pbuffers autres que RGBA8 reste
nécessaire. Les filtres multi-passes et le blending doivent être mesurés.

L'alias est conditionné aux capacités réellement disponibles : statistiques
ARB natives, seize unités d'image ARB et stockage pbuffer RGBA8. Les extensions,
limites et formats annoncés restent ceux du pilote. `POMPPC_GL_CI_COMPAT=0`
permet la comparaison avec l'identité POMPPC habituelle. Le vendor reste POMPPC.

[F] Cette étude prouve la classification par le framework, pas le rendu,
ni l'accélération globale du bureau. Quartz consulte aussi l'état du serveur
graphique (`CGSServerOperationState(15)`, `0x943c0068–0x943c0074`). La preuve
attendue est une sonde CI publique sans `required_speed`, avec images exactes
et compteurs GPU, puis le chemin Quartz. Les applications peuvent également
choisir leurs propres chemins d'après `GL_RENDERER` : la matrice des jeux
reste nécessaire après ce changement visible à tous les clients OpenGL.

## Validation PC

[A] `bench/coreimage-proginfo-0512/border/` : sélection automatique CGL et
Quartz, programmes ARB compilés et exécutés ; identité/inversion exactes,
sépia/flou/source-over à au plus un niveau sur 255 du témoin CPU.
`aliasoff/` retire uniquement le nom NVIDIA : zéro programme ARB compilé,
CGL affiche le résultat calculé sur CPU, Quartz n'émet aucun dessin GPU.
Ces mesures prouvent l'effet de la classification. Elles ne constituent pas
une validation exhaustive de tous les formats de la table de blending.
