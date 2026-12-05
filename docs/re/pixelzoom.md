# État de `glPixelZoom` (relevé du 05/12/2026)

## 1. Le défaut

L'économiseur « iTunes Artwork », corrigé le matin même de son fond blanc (plugin
`20261205-saver`), affichait son message (« Votre bibliothèque iTunes ne contient aucun
morceau… ») **à l'envers** ; avec `POMPPC_GL_PIXEL=0` (chemin `try_draw_pixels` coupé, rendu
d'Apple) il était droit (`bench/saver-0512/`, `bench/zoom-0512/iTunesArtwork-avant*.png`). Le
plugin ne lisait le zoom de pixels nulle part.

## 2. Ce que fait iTunes Artwork [C]

Désassemblage de `/System/Library/Screen Savers/iTunes Artwork.saver/Contents/MacOS/iTunes Artwork`
(10.4.11, `tools/re/ppcanno.py`), méthode qui dessine le message (entrée `0xcf4c`, base PIC
`r31 = r12 =` l'entrée) :

```
d244  glPixelStorei(GL_UNPACK_ROW_LENGTH 0xcf2, …)  ;  glPixelStorei(GL_UNPACK_ALIGNMENT 0xcf5, 1)
d27c  gluOrtho2D(…)
d2a8  lfs f1, 0x6020(r31)   → 0x12f6c (__literal4) = 1.0
d2b4  lfs f2, 0x6038(r9)    → 0x12f84 (__literal4) = -1.0
d2bc  glPixelZoom(1.0, -1.0)
d2f4  glRasterPos2i(x, haut − …)
d324  glDrawPixels(w, h, GL_RGB ou GL_RGBA (0x1908 − (r3 == 0)), GL_UNSIGNED_BYTE, …)
```

Relu ensuite dans l'invité, sous le plugin corrigé, par la note `POMPPC_GL_NOTE` de
`pix_zoom()` pendant que l'économiseur tourne (§ 6).

## 3. Relevé de l'état [C]

Méthode de `docs/re/README.md` et de `pixelstore.md` : scène `gltest zoomsonde` (un
`glPixelZoom` par étape, un `glDrawPixels`, un `glClear` qui vide le bloc d'état), VM de dev
10.4.11 en single-user, sous le rendu d'Apple :

```sh
env GLTEST_NOWS=1 POMPPC_GL_DISABLE=1 POMPPC_GLTRACE=/tmp/trz POMPPC_GLTRACE_STATE=1 \
    ./gltest zoomsonde 64 64 /tmp/zs.ppm
tools/re/diffstate.py diff trz --tag clear-glstate      # sur l'hôte
```

Sortie (`bench/zoom-0512/zoomsonde-diff.txt`), zooms (1,1) → (1,−1) → (2,3) → (−1,1) →
(0,5 ; 0,25) → (−2,5 ; 7) → (1,1) :

| étape | GS+0x2e48 (x) | GS+0x2e4c (y) | GS+0x30b6 |
|---|---|---|---|
| (1, −1) | 3f800000 | **bf**800000 | 00 → 80 |
| (2, 3) | 40000000 | 40400000 | 80 → c0 |
| (−1, 1) | bf800000 | 3f800000 | c0 → 40 |
| (0,5 ; 0,25) | 3f000000 | 3e800000 | 40 → c0 |
| (−2,5 ; 7) | c0200000 | 40e00000 | c0 |
| (1, 1) | 3f800000 | 3f800000 | c0 → 00 |

| champ | GS+ | gctx+ | type | défaut |
|---|---|---|---|---|
| `xfactor` | **0x2e48** | 0x31a8 | float | 1.0 |
| `yfactor` | **0x2e4c** | 0x31ac | float | 1.0 |
| drapeaux | 0x30b6 | 0x3416 | u8 | 0x40 : x ≠ 1, 0x80 : y ≠ 1 (non lu par le plugin) |

Les deux flottants précèdent immédiatement le bloc de `glPixelStorei` (`GL_PACK_ROW_LENGTH` en
GS+0x2e50). Aucun autre octet du bloc de 0x5400 ne bouge. Contre-épreuve sous le plugin : la
note de `pix_zoom()` relit (1, −1), (2, 3), (−1, 1), (−2, −1) dans `gltest pixzoom`.

## 4. Ce qu'en fait le plugin (`20261205-pixelzoom`)

`pix_zoom()` lit les deux flottants (NaN, infini ou |z| ≥ 2¹⁶ : appel laissé à Apple).
`pix_quad()` pose le quad de (xr, yr) à (xr + zx·w, yr + zy·h), la première ligne GL au bord yr,
la première colonne au bord xr ([B] OpenGL 1.4 § 3.6.4, p. 106 : « (either zx or zy may be
negative). Any fragments whose centers lie inside of this rectangle (or on its bottom or left
boundaries) are produced » ; § 4.3.3, p. 186 : CopyPixels écrit « just as if DrawPixels had been
given width and height ») ; un zoom négatif pose donc l'image de
l'autre côté de la position raster, il ne la retourne pas sur place. Le quad reste dans le sens
trigonométrique (sommets permutés quand un seul facteur est négatif). Zoom nul : aucun fragment.

- `glDrawPixels` couleur et `glCopyPixels` couleur : zoom honoré.
- `glBitmap` : pas de zoom (la spécification ne zoome pas les bitmaps).
- `glDrawPixels` / `glCopyPixels` de profondeur ou de stencil : DEPTH/STENCIL_UPLOAD écrivent un
  rectangle entier ; un zoom autre que (1, 1) y est laissé à Apple. Jamais vu dans un jeu ; il
  faudrait au protocole un envoi zoomé. Sous programme ARB, ce repli finirait dans
  `gleBuildInterpolateFunc` (`glengine-exit-interpolateur.md`) : cas non rencontré, non traité.

**Défaut voisin corrigé avec** : `glCopyPixels` couleur sortait **retourné de haut en bas**, même
sans zoom. La texture de `COPY_TEX` a la première ligne GL (le bas) en ligne 0, comme
`glCopyTexSubImage` (contrat du projet, `qgpu_proto.h`, COPY_TEX ; vérifié par la copie (1, 1) de `gltest pixzoom`), alors que l'envoi de `DrawPixels`/`Bitmap`
pose la dernière ligne en tête ; `pix_quad` prenait l'orientation de l'envoi pour les deux.

## 5. Épreuve

`gltest pixzoom` (256×256) : image 5×3 dont chaque pixel a sa couleur, zooms (1,1), (1,−1),
(2,3), (−1,1), (−2,−1), (1,5 ; 0,5), (3,−2), (0,5 ; −0,5), (0,1), GL_RGB avec ALIGNMENT 1 et
ROW_LENGTH 7, sous `GL_CULL_FACE` (BACK, FRONT, FrontFace CW) ; `glCopyPixels` en (1,−1), (2,2),
(−1,1), (1,1) ; `glBitmap` sous un zoom (3,−2). Comparaison à l'octet au rendu d'Apple
(`POMPPC_GL_DISABLE=1`) par `bench/zoom-0512/cmpzoom.py` :

- plugin de `main` (`20261205-saver`) : 662 pixels faux, tous les cas zoomés et les quatre copies ;
- plugin `20261205-pixelzoom` : tous les cas identiques sauf les deux fractionnaires, (1,5 ; 0,5)
  9 pixels sur 24 et (0,5 ; −0,5) 1 sur 3.

Écart fractionnaire : position raster entière et zoom multiple de 0,5 posent des centres de
pixel exactement sur les bords des groupes. La spécification tranche (bord bas ou gauche
compris), mais **ni Apple ni le quad ne la suivent** (`bench/zoom-0512/specmodel.py`, écarts
au modèle) :

| image | F (1,5 ; 0,5), 24 px | K (0,5 ; −0,5), 3 px |
|---|---|---|
| Apple | spec 16, centre sans bords 16, coin **0** | spec 5, centre 3, coin 6 |
| plugin `pixelzoom` | spec 9, centre 9, coin 9 | spec 4, centre 2, coin 6 |

Apple suit la règle du coin du pixel (pixel X ← groupe ⌊(X − xr)/zx⌋) sur F, aucune des trois
sur K ; le quad suit la règle de remplissage et l'arrondi NEAREST du GPU de l'hôte. Aucune
application connue n'est concernée. **[F]** ce que ferait la carte d'un vrai G4 ; tranché par :
`gltest pixzoom` sur une machine réelle.

## 6. Dans l'invité

Voir `bench/zoom-0512/` (captures, MD5 du bundle installé, note `POMPPC_GL_NOTE` d'iTunes Artwork).
