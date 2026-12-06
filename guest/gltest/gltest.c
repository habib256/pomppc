/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 VERHILLE Arnaud */
/*
 * gltest.c — programme OpenGL de Tiger, hors écran (CGL), sans WindowServer.
 *
 *   gltest [scène] [largeur hauteur] [sortie.ppm]
 *     scène : tri (triangle rouge sur fond bleu, pixels témoins vérifiés)
 *             gouraud, depth (deux triangles qui se croisent), spin (N images, FPS)
 *
 * Sans WindowServer (single-user), CGL compte zéro écran et refuse tout pixel
 * format, SAUF si la liste contient kCGLPFARemotePBuffer (91) : ce drapeau
 * interdit la connexion au WindowServer (lu dans cglConvertAttribs de 10.4.6).
 * Le programme l'ajoute quand GLTEST_NOWS est défini. À l'inverse, dans une
 * session graphique ouverte (SSH sur la VM de tous les jours), ce drapeau fait
 * rendre kCGLBadDisplay : il ne faut alors PAS définir GLTEST_NOWS.
 *
 * GLTEST_COLOR16=1 demande un drawable de 16 bits (RGB1555) au lieu de 32 :
 * c'est le chemin que la v15 du protocole fait convertir par l'hôte.
 *
 * Affiche le renderer choisi (GL_RENDERER) et la liste des renderers connus
 * de CGL : c'est ce qui prouve quel plugin GL a réellement rendu. Écrit l'image
 * dans un PPM.
 *
 * CODES DE SORTIE (la chaîne de verdict : gltest → job.sh → agent.sh →
 * devloop.py run ; bug hunt §8.2) :
 *     0  tous les pixels témoins sont bons
 *     1  au moins un témoin faux
 *     2  CGLChoosePixelFormat a refusé — ou, pour « diff », deux images
 *        incomparables (fichier illisible, tailles différentes)
 *     3  CGLCreateContext a échoué
 *     4  une entrée GL indispensable à la scène manque
 *     5  SCÈNE INCONNUE (un nom mal tapé rendait 0 et une image noire : T2)
 *     6  GLTEST_REQUIRE n'est pas dans GL_RENDERER (T5)
 *     2  pour « diff » : écart hors arêtes au-delà de GLTEST_DIFF_MAX (T1)
 *
 * Variables d'environnement : GLTEST_NOWS, GLTEST_ACCEL, GLTEST_COLOR16,
 * GLTEST_STENCIL (implicite pour la scène stencil), GLTEST_RENDERER,
 * GLTEST_ROWPAD ;
 *   GLTEST_REQUIRE=<texte>   exige ce texte dans GL_RENDERER (« POMPPC »
 *                            pour prouver que c'est NOTRE plugin qui rend,
 *                            et pas le rendu logiciel d'Apple) ;
 *   GLTEST_DIFF_MAX=<n>      seuil de « gltest diff » hors arêtes (défaut 2).
 *
 * 78 SCÈNES (par ordre alphabétique ; « diff » n'en est pas une, c'est le
 * comparateur d'images). Neuf sont celles de la chaîne de verdict, une par
 * trou du bug hunt : alpharep (H1), texcross (H2), readpack (P1), drawpack
 * (P2), texdelmid (P10), vbocolor (P13), rawprim (S2), offset (H4), forkdraw
 * (P8). Les deux dernières (arbfp, arbvp) sont celles du protocole v16 :
 * programmes ARB et attributs génériques (Colin McRae).
 * arbinfo : comptes natifs ARB avant tout dessin, puis remplacement du
 * programme (ALU → texture), relecture et pixels après la requête.
 * arbtex9 : même chemin, sampler ARB 9 et coordonnées 0 ; changement de
 * liaison de l'unité 9, texture différente en unité 0 (Core Image blur).
 *
 * rect rectfp : textures rectangle, pipeline fixe (et copie d'écran) et
 * programme de fragments (27/09, Colin McRae).
 *
 * pixstore : glDrawPixels, glBitmap, glReadPixels (couleur, profondeur) sous
 * ALIGNMENT 1/2/4/8, ROW_LENGTH, SKIP_*, LSB_FIRST ; pixsonde : relevé de
 * l'état de glPixelStorei par diff de vidages (07/10, docs/re/pixelstore.md).
 *
 * pixzoom : glDrawPixels / glCopyPixels sous glPixelZoom (signes, entiers,
 * fractions, zéro, GL_CULL_FACE) ; zoomsonde : relevé de l'état de
 * glPixelZoom par diff de vidages (05/12, docs/re/pixelzoom.md).
 *
 * vpimm : glBegin/glEnd sous programme de sommets ARB — vertex.texcoord[0],
 * vertex.texcoord[1] (unité sans texture), vertex.color — et tableaux
 * désactivés aux pointeurs périmés (07/10) ; puis vertex.normal,
 * vertex.color.secondary, vertex.fogcoord, vertex.attrib[6], en immédiat et en
 * tableaux désactivés (f-m) ; référence : le rendu d'Apple.
 *
 * glsl glslvs glslfs glsldp : programmes GLSL (protocole v21, DarkPlaces) —
 * glslvs a sa référence chez le rendu d'Apple (shaders de sommets émulés),
 * les autres des valeurs attendues (Apple n'a pas GL_ARB_fragment_shader).
 * glslsmp : un seul glUniform (sampler ou valeur) ou un seul changement de
 * programme entre deux dessins (verdict gardé sur glUniform, 30/09).
 *
 * alpharep arbfp arbvp bigstrip blendc caps clip comb combine3 combprobe cube cubeprobe depth
 * depthrt dlist drawpack entry fill fogz forkdraw fusion game gl15
 * gouraud lightprobe lit logicop matbegin matprobe matsonde mix mixte mtxprobe
 * occl offset pixsonde pixstore pixzoom polymode prims probe2 ptprobe qprobe r4 rawprim readpack
 * sepspec spin state stencil stencilprobe stipple t3dprobe tclprobe
 * tcprobe tex tex13 tex14 tex3d texcache texcross texdelmid texfmt
 * texgen texlod texpack texpersp texprobe texup tgprobe tri v14probe v15
 * v8probe varray varrayvbo vbocolor vpimm wrapprobe xformprobe zoomsonde
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glu.h>
#include <math.h>
#include <dlfcn.h>

/* Entrées ARB/EXT utilisées par la scène « tclprobe » : libGL.dylib de 10.4.6
   les exporte toutes (relevé dans OpenGL.framework/Libraries/libGL.dylib) ;
   on les déclare ici pour ne dépendre d'aucune version de <OpenGL/glext.h>. */
#ifndef GL_TEXTURE0_ARB
#define GL_TEXTURE0_ARB 0x84C0
#endif
#ifndef GL_TEXTURE1_ARB
#define GL_TEXTURE1_ARB 0x84C1
#endif
#ifndef GL_TEXTURE2_ARB
#define GL_TEXTURE2_ARB 0x84C2
#endif
#ifndef GL_TEXTURE3_ARB
#define GL_TEXTURE3_ARB 0x84C3
#endif
extern void glMultiTexCoord2fARB(GLenum, GLfloat, GLfloat);
extern void glClientActiveTextureARB(GLenum);
extern void glSecondaryColor3fvEXT(const GLfloat *);
extern void glSecondaryColorPointerEXT(GLint, GLenum, GLsizei, const GLvoid *);
extern void glFogCoordfEXT(GLfloat);
extern void glFogCoordPointerEXT(GLenum, GLsizei, const GLvoid *);

/* Constantes et entrées des sondes d'état T&L (docs/re/etat-tcl.md). */
#ifndef GL_RESCALE_NORMAL
#define GL_RESCALE_NORMAL 0x803A
#endif
#ifndef GL_LIGHT_MODEL_COLOR_CONTROL
#define GL_LIGHT_MODEL_COLOR_CONTROL 0x81F8
#endif
#ifndef GL_SINGLE_COLOR
#define GL_SINGLE_COLOR 0x81F9
#endif
#ifndef GL_SEPARATE_SPECULAR_COLOR
#define GL_SEPARATE_SPECULAR_COLOR 0x81FA
#endif
#ifndef GL_FOG_COORDINATE_SOURCE_EXT
#define GL_FOG_COORDINATE_SOURCE_EXT 0x8450
#define GL_FOG_COORDINATE_EXT        0x8451
#define GL_FRAGMENT_DEPTH_EXT        0x8452
#endif
#ifndef GL_POINT_SIZE_MIN_ARB
#define GL_POINT_SIZE_MIN_ARB              0x8126
#define GL_POINT_SIZE_MAX_ARB              0x8127
#define GL_POINT_FADE_THRESHOLD_SIZE_ARB   0x8128
#define GL_POINT_DISTANCE_ATTENUATION_ARB  0x8129
#endif
#ifndef GL_NORMAL_MAP_ARB
#define GL_NORMAL_MAP_ARB     0x8511
#define GL_REFLECTION_MAP_ARB 0x8512
#endif
/* glPointParameter* : résolu par dlsym pour ne dépendre d'aucun nom de symbole
   (ARB ou EXT) à l'édition de liens. */
typedef void (*pp_f)(GLenum, GLfloat);
typedef void (*pp_fv)(GLenum, const GLfloat *);
static void *gl_sym(const char *a, const char *b)
{
    void *p = dlsym(RTLD_DEFAULT, a);
    return p ? p : dlsym(RTLD_DEFAULT, b);
}

/* Une étape de sonde = un réglage GL suivi d'un glClear ; avec
   POMPPC_GLTRACE_STATE=1 le traceur vide l'état GL à chaque effacement, et la
   ligne imprimée ici nomme l'appel qui a produit le vidage de même rang
   (fichier d'étiquettes de tools/re/diffstate.py). */
static int probe_step;
static void pstep(const char *what)
{
    glClear(GL_COLOR_BUFFER_BIT);
    printf("ÉTAPE %2d %s\n", ++probe_step, what);
}

static int W = 64, H = 64;
static int ROWB;                        /* octets par ligne (GLTEST_ROWPAD en plus de BPP·W) */
static int BPP = 4;                     /* 2 avec GLTEST_COLOR16 : drawable RGB1555 */
static unsigned char *buf;

/* 0x00RRGGBB, y depuis le HAUT. En 16 bits le drawable est du RGB1555 gros
   boutiste ; les 5 bits sont étendus à 8 comme le fait la v15 sur l'hôte, si
   bien qu'une couleur pure reste exacte (31 → 255) et que les témoins des
   scènes valent pour les deux profondeurs. */
static unsigned long px(int x, int y)
{
    unsigned char *p;
    unsigned v, r, g, b;
    if (x < 0 || y < 0 || x >= W || y >= H)
        return 0x1000000;            /* hors du drawable : aucune couleur 24 bits n'y répond */
    p = buf + y * ROWB + x * BPP;
    if (BPP == 4)
        return ((unsigned long)p[1] << 16) | ((unsigned long)p[2] << 8) | p[3];
    v = ((unsigned)p[0] << 8) | p[1];
    r = (v >> 10) & 31; g = (v >> 5) & 31; b = v & 31;
    return ((unsigned long)(r << 3 | r >> 2) << 16) |
           ((unsigned long)(g << 3 | g >> 2) << 8) | (b << 3 | b >> 2);
}

static int failures;
static void check(const char *what, int x, int y, unsigned long want)
{
    unsigned long got;
    int ok;
    /* un témoin hors du drawable lisait au-delà de buf (SIGSEGV de tex13 tex14 gl15
       texlod en 64×64, 24/09) : c'est un échec du test, dit comme tel */
    if (x < 0 || y < 0 || x >= W || y >= H) {
        printf("  FAIL %-28s (%3d,%3d) hors du tampon %dx%d\n", what, x, y, W, H);
        failures++;
        return;
    }
    got = px(x, y);
    ok = (got == want);
    printf("  %s %-28s (%3d,%3d) = %06lx%s\n", ok ? "ok  " : "FAIL", what, x, y, got,
           ok ? "" : " (attendu autre)");
    if (!ok) failures++;
}

/* Témoin à TOLÉRANCE, par composante. Pour les valeurs dont l'arrondi de
   l'implémentation peut différer d'une unité (produits de GL_MODULATE,
   couleur d'effacement) : l'échec qu'on cherche est franc (une bande noire,
   une couleur primaire ignorée), pas un demi-quantum. En drawable 16 bits la
   tolérance inclut le pas de quantification (1/31 = 8/255). */
static void check_near(const char *what, int x, int y, unsigned long want, int tol)
{
    unsigned long got = px(x, y);
    int k, ok = 1;
    if (BPP == 2) tol += 8;
    for (k = 0; k < 3; k++) {
        int d = (int)((got >> (k * 8)) & 255) - (int)((want >> (k * 8)) & 255);
        if (d < 0) d = -d;
        if (d > tol) ok = 0;
    }
    printf("  %s %-28s (%3d,%3d) = %06lx (attendu %06lx ±%d)\n",
           ok ? "ok  " : "FAIL", what, x, y, got, want, tol);
    if (!ok) failures++;
}

/* Témoin logique : une condition déjà calculée par la scène (un compte, un
   retour d'appel). Sert aux scènes qui ne regardaient AUCUN pixel et ne
   pouvaient donc pas échouer (bug hunt T19). */
static void check_cond(const char *what, int ok)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

/* Nombre de couleurs DISTINCTES de l'image, plafonné à `cap` (au plus 64).
   Une image « perdue » — flux jeté par l'hôte, rendu vide, effacement seul —
   est uniforme ; une scène réellement dessinée ne l'est jamais. C'est le
   témoin de dernier recours des scènes de débit (fill, game), qui ne
   vérifiaient rien. */
static int distinct_colors(int cap)
{
    unsigned long seen[64];
    int n = 0, x, y, i;
    if (cap > 64) cap = 64;
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            unsigned long c = px(x, y);
            for (i = 0; i < n; i++)
                if (seen[i] == c) break;
            if (i == n) {
                seen[n++] = c;
                if (n >= cap) return n;
            }
        }
    return n;
}

/* Pixels d'un segment (n pas de (dx,dy) depuis (x,y)) qui DIFFÈRENT de `c`. */
static int seg_count_ne(int x, int y, int dx, int dy, int n, unsigned long c)
{
    int i, k = 0;
    for (i = 0; i < n; i++, x += dx, y += dy)
        if (x >= 0 && y >= 0 && x < W && y < H && px(x, y) != c) k++;
    return k;
}

/* Pixels de toute l'image égaux à `c`. */
static long count_color(unsigned long c)
{
    long k = 0;
    int x, y;
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            if (px(x, y) == c) k++;
    return k;
}

/* Comparaison de deux PPM : écart maximal par composante, et où. C'est la
   preuve « image entière » demandée à côté des pixels témoins ; elle se fait
   DANS l'invité, sur les deux PPM produits par le même programme.
   REND 2 si l'écart HORS ARÊTES dépasse GLTEST_DIFF_MAX (2 par défaut) : la
   fonction calculait cet écart, l'imprimait… et rendait toujours 0, si bien
   qu'aucun job ne pouvait rougir sur une image fausse (bug hunt T1). Le seuil
   se relève pour les comparaisons où la quantification est attendue (drawable
   16 bits : 1/31 = 8/255). */
static int ppm_diff(const char *fa, const char *fb)
{
    FILE *a = fopen(fa, "rb"), *b = fopen(fb, "rb");
    int wa, ha, wb, hb, ma = 0, mb2 = 0, n2 = 0, n8 = 0, i, worst = -1, rc = 0;
    const char *lim = getenv("GLTEST_DIFF_MAX");
    int dmax = lim ? atoi(lim) : 2;
    unsigned char *pa, *pb;
    long np;
    if (!a || !b) { printf("diff : fichier illisible\n"); return 2; }
    if (fscanf(a, "P6 %d %d %d", &wa, &ha, &ma) != 3 ||
        fscanf(b, "P6 %d %d %d", &wb, &hb, &mb2) != 3) {
        printf("diff : en-tête PPM invalide\n"); return 2;
    }
    fgetc(a); fgetc(b);
    if (wa != wb || ha != hb) { printf("diff : tailles différentes\n"); return 2; }
    np = (long)wa * ha * 3;
    pa = malloc(np); pb = malloc(np);
    if (fread(pa, 1, np, a) != (size_t)np || fread(pb, 1, np, b) != (size_t)np) {
        printf("diff : lecture courte\n"); return 2;
    }
    fclose(a); fclose(b);
    ma = 0;
    for (i = 0; i < np; i++) {
        int d = pa[i] - pb[i];
        if (d < 0) d = -d;
        if (d > ma) { ma = d; worst = i; }
        if (d > 2) n2++;
        if (d > 8) n8++;
    }
    {
        /* Écart maximal HORS ARÊTES : un pixel dont le voisinage 3×3 est
           uniforme dans l'image de référence n'est sur aucune silhouette ; s'il
           diffère, ce n'est pas une question de règle de remplissage. C'est là
           que se juge la tolérance de 2/255. */
        int x, y, k, mf = 0, nf = 0, fx = -1, fy = -1;
        for (y = 1; y < ha - 1; y++) for (x = 1; x < wa - 1; x++) {
            int uniform = 1, u, v;
            const unsigned char *c0 = pa + (y * wa + x) * 3;
            for (v = -1; v <= 1 && uniform; v++) for (u = -1; u <= 1; u++) {
                const unsigned char *c1 = pa + ((y + v) * wa + x + u) * 3;
                if (c1[0] != c0[0] || c1[1] != c0[1] || c1[2] != c0[2]) { uniform = 0; break; }
            }
            if (!uniform) continue;
            for (k = 0; k < 3; k++) {
                int d = pa[(y * wa + x) * 3 + k] - pb[(y * wa + x) * 3 + k];
                if (d < 0) d = -d;
                if (d > 2) nf++;
                if (d > mf) { mf = d; fx = x; fy = y; }
            }
        }
        printf("     hors arêtes (voisinage 3x3 uniforme) : écart max %d/255 "
               "(en %d,%d), %d composantes > 2\n", mf, fx, fy, nf);
        if (mf > dmax) {
            printf("     ÉCART HORS ARÊTES %d/255 > seuil %d (GLTEST_DIFF_MAX)\n",
                   mf, dmax);
            rc = 2;
        }
    }
    printf("diff %s vs %s : %dx%d, écart max %d/255 (en %d,%d), "
           "%d composantes > 2 (%.3f %%), %d > 8 (%.3f %%)\n",
           fa, fb, wa, ha, ma, worst >= 0 ? (worst / 3) % wa : -1,
           worst >= 0 ? (worst / 3) / wa : -1,
           n2, 100.0 * n2 / np, n8, 100.0 * n8 / np);
    if (ma > 2) {
        /* carte des écarts par tuile de 32×32 : elle dit tout de suite si la
           différence est une arête isolée ou toute une zone */
        int tx, ty;
        for (ty = 0; ty < ha; ty += 32) {
            printf("      ");
            for (tx = 0; tx < wa; tx += 32) {
                int u, v, mm = 0;
                for (v = ty; v < ty + 32 && v < ha; v++)
                    for (u = tx; u < tx + 32 && u < wa; u++) {
                        int k;
                        for (k = 0; k < 3; k++) {
                            int d = pa[(v * wa + u) * 3 + k] - pb[(v * wa + u) * 3 + k];
                            if (d < 0) d = -d;
                            if (d > mm) mm = d;
                        }
                    }
                printf("%4d", mm);
            }
            printf("\n");
        }
    }
    free(pa); free(pb);
    return rc;
}

static void list_renderers(void)
{
    CGLRendererInfoObj ri;
    long n = 0, i, v;
    if (CGLQueryRendererInfo(0xFFFFFFFF, &ri, &n) != kCGLNoError) {
        printf("CGLQueryRendererInfo: échec\n");
        return;
    }
    printf("renderers CGL : %ld\n", n);
    for (i = 0; i < n; i++) {
        long acc = 0, off = 0, mask = 0;
        CGLDescribeRenderer(ri, i, kCGLRPRendererID, &v);
        CGLDescribeRenderer(ri, i, kCGLRPAccelerated, &acc);
        CGLDescribeRenderer(ri, i, kCGLRPOffScreen, &off);
        CGLDescribeRenderer(ri, i, kCGLRPDisplayMask, &mask);
        printf("  [%ld] id=0x%08lx accel=%ld offscreen=%ld mask=0x%lx\n", i, v, acc, off, mask);
    }
    CGLDestroyRendererInfo(ri);
}

static double now(void)
{
    struct timeval tv; gettimeofday(&tv, 0);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

/* Six couleurs unies, en OCTETS : l'aller-retour 8 bits → flottant → 8 bits est
   exact, donc les pixels témoins de la scène « fusion » le sont aussi. */
static const unsigned char fus_col[6][3] = {
    { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 },
    { 255, 255, 0 }, { 255, 0, 255 }, { 0, 255, 255 }
};
#define FCOL(k) fus_col[k][0], fus_col[k][1], fus_col[k][2]


/* ─────────── v21 : programmes GLSL (docs/protocole-v21-glsl.md) ───────────
 *
 * Scènes glsl, glslvs, glslfs, glsldp. Triangle (4,4) (60,4) (4,60) en
 * coordonnées GL sur fond bleu, témoins dedans (16, 47 depuis le haut) et
 * dehors (48, 47), comme arbvp/arbfp. Le rendu d'Apple (POMPPC_GL_DISABLE=1)
 * tient les shaders de SOMMETS (émulés) mais n'annonce pas
 * GL_ARB_fragment_shader : glslvs a sa référence chez lui, les autres n'en
 * ont que sur l'hôte (valeurs attendues écrites ici).
 *   glsl   : sommets + fragments — uniforms de tous types (float, vec2, vec3,
 *            vec4, int, bool, ivec2, mat2, mat3, mat4, tableaux), valeur
 *            changée entre deux dessins, échantillonneurs sur les unités 0 et
 *            9 (unité d'image au-delà des 8 du pipeline fixe) et sur une unité
 *            sans texture (noir), attribut nommé lié à l'emplacement 3,
 *            gl_FragCoord (y depuis le bas), état intégré (gl_LightSource,
 *            gl_TextureMatrix[1] × gl_MultiTexCoord1 d'une unité sans
 *            texture), retour au pipeline fixe (glUseProgramObjectARB(0)) ;
 *   glslvs : shader de sommets seul (fragment du pipeline fixe) : uniform,
 *            attribut nommé, gl_ModelViewProjectionMatrix, gl_LightSource ;
 *   glslfs : shader de fragments seul (sommets du pipeline fixe) ;
 *   glsldp : ce que fait DarkPlaces (mode lightmap) : gl_MultiTexCoord0 et 4,
 *            gl_TextureMatrix[0], carte de lumière en unité 9, couleur en 1,
 *            teinte par uniform. */
typedef unsigned long gs_handle;       /* GLhandleARB de Tiger : 32 bits */
typedef gs_handle (*gs_create_sh)(GLenum);
typedef gs_handle (*gs_create_pr)(void);
typedef void (*gs_source)(gs_handle, GLsizei, const char **, const GLint *);
typedef void (*gs_h)(gs_handle);
typedef void (*gs_hh)(gs_handle, gs_handle);
typedef void (*gs_getiv)(gs_handle, GLenum, GLint *);
typedef void (*gs_log)(gs_handle, GLsizei, GLsizei *, char *);
typedef GLint (*gs_loc)(gs_handle, const char *);
typedef void (*gs_bindattr)(gs_handle, GLuint, const char *);
typedef void (*gs_u1i)(GLint, GLint);
typedef void (*gs_u2i)(GLint, GLint, GLint);
typedef void (*gs_u1f)(GLint, GLfloat);
typedef void (*gs_u2f)(GLint, GLfloat, GLfloat);
typedef void (*gs_u3f)(GLint, GLfloat, GLfloat, GLfloat);
typedef void (*gs_u4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*gs_ufv)(GLint, GLsizei, const GLfloat *);
typedef void (*gs_umat)(GLint, GLsizei, GLboolean, const GLfloat *);
typedef void (*gs_vap)(GLuint, GLint, GLenum, GLboolean, GLsizei, const GLvoid *);
typedef void (*gs_ea)(GLuint);
typedef void (*gs_at)(GLenum);
typedef void (*gs_mtc)(GLenum, GLfloat, GLfloat, GLfloat, GLfloat);
static struct {
    gs_create_sh create_sh; gs_create_pr create_pr; gs_source source; gs_h compile, link, use, del;
    gs_hh attach; gs_getiv getiv; gs_log log; gs_loc uloc; gs_bindattr bindattr;
    gs_u1i u1i; gs_u2i u2i; gs_u1f u1f; gs_u2f u2f; gs_u3f u3f; gs_u4f u4f; gs_ufv u1fv, u4fv;
    gs_umat m2, m3, m4; gs_vap vap; gs_ea eva, dva; gs_at active; gs_mtc mtc;
} GS;
#define GLSL_VERT 0x8B31
#define GLSL_FRAG 0x8B30
#define GLSL_COMPILED 0x8B81
#define GLSL_LINKED 0x8B82

/* Programme de `vs` (ou 0) et `fs` (ou 0) ; `attr3` : nom lié à l'emplacement 3.
   0 si la compilation ou l'édition des liens échoue (journal imprimé). */
static gs_handle glsl_prog(const char *vs, const char *fs, const char *attr3)
{
    gs_handle p = GS.create_pr(), s;
    const char *src[2] = { vs, fs };
    GLenum stage[2] = { GLSL_VERT, GLSL_FRAG };
    GLint ok = 0;
    char buf[1024];
    int k;
    for (k = 0; k < 2; k++) {
        if (!src[k])
            continue;
        s = GS.create_sh(stage[k]);
        if (!s) {
            printf("  glCreateShaderObjectARB(%s) = 0 (erreur 0x%x)\n",
                   k ? "fragments" : "sommets", (unsigned)glGetError());
            return 0;
        }
        GS.source(s, 1, (const char **)&src[k], NULL);
        GS.compile(s);
        GS.getiv(s, GLSL_COMPILED, &ok);
        buf[0] = 0;
        GS.log(s, sizeof(buf), NULL, buf);
        if (!ok || buf[0])
            printf("  compilation %s : %s %s\n", k ? "fragments" : "sommets",
                   ok ? "ok" : "REFUSÉE", buf);
        if (!ok)
            return 0;
        GS.attach(p, s);
        GS.del(s);
    }
    if (attr3)
        GS.bindattr(p, 3, attr3);
    GS.link(p);
    GS.getiv(p, GLSL_LINKED, &ok);
    buf[0] = 0;
    GS.log(p, sizeof(buf), NULL, buf);
    if (!ok || buf[0])
        printf("  liens : %s %s\n", ok ? "ok" : "REFUSÉS", buf);
    return ok ? p : 0;
}

static void glsl_tri(void)
{
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
}

static int scene_glsl(const char *scene)
{
    static const GLfloat pos[3][2] = { { 4, 4 }, { 60, 4 }, { 4, 60 } };
    static const GLfloat white[3][4] = { { 1, 1, 1, 1 }, { 1, 1, 1, 1 }, { 1, 1, 1, 1 } };
    static const GLfloat magenta[3][4] = { { 1, 0, 1, 1 }, { 1, 0, 1, 1 }, { 1, 0, 1, 1 } };
    static const char vs_basic[] =
        "void main()\n{\n    gl_FrontColor = gl_Color;\n    gl_Position = ftransform();\n}\n";
    static const char fs_tint[] =
        "uniform vec4 tint;\nvoid main()\n{\n    gl_FragColor = gl_Color * tint;\n}\n";
    const int IX = 16, IY = 47, OX = 48, OY = 47;
    gs_handle p;
    GLint l;

    GS.create_sh = (gs_create_sh)gl_sym("glCreateShaderObjectARB", "glCreateShader");
    GS.create_pr = (gs_create_pr)gl_sym("glCreateProgramObjectARB", "glCreateProgram");
    GS.source = (gs_source)gl_sym("glShaderSourceARB", "glShaderSource");
    GS.compile = (gs_h)gl_sym("glCompileShaderARB", "glCompileShader");
    GS.link = (gs_h)gl_sym("glLinkProgramARB", "glLinkProgram");
    GS.use = (gs_h)gl_sym("glUseProgramObjectARB", "glUseProgram");
    GS.del = (gs_h)gl_sym("glDeleteObjectARB", "glDeleteObjectARB");
    GS.attach = (gs_hh)gl_sym("glAttachObjectARB", "glAttachShader");
    GS.getiv = (gs_getiv)gl_sym("glGetObjectParameterivARB", "glGetObjectParameterivARB");
    GS.log = (gs_log)gl_sym("glGetInfoLogARB", "glGetInfoLogARB");
    GS.uloc = (gs_loc)gl_sym("glGetUniformLocationARB", "glGetUniformLocation");
    GS.bindattr = (gs_bindattr)gl_sym("glBindAttribLocationARB", "glBindAttribLocation");
    GS.u1i = (gs_u1i)gl_sym("glUniform1iARB", "glUniform1i");
    GS.u2i = (gs_u2i)gl_sym("glUniform2iARB", "glUniform2i");
    GS.u1f = (gs_u1f)gl_sym("glUniform1fARB", "glUniform1f");
    GS.u2f = (gs_u2f)gl_sym("glUniform2fARB", "glUniform2f");
    GS.u3f = (gs_u3f)gl_sym("glUniform3fARB", "glUniform3f");
    GS.u4f = (gs_u4f)gl_sym("glUniform4fARB", "glUniform4f");
    GS.u1fv = (gs_ufv)gl_sym("glUniform1fvARB", "glUniform1fv");
    GS.u4fv = (gs_ufv)gl_sym("glUniform4fvARB", "glUniform4fv");
    GS.m2 = (gs_umat)gl_sym("glUniformMatrix2fvARB", "glUniformMatrix2fv");
    GS.m3 = (gs_umat)gl_sym("glUniformMatrix3fvARB", "glUniformMatrix3fv");
    GS.m4 = (gs_umat)gl_sym("glUniformMatrix4fvARB", "glUniformMatrix4fv");
    GS.vap = (gs_vap)gl_sym("glVertexAttribPointerARB", "glVertexAttribPointer");
    GS.eva = (gs_ea)gl_sym("glEnableVertexAttribArrayARB", "glEnableVertexAttribArray");
    GS.dva = (gs_ea)gl_sym("glDisableVertexAttribArrayARB", "glDisableVertexAttribArray");
    GS.active = (gs_at)gl_sym("glActiveTextureARB", "glActiveTexture");
    GS.mtc = (gs_mtc)gl_sym("glMultiTexCoord4fARB", "glMultiTexCoord4f");
    if (!GS.create_sh || !GS.create_pr || !GS.source || !GS.compile || !GS.link || !GS.use ||
        !GS.del || !GS.attach || !GS.getiv || !GS.log || !GS.uloc || !GS.bindattr || !GS.u1i ||
        !GS.u2i || !GS.u1f || !GS.u2f || !GS.u3f || !GS.u4f || !GS.u1fv || !GS.u4fv ||
        !GS.m2 || !GS.m3 || !GS.m4 || !GS.vap || !GS.eva || !GS.dva || !GS.active || !GS.mtc) {
        printf("FAIL entrées ARB_shader_objects absentes\n");
        failures++;
        return 4;
    }
    {
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        GLint iu = 0;
        glGetIntegerv(0x8872, &iu);                  /* GL_MAX_TEXTURE_IMAGE_UNITS */
        printf("  GL_ARB_fragment_shader %s, GL_MAX_TEXTURE_IMAGE_UNITS = %d\n",
               ext && strstr(ext, "GL_ARB_fragment_shader") ? "annoncée" : "ABSENTE", (int)iu);
    }
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, 0, H, -1, 1);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST);
    glClearColor(0, 0, 1, 1);
    while (glGetError() != GL_NO_ERROR) { }
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, pos);
    glEnableClientState(GL_COLOR_ARRAY);
    glColorPointer(4, GL_FLOAT, 0, white);

    if (!strcmp(scene, "glslvs")) {
        static const char vs_col[] =
            "uniform vec4 col;\nvoid main()\n{\n    gl_FrontColor = col;\n"
            "    gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n}\n";
        static const char vs_attr[] =
            "attribute vec4 teinte;\nvoid main()\n{\n    gl_FrontColor = teinte;\n"
            "    gl_Position = ftransform();\n}\n";
        static const char vs_light[] =
            "void main()\n{\n    gl_FrontColor = gl_LightSource[0].diffuse + gl_Color * 0.0;\n"
            "    gl_Position = ftransform();\n}\n";
        GLfloat green[4] = { 0, 1, 0, 1 };
        p = glsl_prog(vs_col, 0, 0);
        check_cond("(a) shader de sommets seul : lié", p != 0);
        if (p) {
            GS.use(p);
            GS.u4f(GS.uloc(p, "col"), 1, 1, 0, 1);
            glsl_tri();
            check("(a) uniform jaune, MVP intégrée", IX, IY, 0xFFFF00);
            check("(a) dehors : fond", OX, OY, 0x0000FF);
        }
        p = glsl_prog(vs_attr, 0, "teinte");
        check_cond("(b) attribut nommé : lié", p != 0);
        if (p) {
            GS.use(p);
            GS.vap(3, 4, GL_FLOAT, GL_FALSE, 0, magenta);
            GS.eva(3);
            glsl_tri();
            check("(b) attribut 3 magenta", IX, IY, 0xFF00FF);
            GS.dva(3);
        }
        p = glsl_prog(vs_light, 0, 0);
        check_cond("(c) gl_LightSource : lié", p != 0);
        if (p) {
            glLightfv(GL_LIGHT0, GL_DIFFUSE, green);
            GS.use(p);
            glsl_tri();
            check("(c) gl_LightSource[0].diffuse vert", IX, IY, 0x00FF00);
        }
        GS.use(0);
        glsl_tri();
        check("(d) programme 0 : pipeline fixe blanc", IX, IY, 0xFFFFFF);
    } else if (!strcmp(scene, "glslfs")) {
        static const char fs[] = "void main()\n{\n    gl_FragColor = vec4(0.0, 1.0, 1.0, 1.0);\n}\n";
        p = glsl_prog(0, fs, 0);
        check_cond("(a) shader de fragments seul : lié (GL_ARB_fragment_shader)", p != 0);
        if (p) {
            GS.use(p);
            glsl_tri();
            check("(a) cyan, sommets du pipeline fixe", IX, IY, 0x00FFFF);
            check("(a) dehors : fond", OX, OY, 0x0000FF);
        }
        GS.use(0);
        glsl_tri();
        check("(b) programme 0 : pipeline fixe blanc", IX, IY, 0xFFFFFF);
    } else if (!strcmp(scene, "glsl")) {
        static const char fs1[] =
            "uniform float f;\nuniform vec2 v2;\nuniform vec3 v3;\n"
            "void main()\n{\n    gl_FragColor = vec4(f, v2.y, v3.z, 1.0);\n}\n";
        static const char fs2[] =
            "uniform int i;\nuniform bool b;\nuniform ivec2 iv;\n"
            "void main()\n{\n    gl_FragColor = vec4(i == 3 ? 1.0 : 0.0, b ? 1.0 : 0.0,"
            " iv.y == -2 ? 1.0 : 0.0, 1.0);\n}\n";
        static const char fs3[] =
            "uniform mat2 m2;\nuniform mat3 m3;\nuniform mat4 m4;\n"
            "void main()\n{\n    gl_FragColor = vec4(m2[1][0], m3[2][1], m4[3][2], 1.0);\n}\n";
        static const char fs4[] =
            "uniform vec4 arr[3];\nuniform float fa[2];\n"
            "void main()\n{\n    gl_FragColor = vec4(arr[2].x, arr[1].y, fa[1], 1.0);\n}\n";
        static const char fs_smp[] =
            "uniform sampler2D a;\nuniform sampler2D b;\n"
            "void main()\n{\n    gl_FragColor = texture2D(a, vec2(0.5)) + texture2D(b, vec2(0.5));\n}\n";
        static const char vs_attr[] =
            "attribute vec4 teinte;\nvoid main()\n{\n    gl_FrontColor = teinte;\n"
            "    gl_Position = ftransform();\n}\n";
        static const char fs_col[] = "void main()\n{\n    gl_FragColor = gl_Color;\n}\n";
        static const char fs_fc[] =
            "void main()\n{\n    gl_FragColor = gl_FragCoord.y > 32.0 ? vec4(1.0, 0.0, 0.0, 1.0)"
            " : vec4(0.0, 1.0, 0.0, 1.0);\n}\n";
        static const char vs_bi[] =
            "void main()\n{\n"
            "    gl_Position = gl_ProjectionMatrix * (gl_ModelViewMatrix * gl_Vertex);\n"
            "    gl_FrontColor = gl_LightSource[0].diffuse;\n"
            "    gl_TexCoord[0] = gl_TextureMatrix[1] * gl_MultiTexCoord1;\n}\n";
        static const char fs_bi[] =
            "void main()\n{\n    gl_FragColor = gl_Color + vec4(gl_TexCoord[0].x, 0.0, 0.0, 0.0);\n}\n";
        static const GLfloat full[4][2] = { { 0, 0 }, { 64, 0 }, { 64, 64 }, { 0, 64 } };
        static const GLubyte red_t[4 * 4] = { 255, 0, 0, 255, 255, 0, 0, 255,
                                              255, 0, 0, 255, 255, 0, 0, 255 };
        static const GLubyte grn_t[4 * 4] = { 0, 255, 0, 255, 0, 255, 0, 255,
                                              0, 255, 0, 255, 0, 255, 0, 255 };
        GLfloat m2[4] = { 0, 0, 1, 0 }, m3[9], m4[16], arr[12], fa[2] = { 0, 0.25f };
        GLfloat green[4] = { 0, 1, 0, 1 };
        GLuint tex[2];

        p = glsl_prog(vs_basic, fs_tint, 0);
        check_cond("(a) sommets + fragments : lié", p != 0);
        if (!p)
            return 1;
        GS.use(p);
        l = GS.uloc(p, "tint");
        GS.u4f(l, 1, 0, 1, 1);
        glsl_tri();
        check("(a) gl_Color × tint : magenta", IX, IY, 0xFF00FF);
        check("(a) dehors : fond", OX, OY, 0x0000FF);
        GS.u4f(l, 0, 1, 0, 1);
        glsl_tri();
        check("(a) uniform changé : vert", IX, IY, 0x00FF00);

        p = glsl_prog(vs_basic, fs1, 0);
        if (p) {
            GS.use(p);
            GS.u1f(GS.uloc(p, "f"), 1.0f);
            GS.u2f(GS.uloc(p, "v2"), 7, 0.5f);
            GS.u3f(GS.uloc(p, "v3"), 7, 7, 0.25f);
            glsl_tri();
        }
        check_near("(b) float, vec2, vec3", IX, IY, 0xFF8040, 2);
        p = glsl_prog(vs_basic, fs2, 0);
        if (p) {
            GS.use(p);
            GS.u1i(GS.uloc(p, "i"), 3);
            GS.u1i(GS.uloc(p, "b"), 1);
            GS.u2i(GS.uloc(p, "iv"), 5, -2);
            glsl_tri();
        }
        check("(b) int, bool, ivec2", IX, IY, 0xFFFFFF);
        memset(m3, 0, sizeof(m3));
        memset(m4, 0, sizeof(m4));
        m3[2 * 3 + 1] = 0.5f;                        /* colonne 2, ligne 1 */
        m4[3 * 4 + 2] = 0.25f;                       /* colonne 3, ligne 2 */
        p = glsl_prog(vs_basic, fs3, 0);
        if (p) {
            GS.use(p);
            GS.m2(GS.uloc(p, "m2"), 1, GL_FALSE, m2);
            GS.m3(GS.uloc(p, "m3"), 1, GL_FALSE, m3);
            GS.m4(GS.uloc(p, "m4"), 1, GL_FALSE, m4);
            glsl_tri();
        }
        check_near("(b) mat2, mat3, mat4", IX, IY, 0xFF8040, 2);
        memset(arr, 0, sizeof(arr));
        arr[2 * 4 + 0] = 1.0f;
        arr[1 * 4 + 1] = 0.5f;
        p = glsl_prog(vs_basic, fs4, 0);
        if (p) {
            GS.use(p);
            GS.u4fv(GS.uloc(p, "arr"), 3, arr);
            GS.u1fv(GS.uloc(p, "fa"), 2, fa);
            glsl_tri();
        }
        check_near("(b) tableaux vec4[3], float[2]", IX, IY, 0xFF8040, 2);

        /* échantillonneurs : unité 0 rouge, unité d'image 9 verte */
        glGenTextures(2, tex);
        GS.active(GL_TEXTURE0_ARB);
        glBindTexture(GL_TEXTURE_2D, tex[0]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, red_t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        GS.active(GL_TEXTURE0_ARB + 9);
        glBindTexture(GL_TEXTURE_2D, tex[1]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, grn_t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        GS.active(GL_TEXTURE0_ARB);
        printf("  unité 9 : erreur GL 0x%x\n", (unsigned)glGetError());
        p = glsl_prog(vs_basic, fs_smp, 0);
        if (p) {
            GS.use(p);
            GS.u1i(GS.uloc(p, "a"), 0);
            GS.u1i(GS.uloc(p, "b"), 9);
            glsl_tri();
            check("(c) unité 0 + unité d'image 9 : jaune", IX, IY, 0xFFFF00);
            GS.u1i(GS.uloc(p, "b"), 10);
            glsl_tri();
            check("(c) unité 10 sans texture : noir + rouge", IX, IY, 0xFF0000);
        } else {
            check_cond("(c) échantillonneurs : lié", 0);
        }
        GS.active(GL_TEXTURE0_ARB + 9);
        glBindTexture(GL_TEXTURE_2D, 0);
        GS.active(GL_TEXTURE0_ARB);
        glBindTexture(GL_TEXTURE_2D, 0);
        glDeleteTextures(2, tex);

        /* attribut nommé */
        p = glsl_prog(vs_attr, fs_col, "teinte");
        if (p) {
            GS.use(p);
            GS.vap(3, 4, GL_FLOAT, GL_FALSE, 0, magenta);
            GS.eva(3);
            glsl_tri();
            GS.dva(3);
        }
        check("(d) attribut « teinte » en 3 : magenta", IX, IY, 0xFF00FF);

        /* gl_FragCoord sur tout l'écran */
        p = glsl_prog(vs_basic, fs_fc, 0);
        if (p) {
            GS.use(p);
            glVertexPointer(2, GL_FLOAT, 0, full);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_QUADS, 0, 4);
            glFinish();
            glVertexPointer(2, GL_FLOAT, 0, pos);
        }
        check("(e) gl_FragCoord : haut rouge", 10, 2, 0xFF0000);
        check("(e) gl_FragCoord : bas vert", 10, H - 4, 0x00FF00);

        /* état intégré */
        p = glsl_prog(vs_bi, fs_bi, 0);
        if (p) {
            glLightfv(GL_LIGHT0, GL_DIFFUSE, green);
            GS.active(GL_TEXTURE0_ARB + 1);
            glMatrixMode(GL_TEXTURE);
            glLoadIdentity();
            glScalef(2, 1, 1);
            glMatrixMode(GL_MODELVIEW);
            GS.mtc(GL_TEXTURE0_ARB + 1, 0.5f, 0, 0, 1);
            GS.active(GL_TEXTURE0_ARB);
            GS.use(p);
            glsl_tri();
            GS.active(GL_TEXTURE0_ARB + 1);
            glMatrixMode(GL_TEXTURE);
            glLoadIdentity();
            glMatrixMode(GL_MODELVIEW);
            GS.active(GL_TEXTURE0_ARB);
        }
        check("(f) gl_LightSource + gl_TextureMatrix[1]", IX, IY, 0xFFFF00);

        GS.use(0);
        glsl_tri();
        check("(g) programme 0 : pipeline fixe blanc", IX, IY, 0xFFFFFF);
    } else if (!strcmp(scene, "glsldp")) {
        /* mode lightmap de DarkPlaces, simplifié : couleur (unité 1) ×
           carte de lumière (unité 9) × teinte, coordonnées 0 et 4 */
        static const char vs[] =
            "varying vec2 TexCoord;\nvarying vec2 TexCoordLightmap;\n"
            "void main()\n{\n    gl_FrontColor = gl_Color;\n"
            "    TexCoord = vec2(gl_TextureMatrix[0] * gl_MultiTexCoord0);\n"
            "    TexCoordLightmap = vec2(gl_MultiTexCoord4);\n"
            "    gl_Position = ftransform();\n}\n";
        static const char fs[] =
            "uniform sampler2D Texture_Color;\nuniform sampler2D Texture_Lightmap;\n"
            "uniform vec3 DiffuseColor;\nvarying vec2 TexCoord;\nvarying vec2 TexCoordLightmap;\n"
            "void main()\n{\n    vec4 color = texture2D(Texture_Color, TexCoord);\n"
            "    color.rgb *= texture2D(Texture_Lightmap, TexCoordLightmap).rgb * DiffuseColor;\n"
            "    gl_FragColor = color;\n}\n";
        /* couleur : moitié gauche rouge, droite verte ; carte : haut 1, bas 0.5 */
        static const GLubyte col_t[4 * 4] = { 255, 0, 0, 255, 0, 255, 0, 255,
                                              255, 0, 0, 255, 0, 255, 0, 255 };
        static const GLubyte lm_t[4 * 4] = { 128, 128, 128, 255, 128, 128, 128, 255,
                                             255, 255, 255, 255, 255, 255, 255, 255 };
        static const GLfloat full[4][2] = { { 0, 0 }, { 64, 0 }, { 64, 64 }, { 0, 64 } };
        static const GLfloat tc0[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
        static const GLfloat tc4[4][2] = { { 0, 0 }, { 0, 0 }, { 0, 1 }, { 0, 1 } };
        GLuint tex[2];
        glGenTextures(2, tex);
        GS.active(GL_TEXTURE0_ARB + 1);
        glBindTexture(GL_TEXTURE_2D, tex[0]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, col_t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GS.active(GL_TEXTURE0_ARB + 9);
        glBindTexture(GL_TEXTURE_2D, tex[1]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, lm_t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GS.active(GL_TEXTURE0_ARB);
        p = glsl_prog(vs, fs, 0);
        check_cond("(a) programme « lightmap » : lié", p != 0);
        if (p) {
            GS.use(p);
            GS.u1i(GS.uloc(p, "Texture_Color"), 1);
            GS.u1i(GS.uloc(p, "Texture_Lightmap"), 9);
            GS.u3f(GS.uloc(p, "DiffuseColor"), 1, 1, 1);
            glVertexPointer(2, GL_FLOAT, 0, full);
            glClientActiveTextureARB(GL_TEXTURE0_ARB);
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glTexCoordPointer(2, GL_FLOAT, 0, tc0);
            glClientActiveTextureARB(GL_TEXTURE0_ARB + 4);
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glTexCoordPointer(2, GL_FLOAT, 0, tc4);
            glClientActiveTextureARB(GL_TEXTURE0_ARB);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_QUADS, 0, 4);
            glFinish();
            /* GL : y bas = 0 → ligne du bas de l'image ; carte (bas) = 0.5 */
            check_near("(a) haut gauche : rouge × 1", 8, 8, 0xFF0000, 2);
            check_near("(a) haut droite : vert × 1", 56, 8, 0x00FF00, 2);
            check_near("(a) bas gauche : rouge × 0,5", 8, H - 8, 0x800000, 2);
            check_near("(a) bas droite : vert × 0,5", 56, H - 8, 0x008000, 2);
            GS.u3f(GS.uloc(p, "DiffuseColor"), 0.5f, 1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_QUADS, 0, 4);
            glFinish();
            check_near("(b) teinte (0,5 ; 1 ; 1) : rouge × 0,5", 8, 8, 0x800000, 2);
            glClientActiveTextureARB(GL_TEXTURE0_ARB + 4);
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
            glClientActiveTextureARB(GL_TEXTURE0_ARB);
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
            glVertexPointer(2, GL_FLOAT, 0, pos);
        }
        GS.use(0);
        GS.active(GL_TEXTURE0_ARB + 9);
        glBindTexture(GL_TEXTURE_2D, 0);
        GS.active(GL_TEXTURE0_ARB + 1);
        glBindTexture(GL_TEXTURE_2D, 0);
        GS.active(GL_TEXTURE0_ARB);
        glDeleteTextures(2, tex);
    } else if (!strcmp(scene, "glslsmp")) {
        /* 30/09 — glUniform entre deux dessins, rien d'autre : GLEngine pose
           alors +0x0c 0x04000000 (et, pour un sampler, l'unité déplacée) ;
           le plugin garde le verdict tant que les unités échantillonnées ne
           bougent pas (liste blanche, POMPPC_GL_WLUNIF). Chaque étape ne
           change QU'UN uniform, ou que le programme courant. Textures :
           unité 0 rouge, 2 blanche, 9 verte ; l'unité 10 n'en a pas (noir). */
        static const char fs_one[] =
            "uniform sampler2D s;\nuniform vec4 k;\n"
            "void main()\n{\n    gl_FragColor = texture2D(s, vec2(0.5)) * k;\n}\n";
        static const GLubyte red_t[4 * 4] = { 255, 0, 0, 255, 255, 0, 0, 255,
                                              255, 0, 0, 255, 255, 0, 0, 255 };
        static const GLubyte grn_t[4 * 4] = { 0, 255, 0, 255, 0, 255, 0, 255,
                                              0, 255, 0, 255, 0, 255, 0, 255 };
        static const GLubyte wht_t[4 * 4] = { 255, 255, 255, 255, 255, 255, 255, 255,
                                              255, 255, 255, 255, 255, 255, 255, 255 };
        static const struct { int unit; const GLubyte *px; } T[3] = {
            { 0, red_t }, { 2, wht_t }, { 9, grn_t } };
        gs_handle p2;
        GLint ls, lk;
        GLuint tex[3];
        int i;
        glGenTextures(3, tex);
        for (i = 0; i < 3; i++) {
            GS.active(GL_TEXTURE0_ARB + T[i].unit);
            glBindTexture(GL_TEXTURE_2D, tex[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, T[i].px);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        GS.active(GL_TEXTURE0_ARB);
        p = glsl_prog(vs_basic, fs_one, 0);
        p2 = glsl_prog(vs_basic, fs_tint, 0);
        check_cond("(a) programmes « sampler × k » et « tint » : liés", p != 0 && p2 != 0);
        if (!p || !p2)
            return 1;
        GS.use(p2);
        GS.u4f(GS.uloc(p2, "tint"), 0, 1, 1, 1);
        GS.use(p);
        ls = GS.uloc(p, "s");
        lk = GS.uloc(p, "k");
        GS.u4f(lk, 1, 1, 1, 1);
        GS.u1i(ls, 0);
        glsl_tri();
        check("(a) s = unité 0 : rouge", IX, IY, 0xFF0000);
        check("(a) dehors : fond", OX, OY, 0x0000FF);
        /* (b) le sampler seul change d'unité, dessin après dessin */
        GS.u1i(ls, 9);
        glsl_tri();
        check("(b) s = unité 9 : vert", IX, IY, 0x00FF00);
        GS.u1i(ls, 2);
        glsl_tri();
        check("(b) s = unité 2 : blanc", IX, IY, 0xFFFFFF);
        GS.u1i(ls, 10);
        glsl_tri();
        check("(b) s = unité 10, sans texture : noir", IX, IY, 0x000000);
        GS.u1i(ls, 0);
        glsl_tri();
        check("(b) s = unité 0 de nouveau : rouge", IX, IY, 0xFF0000);
        /* (c) un uniform non sampler seul : verdict gardé, valeur envoyée */
        GS.u1i(ls, 2);
        glsl_tri();
        GS.u4f(lk, 1, 0, 1, 1);
        glsl_tri();
        check("(c) k = (1,0,1) sur blanc : magenta", IX, IY, 0xFF00FF);
        GS.u4f(lk, 0, 1, 0, 1);
        glsl_tri();
        check("(c) k = (0,1,0) : vert", IX, IY, 0x00FF00);
        GS.u4f(lk, 1, 1, 0, 1);
        glsl_tri();
        check("(c) k = (1,1,0) : jaune", IX, IY, 0xFFFF00);
        /* (d) le programme courant seul change (glUseProgramObjectARB) */
        GS.use(p2);
        glsl_tri();
        check("(d) programme « tint » (0,1,1) : cyan", IX, IY, 0x00FFFF);
        GS.use(p);
        glsl_tri();
        check("(d) retour à « sampler × k » : jaune", IX, IY, 0xFFFF00);
        /* (e) uniform ET sampler dans la même étape, puis sampler seul */
        GS.u4f(lk, 1, 1, 1, 1);
        GS.u1i(ls, 9);
        glsl_tri();
        check("(e) k = 1 et s = unité 9 : vert", IX, IY, 0x00FF00);
        GS.u1i(ls, 0);
        glsl_tri();
        check("(e) s = unité 0 : rouge", IX, IY, 0xFF0000);
        GS.use(0);
        glsl_tri();
        check("(f) programme 0 : pipeline fixe, texture de l'unité 0 éteinte : blanc",
              IX, IY, 0xFFFFFF);
        for (i = 0; i < 3; i++) {
            GS.active(GL_TEXTURE0_ARB + T[i].unit);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        GS.active(GL_TEXTURE0_ARB);
        glDeleteTextures(3, tex);
    } else {
        return 5;
    }
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY);
    printf("  erreur GL finale = 0x%x\n", (unsigned)glGetError());
    glFinish();
    return 0;
}

int main(int argc, char **argv)
{
    const char *scene = argc > 1 ? argv[1] : "tri";
    setvbuf(stdout, NULL, _IOLBF, 0);    /* un plantage garde ce qui précède */
    if (argc > 3 && !strcmp(scene, "diff"))
        return ppm_diff(argv[2], argv[3]);
    {
    const char *out = argc > 4 ? argv[4] : "gltest.ppm";
    CGLPixelFormatAttribute attrs[24];
    CGLPixelFormatObj pix;
    CGLContextObj ctx;
    long npix = 0, rid = 0;
    int k = 0, y;
    CGLError e;

    if (argc > 3) { W = atoi(argv[2]); H = atoi(argv[3]); }
    else if (argc > 1) {
        /* scènes dont les témoins dépassent 64×64 (gl15 : x jusqu'à 148, y jusqu'à 88) :
           sans taille donnée, « gltest gl15 » se joue dans la taille qu'elles exigent.
           Les neuf de la seconde ligne ont rendu 9 faux rouges à une passe de nuit
           qui jouait « gltest <scène> » sans taille (PC, 07/10) : Apple seul y échoue
           sur les mêmes témoins, hors du tampon (docs/backend-gl-unites-fixes.md). */
        static const char *grandes[] = { "tex13", "tex14", "gl15", "texlod",
            "bigstrip", "clip", "dlist", "fusion", "lit", "mixte", "tcprobe", "texgen", "v15",
            "pixstore", "uvwide", 0 };
        int g;
        for (g = 0; grandes[g]; g++)
            if (!strcmp(argv[1], grandes[g])) { W = 256; H = 256; }
    }
    list_renderers();

    if (getenv("GLTEST_NOWS"))
        attrs[k++] = kCGLPFARemotePBuffer;
    if (getenv("GLTEST_ACCEL"))
        attrs[k++] = kCGLPFAAccelerated;
    attrs[k++] = kCGLPFAOffScreen;
    if (getenv("GLTEST_COLOR16")) BPP = 2;    /* couleur 16 bits : chemin v15 */
    attrs[k++] = kCGLPFAColorSize; attrs[k++] = BPP == 2 ? 16 : 32;
    attrs[k++] = kCGLPFADepthSize; attrs[k++] = 16;
    /* tampon de stencil de 8 bits ; la scène stencil n'a pas de sens sans lui
       (sans GLTEST_STENCIL, Apple seul y échouait aussi : faux rouge du 07/10) */
    if (getenv("GLTEST_STENCIL") || !strcmp(scene, "stencil") || !strcmp(scene, "pixstore")) {
        attrs[k++] = kCGLPFAStencilSize; attrs[k++] = 8;
    }
    if (getenv("GLTEST_RENDERER")) {
        attrs[k++] = kCGLPFARendererID;
        attrs[k++] = strtoul(getenv("GLTEST_RENDERER"), 0, 0);
    }
    attrs[k] = 0;
    e = CGLChoosePixelFormat(attrs, &pix, &npix);
    printf("CGLChoosePixelFormat: err=%d pix=%p n=%ld\n", e, (void *)pix, npix);
    if (e || !pix) return 2;
    CGLDescribePixelFormat(pix, 0, kCGLPFARendererID, &rid);
    printf("renderer du pixel format : 0x%08lx\n", rid);
    e = CGLCreateContext(pix, 0, &ctx);
    printf("CGLCreateContext: err=%d ctx=%p\n", e, (void *)ctx);
    CGLDestroyPixelFormat(pix);
    if (e || !ctx) return 3;
    ROWB = W * BPP + (getenv("GLTEST_ROWPAD") ? atoi(getenv("GLTEST_ROWPAD")) : 0);
    buf = calloc(ROWB * H, 1);
    e = CGLSetOffScreen(ctx, W, H, ROWB, buf);
    printf("CGLSetOffScreen: err=%d\n", e);
    CGLSetCurrentContext(ctx);
    printf("GL_VENDOR   = %s\n", glGetString(GL_VENDOR));
    printf("GL_RENDERER = %s\n", glGetString(GL_RENDERER));
    printf("GL_VERSION  = %s\n", glGetString(GL_VERSION));
    {
        /* GLTEST_REQUIRE : QUI a rendu. Sans cette assertion, un plugin non
           chargé (kext absent, bundle mal installé, GLEngine qui l'ignore)
           fait tout rendre par le logiciel d'Apple — et TOUTES les scènes
           passent au vert, y compris celles qui sont censées prouver notre
           chaîne (bug hunt T5). Le job pose GLTEST_REQUIRE=POMPPC sur les
           exécutions accélérées, et rien sur les exécutions de référence. */
        const char *req = getenv("GLTEST_REQUIRE");
        const char *rnd = (const char *)glGetString(GL_RENDERER);
        if (req && *req && (!rnd || !strstr(rnd, req))) {
            printf("GLTEST_REQUIRE : GL_RENDERER « %s » ne contient pas « %s »\n",
                   rnd ? rnd : "(nul)", req);
            CGLSetCurrentContext(0);
            CGLDestroyContext(ctx);
            return 6;
        }
    }
    {
        /* Sonde V1 de docs/re/capacites-glengine.md §9 : _gliGetInteger rend
           ctx+0x7580 pour 310 (kCGLCPGPUVertexProcessing) et ctx+0x7581 pour
           311 (kCGLCPGPUFragmentProcessing) — c'est-à-dire l'octet +0x79 du
           bloc de configuration. La sonde la moins chère du verrou T&L. */
        long v310 = -1, v311 = -1;
        CGLError e310 = CGLGetParameter(ctx, (CGLContextParameter)310, &v310);
        CGLError e311 = CGLGetParameter(ctx, (CGLContextParameter)311, &v311);
        printf("CGLGetParameter 310 (GPUVertexProcessing)   = %ld (err %d)\n", v310, e310);
        printf("CGLGetParameter 311 (GPUFragmentProcessing) = %ld (err %d)\n", v311, e311);
    }

    glViewport(0, 0, W, H);
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glOrtho(0, W, H, 0, -1, 1);           /* y vers le bas, comme le protocole qgpu */
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();

    if (!strcmp(scene, "tri") || !strcmp(scene, "gouraud")) {
        float s = W / 64.0f;
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_TRIANGLES);
        if (!strcmp(scene, "tri")) {
            glColor3f(1, 0, 0);
            glVertex2f(4 * s, 4 * s); glVertex2f(60 * s, 4 * s); glVertex2f(4 * s, 60 * s);
        } else {
            glColor3f(1, 0, 0); glVertex2f(0, 0);
            glColor3f(0, 1, 0); glVertex2f(64 * s, 0);
            glColor3f(1, 0, 0); glVertex2f(0, 64 * s);
        }
        glEnd();
        glFinish();
        if (!strcmp(scene, "tri")) {
            check("intérieur triangle rouge", (int)(8 * s), (int)(8 * s), 0xFF0000);
            check("fond bleu", (int)(60 * s), (int)(60 * s), 0x0000FF);
            check("coin bleu", (int)(2 * s), (int)(2 * s), 0x0000FF);
        } else {
            unsigned long p = px((int)(31 * s), (int)(1 * s));
            int r = p >> 16, g = (p >> 8) & 255;
            printf("  %s Gouraud milieu arête = %06lx\n",
                   (r > 100 && r < 156 && g > 100 && g < 156) ? "ok  " : "FAIL", p);
            if (!(r > 100 && r < 156 && g > 100 && g < 156)) failures++;
        }
    } else if (!strcmp(scene, "depth")) {
        glEnable(GL_DEPTH_TEST);
        glClearColor(0, 0, 0, 1);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glBegin(GL_TRIANGLES);
        /* rouge : z de -0.5 (gauche, devant) à +0.5 (droite, derrière) */
        glColor3f(1, 0, 0);
        glVertex3f(0, 8, 0.5f); glVertex3f(W, 8, -0.5f); glVertex3f(W / 2, H - 8, 0.0f);
        /* vert : l'inverse */
        glColor3f(0, 1, 0);
        glVertex3f(0, 8, -0.5f); glVertex3f(W, 8, 0.5f); glVertex3f(W / 2, H - 8, 0.0f);
        glEnd();
        glFinish();
        /* glOrtho(near=-1, far=1) donne z_ndc = −z : le plus GRAND z objet est
           le plus proche. À gauche le rouge (z = +0.5) est devant. */
        check("gauche : rouge devant", W / 8 + 2, 12, 0xFF0000);
        check("droite : vert devant", W - W / 8 - 2, 12, 0x00FF00);
        check("fond noir", 1, H - 2, 0x000000);
    } else if (!strcmp(scene, "prims")) {
        /* Une primitive de chaque sorte, couleurs distinctes, pour la trace :
           culling (arrière), bande, éventail, quads, bande de quads, polygone.
           Chaque primitive tient dans sa propre case de 16×16. */
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_CULL_FACE);            /* GL_BACK ; glOrtho y inversé : */
        glBegin(GL_TRIANGLES);             /* à l'écran, anti-horaire = face avant */
        glColor3f(1, 0, 0); glVertex2f(1, 1); glVertex2f(1, 15); glVertex2f(15, 1);   /* avant */
        glColor3f(0, 1, 0); glVertex2f(17, 1); glVertex2f(31, 1); glVertex2f(17, 15); /* arrière */
        glEnd();
        glDisable(GL_CULL_FACE);
        glBegin(GL_TRIANGLE_STRIP);
        glColor3f(0, 0, 1); glVertex2f(33, 1); glVertex2f(33, 15); glVertex2f(47, 1); glVertex2f(47, 15);
        glEnd();
        glBegin(GL_TRIANGLE_FAN);
        glColor3f(1, 1, 0); glVertex2f(49, 1); glVertex2f(63, 1); glVertex2f(63, 15); glVertex2f(49, 15);
        glEnd();
        glBegin(GL_QUADS);
        glColor3f(1, 0, 1); glVertex2f(1, 17); glVertex2f(15, 17); glVertex2f(15, 31); glVertex2f(1, 31);
        glEnd();
        glBegin(GL_QUAD_STRIP);
        glColor3f(0, 1, 1); glVertex2f(17, 17); glVertex2f(17, 31); glVertex2f(24, 17); glVertex2f(24, 31);
        glVertex2f(31, 17); glVertex2f(31, 31);
        glEnd();
        glBegin(GL_POLYGON);
        glColor3f(1, 1, 1); glVertex2f(33, 17); glVertex2f(47, 17); glVertex2f(47, 31); glVertex2f(40, 34); glVertex2f(33, 31);
        glEnd();
        glShadeModel(GL_FLAT);
        glBegin(GL_TRIANGLES);
        glColor3f(1, 0, 0); glVertex2f(49, 17); glColor3f(0, 1, 0); glVertex2f(49, 31);
        glColor3f(0, 0, 1); glVertex2f(63, 17);
        glEnd();
        glShadeModel(GL_SMOOTH);
        glFinish();
        check("triangle avant visible", 4, 4, 0xFF0000);
        check("triangle arrière éliminé", 20, 4, 0x000000);
        check("bande", 40, 8, 0x0000FF);
        check("éventail", 56, 8, 0xFFFF00);
        check("quad", 8, 24, 0xFF00FF);
        check("bande de quads", 24, 24, 0x00FFFF);
        check("polygone", 40, 24, 0xFFFFFF);
        check("ombrage plat = dernier sommet", 52, 20, 0x0000FF);
    } else if (!strcmp(scene, "tex") || !strcmp(scene, "texpersp") || !strcmp(scene, "texfmt")) {
        /* Damier 64×64 (cases de 8), mipmaps construits par GLU. */
        unsigned char img[64 * 64 * 4], lum[64 * 64], la[64 * 64 * 2];
        int x, y, f;
        GLuint id;
        for (y = 0; y < 64; y++)
            for (x = 0; x < 64; x++) {
                int on = ((x / 8) + (y / 8)) & 1;
                unsigned char *q = img + (y * 64 + x) * 4;
                q[0] = on ? 255 : 30; q[1] = on ? 255 : 60; q[2] = on ? 255 : 200;
                q[3] = on ? 255 : 96;
                lum[y * 64 + x] = on ? 220 : 40;
                la[(y * 64 + x) * 2] = on ? 200 : 50;
                la[(y * 64 + x) * 2 + 1] = (unsigned char)(x * 4);
            }
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glEnable(GL_TEXTURE_2D);
        if (!strcmp(scene, "tex")) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glBegin(GL_QUADS);                 /* 1 texel = W/64 pixels, y vers le bas */
            glTexCoord2f(0, 0); glVertex2f(0, 0);
            glTexCoord2f(1, 0); glVertex2f(W, 0);
            glTexCoord2f(1, 1); glVertex2f(W, H);
            glTexCoord2f(0, 1); glVertex2f(0, H);
            glEnd();
            glFinish();
            check("case (0,0) sombre", W / 32, H / 32, 0x1E3CC8);
            check("case (1,0) claire", W / 8 + W / 32, H / 32, 0xFFFFFF);
            check("case (1,1) sombre", W / 8 + W / 32, H / 8 + H / 32, 0x1E3CC8);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            glColor3f(0, 1, 0);
            glBegin(GL_QUADS);
            glTexCoord2f(0, 0); glVertex2f(0, 0);
            glTexCoord2f(1, 0); glVertex2f(W, 0);
            glTexCoord2f(1, 1); glVertex2f(W, H / 2);
            glTexCoord2f(0, 1); glVertex2f(0, H / 2);
            glEnd();
            glFinish();
            check("modulé vert, case claire", W / 8 + W / 32, H / 64, 0x00FF00);
            check("modulé vert, case sombre", W / 32, H / 64, 0x003C00);
        } else if (!strcmp(scene, "texpersp")) {
            int frames = 30;
            double t0;
            gluBuild2DMipmaps(GL_TEXTURE_2D, GL_RGBA, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, img);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            glEnable(GL_DEPTH_TEST);
            glMatrixMode(GL_PROJECTION); glLoadIdentity();
            gluPerspective(60, (double)W / H, 0.5, 100);
            glMatrixMode(GL_MODELVIEW);
            t0 = now();
            for (f = 0; f < frames; f++) {
                glClearColor(0.3f, 0.3f, 0.35f, 1);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                glLoadIdentity();
                glRotatef(f * 3.0f, 0, 1, 0);
                glBegin(GL_QUADS);             /* sol qui fuit à l'infini */
                glColor3f(1, 1, 1);
                glTexCoord2f(0, 0); glVertex3f(-20, -1, -40);
                glTexCoord2f(20, 0); glVertex3f(20, -1, -40);
                glTexCoord2f(20, 20); glVertex3f(20, -1, 0);
                glTexCoord2f(0, 20); glVertex3f(-20, -1, 0);
                glColor3f(1, 0.6f, 0.6f);      /* un cube texturé */
                glTexCoord2f(0, 0); glVertex3f(-1, -1, -4);
                glTexCoord2f(2, 0); glVertex3f(1, -1, -4);
                glTexCoord2f(2, 2); glVertex3f(1, 1, -4);
                glTexCoord2f(0, 2); glVertex3f(-1, 1, -4);
                glColor3f(0.6f, 1, 0.6f);
                glTexCoord2f(0, 0); glVertex3f(1, -1, -4);
                glTexCoord2f(2, 0); glVertex3f(1, -1, -6);
                glTexCoord2f(2, 2); glVertex3f(1, 1, -6);
                glTexCoord2f(0, 2); glVertex3f(1, 1, -4);
                glEnd();
                glFinish();
            }
            printf("texpersp : %d images %dx%d, trilinéaire : %.2f img/s\n",
                   frames, W, H, frames / (now() - t0));
        } else {
            /* quatre formats, un par quadrant */
            static const float envc[4] = { 1, 0.5f, 0, 1 };
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, envc);
            glClearColor(0.1f, 0.1f, 0.1f, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            for (f = 0; f < 4; f++) {
                float x0 = (f % 2) * W / 2.0f, y0 = (f / 2) * H / 2.0f;
                switch (f) {
                case 0:
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
                    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_DECAL);
                    break;
                case 1:
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 64, 64, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, lum);
                    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_BLEND);
                    break;
                case 2:
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, 64, 64, 0, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, la);
                    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
                    break;
                default:
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
                    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_ADD);
                    break;
                }
                glColor4f(0.8f, 0.4f, 0.9f, 1);
                glBegin(GL_TRIANGLES);
                glTexCoord2f(0, 0); glVertex2f(x0, y0);
                glTexCoord2f(1.5f, 0); glVertex2f(x0 + W / 2.0f, y0);
                glTexCoord2f(0, 1.5f); glVertex2f(x0, y0 + H / 2.0f);
                glTexCoord2f(1.5f, 0); glVertex2f(x0 + W / 2.0f, y0);
                glTexCoord2f(1.5f, 1.5f); glVertex2f(x0 + W / 2.0f, y0 + H / 2.0f);
                glTexCoord2f(0, 1.5f); glVertex2f(x0, y0 + H / 2.0f);
                glEnd();
            }
            glFinish();
        }
        glDeleteTextures(1, &id);
    } else if (!strcmp(scene, "texpack")) {
        /* Formats de texels compacts (jeux Mac : Zenerchi charge ses textures
           en GL_BGRA + GL_UNSIGNED_INT_8_8_8_8). Une bande par format, couleur
           unie, GL_REPLACE : la couleur lue doit être exacte. Les valeurs 16
           bits sont choisies pour que l'extension en 8 bits soit sans ambiguïté. */
        static const unsigned long bgra8888[4] = { 0x563412FF, 0x563412FF, 0x563412FF, 0x563412FF };
        static const unsigned long rgba8888r[4] = { 0xFFDEBC9A, 0xFFDEBC9A, 0xFFDEBC9A, 0xFFDEBC9A };
        static const unsigned short argb1555[4] = { 0xFE00, 0xFE00, 0xFE00, 0xFE00 };
        static const unsigned short rgb565[4] = { 0x041F, 0x041F, 0x041F, 0x041F };
        static const unsigned short rgba4444[4] = { 0x8F0F, 0x8F0F, 0x8F0F, 0x8F0F };
        static const unsigned long want[5] = { 0x123456, 0x9ABCDE, 0xFF8400, 0x0082FF, 0x88FF00 };
        static const char *const name[5] = {
            "BGRA UINT_8_8_8_8", "RGBA UINT_8_8_8_8_REV", "BGRA USHORT_1_5_5_5_REV",
            "RGB USHORT_5_6_5", "RGBA USHORT_4_4_4_4",
        };
        GLuint id;
        int f;
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        for (f = 0; f < 5; f++) {
            float y0 = f * H / 5.0f;
            switch (f) {
            case 0: glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_BGRA,
                                 GL_UNSIGNED_INT_8_8_8_8, bgra8888); break;
            case 1: glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
                                 GL_UNSIGNED_INT_8_8_8_8_REV, rgba8888r); break;
            case 2: glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_BGRA,
                                 GL_UNSIGNED_SHORT_1_5_5_5_REV, argb1555); break;
            case 3: glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 2, 2, 0, GL_RGB,
                                 GL_UNSIGNED_SHORT_5_6_5, rgb565); break;
            default: glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
                                  GL_UNSIGNED_SHORT_4_4_4_4, rgba4444); break;
            }
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glBegin(GL_QUADS);
            glTexCoord2f(0, 0); glVertex2f(0, y0);
            glTexCoord2f(1, 0); glVertex2f(W, y0);
            glTexCoord2f(1, 1); glVertex2f(W, y0 + H / 5.0f);
            glTexCoord2f(0, 1); glVertex2f(0, y0 + H / 5.0f);
            glEnd();
            glFinish();
            check(name[f], W / 2, (int)(y0 + H / 10.0f), want[f]);
        }
        glDeleteTextures(1, &id);
    } else if (!strcmp(scene, "probe2")) {
        /* Sonde n°2 : lignes, points, brouillard, décalage de polygone, unité 1. */
        static const float fogc[4] = { 0.125f, 0.25f, 0.375f, 0.5f };
        static const unsigned char px2[4] = { 255, 128, 64, 255 };
        GLuint id;
        glClear(GL_COLOR_BUFFER_BIT);                                          /* 1 */
        glLineWidth(3.0f); glClear(GL_COLOR_BUFFER_BIT);                       /* 2 */
        glPointSize(5.0f); glClear(GL_COLOR_BUFFER_BIT);                       /* 3 */
        glEnable(GL_LINE_STIPPLE); glClear(GL_COLOR_BUFFER_BIT);               /* 4 */
        glEnable(GL_LINE_SMOOTH); glClear(GL_COLOR_BUFFER_BIT);                /* 5 */
        glEnable(GL_POINT_SMOOTH); glClear(GL_COLOR_BUFFER_BIT);               /* 6 */
        glFogfv(GL_FOG_COLOR, fogc); glClear(GL_COLOR_BUFFER_BIT);             /* 7 */
        glFogi(GL_FOG_MODE, GL_LINEAR); glClear(GL_COLOR_BUFFER_BIT);          /* 8 */
        glPolygonOffset(1.5f, 2.5f); glClear(GL_COLOR_BUFFER_BIT);             /* 9 */
        glEnable(GL_POLYGON_OFFSET_LINE); glClear(GL_COLOR_BUFFER_BIT);        /* 10 */
        glEnable(GL_POLYGON_OFFSET_POINT); glClear(GL_COLOR_BUFFER_BIT);       /* 11 */
        glDisable(GL_LINE_STIPPLE); glDisable(GL_LINE_SMOOTH); glDisable(GL_POINT_SMOOTH);
        glDisable(GL_POLYGON_OFFSET_LINE); glDisable(GL_POLYGON_OFFSET_POINT);
        glActiveTextureARB(GL_TEXTURE1_ARB);
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px2);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D); glClear(GL_COLOR_BUFFER_BIT);                 /* 12 */
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_DECAL);
        glClear(GL_COLOR_BUFFER_BIT);                                          /* 13 */
        glActiveTextureARB(GL_TEXTURE0_ARB);
        glClientActiveTextureARB(GL_TEXTURE0_ARB);
        /* primitives tracées (vidage des sommets) */
        glBegin(GL_TRIANGLES);
        glColor3f(1, 1, 1);
        glMultiTexCoord4fARB(GL_TEXTURE0_ARB, 0.1f, 0.2f, 0.3f, 1);
        glMultiTexCoord4fARB(GL_TEXTURE1_ARB, 0.6f, 0.7f, 0.8f, 1);
        glVertex2f(4, 4);
        glMultiTexCoord4fARB(GL_TEXTURE1_ARB, 0.65f, 0.75f, 0.85f, 1);
        glVertex2f(60, 4);
        glMultiTexCoord4fARB(GL_TEXTURE1_ARB, 0.66f, 0.76f, 0.86f, 1);
        glVertex2f(4, 60);
        glEnd();
        glActiveTextureARB(GL_TEXTURE1_ARB); glDisable(GL_TEXTURE_2D); glActiveTextureARB(GL_TEXTURE0_ARB);
        glEnable(GL_FOG);
        glFogf(GL_FOG_START, 0.0f); glFogf(GL_FOG_END, 1.0f);
        glBegin(GL_TRIANGLES);
        glColor3f(1, 0, 0);
        glVertex3f(4, 4, -0.25f); glVertex3f(60, 4, -0.5f); glVertex3f(4, 60, -0.75f);
        glEnd();
        glDisable(GL_FOG);
        glLineWidth(1.0f);
        glBegin(GL_LINES); glColor3f(0, 1, 0); glVertex2f(2, 2); glVertex2f(40, 30); glEnd();
        glBegin(GL_LINE_STRIP); glVertex2f(2, 50); glVertex2f(20, 50); glVertex2f(20, 60); glEnd();
        glBegin(GL_LINE_LOOP); glVertex2f(30, 30); glVertex2f(40, 30); glVertex2f(40, 40); glEnd();
        glPointSize(1.0f);
        glBegin(GL_POINTS); glColor3f(0, 0, 1); glVertex2f(50.5f, 10.5f); glVertex2f(55.5f, 12.5f); glEnd();
        glFinish();
    } else if (!strcmp(scene, "mix") || !strcmp(scene, "game")) {
        /* Damier en unité 0, « lightmap » (dégradé 16×16) en unité 1, brouillard
           linéaire ; « mix » ajoute lignes et points, « game » anime un couloir. */
        unsigned char img[64 * 64 * 3], lm[16 * 16];
        static const float fogc[4] = { 0.5f, 0.55f, 0.6f, 1 };
        GLuint t0, t1;
        int x, y, f, frames = !strcmp(scene, "game") ? 60 : 1;
        double tstart;
        for (y = 0; y < 64; y++)
            for (x = 0; x < 64; x++) {
                int on = ((x / 8) + (y / 8)) & 1;
                img[(y * 64 + x) * 3] = on ? 230 : 120;
                img[(y * 64 + x) * 3 + 1] = on ? 200 : 80;
                img[(y * 64 + x) * 3 + 2] = on ? 150 : 40;
            }
        for (y = 0; y < 16; y++)
            for (x = 0; x < 16; x++)
                lm[y * 16 + x] = (unsigned char)(80 + 10 * x + 2 * y);
        glGenTextures(1, &t0);
        glBindTexture(GL_TEXTURE_2D, t0);
        gluBuild2DMipmaps(GL_TEXTURE_2D, GL_RGB, 64, 64, GL_RGB, GL_UNSIGNED_BYTE, img);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glEnable(GL_TEXTURE_2D);
        glActiveTextureARB(GL_TEXTURE1_ARB);
        glGenTextures(1, &t1);
        glBindTexture(GL_TEXTURE_2D, t1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 16, 16, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, lm);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glEnable(GL_TEXTURE_2D);
        glActiveTextureARB(GL_TEXTURE0_ARB);
        glEnable(GL_FOG);
        glFogi(GL_FOG_MODE, GL_LINEAR);
        glFogf(GL_FOG_START, 2.0f);
        glFogf(GL_FOG_END, 30.0f);
        glFogfv(GL_FOG_COLOR, fogc);
        glEnable(GL_DEPTH_TEST);
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        gluPerspective(70, (double)W / H, 0.3, 60);
        glMatrixMode(GL_MODELVIEW);
        tstart = now();
        for (f = 0; f < frames; f++) {
            int k;
            glClearColor(fogc[0], fogc[1], fogc[2], 1);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glLoadIdentity();
            glTranslatef(0, 0, f * 0.4f);
            glBegin(GL_QUADS);
            glColor3f(1, 1, 1);
            for (k = 0; k < 12; k++) {                  /* couloir : sol, plafond, murs */
                float z0 = -k * 3.0f, z1 = z0 - 3.0f;
                int side;
                for (side = 0; side < 4; side++) {
                    float a0[3], a1[3], a2[3], a3[3];
                    switch (side) {
                    case 0: a0[0]=-2;a0[1]=-1.5f;a1[0]= 2;a1[1]=-1.5f;a2[0]= 2;a2[1]=-1.5f;a3[0]=-2;a3[1]=-1.5f; break;
                    case 1: a0[0]=-2;a0[1]= 1.5f;a1[0]= 2;a1[1]= 1.5f;a2[0]= 2;a2[1]= 1.5f;a3[0]=-2;a3[1]= 1.5f; break;
                    case 2: a0[0]=-2;a0[1]=-1.5f;a1[0]=-2;a1[1]= 1.5f;a2[0]=-2;a2[1]= 1.5f;a3[0]=-2;a3[1]=-1.5f; break;
                    default:a0[0]= 2;a0[1]=-1.5f;a1[0]= 2;a1[1]= 1.5f;a2[0]= 2;a2[1]= 1.5f;a3[0]= 2;a3[1]=-1.5f; break;
                    }
                    a0[2] = z0; a1[2] = z0; a2[2] = z1; a3[2] = z1;
                    glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 0, 0); glTexCoord2f(0, 0); glVertex3fv(a0);
                    glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 1, 0); glTexCoord2f(2, 0); glVertex3fv(a1);
                    glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 1, 1); glTexCoord2f(2, 2); glVertex3fv(a2);
                    glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 0, 1); glTexCoord2f(0, 2); glVertex3fv(a3);
                }
            }
            glEnd();
            if (!strcmp(scene, "mix")) {
                glDisable(GL_TEXTURE_2D);
                glActiveTextureARB(GL_TEXTURE1_ARB); glDisable(GL_TEXTURE_2D);
                glActiveTextureARB(GL_TEXTURE0_ARB);
                glLineWidth(2.0f);
                glBegin(GL_LINE_LOOP);
                glColor3f(1, 0, 0);
                glVertex3f(-1, -1, -3); glVertex3f(1, -1, -3); glVertex3f(1, 1, -3); glVertex3f(-1, 1, -3);
                glEnd();
                glPointSize(4.0f);
                glBegin(GL_POINTS);
                glColor3f(0, 1, 0);
                for (k = 0; k < 8; k++)
                    glVertex3f(-1.5f + k * 0.4f, 0, -4);
                glEnd();
                glEnable(GL_TEXTURE_2D);
                glActiveTextureARB(GL_TEXTURE1_ARB); glEnable(GL_TEXTURE_2D);
                glActiveTextureARB(GL_TEXTURE0_ARB);
            }
            glFinish();
        }
        if (frames > 1)
            printf("game : %d images %dx%d, couloir multitexture + brouillard : %.2f img/s\n",
                   frames, W, H, frames / (now() - tstart));
        /* T19 : ces deux scènes ne regardaient aucun pixel. Le couloir
           texturé et brouillardé donne des dizaines de teintes ; un flux jeté
           (H4) ou une géométrie perdue laisse l'effacement seul, donc UNE
           couleur. La couleur du brouillard n'est pas comparée directement :
           son arrondi dépend de l'implémentation. */
        check_cond("couloir dessiné (image non uniforme)", distinct_colors(24) >= 24);
    } else if (!strcmp(scene, "units")) {
        /* QGPU_CAP_FIXED4 (02/10/2026) : GL_MAX_TEXTURE_UNITS annoncé (4 sur un
           hôte NVIDIA, qui ignore EN SILENCE les unités fixes suivantes ; 8
           sinon), puis TOUTES ces unités allumées au pipeline fixe, chacune en
           GL_MODULATE d'un texel 1×1. Blanc partout, sauf l'avant-dernière
           (255,255,0) et la dernière (0,255,255) : vert attendu, jaune si la
           dernière est perdue, cyan si c'est l'avant-dernière. */
        static const unsigned char white[3] = { 255, 255, 255 };
        static const unsigned char noblue[3] = { 255, 255, 0 };
        static const unsigned char nored[3] = { 0, 255, 255 };
        GLint nu = 0;
        GLuint id[3];
        int u;
        glGetIntegerv(GL_MAX_TEXTURE_UNITS_ARB, &nu);
        printf("  GL_MAX_TEXTURE_UNITS = %d\n", (int)nu);
        check_cond("au moins 4 unités annoncées", nu >= 4);
        if (nu > 8) nu = 8;
        glGenTextures(3, id);
        for (u = 0; u < 3; u++) {
            glBindTexture(GL_TEXTURE_2D, id[u]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 1, 1, 0, GL_RGB, GL_UNSIGNED_BYTE,
                         u == 0 ? white : u == 1 ? noblue : nored);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        for (u = 0; u < nu; u++) {
            glActiveTextureARB(GL_TEXTURE0_ARB + u);
            glBindTexture(GL_TEXTURE_2D, id[u == nu - 1 ? 2 : u == nu - 2 ? 1 : 0]);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            glEnable(GL_TEXTURE_2D);
        }
        glColor3f(1, 1, 1);
        glBegin(GL_QUADS);
        for (u = 0; u < 4; u++) {
            int k;
            for (k = 0; k < nu; k++)
                glMultiTexCoord2fARB(GL_TEXTURE0_ARB + k, 0.5f, 0.5f);
            glVertex2f(u == 1 || u == 2 ? W : 0, u >= 2 ? H : 0);
        }
        glEnd();
        glFinish();
        check_near("toutes les unités annoncées appliquées", W / 2, H / 2, 0x00FF00, 2);
        for (u = nu - 1; u >= 0; u--) {
            glActiveTextureARB(GL_TEXTURE0_ARB + u);
            glDisable(GL_TEXTURE_2D);
        }
        glDeleteTextures(3, id);
    } else if (!strcmp(scene, "comb")) {
        /* GL_COMBINE et quatre unités (Marble Blast, moteur Torque) : une
           bande par montage, textures 1×1 pour que le résultat soit exact.
           Comparé au rendu d'Apple par l'image entière. */
        static const unsigned char ta[4] = { 128, 64, 255, 128 };   /* RGBA */
        static const unsigned char tb[4] = { 128, 255, 0, 255 };
        static const float envc[4] = { 0.25f, 0, 0, 1 };
        GLuint id[2];
        unsigned long band[4];
        int f, u;
        glGenTextures(2, id);
        for (f = 0; f < 2; f++) {
            glActiveTextureARB(GL_TEXTURE0_ARB + f);
            glBindTexture(GL_TEXTURE_2D, id[f]);
            glTexImage2D(GL_TEXTURE_2D, 0, f ? GL_RGB : GL_RGBA, 1, 1, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, f ? tb : ta);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        for (f = 0; f < 4; f++) {
            float y0 = f * H / 4.0f;
            int nunits = f + 1;
            for (u = 0; u < 4; u++) {
                glActiveTextureARB(GL_TEXTURE0_ARB + u);
                if (u >= nunits) {
                    glDisable(GL_TEXTURE_2D);
                    continue;
                }
                glBindTexture(GL_TEXTURE_2D, id[u & 1]);
                glEnable(GL_TEXTURE_2D);
                glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, envc);
                if (u == 0) {
                    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
                    continue;
                }
                glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
                if (u == 1) {                   /* INTERPOLATE, échelle RGB 2 */
                    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_INTERPOLATE);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_CONSTANT);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE2_RGB, GL_PRIMARY_COLOR);
                    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND2_RGB, GL_SRC_ALPHA);
                    glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 2.0f);
                    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, GL_PREVIOUS);
                } else if (u == 2) {            /* ADD_SIGNED avec la couleur */
                    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_ADD_SIGNED);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_PREVIOUS);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_PRIMARY_COLOR);
                    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_MODULATE);
                } else {                        /* SUBTRACT d'une constante */
                    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_SUBTRACT);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_PREVIOUS);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_CONSTANT);
                    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, GL_PREVIOUS);
                }
            }
            glColor4f(1, 0.5f, 0.25f, 0.5f);
            glBegin(GL_QUADS);
            glMultiTexCoord2fARB(GL_TEXTURE0_ARB, 0.5f, 0.5f);
            glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 0.5f, 0.5f);
            glMultiTexCoord2fARB(GL_TEXTURE2_ARB, 0.5f, 0.5f);
            glMultiTexCoord2fARB(GL_TEXTURE3_ARB, 0.5f, 0.5f);
            glVertex2f(0, y0);
            glVertex2f(W, y0);
            glVertex2f(W, y0 + H / 4.0f);
            glVertex2f(0, y0 + H / 4.0f);
            glEnd();
            glFinish();
            band[f] = px(W / 2, (int)(y0 + H / 8.0f));
            printf("  bande %d (%d unités) = %06lx\n", f, nunits, band[f]);
        }
        /* T19 : la scène imprimait quatre couleurs que personne ne comparait.
           La bande 0 est un simple GL_MODULATE, exact au bit près :
           texel (128,64,255) × couleur primaire (1, 0.5, 0.25) = (128,32,64).
           Les trois autres dépendent de l'arrondi de chaque étage de
           combinaison ; ce qu'on exige d'elles, c'est de ne pas être noires
           (étage perdu, texture absente) ni identiques à la bande 0 (unités
           supplémentaires ignorées). */
        check_near("comb bande 0 = MODULATE", W / 2, H / 8, 0x802040, 2);
        for (f = 1; f < 4; f++) {
            char lbl[48];
            sprintf(lbl, "comb bande %d non noire et ≠ bande 0", f);
            check_cond(lbl, band[f] != 0x000000 && band[f] != band[0]);
        }
        for (u = 3; u >= 0; u--) {
            glActiveTextureARB(GL_TEXTURE0_ARB + u);
            glDisable(GL_TEXTURE_2D);
        }
        glActiveTextureARB(GL_TEXTURE0_ARB);
        glDeleteTextures(2, id);
    } else if (!strcmp(scene, "stencil")) {
        /* Stencil (GLTEST_STENCIL=1) : masque, comptage de recouvrement, zfail,
           masque d'écriture. Pixels témoins au centre des zones, jamais sur une arête. */
        glClearColor(0, 0, 0, 1);
        glClearStencil(0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glEnable(GL_STENCIL_TEST);
        /* 1. masque : un carré écrit 1 dans le stencil, couleur fermée */
        glColorMask(0, 0, 0, 0);
        glStencilFunc(GL_ALWAYS, 1, 0xFF);
        glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        glRectf(W / 4.0f, H / 4.0f, 3 * W / 4.0f, 3 * H / 4.0f);
        glColorMask(1, 1, 1, 1);
        /* rouge partout où le stencil vaut 1, vert partout où il vaut 0 */
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glStencilFunc(GL_EQUAL, 1, 0xFF);
        glColor3f(1, 0, 0); glRectf(0, 0, W, H);
        glStencilFunc(GL_EQUAL, 0, 0xFF);
        glColor3f(0, 1, 0); glRectf(0, 0, W, H);
        glFinish();
        check("dans le masque : rouge", W / 2, H / 2, 0xFF0000);
        check("hors du masque : vert", W / 8, H / 8, 0x00FF00);
        /* 2. comptage : deux carrés qui se recouvrent, INCR ; bleu où le compte vaut 2 */
        glClear(GL_STENCIL_BUFFER_BIT);
        glColorMask(0, 0, 0, 0);
        glStencilFunc(GL_ALWAYS, 0, 0xFF);
        glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
        glRectf(0, 0, 5 * W / 8.0f, 5 * H / 8.0f);
        glRectf(3 * W / 8.0f, 3 * H / 8.0f, W, H);
        glColorMask(1, 1, 1, 1);
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glStencilFunc(GL_LEQUAL, 2, 0xFF);           /* 2 <= stencil */
        glColor3f(0, 0, 1); glRectf(0, 0, W, H);
        glFinish();
        check("recouvrement : bleu", W / 2, H / 2, 0x0000FF);
        check("un seul carré : inchangé (vert)", W / 8, H / 8, 0x00FF00);
        /* 3. zfail : un plan proche écrit la profondeur, un plan lointain échoue en
              profondeur et INVERSE le stencil ; jaune où le stencil vaut 0xFF */
        glClear(GL_STENCIL_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glColorMask(0, 0, 0, 0);
        glStencilFunc(GL_ALWAYS, 0, 0xFF);
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glBegin(GL_QUADS);                            /* proche : moitié gauche */
        glVertex3f(0, 0, 0.5f); glVertex3f(W / 2.0f, 0, 0.5f);
        glVertex3f(W / 2.0f, H, 0.5f); glVertex3f(0, H, 0.5f);
        glEnd();
        glStencilOp(GL_KEEP, GL_INVERT, GL_KEEP);
        glBegin(GL_QUADS);                            /* lointain : partout */
        glVertex3f(0, 0, -0.5f); glVertex3f(W, 0, -0.5f);
        glVertex3f(W, H, -0.5f); glVertex3f(0, H, -0.5f);
        glEnd();
        glDisable(GL_DEPTH_TEST);
        glColorMask(1, 1, 1, 1);
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glStencilFunc(GL_EQUAL, 0xFF, 0xFF);
        glColor3f(1, 1, 0); glRectf(0, 0, W, H);
        glFinish();
        check("zfail à gauche : jaune", W / 4, H / 2, 0xFFFF00);
        check("zpass à droite : inchangé (bleu)", 9 * W / 16, H / 2, 0x0000FF);
        /* 4. masque d'écriture : REPLACE 0xFF sous le masque 0x0F donne 0x0F */
        glClear(GL_STENCIL_BUFFER_BIT);
        glColorMask(0, 0, 0, 0);
        glStencilMask(0x0F);
        glStencilFunc(GL_ALWAYS, 0xFF, 0xFF);
        glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        glRectf(0, 0, W, H);
        glStencilMask(0xFF);
        glColorMask(1, 1, 1, 1);
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glStencilFunc(GL_EQUAL, 0x0F, 0xFF);
        glColor3f(1, 0, 1); glRectf(0, 0, W, H);
        glFinish();
        check("masque d'écriture 0x0F : magenta", W / 2, H / 2, 0xFF00FF);
        glDisable(GL_STENCIL_TEST);
    } else if (!strcmp(scene, "stencilprobe")) {
        /* Sonde du stencil : un réglage par glClear (le traceur vide l'état GL à
           chaque effacement avec POMPPC_GLTRACE_STATE=1 ; on diffe les vidages). */
        int i;
        glClearColor(0, 0, 0, 1);
        for (i = 0; i < 12; i++) {
            switch (i) {
            case 0: break;                                              /*  1 référence */
            case 1: glEnable(GL_STENCIL_TEST); break;                   /*  2 */
            case 2: glStencilFunc(GL_EQUAL, 0, 0xFFFFFFFF); break;      /*  3 fonction */
            case 3: glStencilFunc(GL_EQUAL, 0x5A, 0xFFFFFFFF); break;   /*  4 référence */
            case 4: glStencilFunc(GL_EQUAL, 0x5A, 0x3C); break;         /*  5 masque de valeur */
            case 5: glStencilMask(0xA5); break;                         /*  6 masque d'écriture */
            case 6: glStencilOp(GL_REPLACE, GL_KEEP, GL_KEEP); break;   /*  7 fail */
            case 7: glStencilOp(GL_REPLACE, GL_INCR, GL_KEEP); break;   /*  8 zfail */
            case 8: glStencilOp(GL_REPLACE, GL_INCR, GL_INVERT); break; /*  9 zpass */
            case 9: glClearStencil(0x77); break;                        /* 10 valeur d'effacement */
            case 10: glStencilOp(GL_REPLACE, GL_INCR_WRAP, GL_DECR_WRAP); break; /* 11 */
            default: glDisable(GL_STENCIL_TEST); break;                 /* 12 */
            }
            glClear(GL_COLOR_BUFFER_BIT);
        }
    } else if (!strcmp(scene, "combine3")) {
        /* v22 : API publique GLEngine → plugin → hôte, RGB ET alpha.
           ATI : Arg0 * Arg2 + Arg1, -0.5, ou -Arg1 ; échelle puis bornage. */
        const unsigned char texel[4] = {204, 204, 204, 204};
        const GLfloat constant[4] = {0.75f, 0.75f, 0.75f, 0.75f};
        GLuint tex;
        int unit, op, alpha, scale, i;
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        check_cond("ATI_texture_env_combine3 annoncée", ext && strstr(ext, "GL_ATI_texture_env_combine3"));
        glGenTextures(1, &tex);
        for (unit = 0; unit <= 7; unit += 7) {
            glActiveTextureARB(GL_TEXTURE0_ARB + unit);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel);
            glEnable(GL_TEXTURE_2D);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
            glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, constant);
            glColor4f(0.2f, 0.2f, 0.2f, 0.2f);
            for (alpha = 0; alpha < 2; alpha++) {
                for (i = 0; i < 3; i++) {
                    const GLint sources[3] = {GL_TEXTURE, GL_PRIMARY_COLOR, GL_CONSTANT};
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB + i, sources[i]);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA + i, sources[i]);
                    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB + i, GL_SRC_COLOR);
                    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_ALPHA + i, GL_SRC_ALPHA);
                }
                glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
                if (alpha) {
                    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_REPLACE);
                    glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_ONE);
                    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ZERO);
                } else glDisable(GL_BLEND);
                for (op = 0; op < 3; op++) for (scale = 1; scale <= 4; scale *= 2) {
                    float want = (op == 0 ? 0.8f : op == 1 ? 0.3f : 0.4f) * scale;
                    unsigned long b = (unsigned long)(255 * (want > 1 ? 1 : want) + 0.5f);
                    char label[96];
                    glTexEnvi(GL_TEXTURE_ENV, alpha ? GL_COMBINE_ALPHA : GL_COMBINE_RGB, 0x8744 + op);
                    glTexEnvi(GL_TEXTURE_ENV, GL_RGB_SCALE, alpha ? 1 : scale);
                    glTexEnvi(GL_TEXTURE_ENV, GL_ALPHA_SCALE, alpha ? scale : 1);
                    glRectf(0, 0, W, H); glFinish();
                    sprintf(label, "combine3 unité %d %s op%d échelle%d", unit, alpha ? "alpha" : "RGB", op, scale);
                    check_near(label, W / 2, H / 2, b * 0x010101UL, 3);
                }
            }
            glDisable(GL_BLEND);
            glTexEnvi(GL_TEXTURE_ENV, GL_RGB_SCALE, 1);
            glTexEnvi(GL_TEXTURE_ENV, GL_ALPHA_SCALE, 1);
            glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_REPLACE);
            glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
            for (i = 0; i < 4; i++) {
                glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, (i & 1) ? GL_ONE : GL_ZERO);
                glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, (i & 2) ? GL_ONE_MINUS_SRC_COLOR : GL_SRC_COLOR);
                glRectf(0, 0, W, H); glFinish();
                check("sources ZERO/ONE et inverse", W / 2, H / 2, ((i & 1) != ((i >> 1) & 1)) ? 0xFFFFFF : 0);
            }
            check_cond("combine3 sans erreur GL", glGetError() == GL_NO_ERROR);
            glDisable(GL_TEXTURE_2D);
        }
        glActiveTextureARB(GL_TEXTURE0_ARB);
        glDeleteTextures(1, &tex);
    } else if (!strcmp(scene, "combprobe")) {
        /* Sonde GL_COMBINE et unités 2–3 : un réglage par glClear (le traceur
           vide l'état GL à chaque effacement avec POMPPC_GLTRACE_STATE=1). */
        static const GLenum steps[][3] = {        /* unité, paramètre, valeur */
            { 0, 0, 0 },                                            /*  1 référence */
            { 0, GL_TEXTURE_ENV_MODE, GL_COMBINE },                 /*  2 */
            { 0, GL_COMBINE_RGB, GL_INTERPOLATE },                  /*  3 */
            { 0, GL_COMBINE_ALPHA, GL_ADD_SIGNED },                 /*  4 */
            { 0, GL_SOURCE0_RGB, GL_CONSTANT },                     /*  5 */
            { 0, GL_SOURCE1_RGB, GL_PRIMARY_COLOR },                /*  6 */
            { 0, GL_SOURCE2_RGB, GL_PREVIOUS },                     /*  7 */
            { 0, GL_OPERAND0_RGB, GL_ONE_MINUS_SRC_ALPHA },         /*  8 */
            { 0, GL_OPERAND1_RGB, GL_SRC_ALPHA },                   /*  9 */
            { 0, GL_OPERAND2_RGB, GL_ONE_MINUS_SRC_COLOR },         /* 10 */
            { 0, GL_SOURCE0_ALPHA, GL_PRIMARY_COLOR },              /* 11 */
            { 0, GL_SOURCE1_ALPHA, GL_CONSTANT },                   /* 12 */
            { 0, GL_SOURCE2_ALPHA, GL_TEXTURE },                    /* 13 */
            { 0, GL_OPERAND0_ALPHA, GL_ONE_MINUS_SRC_ALPHA },       /* 14 */
            { 0, GL_OPERAND1_ALPHA, GL_ONE_MINUS_SRC_ALPHA },       /* 15 */
            { 0, GL_OPERAND2_ALPHA, GL_ONE_MINUS_SRC_ALPHA },       /* 16 */
            { 0, GL_RGB_SCALE, 4 },                                 /* 17 */
            { 0, GL_ALPHA_SCALE, 2 },                               /* 18 */
            { 1, GL_COMBINE_RGB, GL_DOT3_RGB },                     /* 19 */
            { 2, GL_TEXTURE_2D, 1 },                                /* 20 */
            { 3, GL_COMBINE_RGB, GL_SUBTRACT },                     /* 21 */
            { 2, GL_COMBINE_RGB, GL_DOT3_RGBA },                    /* 22 */
        };
        int i;
        glClearColor(0, 0, 0, 1);
        for (i = 0; i < (int)(sizeof(steps) / sizeof(steps[0])); i++) {
            glActiveTextureARB(GL_TEXTURE0_ARB + steps[i][0]);
            if (steps[i][1] == GL_TEXTURE_2D)
                glEnable(GL_TEXTURE_2D);
            else if (steps[i][1] == GL_RGB_SCALE || steps[i][1] == GL_ALPHA_SCALE)
                glTexEnvf(GL_TEXTURE_ENV, steps[i][1], (float)steps[i][2]);
            else if (steps[i][1])
                glTexEnvi(GL_TEXTURE_ENV, steps[i][1], steps[i][2]);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glActiveTextureARB(GL_TEXTURE0_ARB);
    } else if (!strcmp(scene, "texprobe")) {
        /* Sonde texture : réglages un par un, chacun suivi d'un glClear que le
           traceur vide (état GL + objet texture de l'unité 0). */
        static const unsigned char tex[4 * 4 * 4] = {
            255,0,0,255,   0,255,0,255,   0,0,255,255,   255,255,0,255,
            0,255,255,255, 255,0,255,255, 17,34,51,68,   85,102,119,136,
            1,2,3,4,       5,6,7,8,       9,10,11,12,    13,14,15,16,
            200,100,50,25, 25,50,100,200, 128,64,32,16,  16,32,64,128,
        };
        static const float envc[4] = { 0.0625f, 0.1875f, 0.3125f, 0.4375f };
        GLuint id = 0;
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);                                           /* 1 */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glClear(GL_COLOR_BUFFER_BIT);                                           /* 2 */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glClear(GL_COLOR_BUFFER_BIT);                                           /* 3 */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
        glClear(GL_COLOR_BUFFER_BIT);                                           /* 4 */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glClear(GL_COLOR_BUFFER_BIT);                                           /* 5 */
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glClear(GL_COLOR_BUFFER_BIT);                                           /* 6 */
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_DECAL);
        glClear(GL_COLOR_BUFFER_BIT);                                           /* 7 */
        glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, envc);
        glClear(GL_COLOR_BUFFER_BIT);                                           /* 8 */
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glMatrixMode(GL_TEXTURE); glLoadIdentity(); glMatrixMode(GL_MODELVIEW);
        glBegin(GL_QUADS);
        glColor4f(1, 1, 1, 1);
        glTexCoord4f(0.125f, 0.25f, 0.375f, 1.0f); glVertex2f(4, 4);
        glTexCoord4f(0.875f, 0.25f, 0.625f, 1.0f); glVertex2f(60, 4);
        glTexCoord4f(0.875f, 0.75f, 0.0625f, 1.0f); glVertex2f(60, 60);
        glTexCoord4f(0.125f, 0.75f, 0.9375f, 1.0f); glVertex2f(4, 60);
        glEnd();
        glClear(GL_DEPTH_BUFFER_BIT);                                           /* 9 */
        glFinish();
    } else if (!strcmp(scene, "varray") || !strcmp(scene, "varrayvbo")) {
        /* Sonde des tableaux de sommets (axe 1) : glDrawArrays puis
           glDrawElements, avec une projection en PERSPECTIVE et une modèle-vue
           non triviale. Les coordonnées d'objet sont choisies pour être
           reconnaissables dans un vidage : si le tampon remis au pilote les
           contient telles quelles, la géométrie arrive NON transformée.
           Repère : translation (0.25, 0.125, -2) puis glFrustum(-1,1,-1,1,1,10),
           donc x_ndc = x_œil / 2 et y_ndc = y_œil / 2. */
        static const float qa[6 * 3] = {          /* quad A, deux triangles */
            -2.0625f, -1.125f, 0.0f,  -0.4375f, -1.125f, 0.0f,  -0.4375f, 0.875f, 0.0f,
            -2.0625f, -1.125f, 0.0f,  -0.4375f,  0.875f, 0.0f,  -2.0625f, 0.875f, 0.0f,
        };
        static const float ca[6 * 3] = {
            1, 0, 0,  1, 0, 0,  1, 0, 0,  1, 0, 0,  1, 0, 0,  1, 0, 0,
        };
        static const float qb[4 * 3] = {          /* quad B, indexé */
            -0.0625f, -1.125f, 0.0f,   1.5625f, -1.125f, 0.0f,
             1.5625f,  0.875f, 0.0f,  -0.0625f,  0.875f, 0.0f,
        };
        static const float cb[4 * 3] = { 0, 1, 0,  0, 1, 0,  0, 1, 0,  0, 1, 0 };
        static const GLushort ib[6] = { 0, 1, 2, 0, 2, 3 };
        typedef void (*GenBuffersFn)(GLsizei, GLuint *);
        typedef void (*BindBufferFn)(GLenum, GLuint);
        typedef void (*BufferDataFn)(GLenum, long, const GLvoid *, GLenum);
        typedef void (*DeleteBuffersFn)(GLsizei, const GLuint *);
        GenBuffersFn gen_buffers = (GenBuffersFn)gl_sym("glGenBuffers", "glGenBuffersARB");
        BindBufferFn bind_buffer = (BindBufferFn)gl_sym("glBindBuffer", "glBindBufferARB");
        BufferDataFn buffer_data = (BufferDataFn)gl_sym("glBufferData", "glBufferDataARB");
        DeleteBuffersFn delete_buffers = (DeleteBuffersFn)gl_sym("glDeleteBuffers", "glDeleteBuffersARB");
        GLuint buffers[5];
        int use_vbo = !strcmp(scene, "varrayvbo");
        float sx = W / 64.0f, sy = H / 64.0f;
        if (use_vbo && (!gen_buffers || !bind_buffer || !buffer_data || !delete_buffers)) {
            fprintf(stderr, "VBO entry points unavailable\n");
            return 4;
        }

        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glFrustum(-1, 1, -1, 1, 1, 10);
        glMatrixMode(GL_MODELVIEW);  glLoadIdentity();
        glTranslatef(0.25f, 0.125f, -2.0f);
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);

        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
        if (use_vbo) {
            gen_buffers(5, buffers);
            bind_buffer(0x8892, buffers[0]);
            buffer_data(0x8892, sizeof(qa), qa, 0x88E4);
        }
        glVertexPointer(3, GL_FLOAT, 0, use_vbo ? 0 : qa);
        if (use_vbo) {
            bind_buffer(0x8892, buffers[1]);
            buffer_data(0x8892, sizeof(ca), ca, 0x88E4);
        }
        glColorPointer(3, GL_FLOAT, 0, use_vbo ? 0 : ca);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        if (use_vbo) {
            bind_buffer(0x8892, buffers[2]);
            buffer_data(0x8892, sizeof(qb), qb, 0x88E4);
        }
        glVertexPointer(3, GL_FLOAT, 0, use_vbo ? 0 : qb);
        if (use_vbo) {
            bind_buffer(0x8892, buffers[3]);
            buffer_data(0x8892, sizeof(cb), cb, 0x88E4);
        }
        glColorPointer(3, GL_FLOAT, 0, use_vbo ? 0 : cb);
        if (use_vbo) {
            bind_buffer(0x8893, buffers[4]);
            buffer_data(0x8893, sizeof(ib), ib, 0x88E4);
        }
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, use_vbo ? 0 : ib);
        glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);
        if (use_vbo) {
            bind_buffer(0x8892, 0);
            bind_buffer(0x8893, 0);
            delete_buffers(5, buffers);
        }
        glFinish();

        /* y est compté depuis le HAUT ; y_œil = +1 tombe à la ligne 16 sur 64. */
        check("quad A (glDrawArrays) rouge", (int)(16 * sx), (int)(32 * sy), 0xFF0000);
        check("quad B (glDrawElements) vert", (int)(48 * sx), (int)(32 * sy), 0x00FF00);
        check("entre les deux quads : fond", (int)(32 * sx), (int)(32 * sy), 0x0000FF);
        check("au-dessus des quads : fond", (int)(32 * sx), (int)(8 * sy), 0x0000FF);
    } else if (!strcmp(scene, "d3idx")) {
        /* 20/10/2026 — le régime de DOOM 3 (docs/d3-plugin-x86.md §9) : sommets
           dans un VBO, INDICES 32 BITS EN MÉMOIRE CLIENTE, beaucoup de dessins
           avec une matrice chacun. ~3 Mio d'indices et ~300 Kio de flux par
           passe : plus que la zone des indices (256 Kio) et que le flux
           (256 Kio) d'une moitié, donc vidages en cours de passe — ou, sous
           POMPPC_GL_ZONES, indices dans l'arène et flux de 512 Kio. Mélange
           alpha : chaque dessin compte dans l'image, que l'on compare À
           L'OCTET entre les modes du plugin (job plugmd5). */
        typedef void (*GenBuffersFn)(GLsizei, GLuint *);
        typedef void (*BindBufferFn)(GLenum, GLuint);
        typedef void (*BufferDataFn)(GLenum, long, const GLvoid *, GLenum);
        typedef void (*DeleteBuffersFn)(GLsizei, const GLuint *);
        GenBuffersFn gen_buffers = (GenBuffersFn)gl_sym("glGenBuffers", "glGenBuffersARB");
        BindBufferFn bind_buffer = (BindBufferFn)gl_sym("glBindBuffer", "glBindBufferARB");
        BufferDataFn buffer_data = (BufferDataFn)gl_sym("glBufferData", "glBufferDataARB");
        DeleteBuffersFn delete_buffers = (DeleteBuffersFn)gl_sym("glDeleteBuffers", "glDeleteBuffersARB");
        enum { GN = 64, NQ = GN * GN, QPD = 256, NDRAW = 2000 };
        static float vb[(GN + 1) * (GN + 1) * 8];      /* xyz, rgba, pad : 32 octets */
        static GLuint ix[NQ * 6];
        GLuint vbo;
        unsigned long hsh = 2166136261UL;
        int i, j, d;
        if (!gen_buffers || !bind_buffer || !buffer_data || !delete_buffers) {
            fprintf(stderr, "VBO entry points unavailable\n");
            return 4;
        }
        for (j = 0; j <= GN; j++)
            for (i = 0; i <= GN; i++) {
                float *v = vb + (j * (GN + 1) + i) * 8;
                hsh = (hsh ^ (unsigned long)(i * 131 + j)) * 16777619UL;
                v[0] = -1.0f + 2.0f * i / GN;
                v[1] = -1.0f + 2.0f * j / GN;
                v[2] = 0.0f;
                v[3] = (float)(hsh & 255) / 255.0f;
                v[4] = (float)((hsh >> 8) & 255) / 255.0f;
                v[5] = (float)((hsh >> 16) & 255) / 255.0f;
                v[6] = 0.25f;
                v[7] = 0.0f;
            }
        for (j = 0; j < GN; j++)
            for (i = 0; i < GN; i++) {
                GLuint a = (GLuint)(j * (GN + 1) + i), *q = ix + (j * GN + i) * 6;
                q[0] = a; q[1] = a + 1; q[2] = a + GN + 2;
                q[3] = a; q[4] = a + GN + 2; q[5] = a + GN + 1;
            }
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glMatrixMode(GL_MODELVIEW);  glLoadIdentity();
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        gen_buffers(1, &vbo);
        bind_buffer(0x8892, vbo);
        buffer_data(0x8892, sizeof(vb), vb, 0x88E4);
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
        glVertexPointer(3, GL_FLOAT, 32, (const GLvoid *)0);
        glColorPointer(4, GL_FLOAT, 32, (const GLvoid *)12);
        for (d = 0; d < NDRAW; d++) {
            int first = (d * 1237) % (NQ - QPD);
            glLoadIdentity();
            glTranslatef((float)((d * 7) % 13 - 6) / 256.0f,
                         (float)((d * 11) % 17 - 8) / 256.0f, 0.0f);
            glDrawElements(GL_TRIANGLES, QPD * 6, GL_UNSIGNED_INT, ix + first * 6);
        }
        glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);
        bind_buffer(0x8892, 0);
        delete_buffers(1, &vbo);
        glDisable(GL_BLEND);
        glFinish();
        {   /* témoin grossier : quelque chose a été dessiné au centre */
            unsigned char pc[4] = { 0, 0, 0, 0 };
            glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pc);
            if (!pc[0] && !pc[1] && !pc[2]) {
                printf("  FAIL d3idx : centre noir, rien de dessiné\n");
                failures++;
            } else
                printf("  ok   d3idx : centre %02x%02x%02x\n", pc[0], pc[1], pc[2]);
        }
    } else if (!strcmp(scene, "d3inter")) {
        /* 21/10/2026 — le fil de DOOM 3 vu par le plugin (docs/d3-plugin-x86.md
           §10) : la boucle de rendu ARB2 d'idTech 4, réduite. Par « lumière » :
           volumes d'ombre (programme de sommets seul, faces alternées,
           couleur masquée), puis interactions (programmes de sommets et de
           fragments, unités 1, 4, 5 reliées à CHAQUE surface, env de sommets
           et de fragments, pointeurs génériques dans un VBO, indices 32 bits
           clients, une matrice par entité). Avant les lumières, un
           remplissage au pipeline fixe qui relie l'unité 0 à chaque surface.
           Mêmes motifs de blocs que DOOM 3 (docs/re/bloc-changements-r4.md
           §4) : court-circuités, refaits par unité, complets. Mélange
           additif : chaque dessin compte dans l'image, comparée À L'OCTET
           entre les modes du plugin (job plugmd5). GLTEST_D3FR=n : n images
           (défaut 2). */
        typedef void (*GenBuffersFn)(GLsizei, GLuint *);
        typedef void (*BindBufferFn)(GLenum, GLuint);
        typedef void (*BufferDataFn)(GLenum, long, const GLvoid *, GLenum);
        typedef void (*DeleteBuffersFn)(GLsizei, const GLuint *);
        typedef void (*gp_f)(GLsizei, GLuint *);
        typedef void (*bp_f)(GLenum, GLuint);
        typedef void (*ps_f)(GLenum, GLenum, GLsizei, const GLvoid *);
        typedef void (*pe_f)(GLenum, GLuint, const GLfloat *);
        typedef void (*va_f)(GLuint, GLint, GLenum, GLboolean, GLsizei, const GLvoid *);
        typedef void (*ea_f)(GLuint);
        typedef void (*at_f)(GLenum);
        GenBuffersFn gen_buffers = (GenBuffersFn)gl_sym("glGenBuffers", "glGenBuffersARB");
        BindBufferFn bind_buffer = (BindBufferFn)gl_sym("glBindBuffer", "glBindBufferARB");
        BufferDataFn buffer_data = (BufferDataFn)gl_sym("glBufferData", "glBufferDataARB");
        DeleteBuffersFn delete_buffers = (DeleteBuffersFn)gl_sym("glDeleteBuffers", "glDeleteBuffersARB");
        gp_f gen = (gp_f)gl_sym("glGenProgramsARB", "glGenProgramsARB");
        bp_f bind = (bp_f)gl_sym("glBindProgramARB", "glBindProgramARB");
        ps_f str = (ps_f)gl_sym("glProgramStringARB", "glProgramStringARB");
        pe_f env = (pe_f)gl_sym("glProgramEnvParameter4fvARB", "glProgramEnvParameter4fvARB");
        va_f vap = (va_f)gl_sym("glVertexAttribPointerARB", "glVertexAttribPointerARB");
        ea_f eva = (ea_f)gl_sym("glEnableVertexAttribArrayARB", "glEnableVertexAttribArrayARB");
        ea_f dva = (ea_f)gl_sym("glDisableVertexAttribArrayARB", "glDisableVertexAttribArrayARB");
        at_f act = (at_f)gl_sym("glActiveTexture", "glActiveTextureARB");
        static const char vp_inter[] =
            "!!ARBvp1.0\n"
            "OPTION ARB_position_invariant;\n"
            "MOV result.texcoord[0], vertex.attrib[8];\n"
            "MAD result.texcoord[1], vertex.attrib[8], program.env[4], program.env[5];\n"
            "MOV result.texcoord[2], vertex.attrib[9];\n"
            "MOV result.color, program.env[6];\n"
            "END\n";
        static const char fp_inter[] =
            "!!ARBfp1.0\n"
            "TEMP a, b, c, d, e;\n"
            "TEX a, fragment.texcoord[0], texture[1], 2D;\n"
            "TEX b, fragment.texcoord[1], texture[4], 2D;\n"
            "TEX c, fragment.texcoord[0], texture[5], 2D;\n"
            "TEX d, fragment.texcoord[2], texture[2], 2D;\n"
            "TEX e, fragment.texcoord[1], texture[3], 2D;\n"
            "MUL a, a, b;\n"
            "MAD a, c, program.env[1], a;\n"
            "MUL a, a, d;\n"
            "MUL a, a, e;\n"
            "MUL result.color, a, program.env[0];\n"
            "END\n";
        static const char vp_shadow[] =
            "!!ARBvp1.0\n"
            "OPTION ARB_position_invariant;\n"
            "MOV result.color, program.env[7];\n"
            "END\n";
        enum { GN = 48, NQ = GN * GN, QPD = 24, NL = 6, NSH = 40, NIN = 120, NFILL = 100,
               NTEX = 8, VW = 16 };
        static float vb[(GN + 1) * (GN + 1) * VW];      /* 64 octets par sommet */
        static GLuint ix[NQ * 6];
        static GLubyte tx[NTEX][4 * 4 * 4];
        GLuint vbo, tex[NTEX], prog[3];
        unsigned long hsh = 2166136261UL;
        int i, j, d, l, s, fr, nfr = getenv("GLTEST_D3FR") ? atoi(getenv("GLTEST_D3FR")) : 2;
        if (!gen_buffers || !bind_buffer || !buffer_data || !delete_buffers || !gen || !bind ||
            !str || !env || !vap || !eva || !dva || !act) {
            fprintf(stderr, "entrées VBO / ARB / multitexture absentes\n");
            return 4;
        }
        for (j = 0; j <= GN; j++)
            for (i = 0; i <= GN; i++) {
                float *v = vb + (j * (GN + 1) + i) * VW;
                hsh = (hsh ^ (unsigned long)(i * 131 + j)) * 16777619UL;
                v[0] = -1.0f + 2.0f * i / GN;
                v[1] = -1.0f + 2.0f * j / GN;
                v[2] = 0.0f;
                v[3] = (float)i / GN;                   /* st */
                v[4] = (float)j / GN;
                v[5] = (float)(hsh & 255) / 255.0f;     /* « tangente » */
                v[6] = (float)((hsh >> 8) & 255) / 255.0f;
                v[7] = (float)((hsh >> 16) & 255) / 255.0f;
                v[8] = 1.0f;
                for (d = 9; d < VW; d++)
                    v[d] = 0.0f;
            }
        for (j = 0; j < GN; j++)
            for (i = 0; i < GN; i++) {
                GLuint a = (GLuint)(j * (GN + 1) + i), *q = ix + (j * GN + i) * 6;
                q[0] = a; q[1] = a + 1; q[2] = a + GN + 2;
                q[3] = a; q[4] = a + GN + 2; q[5] = a + GN + 1;
            }
        for (s = 0; s < NTEX; s++)
            for (i = 0; i < 16; i++) {
                hsh = (hsh ^ (unsigned long)(s * 977 + i)) * 16777619UL;
                tx[s][i * 4 + 0] = (GLubyte)(64 + (hsh & 127));
                tx[s][i * 4 + 1] = (GLubyte)(64 + ((hsh >> 8) & 127));
                tx[s][i * 4 + 2] = (GLubyte)(64 + ((hsh >> 16) & 127));
                tx[s][i * 4 + 3] = 255;
            }
        glGenTextures(NTEX, tex);
        for (s = 0; s < NTEX; s++) {
            glBindTexture(GL_TEXTURE_2D, tex[s]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, tx[s]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        gen(3, prog);
        bind(0x8620, prog[0]);
        str(0x8620, 0x8875, (GLsizei)strlen(vp_inter), vp_inter);
        bind(0x8804, prog[1]);
        str(0x8804, 0x8875, (GLsizei)strlen(fp_inter), fp_inter);
        bind(0x8620, prog[2]);
        str(0x8620, 0x8875, (GLsizei)strlen(vp_shadow), vp_shadow);
        printf("  programmes : erreur GL 0x%x\n", (unsigned)glGetError());
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glMatrixMode(GL_MODELVIEW);  glLoadIdentity();
        glClearColor(0, 0, 0, 1);
        glDisable(GL_DEPTH_TEST);
        gen_buffers(1, &vbo);
        bind_buffer(0x8892, vbo);
        buffer_data(0x8892, sizeof(vb), vb, 0x88E4);
        glEnableClientState(GL_VERTEX_ARRAY);
        glVertexPointer(3, GL_FLOAT, VW * 4, (const GLvoid *)0);
        for (fr = 0; fr < nfr; fr++) {
            GLfloat m[16];
            glClear(GL_COLOR_BUFFER_BIT);
            glDisable(GL_BLEND);
            /* remplissage : pipeline fixe, unité 0 reliée à chaque surface */
            act(0x84C0);
            glEnable(GL_TEXTURE_2D);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glTexCoordPointer(2, GL_FLOAT, VW * 4, (const GLvoid *)12);
            glColor4f(0.25f, 0.25f, 0.25f, 1.0f);
            for (d = 0; d < NFILL; d++) {
                int first = (d * 1237 + fr * 31) % (NQ - QPD);
                glBindTexture(GL_TEXTURE_2D, tex[(d * 5) % NTEX]);
                memset(m, 0, sizeof(m));
                m[0] = m[5] = m[10] = m[15] = 1.0f;
                m[12] = (float)((d * 7) % 13 - 6) / 64.0f;
                m[13] = (float)((d * 11) % 17 - 8) / 64.0f;
                glLoadMatrixf(m);
                glDrawElements(GL_TRIANGLES, QPD * 6, GL_UNSIGNED_INT, ix + first * 6);
            }
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
            glDisable(GL_TEXTURE_2D);
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE);
            for (l = 0; l < NL; l++) {
                GLfloat lc[4], ec[4];
                glEnable(GL_SCISSOR_TEST);
                glScissor((l * 37) % (W / 2), (l * 53) % (H / 2), W / 2 + 8 * l, H / 2 + 5 * l);
                /* volumes d'ombre : programme de sommets seul, couleur masquée */
                glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
                glEnable(GL_CULL_FACE);
                bind(0x8620, prog[2]);
                glEnable(0x8620);
                lc[0] = lc[1] = lc[2] = 0.0f; lc[3] = 1.0f;
                env(0x8620, 7, lc);
                for (s = 0; s < NSH; s++) {
                    int first = (s * 733 + l * 97 + fr * 13) % (NQ - QPD);
                    glCullFace((s & 1) ? GL_FRONT : GL_BACK);
                    if (s % 4 == 0) {
                        memset(m, 0, sizeof(m));
                        m[0] = m[5] = m[10] = m[15] = 1.0f;
                        m[12] = (float)((s * 3 + l) % 9 - 4) / 64.0f;
                        glLoadMatrixf(m);
                    }
                    glDrawElements(GL_TRIANGLES, QPD * 6, GL_UNSIGNED_INT, ix + first * 6);
                }
                glDisable(GL_CULL_FACE);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                /* interactions */
                bind(0x8620, prog[0]);
                bind(0x8804, prog[1]);
                glEnable(0x8804);
                act(0x84C0); glBindTexture(GL_TEXTURE_2D, tex[l % NTEX]);
                act(0x84C2); glBindTexture(GL_TEXTURE_2D, tex[(l + 1) % NTEX]);
                act(0x84C3); glBindTexture(GL_TEXTURE_2D, tex[(l + 2) % NTEX]);
                act(0x84C6); glBindTexture(GL_TEXTURE_2D, tex[(l + 3) % NTEX]);
                eva(8);
                eva(9);
                for (s = 0; s < NIN; s++) {
                    int first = (s * 1009 + l * 59 + fr * 7) % (NQ - QPD);
                    if (s % 5 == 0) {
                        memset(m, 0, sizeof(m));
                        m[0] = m[5] = m[10] = m[15] = 1.0f;
                        m[12] = (float)((s * 7 + l) % 13 - 6) / 64.0f;
                        m[13] = (float)((s * 3 + l) % 11 - 5) / 64.0f;
                        glLoadMatrixf(m);
                    }
                    lc[0] = 1.0f + 0.125f * (s % 3); lc[1] = 0.5f; lc[2] = 0.25f; lc[3] = 0.0f;
                    env(0x8620, 4, lc);
                    env(0x8620, 5, lc + 1);
                    ec[0] = 0.03f * (l + 1); ec[1] = 0.02f; ec[2] = 0.04f; ec[3] = 1.0f;
                    env(0x8620, 6, ec);
                    ec[0] = 0.05f; ec[1] = 0.03f * (s % 4); ec[2] = 0.02f; ec[3] = 1.0f;
                    env(0x8804, 0, ec);
                    env(0x8804, 1, lc);
                    act(0x84C1); glBindTexture(GL_TEXTURE_2D, tex[(s * 3 + l) % NTEX]);
                    act(0x84C4); glBindTexture(GL_TEXTURE_2D, tex[(s * 5 + 1) % NTEX]);
                    act(0x84C5); glBindTexture(GL_TEXTURE_2D, tex[(s * 7 + 2) % NTEX]);
                    vap(8, 2, GL_FLOAT, GL_FALSE, VW * 4, (const GLvoid *)12);
                    vap(9, 3, GL_FLOAT, GL_FALSE, VW * 4, (const GLvoid *)20);
                    glDrawElements(GL_TRIANGLES, QPD * 6, GL_UNSIGNED_INT, ix + first * 6);
                }
                dva(9);
                dva(8);
                glDisable(0x8804);
                glDisable(0x8620);
                glDisable(GL_SCISSOR_TEST);
            }
            act(0x84C0);
            glFlush();
        }
        glDisableClientState(GL_VERTEX_ARRAY);
        bind_buffer(0x8892, 0);
        delete_buffers(1, &vbo);
        glDisable(GL_BLEND);
        glFinish();
        {   /* témoin grossier : quelque chose a été dessiné */
            unsigned char pc[4] = { 0, 0, 0, 0 };
            glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pc);
            if (!pc[0] && !pc[1] && !pc[2]) {
                printf("  FAIL d3inter : centre noir, rien de dessiné\n");
                failures++;
            } else
                printf("  ok   d3inter : centre %02x%02x%02x\n", pc[0], pc[1], pc[2]);
        }
        glDeleteTextures(NTEX, tex);
    } else if (!strcmp(scene, "r4")) {
        /* Relevé R4 du lot 3 du verdict unique (docs/re/bloc-changements-r4.md) :
           quel bit du bloc de changements gctx+0x310 pose chaque appel GL.
           Chaque étape fait UN seul changement puis un glDrawArrays par VBO ;
           le plugin, sous POMPPC_GL_BLOCKDUMP=0:1000000, écrit sur stderr le
           bloc de chaque gldUpdateDispatch (« BLOC dispatch … ») et chaque
           dessin (« BLOC dessin … ») : lancé avec 2>&1, la ligne « R4 <appel> »
           précède le bloc que cet appel a fait poser. Pas de témoin : c'est
           une sonde (code 0 si toutes les entrées existent). */
        typedef void (*gp_f)(GLsizei, GLuint *);
        typedef void (*bp_f)(GLenum, GLuint);
        typedef void (*ps_f)(GLenum, GLenum, GLsizei, const GLvoid *);
        typedef void (*pe_f)(GLenum, GLuint, const GLfloat *);
        typedef void (*va_f)(GLuint, GLint, GLenum, GLboolean, GLsizei, const GLvoid *);
        typedef void (*ea_f)(GLuint);
        typedef void (*bd_f)(GLenum, long, const GLvoid *, GLenum);
        typedef void (*bs_f)(GLenum, long, long, const GLvoid *);
        typedef void (*at_f)(GLenum);
        typedef void (*db_f)(GLclampd, GLclampd);
        gp_f genp = (gp_f)gl_sym("glGenProgramsARB", "glGenProgramsARB");
        bp_f bindp = (bp_f)gl_sym("glBindProgramARB", "glBindProgramARB");
        ps_f strp = (ps_f)gl_sym("glProgramStringARB", "glProgramStringARB");
        pe_f env = (pe_f)gl_sym("glProgramEnvParameter4fvARB", "glProgramEnvParameter4fvARB");
        pe_f loc = (pe_f)gl_sym("glProgramLocalParameter4fvARB", "glProgramLocalParameter4fvARB");
        va_f vap = (va_f)gl_sym("glVertexAttribPointerARB", "glVertexAttribPointerARB");
        ea_f eva = (ea_f)gl_sym("glEnableVertexAttribArrayARB", "glEnableVertexAttribArrayARB");
        ea_f dva = (ea_f)gl_sym("glDisableVertexAttribArrayARB", "glDisableVertexAttribArrayARB");
        gp_f genb = (gp_f)gl_sym("glGenBuffersARB", "glGenBuffers");
        bp_f bindb = (bp_f)gl_sym("glBindBufferARB", "glBindBuffer");
        bd_f datab = (bd_f)gl_sym("glBufferDataARB", "glBufferData");
        bs_f subb = (bs_f)gl_sym("glBufferSubDataARB", "glBufferSubData");
        at_f actt = (at_f)gl_sym("glActiveTextureARB", "glActiveTexture");
        at_f cactt = (at_f)gl_sym("glClientActiveTextureARB", "glClientActiveTexture");
        at_f asf = (at_f)gl_sym("glActiveStencilFaceEXT", "glActiveStencilFaceEXT");
        db_f dbounds = (db_f)gl_sym("glDepthBoundsEXT", "glDepthBoundsEXT");
        at_f beq = (at_f)gl_sym("glBlendEquation", "glBlendEquationEXT");
        pp_fv ppv = (pp_fv)gl_sym("glPointParameterfvARB", "glPointParameterfv");
        static const GLubyte stip[128] = { 0x55 };
        GLfloat att[3] = { 1.0f, 0.5f, 0.0f };
        static const char vp_a[] =
            "!!ARBvp1.0\n"
            "DP4 result.position.x, state.matrix.mvp.row[0], vertex.position;\n"
            "DP4 result.position.y, state.matrix.mvp.row[1], vertex.position;\n"
            "DP4 result.position.z, state.matrix.mvp.row[2], vertex.position;\n"
            "DP4 result.position.w, state.matrix.mvp.row[3], vertex.position;\n"
            "MUL result.color, vertex.attrib[1], program.env[0];\n"
            "MOV result.texcoord[0], vertex.texcoord[0];\n"
            "END\n";
        static const char vp_b[] =
            "!!ARBvp1.0\n"
            "DP4 result.position.x, state.matrix.mvp.row[0], vertex.position;\n"
            "DP4 result.position.y, state.matrix.mvp.row[1], vertex.position;\n"
            "DP4 result.position.z, state.matrix.mvp.row[2], vertex.position;\n"
            "DP4 result.position.w, state.matrix.mvp.row[3], vertex.position;\n"
            "MOV result.color, program.local[0];\n"
            "MOV result.texcoord[0], vertex.texcoord[0];\n"
            "END\n";
        static const char fp_a[] =
            "!!ARBfp1.0\nTEMP t;\nTEX t, fragment.texcoord[0], texture[0], 2D;\n"
            "MUL result.color, t, program.env[0];\nEND\n";
        static const char fp_b[] =
            "!!ARBfp1.0\nTEMP t;\nTEX t, fragment.texcoord[0], texture[4], 2D;\n"
            "MUL result.color, t, program.local[0];\nEND\n";
        static const GLfloat pos[3 * 2] = { 4, 4, 60, 4, 4, 60 };
        static const GLfloat tc[3 * 2] = { 0, 0, 1, 0, 0, 1 };
        static const GLfloat col[3 * 4] = { 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1 };
        static const GLubyte texel[2][16] = {
            { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255 },
            { 0, 255, 255, 255, 255, 0, 255, 255, 255, 255, 0, 255, 0, 0, 0, 255 } };
        static const GLubyte one_texel[4] = { 128, 128, 128, 255 };
        GLfloat v4[4] = { 0.5f, 0.25f, 1.0f, 1.0f }, m[16];
        GLuint tex[4], buf[5], prog[4];
        int k;
#define R4_TEX2D   0x0DE1
#define R4_CUBE    0x8513
#define R4_VP      0x8620
#define R4_FP      0x8804
#define R4_ASCII   0x8875
#define R4_ARRAY   0x8892
#define R4_ELEMS   0x8893
#define R4_TEX(u)  (0x84C0 + (u))
#define R4_D()     glDrawArrays(GL_TRIANGLES, 0, 3)
#define R4(name, stmt) do { printf("R4 %s\n", name); stmt; R4_D(); } while (0)
        if (!genp || !bindp || !strp || !env || !loc || !vap || !eva || !dva || !genb ||
            !bindb || !datab || !subb || !actt || !cactt) {
            printf("FAIL entrées ARB absentes\n");
            failures++;
            return 4;
        }
        for (k = 0; k < 16; k++)
            m[k] = (k % 5 == 0) ? 1.0f : 0.0f;
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glGenTextures(4, tex);
        for (k = 0; k < 2; k++) {
            glBindTexture(R4_TEX2D, tex[k]);
            glTexImage2D(R4_TEX2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel[k]);
            glTexParameteri(R4_TEX2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(R4_TEX2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        glBindTexture(R4_CUBE, tex[2]);
        for (k = 0; k < 6; k++)
            glTexImage2D(0x8515 + k, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, one_texel);
        glTexParameteri(R4_CUBE, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(R4_CUBE, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTexture(R4_CUBE, 0);
        genb(5, buf);
        bindb(R4_ARRAY, buf[0]); datab(R4_ARRAY, sizeof(pos), pos, 0x88E4);
        bindb(R4_ARRAY, buf[1]); datab(R4_ARRAY, sizeof(tc), tc, 0x88E4);
        bindb(R4_ARRAY, buf[2]); datab(R4_ARRAY, sizeof(col), col, 0x88E4);
        bindb(R4_ARRAY, buf[3]); datab(R4_ARRAY, sizeof(pos), pos, 0x88E4);
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        bindb(R4_ARRAY, buf[0]); glVertexPointer(2, GL_FLOAT, 0, 0);
        bindb(R4_ARRAY, buf[1]); glTexCoordPointer(2, GL_FLOAT, 0, 0);
        glBindTexture(R4_TEX2D, tex[0]);
        glEnable(R4_TEX2D);
        glDisable(GL_DEPTH_TEST);
        printf("R4 départ\n");
        R4_D(); R4_D();

        /* ── pipeline fixe ── */
        R4("rien (témoin : aucun changement)", (void)0);
        R4("glBindTexture 2D unité 0 (autre texture)", glBindTexture(R4_TEX2D, tex[1]));
        R4("glBindTexture 2D unité 0 (la même)", glBindTexture(R4_TEX2D, tex[1]));
        R4("glBindTexture 2D unité 0 (retour)", glBindTexture(R4_TEX2D, tex[0]));
        R4("glActiveTexture unité 1", actt(R4_TEX(1)));
        R4("glBindTexture 2D unité 1 (unité éteinte)", glBindTexture(R4_TEX2D, tex[1]));
        R4("glEnable TEXTURE_2D unité 1", glEnable(R4_TEX2D));
        R4("glBindTexture 2D unité 1 (unité allumée)", glBindTexture(R4_TEX2D, tex[0]));
        R4("glDisable TEXTURE_2D unité 1", glDisable(R4_TEX2D));
        R4("glBindTexture CUBE unité 1", glBindTexture(R4_CUBE, tex[2]));
        R4("glEnable TEXTURE_CUBE_MAP unité 1", glEnable(R4_CUBE));
        R4("glDisable TEXTURE_CUBE_MAP unité 1", glDisable(R4_CUBE));
        R4("glActiveTexture unité 4", actt(R4_TEX(4)));
        R4("glBindTexture 2D unité 4", glBindTexture(R4_TEX2D, tex[1]));
        R4("glActiveTexture unité 5", actt(R4_TEX(5)));
        R4("glBindTexture 2D unité 5", glBindTexture(R4_TEX2D, tex[1]));
        R4("glActiveTexture unité 0", actt(R4_TEX(0)));
        R4("glClientActiveTexture unité 1", cactt(R4_TEX(1)));
        R4("glClientActiveTexture unité 0", cactt(R4_TEX(0)));
        R4("glDisable TEXTURE_2D unité 0", glDisable(R4_TEX2D));
        R4("glEnable TEXTURE_2D unité 0", glEnable(R4_TEX2D));
        R4("glTexEnvi MODE REPLACE", glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE));
        R4("glTexEnvi MODE MODULATE", glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE));
        R4("glTexEnvfv COLOR", glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, v4));
        R4("glTexParameteri MIN_FILTER LINEAR", glTexParameteri(R4_TEX2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        R4("glTexParameteri WRAP_S CLAMP", glTexParameteri(R4_TEX2D, GL_TEXTURE_WRAP_S, GL_CLAMP));
        R4("glTexSubImage2D (texture liée)", glTexSubImage2D(R4_TEX2D, 0, 0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, texel[1]));
        R4("glTexImage2D (texture liée)", glTexImage2D(R4_TEX2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel[0]));
        R4("glEnable BLEND", glEnable(GL_BLEND));
        R4("glBlendFunc", glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        R4("glDisable BLEND", glDisable(GL_BLEND));
        R4("glEnable DEPTH_TEST", glEnable(GL_DEPTH_TEST));
        R4("glDepthFunc LEQUAL", glDepthFunc(GL_LEQUAL));
        R4("glDepthMask FALSE", glDepthMask(GL_FALSE));
        R4("glDepthMask TRUE", glDepthMask(GL_TRUE));
        R4("glDisable DEPTH_TEST", glDisable(GL_DEPTH_TEST));
        R4("glDepthRange", glDepthRange(0.0, 0.5));
        R4("glEnable STENCIL_TEST", glEnable(GL_STENCIL_TEST));
        R4("glStencilFunc", glStencilFunc(GL_ALWAYS, 1, 255));
        R4("glStencilOp", glStencilOp(GL_KEEP, GL_INCR, GL_KEEP));
        R4("glStencilMask", glStencilMask(15));
        if (asf) {
            R4("glEnable STENCIL_TEST_TWO_SIDE_EXT", glEnable(0x8910));
            R4("glActiveStencilFaceEXT BACK", asf(GL_BACK));
            R4("glStencilOp (face arrière)", glStencilOp(GL_KEEP, GL_DECR, GL_KEEP));
            R4("glActiveStencilFaceEXT FRONT", asf(GL_FRONT));
            R4("glDisable STENCIL_TEST_TWO_SIDE_EXT", glDisable(0x8910));
        } else {
            printf("R4 glActiveStencilFaceEXT absent\n");
        }
        R4("glDisable STENCIL_TEST", glDisable(GL_STENCIL_TEST));
        if (dbounds) {
            R4("glDepthBoundsEXT", dbounds(0.0, 0.9));
        } else {
            printf("R4 glDepthBoundsEXT absent\n");
        }
        R4("glEnable ALPHA_TEST", glEnable(GL_ALPHA_TEST));
        R4("glAlphaFunc", glAlphaFunc(GL_GREATER, 0.5f));
        R4("glDisable ALPHA_TEST", glDisable(GL_ALPHA_TEST));
        R4("glEnable CULL_FACE", glEnable(GL_CULL_FACE));
        R4("glCullFace FRONT", glCullFace(GL_FRONT));
        R4("glFrontFace CW", glFrontFace(GL_CW));
        R4("glDisable CULL_FACE", glDisable(GL_CULL_FACE));
        R4("glEnable SCISSOR_TEST", glEnable(GL_SCISSOR_TEST));
        R4("glScissor", glScissor(0, 0, 32, 32));
        R4("glDisable SCISSOR_TEST", glDisable(GL_SCISSOR_TEST));
        R4("glViewport", glViewport(0, 0, W - 1, H - 1));
        R4("glEnable POLYGON_OFFSET_FILL", glEnable(GL_POLYGON_OFFSET_FILL));
        R4("glPolygonOffset", glPolygonOffset(1.0f, 2.0f));
        R4("glDisable POLYGON_OFFSET_FILL", glDisable(GL_POLYGON_OFFSET_FILL));
        R4("glColorMask", glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE));
        R4("glColorMask (retour)", glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
        R4("glColor4f", glColor4f(0.5f, 0.5f, 1.0f, 1.0f));
        R4("glColor4f (autre)", glColor4f(1.0f, 0.5f, 1.0f, 1.0f));
        R4("glMatrixMode PROJECTION", glMatrixMode(GL_PROJECTION));
        R4("glLoadMatrixf PROJECTION", glLoadMatrixf(m));
        R4("glMatrixMode MODELVIEW", glMatrixMode(GL_MODELVIEW));
        R4("glLoadMatrixf MODELVIEW", glLoadMatrixf(m));
        R4("glLoadIdentity MODELVIEW", glLoadIdentity());
        R4("glMatrixMode TEXTURE", glMatrixMode(GL_TEXTURE));
        R4("glLoadMatrixf TEXTURE", glLoadMatrixf(m));
        R4("glMatrixMode MODELVIEW (retour)", glMatrixMode(GL_MODELVIEW));
        R4("glShadeModel FLAT", glShadeModel(GL_FLAT));
        R4("glShadeModel SMOOTH", glShadeModel(GL_SMOOTH));
        R4("glEnable LIGHTING", glEnable(GL_LIGHTING));
        R4("glLightfv", glLightfv(GL_LIGHT0, GL_DIFFUSE, v4));
        R4("glDisable LIGHTING", glDisable(GL_LIGHTING));
        R4("glEnable FOG", glEnable(GL_FOG));
        R4("glFogf", glFogf(GL_FOG_DENSITY, 0.5f));
        R4("glDisable FOG", glDisable(GL_FOG));
        R4("glEnable TEXTURE_GEN_S", glEnable(GL_TEXTURE_GEN_S));
        R4("glDisable TEXTURE_GEN_S", glDisable(GL_TEXTURE_GEN_S));
        R4("glEnable COLOR_LOGIC_OP", glEnable(GL_COLOR_LOGIC_OP));
        R4("glDisable COLOR_LOGIC_OP", glDisable(GL_COLOR_LOGIC_OP));
        R4("glPolygonMode LINE", glPolygonMode(GL_FRONT_AND_BACK, GL_LINE));
        R4("glPolygonMode FILL", glPolygonMode(GL_FRONT_AND_BACK, GL_FILL));
        R4("glLineWidth", glLineWidth(2.0f));
        R4("glPointSize", glPointSize(2.0f));
        R4("glClearColor", glClearColor(1, 0, 0, 1));
        R4("glPixelStorei", glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
        R4("glHint", glHint(GL_PERSPECTIVE_CORRECTION_HINT, GL_NICEST));
        R4("glHint FOG_HINT", glHint(GL_FOG_HINT, GL_NICEST));
        /* ce que geom_ok, accel_ok_for et geom_format lisent encore */
        R4("glEnable COLOR_SUM", glEnable(0x8458));
        R4("glDisable COLOR_SUM", glDisable(0x8458));
        R4("glFogi FOG_COORDINATE_SOURCE", glFogi(0x8450, 0x8451));
        R4("glFogi FOG_COORDINATE_SOURCE (retour)", glFogi(0x8450, 0x8452));
        R4("glFogi FOG_MODE", glFogi(GL_FOG_MODE, GL_LINEAR));
        R4("glEnable LINE_SMOOTH", glEnable(GL_LINE_SMOOTH));
        R4("glDisable LINE_SMOOTH", glDisable(GL_LINE_SMOOTH));
        R4("glEnable LINE_STIPPLE", glEnable(GL_LINE_STIPPLE));
        R4("glLineStipple", glLineStipple(1, 0x0f0f));
        R4("glDisable LINE_STIPPLE", glDisable(GL_LINE_STIPPLE));
        R4("glEnable POINT_SMOOTH", glEnable(GL_POINT_SMOOTH));
        R4("glDisable POINT_SMOOTH", glDisable(GL_POINT_SMOOTH));
        if (ppv) {
            R4("glPointParameterfv DISTANCE_ATTENUATION", ppv(0x8129, att));
            att[1] = 0.0f;
            R4("glPointParameterfv DISTANCE_ATTENUATION (retour)", ppv(0x8129, att));
        } else {
            printf("R4 glPointParameterfv absent\n");
        }
        R4("glEnable POLYGON_SMOOTH", glEnable(GL_POLYGON_SMOOTH));
        R4("glDisable POLYGON_SMOOTH", glDisable(GL_POLYGON_SMOOTH));
        R4("glEnable POLYGON_STIPPLE", glEnable(GL_POLYGON_STIPPLE));
        R4("glPolygonStipple", glPolygonStipple(stip));
        R4("glDisable POLYGON_STIPPLE", glDisable(GL_POLYGON_STIPPLE));
        R4("glLogicOp", glLogicOp(GL_XOR));
        if (beq) {
            R4("glBlendEquation", beq(0x8007));
            R4("glBlendEquation (retour)", beq(0x8006));
        } else {
            printf("R4 glBlendEquation absent\n");
        }
        R4("glTexEnvi MODE COMBINE", glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, 0x8570));
        R4("glTexEnvi COMBINE_RGB", glTexEnvi(GL_TEXTURE_ENV, 0x8571, GL_ADD));
        R4("glTexEnvi MODE MODULATE (retour)", glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE));
        R4("glEnable NORMALIZE", glEnable(GL_NORMALIZE));
        R4("glDisable NORMALIZE", glDisable(GL_NORMALIZE));
        R4("glEnable COLOR_MATERIAL", glEnable(GL_COLOR_MATERIAL));
        R4("glDisable COLOR_MATERIAL", glDisable(GL_COLOR_MATERIAL));
        R4("glMaterialfv", glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, v4));
        R4("glLightModeli", glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 1));
        R4("glEnable LIGHT0", glEnable(GL_LIGHT0));
        R4("glDisable LIGHT0", glDisable(GL_LIGHT0));
        R4("glTexGeni S", glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP));
        R4("glEnable CLIP_PLANE0", glEnable(GL_CLIP_PLANE0));
        R4("glDisable CLIP_PLANE0", glDisable(GL_CLIP_PLANE0));
        R4("glDrawBuffer BACK", glDrawBuffer(GL_BACK));
        R4("glDrawBuffer FRONT", glDrawBuffer(GL_FRONT));
        R4("glReadBuffer", glReadBuffer(GL_BACK));
        /* Relevé R5 (lot 4, 26/09) : le reste de ce que compute_state lit —
           pose-t-il un bit du bloc ? (docs/re/etude-court-circuit-glengine.md §5) */
        {
            typedef void (*bc_f)(GLclampf, GLclampf, GLclampf, GLclampf);
            typedef void (*bfs_f)(GLenum, GLenum, GLenum, GLenum);
            typedef void (*pf_f)(GLenum, GLfloat);
            bc_f bcol = (bc_f)gl_sym("glBlendColor", "glBlendColorEXT");
            bfs_f bfs = (bfs_f)gl_sym("glBlendFuncSeparate", "glBlendFuncSeparateEXT");
            pf_f ppf = (pf_f)gl_sym("glPointParameterfARB", "glPointParameterf");
            GLfloat fc[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
            R4("R5 glEnable BLEND", glEnable(GL_BLEND));
            if (bcol) {
                R4("R5 glBlendColor", bcol(0.25f, 0.5f, 0.75f, 1.0f));
                R4("R5 glBlendColor (autre)", bcol(0.5f, 0.5f, 0.5f, 0.5f));
            } else {
                printf("R4 R5 glBlendColor absent\n");
            }
            if (bfs)
                R4("R5 glBlendFuncSeparate", bfs(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO));
            else
                printf("R4 R5 glBlendFuncSeparate absent\n");
            R4("R5 glBlendFunc", glBlendFunc(GL_ONE, GL_ZERO));
            R4("R5 glDisable BLEND", glDisable(GL_BLEND));
            R4("R5 glClearStencil", glClearStencil(3));
            R4("R5 glClearStencil (autre)", glClearStencil(0));
            R4("R5 glClearDepth", glClearDepth(0.5));
            R4("R5 glStencilMask (autre)", glStencilMask(255));
            R4("R5 glEnable STENCIL_TEST", glEnable(GL_STENCIL_TEST));
            R4("R5 glStencilFunc (réf seule)", glStencilFunc(GL_ALWAYS, 2, 255));
            R4("R5 glStencilFunc (masque seul)", glStencilFunc(GL_ALWAYS, 2, 15));
            R4("R5 glDisable STENCIL_TEST", glDisable(GL_STENCIL_TEST));
            R4("R5 glEnable ALPHA_TEST", glEnable(GL_ALPHA_TEST));
            R4("R5 glAlphaFunc (réf seule)", glAlphaFunc(GL_GREATER, 0.25f));
            R4("R5 glDisable ALPHA_TEST", glDisable(GL_ALPHA_TEST));
            R4("R5 glEnable SCISSOR_TEST", glEnable(GL_SCISSOR_TEST));
            R4("R5 glScissor (autre)", glScissor(1, 2, 30, 31));
            R4("R5 glDisable SCISSOR_TEST", glDisable(GL_SCISSOR_TEST));
            R4("R5 glScissor (test éteint)", glScissor(0, 0, W, H));
            R4("R5 glColorMaterial", glColorMaterial(GL_FRONT, GL_AMBIENT));
            R4("R5 glColorMaterial (retour)", glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE));
            R4("R5 glEnable RESCALE_NORMAL", glEnable(0x803A));
            R4("R5 glDisable RESCALE_NORMAL", glDisable(0x803A));
            R4("R5 glLightModeli LOCAL_VIEWER", glLightModeli(0x0B51, 1));
            R4("R5 glLightModeli COLOR_CONTROL", glLightModeli(0x81F8, 0x81FA));
            R4("R5 glLightModeli COLOR_CONTROL (retour)", glLightModeli(0x81F8, 0x81F9));
            R4("R5 glLightModeli TWO_SIDE (retour)", glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 0));
            R4("R5 glTexEnvf LOD_BIAS", glTexEnvf(0x8500, 0x8501, 1.0f));
            R4("R5 glTexEnvf LOD_BIAS (retour)", glTexEnvf(0x8500, 0x8501, 0.0f));
            R4("R5 glTexEnvfv ENV_COLOR", glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, fc));
            R4("R5 glEnable POLYGON_OFFSET_LINE", glEnable(0x2A02));
            R4("R5 glDisable POLYGON_OFFSET_LINE", glDisable(0x2A02));
            R4("R5 glEnable POLYGON_OFFSET_POINT", glEnable(0x2A01));
            R4("R5 glDisable POLYGON_OFFSET_POINT", glDisable(0x2A01));
            R4("R5 glPolygonOffset (test éteint)", glPolygonOffset(3.0f, 4.0f));
            if (ppf) {
                R4("R5 glPointParameterf SIZE_MIN", ppf(0x8126, 2.0f));
                R4("R5 glPointParameterf SIZE_MAX", ppf(0x8127, 8.0f));
                R4("R5 glPointParameterf FADE", ppf(0x8128, 0.5f));
            } else {
                printf("R4 R5 glPointParameterf absent\n");
            }
            R4("R5 glFogfv FOG_COLOR", glFogfv(GL_FOG_COLOR, fc));
            R4("R5 glFogf FOG_START", glFogf(GL_FOG_START, 2.0f));
            R4("R5 glFogf FOG_END", glFogf(GL_FOG_END, 20.0f));
            R4("R5 glLineStipple (motif seul)", glLineStipple(2, 0x00ff));
            R4("R5 glDepthFunc", glDepthFunc(GL_LEQUAL));
            R4("R5 glEnable DEPTH_TEST", glEnable(GL_DEPTH_TEST));
            R4("R5 glDisable DEPTH_TEST", glDisable(GL_DEPTH_TEST));
            R4("R5 glEnable DITHER", glEnable(GL_DITHER));
            R4("R5 rien (témoin)", (void)0);
        }
        /* tableaux et VBO */
        R4("glEnableClientState COLOR_ARRAY", (bindb(R4_ARRAY, buf[2]), glColorPointer(4, GL_FLOAT, 0, 0), glEnableClientState(GL_COLOR_ARRAY)));
        R4("glDisableClientState COLOR_ARRAY", glDisableClientState(GL_COLOR_ARRAY));
        R4("glBindBufferARB ARRAY seul", bindb(R4_ARRAY, buf[3]));
        R4("glVertexPointer (autre VBO)", glVertexPointer(2, GL_FLOAT, 0, 0));
        R4("glVertexPointer (même VBO, même décalage)", glVertexPointer(2, GL_FLOAT, 0, 0));
        R4("glBindBufferARB + glVertexPointer (retour)", (bindb(R4_ARRAY, buf[0]), glVertexPointer(2, GL_FLOAT, 0, 0)));
        R4("glTexCoordPointer (décalage 0, autre VBO)", (bindb(R4_ARRAY, buf[1]), glTexCoordPointer(2, GL_FLOAT, 0, 0)));
        R4("glTexCoordPointer (3 composantes)", glTexCoordPointer(3, GL_FLOAT, 0, 0));
        R4("glTexCoordPointer (2 composantes)", glTexCoordPointer(2, GL_FLOAT, 0, 0));
        R4("glBufferSubDataARB (VBO lié en positions)", (bindb(R4_ARRAY, buf[0]), subb(R4_ARRAY, 0, sizeof(pos), pos)));
        R4("glBufferDataARB (VBO lié en positions)", datab(R4_ARRAY, sizeof(pos), pos, 0x88E4));
        R4("glBindBufferARB ELEMENT_ARRAY", bindb(R4_ELEMS, buf[4]));
        R4("glBindBufferARB ELEMENT_ARRAY 0", bindb(R4_ELEMS, 0));

        /* ── programmes ARB ── */
        genp(4, prog);
        bindp(R4_VP, prog[0]); strp(R4_VP, R4_ASCII, (GLsizei)strlen(vp_a), vp_a);
        bindp(R4_VP, prog[1]); strp(R4_VP, R4_ASCII, (GLsizei)strlen(vp_b), vp_b);
        bindp(R4_FP, prog[2]); strp(R4_FP, R4_ASCII, (GLsizei)strlen(fp_a), fp_a);
        bindp(R4_FP, prog[3]); strp(R4_FP, R4_ASCII, (GLsizei)strlen(fp_b), fp_b);
        printf("R4 programmes : erreur GL 0x%x\n", (unsigned)glGetError());
        bindp(R4_VP, prog[0]);
        bindp(R4_FP, prog[2]);
        env(R4_VP, 0, v4);
        env(R4_FP, 0, v4);
        bindb(R4_ARRAY, buf[2]);
        vap(1, 4, GL_FLOAT, GL_FALSE, 0, 0);
        eva(1);
        R4("glEnable VERTEX_PROGRAM_ARB", glEnable(R4_VP));
        R4("glEnable FRAGMENT_PROGRAM_ARB", glEnable(R4_FP));
        R4("rien sous programmes (témoin)", (void)0);
        R4("glProgramEnvParameter4fvARB VP", env(R4_VP, 0, v4));
        R4("glProgramEnvParameter4fvARB VP (autre indice)", env(R4_VP, 5, v4));
        R4("glProgramEnvParameter4fvARB FP", env(R4_FP, 0, v4));
        R4("glProgramLocalParameter4fvARB VP (programme lié)", loc(R4_VP, 0, v4));
        R4("glProgramLocalParameter4fvARB FP (programme lié)", loc(R4_FP, 0, v4));
        R4("glBindProgramARB VP (autre)", bindp(R4_VP, prog[1]));
        R4("glBindProgramARB VP (le même)", bindp(R4_VP, prog[1]));
        R4("glProgramLocalParameter4fvARB VP (autre programme lié)", loc(R4_VP, 0, v4));
        R4("glBindProgramARB FP (autre)", bindp(R4_FP, prog[3]));
        R4("glBindProgramARB VP (retour)", bindp(R4_VP, prog[0]));
        R4("glBindProgramARB FP (retour)", bindp(R4_FP, prog[2]));
        R4("glVertexAttribPointerARB 1 (même VBO)", vap(1, 4, GL_FLOAT, GL_FALSE, 0, 0));
        R4("glVertexAttribPointerARB 1 (autre décalage)", vap(1, 4, GL_FLOAT, GL_FALSE, 0, (const GLvoid *)16));
        R4("glVertexAttribPointerARB 1 (3 composantes)", vap(1, 3, GL_FLOAT, GL_FALSE, 0, 0));
        R4("glVertexAttribPointerARB 1 (retour)", vap(1, 4, GL_FLOAT, GL_FALSE, 0, 0));
        R4("glEnableVertexAttribArrayARB 2", (vap(2, 4, GL_FLOAT, GL_FALSE, 0, 0), eva(2)));
        R4("glDisableVertexAttribArrayARB 2", dva(2));
        R4("glActiveTexture unité 4 (sous programme)", actt(R4_TEX(4)));
        R4("glBindTexture 2D unité 4 (sous programme)", glBindTexture(R4_TEX2D, tex[0]));
        R4("glActiveTexture unité 0 (sous programme)", actt(R4_TEX(0)));
        R4("glBindTexture 2D unité 0 (sous programme)", glBindTexture(R4_TEX2D, tex[1]));
        R4("glEnable BLEND (sous programme)", glEnable(GL_BLEND));
        R4("glDisable BLEND (sous programme)", glDisable(GL_BLEND));
        R4("glEnable STENCIL_TEST (sous programme)", glEnable(GL_STENCIL_TEST));
        R4("glStencilFunc (sous programme)", glStencilFunc(GL_EQUAL, 0, 255));
        R4("glDisable STENCIL_TEST (sous programme)", glDisable(GL_STENCIL_TEST));
        R4("glDepthFunc (sous programme)", glDepthFunc(GL_LESS));
        R4("glLoadMatrixf MODELVIEW (sous programme)", glLoadMatrixf(m));
        R4("glColor4f (sous programme)", glColor4f(1, 1, 1, 1));
        R4("glDisable FRAGMENT_PROGRAM_ARB", glDisable(R4_FP));
        R4("glDisable VERTEX_PROGRAM_ARB", glDisable(R4_VP));
        dva(1);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);
        bindb(R4_ARRAY, 0);
        glFinish();
        printf("R4 fin : erreur GL 0x%x\n", (unsigned)glGetError());
#undef R4
#undef R4_D
    } else if (!strcmp(scene, "tclprobe")) {
        /* Sonde des codes du descripteur de sortie de sommet (docs/re/
           descripteur-de-sommet.md). UN triangle, tous les attributs
           DISTINCTS et reconnaissables dans le vidage de EndPrimitiveBuffer.
           Ne vérifie aucun pixel : c'est la trace qui est le résultat. */
        static const float pos[3][3] = { {1,2,3}, {4,5,6}, {7,8,9} };
        static const float nrm[3][3] = { {0.1f,0.2f,0.3f}, {0.4f,0.5f,0.6f},
                                         {0.7f,0.8f,0.9f} };
        static const float col[3][4] = { {0.11f,0.22f,0.33f,0.44f},
                                         {0.51f,0.52f,0.53f,0.54f},
                                         {0.61f,0.62f,0.63f,0.64f} };
        static const float sec[3][3] = { {0.71f,0.72f,0.73f},
                                         {0.74f,0.75f,0.76f},
                                         {0.77f,0.78f,0.79f} };
        static const float t0c[3][2] = { {0.5f,0.25f}, {1.5f,1.25f}, {2.5f,2.25f} };
        static const float t1c[3][2] = { {0.75f,0.125f}, {1.75f,1.125f}, {2.75f,2.125f} };
        static const float fogc[3]   = { 0.9f, 1.9f, 2.9f };
        static const GLushort idx[3] = { 0, 1, 2 };
        static const float clip[3][3] = { {-5,-1,0}, {5,-1,0}, {0,5,0} };
        const char *mode = getenv("TCLP_MODE") ? getenv("TCLP_MODE") : "imm";
        const float *P = getenv("TCLP_CLIP") ? &clip[0][0] : &pos[0][0];
        GLuint tex = 0, lst = 0;
        int i;

        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        if (getenv("TCLP_PERSP"))
            glFrustum(-1, 1, -1, 1, 1, 100);
        glMatrixMode(GL_MODELVIEW);  glLoadIdentity();
        if (!getenv("TCLP_CLIP"))
            glTranslatef(10, 20, 30);       /* modèle-vue reconnaissable */
        if (getenv("TCLP_TEXMAT")) {
            glMatrixMode(GL_TEXTURE); glLoadIdentity();
            glTranslatef(100, 200, 0);
            glMatrixMode(GL_MODELVIEW);
        }
        if (getenv("TCLP_TEX")) {
            static unsigned char t[4 * 4 * 4];
            for (i = 0; i < 4 * 4 * 4; i++) t[i] = (unsigned char)(i * 4);
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, t);
            glEnable(GL_TEXTURE_2D);
        }
        if (getenv("TCLP_TEXGEN")) {
            static const GLfloat ps[4] = { 1, 0, 0, 0.5f };
            static const GLfloat pt[4] = { 0, 1, 0, 0.25f };
            glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
            glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
            glTexGenfv(GL_S, GL_OBJECT_PLANE, ps);
            glTexGenfv(GL_T, GL_OBJECT_PLANE, pt);
            glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T);
        }
        if (getenv("TCLP_LIGHT")) {
            static const GLfloat dir[4] = { 0, 0, 1, 0 };   /* directionnelle */
            static const GLfloat dif[4] = { 1, 1, 1, 1 };
            static const GLfloat amb[4] = { 0.25f, 0.25f, 0.25f, 1 };
            glLightfv(GL_LIGHT0, GL_POSITION, dir);
            glLightfv(GL_LIGHT0, GL_DIFFUSE, dif);
            glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
            glEnable(GL_LIGHT0);
            glEnable(GL_LIGHTING);
            if (getenv("TCLP_COLORMAT")) {
                glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
                glEnable(GL_COLOR_MATERIAL);
            }
            if (getenv("TCLP_TWOSIDE"))
                glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 1);
        }
        if (getenv("TCLP_MATERIAL")) {
            static const GLfloat amb[4] = { 0.31f, 0.32f, 0.33f, 0.34f };
            static const GLfloat dif[4] = { 0.41f, 0.42f, 0.43f, 0.44f };
            static const GLfloat spe[4] = { 0.81f, 0.82f, 0.83f, 0.84f };
            static const GLfloat emi[4] = { 0.91f, 0.92f, 0.93f, 0.94f };
            glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, amb);
            glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, dif);
            glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, spe);
            glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, emi);
        }
        if (getenv("TCLP_CULL")) {
            glCullFace(getenv("TCLP_CULLFRONT") ? GL_FRONT : GL_BACK);
            glEnable(GL_CULL_FACE);
        }
        if (getenv("TCLP_FOG")) {
            glFogi(GL_FOG_MODE, GL_LINEAR);
            glEnable(GL_FOG);
            if (getenv("TCLP_FOGCOORD"))
                glFogi(0x8450 /* GL_FOG_COORDINATE_SOURCE */,
                       0x8451 /* GL_FOG_COORDINATE */);
        }
        if (getenv("TCLP_SECCOL"))
            glEnable(0x81F9 /* GL_COLOR_SUM */);
        if (getenv("TCLP_UNFILLED"))
            glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);

        if (!strcmp(mode, "list")) {
            lst = glGenLists(1);
            glNewList(lst, GL_COMPILE);
        }
        if (!strcmp(mode, "arrays") || !strcmp(mode, "elements")) {
            glEnableClientState(GL_VERTEX_ARRAY);
            glVertexPointer(3, GL_FLOAT, 0, P);
            glEnableClientState(GL_NORMAL_ARRAY);
            glNormalPointer(GL_FLOAT, 0, nrm);
            glEnableClientState(GL_COLOR_ARRAY);
            glColorPointer(4, GL_FLOAT, 0, col);
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glTexCoordPointer(2, GL_FLOAT, 0, t0c);
            glClientActiveTextureARB(GL_TEXTURE1_ARB);
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glTexCoordPointer(2, GL_FLOAT, 0, t1c);
            glClientActiveTextureARB(GL_TEXTURE0_ARB);
            glEnableClientState(0x845E /* GL_SECONDARY_COLOR_ARRAY_EXT */);
            glSecondaryColorPointerEXT(3, GL_FLOAT, 0, sec);
            glEnableClientState(0x8457 /* GL_FOG_COORDINATE_ARRAY_EXT */);
            glFogCoordPointerEXT(GL_FLOAT, 0, fogc);
            if (!strcmp(mode, "arrays"))
                glDrawArrays(GL_TRIANGLES, 0, 3);
            else
                glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, idx);
            glDisableClientState(0x8457);
            glDisableClientState(0x845E);
            glClientActiveTextureARB(GL_TEXTURE1_ARB);
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
            glClientActiveTextureARB(GL_TEXTURE0_ARB);
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
            glDisableClientState(GL_COLOR_ARRAY);
            glDisableClientState(GL_NORMAL_ARRAY);
            glDisableClientState(GL_VERTEX_ARRAY);
        } else {
            glBegin(GL_TRIANGLES);
            for (i = 0; i < 3; i++) {
                int j = getenv("TCLP_BACKFACE") ? 2 - i : i;
                if (getenv("TCLP_EDGE"))
                    glEdgeFlag(i == 1 ? GL_FALSE : GL_TRUE);
                glNormal3fv(nrm[j]);
                glColor4fv(col[j]);
                glSecondaryColor3fvEXT(sec[j]);
                glFogCoordfEXT(fogc[j]);
                glTexCoord2fv(t0c[j]);
                glMultiTexCoord2fARB(GL_TEXTURE1_ARB, t1c[j][0], t1c[j][1]);
                glVertex3fv(P + j * 3);
            }
            glEnd();
        }
        if (!strcmp(mode, "list")) {
            glEndList();
            glCallList(lst);
            glCallList(lst);            /* deux fois : la 2ᵉ est « compilée » */
        }
        glFinish();
        printf("tclprobe : mode=%s persp=%d light=%d texgen=%d cull=%d clip=%d\n",
               mode, getenv("TCLP_PERSP") ? 1 : 0, getenv("TCLP_LIGHT") ? 1 : 0,
               getenv("TCLP_TEXGEN") ? 1 : 0, getenv("TCLP_CULL") ? 1 : 0,
               getenv("TCLP_CLIP") ? 1 : 0);
        if (tex) glDeleteTextures(1, &tex);
        if (lst) glDeleteLists(lst, 1);
    } else if (!strcmp(scene, "lightprobe")) {
        /* Sonde de l'éclairage (docs/re/etat-tcl.md §1) : un réglage GL par
           glClear. Toutes les valeurs sont des multiples distincts de 1/32 pour
           être retrouvées par recherche dans le vidage autant que par diff. */
        static const float amb[4]  = { 0.0625f, 0.125f,  0.1875f, 0.25f   };
        static const float dif[4]  = { 0.3125f, 0.375f,  0.4375f, 0.5f    };
        static const float spc[4]  = { 0.5625f, 0.625f,  0.6875f, 0.75f   };
        static const float pos[4]  = { 1.5f,    2.5f,    3.5f,    1.0f    };
        static const float dirl[4] = { 4.5f,    5.5f,    6.5f,    0.0f    };
        static const float sdir[3] = { 0.25f,   0.5f,    0.75f            };
        static const float scn[4]  = { 0.8125f, 0.875f,  0.9375f, 1.0f    };
        static const float l7d[4]  = { 0.03125f,0.0625f, 0.09375f,0.125f  };
        static const float l7a[4]  = { 0.15625f,0.1875f, 0.21875f,0.25f   };
        glClearColor(0, 0, 0, 1);
        pstep("référence");
        glEnable(GL_LIGHTING);
        pstep("glEnable(GL_LIGHTING)");
        glEnable(GL_LIGHT0);
        pstep("glEnable(GL_LIGHT0)");
        glLightfv(GL_LIGHT0, GL_AMBIENT, amb);
        pstep("glLightfv(L0, GL_AMBIENT, .0625 .125 .1875 .25)");
        glLightfv(GL_LIGHT0, GL_DIFFUSE, dif);
        pstep("glLightfv(L0, GL_DIFFUSE, .3125 .375 .4375 .5)");
        glLightfv(GL_LIGHT0, GL_SPECULAR, spc);
        pstep("glLightfv(L0, GL_SPECULAR, .5625 .625 .6875 .75)");
        glLightfv(GL_LIGHT0, GL_POSITION, pos);
        pstep("glLightfv(L0, GL_POSITION, 1.5 2.5 3.5 1) modèle-vue identité");
        glMatrixMode(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
        glTranslatef(10, 20, 30);
        glLightfv(GL_LIGHT0, GL_POSITION, pos);
        glPopMatrix();
        pstep("glLightfv(L0, GL_POSITION, 1.5 2.5 3.5 1) sous translate(10,20,30)");
        glLightfv(GL_LIGHT0, GL_POSITION, dirl);
        pstep("glLightfv(L0, GL_POSITION, 4.5 5.5 6.5 0) directionnelle");
        glLightfv(GL_LIGHT0, GL_SPOT_DIRECTION, sdir);
        pstep("glLightfv(L0, GL_SPOT_DIRECTION, .25 .5 .75) identité");
        glMatrixMode(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
        glScalef(2, 4, 8);
        glLightfv(GL_LIGHT0, GL_SPOT_DIRECTION, sdir);
        glPopMatrix();
        pstep("glLightfv(L0, GL_SPOT_DIRECTION, .25 .5 .75) sous scale(2,4,8)");
        glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 60.0f);
        pstep("glLightf(L0, GL_SPOT_CUTOFF, 60)");
        glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 30.0f);
        pstep("glLightf(L0, GL_SPOT_CUTOFF, 30)");
        glLightf(GL_LIGHT0, GL_SPOT_EXPONENT, 12.0f);
        pstep("glLightf(L0, GL_SPOT_EXPONENT, 12)");
        glLightf(GL_LIGHT0, GL_CONSTANT_ATTENUATION, 3.0f);
        pstep("glLightf(L0, GL_CONSTANT_ATTENUATION, 3)");
        glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 5.0f);
        pstep("glLightf(L0, GL_LINEAR_ATTENUATION, 5)");
        glLightf(GL_LIGHT0, GL_QUADRATIC_ATTENUATION, 7.0f);
        pstep("glLightf(L0, GL_QUADRATIC_ATTENUATION, 7)");
        glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 180.0f);
        pstep("glLightf(L0, GL_SPOT_CUTOFF, 180)");
        glEnable(GL_LIGHT5);
        pstep("glEnable(GL_LIGHT5)");
        glLightfv(GL_LIGHT5, GL_DIFFUSE, dif);
        pstep("glLightfv(L5, GL_DIFFUSE, .3125 .375 .4375 .5)");
        glEnable(GL_LIGHT7);
        pstep("glEnable(GL_LIGHT7)");
        glLightfv(GL_LIGHT7, GL_DIFFUSE, l7d);
        pstep("glLightfv(L7, GL_DIFFUSE, .03125 .0625 .09375 .125)");
        glLightfv(GL_LIGHT7, GL_AMBIENT, l7a);
        pstep("glLightfv(L7, GL_AMBIENT, .15625 .1875 .21875 .25)");
        glLightModelfv(GL_LIGHT_MODEL_AMBIENT, scn);
        pstep("glLightModelfv(GL_LIGHT_MODEL_AMBIENT, .8125 .875 .9375 1)");
        glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
        pstep("glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 1)");
        glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_TRUE);
        pstep("glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, 1)");
        glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL, GL_SEPARATE_SPECULAR_COLOR);
        pstep("glLightModeli(COLOR_CONTROL, GL_SEPARATE_SPECULAR_COLOR)");
        glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL, GL_SINGLE_COLOR);
        pstep("glLightModeli(COLOR_CONTROL, GL_SINGLE_COLOR)");
        glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_FALSE);
        pstep("glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 0)");
        glDisable(GL_LIGHT7);
        pstep("glDisable(GL_LIGHT7)");
        glDisable(GL_LIGHT5); glDisable(GL_LIGHT0); glDisable(GL_LIGHTING);
        pstep("glDisable(LIGHT5, LIGHT0, LIGHTING)");
        glFinish();
    } else if (!strcmp(scene, "matprobe")) {
        /* Sonde du matériau, de GL_COLOR_MATERIAL et des valeurs COURANTES
           (docs/re/etat-tcl.md §2). Les deux objets matériau sont vidés par le
           traceur (clear-matf / clear-matb, pointeurs GS+0x4a70/0x4a74). */
        static const float mam[4] = { 0.03125f, 0.0625f, 0.09375f, 0.125f  };
        static const float mdi[4] = { 0.15625f, 0.1875f, 0.21875f, 0.25f   };
        static const float msp[4] = { 0.28125f, 0.3125f, 0.34375f, 0.375f  };
        static const float mem[4] = { 0.40625f, 0.4375f, 0.46875f, 0.5f    };
        static const float bam[4] = { 0.53125f, 0.5625f, 0.59375f, 0.625f  };
        static const float bdi[4] = { 0.65625f, 0.6875f, 0.71875f, 0.75f   };
        static const float bsp[4] = { 0.78125f, 0.8125f, 0.84375f, 0.875f  };
        static const float bem[4] = { 0.90625f, 0.9375f, 0.96875f, 1.0f    };
        static const float scol[3] = { 0.5625f, 0.6875f, 0.8125f };
        glClearColor(0, 0, 0, 1);
        pstep("référence");
        glMaterialfv(GL_FRONT, GL_AMBIENT, mam);
        pstep("glMaterialfv(FRONT, AMBIENT, .03125 .0625 .09375 .125)");
        glMaterialfv(GL_FRONT, GL_DIFFUSE, mdi);
        pstep("glMaterialfv(FRONT, DIFFUSE, .15625 .1875 .21875 .25)");
        glMaterialfv(GL_FRONT, GL_SPECULAR, msp);
        pstep("glMaterialfv(FRONT, SPECULAR, .28125 .3125 .34375 .375)");
        glMaterialfv(GL_FRONT, GL_EMISSION, mem);
        pstep("glMaterialfv(FRONT, EMISSION, .40625 .4375 .46875 .5)");
        glMaterialf(GL_FRONT, GL_SHININESS, 37.0f);
        pstep("glMaterialf(FRONT, SHININESS, 37)");
        glMaterialfv(GL_BACK, GL_AMBIENT, bam);
        pstep("glMaterialfv(BACK, AMBIENT, .53125 .5625 .59375 .625)");
        glMaterialfv(GL_BACK, GL_DIFFUSE, bdi);
        pstep("glMaterialfv(BACK, DIFFUSE, .65625 .6875 .71875 .75)");
        glMaterialfv(GL_BACK, GL_SPECULAR, bsp);
        pstep("glMaterialfv(BACK, SPECULAR, .78125 .8125 .84375 .875)");
        glMaterialfv(GL_BACK, GL_EMISSION, bem);
        pstep("glMaterialfv(BACK, EMISSION, .90625 .9375 .96875 1)");
        glMaterialf(GL_BACK, GL_SHININESS, 23.0f);
        pstep("glMaterialf(BACK, SHININESS, 23)");
        glEnable(GL_COLOR_MATERIAL);
        pstep("glEnable(GL_COLOR_MATERIAL)");
        glColorMaterial(GL_FRONT, GL_SPECULAR);
        pstep("glColorMaterial(GL_FRONT, GL_SPECULAR)");
        glColorMaterial(GL_BACK, GL_EMISSION);
        pstep("glColorMaterial(GL_BACK, GL_EMISSION)");
        glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
        pstep("glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE)");
        glDisable(GL_COLOR_MATERIAL);
        pstep("glDisable(GL_COLOR_MATERIAL)");
        glColor4f(0.0625f, 0.1875f, 0.3125f, 0.4375f);
        pstep("glColor4f(.0625 .1875 .3125 .4375)");
        glNormal3f(0.09375f, 0.15625f, 0.21875f);
        pstep("glNormal3f(.09375 .15625 .21875)");
        glSecondaryColor3fvEXT(scol);
        pstep("glSecondaryColor3fvEXT(.5625 .6875 .8125)");
        glFogCoordfEXT(0.34375f);
        pstep("glFogCoordfEXT(.34375)");
        glTexCoord4f(0.28125f, 0.46875f, 0.59375f, 0.71875f);
        pstep("glTexCoord4f(.28125 .46875 .59375 .71875) unité 0");
        glMultiTexCoord4fARB(GL_TEXTURE3_ARB, 0.03125f, 0.09375f, 0.15625f, 0.90625f);
        pstep("glMultiTexCoord4fARB(TEXTURE3, .03125 .09375 .15625 .90625)");
        glFinish();
    } else if (!strcmp(scene, "mtxprobe")) {
        /* Sonde des matrices et des piles (docs/re/etat-tcl.md §4). */
        static const float M[16] = { 1,2,3,4, 5,6,7,8, 9,10,11,12, 13,14,15,16 };
        static const float N[16] = { 2,0,0,0, 0,2,0,0, 0,0,2,0,
                                     0.125f, 0.25f, 0.375f, 1 };
        static const float P[16] = { 0.0625f,0,0,0, 0,0.0625f,0,0, 0,0,0.0625f,0,
                                     0.5625f, 0.6875f, 0.8125f, 1 };
        glClearColor(0, 0, 0, 1);
        pstep("référence");
        glMatrixMode(GL_MODELVIEW); glLoadMatrixf(M);
        pstep("glMatrixMode(MODELVIEW); glLoadMatrixf(1..16)");
        glMatrixMode(GL_PROJECTION); glLoadMatrixf(N);
        pstep("glMatrixMode(PROJECTION); glLoadMatrixf(N)");
        glMatrixMode(GL_TEXTURE); glLoadMatrixf(M);
        pstep("glMatrixMode(TEXTURE) unité 0 ; glLoadMatrixf(1..16)");
        glActiveTextureARB(GL_TEXTURE1_ARB);
        glMatrixMode(GL_TEXTURE); glLoadMatrixf(N);
        pstep("unité 1 : glMatrixMode(TEXTURE) ; glLoadMatrixf(N)");
        glActiveTextureARB(GL_TEXTURE2_ARB);
        glMatrixMode(GL_TEXTURE); glLoadMatrixf(P);
        pstep("unité 2 : glMatrixMode(TEXTURE) ; glLoadMatrixf(P)");
        glActiveTextureARB(GL_TEXTURE0_ARB);
        glMatrixMode(GL_COLOR); glLoadMatrixf(M);
        pstep("glMatrixMode(GL_COLOR) ; glLoadMatrixf(1..16)");
        glMatrixMode(GL_MODELVIEW);
        pstep("glMatrixMode(GL_MODELVIEW) seul");
        glPushMatrix();
        pstep("glPushMatrix() (modèle-vue)");
        glLoadIdentity();
        pstep("glLoadIdentity()");
        glPushMatrix(); glTranslatef(0.5f, 0.25f, 0.125f);
        pstep("glPushMatrix() ; glTranslatef(.5 .25 .125)");
        glPopMatrix();
        pstep("glPopMatrix()");
        glPopMatrix();
        pstep("glPopMatrix()");
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glMatrixMode(GL_MODELVIEW);  glLoadIdentity();
        pstep("projection et modèle-vue remises à l'identité");
        glFinish();
    } else if (!strcmp(scene, "tgprobe")) {
        /* Sonde TexGen (docs/re/etat-tcl.md §5). */
        static const float sp[4] = { 0.0625f, 0.125f, 0.1875f, 0.25f };
        static const float tp[4] = { 0.3125f, 0.375f, 0.4375f, 0.5f  };
        static const float rp[4] = { 0.5625f, 0.625f, 0.6875f, 0.75f };
        static const float qp[4] = { 0.8125f, 0.875f, 0.9375f, 1.0f  };
        static const float ep[4] = { 0.5f, 0.25f, 0.125f, 0.0625f };
        glClearColor(0, 0, 0, 1);
        pstep("référence");
        glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
        pstep("glTexGeni(S, MODE, GL_OBJECT_LINEAR)");
        glTexGenfv(GL_S, GL_OBJECT_PLANE, sp);
        pstep("glTexGenfv(S, OBJECT_PLANE, .0625 .125 .1875 .25)");
        glTexGenfv(GL_S, GL_EYE_PLANE, sp);
        pstep("glTexGenfv(S, EYE_PLANE, .0625 .125 .1875 .25) identité");
        glMatrixMode(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
        glTranslatef(10, 20, 30);
        glTexGenfv(GL_S, GL_EYE_PLANE, ep);
        glPopMatrix();
        pstep("glTexGenfv(S, EYE_PLANE, .5 .25 .125 .0625) sous translate(10,20,30)");
        glEnable(GL_TEXTURE_GEN_S);
        pstep("glEnable(GL_TEXTURE_GEN_S)");
        glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
        pstep("glTexGeni(S, MODE, GL_SPHERE_MAP)");
        glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP_ARB);
        pstep("glTexGeni(S, MODE, GL_REFLECTION_MAP_ARB)");
        glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
        pstep("glTexGeni(T, MODE, GL_OBJECT_LINEAR)");
        glTexGenfv(GL_T, GL_OBJECT_PLANE, tp);
        pstep("glTexGenfv(T, OBJECT_PLANE, .3125 .375 .4375 .5)");
        glTexGenfv(GL_T, GL_EYE_PLANE, tp);
        pstep("glTexGenfv(T, EYE_PLANE, .3125 .375 .4375 .5)");
        glEnable(GL_TEXTURE_GEN_T);
        pstep("glEnable(GL_TEXTURE_GEN_T)");
        glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
        pstep("glTexGeni(R, MODE, GL_OBJECT_LINEAR)");
        glTexGenfv(GL_R, GL_OBJECT_PLANE, rp);
        pstep("glTexGenfv(R, OBJECT_PLANE, .5625 .625 .6875 .75)");
        glTexGenfv(GL_R, GL_EYE_PLANE, rp);
        pstep("glTexGenfv(R, EYE_PLANE, .5625 .625 .6875 .75)");
        glTexGeni(GL_Q, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
        pstep("glTexGeni(Q, MODE, GL_OBJECT_LINEAR)");
        glTexGenfv(GL_Q, GL_OBJECT_PLANE, qp);
        pstep("glTexGenfv(Q, OBJECT_PLANE, .8125 .875 .9375 1)");
        glTexGenfv(GL_Q, GL_EYE_PLANE, qp);
        pstep("glTexGenfv(Q, EYE_PLANE, .8125 .875 .9375 1)");
        glEnable(GL_TEXTURE_GEN_R); glEnable(GL_TEXTURE_GEN_Q);
        pstep("glEnable(GL_TEXTURE_GEN_R) ; glEnable(GL_TEXTURE_GEN_Q)");
        glActiveTextureARB(GL_TEXTURE2_ARB);
        glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP_ARB);
        pstep("unité 2 : glTexGeni(S, MODE, GL_NORMAL_MAP_ARB)");
        glTexGenfv(GL_S, GL_OBJECT_PLANE, qp);
        pstep("unité 2 : glTexGenfv(S, OBJECT_PLANE, .8125 .875 .9375 1)");
        glEnable(GL_TEXTURE_GEN_S);
        pstep("unité 2 : glEnable(GL_TEXTURE_GEN_S)");
        glDisable(GL_TEXTURE_GEN_S);
        glActiveTextureARB(GL_TEXTURE0_ARB);
        glDisable(GL_TEXTURE_GEN_S); glDisable(GL_TEXTURE_GEN_T);
        glDisable(GL_TEXTURE_GEN_R); glDisable(GL_TEXTURE_GEN_Q);
        pstep("toutes les générations désactivées");
        glFinish();
    } else if (!strcmp(scene, "xformprobe")) {
        /* Sonde viewport / profondeur / faces / normalisation / plans de
           découpe / brouillard / points (docs/re/etat-tcl.md §3, §6, §7, §8, §9). */
        static const double p0[4] = { 0.125, 0.25, 0.375, 0.5 };
        static const double p3[4] = { 0.0625, 0.125, 0.1875, 0.25 };
        static const double p5[4] = { 0.5, 0.25, 0.125, 0.0625 };
        static const float fogc[4] = { 0.0625f, 0.1875f, 0.3125f, 0.4375f };
        static const float patt[3] = { 0.5f, 0.25f, 0.125f };
        pp_f  ppf  = (pp_f) gl_sym("glPointParameterfARB", "glPointParameterfEXT");
        pp_fv ppfv = (pp_fv)gl_sym("glPointParameterfvARB", "glPointParameterfvEXT");
        glClearColor(0, 0, 0, 1);
        pstep("référence");
        glViewport(3, 5, 17, 19);
        pstep("glViewport(3, 5, 17, 19)");
        glDepthRange(0.25, 0.75);
        pstep("glDepthRange(0.25, 0.75)");
        glDepthRange(0.0, 1.0);
        pstep("glDepthRange(0, 1)");
        glEnable(GL_CULL_FACE);
        pstep("glEnable(GL_CULL_FACE)");
        glCullFace(GL_FRONT);
        pstep("glCullFace(GL_FRONT)");
        glCullFace(GL_FRONT_AND_BACK);
        pstep("glCullFace(GL_FRONT_AND_BACK)");
        glCullFace(GL_BACK);
        pstep("glCullFace(GL_BACK)");
        glFrontFace(GL_CW);
        pstep("glFrontFace(GL_CW)");
        glFrontFace(GL_CCW);
        pstep("glFrontFace(GL_CCW)");
        glDisable(GL_CULL_FACE);
        pstep("glDisable(GL_CULL_FACE)");
        glEnable(GL_NORMALIZE);
        pstep("glEnable(GL_NORMALIZE)");
        glEnable(GL_RESCALE_NORMAL);
        pstep("glEnable(GL_RESCALE_NORMAL)");
        glDisable(GL_NORMALIZE); glDisable(GL_RESCALE_NORMAL);
        pstep("glDisable(GL_NORMALIZE) ; glDisable(GL_RESCALE_NORMAL)");
        glShadeModel(GL_FLAT);
        pstep("glShadeModel(GL_FLAT)");
        glShadeModel(GL_SMOOTH);
        pstep("glShadeModel(GL_SMOOTH)");
        glClipPlane(GL_CLIP_PLANE0, p0);
        pstep("glClipPlane(CLIP_PLANE0, .125 .25 .375 .5) identité");
        glEnable(GL_CLIP_PLANE0);
        pstep("glEnable(GL_CLIP_PLANE0)");
        glClipPlane(GL_CLIP_PLANE3, p3);
        pstep("glClipPlane(CLIP_PLANE3, .0625 .125 .1875 .25) identité");
        glEnable(GL_CLIP_PLANE3);
        pstep("glEnable(GL_CLIP_PLANE3)");
        glMatrixMode(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
        glTranslatef(10, 20, 30);
        glClipPlane(GL_CLIP_PLANE5, p5);
        glPopMatrix();
        pstep("glClipPlane(CLIP_PLANE5, .5 .25 .125 .0625) sous translate(10,20,30)");
        glEnable(GL_CLIP_PLANE5);
        pstep("glEnable(GL_CLIP_PLANE5)");
        glDisable(GL_CLIP_PLANE0); glDisable(GL_CLIP_PLANE3);
        glDisable(GL_CLIP_PLANE5);
        pstep("tous les plans de découpe désactivés");
        glFogi(GL_FOG_MODE, GL_EXP2);
        pstep("glFogi(GL_FOG_MODE, GL_EXP2)");
        glFogf(GL_FOG_DENSITY, 0.1875f);
        pstep("glFogf(GL_FOG_DENSITY, .1875)");
        glFogf(GL_FOG_START, 0.3125f);
        pstep("glFogf(GL_FOG_START, .3125)");
        glFogf(GL_FOG_END, 0.4375f);
        pstep("glFogf(GL_FOG_END, .4375)");
        glFogfv(GL_FOG_COLOR, fogc);
        pstep("glFogfv(GL_FOG_COLOR, .0625 .1875 .3125 .4375)");
        glFogi(GL_FOG_MODE, GL_LINEAR);
        pstep("glFogi(GL_FOG_MODE, GL_LINEAR)");
        glFogi(GL_FOG_COORDINATE_SOURCE_EXT, GL_FOG_COORDINATE_EXT);
        pstep("glFogi(FOG_COORDINATE_SOURCE, GL_FOG_COORDINATE)");
        glFogi(GL_FOG_COORDINATE_SOURCE_EXT, GL_FRAGMENT_DEPTH_EXT);
        pstep("glFogi(FOG_COORDINATE_SOURCE, GL_FRAGMENT_DEPTH)");
        glEnable(GL_FOG);
        pstep("glEnable(GL_FOG)");
        glDisable(GL_FOG);
        pstep("glDisable(GL_FOG)");
        glPointSize(5.5f);
        pstep("glPointSize(5.5)");
        if (ppfv) ppfv(GL_POINT_DISTANCE_ATTENUATION_ARB, patt);
        pstep(ppfv ? "glPointParameterfv(POINT_DISTANCE_ATTENUATION, .5 .25 .125)"
                   : "(glPointParameterfv absent)");
        if (ppf) ppf(GL_POINT_SIZE_MIN_ARB, 0.75f);
        pstep(ppf ? "glPointParameterf(POINT_SIZE_MIN, .75)" : "(absent)");
        if (ppf) ppf(GL_POINT_SIZE_MAX_ARB, 19.5f);
        pstep(ppf ? "glPointParameterf(POINT_SIZE_MAX, 19.5)" : "(absent)");
        if (ppf) ppf(GL_POINT_FADE_THRESHOLD_SIZE_ARB, 3.25f);
        pstep(ppf ? "glPointParameterf(POINT_FADE_THRESHOLD_SIZE, 3.25)" : "(absent)");
        glLineWidth(3.25f);
        pstep("glLineWidth(3.25)");
        glPolygonMode(GL_FRONT, GL_LINE);
        pstep("glPolygonMode(GL_FRONT, GL_LINE)");
        glPolygonMode(GL_BACK, GL_POINT);
        pstep("glPolygonMode(GL_BACK, GL_POINT)");
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        glViewport(0, 0, W, H);
        pstep("glPolygonMode(FRONT_AND_BACK, GL_FILL) ; glViewport(0,0,W,H)");
        glFinish();
    } else if (!strcmp(scene, "state")) {
        /* Sonde d'état : un réglage GL à la fois, suivi d'un glClear que le
           plugin traceur (POMPPC_GLTRACE_STATE=1) vide en entier. Les valeurs
           sont choisies pour être reconnaissables dans le vidage. */
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 1 base */
        glClearColor(0.125f, 0.25f, 0.375f, 0.5f); glClearDepth(0.625);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 2 */
        glEnable(GL_DEPTH_TEST); glClear(GL_COLOR_BUFFER_BIT);          /* 3 */
        glDepthFunc(GL_GEQUAL); glClear(GL_COLOR_BUFFER_BIT);           /* 4 */
        glDepthMask(GL_FALSE); glClear(GL_COLOR_BUFFER_BIT);            /* 5 */
        glColorMask(1, 0, 1, 0); glClear(GL_COLOR_BUFFER_BIT);          /* 6 */
        glEnable(GL_BLEND); glClear(GL_COLOR_BUFFER_BIT);               /* 7 */
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 8 */
        glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.3125f);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 9 */
        glEnable(GL_SCISSOR_TEST); glScissor(3, 5, 17, 19);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 10 */
        glShadeModel(GL_FLAT); glClear(GL_COLOR_BUFFER_BIT);            /* 11 */
        glEnable(GL_CULL_FACE); glCullFace(GL_FRONT);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 12 */
        glEnable(GL_TEXTURE_2D); glClear(GL_COLOR_BUFFER_BIT);          /* 13 */
        glEnable(GL_FOG); glClear(GL_COLOR_BUFFER_BIT);                 /* 14 */
        glEnable(GL_STENCIL_TEST); glClear(GL_COLOR_BUFFER_BIT);        /* 15 */
        glEnable(GL_COLOR_LOGIC_OP); glClear(GL_COLOR_BUFFER_BIT);      /* 16 */
        glDisable(GL_DITHER); glClear(GL_COLOR_BUFFER_BIT);             /* 17 */
        glEnable(GL_POLYGON_STIPPLE); glClear(GL_COLOR_BUFFER_BIT);     /* 18 */
        glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 19 */
        glEnable(GL_POLYGON_OFFSET_FILL); glClear(GL_COLOR_BUFFER_BIT); /* 20 */
        glEnable(GL_POLYGON_SMOOTH); glClear(GL_COLOR_BUFFER_BIT);      /* 21 */
        glViewport(7, 9, 23, 29); glClear(GL_COLOR_BUFFER_BIT);         /* 22 */
        glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 23 */
        glDisable(GL_TEXTURE_2D); glEnable(GL_TEXTURE_1D);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 24 */
        glDisable(GL_TEXTURE_1D); glEnable(GL_TEXTURE_RECTANGLE_EXT);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 25 */
        glDisable(GL_TEXTURE_RECTANGLE_EXT); glEnable(GL_TEXTURE_3D);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 26 */
        glDisable(GL_TEXTURE_3D); glEnable(GL_TEXTURE_CUBE_MAP);
        glClear(GL_COLOR_BUFFER_BIT);                                   /* 27 */
        glFinish();
        /* T19 : la sonde ne servait qu'à faire tracer le plugin ; elle ne
           pouvait pas échouer. On relit maintenant l'état par GL lui-même —
           c'est aussi ce que le pilote doit avoir transmis — et on exige zéro
           erreur GL sur la séquence : un `glEnable` refusé (GL_INVALID_ENUM
           sur un GL sans ARB_texture_rectangle, cf. G2) empoisonnerait la
           commande SUIVANTE, saine. */
        {
            GLint df = 0;
            GLfloat cc[4];
            GLenum e2 = glGetError();
            glGetIntegerv(GL_DEPTH_FUNC, &df);
            glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
            check_cond("state : aucune erreur GL sur les 27 réglages",
                       e2 == GL_NO_ERROR);
            check_cond("state : GL_DEPTH_FUNC relu = GL_GEQUAL", df == GL_GEQUAL);
            check_cond("state : GL_BLEND actif", glIsEnabled(GL_BLEND) != 0);
            check_cond("state : GL_SCISSOR_TEST actif",
                       glIsEnabled(GL_SCISSOR_TEST) != 0);
            check_cond("state : couleur d'effacement relue (0.125)",
                       cc[0] > 0.12f && cc[0] < 0.13f);
            /* R et B seuls écrits (glColorMask 1,0,1,0), vert gardé du
               nettoyage précédent : (32, 64, 96) à l'arrondi près. */
            check_near("state : pixel effacé", W / 2, H / 2, 0x204060, 1);
        }
    } else if (!strcmp(scene, "v15")) {
        /* Relevé, fonction par fonction, de ce que la chaîne TIENT vraiment —
           c'est la matière de docs/re/version-extensions.md et la condition de
           la tâche 4.1 (« rien n'est annoncé qui ne soit tenu »). Chaque sous-
           test fait l'appel, note l'erreur GL, dessine une case de 24×24 et
           compare le pixel du centre à ce qu'OpenGL exige. Le verdict est
           imprimé ; la scène ne compte AUCUN échec, c'est un relevé. */
        int cell = 0, v15nt = 0;
        GLuint tid[4];
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glGenTextures(4, tid);
#define V15_BEGIN(nm) do { const char *v15n = nm; GLenum v15e; unsigned long v15g; \
                           int v15ok; \
                           int v15x = (cell % 5) * 25 + 4, v15y = (cell / 5) * 25 + 4; \
                           cell++; while (glGetError() != GL_NO_ERROR) { }
#define V15_QUAD() do { glBegin(GL_QUADS); \
              glVertex2f((float)v15x, (float)v15y); \
              glVertex2f((float)v15x + 20, (float)v15y); \
              glVertex2f((float)v15x + 20, (float)v15y + 20); \
              glVertex2f((float)v15x, (float)v15y + 20); glEnd(); } while (0)
/* T19 : le relevé comptait ses « NON TENU » pour l'œil seulement, et la scène
   rendait 0 quoi qu'il arrive. Chaque NON TENU est désormais un échec : c'est
   la définition même de la tâche 4.1, « rien n'est annoncé qui ne soit tenu ».
   Les jobs greppent en plus la chaîne, pour la nommer dans leur verdict. */
#define V15_END(want) glFinish(); v15e = glGetError(); \
                      v15g = px(v15x + 10, v15y + 10); \
                      v15ok = (v15e == GL_NO_ERROR && v15g == (unsigned long)(want)); \
                      printf("  %-28s err 0x%-4x pixel %06lx attendu %06lx : %s\n", \
                             v15n, (unsigned)v15e, v15g, (unsigned long)(want), \
                             v15ok ? "TENU" : "NON TENU"); \
                      if (!v15ok) { v15nt++; failures++; } } while (0)

        /* ── 1.2 : textures 3D ── */
        V15_BEGIN("1.2 texture 3D")
        {
            typedef void (*t3_f)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei,
                                 GLint, GLenum, GLenum, const GLvoid *);
            t3_f t3 = (t3_f)gl_sym("glTexImage3D", "glTexImage3DEXT");
            static GLubyte d3[2 * 2 * 2 * 3];
            int i2;
            for (i2 = 0; i2 < 8; i2++) {
                d3[i2 * 3 + 0] = 255; d3[i2 * 3 + 1] = 128; d3[i2 * 3 + 2] = 0;
            }
            glBindTexture(0x806F /* GL_TEXTURE_3D */, tid[0]);
            /* d3 est SERRÉ (lignes de 6 octets) : avec l'alignement de 4 par
               défaut, OpenGL lit des lignes de 8 et le texel (1,1,1) tombe
               après le tableau — le noir était alors la bonne réponse (vu en
               vrai une fois les textures 3D tenues, 19/09/2026). */
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            if (t3) t3(0x806F, 0, GL_RGB, 2, 2, 2, 0, GL_RGB, GL_UNSIGNED_BYTE, d3);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexParameteri(0x806F, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(0x806F, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glEnable(0x806F);
            glColor3ub(255, 255, 255);
            glTexCoord3f(0.5f, 0.5f, 0.5f);
            V15_QUAD();
            glDisable(0x806F);
        }
        V15_END(0xFF8000);

        /* ── 1.3 : cartes de cube ── */
        V15_BEGIN("1.3 cube map")
        {
            static GLubyte f6[4 * 3];
            int i2, f;
            for (i2 = 0; i2 < 4; i2++) {
                f6[i2 * 3 + 0] = 0; f6[i2 * 3 + 1] = 255; f6[i2 * 3 + 2] = 128;
            }
            glBindTexture(0x8513 /* GL_TEXTURE_CUBE_MAP */, tid[1]);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);       /* f6 est serré, cf. 3D */
            for (f = 0; f < 6; f++)
                glTexImage2D(0x8515 + f, 0, GL_RGB, 2, 2, 0, GL_RGB, GL_UNSIGNED_BYTE, f6);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexParameteri(0x8513, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(0x8513, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glEnable(0x8513);
            glColor3ub(255, 255, 255);
            glTexCoord3f(0.0f, 0.0f, 1.0f);
            V15_QUAD();
            glDisable(0x8513);
        }
        V15_END(0x00FF80);

        /* ── 1.3 : textures compressées (S3TC) ── */
        V15_BEGIN("1.3 compression S3TC")
        {
            typedef void (*ct_f)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint,
                                 GLsizei, const GLvoid *);
            ct_f ct = (ct_f)gl_sym("glCompressedTexImage2D", "glCompressedTexImage2DARB");
            int i2;
            /* Bloc DXT1 uni : deux couleurs 565 identiques (rouge pur). Le
               tableau fait 256 octets alors que le bloc en fait 8, parce que le
               rasteriseur d'Apple, qui ne sait pas décompresser, lit la texture
               comme si elle était brute et déborde : avec un tableau trop
               court, l'image dépendrait de la mémoire du processus, et la
               comparaison n'aurait aucun sens. */
            static GLubyte blk[256];
            blk[0] = 0x00; blk[1] = 0xF8; blk[2] = 0x00; blk[3] = 0xF8;
            for (i2 = 4; i2 < 256; i2++) blk[i2] = 0x40;
            glBindTexture(GL_TEXTURE_2D, tid[2]);
            if (ct) ct(GL_TEXTURE_2D, 0, 0x83F0 /* COMPRESSED_RGB_S3TC_DXT1 */,
                       4, 4, 0, 8, blk);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glEnable(GL_TEXTURE_2D);
            glColor3ub(255, 255, 255);
            glTexCoord2f(0.5f, 0.5f);
            V15_QUAD();
            glDisable(GL_TEXTURE_2D);
        }
        V15_END(0xFF0000);

        /* ── 1.4 : mélange à facteurs séparés ── */
        V15_BEGIN("1.4 blend func separate")
        {
            typedef void (*bfs_f)(GLenum, GLenum, GLenum, GLenum);
            bfs_f bfs = (bfs_f)gl_sym("glBlendFuncSeparate", "glBlendFuncSeparateEXT");
            glColor3ub(64, 64, 64);
            V15_QUAD();                      /* destination connue */
            glEnable(GL_BLEND);
            if (bfs) bfs(GL_ONE, GL_ONE, GL_ZERO, GL_ZERO);
            glColor4ub(32, 32, 32, 255);
            V15_QUAD();
            glDisable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ZERO);
        }
        V15_END(0x606060);

        /* ── 1.4 : couleur secondaire ── */
        V15_BEGIN("1.4 couleur secondaire")
        {
            typedef void (*sc_f)(GLfloat, GLfloat, GLfloat);
            sc_f sc = (sc_f)gl_sym("glSecondaryColor3f", "glSecondaryColor3fEXT");
            glEnable(0x8458 /* GL_COLOR_SUM */);
            if (sc) sc(128 / 255.0f, 0, 0);
            glColor3ub(0, 128, 0);
            V15_QUAD();
            glDisable(0x8458);
            if (sc) sc(0, 0, 0);
        }
        V15_END(0x808000);

        /* ── 1.4 : paramètres de point (taille bornée) ── */
        V15_BEGIN("1.4 point parameters")
        {
            pp_f ppf = (pp_f)gl_sym("glPointParameterf", "glPointParameterfARB");
            pp_fv ppv = (pp_fv)gl_sym("glPointParameterfv", "glPointParameterfvARB");
            static const GLfloat att[3] = { 1, 0, 0 };
            if (ppv) ppv(GL_POINT_DISTANCE_ATTENUATION_ARB, att);
            if (ppf) ppf(GL_POINT_SIZE_MIN_ARB, 9.0f);
            glPointSize(1);
            glColor3ub(0, 255, 255);
            glBegin(GL_POINTS);
            glVertex2f((float)v15x + 10.5f, (float)v15y + 10.5f);
            glEnd();
            if (ppf) ppf(GL_POINT_SIZE_MIN_ARB, 1.0f);
            glPointSize(1);
        }
        V15_END(0x00FFFF);

        /* ── 1.4 : mipmaps automatiques (GL_GENERATE_MIPMAP) ── */
        V15_BEGIN("1.4 mipmaps automatiques")
        {
            /* Niveau 0 : damier 4×4 noir et blanc. Avec les mipmaps engendrés,
               un quadrilatère très minifié doit rendre le GRIS moyen ; sans, on
               échantillonnerait le damier et on verrait du noir ou du blanc. */
            static GLubyte ck[16 * 16 * 3];
            int u2, v2;
            for (v2 = 0; v2 < 16; v2++)
                for (u2 = 0; u2 < 16; u2++) {
                    GLubyte c2 = ((u2 + v2) & 1) ? 255 : 0;
                    ck[(v2 * 16 + u2) * 3 + 0] = c2;
                    ck[(v2 * 16 + u2) * 3 + 1] = c2;
                    ck[(v2 * 16 + u2) * 3 + 2] = c2;
                }
            glBindTexture(GL_TEXTURE_2D, tid[3]);
            glTexParameteri(GL_TEXTURE_2D, 0x8191 /* GL_GENERATE_MIPMAP */, GL_TRUE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 16, 16, 0, GL_RGB, GL_UNSIGNED_BYTE, ck);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glEnable(GL_TEXTURE_2D);
            glColor3ub(255, 255, 255);
            /* 128 texels pour 20 pixels : très minifié, donc un niveau de
               mipmap élevé — le damier doit devenir gris uniforme. Sans
               mipmaps engendrés, on échantillonnerait le damier lui-même. */
            glBegin(GL_QUADS);
            glTexCoord2f(0, 0); glVertex2f((float)v15x, (float)v15y);
            glTexCoord2f(8, 0); glVertex2f((float)v15x + 20, (float)v15y);
            glTexCoord2f(8, 8); glVertex2f((float)v15x + 20, (float)v15y + 20);
            glTexCoord2f(0, 8); glVertex2f((float)v15x, (float)v15y + 20);
            glEnd();
            glDisable(GL_TEXTURE_2D);
            glTexParameteri(GL_TEXTURE_2D, 0x8191, GL_FALSE);
        }
        V15_END(0x7F7F7F);

        /* ── 1.5 : objets tampon de sommets ── */
        V15_BEGIN("1.5 VBO (glBindBuffer)")
        {
            typedef void (*gb_f)(GLsizei, GLuint *);
            typedef void (*bb_f)(GLenum, GLuint);
            typedef void (*bd_f)(GLenum, long, const GLvoid *, GLenum);
            gb_f gb = (gb_f)gl_sym("glGenBuffers", "glGenBuffersARB");
            bb_f bb = (bb_f)gl_sym("glBindBuffer", "glBindBufferARB");
            bd_f bd = (bd_f)gl_sym("glBufferData", "glBufferDataARB");
            gb_f db = (gb_f)gl_sym("glDeleteBuffers", "glDeleteBuffersARB");
            GLuint vb = 0;
            GLfloat vv[8];
            vv[0] = (float)v15x;      vv[1] = (float)v15y;
            vv[2] = (float)v15x + 20; vv[3] = (float)v15y;
            vv[4] = (float)v15x + 20; vv[5] = (float)v15y + 20;
            vv[6] = (float)v15x;      vv[7] = (float)v15y + 20;
            if (gb && bb && bd) {
                gb(1, &vb);
                bb(0x8892 /* GL_ARRAY_BUFFER */, vb);
                bd(0x8892, (long)sizeof(vv), vv, 0x88E4 /* GL_STATIC_DRAW */);
                glEnableClientState(GL_VERTEX_ARRAY);
                glVertexPointer(2, GL_FLOAT, 0, (const GLvoid *)0);
                glColor3ub(255, 0, 255);
                glDrawArrays(GL_QUADS, 0, 4);
                glDisableClientState(GL_VERTEX_ARRAY);
                bb(0x8892, 0);
                if (db) db(1, &vb);
            }
        }
        V15_END(0xFF00FF);

        /* ── 1.4 : répétition en miroir ── */
        V15_BEGIN("1.4 GL_MIRRORED_REPEAT")
        {
            static GLubyte ramp[2 * 3] = { 255, 0, 0, 0, 0, 255 };
            glBindTexture(GL_TEXTURE_2D, tid[2]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 2, 1, 0, GL_RGB, GL_UNSIGNED_BYTE, ramp);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x8370 /* MIRRORED_REPEAT */);
            glEnable(GL_TEXTURE_2D);
            glColor3ub(255, 255, 255);
            glTexCoord2f(1.25f, 0.5f);       /* miroir : équivaut à s = 0.75 → bleu */
            V15_QUAD();
            glDisable(GL_TEXTURE_2D);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        }
        V15_END(0x0000FF);

        /* ── 1.4 : position de rastérisation en coordonnées fenêtre ── */
        V15_BEGIN("1.4 glWindowPos + glDrawPixels")
        {
            typedef void (*wp_f)(GLint, GLint);
            wp_f wp = (wp_f)gl_sym("glWindowPos2i", "glWindowPos2iARB");
            static GLubyte im[8 * 8 * 3];
            int i2;
            for (i2 = 0; i2 < 64; i2++) {
                im[i2 * 3 + 0] = 0; im[i2 * 3 + 1] = 200; im[i2 * 3 + 2] = 255;
            }
            if (wp) wp(v15x + 6, H - (v15y + 14));   /* fenêtre : y vers le HAUT */
            glDrawPixels(8, 8, GL_RGB, GL_UNSIGNED_BYTE, im);
        }
        V15_END(0x00C8FF);

        /* ── 1.2 : GL_CLAMP_TO_EDGE ── */
        V15_BEGIN("1.2 GL_CLAMP_TO_EDGE")
        {
            static GLubyte ramp[2 * 3] = { 255, 0, 0, 0, 255, 0 };
            glBindTexture(GL_TEXTURE_2D, tid[2]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 2, 1, 0, GL_RGB, GL_UNSIGNED_BYTE, ramp);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812F /* CLAMP_TO_EDGE */);
            glEnable(GL_TEXTURE_2D);
            glColor3ub(255, 255, 255);
            glTexCoord2f(3.0f, 0.5f);        /* borné : dernier texel → vert */
            V15_QUAD();
            glDisable(GL_TEXTURE_2D);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        }
        V15_END(0x00FF00);

        /* ── 1.3 : multitexture, 4 unités ── */
        V15_BEGIN("1.3 multitexture 4 unites")
        {
            static GLubyte g1[3] = { 128, 128, 128 };
            int u2;
            for (u2 = 0; u2 < 4; u2++) {
                glActiveTextureARB(GL_TEXTURE0_ARB + u2);
                glBindTexture(GL_TEXTURE_2D, tid[2]);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 1, 1, 0, GL_RGB, GL_UNSIGNED_BYTE, g1);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
                glEnable(GL_TEXTURE_2D);
                glMultiTexCoord2fARB(GL_TEXTURE0_ARB + u2, 0.5f, 0.5f);
            }
            glColor3ub(255, 255, 255);
            V15_QUAD();                      /* 0.5^4 = 0.0625 → 16 */
            for (u2 = 3; u2 >= 0; u2--) {
                glActiveTextureARB(GL_TEXTURE0_ARB + u2);
                glDisable(GL_TEXTURE_2D);
            }
            glActiveTextureARB(GL_TEXTURE0_ARB);
        }
        V15_END(0x101010);

        /* ── 1.3 : multitexture, 8 unités (au-delà du chemin accéléré : c'est le
           repli sur le rendu d'Apple qui doit tenir) ── */
        V15_BEGIN("1.3 multitexture 8 unites")
        {
            static GLubyte g1[3] = { 128, 128, 128 };
            int u2;
            for (u2 = 0; u2 < 8; u2++) {
                glActiveTextureARB(GL_TEXTURE0_ARB + u2);
                glBindTexture(GL_TEXTURE_2D, tid[2]);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 1, 1, 0, GL_RGB, GL_UNSIGNED_BYTE, g1);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
                glEnable(GL_TEXTURE_2D);
                glMultiTexCoord2fARB(GL_TEXTURE0_ARB + u2, 0.5f, 0.5f);
            }
            glColor3ub(255, 255, 255);
            V15_QUAD();                      /* 0.5^8 · 255 = 0,996 → 1 */
            for (u2 = 7; u2 >= 0; u2--) {
                glActiveTextureARB(GL_TEXTURE0_ARB + u2);
                glDisable(GL_TEXTURE_2D);
            }
            glActiveTextureARB(GL_TEXTURE0_ARB);
        }
        V15_END(0x010101);

        /* ── limite annoncée : une texture de 4096 de large (au-delà du chemin
           accéléré, qui s'arrête à QGPU_MAX_TEX_DIM = 2048) ── */
        V15_BEGIN("limite texture 4096 de large")
        {
            static GLubyte wide[4096 * 3];
            int i2;
            for (i2 = 0; i2 < 4096; i2++) {
                wide[i2 * 3 + 0] = 0; wide[i2 * 3 + 1] = 128; wide[i2 * 3 + 2] = 255;
            }
            glBindTexture(GL_TEXTURE_2D, tid[3]);
            glTexParameteri(GL_TEXTURE_2D, 0x8191, GL_FALSE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 4096, 1, 0, GL_RGB, GL_UNSIGNED_BYTE, wide);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glEnable(GL_TEXTURE_2D);
            glColor3ub(255, 255, 255);
            glTexCoord2f(0.5f, 0.5f);
            V15_QUAD();
            glDisable(GL_TEXTURE_2D);
        }
        V15_END(0x0080FF);

        /* ── 1.2 : glDrawRangeElements ── */
        V15_BEGIN("1.2 glDrawRangeElements")
        {
            typedef void (*dre_f)(GLenum, GLuint, GLuint, GLsizei, GLenum, const GLvoid *);
            dre_f dre = (dre_f)gl_sym("glDrawRangeElements", "glDrawRangeElementsEXT");
            GLfloat vv[8];
            static const GLuint ii[4] = { 0, 1, 2, 3 };
            vv[0] = (float)v15x;      vv[1] = (float)v15y;
            vv[2] = (float)v15x + 20; vv[3] = (float)v15y;
            vv[4] = (float)v15x + 20; vv[5] = (float)v15y + 20;
            vv[6] = (float)v15x;      vv[7] = (float)v15y + 20;
            if (dre) {
                glEnableClientState(GL_VERTEX_ARRAY);
                glVertexPointer(2, GL_FLOAT, 0, vv);
                glColor3ub(200, 200, 0);
                dre(GL_QUADS, 0, 3, 4, GL_UNSIGNED_INT, ii);
                glDisableClientState(GL_VERTEX_ARRAY);
            }
        }
        V15_END(0xC8C800);

        /* ── 1.3 : matrices transposées ── */
        V15_BEGIN("1.3 glLoadTransposeMatrix")
        {
            typedef void (*lt_f)(const GLfloat *);
            lt_f lt = (lt_f)gl_sym("glLoadTransposeMatrixf", "glLoadTransposeMatrixfARB");
            static const GLfloat idm[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
            glMatrixMode(GL_MODELVIEW);
            glPushMatrix();
            if (lt) lt(idm);
            glColor3ub(0, 200, 200);
            V15_QUAD();
            glPopMatrix();
        }
        V15_END(0x00C8C8);

        /* ── 1.4 : coordonnée de brouillard explicite ── */
        V15_BEGIN("1.4 glFogCoord")
        {
            typedef void (*fc_f)(GLfloat);
            fc_f fc = (fc_f)gl_sym("glFogCoordf", "glFogCoordfEXT");
            GLfloat fogc[4] = { 0, 0, 1, 1 };
            glFogi(GL_FOG_MODE, GL_LINEAR);
            glFogf(GL_FOG_START, 0);
            glFogf(GL_FOG_END, 1);
            glFogfv(GL_FOG_COLOR, fogc);
            glFogi(GL_FOG_COORDINATE_SOURCE_EXT, GL_FOG_COORDINATE_EXT);
            glEnable(GL_FOG);
            if (fc) fc(1.0f);               /* f = 0 → couleur du brouillard pure */
            glColor3ub(255, 0, 0);
            V15_QUAD();
            glDisable(GL_FOG);
            glFogi(GL_FOG_COORDINATE_SOURCE_EXT, GL_FRAGMENT_DEPTH_EXT);
        }
        V15_END(0x0000FF);
#undef V15_BEGIN
#undef V15_QUAD
#undef V15_END
        printf("v15 : %d capacité(s) annoncée(s) NON TENUE(S) sur %d\n", v15nt, cell);
        glDeleteTextures(4, tid);
        glFinish();
    } else if (!strcmp(scene, "glsl") || !strcmp(scene, "glslvs") ||
               !strcmp(scene, "glslfs") || !strcmp(scene, "glsldp") ||
               !strcmp(scene, "glslsmp")) {
        /* v21 : programmes GLSL (scene_glsl, plus haut) */
        int r = scene_glsl(scene);
        if (r)
            return r;
    } else if (!strcmp(scene, "arbinfo") || !strcmp(scene, "arbtex9")) {
        typedef void (*gen_f)(GLsizei, GLuint *);
        typedef void (*bind_f)(GLenum, GLuint);
        typedef void (*str_f)(GLenum, GLenum, GLsizei, const GLvoid *);
        typedef void (*info_f)(GLenum, GLenum, GLint *);
        typedef void (*del_f)(GLsizei, const GLuint *);
        typedef void (*active_f)(GLenum);
        gen_f gen = (gen_f)gl_sym("glGenProgramsARB", "glGenProgramsARB");
        bind_f bind = (bind_f)gl_sym("glBindProgramARB", "glBindProgramARB");
        str_f str = (str_f)gl_sym("glProgramStringARB", "glProgramStringARB");
        info_f info = (info_f)gl_sym("glGetProgramivARB", "glGetProgramivARB");
        del_f del = (del_f)gl_sym("glDeleteProgramsARB", "glDeleteProgramsARB");
        active_f active = (active_f)gl_sym("glActiveTextureARB", "glActiveTexture");
        static const char vp[] = "!!ARBvp1.0\nMOV result.position, vertex.position;\nEND\n";
        static const char fp[] = "!!ARBfp1.0\nMOV result.color, {1,0,0,1};\nEND\n";
        static const char texfp[] = "!!ARBfp1.0\nTEX result.color, fragment.texcoord[0], texture[0], 2D;\nEND\n";
        static const char texfp9[] = "!!ARBfp1.0\nTEX result.color, fragment.texcoord[0], texture[9], 2D;\nEND\n";
        static const GLenum targets[] = { 0x8620, 0x8804 };
        static const GLenum names[] = { 0x88a2, 0x88a6, 0x88aa, 0x88ae };
        static const GLubyte green[] = { 0, 255, 0, 255 };
        static const GLubyte green_red[] = { 0, 255, 0, 255, 255, 0, 0, 255 };
        static const GLubyte blue[] = { 0, 0, 255, 255 };
        GLuint prog[2], tex1, decoy = 0;
        GLint n, again, tex_before, tex_after, under;
        GLenum err;
        int t, k;
        int high = !strcmp(scene, "arbtex9");
        const char *textext = high ? texfp9 : texfp;
        if (!gen || !bind || !str || !info || !del || (high && !active)) {
            printf("FAIL entrées de requête ARB absentes\n");
            return 4;
        }
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, 0, H, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        if (high) {
            GLint images = 0, coords = 0;
            glGetIntegerv(0x8872, &images); /* GL_MAX_TEXTURE_IMAGE_UNITS_ARB */
            glGetIntegerv(0x8871, &coords); /* GL_MAX_TEXTURE_COORDS_ARB */
            printf("  ARB16 limites images=%ld coordonnées=%ld\n", (long)images, (long)coords);
            if (glGetError() || images < 16 || coords != 8) {
                printf("FAIL limites ARB16 (16 images, 8 coordonnées)\n"); failures++;
            }
        }
        gen(2, prog);
        for (t = 0; t < 2; ++t) {
            const char *text = t ? fp : vp;
            bind(targets[t], prog[t]);
            str(targets[t], 0x8875, (GLsizei)strlen(text), text);
            for (k = 0; k < 4; ++k) {
                n = again = -1;
                info(targets[t], names[k], &n);
                info(targets[t], names[k], &again);
                err = glGetError();
                printf("  ARB info avant dessin cible=%04x nom=%04x valeur=%ld répétée=%ld erreur=%x\n",
                       targets[t], names[k], (long)n, (long)again, (unsigned)err);
                if (err || n < 0 || n != again || (!k && n == 0)) {
                    printf("FAIL compte natif absent ou instable\n"); failures++;
                }
            }
            under = -1;
            info(targets[t], 0x88b6, &under);
            if (glGetError() || under != 1) {
                printf("FAIL programme simple hors limites natives : %ld\n", (long)under);
                failures++;
            }
        }
        tex_before = -1;
        info(0x8804, 0x8809, &tex_before);
        glEnable(0x8804);
        glClearColor(0, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_TRIANGLES);
        glVertex2f(4,4); glVertex2f(60,4); glVertex2f(4,60);
        glEnd(); glFinish();
        check("(a) FP interrogé avant dessin : rouge", 16, 47, 0xFF0000);
        /* Même objet et nouvelle source : les comptes doivent être ceux du
           nouveau compilé, même sans dessin entre ProgramString et Get. */
        str(0x8804, 0x8875, (GLsizei)strlen(textext), textext);
        tex_after = -1;
        info(0x8804, 0x8809, &tex_after);
        err = glGetError();
        printf("  ARB remplacement : TEX natif %ld → %ld, erreur=%x\n",
               (long)tex_before, (long)tex_after, (unsigned)err);
        if (err || tex_before != 0 || tex_after <= 0) {
            printf("FAIL statistiques de la source remplacée\n"); failures++;
        }
        if (high) {
            active(GL_TEXTURE0_ARB);
            glGenTextures(1, &decoy); glBindTexture(GL_TEXTURE_2D, decoy);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, blue);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            active(GL_TEXTURE0_ARB + 9);
        }
        glGenTextures(1, &tex1); glBindTexture(GL_TEXTURE_2D, tex1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, high ? 2 : 1, 1, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, high ? green_red : green);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        if (high) active(GL_TEXTURE0_ARB);
        glTexCoord2f(0.5f, 0.5f);
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_TRIANGLES);
        if (high) glTexCoord2f(0, 0);
        glVertex2f(4,4);
        if (high) glTexCoord2f(1, 0);
        glVertex2f(60,4);
        if (high) glTexCoord2f(0, 1);
        glVertex2f(4,60);
        glEnd(); glFinish();
        check("(b) FP remplacé et interrogé : texture verte", 16, 47, 0x00FF00);
        if (high) {
            check("(b) sampler 9, coordonnée 0 interpolée : rouge", 44, 47, 0xFF0000);
            active(GL_TEXTURE0_ARB + 9); glBindTexture(GL_TEXTURE_2D, decoy);
            active(GL_TEXTURE0_ARB);
            glClear(GL_COLOR_BUFFER_BIT);
            glBegin(GL_TRIANGLES);
            glVertex2f(4,4); glVertex2f(60,4); glVertex2f(4,60);
            glEnd(); glFinish();
            check("(c) liaison sampler 9 changée : texture bleue", 16, 47, 0x0000FF);
        }
        glDisable(0x8804); bind(0x8804, 0); bind(0x8620, 0);
        del(2, prog); glDeleteTextures(1, &tex1);
        if (decoy) glDeleteTextures(1, &decoy);
        if (glGetError()) { printf("FAIL erreur GL finale arbinfo\n"); failures++; }
    } else if (!strcmp(scene, "arbvp") || !strcmp(scene, "arbfp")) {
        /* v16 : programmes ARB de sommets (arbvp) et de fragments (arbfp),
           ce que Colin McRae emploie pour toute sa course. Triangle (4,4)
           (60,4) (4,60) en coordonnées GL sur fond bleu ; témoins : dedans
           (16, 47 depuis le haut), dehors (48, 47). Le rendu d'Apple
           (POMPPC_GL_DISABLE=1) émule les programmes de SOMMETS et sert de
           référence pour arbvp ; il n'annonce pas GL_ARB_fragment_program
           et IGNORE glEnable(GL_FRAGMENT_PROGRAM_ARB) sans erreur (vu en
           vrai, 23/09/2026) : arbfp n'a de référence que sur l'hôte.
             arbvp : MVP par program.env[0..3] (lignes d'un glOrtho), couleur
                     = vertex.attrib[1] (générique, ROUGE ; la couleur
                     conventionnelle est VERTE et doit être ignorée) ×
                     program.local[0] ; puis local (0,0,1) → noir ; puis clé
                     à 0 → pipeline fixe, vert.
             arbfp : couleur = program.env[0] (jaune) sans texture ; puis un
                     TEX d'une texture LIÉE MAIS NON ALLUMÉE (rouge) ; puis
                     vp + fp ensemble (fragment.color = attrib[1], rouge). */
        typedef void (*gp_f)(GLsizei, GLuint *);
        typedef void (*bp_f)(GLenum, GLuint);
        typedef void (*ps_f)(GLenum, GLenum, GLsizei, const GLvoid *);
        typedef void (*pe_f)(GLenum, GLuint, const GLfloat *);
        typedef void (*va_f)(GLuint, GLint, GLenum, GLboolean, GLsizei, const GLvoid *);
        typedef void (*ea_f)(GLuint);
        gp_f gen = (gp_f)gl_sym("glGenProgramsARB", "glGenProgramsARB");
        bp_f bind = (bp_f)gl_sym("glBindProgramARB", "glBindProgramARB");
        ps_f str = (ps_f)gl_sym("glProgramStringARB", "glProgramStringARB");
        pe_f env = (pe_f)gl_sym("glProgramEnvParameter4fvARB", "glProgramEnvParameter4fvARB");
        pe_f loc = (pe_f)gl_sym("glProgramLocalParameter4fvARB", "glProgramLocalParameter4fvARB");
        va_f vap = (va_f)gl_sym("glVertexAttribPointerARB", "glVertexAttribPointerARB");
        ea_f eva = (ea_f)gl_sym("glEnableVertexAttribArrayARB", "glEnableVertexAttribArrayARB");
        ea_f dva = (ea_f)gl_sym("glDisableVertexAttribArrayARB", "glDisableVertexAttribArrayARB");
        static const char vp_text[] =
            "!!ARBvp1.0\n"
            "PARAM mvp[4] = { program.env[0..3] };\n"
            "OUTPUT oPos = result.position;\n"
            "DP4 oPos.x, mvp[0], vertex.position;\n"
            "DP4 oPos.y, mvp[1], vertex.position;\n"
            "DP4 oPos.z, mvp[2], vertex.position;\n"
            "DP4 oPos.w, mvp[3], vertex.position;\n"
            "MUL result.color, vertex.attrib[1], program.local[0];\n"
            "END\n";
        static const char fp_env_text[] = "!!ARBfp1.0\nMOV result.color, program.env[0];\nEND\n";
        static const char fp_tex_text[] =
            "!!ARBfp1.0\nTEX result.color, fragment.texcoord[0], texture[0], 2D;\nEND\n";
        static const char fp_col_text[] = "!!ARBfp1.0\nMOV result.color, fragment.color;\nEND\n";
        static const GLfloat pos[3][2] = { { 4, 4 }, { 60, 4 }, { 4, 60 } };
        static const GLfloat red[3][4] = { { 1, 0, 0, 1 }, { 1, 0, 0, 1 }, { 1, 0, 0, 1 } };
        static const GLfloat green[3][4] = { { 0, 1, 0, 1 }, { 0, 1, 0, 1 }, { 0, 1, 0, 1 } };
        static const GLubyte texel[4 * 4] = { 255, 0, 0, 255, 0, 255, 0, 255,
                                              0, 0, 255, 255, 255, 255, 255, 255 };
        GLfloat rows[4][4], one[4] = { 1, 1, 1, 1 }, blue[4] = { 0, 0, 1, 1 };
        GLfloat yellow[4] = { 1, 1, 0, 1 };
        GLuint prog[4], tex1;
        int vp = !strcmp(scene, "arbvp"), r, k;
        const int IX = 16, IY = 47, OX = 48, OY = 47;   /* témoins, y depuis le haut */
#define ARB_VP 0x8620
#define ARB_FP 0x8804
#define ARB_ASCII 0x8875
        if (!gen || !bind || !str || !env || !loc || !vap || !eva || !dva) {
            printf("FAIL entrées ARB_vertex_program/fragment_program absentes\n");
            failures++;
            return 4;
        }
        /* glOrtho(0, W, 0, H, -1, 1) en lignes : ce que le programme lit */
        memset(rows, 0, sizeof(rows));
        rows[0][0] = 2.0f / W; rows[0][3] = -1.0f;
        rows[1][1] = 2.0f / H; rows[1][3] = -1.0f;
        rows[2][2] = -1.0f;
        rows[3][3] = 1.0f;
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, 0, H, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glDisable(GL_DEPTH_TEST);
        glClearColor(0, 0, 1, 1);
        while (glGetError() != GL_NO_ERROR) { }
        gen(4, prog);
        bind(ARB_VP, prog[0]);
        str(ARB_VP, ARB_ASCII, (GLsizei)strlen(vp_text), vp_text);
        printf("  vp : erreur GL après ProgramString = 0x%x\n", (unsigned)glGetError());
        for (k = 0; k < 4; k++)
            env(ARB_VP, (GLuint)k, rows[k]);
        loc(ARB_VP, 0, one);
        glEnableClientState(GL_VERTEX_ARRAY);
        glVertexPointer(2, GL_FLOAT, 0, pos);
        glEnableClientState(GL_COLOR_ARRAY);
        glColorPointer(4, GL_FLOAT, 0, green);
        vap(1, 4, GL_FLOAT, GL_FALSE, 0, red);
        eva(1);
        if (vp) {
            glEnable(ARB_VP);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            check("(a) vp : attrib[1] rouge, env = MVP", IX, IY, 0xFF0000);
            check("(a) dehors : fond", OX, OY, 0x0000FF);
            loc(ARB_VP, 0, blue);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            check("(b) local (0,0,1) : rouge × bleu = noir", IX, IY, 0x000000);
            glDisable(ARB_VP);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            check("(c) clé à 0 : pipeline fixe, couleur verte", IX, IY, 0x00FF00);
            check("(c) dehors : fond", OX, OY, 0x0000FF);
            loc(ARB_VP, 0, one);
        } else {
            glDisable(ARB_VP);
            bind(ARB_FP, prog[1]);
            str(ARB_FP, ARB_ASCII, (GLsizei)strlen(fp_env_text), fp_env_text);
            printf("  fp : erreur GL après ProgramString = 0x%x\n", (unsigned)glGetError());
            env(ARB_FP, 0, yellow);
            glEnable(ARB_FP);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            check("(d) fp : program.env[0] jaune", IX, IY, 0xFFFF00);
            check("(d) dehors : fond", OX, OY, 0x0000FF);
            /* texture liée, JAMAIS allumée : sous programme, glEnable ne compte pas */
            glGenTextures(1, &tex1);
            glBindTexture(GL_TEXTURE_2D, tex1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glDisable(GL_TEXTURE_2D);
            glTexCoord2f(0.25f, 0.25f);                  /* texel (0,0) : rouge */
            bind(ARB_FP, prog[2]);
            str(ARB_FP, ARB_ASCII, (GLsizei)strlen(fp_tex_text), fp_tex_text);
            printf("  fp tex : erreur GL après ProgramString = 0x%x\n", (unsigned)glGetError());
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            check("(e) fp : TEX d'une texture liée non allumée", IX, IY, 0xFF0000);
            /* vp + fp */
            bind(ARB_FP, prog[3]);
            str(ARB_FP, ARB_ASCII, (GLsizei)strlen(fp_col_text), fp_col_text);
            glEnable(ARB_VP);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            check("(f) vp + fp : fragment.color = attrib[1] rouge", IX, IY, 0xFF0000);
            check("(f) dehors : fond", OX, OY, 0x0000FF);
            glDisable(ARB_VP);
            glDisable(ARB_FP);
            glDeleteTextures(1, &tex1);
        }
        dva(1);
        glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);
        r = (int)glGetError();
        printf("  erreur GL finale = 0x%x\n", (unsigned)r);
        glFinish();
    } else if (!strcmp(scene, "rect") || !strcmp(scene, "rectfp")) {
        /* 27/09 (Colin McRae, docs/re/cmr-rendu-vers-texture.md) : textures
           RECTANGLE (GL_EXT_texture_rectangle), coordonnées en texels.
             rect   : pipeline fixe, 2D ET rectangle allumés sur l'unité 0
                      (masque 0xc d'IndirectX : le rectangle l'emporte) ;
                      (a) texture 4×2 définie par glTexImage2D ; (b) copie de
                      l'écran par glCopyTexImage2D puis glCopyTexSubImage2D
                      (réduction d'IndirectX) et redessin, orientation OpenGL.
             rectfp : programme de fragments « TEX …, texture[0], RECT »
                      (c) coordonnées en texels ; (d) programme de sommets qui
                      les met à l'échelle par program.local[0] (« pixel space
                      UV » d'IndirectX, TLJF) ; texture liée, JAMAIS allumée.
           Référence d'Apple : rect oui ; rectfp non (Apple n'annonce pas
           GL_ARB_fragment_program) — les témoins suffisent. */
#ifndef GL_TEXTURE_RECTANGLE_EXT
#define GL_TEXTURE_RECTANGLE_EXT 0x84F5
#endif
        typedef void (*gp_f)(GLsizei, GLuint *);
        typedef void (*bp_f)(GLenum, GLuint);
        typedef void (*ps_f)(GLenum, GLenum, GLsizei, const GLvoid *);
        typedef void (*pe_f)(GLenum, GLuint, const GLfloat *);
        static const GLubyte tx[2][4][4] = {       /* rangée 0 = BAS (OpenGL) */
            { { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 }, { 255, 255, 255, 255 } },
            { { 255, 255, 0, 255 }, { 255, 0, 255, 255 }, { 0, 255, 255, 255 }, { 0, 0, 0, 255 } } };
        static const unsigned long want[2][4] = {
            { 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF },
            { 0xFFFF00, 0xFF00FF, 0x00FFFF, 0x000000 } };
        static const char fp_rect[] =
            "!!ARBfp1.0\nTEX result.color, fragment.texcoord[0], texture[0], RECT;\nEND\n";
        static const char vp_scale[] =
            "!!ARBvp1.0\n"
            "PARAM tf = program.local[0];\n"
            "TEMP t;\n"
            "DP4 result.position.x, state.matrix.mvp.row[0], vertex.position;\n"
            "DP4 result.position.y, state.matrix.mvp.row[1], vertex.position;\n"
            "DP4 result.position.z, state.matrix.mvp.row[2], vertex.position;\n"
            "DP4 result.position.w, state.matrix.mvp.row[3], vertex.position;\n"
            "MOV t, vertex.texcoord[0];\n"
            "MUL t.x, tf.x, t.x;\n"
            "MUL t.y, tf.y, t.y;\n"
            "MOV result.texcoord[0], t;\n"
            "MOV result.color, vertex.color;\n"
            "END\n";
        GLuint tex[2], prog[2];
        int fp = !strcmp(scene, "rectfp"), i, j;
        gp_f gen = (gp_f)gl_sym("glGenProgramsARB", "glGenProgramsARB");
        bp_f bind = (bp_f)gl_sym("glBindProgramARB", "glBindProgramARB");
        ps_f str = (ps_f)gl_sym("glProgramStringARB", "glProgramStringARB");
        pe_f loc = (pe_f)gl_sym("glProgramLocalParameter4fvARB", "glProgramLocalParameter4fvARB");
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        /* GLEngine tient la cible même quand le rendu ne l'annonce pas (le
           GLDriver d'Apple ne l'annonce pas ; IndirectX s'en sert quand même
           pour ses copies d'écran) : on le dit, sans s'arrêter. */
        printf("  GL_EXT_texture_rectangle %s\n",
               ext && (strstr(ext, "GL_EXT_texture_rectangle") || strstr(ext, "GL_ARB_texture_rectangle"))
               ? "annoncée" : "NON annoncée (cible tenue par GLEngine)");
        if (ext && (strstr(ext, "GL_EXT_texture_rectangle") || strstr(ext, "GL_ARB_texture_rectangle"))) {
            GLint ri = 0;
            GLfloat rf = 0;
            GLdouble rd = 0;
            glGetIntegerv(0x84f8, &ri);
            glGetFloatv(0x84f8, &rf);
            glGetDoublev(0x84f8, &rd);
            printf("  taille rectangle int=%ld float=%g double=%g\n", (long)ri, rf, rd);
            check_cond("limite rectangle positive et coherente", ri > 0 && rf == ri && rd == ri);
        }
        if (fp && (!gen || !bind || !str || !loc)) {
            printf("FAIL entrées ARB absentes\n");
            failures++;
            return 4;
        }
        glDisable(GL_DEPTH_TEST);
        glClearColor(0, 0, 0, 1);
        glGenTextures(2, tex);
        glBindTexture(GL_TEXTURE_RECTANGLE_EXT, tex[0]);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_RECTANGLE_EXT, 0, GL_RGBA, 4, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, tx);
        glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        printf("  erreur GL après la définition = 0x%x\n", (unsigned)glGetError());
        if (!fp) {
            glEnable(GL_TEXTURE_2D);                /* masque 0xc, comme IndirectX */
            glEnable(GL_TEXTURE_RECTANGLE_EXT);
        } else {
            gen(2, prog);
            bind(0x8804, prog[0]);
            str(0x8804, 0x8875, (GLsizei)strlen(fp_rect), fp_rect);
            printf("  fp RECT : erreur GL après ProgramString = 0x%x\n", (unsigned)glGetError());
            glEnable(0x8804);
        }
        /* (a)/(c) quad plein écran, t de 0 (bas) à 2 (haut) : projection y vers
           le bas, donc le sommet du HAUT de l'écran porte t = 2 */
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_QUADS);
        glTexCoord2f(0, 2); glVertex2f(0, 0);
        glTexCoord2f(4, 2); glVertex2f((GLfloat)W, 0);
        glTexCoord2f(4, 0); glVertex2f((GLfloat)W, (GLfloat)H);
        glTexCoord2f(0, 0); glVertex2f(0, (GLfloat)H);
        glEnd();
        glFinish();
        for (j = 0; j < 2; j++)
            for (i = 0; i < 4; i++) {
                char what[48];
                snprintf(what, sizeof(what), "%s texel (%d,%d)", fp ? "(c) fp" : "(a) fixe", i, j);
                check(what, W * i / 4 + W / 8, H - 1 - (H * j / 2 + H / 4), want[j][i]);
            }
        if (fp) {
            /* (d) texcoords normalisés × program.local[0] = (4, 2) */
            GLfloat tf[4] = { 4, 2, 0, 0 };
            bind(0x8620, prog[1]);
            str(0x8620, 0x8875, (GLsizei)strlen(vp_scale), vp_scale);
            printf("  vp échelle : erreur GL après ProgramString = 0x%x\n", (unsigned)glGetError());
            loc(0x8620, 0, tf);
            glEnable(0x8620);
            /* en TABLEAUX, comme IndirectX (glTexCoord entre glBegin et glEnd
               sous programme de sommets se perdait jusqu'au 07/10 : c'est la
               scène vpimm qui l'éprouve désormais) */
            {
                GLfloat vq[4][2], tq[4][2] = { { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 } };
                vq[0][0] = 0; vq[0][1] = 0; vq[1][0] = (GLfloat)W; vq[1][1] = 0;
                vq[2][0] = (GLfloat)W; vq[2][1] = (GLfloat)H; vq[3][0] = 0; vq[3][1] = (GLfloat)H;
                glColor3f(1, 1, 1);
                glEnableClientState(GL_VERTEX_ARRAY);
                glVertexPointer(2, GL_FLOAT, 0, vq);
                glEnableClientState(GL_TEXTURE_COORD_ARRAY);
                glTexCoordPointer(2, GL_FLOAT, 0, tq);
                glClear(GL_COLOR_BUFFER_BIT);
                glDrawArrays(GL_QUADS, 0, 4);
                glDisableClientState(GL_TEXTURE_COORD_ARRAY);
                glDisableClientState(GL_VERTEX_ARRAY);
            }
            glFinish();
            for (j = 0; j < 2; j++)
                for (i = 0; i < 4; i++) {
                    char what[48];
                    snprintf(what, sizeof(what), "(d) vp×local texel (%d,%d)", i, j);
                    check(what, W * i / 4 + W / 8, H - 1 - (H * j / 2 + H / 4), want[j][i]);
                }
            glDisable(0x8620);
            glDisable(0x8804);
        } else {
            /* (b) copie de l'écran dans un rectangle, comme la réduction
               d'IndirectX : haut rouge, bas vert à gauche, bleu à droite */
            glDisable(GL_TEXTURE_RECTANGLE_EXT);
            glDisable(GL_TEXTURE_2D);
            glEnable(GL_SCISSOR_TEST);
            glClearColor(0, 1, 0, 1); glScissor(0, 0, W / 2, H); glClear(GL_COLOR_BUFFER_BIT);
            glClearColor(0, 0, 1, 1); glScissor(W / 2, 0, W - W / 2, H); glClear(GL_COLOR_BUFFER_BIT);
            glClearColor(1, 0, 0, 1); glScissor(0, H - H / 4, W, H / 4); glClear(GL_COLOR_BUFFER_BIT);
            glDisable(GL_SCISSOR_TEST);
            glBindTexture(GL_TEXTURE_RECTANGLE_EXT, tex[1]);
            glCopyTexImage2D(GL_TEXTURE_RECTANGLE_EXT, 0, GL_RGBA8, 0, 0, W, H, 0);
            glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glCopyTexSubImage2D(GL_TEXTURE_RECTANGLE_EXT, 0, 0, 0, 0, 0, W, H);
            printf("  erreur GL après les copies = 0x%x\n", (unsigned)glGetError());
            glClearColor(1, 1, 1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glEnable(GL_TEXTURE_2D);
            glEnable(GL_TEXTURE_RECTANGLE_EXT);
            glBegin(GL_QUADS);
            glTexCoord2f(0, (GLfloat)H); glVertex2f(0, 0);
            glTexCoord2f((GLfloat)W, (GLfloat)H); glVertex2f((GLfloat)W, 0);
            glTexCoord2f((GLfloat)W, 0); glVertex2f((GLfloat)W, (GLfloat)H);
            glTexCoord2f(0, 0); glVertex2f(0, (GLfloat)H);
            glEnd();
            glFinish();
            check("(b) copie : haut rouge", W / 4, H / 8, 0xFF0000);
            check("(b) copie : bas gauche vert", W / 4, H - H / 8, 0x00FF00);
            check("(b) copie : bas droite bleu", W - W / 4, H - H / 8, 0x0000FF);
            glDisable(GL_TEXTURE_RECTANGLE_EXT);
            glDisable(GL_TEXTURE_2D);
        }
        glDeleteTextures(2, tex);
        printf("  erreur GL finale = 0x%x\n", (unsigned)glGetError());
        glFinish();
    } else if (!strcmp(scene, "vpimm")) {
        /* 07/10 (TODO « coordonnées de texture en mode immédiat sous programme
           de sommets », vu en écrivant rectfp) : glBegin/glEnd sous un
           programme de sommets ARB, pipeline de fragments FIXE (texture 2D
           4×2 allumée, GL_REPLACE, GL_NEAREST). Référence : le rendu d'Apple,
           qui émule les programmes de sommets.
             (a) vertex.texcoord[0] → result.texcoord[0], glTexCoord2f par
                 sommet : chaque quart de l'écran montre son texel ;
             (b) vertex.texcoord[1] → result.texcoord[0], glMultiTexCoord2f
                 (unité 1, SANS texture) par sommet, glTexCoord2f constant et
                 faux (texel noir) ;
             (c) le contraire, en TABLEAUX : tableau de texcoord 0 employé
                 puis DÉSACTIVÉ (pointeur résolu de GLEngine périmé, cf.
                 docs/re/programmes-arb.md §3 bis), glTexCoord2f courant →
                 texel (2,1) cyan partout ;
             (d) vertex.color en immédiat, texture éteinte : quad gauche
                 rouge, quad droit vert, dans le même glBegin. */
        typedef void (*gp_f)(GLsizei, GLuint *);
        typedef void (*bp_f)(GLenum, GLuint);
        typedef void (*ps_f)(GLenum, GLenum, GLsizei, const GLvoid *);
        static const GLubyte tx[2][4][4] = {       /* rangée 0 = BAS (OpenGL) */
            { { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 }, { 255, 255, 255, 255 } },
            { { 255, 255, 0, 255 }, { 255, 0, 255, 255 }, { 0, 255, 255, 255 }, { 0, 0, 0, 255 } } };
        static const unsigned long want[2][4] = {
            { 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF },
            { 0xFFFF00, 0xFF00FF, 0x00FFFF, 0x000000 } };
        static const char vp_t0[] =
            "!!ARBvp1.0\n"
            "DP4 result.position.x, state.matrix.mvp.row[0], vertex.position;\n"
            "DP4 result.position.y, state.matrix.mvp.row[1], vertex.position;\n"
            "DP4 result.position.z, state.matrix.mvp.row[2], vertex.position;\n"
            "DP4 result.position.w, state.matrix.mvp.row[3], vertex.position;\n"
            "MOV result.texcoord[0], vertex.texcoord[0];\n"
            "MOV result.color, vertex.color;\n"
            "END\n";
        static const char vp_t1[] =
            "!!ARBvp1.0\n"
            "DP4 result.position.x, state.matrix.mvp.row[0], vertex.position;\n"
            "DP4 result.position.y, state.matrix.mvp.row[1], vertex.position;\n"
            "DP4 result.position.z, state.matrix.mvp.row[2], vertex.position;\n"
            "DP4 result.position.w, state.matrix.mvp.row[3], vertex.position;\n"
            "MOV result.texcoord[0], vertex.texcoord[1];\n"
            "MOV result.color, vertex.color;\n"
            "END\n";
        static const GLfloat junk[4][2] = { { 0.9f, 0.9f }, { 0.9f, 0.9f }, { 0.9f, 0.9f }, { 0.9f, 0.9f } };
        static const GLfloat tq[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
        GLfloat vq[4][2];
        GLuint tex, prog[2];
        int i, j, pass;
        gp_f gen = (gp_f)gl_sym("glGenProgramsARB", "glGenProgramsARB");
        bp_f bind = (bp_f)gl_sym("glBindProgramARB", "glBindProgramARB");
        ps_f str = (ps_f)gl_sym("glProgramStringARB", "glProgramStringARB");
        if (!gen || !bind || !str) {
            printf("FAIL entrées ARB_vertex_program absentes\n");
            failures++;
            return 4;
        }
        vq[0][0] = 0; vq[0][1] = 0; vq[1][0] = (GLfloat)W; vq[1][1] = 0;
        vq[2][0] = (GLfloat)W; vq[2][1] = (GLfloat)H; vq[3][0] = 0; vq[3][1] = (GLfloat)H;
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, 0, H, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glDisable(GL_DEPTH_TEST);
        glClearColor(0.5f, 0.5f, 0.5f, 1);
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, tx);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glEnable(GL_TEXTURE_2D);
        gen(2, prog);
        bind(ARB_VP, prog[0]);
        str(ARB_VP, ARB_ASCII, (GLsizei)strlen(vp_t0), vp_t0);
        bind(ARB_VP, prog[1]);
        str(ARB_VP, ARB_ASCII, (GLsizei)strlen(vp_t1), vp_t1);
        printf("  erreur GL après les ProgramString = 0x%x\n", (unsigned)glGetError());
        glEnable(ARB_VP);
        /* (a) puis (b) : quad plein écran en mode immédiat */
        for (pass = 0; pass < 2; pass++) {
            bind(ARB_VP, prog[pass]);
            glClear(GL_COLOR_BUFFER_BIT);
            glColor3f(1, 1, 1);
            glBegin(GL_QUADS);
            for (i = 0; i < 4; i++) {
                if (pass == 0) {
                    glTexCoord2f(tq[i][0], tq[i][1]);
                } else {
                    glTexCoord2f(0.9f, 0.9f);
                    glMultiTexCoord2fARB(GL_TEXTURE1_ARB, tq[i][0], tq[i][1]);
                }
                glVertex2f(vq[i][0], vq[i][1]);
            }
            glEnd();
            glFinish();
            for (j = 0; j < 2; j++)
                for (i = 0; i < 4; i++) {
                    char what[48];
                    snprintf(what, sizeof(what), "(%c) imm texcoord[%d] (%d,%d)", 'a' + pass, pass, i, j);
                    check(what, W * i / 4 + W / 8, H - 1 - (H * j / 2 + H / 4), want[j][i]);
                }
        }
        /* (c) tableaux : texcoord 0 actif pour un dessin du pipeline fixe
           (le pointeur résolu de GLEngine y est posé), puis désactivé ; sous
           programme, vertex.texcoord[0] vaut alors la valeur COURANTE */
        glDisable(ARB_VP);
        glEnableClientState(GL_VERTEX_ARRAY);
        glVertexPointer(2, GL_FLOAT, 0, vq);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glTexCoordPointer(2, GL_FLOAT, 0, junk);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_QUADS, 0, 4);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        bind(ARB_VP, prog[0]);
        glEnable(ARB_VP);
        glTexCoord2f(0.625f, 0.75f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_QUADS, 0, 4);
        glDisableClientState(GL_VERTEX_ARRAY);
        glFinish();
        for (j = 0; j < 2; j++)
            for (i = 0; i < 4; i++) {
                char what[48];
                snprintf(what, sizeof(what), "(c) tableaux courant (%d,%d)", i, j);
                check(what, W * i / 4 + W / 8, H - 1 - (H * j / 2 + H / 4), 0x00FFFF);
            }
        /* (d) couleur par sommet en immédiat, texture éteinte */
        glDisable(GL_TEXTURE_2D);
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_QUADS);
        glColor3f(1, 0, 0);
        glVertex2f(0, 0); glVertex2f((GLfloat)(W / 2), 0);
        glVertex2f((GLfloat)(W / 2), (GLfloat)H); glVertex2f(0, (GLfloat)H);
        glColor3f(0, 1, 0);
        glVertex2f((GLfloat)(W / 2), 0); glVertex2f((GLfloat)W, 0);
        glVertex2f((GLfloat)W, (GLfloat)H); glVertex2f((GLfloat)(W / 2), (GLfloat)H);
        glEnd();
        glFinish();
        check("(d) imm couleur gauche", W / 4, H / 2, 0xFF0000);
        check("(d) imm couleur droite", W - W / 4, H / 2, 0x00FF00);
        /* (e) comme (c), pour la couleur : tableau de couleurs employé puis
           désactivé, couleur courante jaune sous programme */
        {
            static const GLfloat blue4[4][4] = { { 0, 0, 1, 1 }, { 0, 0, 1, 1 }, { 0, 0, 1, 1 }, { 0, 0, 1, 1 } };
            glDisable(ARB_VP);
            glEnableClientState(GL_VERTEX_ARRAY);
            glVertexPointer(2, GL_FLOAT, 0, vq);
            glEnableClientState(GL_COLOR_ARRAY);
            glColorPointer(4, GL_FLOAT, 0, blue4);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_QUADS, 0, 4);
            glDisableClientState(GL_COLOR_ARRAY);
            glEnable(ARB_VP);
            glColor3f(1, 1, 0);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_QUADS, 0, 4);
            glDisableClientState(GL_VERTEX_ARRAY);
            glFinish();
            check("(e) tableaux couleur courante", W / 4, H / 2, 0xFFFF00);
            check("(e) tableaux couleur courante", W - W / 4, H / 4, 0xFFFF00);
        }
        /* (f)…(m) (07/10, TODO « mode immédiat sous programme de sommets,
           suites ») : les autres entrées du programme, recopiées vers
           result.color, texture éteinte. Pour chacune : en immédiat, une
           valeur par moitié d'écran dans le MÊME glBegin (gauche, droite) ;
           puis en tableaux, tableau employé puis DÉSACTIVÉ, valeur courante
           attendue partout. Les valeurs initiales et celles du tableau
           employé diffèrent toutes de l'attendu.
             (f) (g) vertex.normal (éclairage éteint) : glNormal3f ;
             (h) (i) vertex.color.secondary : glSecondaryColor3f ;
             (j) (k) vertex.fogcoord (brouillard éteint) : glFogCoordf ;
             (l) (m) vertex.attrib[6] : glVertexAttrib4fARB(6). */
        {
            typedef void (*sc3_f)(GLfloat, GLfloat, GLfloat);
            typedef void (*scp_f)(GLint, GLenum, GLsizei, const GLvoid *);
            typedef void (*fc_f)(GLfloat);
            typedef void (*fcp_f)(GLenum, GLsizei, const GLvoid *);
            typedef void (*va4_f)(GLuint, GLfloat, GLfloat, GLfloat, GLfloat);
            typedef void (*vap_f)(GLuint, GLint, GLenum, GLboolean, GLsizei, const GLvoid *);
            typedef void (*eva_f)(GLuint);
            static const char *const src[4] = {
                "!!ARBvp1.0\n"
                "PARAM zero = { 0, 0, 0, 0 };\n"
                "DP4 result.position.x, state.matrix.mvp.row[0], vertex.position;\n"
                "DP4 result.position.y, state.matrix.mvp.row[1], vertex.position;\n"
                "DP4 result.position.z, state.matrix.mvp.row[2], vertex.position;\n"
                "DP4 result.position.w, state.matrix.mvp.row[3], vertex.position;\n"
                "MOV result.color, vertex.normal;\n"
                "MOV result.color.secondary, zero;\n"
                "END\n",
                "!!ARBvp1.0\n"
                "PARAM zero = { 0, 0, 0, 0 };\n"
                "DP4 result.position.x, state.matrix.mvp.row[0], vertex.position;\n"
                "DP4 result.position.y, state.matrix.mvp.row[1], vertex.position;\n"
                "DP4 result.position.z, state.matrix.mvp.row[2], vertex.position;\n"
                "DP4 result.position.w, state.matrix.mvp.row[3], vertex.position;\n"
                "MOV result.color, vertex.color.secondary;\n"
                "MOV result.color.secondary, zero;\n"
                "END\n",
                "!!ARBvp1.0\n"
                "PARAM zero = { 0, 0, 0, 0 };\n"
                "DP4 result.position.x, state.matrix.mvp.row[0], vertex.position;\n"
                "DP4 result.position.y, state.matrix.mvp.row[1], vertex.position;\n"
                "DP4 result.position.z, state.matrix.mvp.row[2], vertex.position;\n"
                "DP4 result.position.w, state.matrix.mvp.row[3], vertex.position;\n"
                "MOV result.color, vertex.fogcoord.x;\n"
                "MOV result.color.secondary, zero;\n"
                "END\n",
                "!!ARBvp1.0\n"
                "PARAM zero = { 0, 0, 0, 0 };\n"
                "DP4 result.position.x, state.matrix.mvp.row[0], vertex.position;\n"
                "DP4 result.position.y, state.matrix.mvp.row[1], vertex.position;\n"
                "DP4 result.position.z, state.matrix.mvp.row[2], vertex.position;\n"
                "DP4 result.position.w, state.matrix.mvp.row[3], vertex.position;\n"
                "MOV result.color, vertex.attrib[6];\n"
                "MOV result.color.secondary, zero;\n"
                "END\n" };
            static const char *const nom[4] = { "normale", "secondaire", "brouillard", "attrib[6]" };
            /* valeurs : gauche, droite (immédiat), tableau employé, courante */
            static const GLfloat val[4][4][4] = {
                { { 1, 0, 1, 1 }, { 0, 1, 1, 1 }, { 1, 1, 0, 1 }, { 1, 0, 0, 1 } },
                { { 1, 0, 1, 1 }, { 0, 1, 1, 1 }, { 1, 1, 0, 1 }, { 0, 1, 0, 1 } },
                { { 1, 0, 0, 1 }, { 0, 0, 0, 1 }, { 0, 0, 0, 1 }, { 1, 0, 0, 1 } },
                { { 1, 0, 1, 1 }, { 0, 1, 1, 1 }, { 1, 1, 0, 1 }, { 0, 0, 1, 1 } } };
            static const unsigned long wl[4] = { 0xFF00FF, 0xFF00FF, 0xFFFFFF, 0xFF00FF };
            static const unsigned long wr[4] = { 0x00FFFF, 0x00FFFF, 0x000000, 0x00FFFF };
            static const unsigned long wc[4] = { 0xFF0000, 0x00FF00, 0xFFFFFF, 0x0000FF };
            sc3_f sc3 = (sc3_f)gl_sym("glSecondaryColor3f", "glSecondaryColor3fEXT");
            scp_f scp = (scp_f)gl_sym("glSecondaryColorPointer", "glSecondaryColorPointerEXT");
            fc_f fc = (fc_f)gl_sym("glFogCoordf", "glFogCoordfEXT");
            fcp_f fcp = (fcp_f)gl_sym("glFogCoordPointer", "glFogCoordPointerEXT");
            va4_f va4 = (va4_f)gl_sym("glVertexAttrib4fARB", "glVertexAttrib4f");
            vap_f vap = (vap_f)gl_sym("glVertexAttribPointerARB", "glVertexAttribPointer");
            eva_f eva = (eva_f)gl_sym("glEnableVertexAttribArrayARB", "glEnableVertexAttribArray");
            eva_f dva = (eva_f)gl_sym("glDisableVertexAttribArrayARB", "glDisableVertexAttribArray");
            GLuint px4[4];
            GLfloat arr[4][4];
            int a, h, k;
            if (!sc3 || !scp || !fc || !fcp || !va4 || !vap || !eva || !dva) {
                printf("FAIL entrées secondaire / brouillard / génériques absentes\n");
                failures++;
                return 4;
            }
            gen(4, px4);
            for (a = 0; a < 4; a++) {
                bind(ARB_VP, px4[a]);
                str(ARB_VP, ARB_ASCII, (GLsizei)strlen(src[a]), src[a]);
            }
            printf("  erreur GL après les ProgramString (f-m) = 0x%x\n", (unsigned)glGetError());
            glDisable(GL_LIGHTING);
            glDisable(GL_FOG);
            glDisable(0x8458 /* GL_COLOR_SUM */);
            glColor3f(0.5f, 0.5f, 0.5f);
            for (a = 0; a < 4; a++) {
                char what[48];
                bind(ARB_VP, px4[a]);
                glEnable(ARB_VP);
                /* immédiat : deux quads, une valeur chacun */
                glClear(GL_COLOR_BUFFER_BIT);
                glBegin(GL_QUADS);
                for (h = 0; h < 2; h++) {
                    const GLfloat *v = val[a][h];
                    GLfloat x0 = (GLfloat)(h * W / 2), x1 = (GLfloat)((h + 1) * W / 2);
                    for (k = 0; k < 4; k++) {
                        if (a == 0) glNormal3f(v[0], v[1], v[2]);
                        else if (a == 1) sc3(v[0], v[1], v[2]);
                        else if (a == 2) fc(v[0]);
                        else va4(6, v[0], v[1], v[2], v[3]);
                        glVertex2f((k == 1 || k == 2) ? x1 : x0, (k >= 2) ? (GLfloat)H : 0);
                    }
                }
                glEnd();
                glFinish();
                snprintf(what, sizeof(what), "(%c) imm %s gauche", 'f' + 2 * a, nom[a]);
                check(what, W / 4, H / 2, wl[a]);
                snprintf(what, sizeof(what), "(%c) imm %s droite", 'f' + 2 * a, nom[a]);
                check(what, W - W / 4, H / 2, wr[a]);
                /* tableaux : tableau de l'attribut employé (pipeline fixe pour
                   les conventionnels, sous programme pour le générique), puis
                   désactivé ; valeur courante attendue */
                for (k = 0; k < 4; k++)
                    memcpy(arr[k], val[a][2], sizeof(arr[k]));
                if (a < 3)
                    glDisable(ARB_VP);
                glEnableClientState(GL_VERTEX_ARRAY);
                glVertexPointer(2, GL_FLOAT, 0, vq);
                if (a == 0) {
                    glEnableClientState(GL_NORMAL_ARRAY);
                    glNormalPointer(GL_FLOAT, 4 * sizeof(GLfloat), arr);
                } else if (a == 1) {
                    glEnableClientState(0x845E /* GL_SECONDARY_COLOR_ARRAY */);
                    scp(3, GL_FLOAT, 4 * sizeof(GLfloat), arr);
                } else if (a == 2) {
                    glEnableClientState(0x8457 /* GL_FOG_COORDINATE_ARRAY */);
                    fcp(GL_FLOAT, 4 * sizeof(GLfloat), arr);
                } else {
                    eva(6);
                    vap(6, 4, GL_FLOAT, GL_FALSE, 0, arr);
                }
                glClear(GL_COLOR_BUFFER_BIT);
                glDrawArrays(GL_QUADS, 0, 4);
                if (a == 0) glDisableClientState(GL_NORMAL_ARRAY);
                else if (a == 1) glDisableClientState(0x845E /* GL_SECONDARY_COLOR_ARRAY */);
                else if (a == 2) glDisableClientState(0x8457 /* GL_FOG_COORDINATE_ARRAY */);
                else dva(6);
                glEnable(ARB_VP);
                {
                    const GLfloat *v = val[a][3];
                    if (a == 0) glNormal3f(v[0], v[1], v[2]);
                    else if (a == 1) sc3(v[0], v[1], v[2]);
                    else if (a == 2) fc(v[0]);
                    else va4(6, v[0], v[1], v[2], v[3]);
                }
                glClear(GL_COLOR_BUFFER_BIT);
                glDrawArrays(GL_QUADS, 0, 4);
                glDisableClientState(GL_VERTEX_ARRAY);
                glFinish();
                snprintf(what, sizeof(what), "(%c) tableaux %s courante", 'g' + 2 * a, nom[a]);
                check(what, W / 4, H / 2, wc[a]);
                check(what, W - W / 4, H / 4, wc[a]);
            }
        }
        glDisable(ARB_VP);
        glDeleteTextures(1, &tex);
        printf("  erreur GL finale = 0x%x\n", (unsigned)glGetError());
        glFinish();
    } else if (!strcmp(scene, "arbvpvar")) {
        /* 26/09 : la géométrie éclatée de Colin McRae, reproduite hors du jeu
           (docs/re/cmr-var.md). IndirectX (IdxDirect3DVertexBuffer9) garde
           deux copies d'un tampon de sommets Direct3D : celle que le jeu
           verrouille et une copie « privée », seule lue par les dessins sous
           programme de sommets (ActivateVertexShader → LockPrivate). Seul
           Unlock recopie l'une dans l'autre, et seulement si le rendu annonce
           GL_APPLE_vertex_array_range (InitOpenGL → HaveExtension) : la copie
           privée est alors la plage VAR (glVertexArrayRangeAPPLE, stockage
           partagé), vidée par glFlushVertexArrayRangeAPPLE. Sans l'extension
           la copie privée reste le malloc jamais écrit. La scène suit cette
           logique à la lettre, dessine un ruban sous programme (génériques
           0..3, pas 36) depuis la copie privée, change les couleurs à chaque
           tour, puis réécrit la plage APRÈS le dessin (sans glFinishObject) :
           le rendu doit avoir lu au moment du dessin. */
        typedef void (*gp_f)(GLsizei, GLuint *);
        typedef void (*bp_f)(GLenum, GLuint);
        typedef void (*ps_f)(GLenum, GLenum, GLsizei, const GLvoid *);
        typedef void (*pe_f)(GLenum, GLuint, const GLfloat *);
        typedef void (*va_f)(GLuint, GLint, GLenum, GLboolean, GLsizei, const GLvoid *);
        typedef void (*ea_f)(GLuint);
        typedef void (*gva_f)(GLsizei, GLuint *);
        typedef void (*bva_f)(GLuint);
        typedef void (*var_f)(GLsizei, GLvoid *);
        typedef void (*vap_f)(GLenum, GLint);
        typedef void (*fo_f)(GLenum, GLint);
        gp_f gen = (gp_f)gl_sym("glGenProgramsARB", "glGenProgramsARB");
        bp_f bind = (bp_f)gl_sym("glBindProgramARB", "glBindProgramARB");
        ps_f str = (ps_f)gl_sym("glProgramStringARB", "glProgramStringARB");
        pe_f env = (pe_f)gl_sym("glProgramEnvParameter4fvARB", "glProgramEnvParameter4fvARB");
        va_f vap = (va_f)gl_sym("glVertexAttribPointerARB", "glVertexAttribPointerARB");
        ea_f eva = (ea_f)gl_sym("glEnableVertexAttribArrayARB", "glEnableVertexAttribArrayARB");
        ea_f dva = (ea_f)gl_sym("glDisableVertexAttribArrayARB", "glDisableVertexAttribArrayARB");
        gva_f genva = (gva_f)gl_sym("glGenVertexArraysAPPLE", "glGenVertexArraysAPPLE");
        bva_f bindva = (bva_f)gl_sym("glBindVertexArrayAPPLE", "glBindVertexArrayAPPLE");
        var_f range = (var_f)gl_sym("glVertexArrayRangeAPPLE", "glVertexArrayRangeAPPLE");
        var_f flushr = (var_f)gl_sym("glFlushVertexArrayRangeAPPLE", "glFlushVertexArrayRangeAPPLE");
        vap_f vaparam = (vap_f)gl_sym("glVertexArrayParameteriAPPLE", "glVertexArrayParameteriAPPLE");
        fo_f finobj = (fo_f)gl_sym("glFinishObjectAPPLE", "glFinishObjectAPPLE");
        static const char vp_text[] =
            "!!ARBvp1.0\n"
            "ATTRIB v0 = vertex.attrib[0];\n"
            "ATTRIB v1 = vertex.attrib[1];\n"
            "ATTRIB v2 = vertex.attrib[2];\n"
            "ATTRIB v3 = vertex.attrib[3];\n"
            "PARAM c[] = { program.env[0..3] };\n"
            "TEMP t;\n"
            "DP4 result.position.x, c[0], v0;\n"
            "DP4 result.position.y, c[1], v0;\n"
            "DP4 result.position.z, c[2], v0;\n"
            "DP4 result.position.w, c[3], v0;\n"
            "MUL t, v2, v1.x;\n"
            "MOV result.color, t;\n"
            "MOV result.texcoord[0], v3;\n"
            "END\n";
        enum { NV = 4, ST = 36, VBSZ = 64 * 1024 };  /* un tampon D3D : 64 Kio, comme un vrai */
        static const float xy[4][2] = { { 4, 4 }, { 60, 4 }, { 4, 60 }, { 60, 60 } };
        static GLushort idx[4] = { 0, 1, 2, 3 };
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        int have_var = ext && strstr(ext, "GL_APPLE_vertex_array_range") != 0;
        /* GLTEST_NOVAR=1 : recopie faite quand même, sans plage VAR (témoin
           du chemin Begin/End de GLEngine, pour comparer) */
        int novar = getenv("GLTEST_NOVAR") != 0;
        unsigned char *lockb = malloc(VBSZ), *priv = malloc(VBSZ);
        GLfloat rows[4][4];
        GLuint prog[1], vao = 0;
        int k, q;
        /* taille par défaut (64×64, lecture ligne 0 en haut) : le carré
           (4..60)² est plein, (62, 30) est dehors */
        const int IX = 16, IY = 47, OX = 62, OY = 30;
        if (!gen || !bind || !str || !env || !vap || !eva || !dva || !lockb || !priv) {
            printf("FAIL entrées ARB absentes\n");
            failures++;
            return 4;
        }
        /* malloc jamais écrit : ce qu'IndirectX lisait (motif reconnaissable) */
        memset(priv, 0, VBSZ);
        printf("  GL_APPLE_vertex_array_range : %s\n", have_var ? "annoncée" : "ABSENTE");
        check_cond("GL_APPLE_vertex_array_range annoncée (IndirectX : copie privée remplie)", have_var || novar);
        if (novar)
            have_var = 0;
        if (have_var && (!genva || !bindva || !range || !flushr || !vaparam)) {
            printf("FAIL entrées APPLE absentes\n");
            failures++;
            return 4;
        }
        memset(rows, 0, sizeof(rows));
        rows[0][0] = 2.0f / W; rows[0][3] = -1.0f;
        rows[1][1] = 2.0f / H; rows[1][3] = -1.0f;
        rows[2][2] = -1.0f;
        rows[3][3] = 1.0f;
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, 0, H, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_LIGHTING);
        glClearColor(0, 0, 1, 1);
        while (glGetError() != GL_NO_ERROR) { }
        gen(1, prog);
        bind(ARB_VP, prog[0]);
        str(ARB_VP, ARB_ASCII, (GLsizei)strlen(vp_text), vp_text);
        for (k = 0; k < 4; k++)
            env(ARB_VP, (GLuint)k, rows[k]);
        /* le constructeur d'IdxDirect3DVertexBuffer9 */
        if (have_var) {
            genva(1, &vao);
            bindva(vao);
            vaparam(0x851F /* STORAGE_HINT */, 0x85BF /* SHARED */);
            range(VBSZ, priv);
            printf("  erreur GL après la plage = 0x%x\n", (unsigned)glGetError());
        }
        for (k = 0; k < 6; k++) {
            char what[80];
            unsigned long off = (unsigned long)(k % 3) * 4096;   /* Lock(off) */
            unsigned char *b = lockb + off;
            for (q = 0; q < NV; q++) {
                float *f = (float *)(b + q * ST);
                f[0] = xy[q][0]; f[1] = xy[q][1]; f[2] = 0.0f;
                f[3] = 1.0f; f[4] = 0.0f; f[5] = 0.0f;
                b[q * ST + 24] = (k % 3) == 0 ? 128 : 0;
                b[q * ST + 25] = (k % 3) == 1 ? 128 : 0;
                b[q * ST + 26] = (k % 3) == 2 ? 128 : 0;
                b[q * ST + 27] = 255;
                f[7] = 0.5f; f[8] = 0.5f;
            }
            /* Unlock : recopie vers la copie privée et vidage de la plage,
               SEULEMENT sur le chemin VAR (IndirectX 0x19308) */
            if (have_var) {
                glEnableClientState(0x851D /* GL_VERTEX_ARRAY_RANGE_APPLE */);
                bindva(vao);
                memmove(priv + off, b, NV * ST);
                flushr(NV * ST, priv + off);
                glDisableClientState(0x851D);
            } else if (novar) {
                memmove(priv + off, b, NV * ST);
            }
            /* ActivateVertexShader : la plage allumée, génériques depuis la
               copie privée (LockPrivate), programme, dessin */
            if (have_var) {
                bindva(vao);
                glEnableClientState(0x851D);
            }
            glClear(GL_COLOR_BUFFER_BIT);
            vap(0, 3, GL_FLOAT, GL_FALSE, ST, priv + off);      eva(0);
            vap(1, 3, GL_FLOAT, GL_FALSE, ST, priv + off + 12); eva(1);
            vap(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, ST, priv + off + 24); eva(2);
            vap(3, 2, GL_FLOAT, GL_FALSE, ST, priv + off + 28); eva(3);
            glEnable(ARB_VP);
            glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_SHORT, idx);
            if (k < 2)
                printf("  tour %d : erreur GL après le dessin = 0x%x\n", k, (unsigned)glGetError());
            /* le jeu réécrit la plage sans attendre (tour impair) : le rendu
               a dû lire au dessin ; les tours pairs passent par la barrière */
            if (k & 1)
                memset(priv + off, 0, NV * ST);
            else if (have_var && finobj) {
                finobj(0x8074 /* GL_VERTEX_ARRAY */, (GLint)vao);
                if (k < 2)
                    printf("  tour %d : erreur GL après glFinishObjectAPPLE = 0x%x\n", k, (unsigned)glGetError());
            }
            glFinish();
            glDisable(ARB_VP);
            if (have_var)
                glDisableClientState(0x851D);
            snprintf(what, sizeof(what), "tour %d (Lock %lu, %s) : dedans", k, off,
                     (k & 1) ? "plage réécrite après" : "glFinishObjectAPPLE");
            check(what, IX, IY, 0x800000UL >> (8 * (k % 3)));
            snprintf(what, sizeof(what), "tour %d : dehors", k);
            check(what, OX, OY, 0x0000FF);
        }
        dva(0); dva(1); dva(2); dva(3);
        if (have_var)
            bindva(0);
        printf("  erreur GL finale = 0x%x\n", (unsigned)glGetError());
        free(lockb);
        /* priv reste allouée : la plage VAR du VAO la désigne encore */
        glFinish();
    } else if (!strcmp(scene, "arbvp0cmr")) {
        /* v16 : le lot de Colin McRae EN COURSE, tel que la sonde le relève
           (docs/re/programmes-arb.md §4) : génériques 0 (pos 3f), 1 (3f),
           2 (4ub normalisé), 3 (2f), pas 36, mémoire cliente ; unités 0 et 2
           texturées (MODULATE, texels blancs), GL_COLOR_SUM allumé sans
           éclairage — format 0x3b5a côté plugin. Le programme lit les quatre
           attributs. Témoins comme arbvp0. */
        typedef void (*gp_f)(GLsizei, GLuint *);
        typedef void (*bp_f)(GLenum, GLuint);
        typedef void (*ps_f)(GLenum, GLenum, GLsizei, const GLvoid *);
        typedef void (*pe_f)(GLenum, GLuint, const GLfloat *);
        typedef void (*va_f)(GLuint, GLint, GLenum, GLboolean, GLsizei, const GLvoid *);
        typedef void (*ea_f)(GLuint);
        typedef void (*at_f)(GLenum);
        gp_f gen = (gp_f)gl_sym("glGenProgramsARB", "glGenProgramsARB");
        bp_f bind = (bp_f)gl_sym("glBindProgramARB", "glBindProgramARB");
        ps_f str = (ps_f)gl_sym("glProgramStringARB", "glProgramStringARB");
        pe_f env = (pe_f)gl_sym("glProgramEnvParameter4fvARB", "glProgramEnvParameter4fvARB");
        va_f vap = (va_f)gl_sym("glVertexAttribPointerARB", "glVertexAttribPointerARB");
        ea_f eva = (ea_f)gl_sym("glEnableVertexAttribArrayARB", "glEnableVertexAttribArrayARB");
        ea_f dva = (ea_f)gl_sym("glDisableVertexAttribArrayARB", "glDisableVertexAttribArrayARB");
        at_f act = (at_f)gl_sym("glActiveTexture", "glActiveTextureARB");
        static const char vp_text[] =
            "!!ARBvp1.0\n"
            "ATTRIB v0 = vertex.attrib[0];\n"
            "ATTRIB v1 = vertex.attrib[1];\n"
            "ATTRIB v2 = vertex.attrib[2];\n"
            "ATTRIB v3 = vertex.attrib[3];\n"
            "PARAM c[] = { program.env  [0..3] };\n"
            "OUTPUT oPos = result.position;\n"
            "OUTPUT oD0 = result.color.primary;\n"
            "OUTPUT oT0 = result.texcoord[0];\n"
            "OUTPUT oT2 = result.texcoord[2];\n"
            "TEMP t;\n"
            "DP4 oPos.x, c[0], v0;\n"
            "DP4 oPos.y, c[1], v0;\n"
            "DP4 oPos.z, c[2], v0;\n"
            "DP4 oPos.w, c[3], v0;\n"
            "MUL t, v2, v1.x;\n"          /* v1.x = 1 : la couleur passe telle quelle */
            "MOV oD0, t;\n"
            "MOV oT0, v3;\n"
            "MOV oT2, v3;\n"
            "END\n";
        static unsigned char vb[4 * 36];
        static GLushort big[2048];
        static const float xy[4][2] = { { 4, 4 }, { 60, 4 }, { 4, 60 }, { 60, 60 } };
        static const GLubyte white[4 * 4] = { 255, 255, 255, 255, 255, 255, 255, 255,
                                              255, 255, 255, 255, 255, 255, 255, 255 };
        GLfloat rows[4][4];
        GLuint prog[1], tid[2];
        int k, n;
        const int IX = 16, IY = 47, OX = 48, OY = 47;
        if (!gen || !bind || !str || !env || !vap || !eva || !dva || !act) {
            printf("FAIL entrées ARB absentes\n");
            failures++;
            return 4;
        }
        for (k = 0; k < 4; k++) {
            float *f = (float *)(vb + k * 36);
            f[0] = xy[k][0]; f[1] = xy[k][1]; f[2] = 0.0f;
            f[3] = 1.0f; f[4] = 0.0f; f[5] = 0.0f;                   /* attrib 1 : (1,0,0) */
            vb[k * 36 + 24] = 128; vb[k * 36 + 25] = 0; vb[k * 36 + 26] = 0; vb[k * 36 + 27] = 255;
            f[7] = 0.5f; f[8] = 0.5f;                                /* attrib 3 : (0.5, 0.5) */
        }
        for (k = 0; k < 2048; k++) big[k] = (GLushort)(k % 3);
        memset(rows, 0, sizeof(rows));
        rows[0][0] = 2.0f / W; rows[0][3] = -1.0f;
        rows[1][1] = 2.0f / H; rows[1][3] = -1.0f;
        rows[2][2] = -1.0f;
        rows[3][3] = 1.0f;
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, 0, H, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_LIGHTING);
        glEnable(0x8458 /* GL_COLOR_SUM */);
        glGenTextures(2, tid);
        for (k = 0; k < 2; k++) {
            act(GL_TEXTURE0 + (k ? 2 : 0));
            glBindTexture(GL_TEXTURE_2D, tid[k]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            glEnable(GL_TEXTURE_2D);
        }
        act(GL_TEXTURE0);
        glClearColor(0, 0, 1, 1);
        while (glGetError() != GL_NO_ERROR) { }
        gen(1, prog);
        bind(ARB_VP, prog[0]);
        str(ARB_VP, ARB_ASCII, (GLsizei)strlen(vp_text), vp_text);
        printf("  vp : erreur GL après ProgramString = 0x%x\n", (unsigned)glGetError());
        for (k = 0; k < 4; k++)
            env(ARB_VP, (GLuint)k, rows[k]);
        vap(0, 3, GL_FLOAT, GL_FALSE, 36, vb);
        vap(1, 3, GL_FLOAT, GL_FALSE, 36, vb + 12);
        vap(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, 36, vb + 24);
        vap(3, 2, GL_FLOAT, GL_FALSE, 36, vb + 28);
        eva(0); eva(1); eva(2); eva(3);
        glEnable(ARB_VP);
        for (n = 3; n <= 1500; n = (n == 3) ? 1500 : 9999) {
            char what[64];
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawElements(GL_TRIANGLE_STRIP, n, GL_UNSIGNED_SHORT, big);
            glFinish();
            snprintf(what, sizeof(what), "ruban de %d : dedans (128,0,0)", n);
            check(what, IX, IY, 0x800000);
            snprintf(what, sizeof(what), "ruban de %d : dehors", n);
            check(what, OX, OY, 0x0000FF);
        }
        /* (d) comme le jeu : programme coupé puis rallumé entre deux lots (le
           HUD passe en pipeline fixe), et deux programmes différents liés
           tour à tour — le descripteur et la fonction de sommet de GLEngine
           changent à chaque lot. */
        {
            GLuint prog2[1];
            gen(1, prog2);
            bind(ARB_VP, prog2[0]);
            str(ARB_VP, ARB_ASCII, (GLsizei)strlen(vp_text), vp_text);
            for (k = 0; k < 3; k++) {
                char what[64];
                glDisable(ARB_VP);
                glClear(GL_COLOR_BUFFER_BIT);
                glColor3ub(0, 255, 0);
                glBegin(GL_QUADS);
                glVertex2f(40, 40); glVertex2f(60, 40); glVertex2f(60, 60); glVertex2f(40, 60);
                glEnd();
                bind(ARB_VP, (k & 1) ? prog2[0] : prog[0]);
                glEnable(ARB_VP);
                glDrawElements(GL_TRIANGLE_STRIP, 300, GL_UNSIGNED_SHORT, big);
                glFinish();
                snprintf(what, sizeof(what), "(d) tour %d : dedans (128,0,0)", k);
                check(what, IX, IY, 0x800000);
                snprintf(what, sizeof(what), "(d) tour %d : quad fixe vert", k);
                check(what, 50, 14, 0x00FF00);
            }
        }
        /* (e) comme le jeu EN COURSE (trace gltrap, nuit du 23/09) : à chaque
           dessin, programme coupé, NOUVEAUX pointeurs d'attributs (autre
           adresse, mêmes données), glEnableVertexAttribArrayARB re-posés,
           locaux re-posés, programme rallumé, glDrawElements. Puis (f) : la
           même chose sans couper le programme. */
        {
            static unsigned char vb2[3][4 * 36];
            int pass;
            for (pass = 0; pass < 2; pass++)
            for (k = 0; k < 3; k++) {
                char what[64];
                unsigned char *b = vb2[k];
                int q;
                memcpy(b, vb, sizeof(vb2[k]));
                /* données DIFFÉRENTES par tour : couleur 128 sur le canal k —
                   un pointeur périmé montrerait la couleur du tour précédent */
                for (q = 0; q < 4; q++) {
                    b[q * 36 + 24] = k == 0 ? 128 : 0;
                    b[q * 36 + 25] = k == 1 ? 128 : 0;
                    b[q * 36 + 26] = k == 2 ? 128 : 0;
                }
                glClear(GL_COLOR_BUFFER_BIT);           /* AVANT, comme le jeu : rien entre glEnable et le dessin */
                if (pass == 0) glDisable(ARB_VP);
                glDisable(0x8458);
                vap(0, 3, GL_FLOAT, GL_FALSE, 36, b);      eva(0);
                vap(1, 3, GL_FLOAT, GL_FALSE, 36, b + 12); eva(1);
                vap(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, 36, b + 24); eva(2);
                vap(3, 2, GL_FLOAT, GL_FALSE, 36, b + 28); eva(3);
                glEnable(ARB_VP);
                glDrawElements(GL_TRIANGLE_STRIP, 300, GL_UNSIGNED_SHORT, big);
                glFinish();
                snprintf(what, sizeof(what), "(%c) tour %d, pointeurs neufs : dedans", pass ? 'f' : 'e', k);
                check(what, IX, IY, 0x800000UL >> (8 * k));
                snprintf(what, sizeof(what), "(%c) tour %d : dehors", pass ? 'f' : 'e', k);
                check(what, OX, OY, 0x0000FF);
            }
        }
        /* (j) comme IndirectX : un tampon malloc PAR DESSIN, libéré juste
           après glDrawElements (le suivant en prend un autre) — si GLEngine
           lisait les tableaux après coup, il verrait la mémoire rendue. */
        for (k = 0; k < 3; k++) {
            char what[64];
            unsigned char *b = malloc(4 * 36), *junk;
            int q;
            memcpy(b, vb, 4 * 36);
            for (q = 0; q < 4; q++) {
                b[q * 36 + 24] = k == 0 ? 128 : 0; b[q * 36 + 25] = k == 1 ? 128 : 0; b[q * 36 + 26] = k == 2 ? 128 : 0;
            }
            glDisable(ARB_VP);
            vap(0, 3, GL_FLOAT, GL_FALSE, 36, b);      eva(0);
            vap(1, 3, GL_FLOAT, GL_FALSE, 36, b + 12); eva(1);
            vap(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, 36, b + 24); eva(2);
            vap(3, 2, GL_FLOAT, GL_FALSE, 36, b + 28); eva(3);
            glEnable(ARB_VP);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawElements(GL_TRIANGLE_STRIP, 300, GL_UNSIGNED_SHORT, big);
            memset(b, 0, 4 * 36);                   /* le jeu réécrit / libère */
            free(b);
            junk = malloc(4 * 36); memset(junk, 0, 4 * 36);
            glFinish();
            snprintf(what, sizeof(what), "(j) tour %d, tampon libéré après le dessin : dedans", k);
            check(what, IX, IY, 0x800000UL >> (8 * k));
            free(junk);
        }
        /* (k) un lot SOUS PROGRAMME rendu par Apple (texture rectangle : hors
           domaine du plugin, GLEngine émule le programme), PUIS des lots sous
           programme sur l'hôte — ce que fait le jeu au chargement. */
        {
            GLuint rt2;
            glGenTextures(1, &rt2);
            act(GL_TEXTURE0);
            glBindTexture(0x84F5, rt2);
            glTexImage2D(0x84F5, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
            glTexParameteri(0x84F5, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(0x84F5, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            for (k = 0; k < 3; k++) {
                char what[64];
                unsigned char *b = malloc(4 * 36);
                int q;
                memcpy(b, vb, 4 * 36);
                for (q = 0; q < 4; q++) {
                    b[q * 36 + 24] = k == 0 ? 128 : 0; b[q * 36 + 25] = k == 1 ? 128 : 0; b[q * 36 + 26] = k == 2 ? 128 : 0;
                }
                glDisable(ARB_VP);
                vap(0, 3, GL_FLOAT, GL_FALSE, 36, b);      eva(0);
                vap(1, 3, GL_FLOAT, GL_FALSE, 36, b + 12); eva(1);
                vap(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, 36, b + 24); eva(2);
                vap(3, 2, GL_FLOAT, GL_FALSE, 36, b + 28); eva(3);
                if (k == 0) glEnable(0x84F5);           /* 1er tour : Apple émule le programme */
                glEnable(ARB_VP);
                glClear(GL_COLOR_BUFFER_BIT);
                glDrawElements(GL_TRIANGLE_STRIP, 300, GL_UNSIGNED_SHORT, big);
                if (k == 0) glDisable(0x84F5);
                glFinish();
                snprintf(what, sizeof(what), "(k) tour %d%s : dedans", k, k ? " (hôte)" : " (Apple, rectangle)");
                check(what, IX, IY, 0x800000UL >> (8 * k));
                free(b);
            }
            glDeleteTextures(1, &rt2);
        }
        /* (l) indices dans un tampon GL_ELEMENT_ARRAY_BUFFER (IndirectX : les
           index buffers Direct3D), sommets en mémoire cliente. */
        {
            typedef void (*bb_f)(GLenum, GLuint);
            typedef void (*gb_f)(GLsizei, GLuint *);
            typedef void (*bd_f)(GLenum, long, const GLvoid *, GLenum);
            bb_f bindbuf = (bb_f)gl_sym("glBindBufferARB", "glBindBuffer");
            gb_f genbuf = (gb_f)gl_sym("glGenBuffersARB", "glGenBuffers");
            bd_f bufdata = (bd_f)gl_sym("glBufferDataARB", "glBufferData");
            GLuint ib = 0;
            if (bindbuf && genbuf && bufdata) {
                genbuf(1, &ib);
                bindbuf(0x8893 /* GL_ELEMENT_ARRAY_BUFFER */, ib);
                bufdata(0x8893, (long)sizeof(big), big, 0x88E4);
                for (k = 0; k < 2; k++) {
                    char what[64];
                    glDisable(ARB_VP);
                    vap(0, 3, GL_FLOAT, GL_FALSE, 36, vb);      eva(0);
                    vap(1, 3, GL_FLOAT, GL_FALSE, 36, vb + 12); eva(1);
                    vap(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, 36, vb + 24); eva(2);
                    vap(3, 2, GL_FLOAT, GL_FALSE, 36, vb + 28); eva(3);
                    glEnable(ARB_VP);
                    glClear(GL_COLOR_BUFFER_BIT);
                    glDrawElements(GL_TRIANGLE_STRIP, 300, GL_UNSIGNED_SHORT, (const GLvoid *)0);
                    glFinish();
                    snprintf(what, sizeof(what), "(l) tour %d, indices dans un VBO : dedans", k);
                    check(what, IX, IY, 0x800000);
                    snprintf(what, sizeof(what), "(l) tour %d : dehors", k);
                    check(what, OX, OY, 0x0000FF);
                }
                bindbuf(0x8893, 0);
            }
        }
        /* (m) TROIS glDrawElements consécutifs SANS changement d'état, chacun
           sur un tampon malloc libéré (et réutilisé, zéros) aussitôt après son
           appel — si GLEngine fusionne les dessins dans un lot et ne déroule
           qu'à sa fermeture, les deux premiers triangles manquent. Triangles
           à x = 4, 24, 44 (largeur 16), couleur par tour. */
        {
            static GLushort tri3[3] = { 0, 1, 2 };
            char what[64];
            unsigned char *bufs[3];
            glDisable(ARB_VP);
            glClear(GL_COLOR_BUFFER_BIT);
            glEnable(ARB_VP);
            for (k = 0; k < 3; k++) {
                unsigned char *b = malloc(4 * 36), *junk;
                int q;
                memcpy(b, vb, 4 * 36);
                for (q = 0; q < 3; q++) {
                    float *f = (float *)(b + q * 36);
                    f[0] = 4.0f + 20.0f * k + (q == 1 ? 16.0f : 0.0f);
                    f[1] = (q == 2) ? 20.0f : 4.0f;
                    b[q * 36 + 24] = k == 0 ? 128 : 0; b[q * 36 + 25] = k == 1 ? 128 : 0; b[q * 36 + 26] = k == 2 ? 128 : 0;
                }
                vap(0, 3, GL_FLOAT, GL_FALSE, 36, b);      eva(0);
                vap(1, 3, GL_FLOAT, GL_FALSE, 36, b + 12); eva(1);
                vap(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, 36, b + 24); eva(2);
                vap(3, 2, GL_FLOAT, GL_FALSE, 36, b + 28); eva(3);
                glDrawElements(GL_TRIANGLE_STRIP, 3, GL_UNSIGNED_SHORT, tri3);
                memset(b, 0, 4 * 36);
                free(b);
                junk = malloc(4 * 36); memset(junk, 0, 4 * 36);
                bufs[k] = junk;
            }
            glFinish();
            for (k = 0; k < 3; k++) {
                snprintf(what, sizeof(what), "(m) triangle %d (tampon libéré avant le suivant)", k);
                check(what, 8 + 20 * k, 64 - 1 - 7, 0x800000UL >> (8 * k));
                free(bufs[k]);
            }
        }
        /* (g) entre deux lots sous programme, un lot HORS DOMAINE du plugin
           (texture RECTANGLE, que le protocole ne porte pas : rendu par Apple,
           verrou T&L relâché puis repris) — c'est ce que fait la course de
           Colin McRae à chaque image (« fallback tex-target »). */
        {
            GLuint rt;
            glGenTextures(1, &rt);
            for (k = 0; k < 3; k++) {
                char what[64];
                glDisable(ARB_VP);
                act(GL_TEXTURE0);
                glBindTexture(0x84F5 /* GL_TEXTURE_RECTANGLE_EXT */, rt);
                glTexImage2D(0x84F5, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
                glTexParameteri(0x84F5, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(0x84F5, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glEnable(0x84F5);
                glClear(GL_COLOR_BUFFER_BIT);
                glColor3ub(0, 255, 0);
                glBegin(GL_QUADS);
                glTexCoord2f(0.5f, 0.5f);
                glVertex2f(40, 40); glVertex2f(60, 40); glVertex2f(60, 60); glVertex2f(40, 60);
                glEnd();
                glDisable(0x84F5);
                glEnable(GL_TEXTURE_2D);
                glEnable(ARB_VP);
                glDrawElements(GL_TRIANGLE_STRIP, 300, GL_UNSIGNED_SHORT, big);
                glFinish();
                snprintf(what, sizeof(what), "(g) tour %d, après un lot rectangle : dedans", k);
                check(what, IX, IY, 0x800000);
                snprintf(what, sizeof(what), "(g) tour %d : quad rectangle vert", k);
                check(what, 50, 14, 0x00FF00);
            }
            glDeleteTextures(1, &rt);
        }
        /* (h) l'HISTORIQUE du jeu : le HUD est dessiné en pipeline fixe avec
           des tableaux CONVENTIONNELS (glVertexPointer 4f, glColorPointer 4ub,
           glTexCoordPointer 2f, pas 28, glDrawElements), puis ces tableaux
           sont désactivés (leurs pointeurs résolus restent dans GLEngine,
           gctx+0x48f8) et le lot sous programme suit. */
        {
            static unsigned char hud[4 * 28];
            static const GLushort hidx[4] = { 0, 1, 2, 3 };
            for (k = 0; k < 4; k++) {
                float *f = (float *)(hud + k * 28);
                f[0] = (k & 1) ? 60.0f : 40.0f; f[1] = (k & 2) ? 60.0f : 40.0f; f[2] = 0.0f; f[3] = 1.0f;
                hud[k * 28 + 16] = 0; hud[k * 28 + 17] = 255; hud[k * 28 + 18] = 0; hud[k * 28 + 19] = 255;
                f[5] = 0.5f; f[6] = 0.5f;
            }
            for (k = 0; k < 3; k++) {
                char what[64];
                glDisable(ARB_VP);
                dva(0); dva(1); dva(2); dva(3);
                glVertexPointer(4, GL_FLOAT, 28, hud);
                glColorPointer(4, GL_UNSIGNED_BYTE, 28, hud + 16);
                glTexCoordPointer(2, GL_FLOAT, 28, hud + 20);
                glEnableClientState(GL_VERTEX_ARRAY);
                glEnableClientState(GL_COLOR_ARRAY);
                glEnableClientState(GL_TEXTURE_COORD_ARRAY);
                glClear(GL_COLOR_BUFFER_BIT);
                glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_SHORT, hidx);
                glDisableClientState(GL_VERTEX_ARRAY);
                glDisableClientState(GL_COLOR_ARRAY);
                glDisableClientState(GL_TEXTURE_COORD_ARRAY);
                vap(0, 3, GL_FLOAT, GL_FALSE, 36, vb);      eva(0);
                vap(1, 3, GL_FLOAT, GL_FALSE, 36, vb + 12); eva(1);
                vap(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, 36, vb + 24); eva(2);
                vap(3, 2, GL_FLOAT, GL_FALSE, 36, vb + 28); eva(3);
                glEnable(ARB_VP);
                glDrawElements(GL_TRIANGLE_STRIP, 300, GL_UNSIGNED_SHORT, big);
                glFinish();
                snprintf(what, sizeof(what), "(h) tour %d, après le HUD en tableaux : dedans", k);
                check(what, IX, IY, 0x800000);
                snprintf(what, sizeof(what), "(h) tour %d : HUD vert", k);
                check(what, 50, 14, 0x00FF00);
            }
        }
        /* (i) DEUX objets VAO (GL_APPLE_vertex_array_object) : le HUD dans
           l'un (tableaux conventionnels), le lot sous programme dans l'autre
           (génériques) — ce que fait Colin McRae (V 0x30e3800 / 0x30dd400
           dans les sondes). */
        {
            typedef void (*gva_f)(GLsizei, GLuint *);
            typedef void (*bva_f)(GLuint);
            gva_f genva = (gva_f)gl_sym("glGenVertexArraysAPPLE", "glGenVertexArraysAPPLE");
            bva_f bindva = (bva_f)gl_sym("glBindVertexArrayAPPLE", "glBindVertexArrayAPPLE");
            static unsigned char hud[4 * 28];
            static const GLushort hidx[4] = { 0, 1, 2, 3 };
            GLuint va[2];
            if (genva && bindva) {
                for (k = 0; k < 4; k++) {
                    float *f = (float *)(hud + k * 28);
                    f[0] = (k & 1) ? 60.0f : 40.0f; f[1] = (k & 2) ? 60.0f : 40.0f; f[2] = 0.0f; f[3] = 1.0f;
                    hud[k * 28 + 16] = 0; hud[k * 28 + 17] = 255; hud[k * 28 + 18] = 0; hud[k * 28 + 19] = 255;
                    f[5] = 0.5f; f[6] = 0.5f;
                }
                genva(2, va);
                bindva(va[0]);                      /* VAO du HUD */
                glVertexPointer(4, GL_FLOAT, 28, hud);
                glColorPointer(4, GL_UNSIGNED_BYTE, 28, hud + 16);
                glTexCoordPointer(2, GL_FLOAT, 28, hud + 20);
                glEnableClientState(GL_VERTEX_ARRAY);
                glEnableClientState(GL_COLOR_ARRAY);
                glEnableClientState(GL_TEXTURE_COORD_ARRAY);
                bindva(va[1]);                      /* VAO de la course */
                vap(0, 3, GL_FLOAT, GL_FALSE, 36, vb);      eva(0);
                vap(1, 3, GL_FLOAT, GL_FALSE, 36, vb + 12); eva(1);
                vap(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, 36, vb + 24); eva(2);
                vap(3, 2, GL_FLOAT, GL_FALSE, 36, vb + 28); eva(3);
                for (k = 0; k < 3; k++) {
                    char what[64];
                    glDisable(ARB_VP);
                    bindva(va[0]);
                    glClear(GL_COLOR_BUFFER_BIT);
                    glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_SHORT, hidx);
                    bindva(va[1]);
                    glEnable(ARB_VP);
                    glDrawElements(GL_TRIANGLE_STRIP, 300, GL_UNSIGNED_SHORT, big);
                    glFinish();
                    snprintf(what, sizeof(what), "(i) tour %d, deux VAO : dedans", k);
                    check(what, IX, IY, 0x800000);
                    snprintf(what, sizeof(what), "(i) tour %d : HUD vert", k);
                    check(what, 50, 14, 0x00FF00);
                }
                glDisable(ARB_VP);
                bindva(0);
            } else {
                printf("  (i) GL_APPLE_vertex_array_object absent\n");
            }
        }
        glDisable(ARB_VP);
        dva(0); dva(1); dva(2); dva(3);
        for (k = 0; k < 2; k++) { act(GL_TEXTURE0 + (k ? 2 : 0)); glDisable(GL_TEXTURE_2D); }
        act(GL_TEXTURE0);
        glDisable(0x8458);
        glDeleteTextures(2, tid);
        printf("  erreur GL finale = 0x%x\n", (unsigned)glGetError());
        glFinish();
    } else if (!strcmp(scene, "arbvp0") || !strcmp(scene, "arbvp0vbo")) {
        /* arbvp0vbo : mêmes tableaux, mais dans un objet tampon (VBO) et des
           indices en mémoire cliente — Colin McRae dessine par des tampons
           de sommets (DrawIndexedPrimitiveVB). */
        int use_vbo = !strcmp(scene, "arbvp0vbo");
        typedef void (*bb_f)(GLenum, GLuint);
        typedef void (*gb_f)(GLsizei, GLuint *);
        typedef void (*bd_f)(GLenum, long, const GLvoid *, GLenum);
        bb_f bindbuf = (bb_f)gl_sym("glBindBufferARB", "glBindBuffer");
        gb_f genbuf = (gb_f)gl_sym("glGenBuffersARB", "glGenBuffers");
        bd_f bufdata = (bd_f)gl_sym("glBufferDataARB", "glBufferData");
        GLuint vbo = 0;
        /* v16, le cas Colin McRae : position par l'attribut GÉNÉRIQUE 0 (aucun
           glVertexPointer), couleur par l'attribut 1 en 4 octets NORMALISÉS,
           coordonnée de texture par l'attribut 2 (2 flottants), pas de 24
           octets, glDrawElements(GL_TRIANGLE_STRIP, GL_UNSIGNED_SHORT). Le
           programme lit vertex.attrib[0..2] et program.env[0..3] (MVP). Sous
           Apple : référence. Témoins comme arbvp : dedans (16,47) rouge à
           demi (couleur 128,0,0), dehors (48,47) fond bleu. */
        typedef void (*gp_f)(GLsizei, GLuint *);
        typedef void (*bp_f)(GLenum, GLuint);
        typedef void (*ps_f)(GLenum, GLenum, GLsizei, const GLvoid *);
        typedef void (*pe_f)(GLenum, GLuint, const GLfloat *);
        typedef void (*va_f)(GLuint, GLint, GLenum, GLboolean, GLsizei, const GLvoid *);
        typedef void (*ea_f)(GLuint);
        gp_f gen = (gp_f)gl_sym("glGenProgramsARB", "glGenProgramsARB");
        bp_f bind = (bp_f)gl_sym("glBindProgramARB", "glBindProgramARB");
        ps_f str = (ps_f)gl_sym("glProgramStringARB", "glProgramStringARB");
        pe_f env = (pe_f)gl_sym("glProgramEnvParameter4fvARB", "glProgramEnvParameter4fvARB");
        va_f vap = (va_f)gl_sym("glVertexAttribPointerARB", "glVertexAttribPointerARB");
        ea_f eva = (ea_f)gl_sym("glEnableVertexAttribArrayARB", "glEnableVertexAttribArrayARB");
        ea_f dva = (ea_f)gl_sym("glDisableVertexAttribArrayARB", "glDisableVertexAttribArrayARB");
        static const char vp_text[] =
            "!!ARBvp1.0\n"
            "ATTRIB v0 = vertex.attrib[0];\n"
            "ATTRIB v1 = vertex.attrib[1];\n"
            "ATTRIB v2 = vertex.attrib[2];\n"
            "PARAM c[] = { program.env  [0..3] };\n"
            "OUTPUT oPos = result.position;\n"
            "OUTPUT oD0 = result.color.primary;\n"
            "OUTPUT oT0 = result.texcoord[0];\n"
            "DP4 oPos.x, c[0], v0;\n"
            "DP4 oPos.y, c[1], v0;\n"
            "DP4 oPos.z, c[2], v0;\n"
            "DP4 oPos.w, c[3], v0;\n"
            "MOV oD0, v1;\n"
            "MOV oT0, v2;\n"
            "END\n";
        /* sommet : x y z (3f) | r g b a (4ub) | s t (2f) = 24 octets */
        static unsigned char vb[4 * 24];
        static const GLushort idx[4] = { 0, 1, 2, 3 };
        static const float xy[4][2] = { { 4, 4 }, { 60, 4 }, { 4, 60 }, { 60, 60 } };
        GLfloat rows[4][4];
        GLuint prog[1];
        int k;
        const int IX = 16, IY = 47, OX = 48, OY = 47;
        if (!gen || !bind || !str || !env || !vap || !eva || !dva) {
            printf("FAIL entrées ARB_vertex_program absentes\n");
            failures++;
            return 4;
        }
        for (k = 0; k < 4; k++) {
            float *f = (float *)(vb + k * 24);
            f[0] = xy[k][0]; f[1] = xy[k][1]; f[2] = 0.0f;
            vb[k * 24 + 12] = 128; vb[k * 24 + 13] = 0; vb[k * 24 + 14] = 0; vb[k * 24 + 15] = 255;
            f[4] = 0.5f; f[5] = 0.5f;
        }
        memset(rows, 0, sizeof(rows));
        rows[0][0] = 2.0f / W; rows[0][3] = -1.0f;
        rows[1][1] = 2.0f / H; rows[1][3] = -1.0f;
        rows[2][2] = -1.0f;
        rows[3][3] = 1.0f;
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, 0, H, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glDisable(GL_DEPTH_TEST);
        glClearColor(0, 0, 1, 1);
        while (glGetError() != GL_NO_ERROR) { }
        gen(1, prog);
        bind(ARB_VP, prog[0]);
        /* GLTEST_VP=<fichier> : le texte d'un VRAI programme du jeu (Colin
           McRae, PreLit_fog : MVP dans c[2..5], couleur = v1, texcoord = v2 ×
           program.local[0]) à la place du nôtre. */
        if (getenv("GLTEST_VP")) {
            static char ft[16384];
            FILE *pf = fopen(getenv("GLTEST_VP"), "rb");
            size_t fl = pf ? fread(ft, 1, sizeof(ft) - 1, pf) : 0;
            typedef void (*pl_f)(GLenum, GLuint, GLfloat, GLfloat, GLfloat, GLfloat);
            pl_f loc4 = (pl_f)gl_sym("glProgramLocalParameter4fARB", "glProgramLocalParameter4fARB");
            if (pf) fclose(pf);
            ft[fl] = 0;
            printf("  programme lu dans %s : %lu octets\n", getenv("GLTEST_VP"), (unsigned long)fl);
            str(ARB_VP, ARB_ASCII, (GLsizei)fl, ft);
            printf("  vp : erreur GL après ProgramString = 0x%x\n", (unsigned)glGetError());
            for (k = 0; k < 4; k++)
                env(ARB_VP, (GLuint)(2 + k), rows[k]);
            if (loc4) loc4(ARB_VP, 0, 1.0f, 1.0f, 0.0f, 0.0f);
        } else {
            str(ARB_VP, ARB_ASCII, (GLsizei)strlen(vp_text), vp_text);
            printf("  vp : erreur GL après ProgramString = 0x%x\n", (unsigned)glGetError());
            for (k = 0; k < 4; k++)
                env(ARB_VP, (GLuint)k, rows[k]);
        }
        if (use_vbo && genbuf && bindbuf && bufdata) {
            genbuf(1, &vbo);
            bindbuf(0x8892 /* GL_ARRAY_BUFFER */, vbo);
            bufdata(0x8892, (long)sizeof(vb), vb, 0x88E4 /* GL_STATIC_DRAW */);
            vap(0, 3, GL_FLOAT, GL_FALSE, 24, (const GLvoid *)0);
            vap(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 24, (const GLvoid *)12);
            vap(2, 2, GL_FLOAT, GL_FALSE, 24, (const GLvoid *)16);
            printf("  tableaux dans le VBO %u\n", (unsigned)vbo);
        } else {
            vap(0, 3, GL_FLOAT, GL_FALSE, 24, vb);
            vap(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 24, vb + 12);
            vap(2, 2, GL_FLOAT, GL_FALSE, 24, vb + 16);
        }
        eva(0); eva(1); eva(2);
        glEnable(ARB_VP);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawElements(GL_TRIANGLE_STRIP, 3, GL_UNSIGNED_SHORT, idx);
        glFinish();
        check("(a) attrib 0 = position, attrib 1 = 4ub normalisé (128,0,0)", IX, IY, 0x800000);
        check("(a) dehors : fond", OX, OY, 0x0000FF);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_SHORT, idx);
        glFinish();
        check("(b) ruban de 4 : le 2e triangle couvre (48,47)", OX, OY, 0x800000);
        /* (c) GRANDS lots : Colin McRae en course déroule 600 à 2000 sommets
           par glDrawElements, et c'est là que les génériques manquent. Les
           indices reprennent en boucle les 3 sommets du triangle (les
           triangles d'un ruban 0,1,2,0,1,2… sont tous le même, ou
           dégénérés) : l'image doit rester celle de (a). */
        if (!use_vbo) {
            static GLushort big[2048];
            int n;
            for (k = 0; k < 2048; k++) big[k] = (GLushort)(k % 3);
            for (n = 300; n <= 1500; n += 1200) {
                char what[64];
                glClear(GL_COLOR_BUFFER_BIT);
                glDrawElements(GL_TRIANGLE_STRIP, n, GL_UNSIGNED_SHORT, big);
                glFinish();
                snprintf(what, sizeof(what), "(c) ruban de %d : dedans", n);
                check(what, IX, IY, 0x800000);
                snprintf(what, sizeof(what), "(c) ruban de %d : dehors", n);
                check(what, OX, OY, 0x0000FF);
            }
        }
        glDisable(ARB_VP);
        dva(0); dva(1); dva(2);
        if (vbo && bindbuf)
            bindbuf(0x8892, 0);
        printf("  erreur GL finale = 0x%x\n", (unsigned)glGetError());
        glFinish();
    } else if (!strcmp(scene, "blendc")) {
        /* Mélange à couleur constante et équations minimum/maximum (v8).
           Six bandes verticales sur un fond connu ; les couleurs sont choisies
           exactes en 8 bits pour que les témoins des bandes MIN et MAX (où
           aucun arrondi n'intervient) soient comparables au bit près. */
        typedef void (*bc_f)(GLfloat, GLfloat, GLfloat, GLfloat);
        typedef void (*be_f)(GLenum);
        bc_f blend_color = (bc_f)gl_sym("glBlendColor", "glBlendColorEXT");
        be_f blend_eq = (be_f)gl_sym("glBlendEquation", "glBlendEquationEXT");
        static const struct { GLenum src, dst, eq; } bands[6] = {
            { 0x8001 /* CONSTANT_COLOR */,       GL_ZERO, 0x8006 },
            { 0x8002 /* 1-CONSTANT_COLOR */,     GL_ZERO, 0x8006 },
            { 0x8003 /* CONSTANT_ALPHA */,       GL_ZERO, 0x8006 },
            { 0x8004 /* 1-CONSTANT_ALPHA */,     GL_ZERO, 0x8006 },
            { GL_ZERO, GL_ZERO, 0x8007 /* GL_MIN */ },
            { GL_ZERO, GL_ZERO, 0x8008 /* GL_MAX */ },
        };
        int i;
        float bw = W / 6.0f;
        printf("glBlendColor=%p glBlendEquation=%p\n", (void *)blend_color, (void *)blend_eq);
        glClearColor(64 / 255.0f, 128 / 255.0f, 192 / 255.0f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        if (blend_color) blend_color(0.5f, 0.25f, 0.75f, 0.5f);
        for (i = 0; i < 6; i++) {
            glBlendFunc(bands[i].src, bands[i].dst);
            if (blend_eq) blend_eq(bands[i].eq);
            glColor3ub(192, 64, 128);
            glBegin(GL_QUADS);
            glVertex2f(i * bw, 8); glVertex2f((i + 1) * bw, 8);
            glVertex2f((i + 1) * bw, (float)H - 8); glVertex2f(i * bw, (float)H - 8);
            glEnd();
        }
        if (blend_eq) blend_eq(0x8006);
        glDisable(GL_BLEND);
        glFinish();
        {
            int x4 = (int)(4.5f * bw), x5 = (int)(5.5f * bw);
            /* min / max, canal par canal, entre (192,64,128) et (64,128,192) :
               les facteurs sont IGNORÉS, c'est la lettre de la spécification. */
            check("GL_MIN", x4, H / 2, 0x404080);
            check("GL_MAX", x5, H / 2, 0xC080C0);
            check("fond intact (haut)", W / 2, 2, 0x4080C0);
        }
    } else if (!strcmp(scene, "logicop")) {
        /* Opérations logiques (v8). Six carrés, une opération chacun, sur un
           fond dont chaque octet est connu : la sortie est exacte au bit près,
           il n'y a aucun arrondi dans cette fonction. */
        static const struct { GLenum op; const char *n; } ops[6] = {
            { GL_XOR, "XOR" }, { GL_INVERT, "INVERT" }, { GL_AND, "AND" },
            { GL_OR, "OR" }, { GL_COPY_INVERTED, "COPY_INVERTED" }, { GL_NAND, "NAND" },
        };
        static const unsigned char S[3] = { 0xF0, 0x3C, 0xA5 };
        static const unsigned char D[3] = { 0x5A, 0xFF, 0x0F };
        int i;
        float bw = W / 6.0f;
        glClearColor(D[0] / 255.0f, D[1] / 255.0f, D[2] / 255.0f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_COLOR_LOGIC_OP);
        for (i = 0; i < 6; i++) {
            glLogicOp(ops[i].op);
            glColor3ub(S[0], S[1], S[2]);
            glBegin(GL_QUADS);
            glVertex2f(i * bw, 8); glVertex2f((i + 1) * bw, 8);
            glVertex2f((i + 1) * bw, (float)H - 8); glVertex2f(i * bw, (float)H - 8);
            glEnd();
        }
        glDisable(GL_COLOR_LOGIC_OP);
        glFinish();
        {
            int k;
            unsigned long want[6];
            for (k = 0; k < 6; k++) {
                unsigned long r, g2, b;
                switch (ops[k].op) {
                case GL_XOR:  r = S[0] ^ D[0]; g2 = S[1] ^ D[1]; b = S[2] ^ D[2]; break;
                case GL_INVERT: r = ~D[0]; g2 = ~D[1]; b = ~D[2]; break;
                case GL_AND:  r = S[0] & D[0]; g2 = S[1] & D[1]; b = S[2] & D[2]; break;
                case GL_OR:   r = S[0] | D[0]; g2 = S[1] | D[1]; b = S[2] | D[2]; break;
                case GL_COPY_INVERTED: r = ~S[0]; g2 = ~S[1]; b = ~S[2]; break;
                default:      r = ~(S[0] & D[0]); g2 = ~(S[1] & D[1]); b = ~(S[2] & D[2]); break;
                }
                want[k] = ((r & 0xFF) << 16) | ((g2 & 0xFF) << 8) | (b & 0xFF);
                check(ops[k].n, (int)((k + 0.5f) * bw), H / 2, want[k]);
            }
            check("fond intact (haut)", W / 2, 2, 0x5AFF0F);
        }
    } else if (!strcmp(scene, "polymode")) {
        /* Modes de polygone (v8). Un quadrilatère et un triangle en fil de fer,
           puis en points, puis les deux faces en modes différents. Le point à
           regarder est la DIAGONALE du quadrilatère : elle ne doit pas être
           tracée (c'est le contour, pas la décomposition en triangles). */
        /* 64/255 et non 0.25 : 0.25·255 = 63,75, que le rendu d'Apple arrondit
           à 63 et l'hôte à 64 — un écart de 1/255 qui n'apprend rien. */
        glClearColor(0, 0, 64 / 255.0f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glColor3ub(255, 255, 0);
        glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        /* Coordonnées en .5, c'est-à-dire au CENTRE des pixels. Une arête posée
           sur un y ENTIER tombe exactement sur la frontière entre deux lignes,
           et deux rasteriseurs conformes ont le droit d'en choisir chacun une —
           c'est ce qui sépare l'hôte du rendu d'Apple dans la scène « mixte ».
           Ici on sort du cas ambigu, et les deux images doivent coïncider. */
        glBegin(GL_QUADS);
        glVertex2f(8.5f, 8.5f); glVertex2f((float)W / 2 - 8.5f, 8.5f);
        glVertex2f((float)W / 2 - 8.5f, (float)H / 2 - 8.5f);
        glVertex2f(8.5f, (float)H / 2 - 8.5f);
        glEnd();
        glColor3ub(0, 255, 255);
        glBegin(GL_TRIANGLES);
        glVertex2f((float)W / 2 + 8.5f, 8.5f); glVertex2f((float)W - 8.5f, 8.5f);
        glVertex2f((float)W / 2 + 8.5f, (float)H / 2 - 8.5f);
        glEnd();
        /* points : taille 1, pour que la comparaison avec le rendu d'Apple ne
           dépende pas de la façon dont chacun centre un gros point. */
        glPolygonMode(GL_FRONT_AND_BACK, GL_POINT);
        glColor3ub(255, 0, 255);
        glBegin(GL_POLYGON);
        glVertex2f(8.5f, (float)H / 2 + 8.5f);
        glVertex2f((float)W / 2 - 8.5f, (float)H / 2 + 8.5f);
        glVertex2f((float)W / 2 - 8.5f, (float)H - 8.5f);
        glVertex2f(8.5f, (float)H - 8.5f);
        glEnd();
        /* une face pleine, l'autre en fil de fer : le quadrilatère est arrière */
        glPolygonMode(GL_FRONT, GL_FILL);
        glPolygonMode(GL_BACK, GL_LINE);
        glColor3ub(0, 255, 0);
        glBegin(GL_QUADS);                  /* sens horaire = face arrière en CCW */
        glVertex2f((float)W / 2 + 8.5f, (float)H / 2 + 8.5f);
        glVertex2f((float)W / 2 + 8.5f, (float)H - 8.5f);
        glVertex2f((float)W - 8.5f, (float)H - 8.5f);
        glVertex2f((float)W - 8.5f, (float)H / 2 + 8.5f);
        glEnd();
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        glFinish();
        {
            int cx = W / 4, cy = H / 4;
            /* (cx,cy) est EXACTEMENT sur la diagonale de la décomposition du
               quadrilatère en deux triangles : c'est le témoin de l'écart que
               la v8 supprime sur le chemin brut. */
            check("diagonale NON tracee", cx, cy, 0x000040);
            check("diagonale NON tracee (2)", cx + 1, cy + 1, 0x000040);
            check("interieur du quad, hors diagonale", cx + 8, cy - 8, 0x000040);
        }
    } else if (!strcmp(scene, "stipple")) {
        /* Pointillés (v8). À gauche : un motif de polygone en bandes
           HORIZONTALES de 16 lignes — il dit le sens vertical (c'est la couture
           entre la ligne yw=0 de glPolygonStipple, en bas, et la ligne 0 des
           surfaces du protocole, en haut). À droite : un motif en colonnes de
           8 — il dit le sens horizontal (bit de poids fort = x = 0). En bas :
           des segments pointillés. */
        GLubyte rows[128], cols[128];
        int i, r;
        for (r = 0; r < 32; r++)
            for (i = 0; i < 4; i++) {
                rows[r * 4 + i] = (r < 16) ? 0xFF : 0x00;
                cols[r * 4 + i] = 0xF0;      /* 8 pixels allumés, 8 éteints */
            }
        glClearColor(0, 0, 64 / 255.0f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_POLYGON_STIPPLE);
        glPolygonStipple(rows);
        glColor3ub(255, 128, 0);
        glBegin(GL_QUADS);
        glVertex2f(0, 0); glVertex2f((float)W / 2, 0);
        glVertex2f((float)W / 2, (float)H * 3 / 4); glVertex2f(0, (float)H * 3 / 4);
        glEnd();
        glPolygonStipple(cols);
        glColor3ub(0, 255, 128);
        glBegin(GL_QUADS);
        glVertex2f((float)W / 2, 0); glVertex2f((float)W, 0);
        glVertex2f((float)W, (float)H * 3 / 4); glVertex2f((float)W / 2, (float)H * 3 / 4);
        glEnd();
        glDisable(GL_POLYGON_STIPPLE);
        /* pointillé de ligne : segments indépendants puis un ruban */
        glEnable(GL_LINE_STIPPLE);
        glLineStipple(2, 0x00FF);
        glColor3ub(255, 255, 255);
        glBegin(GL_LINES);
        glVertex2f(4, (float)H - 12); glVertex2f((float)W - 4, (float)H - 12);
        glEnd();
        glLineStipple(1, 0x0F0F);
        glBegin(GL_LINE_STRIP);
        glVertex2f(4, (float)H - 5); glVertex2f((float)W / 2, (float)H - 5);
        glVertex2f((float)W - 4, (float)H - 5);
        glEnd();
        glDisable(GL_LINE_STIPPLE);
        glFinish();
        /* T19 : la scène était un relevé pour l'œil. Ce qu'on peut exiger
           sans dépendre du sens de balayage : dans le quadrilatère de
           gauche, la colonne alterne (motif en LIGNES) et la ligne, non ;
           à droite, c'est l'inverse (motif en COLONNES). Un pointillé
           ignoré remplit tout, un flux perdu ne remplit rien : les deux
           donnent zéro alternance. Le fond est relu plutôt que supposé
           (drawable 16 bits). */
        {
            unsigned long bg = px(1, H - 1);
            int qh = H * 3 / 4 - 4, n;
            n = seg_count_ne(W / 4, 2, 0, 1, qh, bg);
            check_cond("stipple gauche : la colonne alterne (motif en lignes)",
                       n > 0 && n < qh);
            n = seg_count_ne(2, H / 4, 1, 0, W / 2 - 6, bg);
            check_cond("stipple gauche : la ligne est pleine ou vide, pas rayée",
                       n == 0 || n == W / 2 - 6);
            n = seg_count_ne(W / 2 + 4, H / 4, 1, 0, W / 2 - 8, bg);
            check_cond("stipple droite : la ligne alterne (motif en colonnes)",
                       n > 0 && n < W / 2 - 8);
            {   /* bande de quelques lignes : la position exacte du segment
                   dépend de l'arrondi du rastériseur, pas son existence */
                int yy, hit = 0;
                for (yy = H - 14; yy <= H - 10; yy++)
                    hit += seg_count_ne(4, yy, 1, 0, W - 8, bg);
                check_cond("stipple : les segments pointillés du bas ont marqué",
                           hit > 0);
            }
        }
    } else if (!strcmp(scene, "occl")) {
        /* Requêtes d'occlusion (v8 / OpenGL 1.5). Le compte est vérifié EXACT :
           un rectangle dont l'aire est connue, puis le même coupé de moitié par
           les ciseaux, puis le même entièrement caché par la profondeur. Le
           rendu d'Apple seul n'écrit rien dans la variable de sortie (bouchon
           gldGetQueryInfo) : la scène accepte donc aussi « 0 partout », ce qui
           est précisément la preuve que le repli logiciel NE TIENT PAS cette
           fonction. */
        typedef void (*gen_f)(GLsizei, GLuint *);
        typedef void (*bq_f)(GLenum, GLuint);
        typedef void (*eq_f)(GLenum);
        typedef void (*gq_f)(GLuint, GLenum, GLuint *);
        gen_f gen = (gen_f)gl_sym("glGenQueries", "glGenQueriesARB");
        bq_f beg = (bq_f)gl_sym("glBeginQuery", "glBeginQueryARB");
        eq_f end = (eq_f)gl_sym("glEndQuery", "glEndQueryARB");
        gq_f getq = (gq_f)gl_sym("glGetQueryObjectuiv", "glGetQueryObjectuivARB");
        gen_f del = (gen_f)gl_sym("glDeleteQueries", "glDeleteQueriesARB");
        GLuint q = 0, got[3], avail[3];
        unsigned long want[3];
        int i, quarter = W / 4, half = H / 2;
        const char *names[3] = { "visible en entier", "coupe par les ciseaux",
                                 "cache par la profondeur" };
        want[0] = (unsigned long)(2 * quarter) * half;
        want[1] = want[0] / 2;
        want[2] = 0;
        for (i = 0; i < 3; i++) { got[i] = 0; avail[i] = 0; }
        glClearColor(0, 0, 64 / 255.0f, 1);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        if (!gen || !beg || !end || !getq) {
            printf("occl : points d'entree absents\n");
        } else {
            /* un mur opaque à mi-profondeur, sur toute l'image */
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_LESS);
            glColor3ub(32, 32, 32);
            glBegin(GL_QUADS);
            glVertex3f(0, 0, 0); glVertex3f((float)W, 0, 0);
            glVertex3f((float)W, (float)H, 0); glVertex3f(0, (float)H, 0);
            glEnd();
            glDisable(GL_DEPTH_TEST);
            for (i = 0; i < 3; i++) {
                /* glOrtho(0,W,H,0,−1,1) NIE z : un z positif donne une
                   profondeur plus PETITE, donc plus près de l'observateur. Le
                   troisième cas doit donc passer DERRIÈRE le mur (z < 0). */
                float z = (i == 2) ? -0.5f : 0.5f;
                gen(1, &q);
                if (i == 1) { glEnable(GL_SCISSOR_TEST); glScissor(quarter, half, quarter, half); }
                if (i == 2) { glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); }
                beg(0x8914 /* GL_SAMPLES_PASSED */, q);
                glColor3ub(255, 200, 0);
                glBegin(GL_QUADS);
                glVertex3f((float)quarter, 0, z);
                glVertex3f((float)(3 * quarter), 0, z);
                glVertex3f((float)(3 * quarter), (float)half, z);
                glVertex3f((float)quarter, (float)half, z);
                glEnd();
                end(0x8914);
                getq(q, 0x8867 /* GL_QUERY_RESULT_AVAILABLE */, &avail[i]);
                getq(q, 0x8866 /* GL_QUERY_RESULT */, &got[i]);
                if (i == 1) glDisable(GL_SCISSOR_TEST);
                if (i == 2) glDisable(GL_DEPTH_TEST);
                if (del) del(1, &q);
                printf("occl %-26s : %u echantillons (attendu %lu), disponible %u\n",
                       names[i], got[i], want[i], avail[i]);
            }
            if (got[0] == 0 && got[1] == 0) {
                printf("occl : aucune requete tenue (rendu d'Apple seul) — attendu\n");
            } else {
                for (i = 0; i < 3; i++) {
                    int ok = (got[i] == want[i]);
                    printf("  %s requete %-26s = %u\n", ok ? "ok  " : "FAIL", names[i], got[i]);
                    if (!ok) failures++;
                }
            }
        }
        glFinish();
    } else if (!strcmp(scene, "v8probe")) {
        /* Sonde des états du pipeline fixe que la v8 ajoute (mélange constant,
           minimum/maximum, opération logique, pointillés, modes de polygone) :
           un réglage GL par glClear, le traceur vide l'état de GLEngine à
           chaque effacement (POMPPC_GLTRACE_STATE=1) et on diffe les vidages
           avec tools/re/diffstate.py. Même méthode que « stencilprobe ». */
        typedef void (*bc_f)(GLfloat, GLfloat, GLfloat, GLfloat);
        typedef void (*be_f)(GLenum);
        bc_f blend_color = (bc_f)gl_sym("glBlendColor", "glBlendColorEXT");
        be_f blend_eq = (be_f)gl_sym("glBlendEquation", "glBlendEquationEXT");
        GLubyte stipA[128], stipB[128];
        int i;
        for (i = 0; i < 128; i++) {
            /* Octets tous distincts : le diff nomme alors l'octet du motif,
               pas seulement « quelque chose a bougé ». */
            stipA[i] = (GLubyte)(0x40 + i);
            stipB[i] = (GLubyte)(0xBF - i);
        }
        glClearColor(0, 0, 0, 1);
        pstep("1 reference");
        if (blend_color) blend_color(0.125f, 0.25f, 0.375f, 0.5f);
        pstep("2 glBlendColor(.125 .25 .375 .5)");
        if (blend_color) blend_color(0.75f, 0.875f, 0.0625f, 0.25f);
        pstep("3 glBlendColor(.75 .875 .0625 .25)");
        glBlendFunc(0x8001 /* GL_CONSTANT_COLOR */, 0x8004 /* GL_ONE_MINUS_CONSTANT_ALPHA */);
        pstep("4 glBlendFunc(CONSTANT_COLOR, ONE_MINUS_CONSTANT_ALPHA)");
        if (blend_eq) blend_eq(0x8007 /* GL_MIN */);
        pstep("5 glBlendEquation(GL_MIN)");
        if (blend_eq) blend_eq(0x8008 /* GL_MAX */);
        pstep("6 glBlendEquation(GL_MAX)");
        glLogicOp(GL_XOR);
        pstep("7 glLogicOp(GL_XOR)");
        glLogicOp(GL_NAND);
        pstep("8 glLogicOp(GL_NAND)");
        glEnable(GL_COLOR_LOGIC_OP);
        pstep("9 glEnable(GL_COLOR_LOGIC_OP)");
        glLineStipple(3, 0xA5A5);
        pstep("10 glLineStipple(3, 0xA5A5)");
        glLineStipple(97, 0x1234);
        pstep("11 glLineStipple(97, 0x1234)");
        glEnable(GL_LINE_STIPPLE);
        pstep("12 glEnable(GL_LINE_STIPPLE)");
        glPolygonStipple(stipA);
        pstep("13 glPolygonStipple(0x40..0xBF)");
        glPolygonStipple(stipB);
        pstep("14 glPolygonStipple(0xBF..0x40)");
        glEnable(GL_POLYGON_STIPPLE);
        pstep("15 glEnable(GL_POLYGON_STIPPLE)");
        glPolygonMode(GL_FRONT, GL_LINE);
        pstep("16 glPolygonMode(FRONT, LINE)");
        glPolygonMode(GL_BACK, GL_POINT);
        pstep("17 glPolygonMode(BACK, POINT)");
        glEnable(GL_POLYGON_OFFSET_LINE);
        pstep("18 glEnable(GL_POLYGON_OFFSET_LINE)");
        glEnable(GL_POLYGON_OFFSET_POINT);
        pstep("19 glEnable(GL_POLYGON_OFFSET_POINT)");
        glPolygonOffset(2.5f, 3.25f);
        pstep("20 glPolygonOffset(2.5, 3.25)");
        glFinish();
        /* Relecture par glGet : elle dit ce que GLEngine croit avoir retenu,
           et sert de contrôle croisé des offsets relevés par le diff. */
        {
            GLfloat bc[4] = { -1, -1, -1, -1 };
            GLint li[4] = { 0, 0, 0, 0 };
            glGetFloatv(0x8005 /* GL_BLEND_COLOR */, bc);
            printf("GL_BLEND_COLOR = %g %g %g %g\n", bc[0], bc[1], bc[2], bc[3]);
            glGetIntegerv(GL_LOGIC_OP_MODE, li);
            printf("GL_LOGIC_OP_MODE = 0x%x\n", (unsigned)li[0]);
            glGetIntegerv(GL_LINE_STIPPLE_REPEAT, li);
            printf("GL_LINE_STIPPLE_REPEAT = %d\n", (int)li[0]);
            glGetIntegerv(GL_LINE_STIPPLE_PATTERN, li);
            printf("GL_LINE_STIPPLE_PATTERN = 0x%x\n", (unsigned)li[0]);
            glGetIntegerv(GL_POLYGON_MODE, li);
            printf("GL_POLYGON_MODE = 0x%x 0x%x\n", (unsigned)li[0], (unsigned)li[1]);
            printf("glGetError = 0x%x\n", (unsigned)glGetError());
        }
    } else if (!strcmp(scene, "qprobe")) {
        /* Requêtes d'occlusion : les points d'entrée existent-ils dans
           libGL/GLEngine, et que se passe-t-il si on les appelle alors que
           GL_ARB_occlusion_query n'est PAS annoncée ? (Le tableau de bits du
           bloc de configuration, docs/re/capacites-glengine.md §3.2, ne porte
           pas le bit 17 chez le GLDriver d'Apple.) */
        typedef void (*gen_f)(GLsizei, GLuint *);
        typedef void (*bq_f)(GLenum, GLuint);
        typedef void (*eq_f)(GLenum);
        typedef void (*gq_f)(GLuint, GLenum, GLuint *);
        typedef GLboolean (*isq_f)(GLuint);
        gen_f gen = (gen_f)gl_sym("glGenQueries", "glGenQueriesARB");
        bq_f beg = (bq_f)gl_sym("glBeginQuery", "glBeginQueryARB");
        eq_f end = (eq_f)gl_sym("glEndQuery", "glEndQueryARB");
        gq_f getq = (gq_f)gl_sym("glGetQueryObjectuiv", "glGetQueryObjectuivARB");
        isq_f isq = (isq_f)gl_sym("glIsQuery", "glIsQueryARB");
        gen_f del = (gen_f)gl_sym("glDeleteQueries", "glDeleteQueriesARB");
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        GLuint q = 0, avail = 0, n = 0;
        printf("glGenQueries=%p glBeginQuery=%p glEndQuery=%p glGetQueryObjectuiv=%p "
               "glIsQuery=%p glDeleteQueries=%p\n",
               (void *)gen, (void *)beg, (void *)end, (void *)getq, (void *)isq, (void *)del);
        printf("ARB_occlusion_query annoncee : %s\n",
               (ext && strstr(ext, "GL_ARB_occlusion_query")) ? "oui" : "non");
        if (!gen || !beg || !end || !getq) {
            printf("qprobe : points d'entree absents, rien a tester\n");
        } else {
            gen(1, &q);
            printf("glGenQueries -> %u (err 0x%x)\n", q, (unsigned)glGetError());
            printf("glIsQuery(%u) = %d\n", q, isq ? (int)isq(q) : -1);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            beg(0x8914 /* GL_SAMPLES_PASSED */, q);
            printf("glBeginQuery -> err 0x%x\n", (unsigned)glGetError());
            glColor3f(1, 1, 1);
            glBegin(GL_TRIANGLES);
            glVertex2f(0, 0); glVertex2f((float)W, 0); glVertex2f(0, (float)H);
            glEnd();
            end(0x8914);
            printf("glEndQuery -> err 0x%x\n", (unsigned)glGetError());
            getq(q, 0x8867 /* GL_QUERY_RESULT_AVAILABLE */, &avail);
            printf("disponible = %u (err 0x%x)\n", avail, (unsigned)glGetError());
            getq(q, 0x8866 /* GL_QUERY_RESULT */, &n);
            printf("echantillons = %u (err 0x%x) ; attendu ~%d (moitie de %dx%d)\n",
                   n, (unsigned)glGetError(), W * H / 2, W, H);
            if (del) del(1, &q);
            printf("glDeleteQueries -> err 0x%x\n", (unsigned)glGetError());
        }
        glFinish();
    } else if (!strcmp(scene, "caps")) {
        /* Ce que l'application VOIT : version, extensions, limites. C'est la
           preuve de la tâche 4.1 — et la liste se relit telle quelle. */
        static const struct { GLenum e; const char *n; int nv; } gi[] = {
            { 0x0D33, "GL_MAX_TEXTURE_SIZE", 1 },
            { 0x84E2, "GL_MAX_TEXTURE_UNITS", 1 },
            { 0x8872, "GL_MAX_TEXTURE_IMAGE_UNITS", 1 },
            { 0x8871, "GL_MAX_TEXTURE_COORDS", 1 },
            { 0x8073, "GL_MAX_3D_TEXTURE_SIZE", 1 },
            { 0x851C, "GL_MAX_CUBE_MAP_TEXTURE_SIZE", 1 },
            { 0x84F8, "GL_MAX_RECTANGLE_TEXTURE_SIZE", 1 },
            { 0x0D31, "GL_MAX_LIGHTS", 1 },
            { 0x0D32, "GL_MAX_CLIP_PLANES", 1 },
            { 0x80E8, "GL_MAX_ELEMENTS_VERTICES", 1 },
            { 0x80E9, "GL_MAX_ELEMENTS_INDICES", 1 },
            { 0x0D50, "GL_SUBPIXEL_BITS", 1 },
            { 0x0D56, "GL_DEPTH_BITS", 1 },
            { 0x0D57, "GL_STENCIL_BITS", 1 },
            { 0x80A8, "GL_SAMPLE_BUFFERS", 1 },
            { 0x80A9, "GL_SAMPLES", 1 },
            { 0x0B12, "GL_POINT_SIZE_RANGE", 2 },
            { 0x846D, "GL_ALIASED_POINT_SIZE_RANGE", 2 },
            { 0x0B22, "GL_LINE_WIDTH_RANGE", 2 },
            { 0x846E, "GL_ALIASED_LINE_WIDTH_RANGE", 2 },
            { 0x84FF, "GL_MAX_TEXTURE_MAX_ANISOTROPY", 1 },
            { 0x84FD, "GL_MAX_TEXTURE_LOD_BIAS", 1 },
            { 0x86A2, "GL_NUM_COMPRESSED_TEXTURE_FORMATS", 1 },
        };
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        float lim[32];
        int i, nl = 0;
        for (i = 0; i < 32; i++) lim[i] = 0;
        printf("== VERSION == %s\n", (const char *)glGetString(GL_VERSION));
        printf("== VENDOR   == %s\n", (const char *)glGetString(GL_VENDOR));
        printf("== RENDERER == %s\n", (const char *)glGetString(GL_RENDERER));
        printf("== EXTENSIONS ==\n");
        if (ext) {
            const char *p = ext;
            while (*p) {
                const char *q2 = p;
                while (*q2 && *q2 != ' ') q2++;
                printf("  %.*s\n", (int)(q2 - p), p);
                nl++;
                p = *q2 ? q2 + 1 : q2;
            }
        }
        printf("  (%d extensions)\n", nl);
        printf("== LIMITES ==\n");
        for (i = 0; i < (int)(sizeof(gi) / sizeof(gi[0])); i++) {
            GLfloat f[4] = { 0, 0, 0, 0 };
            while (glGetError() != GL_NO_ERROR) { }
            glGetFloatv(gi[i].e, f);
            if (glGetError() != GL_NO_ERROR)
                printf("  %-34s : (refuse)\n", gi[i].n);
            else {
                lim[i] = f[0];
                if (gi[i].nv == 2)
                    printf("  %-34s : %g %g\n", gi[i].n, f[0], f[1]);
                else
                    printf("  %-34s : %g\n", gi[i].n, f[0]);
            }
        }
        glFinish();
        /* T19 : le relevé n'était qu'un relevé. Ce qui doit être vrai de
           TOUTE chaîne qui se dit OpenGL 1.5 avec quatre unités de texture —
           la tâche 4.1 : « rien n'est annoncé qui ne soit tenu ». Un nombre
           nul ici veut dire que glGet a refusé la limite. */
        {
            const char *ver = (const char *)glGetString(GL_VERSION);
            int maj = ver ? atoi(ver) : 0;
            int min = (ver && strchr(ver, '.')) ? atoi(strchr(ver, '.') + 1) : 0;
            check_cond("caps : GL_VERSION >= 1.2", maj > 1 || (maj == 1 && min >= 2));
            check_cond("caps : au moins 8 extensions annoncées", nl >= 8);
            check_cond("caps : GL_MAX_TEXTURE_SIZE >= 256", lim[0] >= 256);
            check_cond("caps : GL_MAX_TEXTURE_UNITS >= 2", lim[1] >= 2);
            check_cond("caps : GL_MAX_LIGHTS >= 8", lim[7] >= 8);
            check_cond("caps : GL_MAX_CLIP_PLANES >= 6", lim[8] >= 6);
            /* La spec dit ≥ 4, mais GLEngine annonce 3 pour tout renderer
               (mesuré : plugin 3, Generic d'Apple < 4) : ce n'est pas notre
               chaîne qui est en cause, on exige seulement une valeur relevée. */
            check_cond("caps : GL_SUBPIXEL_BITS >= 1", lim[11] >= 1);
            check_cond("caps : GL_DEPTH_BITS > 0", lim[12] > 0);
        }
    } else if (!strcmp(scene, "entry")) {
        /* Un appel par fonction de chaque version annoncée, résolu par la
           liaison normale du processus : la question n'est pas « la chaîne
           dit-elle 1.5 » mais « l'appel passe-t-il, sans erreur GL ni
           plantage ». Le rendu est vérifié à l'image par la scène « entry »
           elle-même (un quadrilatère par fonction). */
        struct ent { const char *a, *b; void *p; };
        static struct ent es[] = {
            { "glTexImage3D", "glTexImage3DEXT", 0 },              /* 1.2 */
            { "glDrawRangeElements", "glDrawRangeElementsEXT", 0 },/* 1.2 */
            { "glBlendColor", "glBlendColorEXT", 0 },              /* 1.2 imaging / 1.4 */
            { "glBlendEquation", "glBlendEquationEXT", 0 },        /* 1.2 imaging / 1.4 */
            { "glActiveTexture", "glActiveTextureARB", 0 },        /* 1.3 */
            { "glMultiTexCoord2f", "glMultiTexCoord2fARB", 0 },    /* 1.3 */
            { "glCompressedTexImage2D", "glCompressedTexImage2DARB", 0 }, /* 1.3 */
            { "glLoadTransposeMatrixf", "glLoadTransposeMatrixfARB", 0 }, /* 1.3 */
            { "glSampleCoverage", "glSampleCoverageARB", 0 },      /* 1.3 */
            { "glBlendFuncSeparate", "glBlendFuncSeparateEXT", 0 },/* 1.4 */
            { "glFogCoordf", "glFogCoordfEXT", 0 },                /* 1.4 */
            { "glSecondaryColor3f", "glSecondaryColor3fEXT", 0 },  /* 1.4 */
            { "glPointParameterf", "glPointParameterfARB", 0 },    /* 1.4 */
            { "glMultiDrawArrays", "glMultiDrawArraysEXT", 0 },    /* 1.4 */
            { "glWindowPos2i", "glWindowPos2iARB", 0 },            /* 1.4 */
            { "glBindBuffer", "glBindBufferARB", 0 },              /* 1.5 */
            { "glGenBuffers", "glGenBuffersARB", 0 },              /* 1.5 */
            { "glBufferData", "glBufferDataARB", 0 },              /* 1.5 */
            { "glMapBuffer", "glMapBufferARB", 0 },                /* 1.5 */
            { "glGenQueries", "glGenQueriesARB", 0 },              /* 1.5 */
            { "glBeginQuery", "glBeginQueryARB", 0 },              /* 1.5 */
        };
        int i, miss = 0;
        for (i = 0; i < (int)(sizeof(es) / sizeof(es[0])); i++) {
            es[i].p = gl_sym(es[i].a, es[i].b);
            printf("  %-26s %s\n", es[i].a, es[i].p ? "present" : "ABSENT");
            if (!es[i].p) miss++;
        }
        printf("entry : %d point(s) d'entree absent(s) sur %d\n", miss,
               (int)(sizeof(es) / sizeof(es[0])));
        /* Appels réels, chacun suivi d'un carré de 16x16 dont la couleur dit
           « appel passé sans erreur GL » (vert) ou « erreur » (rouge). */
        glClearColor(0, 0, 0.25f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        {
            static const GLuint ix[3] = { 0, 1, 2 };
            static const GLfloat vp[9] = { 0, 0, 0, 1, 0, 0, 0, 1, 0 };
            static GLubyte t3[2 * 2 * 2 * 4];
            static const GLfloat idm[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
            GLuint buf = 0, qid = 0;
            float sc[3] = { 1, 0, 0 };
            int col = 0;
            while (glGetError() != GL_NO_ERROR) { }
/* Macro variadique : le corps d'appel contient des virgules de plus haut
   niveau (listes d'initialisation), que seule `...` protège. */
#define CALLED(name, ...) do { \
            void *fp_ = gl_sym(name, name "ARB"); \
            if (!fp_) fp_ = gl_sym(name, name "EXT"); \
            if (fp_) { __VA_ARGS__; } \
            { GLenum e_ = glGetError(); int cx_ = (col % 8) * 16, cy_ = (col / 8) * 16; \
              glColor3f(fp_ && e_ == GL_NO_ERROR ? 0.0f : 1.0f, \
                        fp_ && e_ == GL_NO_ERROR ? 1.0f : 0.0f, 0.0f); \
              glBegin(GL_QUADS); \
              glVertex2f((float)cx_ + 1, (float)cy_ + 1); \
              glVertex2f((float)cx_ + 15, (float)cy_ + 1); \
              glVertex2f((float)cx_ + 15, (float)cy_ + 15); \
              glVertex2f((float)cx_ + 1, (float)cy_ + 15); \
              glEnd(); \
              printf("  appel %-26s %s (err 0x%x)\n", name, fp_ ? "ok" : "ABSENT", (unsigned)e_); \
              col++; } \
        } while (0)
            CALLED("glBlendColor", ((void (*)(GLfloat, GLfloat, GLfloat, GLfloat))fp_)(0.25f, 0.5f, 0.75f, 1.0f));
            CALLED("glBlendEquation", ((void (*)(GLenum))fp_)(0x8006));
            CALLED("glActiveTexture", ((void (*)(GLenum))fp_)(GL_TEXTURE0_ARB));
            CALLED("glMultiTexCoord2f", ((void (*)(GLenum, GLfloat, GLfloat))fp_)(GL_TEXTURE0_ARB, 0.5f, 0.5f));
            CALLED("glLoadTransposeMatrixf", ((void (*)(const GLfloat *))fp_)(idm));
            CALLED("glSampleCoverage", ((void (*)(GLfloat, GLboolean))fp_)(1.0f, GL_FALSE));
            CALLED("glBlendFuncSeparate", ((void (*)(GLenum, GLenum, GLenum, GLenum))fp_)(GL_ONE, GL_ZERO, GL_ONE, GL_ZERO));
            CALLED("glFogCoordf", ((void (*)(GLfloat))fp_)(0.5f));
            CALLED("glSecondaryColor3f", ((void (*)(GLfloat, GLfloat, GLfloat))fp_)(sc[0], sc[1], sc[2]));
            CALLED("glPointParameterf", ((void (*)(GLenum, GLfloat))fp_)(0x8126 /* GL_POINT_SIZE_MIN */, 1.0f));
            CALLED("glWindowPos2i", ((void (*)(GLint, GLint))fp_)(2, 2));
            CALLED("glGenBuffers", ((void (*)(GLsizei, GLuint *))fp_)(1, &buf));
            CALLED("glBindBuffer", ((void (*)(GLenum, GLuint))fp_)(0x8892 /* GL_ARRAY_BUFFER */, buf));
            CALLED("glBufferData", ((void (*)(GLenum, long, const GLvoid *, GLenum))fp_)(0x8892, 64, 0, 0x88E4 /* GL_STATIC_DRAW */));
            /* Délier : avec un GL_ARRAY_BUFFER lié, un pointeur de tableau de
               sommets est un OFFSET dans le tampon (OpenGL 1.5). Laisser le
               nôtre lié faisait lire GLEngine à une adresse absurde au premier
               glDrawRangeElements — l'application est fautive, mais autant ne
               pas l'être ici. */
            CALLED("glBindBuffer", ((void (*)(GLenum, GLuint))fp_)(0x8892, 0));
            CALLED("glGenQueries", ((void (*)(GLsizei, GLuint *))fp_)(1, &qid));
            CALLED("glBeginQuery", ((void (*)(GLenum, GLuint))fp_)(0x8914, qid));
            CALLED("glEndQuery", ((void (*)(GLenum))fp_)(0x8914));
            CALLED("glDrawRangeElements", glEnableClientState(GL_VERTEX_ARRAY); glVertexPointer(3, GL_FLOAT, 0, vp); ((void (*)(GLenum, GLuint, GLuint, GLsizei, GLenum, const GLvoid *))fp_)(GL_TRIANGLES, 0, 2, 3, GL_UNSIGNED_INT, ix); glDisableClientState(GL_VERTEX_ARRAY));
            CALLED("glTexImage3D", ((void (*)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *))fp_)(0x806F /* GL_TEXTURE_3D */, 0, GL_RGBA, 2, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, t3));
#undef CALLED
            glFinish();
            /* T19 : la scène dessinait un carré vert ou rouge par appel et
               ne regardait aucun des deux. On les relit : vert = point
               d'entrée présent ET appel sans erreur GL. Les cases font 16
               pixels, huit par ligne — il faut donc au moins 128 de large. */
            if (W >= 128 && H >= ((col + 7) / 8) * 16) {
                int c2, nvert = 0, nrouge = 0;
                for (c2 = 0; c2 < col; c2++) {
                    unsigned long p2 = px((c2 % 8) * 16 + 8, (c2 / 8) * 16 + 8);
                    if (p2 == 0x00FF00) nvert++;
                    else if (p2 == 0xFF0000) nrouge++;
                }
                printf("entry : %d carré(s) vert(s), %d rouge(s) sur %d\n",
                       nvert, nrouge, col);
                check_cond("entry : aucun point d'entrée absent", miss == 0);
                check_cond("entry : tous les appels passent, et sont rendus en vert",
                           nvert == col);
            } else {
                printf("entry : image trop petite (%dx%d) pour relire les cases\n", W, H);
                check_cond("entry : aucun point d'entrée absent", miss == 0);
            }
        }
        glFinish();
    } else if (!strcmp(scene, "depthrt")) {
        /* Aller-retour de la PROFONDEUR entre l'hôte et le tampon invité :
           on dessine (hôte), puis glReadPixels force le repli, donc une
           relecture de la profondeur dans le tampon d'Apple, que glReadPixels
           reconvertit en flottant. La valeur imprimée doit être celle de la
           géométrie, avec comme sans tampon de stencil. */
        float d[4];
        glClearColor(0, 0, 0.25f, 1);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glBegin(GL_QUADS);                 /* z objet 0.2 -> z fenêtre 0.4 */
        glColor3f(1, 0.5f, 0);
        glVertex3f(0, 0, 0.2f); glVertex3f(W, 0, 0.2f);
        glVertex3f(W, H / 2.0f, 0.2f); glVertex3f(0, H / 2.0f, 0.2f);
        glEnd();
        glFinish();
        /* glReadPixels compte y depuis le BAS : la ligne 1 de GL est la
           dernière ligne du tampon (effacée), H−2 la première (dessinée). */
        glReadPixels(1, 1, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &d[0]);
        glReadPixels(1, H - 2, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &d[1]);
        printf("  profondeur relue : dessinée %.6f (attendu 0.400000), "
               "effacée %.6f (attendu 1.000000)\n", d[1], d[0]);
        if (!(d[1] > 0.398f && d[1] < 0.402f)) failures++;
        if (!(d[0] > 0.998f)) failures++;
        /* Sens INVERSE : le logiciel d'Apple écrit la profondeur, puis l'hôte
           doit la relire pour ses propres tests. On sort du domaine par
           glLogicOp, on dessine, on y revient. */
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_COLOR_LOGIC_OP); glLogicOp(GL_COPY);
        glBegin(GL_QUADS);                 /* logiciel, z fenêtre 0.4 */
        glColor3f(1, 0, 0);
        glVertex3f(0, 0, 0.2f); glVertex3f(W, 0, 0.2f);
        glVertex3f(W, H, 0.2f); glVertex3f(0, H, 0.2f);
        glEnd();
        glDisable(GL_COLOR_LOGIC_OP);
        glBegin(GL_QUADS);                 /* hôte, PLUS LOIN : doit être rejeté */
        glColor3f(0, 1, 0);
        glVertex3f(0, 0, -0.2f); glVertex3f(W, 0, -0.2f);
        glVertex3f(W, H / 2.0f, -0.2f); glVertex3f(0, H / 2.0f, -0.2f);
        glEnd();
        glBegin(GL_QUADS);                 /* hôte, PLUS PRÈS : doit passer */
        glColor3f(0, 0, 1);
        glVertex3f(0, H / 2.0f, 0.6f); glVertex3f(W, H / 2.0f, 0.6f);
        glVertex3f(W, H, 0.6f); glVertex3f(0, H, 0.6f);
        glEnd();
        glFinish();
        {
            unsigned long a = px(W / 2, 2), b = px(W / 2, H - 2);
            printf("  %s profondeur logiciel -> hôte : plus loin rejeté (%06lx)\n",
                   a == 0xFF0000 ? "ok  " : "FAIL", a);
            if (a != 0xFF0000) failures++;
            printf("  %s profondeur logiciel -> hôte : plus près accepté (%06lx)\n",
                   b == 0x0000FF ? "ok  " : "FAIL", b);
            if (b != 0x0000FF) failures++;
        }
        glDisable(GL_DEPTH_TEST);
    } else if (!strcmp(scene, "lit")) {
        /* Éclairage : directionnelle, ponctuelle avec atténuation, spot,
           spéculaire, color material, deux faces et normalize sous une matrice
           d'échelle. Six cases de 64×64 ; chaque case est un quadrilatère plan
           dont la normale varie, pour que l'angle d'incidence change d'une case
           à l'autre. Les pixels témoins sont STRUCTURELS (un dégradé, un ordre
           entre deux points) : l'exactitude, elle, est jugée par la comparaison
           d'image entière avec le rendu d'Apple. */
        float amb[4] = { 0.1f, 0.1f, 0.1f, 1 };
        int cx, cy, tris = getenv("GLTEST_LIT_TRIS") != 0;
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_LIGHTING);
        glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
        for (cy = 0; cy < 2; cy++) for (cx = 0; cx < 3; cx++) {
            int c = cy * 3 + cx;
            float x0 = cx * 64.0f, y0 = cy * 64.0f;
            float dif[4] = { 0.9f, 0.7f, 0.4f, 1 }, spc[4] = { 1, 1, 1, 1 };
            float zero[4] = { 0, 0, 0, 1 };
            float lamb[4] = { 0.05f, 0.05f, 0.05f, 1 };
            float pos[4], dir[3] = { 0, 0, -1 };
            int i, j;
            glDisable(GL_LIGHT0); glDisable(GL_LIGHT1);
            glDisable(GL_COLOR_MATERIAL);
            glDisable(GL_NORMALIZE);
            glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 0);
            glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, 0);
            glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, lamb);
            glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, dif);
            glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, zero);
            glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, zero);
            glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0);
            glMatrixMode(GL_MODELVIEW); glLoadIdentity();
            glLightfv(GL_LIGHT0, GL_AMBIENT, lamb);
            glLightfv(GL_LIGHT0, GL_DIFFUSE, spc);
            glLightfv(GL_LIGHT0, GL_SPECULAR, zero);
            glLightf(GL_LIGHT0, GL_CONSTANT_ATTENUATION, 1);
            glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 0);
            glLightf(GL_LIGHT0, GL_QUADRATIC_ATTENUATION, 0);
            glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 180);
            glLightf(GL_LIGHT0, GL_SPOT_EXPONENT, 0);
            pos[0] = 0.4f; pos[1] = 0.3f; pos[2] = 1; pos[3] = 0;
            switch (c) {
            case 0:                                   /* directionnelle pure */
                break;
            case 1:                                   /* ponctuelle + atténuation */
                pos[0] = x0 + 32; pos[1] = y0 + 32; pos[2] = 40; pos[3] = 1;
                glLightf(GL_LIGHT0, GL_CONSTANT_ATTENUATION, 0.25f);
                glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 0.01f);
                glLightf(GL_LIGHT0, GL_QUADRATIC_ATTENUATION, 0.0003f);
                break;
            case 2:                                   /* spot */
                pos[0] = x0 + 32; pos[1] = y0 + 32; pos[2] = 50; pos[3] = 1;
                glLightf(GL_LIGHT0, GL_SPOT_CUTOFF, 25);
                glLightf(GL_LIGHT0, GL_SPOT_EXPONENT, 8);
                glLightfv(GL_LIGHT0, GL_SPOT_DIRECTION, dir);
                break;
            case 3:                                   /* spéculaire, observateur local */
                pos[0] = x0 + 32; pos[1] = y0 + 32; pos[2] = 60; pos[3] = 1;
                glLightfv(GL_LIGHT0, GL_SPECULAR, spc);
                glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, spc);
                glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 24);
                glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, 1);
                break;
            case 4:                                   /* color material */
                glEnable(GL_COLOR_MATERIAL);
                glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
                break;
            default:                                  /* deux faces + normalize */
                glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 1);
                glEnable(GL_NORMALIZE);
                glMaterialfv(GL_BACK, GL_DIFFUSE, spc);
                break;
            }
            glLightfv(GL_LIGHT0, GL_POSITION, pos);
            glEnable(GL_LIGHT0);
            if (c == 5)
                glScalef(3, 3, 3);                    /* normales à normaliser */
            /* Maillage 8×8 : les normales varient, l'éclairage aussi.
               GLTEST_LIT_TRIS=1 dessine des TRIANGLES au lieu de quads : un
               quadrilatère n'a pas de découpe définie par OpenGL, et quand la
               valeur aux sommets varie brutalement (le bord d'un cône de spot),
               deux rendus qui coupent la diagonale autrement donnent des images
               différentes — c'est la seule divergence > 2/255 mesurée sur cette
               scène, et elle disparaît avec des triangles. */
            glBegin(tris ? GL_TRIANGLES : GL_QUADS);
            for (j = 0; j < 8; j++) for (i = 0; i < 8; i++) {
                float u = (i - 3.5f) / 8.0f, v = (j - 3.5f) / 8.0f;
                float s = c == 5 ? (1 / 3.0f) : 1.0f;
                float ax = x0 + i * 8.0f, ay = y0 + j * 8.0f;
                float q[4][2];
                int k;
                static const int oq[4] = { 0, 1, 2, 3 }, ot[6] = { 0, 1, 2, 0, 2, 3 };
                glNormal3f(u, v, 0.8f);
                glColor3f(0.9f, 0.3f + i / 16.0f, 0.2f + j / 16.0f);
                if (c == 5) {           /* face arrière : sens inversé */
                    q[0][0] = ax;     q[0][1] = ay;
                    q[1][0] = ax;     q[1][1] = ay + 8;
                    q[2][0] = ax + 8; q[2][1] = ay + 8;
                    q[3][0] = ax + 8; q[3][1] = ay;
                } else {
                    q[0][0] = ax;     q[0][1] = ay;
                    q[1][0] = ax + 8; q[1][1] = ay;
                    q[2][0] = ax + 8; q[2][1] = ay + 8;
                    q[3][0] = ax;     q[3][1] = ay + 8;
                }
                for (k = 0; k < (tris ? 6 : 4); k++) {
                    int z = tris ? ot[k] : oq[k];
                    glVertex3f(q[z][0] * s, q[z][1] * s, 0);
                }
            }
            glEnd();
            if (c == 5)
                glLoadIdentity();
        }
        glDisable(GL_LIGHTING);
        glFinish();
        {   /* témoins structurels, vrais des deux côtés */
            unsigned long a = px(20, 20), b = px(44, 44);
            printf("  %s directionnelle : dégradé (%06lx -> %06lx)\n",
                   a != b ? "ok  " : "FAIL", a, b);
            if (a == b) failures++;
            a = px(96, 32); b = px(70, 6);
            printf("  %s ponctuelle : centre plus clair que le bord (%06lx > %06lx)\n",
                   (a >> 16) > (b >> 16) ? "ok  " : "FAIL", a, b);
            if (!((a >> 16) > (b >> 16))) failures++;
            a = px(160, 32); b = px(134, 6);
            printf("  %s spot : cône éclairé, dehors sombre (%06lx > %06lx)\n",
                   (a >> 16) > (b >> 16) ? "ok  " : "FAIL", a, b);
            if (!((a >> 16) > (b >> 16))) failures++;
            a = px(32, 96);
            printf("  %s spéculaire : point brillant (%06lx)\n",
                   (a & 255) > 40 ? "ok  " : "FAIL", a);
            if (!((a & 255) > 40)) failures++;
            a = px(96, 96); b = px(120, 120);
            printf("  %s color material : couleur suivie (%06lx != %06lx)\n",
                   a != b ? "ok  " : "FAIL", a, b);
            if (a == b) failures++;
            a = px(160, 96);
            printf("  %s deux faces + normalize : face arrière éclairée (%06lx)\n",
                   (a >> 16) > 20 ? "ok  " : "FAIL", a);
            if (!((a >> 16) > 20)) failures++;
        }
    } else if (!strcmp(scene, "texgen")) {
        /* OBJECT_LINEAR, EYE_LINEAR, SPHERE_MAP, et une matrice de texture. */
        unsigned char img[32 * 32 * 4];
        GLuint id;
        int x, y, c;
        /* dégradé lisse : un écart de coordonnée se voit alors PROPORTIONNEL
           dans l'image, au lieu d'être amplifié par un saut de texel */
        for (y = 0; y < 32; y++) for (x = 0; x < 32; x++) {
            img[(y * 32 + x) * 4 + 0] = (unsigned char)(x * 8);
            img[(y * 32 + x) * 4 + 1] = (unsigned char)(y * 8);
            img[(y * 32 + x) * 4 + 2] = (unsigned char)(255 - x * 4 - y * 4);
            img[(y * 32 + x) * 4 + 3] = 255;
        }
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
        glEnable(GL_TEXTURE_2D);
        /* GL_SPHERE_MAP part de la normale d'ŒIL : sans normalisation, chaque
           rendu est libre de sa propre convention. On normalise pour que la
           comparaison porte sur la formule, pas sur la longueur des normales. */
        glEnable(GL_NORMALIZE);
        glClearColor(0, 0, 0.25f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        for (c = 0; c < 4; c++) {
            float sp[4] = { 1 / 32.0f, 0, 0, 0 }, tp[4] = { 0, 1 / 32.0f, 0, 0 };
            float x0 = (c % 2) * 64.0f, y0 = (c / 2) * 64.0f;
            glMatrixMode(GL_TEXTURE); glLoadIdentity(); glMatrixMode(GL_MODELVIEW);
            glDisable(GL_TEXTURE_GEN_S); glDisable(GL_TEXTURE_GEN_T);
            if (c == 0) {                  /* OBJECT_LINEAR */
                glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
                glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
                glTexGenfv(GL_S, GL_OBJECT_PLANE, sp);
                glTexGenfv(GL_T, GL_OBJECT_PLANE, tp);
                glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T);
            } else if (c == 1) {           /* EYE_LINEAR sous une modèle-vue */
                glLoadIdentity(); glTranslatef(17, 23, 0);
                glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
                glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
                glTexGenfv(GL_S, GL_EYE_PLANE, sp);
                glTexGenfv(GL_T, GL_EYE_PLANE, tp);
                glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T);
                glLoadIdentity();
            } else if (c == 2) {           /* SPHERE_MAP */
                glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
                glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
                glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T);
            } else {                       /* coordonnées explicites + matrice */
                glMatrixMode(GL_TEXTURE);
                glLoadIdentity(); glTranslatef(0.25f, 0.5f, 0); glScalef(2, 3, 1);
                glMatrixMode(GL_MODELVIEW);
            }
            glBegin(GL_QUADS);
            {
                int i, j;
                for (j = 0; j < 4; j++) for (i = 0; i < 4; i++) {
                    float ax = x0 + i * 16.0f, ay = y0 + j * 16.0f;
                    float n = (i + j) / 6.0f - 0.5f;
                    glNormal3f(n, n, 0.7f);
                    glTexCoord2f(i / 4.0f, j / 4.0f); glVertex2f(ax, ay);
                    glTexCoord2f((i + 1) / 4.0f, j / 4.0f); glVertex2f(ax + 16, ay);
                    glTexCoord2f((i + 1) / 4.0f, (j + 1) / 4.0f); glVertex2f(ax + 16, ay + 16);
                    glTexCoord2f(i / 4.0f, (j + 1) / 4.0f); glVertex2f(ax, ay + 16);
                }
            }
            glEnd();
        }
        glDisable(GL_TEXTURE_GEN_S); glDisable(GL_TEXTURE_GEN_T);
        glDisable(GL_NORMALIZE);
        glDisable(GL_TEXTURE_2D);
        glFinish();
        {
            int c2;
            for (c2 = 0; c2 < 4; c2++) {
                static const char *nm[4] = { "OBJECT_LINEAR", "EYE_LINEAR",
                                             "SPHERE_MAP", "matrice de texture" };
                int x0 = (c2 % 2) * 64, y0 = (c2 / 2) * 64, ok = 0, i;
                unsigned long first = px(x0 + 2, y0 + 2);
                for (i = 3; i < 60 && !ok; i++)
                    if (px(x0 + i, y0 + i) != first) ok = 1;
                printf("  %s texgen %-20s : motif présent (%06lx)\n",
                       ok ? "ok  " : "FAIL", nm[c2], first);
                if (!ok) failures++;
            }
        }
    } else if (!strcmp(scene, "clip")) {
        /* Plan de découpe utilisateur, et un triangle qui traverse le plan
           PROCHE : c'est le découpage que GLEngine ne fait plus. */
        double eq[4] = { -1, 0, 0, 40 };          /* garde x <= 40 (coordonnées œil) */
        glClearColor(0, 0, 0.25f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glClipPlane(GL_CLIP_PLANE0, eq);
        glEnable(GL_CLIP_PLANE0);
        glBegin(GL_TRIANGLES);
        glColor3f(1, 0.2f, 0.2f);
        glVertex2f(4, 4); glVertex2f(120, 4); glVertex2f(4, 60);
        glEnd();
        glDisable(GL_CLIP_PLANE0);
        /* triangle qui traverse le plan proche, en perspective */
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glFrustum(-1, 1, -1, 1, 1, 20);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glViewport(0, H / 2, W, H / 2);
        glBegin(GL_TRIANGLES);
        glColor3f(0.2f, 1, 0.2f);
        glVertex3f(-0.6f, -0.6f, -6.0f);
        glVertex3f(0.6f, -0.6f, -6.0f);
        glVertex3f(0.0f, 0.9f, 0.5f);          /* DERRIÈRE l'œil */
        glEnd();
        glViewport(0, 0, W, H);
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glOrtho(0, W, H, 0, -1, 1);
        glMatrixMode(GL_MODELVIEW);
        glFinish();
        {
            unsigned long a = px(10, 10), b = px(70, 10);
            int i, green = 0;
            printf("  %s découpe : gardé à gauche (%06lx)\n",
                   (a >> 16) > 240 ? "ok  " : "FAIL", a);
            if (!((a >> 16) > 240)) failures++;
            printf("  %s découpe : coupé à droite (%06lx)\n",
                   (b >> 16) < 8 && (b & 255) > 48 ? "ok  " : "FAIL", b);
            if (!((b >> 16) < 8 && (b & 255) > 48)) failures++;
            /* le viewport du second dessin est la moitié HAUTE en repère GL,
               c'est-à-dire les lignes 0..H/2−1 du tampon */
            for (i = 0; i < H / 2; i++)
                if (((px(W / 2, i) >> 8) & 255) > 180) green++;
            printf("  %s plan proche : triangle dessiné (%d lignes vertes)\n",
                   green > 4 ? "ok  " : "FAIL", green);
            if (green <= 4) failures++;
        }
    } else if (!strcmp(scene, "fogz")) {
        /* Brouillard LINEAR puis EXP en perspective, calculé à partir de |z œil|
           (GL_FRAGMENT_DEPTH) : c'est l'hôte qui le fait sur le chemin brut. */
        float fc[4] = { 0.2f, 0.4f, 0.8f, 1 };
        int pass;
        glClearColor(0.2f, 0.4f, 0.8f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_FOG);
        glFogfv(GL_FOG_COLOR, fc);
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glFrustum(-1, 1, -1, 1, 1, 40);
        glMatrixMode(GL_MODELVIEW);
        for (pass = 0; pass < 2; pass++) {
            int i;
            if (pass == 0) {
                glFogi(GL_FOG_MODE, GL_LINEAR);
                glFogf(GL_FOG_START, 4);
                glFogf(GL_FOG_END, 28);
            } else {
                glFogi(GL_FOG_MODE, GL_EXP);
                glFogf(GL_FOG_DENSITY, 0.08f);
            }
            glViewport(0, pass ? 0 : H / 2, W, H / 2);
            glLoadIdentity();
            glBegin(GL_QUADS);
            for (i = 0; i < 12; i++) {
                float z = -3.0f - i * 2.0f, s = 0.9f;
                glColor3f(1, 0.9f, 0.1f);
                glVertex3f(-s, -0.9f, z); glVertex3f(s, -0.9f, z);
                glVertex3f(s, 0.9f, z);   glVertex3f(-s, 0.9f, z);
            }
            glEnd();
        }
        glDisable(GL_FOG);
        glViewport(0, 0, W, H);
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glOrtho(0, W, H, 0, -1, 1);
        glMatrixMode(GL_MODELVIEW);
        glFinish();
        {
            /* le quadrilatère le plus proche est jaune, le plus lointain est
               noyé dans la couleur du brouillard (vrai des deux côtés) */
            unsigned long near_l = px(W / 2, H / 4), near_e = px(W / 2, 3 * H / 4);
            printf("  %s LINEAR : le proche reste jaune (%06lx)\n",
                   (near_l >> 16) > 150 ? "ok  " : "FAIL", near_l);
            if (!((near_l >> 16) > 150)) failures++;
            printf("  %s EXP : le proche reste jaune (%06lx)\n",
                   (near_e >> 16) > 120 ? "ok  " : "FAIL", near_e);
            if (!((near_e >> 16) > 120)) failures++;
        }
    } else if (!strcmp(scene, "bigstrip")) {
        /* Plus de sommets qu'un lot de GLEngine : une bande de 1000 sommets, un
           éventail, un polygone et une boucle de lignes de plus de 192 sommets.
           C'est le cas où GLEngine doit COUPER la primitive : si la coupure
           perdait ou répétait un sommet, l'image le montrerait. */
        int i, n = 1000;
        double PI = 3.14159265358979323846;
        glClearColor(0, 0, 0.25f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glBegin(GL_TRIANGLE_STRIP);
        for (i = 0; i < n; i++) {
            float t = i / (float)(n - 1), x = 2 + t * (W - 4);
            float y = (i & 1) ? 4.0f : 40.0f;
            glColor3f(t, 1 - t, (i & 1) ? 1.0f : 0.0f);
            glVertex2f(x, y);
        }
        glEnd();
        glBegin(GL_TRIANGLE_FAN);
        glColor3f(1, 1, 0); glVertex2f(W / 2.0f, 80);
        for (i = 0; i <= 300; i++) {
            double a = i * 2 * PI / 300;
            glColor3f((float)(i % 3) / 2.0f, 0.5f, 1);
            glVertex2f(W / 2.0f + 34 * (float)__builtin_cos(a),
                       80 + 34 * (float)__builtin_sin(a));
        }
        glEnd();
        glBegin(GL_POLYGON);
        for (i = 0; i < 250; i++) {
            double a = i * 2 * PI / 250;
            glColor3f(0.2f, 1, 0.4f);
            glVertex2f(W / 2.0f + 20 * (float)__builtin_cos(a),
                       160 + 20 * (float)__builtin_sin(a));
        }
        glEnd();
        glBegin(GL_LINE_LOOP);
        for (i = 0; i < 400; i++) {
            double a = i * 2 * PI / 400;
            glColor3f(1, 1, 1);
            glVertex2f(W / 2.0f + 45 * (float)__builtin_cos(a),
                       160 + 45 * (float)__builtin_sin(a));
        }
        glEnd();
        glFinish();
        {
            unsigned long a = px(4, 20), b = px(W - 6, 20);
            /* le dégradé va du vert (début) au rouge (fin) : si la coupure de
               GLEngine perdait la fin de la bande, b serait le fond */
            printf("  %s bande : début vert (%06lx)\n",
                   ((a >> 8) & 255) > 200 ? "ok  " : "FAIL", a);
            if (!(((a >> 8) & 255) > 200)) failures++;
            printf("  %s bande : fin rouge atteinte (%06lx)\n",
                   (b >> 16) > 200 ? "ok  " : "FAIL", b);
            if (!((b >> 16) > 200)) failures++;
            a = px(W / 2, 80);
            printf("  %s éventail : centre jaune (%06lx)\n",
                   (a >> 16) > 200 && ((a >> 8) & 255) > 180 ? "ok  " : "FAIL", a);
            if (!((a >> 16) > 200 && ((a >> 8) & 255) > 180)) failures++;
        }
        check("polygone : centre", W / 2, 160, 0x33FF66);
        {
            unsigned long a = px(W / 2, 160 - 45);
            printf("  %s boucle de lignes : fermée (%06lx)\n",
                   a == 0xFFFFFF ? "ok  " : "FAIL", a);
            if (a != 0xFFFFFF) failures++;
        }
    } else if (!strcmp(scene, "dlist")) {
        /* Liste d'affichage et glDrawElements : GLEngine les déroule tous les
           deux dans Begin/EndPrimitiveBuffer. */
        static const float v[8 * 3] = {
            8, 8, 0,   56, 8, 0,   56, 56, 0,   8, 56, 0,
            72, 8, 0,  120, 8, 0,  120, 56, 0,  72, 56, 0 };
        static const float c[8 * 3] = {
            1, 0, 0,  0, 1, 0,  0, 0, 1,  1, 1, 0,
            1, 0, 1,  0, 1, 1,  1, 1, 1,  0.5f, 0.5f, 0.5f };
        static const unsigned short idx[12] = { 0,1,2, 0,2,3, 4,5,6, 4,6,7 };
        GLuint list;
        glClearColor(0, 0, 0.25f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        list = glGenLists(1);
        glNewList(list, GL_COMPILE);
        glBegin(GL_TRIANGLES);
        glColor3f(1, 0.5f, 0); glVertex2f(8, 72); glVertex2f(56, 72); glVertex2f(8, 120);
        glColor3f(0, 0.5f, 1); glVertex2f(72, 72); glVertex2f(120, 72); glVertex2f(72, 120);
        glEnd();
        glEndList();
        glCallList(list);
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
        glVertexPointer(3, GL_FLOAT, 0, v);
        glColorPointer(3, GL_FLOAT, 0, c);
        glDrawElements(GL_TRIANGLES, 12, GL_UNSIGNED_SHORT, idx);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glDisableClientState(GL_VERTEX_ARRAY);
        glDisableClientState(GL_COLOR_ARRAY);
        glDeleteLists(list, 1);
        glFinish();
        {
            unsigned long a = px(12, 76), b = px(76, 76);
            printf("  %s liste d'affichage : orange (%06lx)\n",
                   (a >> 16) > 240 && (a & 255) < 8 ? "ok  " : "FAIL", a);
            if (!((a >> 16) > 240 && (a & 255) < 8)) failures++;
            printf("  %s liste d'affichage (2) : bleu (%06lx)\n",
                   (b & 255) > 240 && (b >> 16) < 8 ? "ok  " : "FAIL", b);
            if (!((b & 255) > 240 && (b >> 16) < 8)) failures++;
        }
        {
            unsigned long a = px(30, 30), b = px(96, 30);
            printf("  %s glDrawElements : deux quads (%06lx / %06lx)\n",
                   (a && b) ? "ok  " : "FAIL", a, b);
            if (!(a && b)) failures++;
        }
    } else if (!strcmp(scene, "mixte")) {
        /* Alternance, dans la MÊME image et avec la même profondeur, de dessins
           dans le domaine et hors domaine (glPolygonMode(GL_LINE) et un
           glDrawPixels) : le repli par lot d'état doit donner une image exacte. */
        unsigned char pix[16 * 16 * 3];
        int i, k;
        for (i = 0; i < 16 * 16; i++) {
            pix[i * 3 + 0] = (unsigned char)(i & 255);
            pix[i * 3 + 1] = 200;
            pix[i * 3 + 2] = (unsigned char)(255 - (i & 255));
        }
        glClearColor(0, 0, 0.25f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        for (k = 0; k < 4; k++) {
            float y0 = k * 32.0f;
            glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);      /* dans le domaine */
            glBegin(GL_TRIANGLES);
            glColor3f(1, 0.3f, 0.1f);
            glVertex3f(4, y0 + 4, 0.2f); glVertex3f(60, y0 + 4, 0.2f);
            glVertex3f(4, y0 + 28, 0.2f);
            glEnd();
            glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);      /* HORS domaine */
            glBegin(GL_TRIANGLES);
            glColor3f(0.2f, 1, 0.4f);
            glVertex3f(68, y0 + 4, 0.1f); glVertex3f(124, y0 + 4, 0.1f);
            glVertex3f(68, y0 + 28, 0.1f);
            glEnd();
            glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);      /* de nouveau dedans */
            glBegin(GL_QUADS);
            glColor3f(0.9f, 0.9f, 0.2f);
            glVertex3f(70, y0 + 16, 0.5f); glVertex3f(122, y0 + 16, 0.5f);
            glVertex3f(122, y0 + 26, 0.5f); glVertex3f(70, y0 + 26, 0.5f);
            glEnd();
        }
        glRasterPos2f(4, 130);                              /* HORS domaine */
        glDrawPixels(16, 16, GL_RGB, GL_UNSIGNED_BYTE, pix);
        glBegin(GL_TRIANGLES);                              /* et de nouveau dedans */
        glColor3f(0.4f, 0.4f, 1);
        glVertex3f(40, 116, 0.3f); glVertex3f(124, 116, 0.3f); glVertex3f(40, 156, 0.3f);
        glEnd();
        glDisable(GL_DEPTH_TEST);
        glFinish();
        {
            unsigned long a = px(10, 10);
            printf("  %s rempli (domaine) : rouge (%06lx)\n",
                   (a >> 16) > 240 && ((a >> 8) & 255) < 100 ? "ok  " : "FAIL", a);
            if (!((a >> 16) > 240 && ((a >> 8) & 255) < 100)) failures++;
            a = px(100, 21);
            printf("  %s bande jaune devant l'arête (%06lx)\n",
                   (a >> 16) > 200 && (a & 255) < 100 ? "ok  " : "FAIL", a);
            if (!((a >> 16) > 200 && (a & 255) < 100)) failures++;
            /* L'arête horizontale de ce triangle est à y = 4 ENTIER : elle tombe
               exactement sur la frontière entre les lignes 3 et 4, et deux
               rasteriseurs conformes ont chacun le droit d'en choisir une.
               GLEngine prend la 4, l'hôte la 3 (mesuré). On regarde donc les
               deux : ce que la scène veut prouver, c'est que le mode LIGNE a
               tracé une arête là où le mode PLEIN aurait rempli. */
            a = px(96, 4) != 0x000040 ? px(96, 4) : px(96, 3);
            printf("  %s polygonmode ligne : arête tracée (%06lx)\n",
                   a != 0x000040 ? "ok  " : "FAIL", a);
            if (a == 0x000040) failures++;
            a = px(60, 130);
            printf("  %s triangle après glDrawPixels (%06lx)\n",
                   (a & 255) > 200 ? "ok  " : "FAIL", a);
            if (!((a & 255) > 200)) failures++;
        }
    } else if (!strcmp(scene, "mbimm")) {
        /* 22/10/2026 — le fil de Marble Blast vu par le plugin
           (docs/plugin-allegement.md §3) : une image du Torque Game Engine en
           mode immédiat, réduite. ~36 glBegin par image, presque chacun
           précédé d'un changement d'état (donc d'un gldUpdateDispatch) : ciel
           (unité 0 seule, profondeur masquée), intérieurs (unité 0 changée à
           chaque surface, carte de lumière en unité 1, deux surfaces de suite
           sans changement d'état sur quatre), bille (éclairage,
           COLOR_MATERIAL, une matrice, six rubans consécutifs), ombre
           translucide (mélange, sans texture), puis l'interface en
           projection orthogonale : atlas de police RÉÉCRIT (glTexSubImage2D)
           entre deux lignes de texte sans nouvelle liaison, et à la première
           image une texture liée AVANT d'avoir une image, dessinée, puis
           définie (glTexImage2D) et redessinée — le cas P11 du plugin.
           Image comparée À L'OCTET entre les modes du plugin (job plugmd5).
           GLTEST_MBFR=n : n images (défaut 3). */
        static const float cs8[9][2] = {   /* cos, sin de k·45° */
            { 1, 0 }, { 0.70710678f, 0.70710678f }, { 0, 1 }, { -0.70710678f, 0.70710678f },
            { -1, 0 }, { -0.70710678f, -0.70710678f }, { 0, -1 }, { 0.70710678f, -0.70710678f },
            { 1, 0 } };
        static const float lpos[4] = { 0.3f, 1.0f, 0.6f, 0 };
        static const float fogc[4] = { 0.55f, 0.6f, 0.75f, 1 };
        unsigned char img[32 * 32 * 3], lmi[16 * 16], atl[64 * 64 * 2], gly[8 * 8 * 2];
        GLuint sky, tx[3], lm[2], atlas, late = 0, marble;
        int x, y, f, s, k, frames = getenv("GLTEST_MBFR") ? atoi(getenv("GLTEST_MBFR")) : 3;
        glGenTextures(1, &sky);
        glGenTextures(3, tx);
        glGenTextures(2, lm);
        glGenTextures(1, &atlas);
        glGenTextures(1, &marble);
        for (y = 0; y < 32; y++)
            for (x = 0; x < 32; x++) {
                img[(y * 32 + x) * 3] = (unsigned char)(90 + 2 * y);
                img[(y * 32 + x) * 3 + 1] = (unsigned char)(120 + 3 * y);
                img[(y * 32 + x) * 3 + 2] = (unsigned char)(200 + x);
            }
        glBindTexture(GL_TEXTURE_2D, sky);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 32, 32, 0, GL_RGB, GL_UNSIGNED_BYTE, img);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        for (s = 0; s < 3; s++) {
            for (y = 0; y < 32; y++)
                for (x = 0; x < 32; x++) {
                    int on = ((x / (4 << s)) + (y / 4)) & 1;
                    img[(y * 32 + x) * 3] = (unsigned char)(on ? 220 - 60 * s : 70);
                    img[(y * 32 + x) * 3 + 1] = (unsigned char)(on ? 120 + 50 * s : 60 + 20 * s);
                    img[(y * 32 + x) * 3 + 2] = (unsigned char)(on ? 60 + 70 * s : 90);
                }
            glBindTexture(GL_TEXTURE_2D, tx[s]);
            gluBuild2DMipmaps(GL_TEXTURE_2D, GL_RGB, 32, 32, GL_RGB, GL_UNSIGNED_BYTE, img);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        for (s = 0; s < 2; s++) {
            for (y = 0; y < 16; y++)
                for (x = 0; x < 16; x++)
                    lmi[y * 16 + x] = (unsigned char)(s ? 250 - 9 * x : 100 + 8 * x + 3 * y);
            glBindTexture(GL_TEXTURE_2D, lm[s]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, 16, 16, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, lmi);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        for (y = 0; y < 16; y++)
            for (x = 0; x < 16; x++) {
                img[(y * 16 + x) * 3] = (unsigned char)(((x ^ y) & 4) ? 240 : 40);
                img[(y * 16 + x) * 3 + 1] = (unsigned char)(80 + 8 * y);
                img[(y * 16 + x) * 3 + 2] = (unsigned char)(250 - 6 * x);
            }
        glBindTexture(GL_TEXTURE_2D, marble);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 16, 16, 0, GL_RGB, GL_UNSIGNED_BYTE, img);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        for (y = 0; y < 64; y++)              /* atlas : 8×8 cases de glyphes */
            for (x = 0; x < 64; x++) {
                int gx = x & 7, gy = y & 7, c = (x >> 3) + (y >> 3) * 8;
                int on = gx > 0 && gy > 0 && ((gx + gy + c) % 3 != 0);
                atl[(y * 64 + x) * 2] = 255;
                atl[(y * 64 + x) * 2 + 1] = (unsigned char)(on ? 255 : 0);
            }
        glBindTexture(GL_TEXTURE_2D, atlas);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, 64, 64, 0, GL_LUMINANCE_ALPHA,
                     GL_UNSIGNED_BYTE, atl);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glFogi(GL_FOG_MODE, GL_LINEAR);
        glFogf(GL_FOG_START, 4.0f);
        glFogf(GL_FOG_END, 40.0f);
        glFogfv(GL_FOG_COLOR, fogc);
        glLightfv(GL_LIGHT0, GL_POSITION, lpos);
        glEnable(GL_LIGHT0);
        glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        gluPerspective(65, (double)W / H, 0.5, 80);
        glMatrixMode(GL_MODELVIEW);
        for (f = 0; f < frames; f++) {
            glClearColor(fogc[0], fogc[1], fogc[2], 1);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glLoadIdentity();
            glTranslatef(0.1f * f, -0.5f, -2.0f - 0.25f * f);
            /* ciel : unité 0 seule, profondeur ni testée ni écrite */
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, sky);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
            glBegin(GL_QUADS);
            glTexCoord2f(0, 0); glVertex3f(-60, 30, -50);
            glTexCoord2f(1, 0); glVertex3f(60, 30, -50);
            glTexCoord2f(1, 1); glVertex3f(60, -5, -50);
            glTexCoord2f(0, 1); glVertex3f(-60, -5, -50);
            glEnd();
            /* intérieurs : base en unité 0, carte de lumière en unité 1 */
            glEnable(GL_DEPTH_TEST);
            glDepthMask(GL_TRUE);
            glEnable(GL_FOG);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            glActiveTextureARB(GL_TEXTURE1_ARB);
            glEnable(GL_TEXTURE_2D);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            glActiveTextureARB(GL_TEXTURE0_ARB);
            for (s = 0; s < 16; s++) {
                float x0 = -4.0f + (s % 4) * 2.0f, z0 = -2.0f - (s / 4) * 3.0f;
                int rep = (s % 4 == 3) ? 2 : 1, r;
                glBindTexture(GL_TEXTURE_2D, tx[(s * 5 + f) % 3]);
                if (s % 3 == 0) {
                    glActiveTextureARB(GL_TEXTURE1_ARB);
                    glBindTexture(GL_TEXTURE_2D, lm[(s / 3) & 1]);
                    glActiveTextureARB(GL_TEXTURE0_ARB);
                }
                for (r = 0; r < rep; r++) {     /* deux de suite : pas de dispatch entre */
                    float yb = -1.0f + 0.9f * r;
                    glColor3ub((unsigned char)(255 - 20 * r), 255, (unsigned char)(230 + 10 * (s & 1)));
                    glBegin(GL_TRIANGLE_FAN);
                    glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 0, 0); glTexCoord2f(0, 0);
                    glVertex3f(x0, yb, z0);
                    glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 1, 0); glTexCoord2f(2, 0);
                    glVertex3f(x0 + 1.8f, yb, z0);
                    glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 1, 1); glTexCoord2f(2, 2);
                    glVertex3f(x0 + 1.8f, yb + 0.6f, z0 - 2.5f);
                    glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 0, 1); glTexCoord2f(0, 2);
                    glVertex3f(x0, yb + 0.6f, z0 - 2.5f);
                    glEnd();
                }
            }
            glActiveTextureARB(GL_TEXTURE1_ARB);
            glDisable(GL_TEXTURE_2D);
            glActiveTextureARB(GL_TEXTURE0_ARB);
            /* bille : éclairée, une matrice, six rubans de suite ; la lumière
               est reposée (éclairage encore éteint) une image sur deux, sa
               couleur change à chaque fois */
            if (f & 1) {
                float dif[4];
                dif[0] = 1.0f; dif[1] = 0.6f + 0.1f * (f & 3); dif[2] = 0.5f; dif[3] = 1;
                glLightfv(GL_LIGHT0, GL_POSITION, lpos);
                glLightfv(GL_LIGHT0, GL_DIFFUSE, dif);
            }
            glEnable(GL_LIGHTING);
            glEnable(GL_COLOR_MATERIAL);
            glBindTexture(GL_TEXTURE_2D, marble);
            glPushMatrix();
            glTranslatef(0.3f - 0.1f * f, -0.4f, -4.0f);
            glRotatef(25.0f * f, 0.3f, 1, 0);
            glScalef(0.6f, 0.6f, 0.6f);
            glColor3ub(255, 240, 220);
            for (s = 0; s < 6; s++) {
                float r0 = cs8[s + 1][1], r1 = cs8[s + 2][1];
                float y0 = cs8[s + 1][0], y1 = cs8[s + 2][0];
                if (s >= 3) { r0 = cs8[s - 2][1]; r1 = cs8[s - 1][1]; y0 = -cs8[s - 2][0]; y1 = -cs8[s - 1][0]; }
                glBegin(GL_TRIANGLE_STRIP);
                for (k = 0; k <= 8; k++) {
                    float cx = cs8[k][0], sz = cs8[k][1];
                    glNormal3f(r0 * cx, y0, r0 * sz);
                    glTexCoord2f(k / 8.0f, s / 6.0f);
                    glVertex3f(r0 * cx, y0, r0 * sz);
                    glNormal3f(r1 * cx, y1, r1 * sz);
                    glTexCoord2f(k / 8.0f, (s + 1) / 6.0f);
                    glVertex3f(r1 * cx, y1, r1 * sz);
                }
                glEnd();
            }
            glPopMatrix();
            glDisable(GL_COLOR_MATERIAL);
            glDisable(GL_LIGHTING);
            /* ombre translucide, sans texture */
            glDisable(GL_TEXTURE_2D);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glColor4f(0, 0, 0, 0.4f);
            glBegin(GL_QUADS);
            glVertex3f(-0.4f, -0.99f, -3.6f); glVertex3f(1.0f, -0.99f, -3.6f);
            glVertex3f(1.0f, -0.99f, -4.6f); glVertex3f(-0.4f, -0.99f, -4.6f);
            glEnd();
            glDisable(GL_FOG);
            /* interface : projection orthogonale, atlas de police */
            glMatrixMode(GL_PROJECTION); glPushMatrix(); glLoadIdentity();
            glOrtho(0, W, H, 0, -1, 1);
            glMatrixMode(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
            glDisable(GL_DEPTH_TEST);
            glEnable(GL_TEXTURE_2D);
            glEnable(GL_ALPHA_TEST);
            glAlphaFunc(GL_GREATER, 0.1f);
            glBindTexture(GL_TEXTURE_2D, atlas);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            for (s = 0; s < 4; s++) {
                float gy = 4.0f + 14.0f * s;
                if (s > 0) {
                    /* glyphe réécrit dans l'atlas entre deux lignes (pas de liaison) */
                    for (k = 0; k < 64; k++) {
                        gly[k * 2] = (unsigned char)(150 + 25 * s);
                        gly[k * 2 + 1] = (unsigned char)((((k >> 3) + (k & 7) + s + f) & 1) ? 255 : 0);
                    }
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 8 * s, 0, 8, 8, GL_LUMINANCE_ALPHA,
                                    GL_UNSIGNED_BYTE, gly);
                }
                glColor3ub((unsigned char)(255 - 40 * s), 255, (unsigned char)(80 * s));
                glBegin(GL_QUADS);
                for (k = 0; k < 12; k++) {
                    int c = (k * 7 + s * 3 + f) & 63;
                    float u0 = (c & 7) / 8.0f, v0 = (c >> 3) / 8.0f, gx = 4.0f + 10.0f * k;
                    glTexCoord2f(u0, v0); glVertex2f(gx, gy);
                    glTexCoord2f(u0 + 0.125f, v0); glVertex2f(gx + 9, gy);
                    glTexCoord2f(u0 + 0.125f, v0 + 0.125f); glVertex2f(gx + 9, gy + 12);
                    glTexCoord2f(u0, v0 + 0.125f); glVertex2f(gx, gy + 12);
                }
                glEnd();
            }
            if (f == 0) {
                /* P11 : texture liée sans image (unité coupée), dessinée, puis
                   définie entre deux glBegin sans nouvelle liaison */
                glGenTextures(1, &late);
                glBindTexture(GL_TEXTURE_2D, late);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glColor3ub(255, 128, 64);
                glBegin(GL_QUADS);
                glTexCoord2f(0, 0); glVertex2f(4, 64);
                glTexCoord2f(1, 0); glVertex2f(60, 64);
                glTexCoord2f(1, 1); glVertex2f(60, 80);
                glTexCoord2f(0, 1); glVertex2f(4, 80);
                glEnd();
                for (k = 0; k < 64; k++) {
                    gly[k * 2] = (unsigned char)(k * 4);
                    gly[k * 2 + 1] = (unsigned char)((k & 9) ? 255 : 0);
                }
                glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, 8, 8, 0, GL_LUMINANCE_ALPHA,
                             GL_UNSIGNED_BYTE, gly);
                glBegin(GL_QUADS);
                glTexCoord2f(0, 0); glVertex2f(64, 64);
                glTexCoord2f(1, 0); glVertex2f(120, 64);
                glTexCoord2f(1, 1); glVertex2f(120, 80);
                glTexCoord2f(0, 1); glVertex2f(64, 80);
                glEnd();
            }
            glDisable(GL_ALPHA_TEST);
            glDisable(GL_BLEND);
            glMatrixMode(GL_PROJECTION); glPopMatrix();
            glMatrixMode(GL_MODELVIEW); glPopMatrix();
            glFlush();
        }
        glFinish();
        check_cond("mbimm : image dessinée (non uniforme)", distinct_colors(24) >= 24);
        glDeleteTextures(1, &sky);
        glDeleteTextures(3, tx);
        glDeleteTextures(2, lm);
        glDeleteTextures(1, &atlas);
        glDeleteTextures(1, &marble);
        if (late)
            glDeleteTextures(1, &late);
    } else if (!strcmp(scene, "litdirty")) {
        /* 22/10/2026 — POMPPC_GL_LIGHTDIRTY (docs/plugin-allegement.md §3) :
           toutes les façons de changer une lumière entre deux dessins éclairés,
           chacune suivie d'un dessin (glBegin, et une fois glDrawArrays) —
           glLightfv / glLightf directs, éclairage éteint pendant le changement,
           glPushAttrib(GL_LIGHTING_BIT) / glPopAttrib qui RESTAURE la lumière,
           liste d'affichage, modèle-vue changée sans glLight (la position reste
           celle du glLight), lumière allumée ou éteinte, modèle d'éclairage et
           matériau. Image comparée À L'OCTET entre les modes du plugin. */
        static const float p0[4] = { 0.4f, 0.8f, 1.0f, 0 }, p1[4] = { -0.5f, 0.3f, 0.6f, 1 };
        static const float red[4] = { 1, 0.3f, 0.2f, 1 }, grn[4] = { 0.2f, 1, 0.3f, 1 };
        static const float blu[4] = { 0.3f, 0.4f, 1, 1 }, wht[4] = { 1, 1, 1, 1 };
        static const float amb[4] = { 0.3f, 0.2f, 0.1f, 1 }, mat[4] = { 0.9f, 0.7f, 0.5f, 1 };
        static const float sd[3] = { 0.4f, -0.2f, -1 };
        static float va[8 * 3], na[8 * 3];
        GLuint dl;
        int step, k;
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glFrustum(-1, 1, -1, 1, 1, 20);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glClearColor(0.1f, 0.1f, 0.15f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glLightfv(GL_LIGHT0, GL_POSITION, p0);
        glLightfv(GL_LIGHT0, GL_DIFFUSE, wht);
        glLightfv(GL_LIGHT1, GL_DIFFUSE, blu);
        glEnable(GL_LIGHT0);
        glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, mat);
        glEnable(GL_LIGHTING);
        dl = glGenLists(1);
        glNewList(dl, GL_COMPILE);
        glLightfv(GL_LIGHT1, GL_POSITION, p1);
        glLightfv(GL_LIGHT1, GL_SPOT_DIRECTION, sd);
        glLightf(GL_LIGHT1, GL_SPOT_CUTOFF, 40.0f);
        glLightf(GL_LIGHT1, GL_SPOT_EXPONENT, 4.0f);
        glEndList();
        for (step = 0; step < 20; step++) {
            float cx = -0.8f + 0.4f * (step % 5), cy = 0.75f - 0.5f * (step / 5);
            if (getenv("GLTEST_STEPS")) {   /* entrelacé avec POMPPC_GL_BLOCKDUMP */
                fprintf(stderr, "PAS %d\n", step);
                fflush(stderr);
            }
            switch (step) {
            case 1: glLightfv(GL_LIGHT0, GL_DIFFUSE, red); break;
            case 2: glPushAttrib(GL_LIGHTING_BIT); glLightfv(GL_LIGHT0, GL_DIFFUSE, grn); break;
            case 3: glPopAttrib(); break;                   /* rouge revient */
            case 4: glCallList(dl); glEnable(GL_LIGHT1); break;
            case 5: glDisable(GL_LIGHTING);
                    glLightfv(GL_LIGHT0, GL_SPECULAR, grn);
                    glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 0.3f);
                    glEnable(GL_LIGHTING); break;
            case 6: glRotatef(25, 0, 1, 0); break;          /* sans glLight */
            case 7: glLoadIdentity(); glDisable(GL_LIGHT0); break;
            case 8: glEnable(GL_LIGHT0); glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb); break;
            case 9: glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, blu); break;
            case 10: glPushAttrib(GL_ENABLE_BIT); glDisable(GL_LIGHT1); break;
            case 11: glPopAttrib(); break;
            case 12: glRotatef(-30, 1, 0, 0); glLightfv(GL_LIGHT0, GL_POSITION, p0);
                     glLoadIdentity(); break;               /* position prise tournée */
            case 13: glPushAttrib(GL_LIGHTING_BIT); glLightfv(GL_LIGHT1, GL_DIFFUSE, red);
                     glPopAttrib(); break;                  /* changé puis restauré sans dessin */
            case 14: glLightf(GL_LIGHT1, GL_QUADRATIC_ATTENUATION, 0.2f); break;
            /* lumières 2 et 7 : un bit de paramètres et un d'allumage par
               lumière dans +0x0c (relevé de cette scène, 22/10) */
            case 16: glLightfv(GL_LIGHT2, GL_POSITION, p1); glLightfv(GL_LIGHT2, GL_DIFFUSE, grn);
                     glEnable(GL_LIGHT2); break;
            case 17: glLightfv(GL_LIGHT2, GL_DIFFUSE, red); break;
            case 18: glLightfv(GL_LIGHT7, GL_DIFFUSE, blu); glEnable(GL_LIGHT7); break;
            case 19: glLightf(GL_LIGHT7, GL_CONSTANT_ATTENUATION, 0.5f); break;
            default: break;
            }
            if (step == 15) {                               /* tableaux : geom_draw_client */
                glLightfv(GL_LIGHT0, GL_DIFFUSE, grn);
                for (k = 0; k < 4; k++) {
                    va[k * 3] = cx + ((k == 1 || k == 2) ? 0.15f : -0.15f);
                    va[k * 3 + 1] = cy + (k >= 2 ? 0.2f : -0.2f);
                    va[k * 3 + 2] = -2.0f;
                    na[k * 3] = 0.3f * (k & 1); na[k * 3 + 1] = 0.2f; na[k * 3 + 2] = 1;
                }
                glEnableClientState(GL_VERTEX_ARRAY);
                glEnableClientState(GL_NORMAL_ARRAY);
                glVertexPointer(3, GL_FLOAT, 0, va);
                glNormalPointer(GL_FLOAT, 0, na);
                glDrawArrays(GL_QUADS, 0, 4);
                glDisableClientState(GL_NORMAL_ARRAY);
                glDisableClientState(GL_VERTEX_ARRAY);
                continue;
            }
            glBegin(GL_TRIANGLE_STRIP);
            for (k = 0; k < 4; k++) {
                glNormal3f(0.3f * (k & 1) - 0.15f, 0.25f * (k >> 1) - 0.1f, 1);
                glVertex3f(cx + (k & 1 ? 0.15f : -0.15f), cy + (k & 2 ? 0.2f : -0.2f), -2.0f);
            }
            glEnd();
        }
        glDisable(GL_LIGHT2);
        glDisable(GL_LIGHT7);
        glDisable(GL_LIGHTING);
        glDeleteLists(dl, 1);
        glFinish();
        check_cond("litdirty : vingt cases éclairées (image non uniforme)", distinct_colors(12) >= 12);
    } else if (!strcmp(scene, "uvwide")) {
        /* 23/10/2026 — POMPPC_GL_UVWIDE (docs/plugin-allegement.md §7) : le
           verdict par unité élargi. Trois unités texturées (unité 2 en
           GL_COMBINE), puis une suite de pas qui ne changent chacun qu'une
           chose entre deux dessins texturés : environnement de texture de
           chaque unité (mode, couleur, chaque paramètre du combinateur),
           biais de LOD, brouillard (allumage, paramètres, source de la
           coordonnée), COLOR_SUM, éclairage (allumage, lumières, matériau,
           COLOR_MATERIAL, modèle), texgen des unités 0 et 1, matrice de
           texture, unité 3 allumée puis éteinte, texturage entièrement éteint
           (brouillard et éclairage changés sans texture), environnement d'une
           unité éteinte, rallumage depuis « rien de texturé », dessins par
           tableaux. Sous GLTEST_STEPS, « PAS n quoi » sur stderr, entrelacé
           avec POMPPC_GL_BLOCKDUMP : c'est le relevé des bits du bloc. Image
           comparée À L'OCTET entre les modes du plugin (job plugmd5). */
        static const float c0[4] = { 0.9f, 0.3f, 0.2f, 1 }, c1[4] = { 0.2f, 0.8f, 0.4f, 0.5f };
        static const float c2[4] = { 0.3f, 0.4f, 1, 0.75f }, c3[4] = { 0.6f, 0.6f, 0.1f, 1 };
        static const float fogc[4] = { 0.7f, 0.65f, 0.5f, 1 }, fogc2[4] = { 0.2f, 0.3f, 0.6f, 1 };
        static const float lpos[4] = { 0.2f, 0.4f, 1, 0 }, lpos1[4] = { -0.6f, 0.2f, 1, 0 };
        static const float ldif[4] = { 1, 0.8f, 0.6f, 1 }, lamb[4] = { 0.3f, 0.2f, 0.4f, 1 };
        static const float mat[4] = { 0.8f, 0.9f, 0.5f, 1 };
        static const float plane_s[4] = { 0.05f, 0, 0, 0 }, plane_t[4] = { 0, 0.05f, 0, 0 };
        static const float plane_s2[4] = { 0.02f, 0.03f, 0, 0.1f };
        unsigned char ti0[16 * 16 * 3], ti1[16 * 16], ti2[16 * 16 * 4], ti3[8 * 8 * 3];
        static float va[4 * 3], ca[4 * 4], ta0[4 * 2], ta1[4 * 2];
        GLuint tx[5];
        int x, y, step, k, nsteps = 56;
        const int cols = 8, rows = 7;
        float cw = (float)W / cols, ch = (float)H / rows;
        for (y = 0; y < 16; y++)
            for (x = 0; x < 16; x++) {
                int on = ((x >> 2) + (y >> 2)) & 1;
                ti0[(y * 16 + x) * 3] = (unsigned char)(on ? 230 : 60 + 8 * x);
                ti0[(y * 16 + x) * 3 + 1] = (unsigned char)(on ? 180 : 40 + 10 * y);
                ti0[(y * 16 + x) * 3 + 2] = (unsigned char)(on ? 90 : 200);
                ti1[y * 16 + x] = (unsigned char)(120 + 8 * x - 3 * y);
                ti2[(y * 16 + x) * 4] = (unsigned char)((y & 2) ? 250 : 30);
                ti2[(y * 16 + x) * 4 + 1] = (unsigned char)(100 + 9 * y);
                ti2[(y * 16 + x) * 4 + 2] = (unsigned char)((x & 4) ? 220 : 50);
                ti2[(y * 16 + x) * 4 + 3] = (unsigned char)(60 + 12 * x);
            }
        for (y = 0; y < 8; y++)
            for (x = 0; x < 8; x++) {
                ti3[(y * 8 + x) * 3] = (unsigned char)(40 * (x & 3));
                ti3[(y * 8 + x) * 3 + 1] = (unsigned char)(250 - 20 * y);
                ti3[(y * 8 + x) * 3 + 2] = (unsigned char)((x ^ y) & 1 ? 255 : 0);
            }
        glGenTextures(5, tx);
        glBindTexture(GL_TEXTURE_2D, tx[0]);
        gluBuild2DMipmaps(GL_TEXTURE_2D, GL_RGB, 16, 16, GL_RGB, GL_UNSIGNED_BYTE, ti0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, tx[1]);
        gluBuild2DMipmaps(GL_TEXTURE_2D, GL_LUMINANCE, 16, 16, GL_LUMINANCE, GL_UNSIGNED_BYTE, ti1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindTexture(GL_TEXTURE_2D, tx[2]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, ti2);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, tx[3]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 8, 8, 0, GL_RGB, GL_UNSIGNED_BYTE, ti3);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, tx[4]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 8, 8, 0, GL_RGB, GL_UNSIGNED_BYTE, ti0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        /* unités 0 (MODULATE), 1 (MODULATE, carte de luminance), 2 (COMBINE) */
        glBindTexture(GL_TEXTURE_2D, tx[0]);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glActiveTextureARB(GL_TEXTURE1_ARB);
        glBindTexture(GL_TEXTURE_2D, tx[1]);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glActiveTextureARB(GL_TEXTURE2_ARB);
        glBindTexture(GL_TEXTURE_2D, tx[2]);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
        glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_INTERPOLATE);
        glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_TEXTURE);
        glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_PREVIOUS);
        glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE2_RGB, GL_CONSTANT);
        glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND2_RGB, GL_SRC_COLOR);
        glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
        glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, GL_PREVIOUS);
        glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c2);
        glActiveTextureARB(GL_TEXTURE3_ARB);
        glBindTexture(GL_TEXTURE_2D, tx[3]);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_DECAL);
        glActiveTextureARB(GL_TEXTURE0_ARB);
        glFogi(GL_FOG_MODE, GL_LINEAR);
        glFogf(GL_FOG_START, 0.0f);
        glFogf(GL_FOG_END, 1.5f);
        glFogfv(GL_FOG_COLOR, fogc);
        glLightfv(GL_LIGHT0, GL_POSITION, lpos);
        glLightfv(GL_LIGHT1, GL_POSITION, lpos1);
        glLightfv(GL_LIGHT1, GL_DIFFUSE, c3);
        glEnable(GL_LIGHT0);
        glClearColor(0.1f, 0.12f, 0.15f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        for (step = 0; step < nsteps; step++) {
            float x0 = (step % cols) * cw + 2, y0 = (step / cols) * ch + 2;
            float x1 = x0 + cw - 4, y1 = y0 + ch - 4;
            const char *what = "rien (témoin)";
            int arrays = 0;
#define UVW_ACT(u) glActiveTextureARB(GL_TEXTURE0_ARB + (u))
            switch (step) {
            case 1: what = "u0 ENV_COLOR (MODULATE)"; glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c0); break;
            case 2: what = "u0 ENV_MODE BLEND"; glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_BLEND); break;
            case 3: what = "u0 ENV_COLOR (BLEND)"; glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c1); break;
            case 4: what = "u1 ENV_COLOR"; UVW_ACT(1); glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c3); UVW_ACT(0); break;
            case 5: what = "u1 ENV_MODE ADD"; UVW_ACT(1); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_ADD); UVW_ACT(0); break;
            case 6: what = "u2 ENV_COLOR (constante du combinateur)"; UVW_ACT(2); glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c0); UVW_ACT(0); break;
            case 7: what = "u2 COMBINE_RGB MODULATE"; UVW_ACT(2); glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE); UVW_ACT(0); break;
            case 8: what = "u2 SOURCE1_RGB CONSTANT"; UVW_ACT(2); glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_CONSTANT); UVW_ACT(0); break;
            case 9: what = "u2 OPERAND0_RGB ONE_MINUS_SRC_COLOR"; UVW_ACT(2); glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_ONE_MINUS_SRC_COLOR); UVW_ACT(0); break;
            case 10: what = "u2 RGB_SCALE 2"; UVW_ACT(2); glTexEnvf(GL_TEXTURE_ENV, GL_RGB_SCALE, 2.0f); UVW_ACT(0); break;
            case 11: what = "u2 COMBINE_ALPHA MODULATE, ALPHA_SCALE 2"; UVW_ACT(2); glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_MODULATE);
                     glTexEnvf(GL_TEXTURE_ENV, GL_ALPHA_SCALE, 2.0f); UVW_ACT(0); break;
            case 12: what = "u1 LOD_BIAS 2"; UVW_ACT(1); glTexEnvf(0x8500, 0x8501, 2.0f); UVW_ACT(0); break;
            case 13: what = "u0 LOD_BIAS 1"; glTexEnvf(0x8500, 0x8501, 1.0f); break;
            case 14: what = "glEnable FOG"; glEnable(GL_FOG); break;
            case 15: what = "glFogi MODE EXP, glFogf DENSITY"; glFogi(GL_FOG_MODE, GL_EXP); glFogf(GL_FOG_DENSITY, 1.2f); break;
            case 16: what = "glFogfv COLOR"; glFogfv(GL_FOG_COLOR, fogc2); break;
            case 17: what = "glFogi MODE LINEAR, START, END"; glFogi(GL_FOG_MODE, GL_LINEAR); glFogf(GL_FOG_START, 0.2f); glFogf(GL_FOG_END, 1.0f); break;
            case 18: what = "glFogi COORDINATE_SOURCE FOG_COORDINATE"; glFogi(GL_FOG_COORDINATE_SOURCE_EXT, GL_FOG_COORDINATE_EXT); break;
            case 19: what = "glFogi COORDINATE_SOURCE FRAGMENT_DEPTH"; glFogi(GL_FOG_COORDINATE_SOURCE_EXT, GL_FRAGMENT_DEPTH_EXT); break;
            case 20: what = "glDisable FOG"; glDisable(GL_FOG); break;
            case 21: what = "glEnable COLOR_SUM"; glEnable(0x8458); break;
            case 22: what = "glDisable COLOR_SUM"; glDisable(0x8458); break;
            case 23: what = "glEnable LIGHTING"; glEnable(GL_LIGHTING); break;
            case 24: what = "glLightfv LIGHT0 DIFFUSE"; glLightfv(GL_LIGHT0, GL_DIFFUSE, ldif); break;
            case 25: what = "glEnable LIGHT1"; glEnable(GL_LIGHT1); break;
            case 26: what = "glMaterialfv"; glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, mat); break;
            case 27: what = "glEnable COLOR_MATERIAL"; glEnable(GL_COLOR_MATERIAL); break;
            case 28: what = "glColorMaterial FRONT DIFFUSE"; glColorMaterial(GL_FRONT, GL_DIFFUSE); break;
            case 29: what = "glLightModelfv AMBIENT"; glLightModelfv(GL_LIGHT_MODEL_AMBIENT, lamb); break;
            case 30: what = "glDisable COLOR_MATERIAL, glDisable LIGHTING"; glDisable(GL_COLOR_MATERIAL); glDisable(GL_LIGHTING); break;
            case 31: what = "u0 texgen S,T OBJECT_LINEAR";
                     glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR); glTexGenfv(GL_S, GL_OBJECT_PLANE, plane_s);
                     glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR); glTexGenfv(GL_T, GL_OBJECT_PLANE, plane_t);
                     glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T); break;
            case 32: what = "u1 texgen S,T SPHERE_MAP"; UVW_ACT(1);
                     glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP); glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
                     glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T); UVW_ACT(0); break;
            case 33: what = "u0 glTexGenfv OBJECT_PLANE"; glTexGenfv(GL_S, GL_OBJECT_PLANE, plane_s2); break;
            case 34: what = "u0 et u1 texgen éteints"; glDisable(GL_TEXTURE_GEN_S); glDisable(GL_TEXTURE_GEN_T);
                     UVW_ACT(1); glDisable(GL_TEXTURE_GEN_S); glDisable(GL_TEXTURE_GEN_T); UVW_ACT(0); break;
            case 35: what = "u1 matrice de texture"; UVW_ACT(1); glMatrixMode(GL_TEXTURE); glLoadIdentity();
                     glScalef(2.0f, 1.5f, 1); glMatrixMode(GL_MODELVIEW); UVW_ACT(0); break;
            case 36: what = "u3 glEnable TEXTURE_2D"; UVW_ACT(3); glEnable(GL_TEXTURE_2D); UVW_ACT(0); break;
            case 37: what = "u3 ENV_MODE MODULATE, ENV_COLOR"; UVW_ACT(3); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
                     glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c1); UVW_ACT(0); break;
            case 38: what = "u3 glDisable TEXTURE_2D"; UVW_ACT(3); glDisable(GL_TEXTURE_2D); UVW_ACT(0); break;
            case 39: what = "u0 ENV_COLOR + modèle-vue (motif d'UT2004)"; glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c2);
                     glTranslatef(1, 0, 0); break;
            case 40: what = "u1 ENV_COLOR + glFogfv COLOR + glLightfv"; UVW_ACT(1); glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c0); UVW_ACT(0);
                     glFogfv(GL_FOG_COLOR, fogc); glLightfv(GL_LIGHT1, GL_DIFFUSE, ldif); glLoadIdentity(); break;
            case 41: what = "texturage éteint (u0, u1, u2)"; glDisable(GL_TEXTURE_2D); UVW_ACT(1); glDisable(GL_TEXTURE_2D);
                     UVW_ACT(2); glDisable(GL_TEXTURE_2D); UVW_ACT(0); break;
            case 42: what = "sans texture : glEnable FOG"; glEnable(GL_FOG); break;
            case 43: what = "sans texture : glEnable LIGHTING, glLightfv"; glEnable(GL_LIGHTING); glLightfv(GL_LIGHT0, GL_DIFFUSE, c3); break;
            case 44: what = "sans texture : glDisable LIGHTING, FOG"; glDisable(GL_LIGHTING); glDisable(GL_FOG); break;
            case 45: what = "sans texture : u1 ENV_COLOR (unité éteinte)"; UVW_ACT(1); glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c2); UVW_ACT(0); break;
            case 46: what = "u0 rallumée (depuis rien de texturé)"; glEnable(GL_TEXTURE_2D); break;
            case 47: what = "u1 ENV_MODE BLEND (unité éteinte), u0 allumée"; UVW_ACT(1); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_BLEND); UVW_ACT(0); break;
            case 48: what = "u1 et u2 rallumées"; UVW_ACT(1); glEnable(GL_TEXTURE_2D); UVW_ACT(2); glEnable(GL_TEXTURE_2D); UVW_ACT(0); break;
            case 49: what = "tableaux : u2 ENV_COLOR"; UVW_ACT(2); glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c3); UVW_ACT(0); arrays = 1; break;
            case 50: what = "tableaux : glEnable FOG"; glEnable(GL_FOG); arrays = 1; break;
            case 51: what = "tableaux : u1 LOD_BIAS 0, glDisable FOG"; UVW_ACT(1); glTexEnvf(0x8500, 0x8501, 0.0f); UVW_ACT(0); glDisable(GL_FOG); arrays = 1; break;
            case 52: what = "u0 glTexSubImage2D + u1 ENV_COLOR"; glTexSubImage2D(GL_TEXTURE_2D, 0, 4, 4, 4, 4, GL_RGB, GL_UNSIGNED_BYTE, ti3);
                     UVW_ACT(1); glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, c1); UVW_ACT(0); break;
            case 53: what = "u2 autre texture + LOD_BIAS"; UVW_ACT(2); glBindTexture(GL_TEXTURE_2D, tx[4]); glTexEnvf(0x8500, 0x8501, 0.5f); UVW_ACT(0); break;
            case 54: what = "u0 ENV_MODE REPLACE + glMaterialfv"; glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
                     glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, c3); break;
            default: break;
            }
#undef UVW_ACT
            if (getenv("GLTEST_STEPS")) {   /* entrelacé avec POMPPC_GL_BLOCKDUMP */
                fprintf(stderr, "PAS %d %s\n", step, what);
                fflush(stderr);
            }
            if (arrays) {
                for (k = 0; k < 4; k++) {
                    va[k * 3] = (k == 1 || k == 2) ? x1 : x0;
                    va[k * 3 + 1] = k >= 2 ? y1 : y0;
                    va[k * 3 + 2] = -0.5f;
                    ca[k * 4] = 0.5f + 0.15f * k; ca[k * 4 + 1] = 0.9f - 0.1f * k;
                    ca[k * 4 + 2] = 0.6f; ca[k * 4 + 3] = 1;
                    ta0[k * 2] = (k == 1 || k == 2) ? 1.0f : 0.0f; ta0[k * 2 + 1] = k >= 2 ? 1.0f : 0.0f;
                    ta1[k * 2] = ta0[k * 2] * 2; ta1[k * 2 + 1] = ta0[k * 2 + 1] * 2;
                }
                glEnableClientState(GL_VERTEX_ARRAY);
                glEnableClientState(GL_COLOR_ARRAY);
                glVertexPointer(3, GL_FLOAT, 0, va);
                glColorPointer(4, GL_FLOAT, 0, ca);
                for (k = 0; k < 3; k++) {
                    glClientActiveTextureARB(GL_TEXTURE0_ARB + k);
                    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
                    glTexCoordPointer(2, GL_FLOAT, 0, k == 1 ? ta1 : ta0);
                }
                glDrawArrays(GL_QUADS, 0, 4);
                for (k = 2; k >= 0; k--) {
                    glClientActiveTextureARB(GL_TEXTURE0_ARB + k);
                    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
                }
                glDisableClientState(GL_COLOR_ARRAY);
                glDisableClientState(GL_VERTEX_ARRAY);
                continue;
            }
            glBegin(GL_QUADS);
            for (k = 0; k < 4; k++) {
                float s = (k == 1 || k == 2) ? 1.0f : 0.0f, t = k >= 2 ? 1.0f : 0.0f;
                float sc[3];
                sc[0] = 0.3f * s; sc[1] = 0.2f * t; sc[2] = 0.25f;
                glColor4f(0.55f + 0.4f * s, 0.95f - 0.3f * t, 0.5f + 0.2f * k, 1);
                glSecondaryColor3fvEXT(sc);
                glFogCoordfEXT(0.2f + 0.25f * k);
                glNormal3f(0.4f * s - 0.2f, 0.3f * t - 0.15f, 1);
                glMultiTexCoord2fARB(GL_TEXTURE0_ARB, s, t);
                glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 2 * s, 2 * t);
                glMultiTexCoord2fARB(GL_TEXTURE2_ARB, s, 1 - t);
                glMultiTexCoord2fARB(GL_TEXTURE3_ARB, 1 - s, t);
                glVertex3f(s ? x1 : x0, t ? y1 : y0, -0.5f);
            }
            glEnd();
        }
        for (k = 3; k >= 0; k--) {
            glActiveTextureARB(GL_TEXTURE0_ARB + k);
            glDisable(GL_TEXTURE_2D);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            glTexEnvf(0x8500, 0x8501, 0.0f);
            glMatrixMode(GL_TEXTURE); glLoadIdentity(); glMatrixMode(GL_MODELVIEW);
        }
        glDisable(GL_LIGHT1);
        glDeleteTextures(5, tx);
        glFinish();
        check_cond("uvwide : cinquante-six cases dessinées (image non uniforme)", distinct_colors(48) >= 48);
    } else if (!strcmp(scene, "fusion")) {
        /* BEAUCOUP de primitives COURTES et CONSÉCUTIVES : c'est exactement ce
           que Marble Blast envoie (7,7 sommets par dessin), et ce que le plugin
           recolle en un seul DRAW_RAW indexé (POMPPC_GL_MERGE=0 pour couper).
           La scène vérifie que la conversion en triangles indexés ne change
           RIEN : ombrage lisse, ombrage PLAT (le sommet provoquant n'est pas le
           même selon le mode), alternance d'orientation dans un ruban sous
           GL_CULL_FACE, ordre de dessin sous mélange, et coupures de la fusion
           par un changement d'état. Taille attendue : 160x160.
           Les couleurs unies passent par glColor3ub : elles font l'aller-retour
           8 bits sans arrondi, donc les pixels témoins sont exacts. */
        int c, i;
        unsigned char timg[8 * 8 * 4];
        GLuint tid = 0;
        float xm;
#define FX0(k) ((float)((k) * 20 + 2))
#define FX1(k) ((float)((k) * 20 + 18))
        for (i = 0; i < 8 * 8; i++) {
            timg[i * 4 + 0] = 255; timg[i * 4 + 1] = 0;
            timg[i * 4 + 2] = 255; timg[i * 4 + 3] = 255;
        }
        glGenTextures(1, &tid);
        glBindTexture(GL_TEXTURE_2D, tid);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, timg);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        /* 64/255 plutôt que 0,25 : 0,25 × 255 = 63,75, et le rendu d'Apple
           tronque là où le GPU de l'hôte arrondit — un écart de 1/255 qui
           interdirait des pixels témoins exacts. */
        glClearColor(0, 0, 64.0f / 255.0f, 1);  /* fond 0x000040 */
        glClear(GL_COLOR_BUFFER_BIT);

        /* ── bande 1 (y 2..18) : huit RUBANS courts, ombrage lisse ── */
        for (c = 0; c < 8; c++) {
            float x0 = FX0(c), x1 = FX1(c);
            glBegin(GL_TRIANGLE_STRIP);
            if (c < 6) {                        /* couleur unie : pixel témoin exact */
                glColor3ub(FCOL(c));
                glVertex2f(x0, 2); glVertex2f(x0, 18);
                glVertex2f(x1, 2); glVertex2f(x1, 18);
            } else {                            /* dégradé : jugé par le diff */
                glColor3ub(255, 0, 0); glVertex2f(x0, 2);
                glColor3ub(0, 255, 0); glVertex2f(x0, 18);
                glColor3ub(0, 0, 255); glVertex2f(x1, 2);
                glColor3ub(255, 255, 0); glVertex2f(x1, 18);
            }
            glEnd();
        }
        /* ── bande 2 (y 20..36) : huit ÉVENTAILS courts ── */
        for (c = 0; c < 8; c++) {
            float x0 = FX0(c), x1 = FX1(c);
            glBegin(GL_TRIANGLE_FAN);
            glColor3ub(FCOL((c + 2) % 6));
            glVertex2f(x0, 20); glVertex2f(x0, 36);
            glVertex2f(x1, 36); glVertex2f(x1, 20);
            glEnd();
        }
        /* ── bande 3 (y 38..54) : quatre QUADS puis quatre BANDES DE QUADS ── */
        for (c = 0; c < 4; c++) {
            float x0 = FX0(c), x1 = FX1(c);
            glBegin(GL_QUADS);
            glColor3ub(FCOL((c + 4) % 6));
            glVertex2f(x0, 38); glVertex2f(x0, 54);
            glVertex2f(x1, 54); glVertex2f(x1, 38);
            glEnd();
        }
        for (c = 4; c < 8; c++) {
            float x0 = FX0(c), x1 = FX1(c);
            xm = (x0 + x1) / 2;
            glBegin(GL_QUAD_STRIP);
            glColor3ub(FCOL((c + 1) % 6));
            glVertex2f(x0, 38); glVertex2f(x0, 54);
            glVertex2f(xm, 38); glVertex2f(xm, 54);
            glVertex2f(x1, 38); glVertex2f(x1, 54);
            glEnd();
        }
        /* ── bande 4 (y 56..72) : huit POLYGONES convexes de 5 sommets ── */
        for (c = 0; c < 8; c++) {
            float x0 = FX0(c), x1 = FX1(c);
            xm = (x0 + x1) / 2;
            glBegin(GL_POLYGON);
            glColor3ub(FCOL((c + 3) % 6));
            glVertex2f(x0, 58); glVertex2f(xm, 56); glVertex2f(x1, 58);
            glVertex2f(x1, 70); glVertex2f(x0, 70);
            glEnd();
        }
        /* ── bande 5 (y 74..90) : OMBRAGE PLAT, toutes les couleurs de sommet
              différentes. C'est le sommet PROVOQUANT que l'on vérifie, et il
              n'est pas le même selon le mode (dernier sommet du triangle pour
              TRIANGLES/STRIP/FAN, 4ᵉ du quadrilatère pour QUADS, i+3 pour
              QUAD_STRIP, PREMIER sommet pour POLYGON). ── */
        glShadeModel(GL_FLAT);
        {   /* cellule 0 : ruban */
            float x0 = FX0(0), x1 = FX1(0);
            glBegin(GL_TRIANGLE_STRIP);
            glColor3ub(255, 0, 0);   glVertex2f(x0, 74);
            glColor3ub(0, 255, 0);   glVertex2f(x0, 90);
            glColor3ub(0, 0, 255);   glVertex2f(x1, 74);
            glColor3ub(255, 255, 0); glVertex2f(x1, 90);
            glEnd();
        }
        {   /* cellule 1 : éventail */
            float x0 = FX0(1), x1 = FX1(1);
            glBegin(GL_TRIANGLE_FAN);
            glColor3ub(255, 0, 255);   glVertex2f(x0, 74);
            glColor3ub(0, 255, 255);   glVertex2f(x0, 90);
            glColor3ub(255, 255, 255); glVertex2f(x1, 90);
            glColor3ub(128, 128, 128); glVertex2f(x1, 74);
            glEnd();
        }
        {   /* cellule 2 : quadrilatère — le 4ᵉ sommet colore les DEUX triangles */
            float x0 = FX0(2), x1 = FX1(2);
            glBegin(GL_QUADS);
            glColor3ub(255, 0, 0);   glVertex2f(x0, 74);
            glColor3ub(0, 255, 0);   glVertex2f(x0, 90);
            glColor3ub(0, 0, 255);   glVertex2f(x1, 90);
            glColor3ub(255, 128, 0); glVertex2f(x1, 74);
            glEnd();
        }
        {   /* cellule 3 : bande de quads — un provoquant par quadrilatère */
            float x0 = FX0(3), x1 = FX1(3);
            xm = (x0 + x1) / 2;
            glBegin(GL_QUAD_STRIP);
            glColor3ub(255, 0, 255); glVertex2f(x0, 74);
            glColor3ub(255, 0, 0);   glVertex2f(x0, 90);
            glColor3ub(128, 64, 32); glVertex2f(xm, 74);
            glColor3ub(0, 255, 0);   glVertex2f(xm, 90);
            glColor3ub(64, 64, 64);  glVertex2f(x1, 74);
            glColor3ub(0, 0, 255);   glVertex2f(x1, 90);
            glEnd();
        }
        {   /* cellule 4 : polygone — c'est le PREMIER sommet qui colore tout */
            float x0 = FX0(4), x1 = FX1(4);
            xm = (x0 + x1) / 2;
            glBegin(GL_POLYGON);
            glColor3ub(255, 255, 0);   glVertex2f(x0, 76);
            glColor3ub(0, 255, 0);     glVertex2f(xm, 74);
            glColor3ub(0, 0, 255);     glVertex2f(x1, 76);
            glColor3ub(255, 0, 255);   glVertex2f(x1, 90);
            glColor3ub(255, 255, 255); glVertex2f(x0, 90);
            glEnd();
        }
        glShadeModel(GL_SMOOTH);
        /* ── bande 6 (y 92..108) : GL_CULL_FACE sur des RUBANS. Un triangle sur
              deux d'un ruban est retourné pour garder l'orientation : si les
              indices ne reproduisaient pas cette alternance, un triangle sur
              deux disparaîtrait. ── */
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);                    /* les rubans sont FACE AVANT */
        for (c = 0; c < 4; c++) {
            float x0 = FX0(c), x1 = FX1(c);
            xm = (x0 + x1) / 2;
            glBegin(GL_TRIANGLE_STRIP);
            glColor3ub(FCOL(c));
            glVertex2f(x0, 92); glVertex2f(x0, 108);
            glVertex2f(xm, 92); glVertex2f(xm, 108);
            glVertex2f(x1, 92); glVertex2f(x1, 108);
            glEnd();
        }
        glCullFace(GL_FRONT);                   /* les mêmes : tout doit disparaître */
        for (c = 4; c < 8; c++) {
            float x0 = FX0(c), x1 = FX1(c);
            xm = (x0 + x1) / 2;
            glBegin(GL_TRIANGLE_STRIP);
            glColor3ub(FCOL(c % 6));
            glVertex2f(x0, 92); glVertex2f(x0, 108);
            glVertex2f(xm, 92); glVertex2f(xm, 108);
            glVertex2f(x1, 92); glVertex2f(x1, 108);
            glEnd();
        }
        glDisable(GL_CULL_FACE);
        /* ── bande 7 (y 110..126) : MÉLANGE avec recouvrement. La fusion ne doit
              jamais réordonner : en additif le recouvrement s'ajoute, et en
              « source par-dessus » c'est le DERNIER dessiné qui gagne. ── */
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE);            /* additif */
        for (c = 0; c < 4; c++) {               /* barre rouge, x 2..78 */
            glBegin(GL_QUADS);
            glColor3ub(255, 0, 0);
            glVertex2f(FX0(c) - 2, 110); glVertex2f(FX0(c) - 2, 117);
            glVertex2f(FX1(c) + 2, 117); glVertex2f(FX1(c) + 2, 110);
            glEnd();
        }
        for (c = 2; c < 6; c++) {               /* barre bleue, x 40..120 */
            glBegin(GL_TRIANGLE_STRIP);
            glColor3ub(0, 0, 255);
            glVertex2f(FX0(c) - 2, 110); glVertex2f(FX0(c) - 2, 117);
            glVertex2f(FX1(c) + 2, 110); glVertex2f(FX1(c) + 2, 117);
            glEnd();
        }
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);   /* alpha = 1 : le dernier gagne */
        for (c = 0; c < 4; c++) {
            glBegin(GL_TRIANGLE_FAN);
            glColor4ub(255, 0, 0, 255);
            glVertex2f(FX0(c) - 2, 119); glVertex2f(FX0(c) - 2, 126);
            glVertex2f(FX1(c) + 2, 126); glVertex2f(FX1(c) + 2, 119);
            glEnd();
        }
        for (c = 2; c < 6; c++) {
            glBegin(GL_QUADS);
            glColor4ub(0, 255, 0, 255);
            glVertex2f(FX0(c) - 2, 119); glVertex2f(FX0(c) - 2, 126);
            glVertex2f(FX1(c) + 2, 126); glVertex2f(FX1(c) + 2, 119);
            glEnd();
        }
        glDisable(GL_BLEND);
        /* ── bande 8 (y 128..144) : changements d'état INTERCALÉS. Chacun coupe
              la fusion (il part en commande avant le dessin suivant) ; l'image
              doit rester celle d'un rendu sans fusion. ── */
        for (c = 0; c < 2; c++) {               /* sans rien : rouge, en place */
            glBegin(GL_TRIANGLE_STRIP);
            glColor3ub(255, 0, 0);
            glVertex2f(FX0(c), 128); glVertex2f(FX0(c), 140);
            glVertex2f(FX1(c), 128); glVertex2f(FX1(c), 140);
            glEnd();
        }
        glPushMatrix();
        glTranslatef(0, 4, 0);                  /* SET_MATRIX : coupe la fusion */
        for (c = 2; c < 4; c++) {               /* vert, décalé de 4 pixels vers le bas */
            glBegin(GL_TRIANGLE_FAN);
            glColor3ub(0, 255, 0);
            glVertex2f(FX0(c), 128); glVertex2f(FX0(c), 140);
            glVertex2f(FX1(c), 140); glVertex2f(FX1(c), 128);
            glEnd();
        }
        glPopMatrix();
        glEnable(GL_TEXTURE_2D);                /* format de sommet changé : coupe aussi */
        for (c = 4; c < 6; c++) {
            glBegin(GL_QUADS);
            glColor3ub(255, 255, 255);
            glTexCoord2f(0, 0); glVertex2f(FX0(c), 128);
            glTexCoord2f(0, 1); glVertex2f(FX0(c), 140);
            glTexCoord2f(1, 1); glVertex2f(FX1(c), 140);
            glTexCoord2f(1, 0); glVertex2f(FX1(c), 128);
            glEnd();
        }
        glDisable(GL_TEXTURE_2D);
        for (c = 6; c < 8; c++) {               /* bleu, en place */
            glBegin(GL_TRIANGLE_STRIP);
            glColor3ub(0, 0, 255);
            glVertex2f(FX0(c), 128); glVertex2f(FX0(c), 140);
            glVertex2f(FX1(c), 128); glVertex2f(FX1(c), 140);
            glEnd();
        }
        glFinish();

        {   /* pixels témoins */
            static const unsigned long sol[6] = {
                0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00, 0xFF00FF, 0x00FFFF };
            char nm[64];
            for (c = 0; c < 6; c++) {
                sprintf(nm, "ruban lisse %d", c);
                check(nm, c * 20 + 10, 10, sol[c]);
                sprintf(nm, "éventail lisse %d", c);
                check(nm, c * 20 + 10, 28, sol[(c + 2) % 6]);
                sprintf(nm, "polygone lisse %d", c);
                check(nm, c * 20 + 10, 64, sol[(c + 3) % 6]);
            }
            for (c = 0; c < 4; c++) {
                sprintf(nm, "quad lisse %d", c);
                check(nm, c * 20 + 10, 46, sol[(c + 4) % 6]);
            }
            for (c = 4; c < 8; c++) {
                sprintf(nm, "bande de quads lisse %d", c);
                check(nm, c * 20 + 6, 46, sol[(c + 1) % 6]);
                sprintf(nm, "bande de quads lisse %d (2e)", c);
                check(nm, c * 20 + 14, 46, sol[(c + 1) % 6]);
            }
            /* ombrage plat : chaque triangle prend la couleur de SON provoquant */
            check("plat ruban, 1er triangle", 5, 77, 0x0000FF);
            check("plat ruban, 2e triangle", 15, 87, 0xFFFF00);
            check("plat éventail, 1er triangle", 25, 87, 0xFFFFFF);
            check("plat éventail, 2e triangle", 35, 77, 0x808080);
            check("plat quad, moitié 0-1-2", 45, 77, 0xFF8000);
            check("plat quad, moitié 2-3", 55, 87, 0xFF8000);
            check("plat bande de quads, quad 0", 66, 82, 0x00FF00);
            check("plat bande de quads, quad 1", 74, 82, 0x0000FF);
            check("plat polygone, haut", 90, 80, 0xFFFF00);
            check("plat polygone, bas", 90, 88, 0xFFFF00);
            /* alternance d'orientation : les QUATRE triangles du ruban sont là */
            for (c = 0; c < 4; c++) {
                sprintf(nm, "cull arrière, ruban %d gauche", c);
                check(nm, c * 20 + 5, 100, sol[c]);
                sprintf(nm, "cull arrière, ruban %d droite", c);
                check(nm, c * 20 + 15, 100, sol[c]);
            }
            for (c = 4; c < 8; c++) {
                sprintf(nm, "cull avant, ruban %d éliminé", c);
                check(nm, c * 20 + 10, 100, 0x000040);
            }
            /* mélange : additif (recouvrement = somme), puis le dernier gagne */
            check("additif : rouge seul", 10, 113, 0xFF0040);
            check("additif : recouvrement", 50, 113, 0xFF00FF);
            check("additif : bleu seul", 110, 113, 0x0000FF);
            check("ordre : rouge seul", 10, 122, 0xFF0000);
            check("ordre : le dernier gagne (vert)", 50, 122, 0x00FF00);
            check("ordre : vert seul", 110, 122, 0x00FF00);
            /* coupures de la fusion par un changement d'état */
            check("avant translation : rouge en place", 10, 134, 0xFF0000);
            check("après translation : décalé (fond)", 50, 129, 0x000040);
            check("après translation : vert décalé", 50, 143, 0x00FF00);
            check("texture activée : magenta", 90, 134, 0xFF00FF);
            check("texture coupée : bleu", 130, 134, 0x0000FF);
        }
        glDeleteTextures(1, &tid);
#undef FX0
#undef FX1
    } else if (!strcmp(scene, "fill")) {
        /* Remplissage : 40 grands triangles qui se recouvrent, test de
           profondeur et mélange, 30 images. Mesure le coût par pixel. */
        int frames = 30, f, i;
        double t0 = now();
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        for (f = 0; f < frames; f++) {
            glClearColor(0.2f, 0.2f, 0.2f, 1);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glBegin(GL_TRIANGLES);
            for (i = 0; i < 40; i++) {
                float z = (i - 20) / 25.0f, o = (float)((i * 37 + f * 3) % W);
                glColor4f((i % 3) / 2.0f, (i % 5) / 4.0f, (i % 7) / 6.0f, 0.6f);
                glVertex3f(o - W, 0, z); glVertex3f(o + W, 0, z); glVertex3f(o, H, z);
            }
            glEnd();
            glFinish();
        }
        printf("fill : %d images %dx%d, 40 grands triangles : %.2f img/s\n",
               frames, W, H, frames / (now() - t0));
        /* T19 : la scène ne mesurait qu'un débit — un pilote qui jette tout
           le flux affichait le meilleur débit du dépôt et rendait 0. Les 40
           triangles mélangés laissent forcément une image riche ; le gris
           d'effacement seul (0.2, 0.2, 0.2) ne donne qu'une couleur. */
        check_cond("fill : image non uniforme (les triangles ont été dessinés)",
                   distinct_colors(8) >= 8);
        check_cond("fill : le centre n'est pas le gris d'effacement",
                   px(W / 2, H / 2) != 0x333333);
    } else if (!strcmp(scene, "sepspec")) {
        /* Couleur spéculaire séparée (OpenGL 1.2) : lumière directionnelle à
           diffuse noire et spéculaire blanche, matériau à spéculaire blanche
           (brillance 0 : le terme vaut 1 face à la lumière), texture 1×1 NOIRE
           en MODULATE. Couleur unique : (diffuse + spéculaire) × texture = noir.
           Séparée : diffuse × texture + spéculaire = blanc. */
        static const GLfloat zero[4] = { 0, 0, 0, 1 }, one[4] = { 1, 1, 1, 1 };
        static const GLfloat dir[4] = { 0, 0, 1, 0 };
        static const unsigned char black[4] = { 0, 0, 0, 255 };
        GLuint id;
        int k;
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glEnable(GL_LIGHTING);
        glEnable(GL_LIGHT0);
        glLightfv(GL_LIGHT0, GL_POSITION, dir);
        glLightfv(GL_LIGHT0, GL_AMBIENT, zero);
        glLightfv(GL_LIGHT0, GL_DIFFUSE, zero);
        glLightfv(GL_LIGHT0, GL_SPECULAR, one);
        glLightModelfv(GL_LIGHT_MODEL_AMBIENT, zero);
        glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, zero);
        glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, zero);
        glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, zero);
        glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, one);
        glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 0.0f);
        glClearColor(0.2f, 0.2f, 0.2f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        for (k = 0; k < 2; k++) {
            float x0 = k ? (float)W / 2 : 0;
            glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL,
                          k ? GL_SEPARATE_SPECULAR_COLOR : GL_SINGLE_COLOR);
            glBegin(GL_QUADS);
            glNormal3f(0, 0, 1);
            glTexCoord2f(0, 0); glVertex2f(x0, 0);
            glTexCoord2f(1, 0); glVertex2f(x0 + W / 2, 0);
            glTexCoord2f(1, 1); glVertex2f(x0 + W / 2, H);
            glTexCoord2f(0, 1); glVertex2f(x0, H);
            glEnd();
        }
        glFinish();
        check("couleur unique : noir", W / 4, H / 2, 0x000000);
        check("spéculaire séparée : blanc", 3 * W / 4, H / 2, 0xffffff);
        glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL, GL_SINGLE_COLOR);
        glDisable(GL_LIGHTING);
        glDisable(GL_LIGHT0);
        glDisable(GL_TEXTURE_2D);
    } else if (!strcmp(scene, "texlod")) {
        /* Niveaux et bornes de LOD (OpenGL 1.2) sur une texture 2D, que le rendu
           d'Apple tient aussi : chaque cas se compare à lui (job gpu) ET à la
           valeur attendue. Chaîne 4×4 rouge, 2×2 verte, 1×1 bleue ;
           NEAREST_MIPMAP_NEAREST. Un quad de 64 px grossit (λ < 0), un quad de
           2 px donne λ = 1, un quad de 1 px λ = 2. */
        static unsigned char red[16 * 4], green[4 * 4], blue[4];
        GLuint id[2];
        int i;
        for (i = 0; i < 16; i++) { red[i * 4] = 255; red[i * 4 + 3] = 255; }
        for (i = 0; i < 4; i++) { green[i * 4 + 1] = 255; green[i * 4 + 3] = 255; }
        blue[2] = 255; blue[3] = 255;
        glGenTextures(2, id);
        glBindTexture(GL_TEXTURE_2D, id[0]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, red);
        glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, green);
        glTexImage2D(GL_TEXTURE_2D, 2, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, blue);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
#define LQ(x0, y0, sz) do { glBegin(GL_QUADS); \
            glTexCoord2f(0, 0); glVertex2f(x0, y0); glTexCoord2f(1, 0); glVertex2f((x0) + (sz), y0); \
            glTexCoord2f(1, 1); glVertex2f((x0) + (sz), (y0) + (sz)); \
            glTexCoord2f(0, 1); glVertex2f(x0, (y0) + (sz)); glEnd(); } while (0)
        LQ(0, 0, 64);                                   /* grossi : niveau 0 */
        LQ(70, 0, 2);                                   /* λ = 1 : niveau 1 */
        LQ(80, 0, 1);                                   /* λ = 2 : niveau 2 */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 1);
        LQ(0, 70, 64);                                  /* grossi : niveau de base 1 */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
        LQ(90, 0, 1);                                   /* λ = 2, borné au niveau 1 */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1000);
        glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_LOD, 2.0f);
        LQ(70, 70, 64);                                 /* λ < 0 porté à 2 : niveau 2 */
        glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_LOD, -1000.0f);
        glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_LOD, 0.4f);
        LQ(100, 0, 1);                                  /* λ = 2 borné à 0,4 : niveau 0 */
        glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_LOD, 1000.0f);
        /* chaîne PARTIELLE (niveaux 0 et 1) : complète seulement avec MAX_LEVEL 1 */
        glBindTexture(GL_TEXTURE_2D, id[1]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, red);
        glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, green);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
        LQ(110, 0, 2);                                  /* λ = 1 : niveau 1 */
#undef LQ
        glFinish();
        check("grossi : niveau 0", 32, 32, 0xff0000);
        check("λ=1 : niveau 1", 70, 0, 0x00ff00);
        check("λ=2 : niveau 2", 80, 0, 0x0000ff);
        check("BASE_LEVEL 1, grossi", 32, 100, 0x00ff00);
        check("MAX_LEVEL 1 à λ=2", 90, 0, 0x00ff00);
        check("MIN_LOD 2, grossi", 100, 100, 0x0000ff);
        check("MAX_LOD 0,4 à λ=2", 100, 0, 0xff0000);
        check("chaîne partielle + MAX_LEVEL 1", 110, 0, 0x00ff00);
        glDisable(GL_TEXTURE_2D);
    } else if (!strcmp(scene, "tex3d")) {
        /* Textures 3D (OpenGL 1.2, protocole v10). Le rendu d'Apple ne les
           échantillonne pas : les valeurs attendues sont calculées depuis les
           texels, R = 30·x, G = 100·y, B = 60·z + 30 (niveau 0, 8×2×4), et la
           chaîne de mipmaps est complète (4×1×2, 2×1×1, 1×1×1). À jouer avec
           et sans POMPPC_GL_GEOM=0 : les deux chemins de géométrie. */
        static unsigned char l0[4][2][8][4], l1[2][1][4][4], l2[1][1][2][4], l3[4];
        int x, yy, z;
        GLuint id;
        for (z = 0; z < 4; z++)
            for (yy = 0; yy < 2; yy++)
                for (x = 0; x < 8; x++) {
                    l0[z][yy][x][0] = (unsigned char)(30 * x);
                    l0[z][yy][x][1] = (unsigned char)(100 * yy);
                    l0[z][yy][x][2] = (unsigned char)(60 * z + 30);
                    l0[z][yy][x][3] = 255;
                }
        for (z = 0; z < 2; z++)
            for (x = 0; x < 4; x++) {
                l1[z][0][x][0] = (unsigned char)(200 - 40 * x);
                l1[z][0][x][1] = (unsigned char)(10 + 100 * z);
                l1[z][0][x][2] = 20; l1[z][0][x][3] = 255;
            }
        memset(l2, 0x40, sizeof(l2)); memset(l3, 0x80, sizeof(l3));
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_3D, id);
        glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA, 8, 2, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, l0);
        glTexImage3D(GL_TEXTURE_3D, 1, GL_RGBA, 4, 1, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, l1);
        glTexImage3D(GL_TEXTURE_3D, 2, GL_RGBA, 2, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, l2);
        glTexImage3D(GL_TEXTURE_3D, 3, GL_RGBA, 1, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, l3);
        {
            GLint mx = 0;
            GLenum err = glGetError();
            glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &mx);
            printf("GL_MAX_3D_TEXTURE_SIZE = %d ; glTexImage3D : erreur GL 0x%x\n", mx, err);
            if (err || mx < 8)
                failures++;
        }
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_3D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
#define QUAD3(r0) do { glBegin(GL_QUADS); \
            glTexCoord3f(0, 0, r0); glVertex2f(0, 0); glTexCoord3f(1, 0, r0); glVertex2f(W, 0); \
            glTexCoord3f(1, 1, r0); glVertex2f(W, H); glTexCoord3f(0, 1, r0); glVertex2f(0, H); \
            glEnd(); glFinish(); } while (0)
        /* centre du texel (x, y) de la tranche : pixel (W·(x+½)/8, H·(y+½)/2) */
#define TX(xx) ((int)(W * ((xx) + 0.5f) / 8))
#define TY(yv) ((int)(H * ((yv) + 0.5f) / 2))
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        QUAD3(0.3f);                            /* tranche 1 : B = 90 */
        check("r=0,3 texel (3,0,1)", TX(3), TY(0), 0x5a005a);
        check("r=0,3 texel (5,1,1)", TX(5), TY(1), 0x96645a);
        QUAD3(0.9f);                            /* tranche 3 : B = 210 */
        check("r=0,9 texel (0,1,3)", TX(0), TY(1), 0x0064d2);
        check("r=0,9 texel (7,0,3)", TX(7), TY(0), 0xd200d2);
        QUAD3(1.3f);                            /* REPEAT : 5,2 → tranche 1 */
        check("REPEAT r=1,3 → tranche 1", TX(2), TY(0), 0x3c005a);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        QUAD3(1.3f);                            /* CLAMP_TO_EDGE : tranche 3 */
        check("CLAMP_TO_EDGE r=1,3 → tranche 3", TX(2), TY(0), 0x3c00d2);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        QUAD3(0.5f);                            /* entre les tranches 1 et 2 : B = 120 */
        {
            unsigned long c = px(TX(4), TY(0));
            int b = (int)(c & 255), r = (int)(c >> 16);
            printf("  %s %-28s (%3d,%3d) = %06lx\n",
                   (b >= 118 && b <= 122 && r >= 116 && r <= 124) ? "ok  " : "FAIL",
                   "linéaire entre tranches 1-2", TX(4), TY(0), c);
            if (!(b >= 118 && b <= 122 && r >= 116 && r <= 124))
                failures++;
        }
        /* mipmaps : un quad de 4×1 pixels couvrant la texture → λ = 1, niveau 1
           (4×1×2), r = 0,3 → tranche 0 : texel x → (200 − 40x, 10, 20) */
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_QUADS);
        glTexCoord3f(0, 0, 0.3f); glVertex2f(0, 0); glTexCoord3f(1, 0, 0.3f); glVertex2f(4, 0);
        glTexCoord3f(1, 1, 0.3f); glVertex2f(4, 1); glTexCoord3f(0, 1, 0.3f); glVertex2f(0, 1);
        glEnd();
        glFinish();
        check("mipmap niveau 1, texel 0", 0, 0, 0xc80a14);
        check("mipmap niveau 1, texel 2", 2, 0, 0x780a14);
#undef QUAD3
#undef TX
#undef TY
        glDisable(GL_TEXTURE_3D);
    } else if (!strcmp(scene, "tex13")) {
        /* Répétitions et compression d'OpenGL 1.3/1.4, relayées à l'hôte v10 :
           GL_CLAMP_TO_BORDER et GL_CLAMP avec la couleur de bordure,
           GL_MIRRORED_REPEAT, S3TC (DXT1, DXT1 à alpha, DXT3, DXT5, mipmaps,
           sous-image, carte de cube, format générique compressé par GLEngine).
           Chaque cas est un carré de 16 px à coordonnée de texture CONSTANTE
           (le texel échantillonné est exact), sauf les mipmaps. Valeurs
           attendues : la règle d'OpenGL, et pour les couleurs interpolées de
           S3TC, l'arrondi du décodeur de l'hôte (qgpu-core.c, dxt_block),
           choisi exact quand c'est possible. Le rendu d'Apple échoue presque
           partout : il ignore la bordure et le miroir, et ne décode pas S3TC
           reçu par glCompressedTexImage2D. */
        typedef void (*cti_f)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei,
                              const GLvoid *);
        typedef void (*ctsi_f)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum,
                               GLsizei, const GLvoid *);
        cti_f cti = (cti_f)gl_sym("glCompressedTexImage2D", "glCompressedTexImage2DARB");
        ctsi_f ctsi = (ctsi_f)gl_sym("glCompressedTexSubImage2D", "glCompressedTexSubImage2DARB");
        static const GLfloat bc[4] = { 0.2f, 0.6f, 1.0f, 1.0f };      /* → 3399ff */
        static const unsigned char q4[2 * 2 * 4] = { 255, 0, 0, 255,  0, 255, 0, 255,
                                                     0, 0, 255, 255,  255, 255, 255, 255 };
        static const unsigned char wh[4] = { 255, 255, 255, 255 };
        static const unsigned char rb[2 * 4] = { 255, 0, 0, 255,  0, 0, 255, 255 };
        /* DXT1, c0 rouge > c1 bleu : quatre couleurs, texels 0,1,2,3 par ligne */
        static const unsigned char d1[8] = { 0x00, 0xF8, 0x1F, 0x00, 0xE4, 0xE4, 0xE4, 0xE4 };
        /* DXT1 à alpha, c0 (r5 = 4) < c1 (r5 = 28) : trois couleurs + transparent */
        static const unsigned char d1a[8] = { 0x00, 0x20, 0x00, 0xE0, 0xE4, 0xE4, 0xE4, 0xE4 };
        /* DXT3 blanc, alphas 15, 0, 8, 3 par ligne */
        static const unsigned char d3[16] = { 0x0F, 0x38, 0x0F, 0x38, 0x0F, 0x38, 0x0F, 0x38,
                                              0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0 };
        /* DXT5 blanc, a0 = 252 > a1 = 0, codes 0, 1, 2, 7 par ligne */
        static const unsigned char d5[16] = { 0xFC, 0x00, 0x88, 0x8E, 0xE8, 0x88, 0x8E, 0xE8,
                                              0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0 };
        static unsigned char mip[4][4 * 8], blk[8], mag[4 * 4 * 3];
        static const unsigned short mipc[4] = { 0xF800, 0x07E0, 0x001F, 0xFFFF };
        GLuint id[13];
        int i, l;
        if (!cti || !ctsi) {
            printf("  glCompressedTexImage2D absent\n");
            return 1;
        }
        glGenTextures(13, id);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
#define CQ(x0, y0, s, t) do { glBegin(GL_QUADS); glTexCoord2f(s, t); \
            glVertex2f(x0, y0); glVertex2f((x0) + 16, y0); \
            glVertex2f((x0) + 16, (y0) + 16); glVertex2f(x0, (y0) + 16); glEnd(); } while (0)
#define T2(k, filt, wrap) do { glBindTexture(GL_TEXTURE_2D, id[k]); \
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt); \
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt); \
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap); \
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap); \
            glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, bc); } while (0)
        /* ── rangée 0 : bordure et miroir ── */
        T2(0, GL_NEAREST, 0x812D);                          /* CLAMP_TO_BORDER */
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, q4);
        CQ(0, 0, -0.5f, 0.25f);
        CQ(20, 0, 0.25f, 0.25f);
        T2(1, GL_LINEAR, 0x812D);                           /* 1×1 blanc, linéaire */
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, wh);
        CQ(40, 0, 0.0f, 0.5f);
        T2(2, GL_LINEAR, GL_CLAMP);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, wh);
        CQ(60, 0, 0.0f, 0.5f);
        T2(3, GL_LINEAR, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, wh);
        CQ(80, 0, 0.0f, 0.5f);
        T2(4, GL_NEAREST, 0x8370);                          /* MIRRORED_REPEAT */
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, rb);
        CQ(100, 0, 1.25f, 0.5f);
        CQ(120, 0, -0.25f, 0.5f);
        CQ(140, 0, 2.25f, 0.5f);
        printf("  [tex13] rangée 1\n");
        /* ── rangée 1 : DXT1 quatre couleurs ; DXT1 à alpha, test d'alpha ── */
        T2(5, GL_NEAREST, GL_REPEAT);
        cti(GL_TEXTURE_2D, 0, 0x83F0, 4, 4, 0, 8, d1);
        for (i = 0; i < 4; i++)
            CQ(20 * i, 40, (i + 0.5f) / 4, 0.5f);
        glDisable(GL_TEXTURE_2D);
        glColor3ub(0x40, 0x40, 0x40);
        glRecti(80, 40, 156, 56);                           /* fond des cas 1.4–1.7 */
        glColor3ub(255, 255, 255);
        glEnable(GL_TEXTURE_2D);
        T2(6, GL_NEAREST, GL_REPEAT);
        cti(GL_TEXTURE_2D, 0, 0x83F1, 4, 4, 0, 8, d1a);
        glEnable(GL_ALPHA_TEST);
        glAlphaFunc(GL_GREATER, 0.5f);
        for (i = 0; i < 4; i++)
            CQ(80 + 20 * i, 40, (i + 0.5f) / 4, 0.5f);
        glDisable(GL_ALPHA_TEST);
        printf("  [tex13] rangée 2\n");
        /* ── rangée 2 : DXT3 et DXT5 blancs, mélangés sur le noir ── */
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        T2(7, GL_NEAREST, GL_REPEAT);
        cti(GL_TEXTURE_2D, 0, 0x83F2, 4, 4, 0, 16, d3);
        for (i = 0; i < 4; i++)
            CQ(20 * i, 80, (i + 0.5f) / 4, 0.5f);
        T2(8, GL_NEAREST, GL_REPEAT);
        cti(GL_TEXTURE_2D, 0, 0x83F3, 4, 4, 0, 16, d5);
        for (i = 0; i < 4; i++)
            CQ(80 + 20 * i, 80, (i + 0.5f) / 4, 0.5f);
        glDisable(GL_BLEND);
        printf("  [tex13] rangée 3\n");
        /* ── rangée 3 : mipmaps DXT1 8×8 rouge, 4×4 vert, 2×2 bleu, 1×1 blanc ── */
        for (l = 0; l < 4; l++)
            for (i = 0; i < 4; i++) {
                mip[l][i * 8 + 0] = mip[l][i * 8 + 2] = (unsigned char)(mipc[l] & 0xFF);
                mip[l][i * 8 + 1] = mip[l][i * 8 + 3] = (unsigned char)(mipc[l] >> 8);
            }
        T2(9, GL_NEAREST, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        for (l = 0; l < 4; l++)
            cti(GL_TEXTURE_2D, l, 0x83F0, 8 >> l, 8 >> l, 0, l ? 8 : 32, mip[l]);
        if (getenv("TEX13_STEP")) { glFinish(); printf("  [tex13] mips chargées\n"); }
#define LQ(x0, y0, sz) do { glBegin(GL_QUADS); \
            glTexCoord2f(0, 0); glVertex2f(x0, y0); glTexCoord2f(1, 0); glVertex2f((x0) + (sz), y0); \
            glTexCoord2f(1, 1); glVertex2f((x0) + (sz), (y0) + (sz)); \
            glTexCoord2f(0, 1); glVertex2f(x0, (y0) + (sz)); glEnd(); } while (0)
        LQ(0, 120, 16);                                     /* grossi : niveau 0 */
        LQ(20, 120, 4);                                     /* λ = 1 */
        LQ(40, 120, 2);                                     /* λ = 2 */
        LQ(60, 120, 1);                                     /* λ = 3 */
#undef LQ
        if (getenv("TEX13_STEP")) { glFinish(); printf("  [tex13] mips dessinées\n"); }
        /* format générique : GLEngine compresse lui-même (DXT1) */
        for (i = 0; i < 16; i++) {
            mag[i * 3] = 255; mag[i * 3 + 1] = 0; mag[i * 3 + 2] = 255;
        }
        T2(10, GL_NEAREST, GL_REPEAT);
        glTexImage2D(GL_TEXTURE_2D, 0, 0x84ED /* COMPRESSED_RGB */, 4, 4, 0, GL_RGB,
                     GL_UNSIGNED_BYTE, mag);
        CQ(80, 120, 0.5f, 0.5f);
        if (getenv("TEX13_STEP")) { glFinish(); printf("  [tex13] générique dessinée\n"); }
        /* sous-image compressée : 8×8 rouge, bloc (4,0) remplacé par du bleu */
        T2(11, GL_NEAREST, GL_REPEAT);
        cti(GL_TEXTURE_2D, 0, 0x83F0, 8, 8, 0, 32, mip[0]);
        CQ(100, 120, 5.5f / 8, 1.5f / 8);                   /* dessiné AVANT : rouge */
        glFinish();
        blk[0] = 0x1F; blk[1] = 0x00; blk[2] = 0x1F; blk[3] = 0x00;
        ctsi(GL_TEXTURE_2D, 0, 4, 0, 4, 4, 0x83F0, 8, blk);
        CQ(120, 120, 5.5f / 8, 1.5f / 8);
        CQ(140, 120, 1.5f / 8, 1.5f / 8);
        glDisable(GL_TEXTURE_2D);
        printf("  [tex13] rangée 4\n");
        /* ── rangée 4 : carte de cube DXT1, face +X rouge, les autres bleues ── */
        glBindTexture(GL_TEXTURE_CUBE_MAP, id[12]);
        for (i = 0; i < 6; i++) {
            unsigned short c = i ? 0x001F : 0xF800;
            blk[0] = blk[2] = (unsigned char)(c & 0xFF);
            blk[1] = blk[3] = (unsigned char)(c >> 8);
            cti(0x8515 + i, 0, 0x83F0, 4, 4, 0, 8, blk);
        }
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_CUBE_MAP);
        glBegin(GL_QUADS);
        glTexCoord3f(1, 0.1f, 0.2f);
        glVertex2f(0, 160); glVertex2f(16, 160); glVertex2f(16, 176); glVertex2f(0, 176);
        glTexCoord3f(0.1f, 0.2f, 1);
        glVertex2f(20, 160); glVertex2f(36, 160); glVertex2f(36, 176); glVertex2f(20, 176);
        glEnd();
        glDisable(GL_TEXTURE_CUBE_MAP);
#undef CQ
#undef T2
        glFinish();
        printf("  erreur GL 0x%x\n", glGetError());
        check("CLAMP_TO_BORDER : bordure", 8, 8, 0x3399ff);
        check("CLAMP_TO_BORDER : dedans", 28, 8, 0xff0000);
        check("TO_BORDER linéaire au bord", 48, 8, 0x99ccff);
        check("GL_CLAMP linéaire au bord", 68, 8, 0x99ccff);
        check("CLAMP_TO_EDGE (témoin)", 88, 8, 0xffffff);
        check("MIRRORED s=1,25", 108, 8, 0x0000ff);
        check("MIRRORED s=-0,25", 128, 8, 0xff0000);
        check("MIRRORED s=2,25", 148, 8, 0xff0000);
        check("DXT1 texel 0", 8, 48, 0xff0000);
        check("DXT1 texel 1", 28, 48, 0x0000ff);
        check("DXT1 texel 2 (2/3)", 48, 48, 0xaa0055);
        check("DXT1 texel 3 (1/3)", 68, 48, 0x5500aa);
        check("DXT1A texel 0", 88, 48, 0x210000);
        check("DXT1A texel 1", 108, 48, 0xe70000);
        check("DXT1A texel 2 (1/2)", 128, 48, 0x840000);
        check("DXT1A texel 3 transparent", 148, 48, 0x404040);
        check("DXT3 alpha 15", 8, 88, 0xffffff);
        check("DXT3 alpha 0", 28, 88, 0x000000);
        check("DXT3 alpha 8", 48, 88, 0x888888);
        check("DXT3 alpha 3", 68, 88, 0x333333);
        check("DXT5 alpha a0", 88, 88, 0xfcfcfc);
        check("DXT5 alpha a1", 108, 88, 0x000000);
        check("DXT5 alpha code 2", 128, 88, 0xd8d8d8);
        check("DXT5 alpha code 7", 148, 88, 0x242424);
        check("DXT1 mip grossi : niveau 0", 8, 128, 0xff0000);
        check("DXT1 mip λ=1 : 4×4", 20, 120, 0x00ff00);
        check("DXT1 mip λ=2 : 2×2", 40, 120, 0x0000ff);
        check("DXT1 mip λ=3 : 1×1", 60, 120, 0xffffff);
        check("COMPRESSED_RGB générique", 88, 128, 0xff00ff);
        check("sous-image : avant", 108, 128, 0xff0000);
        check("sous-image : après", 128, 128, 0x0000ff);
        check("sous-image : bloc intact", 148, 128, 0xff0000);
        check("cube DXT1 face +X", 8, 168, 0xff0000);
        check("cube DXT1 face +Z", 28, 168, 0x0000ff);
    } else if (!strcmp(scene, "cube")) {
        /* Cartes de cube (OpenGL 1.3, protocole v10). Le rendu d'Apple ne les
           tient pas : valeurs attendues de la table 3.21 d'OpenGL, dont le GPU
           hôte a déjà confirmé l'orientation (run_v10 (e)). Texture A : une
           couleur par face ; texture B : face +X à quatre texels distincts. */
        static const unsigned long fc[6] = { 0xff0000, 0x00ff00, 0x0000ff,
                                             0xffff00, 0xff00ff, 0x00ffff };
        static const float dir[6][3] = { { 1, .1f, .2f }, { -1, .2f, .1f }, { .1f, 1, .2f },
                                         { .2f, -1, .1f }, { .1f, .2f, 1 }, { .2f, .1f, -1 } };
        static const unsigned long px4[4] = { 0xff0000, 0x00ff00, 0x0000ff, 0xffffff };
        unsigned char face[4 * 4];
        GLuint id[2];
        int f, i, k;
        glGenTextures(2, id);
        for (k = 0; k < 2; k++) {
            glBindTexture(GL_TEXTURE_CUBE_MAP, id[k]);
            for (f = 0; f < 6; f++) {
                for (i = 0; i < 4; i++) {
                    unsigned long c = k ? (f ? 0 : px4[i]) : fc[f];
                    face[i * 4] = (unsigned char)(c >> 16);
                    face[i * 4 + 1] = (unsigned char)(c >> 8);
                    face[i * 4 + 2] = (unsigned char)c;
                    face[i * 4 + 3] = 255;
                }
                glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, face);
            }
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        {
            GLint mx = 0;
            GLenum err = glGetError();
            glGetIntegerv(GL_MAX_CUBE_MAP_TEXTURE_SIZE, &mx);
            printf("GL_MAX_CUBE_MAP_TEXTURE_SIZE = %d ; faces : erreur GL 0x%x\n", mx, err);
            if (err || mx < 2)
                failures++;
        }
        glEnable(GL_TEXTURE_CUBE_MAP);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glClearColor(0, 0, 0, 1);
#define BAND(y0, y1, dx, dy, dz) do { glBegin(GL_QUADS); \
            glTexCoord3f(dx, dy, dz); glVertex2f(0, y0); glTexCoord3f(dx, dy, dz); glVertex2f(W, y0); \
            glTexCoord3f(dx, dy, dz); glVertex2f(W, y1); glTexCoord3f(dx, dy, dz); glVertex2f(0, y1); \
            glEnd(); } while (0)
        glBindTexture(GL_TEXTURE_CUBE_MAP, id[0]);
        glClear(GL_COLOR_BUFFER_BIT);
        for (f = 0; f < 6; f++)
            BAND(H * f / 6.0f, H * (f + 1) / 6.0f, dir[f][0], dir[f][1], dir[f][2]);
        glFinish();
        {
            static const char *nm[6] = { "face +X", "face -X", "face +Y", "face -Y",
                                         "face +Z", "face -Z" };
            for (f = 0; f < 6; f++)
                check(nm[f], W / 2, (int)(H * (f + 0.5f) / 6), fc[f]);
        }
        glBindTexture(GL_TEXTURE_CUBE_MAP, id[1]);
        glClear(GL_COLOR_BUFFER_BIT);
        BAND(0, H / 4.0f, 1, 0.5f, 0.5f);
        BAND(H / 4.0f, H / 2.0f, 1, 0.5f, -0.5f);
        BAND(H / 2.0f, 3 * H / 4.0f, 1, -0.5f, 0.5f);
        BAND(3 * H / 4.0f, H, 1, -0.5f, -0.5f);
        glFinish();
        check("orientation +X : (0,0)", W / 2, H / 8, 0xff0000);
        check("orientation +X : (1,0)", W / 2, 3 * H / 8, 0x00ff00);
        check("orientation +X : (0,1)", W / 2, 5 * H / 8, 0x0000ff);
        check("orientation +X : (1,1)", W / 2, 7 * H / 8, 0xffffff);
#undef BAND
        /* génération GL_NORMAL_MAP : normale −X → face −X (verte) */
        glBindTexture(GL_TEXTURE_CUBE_MAP, id[0]);
        glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP_ARB);
        glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP_ARB);
        glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP_ARB);
        glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T); glEnable(GL_TEXTURE_GEN_R);
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_QUADS);
        glNormal3f(-1, 0, 0);
        glVertex2f(0, 0); glVertex2f(W, 0); glVertex2f(W, H); glVertex2f(0, H);
        glEnd();
        glFinish();
        check("GL_NORMAL_MAP, normale -X", W / 2, H / 2, 0x00ff00);
        /* génération GL_REFLECTION_MAP : oeil en (x, y, 0) avec x ≫ y, normale
           +X → r = u − 2n(n·u) = (−x, y, 0)/|u| : face −X (verte). NORMAL_MAP
           ou la position seule donneraient +X (rouge). */
        glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, 0x8512 /* REFLECTION_MAP */);
        glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, 0x8512);
        glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, 0x8512);
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_QUADS);
        glNormal3f(1, 0, 0);
        glVertex2f(W * 0.75f, 0); glVertex2f(W, 0);
        glVertex2f(W, H / 16.0f); glVertex2f(W * 0.75f, H / 16.0f);
        glEnd();
        glFinish();
        check("GL_REFLECTION_MAP, normale +X", W * 7 / 8, H / 32, 0x00ff00);
        glDisable(GL_TEXTURE_GEN_S); glDisable(GL_TEXTURE_GEN_T); glDisable(GL_TEXTURE_GEN_R);
        glDisable(GL_TEXTURE_CUBE_MAP);
    } else if (!strcmp(scene, "tex14")) {
        /* OpenGL 1.4 au pixel (docs/re/opengl-1.4.md) : couleur secondaire,
           biais de LOD de texture et d'unité, textures de profondeur et
           comparaison d'ombre, stencil à enveloppement (GLTEST_STENCIL=1),
           sources croisées (crossbar). Valeurs choisies exactes sur 8 bits.
           À jouer avec et sans POMPPC_GL_GEOM=0 (les deux chemins). */
        typedef void (*sc3_f)(GLfloat, GLfloat, GLfloat);
        typedef void (*scp_f)(GLint, GLenum, GLsizei, const GLvoid *);
        typedef void (*at_f)(GLenum);
        sc3_f sc3 = (sc3_f)gl_sym("glSecondaryColor3f", "glSecondaryColor3fEXT");
        scp_f scp = (scp_f)gl_sym("glSecondaryColorPointer", "glSecondaryColorPointerEXT");
        at_f at = (at_f)gl_sym("glActiveTexture", "glActiveTextureARB");
        static const unsigned char blk[4] = { 0, 0, 0, 255 };
        static const unsigned char red[4] = { 255, 0, 0, 255 };
        static const unsigned char grn[4] = { 0, 255, 0, 255 };
        static const unsigned char cyn[4] = { 153, 255, 255, 255 };
        static unsigned char m0[4 * 4 * 4], m1[2 * 2 * 4], m2[4];
        static const GLfloat dz[4] = { 0.2f, 0.4f, 0.6f, 0.8f };
        static const GLfloat one[4] = { 1, 1, 1, 1 }, amb[4] = { 0.2f, 0.2f, 0.2f, 1 };
        static const GLfloat zero[4] = { 0, 0, 0, 1 };
        GLfloat vx[4 * 2], sec[4 * 3], mx = -1;
        GLint sbits = 0;
        GLuint id[6];
        int i;
        if (!sc3 || !scp || !at) {
            printf("  points d'entrée 1.4 absents\n");
            return 1;
        }
        for (i = 0; i < 16; i++) { m0[i * 4] = 255; m0[i * 4 + 3] = 255; }
        for (i = 0; i < 4; i++) { m1[i * 4 + 1] = 255; m1[i * 4 + 3] = 255; }
        m2[2] = 255; m2[3] = 255;
        glGenTextures(6, id);
        glClearColor(0, 0, 0, 1);
        glClearStencil(0);
        glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
#define SQ(x0, y0) glRecti(x0, y0, (x0) + 16, (y0) + 16)
#define TQ(x0, y0, s, t, r) do { glBegin(GL_QUADS); glTexCoord3f(s, t, r); \
            glVertex2f(x0, y0); glVertex2f((x0) + 16, y0); \
            glVertex2f((x0) + 16, (y0) + 16); glVertex2f(x0, (y0) + 16); glEnd(); } while (0)
#define LQ(x0, y0, sz) do { glBegin(GL_QUADS); \
            glTexCoord2f(0, 0); glVertex2f(x0, y0); glTexCoord2f(1, 0); glVertex2f((x0) + (sz), y0); \
            glTexCoord2f(1, 1); glVertex2f((x0) + (sz), (y0) + (sz)); \
            glTexCoord2f(0, 1); glVertex2f(x0, (y0) + (sz)); glEnd(); } while (0)
        /* ── rangée 0 : couleur secondaire ── */
        glEnable(0x8458 /* GL_COLOR_SUM */);
        glColor3f(0, 0.4f, 0);
        sc3(0.6f, 0, 0);
        SQ(0, 0);                                           /* valeur courante */
        for (i = 0; i < 4; i++) {
            sec[i * 3] = 0.2f; sec[i * 3 + 1] = 0; sec[i * 3 + 2] = 0.4f;
        }
        vx[0] = 20; vx[1] = 0; vx[2] = 36; vx[3] = 0; vx[4] = 36; vx[5] = 16; vx[6] = 20; vx[7] = 16;
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(0x845E /* SECONDARY_COLOR_ARRAY */);
        glVertexPointer(2, GL_FLOAT, 0, vx);
        scp(3, GL_FLOAT, 0, sec);
        glDrawArrays(GL_QUADS, 0, 4);                       /* tableau */
        glDisableClientState(0x845E);
        glDisableClientState(GL_VERTEX_ARRAY);
        glBindTexture(GL_TEXTURE_2D, id[0]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, blk);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glColor3f(1, 1, 1);
        sc3(0.2f, 0.4f, 0.6f);
        TQ(40, 0, 0.5f, 0.5f, 0);                           /* après la texture */
        glDisable(GL_TEXTURE_2D);
        glDisable(0x8458);
        glColor3f(0, 0.4f, 0);
        sc3(0.6f, 0, 0);
        SQ(60, 0);                                          /* COLOR_SUM coupée */
        glEnable(0x8458);
        glEnable(GL_LIGHTING);
        glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
        glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, one);
        glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, zero);
        glNormal3f(0, 0, 1);
        SQ(80, 0);                                          /* éclairée : ignorée */
        glDisable(GL_LIGHTING);
        glDisable(0x8458);
        sc3(0, 0, 0);
        /* ── rangée 1 : biais de LOD (chaîne 4×4 rouge, 2×2 verte, 1×1 bleue) ── */
        glBindTexture(GL_TEXTURE_2D, id[1]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        glTexImage2D(GL_TEXTURE_2D, 2, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, m2);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glGetFloatv(0x84FD /* MAX_TEXTURE_LOD_BIAS */, &mx);
        LQ(0, 40, 4);                                       /* λ = 0 : niveau 0 */
        glTexParameterf(GL_TEXTURE_2D, 0x8501, 1.0f);
        LQ(20, 40, 4);                                      /* +1 texture */
        glTexParameterf(GL_TEXTURE_2D, 0x8501, 0.0f);
        glTexEnvf(0x8500, 0x8501, 2.0f);
        LQ(40, 40, 4);                                      /* +2 unité */
        glTexParameterf(GL_TEXTURE_2D, 0x8501, 1.0f);
        glTexEnvf(0x8500, 0x8501, 1.0f);
        LQ(60, 40, 4);                                      /* +1 +1 */
        glTexEnvf(0x8500, 0x8501, 0.0f);
        glTexParameterf(GL_TEXTURE_2D, 0x8501, -1.0f);
        LQ(80, 40, 2);                                      /* λ = 1, −1 texture */
        glTexParameterf(GL_TEXTURE_2D, 0x8501, 0.0f);
        glTexEnvf(0x8500, 0x8501, -2.0f);
        LQ(100, 40, 1);                                     /* λ = 2, −2 unité */
        glTexEnvf(0x8500, 0x8501, 0.0f);
        LQ(120, 40, 1);                                     /* λ = 2, sans biais */
        /* ── rangée 2 : texture de profondeur 2×2 : 0,2 0,4 / 0,6 0,8 ── */
        glBindTexture(GL_TEXTURE_2D, id[2]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, 2, 2, 0, GL_DEPTH_COMPONENT,
                     GL_FLOAT, dz);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        TQ(0, 80, 0.25f, 0.25f, 0.5f);                      /* D = 0,2 en luminance */
        TQ(20, 80, 0.75f, 0.75f, 0.5f);                     /* D = 0,8 */
        glTexParameteri(GL_TEXTURE_2D, 0x884C, 0x884E);     /* COMPARE_R_TO_TEXTURE */
        TQ(40, 80, 0.25f, 0.25f, 0.5f);                     /* 0,5 ≤ 0,2 : 0 */
        TQ(60, 80, 0.25f, 0.75f, 0.5f);                     /* 0,5 ≤ 0,6 : 1 */
        glTexParameteri(GL_TEXTURE_2D, 0x884D, GL_GEQUAL);
        TQ(80, 80, 0.25f, 0.25f, 0.5f);                     /* 0,5 ≥ 0,2 : 1 */
        glTexParameteri(GL_TEXTURE_2D, 0x884D, GL_LEQUAL);
        glTexParameteri(GL_TEXTURE_2D, 0x884C, GL_NONE);
        glTexParameteri(GL_TEXTURE_2D, 0x884B, GL_ALPHA);   /* DEPTH_TEXTURE_MODE */
        glEnable(GL_ALPHA_TEST);
        glAlphaFunc(GL_GREATER, 0.7f);
        glColor3f(0, 0, 1);
        TQ(100, 80, 0.75f, 0.75f, 0.5f);                    /* A = 0,8 : passe, bleu */
        TQ(120, 80, 0.25f, 0.25f, 0.5f);                    /* A = 0,2 : rejeté */
        glDisable(GL_ALPHA_TEST);
        glColor3f(1, 1, 1);
        glTexParameteri(GL_TEXTURE_2D, 0x884B, GL_INTENSITY);
        glTexParameteri(GL_TEXTURE_2D, 0x884C, 0x884E);
        TQ(140, 80, 0.25f, 0.75f, 0.5f);                    /* I = (0,5 ≤ 0,6) = 1 */
        glDisable(GL_TEXTURE_2D);
        /* ── rangée 3 : stencil à enveloppement ── */
        glGetIntegerv(GL_STENCIL_BITS, &sbits);
        if (sbits >= 8) {
            glEnable(GL_STENCIL_TEST);
            glColorMask(0, 0, 0, 0);
            glStencilFunc(GL_ALWAYS, 0, 0xFF);
            glStencilOp(GL_KEEP, GL_KEEP, 0x8508 /* DECR_WRAP */);
            SQ(0, 120);                                     /* 0 → 255 */
            glStencilFunc(GL_ALWAYS, 255, 0xFF);
            glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
            SQ(20, 120);
            glStencilOp(GL_KEEP, GL_KEEP, 0x8507 /* INCR_WRAP */);
            SQ(20, 120);                                    /* 255 → 0 */
            glColorMask(1, 1, 1, 1);
            glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
            glStencilFunc(GL_EQUAL, 255, 0xFF);
            glColor3f(1, 0, 0);
            SQ(0, 120);
            glStencilFunc(GL_EQUAL, 0, 0xFF);
            glColor3f(0, 1, 0);
            SQ(20, 120);
            glDisable(GL_STENCIL_TEST);
        }
        /* ── rangée 4 : crossbar ── */
        at(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, id[4]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, grn);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, 0x8570 /* COMBINE */);
        glTexEnvi(GL_TEXTURE_ENV, 0x8571 /* COMBINE_RGB */, GL_REPLACE);
        glTexEnvi(GL_TEXTURE_ENV, 0x8580 /* SOURCE0_RGB */, 0x8578 /* PREVIOUS */);
        at(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, id[3]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, red);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, 0x8570);
        glTexEnvi(GL_TEXTURE_ENV, 0x8571, GL_REPLACE);
        glTexEnvi(GL_TEXTURE_ENV, 0x8580, GL_TEXTURE1);
        TQ(0, 160, 0.5f, 0.5f, 0);                          /* unité 0 lit l'unité 1 */
        at(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, id[5]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, cyn);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        at(GL_TEXTURE0);
        glTexEnvi(GL_TEXTURE_ENV, 0x8571, GL_MODULATE);
        glTexEnvi(GL_TEXTURE_ENV, 0x8580, GL_TEXTURE0);
        glTexEnvi(GL_TEXTURE_ENV, 0x8581 /* SOURCE1_RGB */, GL_TEXTURE1);
        TQ(20, 160, 0.5f, 0.5f, 0);                         /* rouge × (0,6 1 1) */
        glTexEnvi(GL_TEXTURE_ENV, 0x8581, 0x8578);
        glTexEnvi(GL_TEXTURE_ENV, 0x8580, GL_TEXTURE);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        at(GL_TEXTURE1);
        glDisable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        at(GL_TEXTURE0);
        glDisable(GL_TEXTURE_2D);
        /* ── rangée 5 : paramètres de point, mélange au carré, glMultiDrawArrays ── */
        {
            typedef void (*ppf_f)(GLenum, GLfloat);
            typedef void (*ppfv_f)(GLenum, const GLfloat *);
            typedef void (*mda_f)(GLenum, const GLint *, const GLsizei *, GLsizei);
            ppf_f ppf = (ppf_f)gl_sym("glPointParameterf", "glPointParameterfARB");
            ppfv_f ppfv = (ppfv_f)gl_sym("glPointParameterfv", "glPointParameterfvARB");
            mda_f mda = (mda_f)gl_sym("glMultiDrawArrays", "glMultiDrawArraysEXT");
            /* œil = fenêtre (modèle-vue identité) : le point en (120, 160) est à
               d = 200 ; c = 1/10000 → facteur sqrt(1/4) = 1/2 */
            static const GLfloat att[3] = { 0, 0, 1.0f / 10000.0f };
            static const GLfloat att1[3] = { 1, 0, 0 };
            static GLfloat mv[8 * 2];
            static const GLint first[2] = { 0, 4 };
            static const GLsizei cnt[2] = { 4, 4 };
            glColor3f(1, 1, 1);
            glPointSize(16);
            if (ppfv) ppfv(0x8129 /* POINT_DISTANCE_ATTENUATION */, att);
            glBegin(GL_POINTS); glVertex2f(120, 160); glEnd();     /* taille 8 */
            if (ppf) ppf(0x8127 /* POINT_SIZE_MAX */, 4.0f);
            glBegin(GL_POINTS); glVertex2f(160, 120); glEnd();     /* 8 borné à 4 */
            if (ppf) ppf(0x8127, 64.0f);
            if (ppf) ppf(0x8126 /* POINT_SIZE_MIN */, 12.0f);
            glBegin(GL_POINTS); glVertex2f(200, 80); glEnd();      /* d≈216 : porté à 12 */
            if (ppf) ppf(0x8126, 0.0f);
            if (ppfv) ppfv(0x8129, att1);
            glPointSize(1);
            /* mélange au carré (1.4) : source 0,8 → 0,64 ; destination 0,8 → 0,64 */
            glColor3f(0.8f, 0.8f, 0.8f);
            SQ(180, 160);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_COLOR, GL_ZERO);
            glColor3f(0.8f, 0.8f, 0.8f);
            SQ(160, 160);                                   /* 0,8 × 0,8 */
            glBlendFunc(GL_ZERO, GL_DST_COLOR);
            SQ(180, 160);                                   /* fond 0,8 × 0,8 */
            glBlendFunc(GL_ONE, GL_ZERO);
            glDisable(GL_BLEND);
            /* glMultiDrawArrays : deux carrés d'un appel */
            for (i = 0; i < 2; i++) {
                float x0 = 200 + 20 * i;
                mv[i * 8 + 0] = x0; mv[i * 8 + 1] = 160; mv[i * 8 + 2] = x0 + 16;
                mv[i * 8 + 3] = 160; mv[i * 8 + 4] = x0 + 16; mv[i * 8 + 5] = 176;
                mv[i * 8 + 6] = x0; mv[i * 8 + 7] = 176;
            }
            glColor3f(1, 0, 1);
            glEnableClientState(GL_VERTEX_ARRAY);
            glVertexPointer(2, GL_FLOAT, 0, mv);
            if (mda) mda(GL_QUADS, first, cnt, 2);
            glDisableClientState(GL_VERTEX_ARRAY);
            glColor3f(1, 1, 1);
        }
#undef SQ
#undef TQ
#undef LQ
        glFinish();
        printf("  erreur GL 0x%x, GL_MAX_TEXTURE_LOD_BIAS = %g, stencil %d bits\n",
               glGetError(), mx, sbits);
        if (mx < 2.0f) {
            printf("  FAIL GL_MAX_TEXTURE_LOD_BIAS < 2 (1.4 exige au moins 2)\n");
            failures++;
        }
        check("secondaire courante", 8, 8, 0x996600);
        check("secondaire en tableau", 28, 8, 0x336666);
        check("secondaire après texture", 48, 8, 0x336699);
        check("COLOR_SUM coupée", 68, 8, 0x006600);
        check("éclairée : secondaire ignorée", 88, 8, 0x333333);
        check("λ=0 sans biais : niveau 0", 1, 41, 0xff0000);
        check("biais texture +1", 21, 41, 0x00ff00);
        check("biais unité +2", 41, 41, 0x0000ff);
        check("biais texture +1 unité +1", 61, 41, 0x0000ff);
        check("λ=1, biais texture −1", 80, 40, 0xff0000);
        check("λ=2, biais unité −2", 100, 40, 0xff0000);
        check("λ=2 sans biais (témoin)", 120, 40, 0x0000ff);
        check("profondeur 0,2 en luminance", 8, 88, 0x333333);
        check("profondeur 0,8 en luminance", 28, 88, 0xcccccc);
        check("ombre LEQUAL 0,5≤0,2 : 0", 48, 88, 0x000000);
        check("ombre LEQUAL 0,5≤0,6 : 1", 68, 88, 0xffffff);
        check("ombre GEQUAL 0,5≥0,2 : 1", 88, 88, 0xffffff);
        check("mode ALPHA, A=0,8 passe", 108, 88, 0x0000ff);
        check("mode ALPHA, A=0,2 rejeté", 128, 88, 0x000000);
        check("mode INTENSITY + ombre : 1", 148, 88, 0xffffff);
        if (sbits >= 8) {
            check("DECR_WRAP 0 → 255", 8, 128, 0xff0000);
            check("INCR_WRAP 255 → 0", 28, 128, 0x00ff00);
        } else {
            printf("  (pas de stencil : GLTEST_STENCIL=1 pour les cas d'enveloppement)\n");
        }
        check("crossbar : REPLACE TEXTURE1", 8, 168, 0x00ff00);
        check("crossbar : TEXTURE0 × TEXTURE1", 28, 168, 0x990000);
        /* point de 8 centré en (120,160) : pixels 116..123 ; de 4 en (160,120) :
           158..161 ; de 12 en (200,80) : 194..205 */
        check("point atténué : dedans (+3)", 123, 160, 0xffffff);
        check("point atténué : dehors (+5)", 125, 160, 0x000000);
        check("POINT_SIZE_MAX 4 : dedans", 161, 120, 0xffffff);
        check("POINT_SIZE_MAX 4 : dehors", 163, 120, 0x000000);
        check("POINT_SIZE_MIN 12 : dedans (+5)", 205, 80, 0xffffff);
        check("mélange SRC_COLOR (source²)", 168, 168, 0xa3a3a3);
        check("mélange DST_COLOR (destination²)", 188, 168, 0xa3a3a3);
        check("glMultiDrawArrays : 1er", 208, 168, 0xff00ff);
        check("glMultiDrawArrays : 2e", 228, 168, 0xff00ff);
    } else if (!strcmp(scene, "gl15")) {
        /* OpenGL 1.5 au pixel : les huit fonctions de comparaison d'ombre
           (EXT_shadow_funcs), et les objets tampon au-delà du simple dessin
           (glMapBuffer en écriture et en lecture, glBufferSubData,
           glGetBufferSubData, tampon d'indices, décalages dans le tampon).
           Les requêtes d'occlusion ont leur scène (« occl »). */
        typedef void (*gb_f)(GLsizei, GLuint *);
        typedef void (*bb_f)(GLenum, GLuint);
        typedef void (*bd_f)(GLenum, GLsizeiptr, const GLvoid *, GLenum);
        typedef void (*bsd_f)(GLenum, GLintptr, GLsizeiptr, const GLvoid *);
        typedef void *(*mb_f)(GLenum, GLenum);
        typedef GLboolean (*ub_f)(GLenum);
        typedef void (*gbp_f)(GLenum, GLenum, GLint *);
        gb_f gen = (gb_f)gl_sym("glGenBuffers", "glGenBuffersARB");
        gb_f del = (gb_f)gl_sym("glDeleteBuffers", "glDeleteBuffersARB");
        bb_f bind = (bb_f)gl_sym("glBindBuffer", "glBindBufferARB");
        bd_f data = (bd_f)gl_sym("glBufferData", "glBufferDataARB");
        bsd_f sub = (bsd_f)gl_sym("glBufferSubData", "glBufferSubDataARB");
        bsd_f getsub = (bsd_f)gl_sym("glGetBufferSubData", "glGetBufferSubDataARB");
        mb_f map = (mb_f)gl_sym("glMapBuffer", "glMapBufferARB");
        ub_f unmap = (ub_f)gl_sym("glUnmapBuffer", "glUnmapBufferARB");
        gbp_f gbp = (gbp_f)gl_sym("glGetBufferParameteriv", "glGetBufferParameterivARB");
        static const GLfloat dz[4] = { 0.25f, 0.75f, 0.25f, 0.75f };
        static const GLenum fn[8] = { GL_NEVER, GL_ALWAYS, GL_LESS, GL_LEQUAL,
                                      GL_GREATER, GL_GEQUAL, GL_EQUAL, GL_NOTEQUAL };
        /* r = 0,5 contre D = 0,25 (colonne 0) : NEVER, ALWAYS, <, <=, >, >=, ==, != */
        static const unsigned long w25[8] = { 0, 0xffffff, 0, 0, 0xffffff, 0xffffff, 0, 0xffffff };
        static const unsigned long w75[8] = { 0, 0xffffff, 0xffffff, 0xffffff, 0, 0, 0, 0xffffff };
        static const GLushort idx[6] = { 0, 1, 2, 0, 2, 3 };
        GLfloat quad[4 * 5], back[4 * 5];
        GLuint tid, bo[2];
        GLint sz = -1;
        int i, k, okget = 1;
        char nm[64];
        if (!gen || !bind || !data || !sub || !getsub || !map || !unmap || !gbp || !del) {
            printf("  points d'entrée des objets tampon absents\n");
            return 1;
        }
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        /* ── rangée 0 et 1 : les huit fonctions, D = 0,25 puis 0,75 ── */
        glGenTextures(1, &tid);
        glBindTexture(GL_TEXTURE_2D, tid);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, 2, 2, 0, GL_DEPTH_COMPONENT,
                     GL_FLOAT, dz);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, 0x884C, 0x884E);     /* COMPARE_R_TO_TEXTURE */
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glEnable(GL_TEXTURE_2D);
        for (k = 0; k < 2; k++)
            for (i = 0; i < 8; i++) {
                float x0 = 20 * i, y0 = 40 * k, s = k ? 0.75f : 0.25f;
                glTexParameteri(GL_TEXTURE_2D, 0x884D, fn[i]);
                glBegin(GL_QUADS);
                glTexCoord3f(s, 0.25f, 0.5f);
                glVertex2f(x0, y0); glVertex2f(x0 + 16, y0);
                glVertex2f(x0 + 16, y0 + 16); glVertex2f(x0, y0 + 16);
                glEnd();
            }
        glDisable(GL_TEXTURE_2D);
        /* ── rangée 2 : objets tampon ── */
        gen(2, bo);
        bind(0x8892 /* ARRAY_BUFFER */, bo[0]);
        data(0x8892, sizeof(quad), 0, 0x88E4 /* STATIC_DRAW */);
        gbp(0x8892, 0x8764 /* BUFFER_SIZE */, &sz);
        {   /* écriture par glMapBuffer : x, y, r, g, b par sommet */
            GLfloat *m = (GLfloat *)map(0x8892, 0x88B9 /* WRITE_ONLY */);
            static const float xy[4][2] = { { 0, 80 }, { 16, 80 }, { 16, 96 }, { 0, 96 } };
            for (i = 0; i < 4; i++) {
                quad[i * 5] = xy[i][0]; quad[i * 5 + 1] = xy[i][1];
                quad[i * 5 + 2] = 1; quad[i * 5 + 3] = 0.6f; quad[i * 5 + 4] = 0.2f;
            }
            if (m)
                memcpy(m, quad, sizeof(quad));
            printf("  glMapBuffer(WRITE_ONLY) : %s, glUnmapBuffer : %d\n", m ? "ok" : "nul",
                   (int)unmap(0x8892));
        }
        bind(0x8893 /* ELEMENT_ARRAY_BUFFER */, bo[1]);
        data(0x8893, sizeof(idx), idx, 0x88E4);
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
        glVertexPointer(2, GL_FLOAT, 20, (const GLvoid *)0);
        glColorPointer(3, GL_FLOAT, 20, (const GLvoid *)8);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (const GLvoid *)0);   /* ffff99→33 */
        /* glBufferSubData : décale le carré de 20 en x et le passe en bleu */
        for (i = 0; i < 4; i++) {
            quad[i * 5] += 20;
            quad[i * 5 + 2] = 0; quad[i * 5 + 3] = 0.2f; quad[i * 5 + 4] = 1;
        }
        sub(0x8892, 0, sizeof(quad), quad);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (const GLvoid *)0);
        glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);
        /* relecture : glGetBufferSubData, puis glMapBuffer(READ_ONLY) */
        memset(back, 0, sizeof(back));
        getsub(0x8892, 0, sizeof(back), back);
        for (i = 0; i < 20; i++)
            if (back[i] != quad[i]) okget = 0;
        {
            GLfloat *m = (GLfloat *)map(0x8892, 0x88B8 /* READ_ONLY */);
            int okmap = m && !memcmp(m, quad, sizeof(quad));
            unmap(0x8892);
            printf("  BUFFER_SIZE %d, glGetBufferSubData %s, glMapBuffer(READ_ONLY) %s, "
                   "erreur GL 0x%x\n", sz, okget ? "exact" : "FAUX", okmap ? "exact" : "FAUX",
                   glGetError());
            if (sz != (GLint)sizeof(quad) || !okget || !okmap) {
                printf("  FAIL relecture des objets tampon\n");
                failures++;
            }
        }
        bind(0x8892, 0);
        bind(0x8893, 0);
        del(2, bo);
        glFinish();
        for (k = 0; k < 2; k++)
            for (i = 0; i < 8; i++) {
                snprintf(nm, sizeof(nm), "ombre fonction %d, D = %s", i, k ? "0,75" : "0,25");
                check(nm, 20 * i + 8, 40 * k + 8, k ? w75[i] : w25[i]);
            }
        check("VBO : glMapBuffer + indices", 8, 88, 0xff9933);
        check("VBO : glBufferSubData", 28, 88, 0x0033ff);
    } else if (!strcmp(scene, "tcprobe")) {
        /* Sonde : quelles façons de donner les coordonnées de texture font
           jeter la géométrie brute par GLEngine ? Texture 2D blanche en
           REPLACE sur fond noir : blanc = dessiné, noir = jeté. */
        typedef void (*mtc3_f)(GLenum, GLfloat, GLfloat, GLfloat);
        mtc3_f mtc3 = (mtc3_f)gl_sym("glMultiTexCoord3f", "glMultiTexCoord3fARB");
        static const unsigned char wh[4] = { 255, 255, 255, 255 };
        static GLfloat va[4 * 2], ta[4 * 4];
        GLuint id;
        int i, k;
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, wh);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
#define PQ(x0, TC) do { glBegin(GL_QUADS); TC; glVertex2f(x0, 0); glVertex2f((x0) + 16, 0); \
            glVertex2f((x0) + 16, 16); glVertex2f(x0, 16); glEnd(); } while (0)
        PQ(0, glTexCoord2f(0.5f, 0.5f));
        PQ(20, glTexCoord3f(0.5f, 0.5f, 0.5f));
        PQ(40, glTexCoord4f(0.5f, 0.5f, 0.5f, 1.0f));
        PQ(60, glTexCoord1f(0.5f));
        PQ(80, if (mtc3) mtc3(GL_TEXTURE0, 0.5f, 0.5f, 0.5f));
        PQ(100, glTexCoord3f(0.5f, 0.5f, 0.0f));
#undef PQ
        /* tableaux : taille 2, 3, 4 */
        for (k = 2; k <= 4; k++) {
            float x0 = 120 + 20 * (k - 2);
            va[0] = x0; va[1] = 0; va[2] = x0 + 16; va[3] = 0;
            va[4] = x0 + 16; va[5] = 16; va[6] = x0; va[7] = 16;
            for (i = 0; i < 16; i++)
                ta[i] = (i % 4 == 3) ? 1.0f : 0.5f;
            glEnableClientState(GL_VERTEX_ARRAY);
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glVertexPointer(2, GL_FLOAT, 0, va);
            glTexCoordPointer(k, GL_FLOAT, 16, ta);
            glDrawArrays(GL_QUADS, 0, 4);
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
            glDisableClientState(GL_VERTEX_ARRAY);
        }
        /* glTexCoord3f AVANT glBegin (valeur courante), sommets sans coordonnée */
        glTexCoord3f(0.5f, 0.5f, 0.5f);
        glBegin(GL_QUADS);
        glVertex2f(180, 0); glVertex2f(196, 0); glVertex2f(196, 16); glVertex2f(180, 16);
        glEnd();
        glFinish();
        check("immédiat glTexCoord2f", 8, 8, 0xffffff);
        check("immédiat glTexCoord3f", 28, 8, 0xffffff);
        check("immédiat glTexCoord4f", 48, 8, 0xffffff);
        check("immédiat glTexCoord1f", 68, 8, 0xffffff);
        check("immédiat glMultiTexCoord3f", 88, 8, 0xffffff);
        check("immédiat glTexCoord3f r=0", 108, 8, 0xffffff);
        check("tableau de taille 2", 128, 8, 0xffffff);
        check("tableau de taille 3", 148, 8, 0xffffff);
        check("tableau de taille 4", 168, 8, 0xffffff);
        check("glTexCoord3f courant hors glBegin", 188, 8, 0xffffff);
        glDisable(GL_TEXTURE_2D);
    } else if (!strcmp(scene, "matbegin")) {
        /* glMaterial ENTRE glBegin et glEnd. Au chemin brut, GLEngine demande
           alors le T&L logiciel pour la primitive (_gleForceToSoftwareTCL, quel
           que soit cfg+0x7a) ; tant que le plugin gardait le T&L au dispatch
           qui suit, la primitive était perdue et la suivante gardait l'ancien
           matériau. Corrigé le 07/10 (docs/re/opengl-1.4.md §3.3, scène
           matsonde). Éclairage ambiant seul (modèle 1,1,1) : la couleur est
           l'ambiante du matériau. */
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        {
            static const GLfloat lm[4] = { 1, 1, 1, 1 }, z[4] = { 0, 0, 0, 1 };
            static const GLfloat ra[4] = { 1, 0, 0, 1 }, ga[4] = { 0, 1, 0, 1 };
            glEnable(GL_LIGHTING);
            glLightModelfv(GL_LIGHT_MODEL_AMBIENT, lm);
            glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, z);
            glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, ga);
            glNormal3f(0, 0, 1);
            glBegin(GL_QUADS);
            glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, ra);
            glVertex2f(0, 40); glVertex2f(16, 40); glVertex2f(16, 56); glVertex2f(0, 56);
            glEnd();
            glBegin(GL_QUADS);                                  /* la suivante, normale */
            glVertex2f(20, 40); glVertex2f(36, 40); glVertex2f(36, 56); glVertex2f(20, 56);
            glEnd();
            glDisable(GL_LIGHTING);
            glFinish();
            check("glMaterial entre glBegin/glEnd", 8, 48, 0xff0000);
            check("primitive suivante", 28, 48, 0xff0000);
        }
    } else if (!strcmp(scene, "matsonde")) {
        /* RELEVÉ et épreuve (07/10) : que devient un glMaterial entre glBegin
           et glEnd ? (docs/re/opengl-1.4.md §3.3) Avant d'un sommet, au milieu
           d'une primitive, et la primitive suivante, chaque cas vérifié.
           Une étape par glClear ; avec POMPPC_GLTRACE=<dossier> et
           POMPPC_GLTRACE_STATE=1, chaque glClear vide le bloc d'état et les
           objets matériau (clear-matf/clear-matb) : `tools/re/diffstate.py
           diff <dossier> --tag clear-matf`. Le pixel (8,8) est lu avant
           chaque glClear (ce que l'étape a dessiné). */
        static const GLfloat lm[4] = { 1, 1, 1, 1 }, z[4] = { 0, 0, 0, 1 };
        static const GLfloat ra[4] = { 1, 0, 0, 1 }, ga[4] = { 0, 1, 0, 1 };
        static const GLfloat ba[4] = { 0, 0, 1, 1 }, ya[4] = { 1, 1, 0, 1 };
        int e2;
        glClearColor(0, 0, 0, 1);
        glEnable(GL_LIGHTING);
        glLightModelfv(GL_LIGHT_MODEL_AMBIENT, lm);
        glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, z);
        glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, ga);
        glNormal3f(0, 0, 1);
        for (e2 = 0; e2 < 6; e2++) {
            const char *n = "";
            switch (e2) {
            case 0: n = "état initial (ambiant vert)"; break;
            case 1: n = "glBegin, glMaterial rouge, 4 sommets, glEnd";
                glBegin(GL_QUADS);
                glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, ra);
                glVertex2f(0, 0); glVertex2f(16, 0); glVertex2f(16, 16); glVertex2f(0, 16);
                glEnd();
                break;
            case 2: n = "glBegin, 4 sommets, glEnd (sans glMaterial)";
                glBegin(GL_QUADS);
                glVertex2f(0, 0); glVertex2f(16, 0); glVertex2f(16, 16); glVertex2f(0, 16);
                glEnd();
                break;
            case 3: n = "glMaterial bleu hors glBegin, 4 sommets";
                glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, ba);
                glBegin(GL_QUADS);
                glVertex2f(0, 0); glVertex2f(16, 0); glVertex2f(16, 16); glVertex2f(0, 16);
                glEnd();
                break;
            case 4: n = "glBegin, 4 sommets, glMaterial jaune, 4 sommets, glEnd";
                glBegin(GL_QUADS);
                glVertex2f(0, 0); glVertex2f(16, 0); glVertex2f(16, 16); glVertex2f(0, 16);
                glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, ya);
                glVertex2f(20, 0); glVertex2f(36, 0); glVertex2f(36, 16); glVertex2f(20, 16);
                glEnd();
                break;
            case 5: n = "glBegin, 4 sommets, glEnd (après)";
                glBegin(GL_QUADS);
                glVertex2f(0, 0); glVertex2f(16, 0); glVertex2f(16, 16); glVertex2f(0, 16);
                glEnd();
                break;
            }
            glFinish();
            printf("étape %d : %s -> (8,8) = %06lx (28,8) = %06lx\n", e2, n,
                   px(8, 8), px(28, 8));
            {   /* attendu (rendu d'Apple, chemin hérité) */
                static const unsigned long w8[6] = { 0, 0xff0000, 0xff0000, 0x0000ff,
                                                     0x0000ff, 0xffff00 };
                static const unsigned long w28[6] = { 0, 0, 0, 0, 0xffff00, 0 };
                char what[32];
                sprintf(what, "étape %d, premier quad", e2);
                check(what, 8, 8, w8[e2]);
                sprintf(what, "étape %d, second quad", e2);
                check(what, 28, 8, w28[e2]);
            }
            glClear(GL_COLOR_BUFFER_BIT);
            glFinish();
        }
        glDisable(GL_LIGHTING);
    } else if (!strcmp(scene, "ptprobe")) {
        /* Sonde : deux points de taille 16 au chemin hérité (POMPPC_GL_GEOM=0),
           sans puis avec atténuation (facteur 1/2 à d = 200) — le vidage des
           sommets dit si GLEngine range une taille dérivée dans le sommet. */
        typedef void (*ppfv_f)(GLenum, const GLfloat *);
        ppfv_f ppfv = (ppfv_f)gl_sym("glPointParameterfv", "glPointParameterfvARB");
        static const GLfloat att[3] = { 0, 0, 1.0f / 10000.0f }, one[3] = { 1, 0, 0 };
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glPointSize(16);
        glBegin(GL_POINTS); glVertex2f(120, 160); glEnd();
        glFinish();
        if (ppfv) ppfv(0x8129, att);
        glBegin(GL_POINTS); glVertex2f(120, 160); glEnd();
        glFinish();
        if (ppfv) ppfv(0x8129, one);
    } else if (!strcmp(scene, "v14probe")) {
        /* Sonde d'OpenGL 1.4 (relevé seulement). Première partie, un réglage
           par glClear (POMPPC_GLTRACE_STATE=1, diff par tools/re/diffstate.py) :
           GL_COLOR_SUM, couleur secondaire courante, biais de LOD d'unité
           (GL_TEXTURE_FILTER_CONTROL) sur les unités 0 et 1. Puis ce que
           GLEngine ACCEPTE (erreur GL après chaque appel) : INCR_WRAP et
           DECR_WRAP, une source croisée (GL_TEXTURE1 dans l'unité 0), une
           texture de profondeur et ses paramètres de comparaison, le biais de
           texture, GENERATE_MIPMAP. La texture reste liée à l'unité 0 : le
           vidage à l'échange (POMPPC_GL_T3DDUMP=1) montre son objet. */
        typedef void (*sc3_f)(GLfloat, GLfloat, GLfloat);
        typedef void (*at_f)(GLenum);
        sc3_f sc3 = (sc3_f)gl_sym("glSecondaryColor3f", "glSecondaryColor3fEXT");
        at_f at = (at_f)gl_sym("glActiveTexture", "glActiveTextureARB");
        static const GLfloat dep[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
        GLfloat f4[4];
        GLint i4[4];
        GLuint id;
        glClearColor(0, 0, 0, 1);
        f4[0] = f4[1] = f4[2] = -1;
        glGetFloatv(0x8126, f4);
        glGetFloatv(0x8127, f4 + 1);
        glGetFloatv(0x8128, f4 + 2);
        printf("valeurs initiales : POINT_SIZE_MIN %g, MAX %g, FADE %g\n", f4[0], f4[1], f4[2]);
        glGetFloatv(GL_ALIASED_POINT_SIZE_RANGE, f4);
        printf("GL_ALIASED_POINT_SIZE_RANGE %g %g\n", f4[0], f4[1]);
        pstep("1 reference");
        glEnable(0x8458 /* GL_COLOR_SUM */);
        pstep("2 glEnable(GL_COLOR_SUM)");
        printf("  erreur GL 0x%x\n", glGetError());
        if (sc3) sc3(0.125f, 0.25f, 0.375f);
        pstep("3 glSecondaryColor3f(.125 .25 .375)");
        glTexEnvf(0x8500 /* TEXTURE_FILTER_CONTROL */, 0x8501 /* LOD_BIAS */, 1.5f);
        pstep("4 unite 0 : TEXTURE_LOD_BIAS 1.5");
        printf("  erreur GL 0x%x\n", glGetError());
        if (at) at(GL_TEXTURE1);
        glTexEnvf(0x8500, 0x8501, 2.5f);
        if (at) at(GL_TEXTURE0);
        pstep("5 unite 1 : TEXTURE_LOD_BIAS 2.5");
        printf("  erreur GL 0x%x\n", glGetError());
        glDisable(0x8458);
        pstep("6 glDisable(GL_COLOR_SUM)");
        {
            typedef void (*ppf_f)(GLenum, GLfloat);
            typedef void (*ppfv_f)(GLenum, const GLfloat *);
            ppf_f ppf = (ppf_f)gl_sym("glPointParameterf", "glPointParameterfARB");
            ppfv_f ppfv = (ppfv_f)gl_sym("glPointParameterfv", "glPointParameterfvARB");
            static const GLfloat att[3] = { 0.5f, 0.25f, 0.125f };
            if (ppf) ppf(0x8126 /* POINT_SIZE_MIN */, 3.5f);
            pstep("7 POINT_SIZE_MIN 3.5");
            if (ppf) ppf(0x8127 /* POINT_SIZE_MAX */, 7.25f);
            pstep("8 POINT_SIZE_MAX 7.25");
            if (ppf) ppf(0x8128 /* POINT_FADE_THRESHOLD_SIZE */, 2.5f);
            pstep("9 POINT_FADE_THRESHOLD_SIZE 2.5");
            if (ppfv) ppfv(0x8129 /* POINT_DISTANCE_ATTENUATION */, att);
            pstep("10 POINT_DISTANCE_ATTENUATION .5 .25 .125");
            f4[0] = f4[1] = -1;
            glGetFloatv(0x8127, f4);
            glGetFloatv(0x8126, f4 + 1);
            printf("POINT_SIZE_MAX relu %g, MIN %g, erreur GL 0x%x\n", f4[0], f4[1], glGetError());
        }
        f4[0] = -1;
        glGetFloatv(0x84FD /* MAX_TEXTURE_LOD_BIAS */, f4);
        printf("GL_MAX_TEXTURE_LOD_BIAS = %g\n", f4[0]);
        f4[0] = -1;
        glGetTexEnvfv(0x8500, 0x8501, f4);
        printf("biais d'unité relu = %g, erreur GL 0x%x\n", f4[0], glGetError());
        glStencilOp(GL_KEEP, 0x8507 /* INCR_WRAP */, 0x8508 /* DECR_WRAP */);
        printf("glStencilOp(INCR_WRAP, DECR_WRAP) : erreur GL 0x%x\n", glGetError());
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, 0x8570 /* COMBINE */);
        glTexEnvi(GL_TEXTURE_ENV, 0x8580 /* SOURCE0_RGB */, GL_TEXTURE1);
        printf("source croisée GL_TEXTURE1 : erreur GL 0x%x\n", glGetError());
        glTexEnvi(GL_TEXTURE_ENV, 0x8580, GL_TEXTURE);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, 2, 2, 0, GL_DEPTH_COMPONENT,
                     GL_FLOAT, dep);
        printf("glTexImage2D(DEPTH_COMPONENT, FLOAT) : erreur GL 0x%x\n", glGetError());
        glTexParameteri(GL_TEXTURE_2D, 0x884C /* COMPARE_MODE */, 0x884E);
        printf("COMPARE_MODE = COMPARE_R_TO_TEXTURE : erreur GL 0x%x\n", glGetError());
        glTexParameteri(GL_TEXTURE_2D, 0x884D /* COMPARE_FUNC */, GL_GEQUAL);
        printf("COMPARE_FUNC = GEQUAL : erreur GL 0x%x\n", glGetError());
        glTexParameteri(GL_TEXTURE_2D, 0x884B /* DEPTH_TEXTURE_MODE */, GL_INTENSITY);
        printf("DEPTH_TEXTURE_MODE = INTENSITY : erreur GL 0x%x\n", glGetError());
        glTexParameterf(GL_TEXTURE_2D, 0x8501 /* TEXTURE_LOD_BIAS */, 0.75f);
        printf("TEXTURE_LOD_BIAS = 0.75 : erreur GL 0x%x\n", glGetError());
        glTexParameteri(GL_TEXTURE_2D, 0x8191 /* GENERATE_MIPMAP */, GL_TRUE);
        printf("GENERATE_MIPMAP = TRUE : erreur GL 0x%x\n", glGetError());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        i4[0] = i4[1] = i4[2] = i4[3] = -1;
        glGetTexParameteriv(GL_TEXTURE_2D, 0x884C, i4 + 0);
        glGetTexParameteriv(GL_TEXTURE_2D, 0x884D, i4 + 1);
        glGetTexParameteriv(GL_TEXTURE_2D, 0x884B, i4 + 2);
        glGetTexParameteriv(GL_TEXTURE_2D, 0x8191, i4 + 3);
        printf("relus : COMPARE_MODE %x, COMPARE_FUNC %x, DEPTH_TEXTURE_MODE %x, "
               "GENERATE_MIPMAP %d\n", i4[0], i4[1], i4[2], i4[3]);
        i4[0] = -1;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, i4);
        printf("format interne du niveau 0 : %x, erreur GL 0x%x\n", i4[0], glGetError());
        glEnable(GL_TEXTURE_2D);
        glBegin(GL_QUADS);
        glTexCoord3f(0.25f, 0.25f, 0.4f); glVertex2f(0, 0); glVertex2f(W, 0);
        glVertex2f(W, H); glVertex2f(0, H);
        glEnd();
        glFinish();
        printf("  pixel (r = 0,4 contre D = 0,25, GEQUAL) : %06lx\n", px(W / 2, H / 2));
    } else if (!strcmp(scene, "wrapprobe")) {
        /* Sonde (relevé seulement), selon PROBE_MODE :
             border  : WRAP_S = CLAMP_TO_BORDER, WRAP_T = MIRRORED_REPEAT, couleur
                       de bordure (0,25 ; 0,5 ; 0,75 ; 1) — où GLEngine les range ;
             dxt     : un bloc DXT1 4×4 par glCompressedTexImage2D — ce que le
                       pilote reçoit (format, pas, données) ;
             generic : GL_COMPRESSED_RGB par glTexImage2D (GLEngine compresse),
                       puis relecture par glGetCompressedTexImage ;
             genmip  : idem sur trois niveaux, dessinés minifiés.
           Dans tous les modes : les formats compressés annoncés et les requêtes
           de niveau (docs/re/bordure-et-compression.md).
           La texture reste liée à l'unité 0 : le vidage à l'échange la montre. */
        static const GLfloat bc[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
        static const unsigned char blk[8] = { 0x00, 0xF8, 0x1F, 0x00, 0xE4, 0xE4, 0xE4, 0xE4 };
        static const unsigned char white[16] = { 255, 255, 255, 255, 255, 255, 255, 255,
                                                 255, 255, 255, 255, 255, 255, 255, 255 };
        static unsigned char white4[4 * 4 * 4];
        const char *mode = getenv("PROBE_MODE") ? getenv("PROBE_MODE") : "border";
        GLuint id;
        memset(white4, 255, sizeof(white4));
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        {
            GLint nf = -1, fl[16], i2;
            glGetIntegerv(0x86A2 /* NUM_COMPRESSED_TEXTURE_FORMATS */, &nf);
            printf("formats compressés annoncés : %d :", nf);
            if (nf > 0 && nf <= 16) {
                glGetIntegerv(0x86A3, fl);
                for (i2 = 0; i2 < nf; i2++)
                    printf(" %x", fl[i2]);
            }
            printf("\n");
        }
        if (!strcmp(mode, "genmip")) {
            /* format générique, trois niveaux : GLEngine compresse chacun */
            glTexImage2D(GL_TEXTURE_2D, 0, 0x84ED, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, white4);
            glTexImage2D(GL_TEXTURE_2D, 1, 0x84ED, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, white4);
            glTexImage2D(GL_TEXTURE_2D, 2, 0x84ED, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white4);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
            glEnable(GL_TEXTURE_2D);
            glBegin(GL_QUADS);                                  /* λ = 2 */
            glTexCoord2f(0, 0); glVertex2f(0, 0); glTexCoord2f(1, 0); glVertex2f(1, 0);
            glTexCoord2f(1, 1); glVertex2f(1, 1); glTexCoord2f(0, 1); glVertex2f(0, 1);
            glEnd();
            glFinish();
            printf("GL_COMPRESSED_RGB, mipmaps : dessinées, erreur GL 0x%x\n", glGetError());
        } else if (!strcmp(mode, "generic")) {
            GLint ifmt = 0, cmp = -1, sz = -1;
            glTexImage2D(GL_TEXTURE_2D, 0, 0x84ED /* COMPRESSED_RGB */, 2, 2, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, white);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &ifmt);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x86A1 /* TEXTURE_COMPRESSED */, &cmp);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x86A0 /* ..._IMAGE_SIZE */, &sz);
            printf("GL_COMPRESSED_RGB : interne %x, compressée %d, taille %d, erreur GL 0x%x\n",
                   ifmt, cmp, sz, glGetError());
            {   /* ARB_texture_compression : relecture de l'image compressée */
                typedef void (*gcti_f)(GLenum, GLint, GLvoid *);
                gcti_f g = (gcti_f)gl_sym("glGetCompressedTexImage", "glGetCompressedTexImageARB");
                unsigned char buf[64];
                memset(buf, 0xAA, sizeof(buf));
                if (g)
                    g(GL_TEXTURE_2D, 0, buf);
                printf("glGetCompressedTexImage : %s, erreur GL 0x%x, %02x%02x%02x%02x %02x%02x%02x%02x | %02x\n",
                       g ? "appelé" : "absent", glGetError(), buf[0], buf[1], buf[2], buf[3],
                       buf[4], buf[5], buf[6], buf[7], buf[8]);
            }
        } else if (!strcmp(mode, "dxt")) {
            typedef void (*ctx_f)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei,
                                  const GLvoid *);
            ctx_f cti = (ctx_f)gl_sym("glCompressedTexImage2D", "glCompressedTexImage2DARB");
            if (cti)
                cti(GL_TEXTURE_2D, 0, 0x83F0, 4, 4, 0, 8, blk);
            printf("glCompressedTexImage2D (DXT1) : %s, erreur GL 0x%x\n",
                   cti ? "appelé" : "absent", glGetError());
            {
                GLint ifmt = 0, cmp = -1, sz = -1;
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &ifmt);
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x86A1, &cmp);
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x86A0, &sz);
                printf("  interne %x, compressée %d, taille %d\n", ifmt, cmp, sz);
            }
        } else {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812D);   /* CLAMP_TO_BORDER */
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x8370);   /* MIRRORED_REPEAT */
            glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, bc);
            printf("CLAMP_TO_BORDER, MIRRORED_REPEAT, bordure : erreur GL 0x%x\n", glGetError());
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_QUADS);
        glTexCoord2f(-1, 0); glVertex2f(0, 0); glTexCoord2f(2, 0); glVertex2f(W, 0);
        glTexCoord2f(2, 1); glVertex2f(W, H); glTexCoord2f(-1, 1); glVertex2f(0, H);
        glEnd();
        glFinish();
        printf("  pixels : gauche %06lx, milieu %06lx\n", px(W / 8, H / 2), px(W / 2, H / 2));
    } else if (!strcmp(scene, "cubeprobe")) {
        /* Sonde (relevé seulement) : carte de cube dont la face f a un niveau 0
           de 4×4 (R = 40·f, G = 255 − 40·f, B = 7), un niveau 1 de 2×2
           (R = 40·f, G = 100, B = 200) et un niveau 2 de 1×1 — pour retrouver
           dans l'objet texture de GLEngine où vivent les six faces. Il faut
           POMPPC_GL_TRYCUBE (cfg+0xc2) : sans lui, GLEngine refuse les faces. */
        static unsigned char l0[16 * 4], l1[4 * 4], l2[4];
        int f, i;
        GLuint id;
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_CUBE_MAP, id);
        for (f = 0; f < 6; f++) {
            for (i = 0; i < 16; i++) {
                l0[i * 4] = (unsigned char)(40 * f); l0[i * 4 + 1] = (unsigned char)(255 - 40 * f);
                l0[i * 4 + 2] = 7; l0[i * 4 + 3] = 255;
            }
            for (i = 0; i < 4; i++) {
                l1[i * 4] = (unsigned char)(40 * f); l1[i * 4 + 1] = 100;
                l1[i * 4 + 2] = 200; l1[i * 4 + 3] = 255;
            }
            l2[0] = (unsigned char)f; l2[1] = 1; l2[2] = 2; l2[3] = 255;
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, 4, 4, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, l0);
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 1, GL_RGBA, 2, 2, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, l1);
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 2, GL_RGBA, 1, 1, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, l2);
        }
        printf("faces de cube : erreur GL 0x%x\n", glGetError());
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glEnable(GL_TEXTURE_CUBE_MAP);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_QUADS);
        glTexCoord3f(1, 0.1f, 0.2f); glVertex2f(0, 0);
        glTexCoord3f(1, 0.1f, 0.2f); glVertex2f(W, 0);
        glTexCoord3f(1, 0.1f, 0.2f); glVertex2f(W, H);
        glTexCoord3f(1, 0.1f, 0.2f); glVertex2f(0, H);
        glEnd();
        glFinish();
        printf("  face +X au centre = %06lx (attendu 00ff07)\n", px(W / 2, H / 2));
        glDisable(GL_TEXTURE_CUBE_MAP);
    } else if (!strcmp(scene, "t3dprobe")) {
        /* Sonde (relevé seulement) : une texture 3D 8×2×4 dont chaque texel
           code ses coordonnées (R = 30·x, G = 100·y, B = 60·z + 30), plus un
           niveau 1 de 4×1×2 — toutes les dimensions distinctes, pour qu'aucun
           champ relevé ne soit ambigu —, et trois modes de répétition DIFFÉRENTS (S REPEAT,
           T CLAMP, R CLAMP_TO_EDGE) pour que chaque paramètre se retrouve sans
           ambiguïté dans les vidages du plugin (POMPPC_GL_T3DDUMP). Il faut
           POMPPC_GL_TRY3D : sans lui, GLEngine refuse glTexImage3D. Tailles en
           puissances de 2 : OpenGL 1.2 rend GL_INVALID_VALUE sinon (vu). */
        unsigned char img[4][2][8][4], lv1[2][1][4][4];
        int x, yy, z;
        GLuint id;
        for (z = 0; z < 4; z++)
            for (yy = 0; yy < 2; yy++)
                for (x = 0; x < 8; x++) {
                    img[z][yy][x][0] = (unsigned char)(30 * x);
                    img[z][yy][x][1] = (unsigned char)(100 * yy);
                    img[z][yy][x][2] = (unsigned char)(60 * z + 30);
                    img[z][yy][x][3] = 255;
                }
        for (z = 0; z < 2; z++)
            for (x = 0; x < 4; x++) {
                lv1[z][0][x][0] = (unsigned char)(200 - 40 * x);
                lv1[z][0][x][1] = (unsigned char)(10 + 100 * z);
                lv1[z][0][x][2] = 20;
                lv1[z][0][x][3] = 255;
            }
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_3D, id);
        glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA, 8, 2, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
        glTexImage3D(GL_TEXTURE_3D, 1, GL_RGBA, 4, 1, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, lv1);
        printf("glTexImage3D : erreur GL 0x%x\n", glGetError());
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        if (getenv("T3D_LOD")) {
            /* relevé des paramètres de LOD (OpenGL 1.2 et 1.4), valeurs
               distinctives, à comparer au vidage sans T3D_LOD */
            glTexParameterf(GL_TEXTURE_3D, GL_TEXTURE_MIN_LOD, 1.5f);
            glTexParameterf(GL_TEXTURE_3D, GL_TEXTURE_MAX_LOD, 2.5f);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_BASE_LEVEL, 1);
            glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAX_LEVEL, 3);
            glTexParameterf(GL_TEXTURE_3D, GL_TEXTURE_PRIORITY, 0.25f);
            glTexParameterf(GL_TEXTURE_3D, 0x8501 /* GL_TEXTURE_LOD_BIAS */, 0.75f);
            printf("paramètres de LOD : erreur GL 0x%x\n", glGetError());
        }
        glEnable(GL_TEXTURE_3D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_QUADS);
        glTexCoord3f(0, 0, 0.3f); glVertex2f(0, 0);
        glTexCoord3f(1, 0, 0.3f); glVertex2f(W, 0);
        glTexCoord3f(1, 1, 0.3f); glVertex2f(W, H);
        glTexCoord3f(0, 1, 0.3f); glVertex2f(0, H);
        glEnd();
        glFinish();
        /* r = 0,3 → tranche z = 1 : texel (3, 0) → 5a005a, texel (5, 1) → 96645a */
        printf("  texel (1,0,1) en (%d,%d) = %06lx ; texel (2,1,1) en (%d,%d) = %06lx\n",
               3 * W / 8, H / 4, px(3 * W / 8, H / 4), 5 * W / 8, 3 * H / 4,
               px(5 * W / 8, 3 * H / 4));
        glDisable(GL_TEXTURE_3D);
    } else if (!strcmp(scene, "texcache")) {
        /* 257 live objects, three traversals with queued draws. Unit 1 stays
         * bound throughout: allocating unit 0 must never evict it. */
        GLuint ids[257];
        CGLContextObj other = NULL;
        CGLPixelFormatObj shared_pix;
        unsigned char colors[256][4], pin[4] = {255, 0, 255, 255};
        int pass, i, j;
        glGenTextures(257, ids);
        glActiveTextureARB(GL_TEXTURE0_ARB);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        for (i = 0; i < 257; i++) {
            if (i < 256) {
                colors[i][0] = i; colors[i][1] = 255-i;
                colors[i][2] = (i*73) & 255; colors[i][3] = 255;
            }
            glBindTexture(GL_TEXTURE_2D, ids[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, i < 256 ? colors[i] : pin);
        }
        glActiveTextureARB(GL_TEXTURE1_ARB);
        glBindTexture(GL_TEXTURE_2D, ids[256]);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 0.5f, 0.5f);
        glActiveTextureARB(GL_TEXTURE0_ARB);
        /* A second shared context displaces the first context's resident
         * textures. Returning to the first must restore its host state. */
        if (CGLChoosePixelFormat(attrs, &shared_pix, &npix) != kCGLNoError ||
            CGLCreateContext(shared_pix, ctx, &other) != kCGLNoError) {
            printf("FAIL shared texture-cache context\n"); return 3;
        }
        CGLDestroyPixelFormat(shared_pix);
        CGLSetOffScreen(other, W, H, ROWB, buf);
        CGLSetCurrentContext(other);
        glViewport(0, 0, W, H);
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, H, 0, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glActiveTextureARB(GL_TEXTURE1_ARB);
        glBindTexture(GL_TEXTURE_2D, ids[256]); glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glMultiTexCoord2fARB(GL_TEXTURE1_ARB, 0.5f, 0.5f);
        glActiveTextureARB(GL_TEXTURE0_ARB);
        for (pass = 0; pass < 3; pass++) {
            CGLSetCurrentContext(pass == 1 ? other : ctx);
            if (pass == 1) {
                /* Modify an object evicted in the first traversal. */
                colors[3][0] = 7; colors[3][1] = 99; colors[3][2] = 211;
                glBindTexture(GL_TEXTURE_2D, ids[3]);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1,
                                GL_RGBA, GL_UNSIGNED_BYTE, colors[3]);
            }
            for (j = 0; j < 256; j++) {
                int x, y;
                i = pass == 0 ? j : pass == 1 ? 255-j : (j*73) & 255;
                x = (i%16)*W/16; y = (i/16)*H/16;
                glBindTexture(GL_TEXTURE_2D, ids[i]);
                glBegin(GL_QUADS);
                glTexCoord2f(0, 0); glVertex2i(x, y);
                glTexCoord2f(1, 0); glVertex2i(x+W/16, y);
                glTexCoord2f(1, 1); glVertex2i(x+W/16, y+H/16);
                glTexCoord2f(0, 1); glVertex2i(x, y+H/16);
                glEnd();
            }
            glFinish();
            for (i = 0; i < 256; i++)
                check("texture cache + pinned unit", (i%16)*W/16+W/32,
                      (i/16)*H/16+H/32, ((unsigned long)colors[i][0]<<16) | colors[i][2]);
        }
        glActiveTextureARB(GL_TEXTURE1_ARB); glDisable(GL_TEXTURE_2D);
        glActiveTextureARB(GL_TEXTURE0_ARB); glDisable(GL_TEXTURE_2D);
        glDeleteTextures(257, ids);
        CGLDestroyContext(other);
    } else if (!strcmp(scene, "texup")) {
        /* Débit de téléversement de textures (tâche 2.5, protocole v10) : une
           texture de TEXUP_SIZE² texels (256 par défaut), modifiée et renvoyée
           à CHAQUE image par glTexSubImage2D, puis dessinée. TEXUP_FMT = rgba
           (octets, défaut), rgb, rgb565, bgra (8_8_8_8_REV : le seul format
           que l'invité recopiait déjà sans convertir). À comparer avec
           POMPPC_GL_TEX3=0 (conversion par l'invité) et POMPPC_GL_DISABLE=1. */
        int frames = 60, f, i, n = getenv("TEXUP_SIZE") ? atoi(getenv("TEXUP_SIZE")) : 256;
        const char *fm = getenv("TEXUP_FMT") ? getenv("TEXUP_FMT") : "rgba";
        GLenum fmt = GL_RGBA, type = GL_UNSIGNED_BYTE;
        int bpp = 4;
        unsigned char *pix;
        unsigned int v = 0;
        GLuint id;
        double t0;
        if (!strcmp(fm, "rgb")) { fmt = GL_RGB; bpp = 3; }
        else if (!strcmp(fm, "rgb565")) { fmt = GL_RGB; type = GL_UNSIGNED_SHORT_5_6_5; bpp = 2; }
        else if (!strcmp(fm, "bgra")) { fmt = GL_BGRA; type = GL_UNSIGNED_INT_8_8_8_8_REV; }
        pix = calloc(n * n, bpp);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, n, n, 0, fmt, type, pix);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        t0 = now();
        for (f = 0; f < frames; f++) {
            v = (f * 4) & 0xF8;                /* gris exact aussi en 5_6_5 */
            if (bpp == 2) {
                unsigned short g = (unsigned short)(((v >> 3) << 11) | ((v >> 2) << 5) | (v >> 3));
                for (i = 0; i < n * n; i++)
                    ((unsigned short *)pix)[i] = g;
            } else {
                memset(pix, (int)v, (size_t)n * n * bpp);
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, n, n, fmt, type, pix);
            glBegin(GL_QUADS);
            glTexCoord2f(0, 0); glVertex2f(0, 0);
            glTexCoord2f(1, 0); glVertex2f(W, 0);
            glTexCoord2f(1, 1); glVertex2f(W, H);
            glTexCoord2f(0, 1); glVertex2f(0, H);
            glEnd();
            glFinish();
        }
        printf("texup %s %dx%d : %d images, %.2f img/s\n", fm, n, n, frames,
               frames / (now() - t0));
        /* la dernière image : gris v, étendu à 8 bits comme le fait OpenGL */
        {
            unsigned long c = bpp == 2 ? ((v | (v >> 5)) << 16) | ((v | (v >> 6)) << 8) | (v | (v >> 5))
                                       : v * 0x010101UL;
            check("dernière image téléversée", W / 2, H / 2, c);
        }
        free(pix);
    } else if (!strcmp(scene, "alpharep")) {
        /* H1 — texture de base GL_ALPHA. Table 3.22 d'OpenGL 1.5 : en
           GL_REPLACE comme en GL_MODULATE, la couleur du fragment reste la
           couleur PRIMAIRE, seul l'alpha vient du texel. Le cœur qgpu
           dépaquetait GL_ALPHA en « blanc + A » : le quadrilatère devient
           blanc, et les polices et HUD des jeux avec lui. Témoins : rouge à
           gauche (REPLACE), vert à droite (MODULATE) — jamais du blanc. */
        static const GLubyte a4[4] = { 64, 128, 192, 255 };
        GLuint id;
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);      /* lignes de 2 octets */
        glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, 2, 2, 0, GL_ALPHA, GL_UNSIGNED_BYTE, a4);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glColor3ub(255, 0, 0);
        glTexCoord2f(0.25f, 0.25f);
        glBegin(GL_QUADS);
        glVertex2f(0, 0); glVertex2f((float)W / 2, 0);
        glVertex2f((float)W / 2, (float)H); glVertex2f(0, (float)H);
        glEnd();
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glColor3ub(0, 255, 0);
        glBegin(GL_QUADS);
        glVertex2f((float)W / 2, 0); glVertex2f((float)W, 0);
        glVertex2f((float)W, (float)H); glVertex2f((float)W / 2, (float)H);
        glEnd();
        glFinish();
        glDisable(GL_TEXTURE_2D);
        check("alpharep REPLACE = primaire", W / 4, H / 2, 0xFF0000);
        check("alpharep MODULATE = primaire", 3 * W / 4, H / 2, 0x00FF00);
        glDeleteTextures(1, &id);
    } else if (!strcmp(scene, "texcross")) {
        /* H2 — les huit couples (format, type) 16 bits acceptés depuis la
           v14. Les quatre « croisés » (BGRA+4444, RGBA+4444_REV, BGRA+5551,
           RGBA+1555_REV) n'étaient pas distingués par le cœur, qui ne
           consultait pas le format : R et B échangés, texel rouge rendu BLEU.
           Chaque couple téléverse le MÊME texel — rouge opaque — encodé selon
           sa propre convention, en GL_REPLACE : le témoin est FF0000. */
        static const struct { const char *n; GLenum fmt; GLenum type; unsigned short w; }
        cs[8] = {
            { "RGBA 4444",     GL_RGBA, 0x8033, 0xF00F },
            { "BGRA 4444",     0x80E1,  0x8033, 0x00FF },
            { "RGBA 4444_REV", GL_RGBA, 0x8365, 0xF00F },
            { "BGRA 4444_REV", 0x80E1,  0x8365, 0xFF00 },
            { "RGBA 5551",     GL_RGBA, 0x8034, 0xF801 },
            { "BGRA 5551",     0x80E1,  0x8034, 0x003F },
            { "RGBA 1555_REV", GL_RGBA, 0x8366, 0x801F },
            { "BGRA 1555_REV", 0x80E1,  0x8366, 0xFC00 }
        };
        GLuint tid[8];
        int i2, nok = 0;
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glGenTextures(8, tid);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glColor3ub(255, 255, 255);
        for (i2 = 0; i2 < 8; i2++) {
            unsigned short t2[4];
            int cx = (i2 % 4) * (W / 4), cy = (i2 / 4) * (H / 2);
            GLenum e2;
            t2[0] = t2[1] = t2[2] = t2[3] = cs[i2].w;
            glBindTexture(GL_TEXTURE_2D, tid[i2]);
            while (glGetError() != GL_NO_ERROR) { }
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, cs[i2].fmt, cs[i2].type, t2);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            e2 = glGetError();
            glTexCoord2f(0.25f, 0.25f);
            glBegin(GL_QUADS);
            glVertex2f((float)cx + 2, (float)cy + 2);
            glVertex2f((float)(cx + W / 4 - 2), (float)cy + 2);
            glVertex2f((float)(cx + W / 4 - 2), (float)(cy + H / 2 - 2));
            glVertex2f((float)cx + 2, (float)(cy + H / 2 - 2));
            glEnd();
            glFinish();
            if (e2 != GL_NO_ERROR) {
                printf("  --   %-14s refusé par GL (err 0x%x)\n", cs[i2].n, (unsigned)e2);
            } else {
                char lbl[64];
                nok++;
                sprintf(lbl, "texcross %s = rouge", cs[i2].n);
                check_near(lbl, cx + W / 8, cy + H / 4, 0xFF0000, 2);
            }
        }
        glDisable(GL_TEXTURE_2D);
        check_cond("texcross : au moins 4 couples 16 bits acceptés", nok >= 4);
        glDeleteTextures(8, tid);
    } else if (!strcmp(scene, "readpack")) {
        /* P1 — glReadPixels en GL_RGB, GL_PACK_ALIGNMENT = 1, largeur IMPAIRE
           (13 × 3 = 39 octets par ligne). Le plugin fabriquait son propre pas
           et ignorait les GL_PACK_* : il écrivait des lignes alignées sur 4,
           donc jusqu'à 3·(h−1) octets APRÈS le tampon de l'application (le
           « double free à la sortie » de SDL et des captures). Seize octets
           de garde à 0xA5 derrière la zone utile le disent sans ambiguïté. */
        int rw = 13, rh = 5, guardn = 16;
        unsigned char rp[13 * 5 * 3 + 16];
        int i2, badpx = 0, badguard = 0, tol = (BPP == 2) ? 8 : 0;
        glClearColor(32 / 255.0f, 160 / 255.0f, 192 / 255.0f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glFinish();
        memset(rp, 0xA5, sizeof(rp));
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(4, 4, rw, rh, GL_RGB, GL_UNSIGNED_BYTE, rp);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        for (i2 = 0; i2 < rw * rh; i2++) {
            int dr = (int)rp[i2 * 3] - 32, dg = (int)rp[i2 * 3 + 1] - 160,
                db = (int)rp[i2 * 3 + 2] - 192;
            if (dr < 0) dr = -dr;
            if (dg < 0) dg = -dg;
            if (db < 0) db = -db;
            if (dr > tol || dg > tol || db > tol) badpx++;
        }
        for (i2 = rw * rh * 3; i2 < rw * rh * 3 + guardn; i2++)
            if (rp[i2] != 0xA5) badguard++;
        printf("readpack : %d pixel(s) faux sur %d, %d octet(s) de garde écrasé(s)\n",
               badpx, rw * rh, badguard);
        check_cond("readpack : garde de 16 octets intacte", badguard == 0);
        check_cond("readpack : 13x5 pixels relus = couleur d'effacement", badpx == 0);
    } else if (!strcmp(scene, "pixstore")) {
        /* État de glPixelStorei sur les chemins hôte du plugin (07/10) :
           glDrawPixels, glBitmap, glReadPixels (couleur et profondeur) avec
           ALIGNMENT 1/2/4/8, ROW_LENGTH, SKIP_ROWS/SKIP_PIXELS et LSB_FIRST
           non nuls. Le plugin lisait ces mots sur le contexte du GLDriver au
           lieu de celui de GLEngine (docs/re/pixelstore.md) : image oblique,
           lecture ou écriture hors du tampon de l'application. Les zones de
           remplissage de la source sont MAGENTA (un octet de remplissage lu
           se voit), celles de la destination de glReadPixels à 0xA5 (un
           octet écrit hors du rectangle se voit). Référence : le rendu
           d'Apple (gltest diff) et les valeurs attendues ci-dessous. */
        static const unsigned char rc8[8][3] = {
            { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 0 },
            { 0, 255, 255 }, { 255, 128, 0 }, { 128, 0, 255 }, { 255, 255, 255 }
        };
        static unsigned char src[4096], dst[4096];
        static float fsrc[64], fdst[128];
        int al, i2, r, cc, bad, X, Y, stride;
        glClearColor(0, 0, 0, 1);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_DEPTH_TEST);
        /* (A) GL_RGB 13×5, ALIGNMENT 1, 2, 4, 8 */
        for (i2 = 0; i2 < 4; i2++) {
            al = 1 << i2;
            stride = (13 * 3 + al - 1) / al * al;
            memset(src, 0, sizeof(src));
            for (r = 0; r < 5; r++)
                for (cc = 0; cc < stride; cc++)
                    src[r * stride + cc] = (cc % 3 == 1) ? 0 : 255;  /* magenta */
            for (r = 0; r < 5; r++)
                for (cc = 0; cc < 13; cc++)
                    memcpy(src + r * stride + cc * 3, rc8[r], 3);
            X = 8 + i2 * 40; Y = 40;
            glPixelStorei(GL_UNPACK_ALIGNMENT, al);
            glRasterPos2f((float)X, (float)Y);
            glDrawPixels(13, 5, GL_RGB, GL_UNSIGNED_BYTE, src);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        /* (B) GL_RGBA 6×4 dans une image 10 de large : ROW_LENGTH 10,
           SKIP_ROWS 2, SKIP_PIXELS 3 */
        for (i2 = 0; i2 < 10 * 6; i2++) {
            src[i2 * 4] = 255; src[i2 * 4 + 1] = 0; src[i2 * 4 + 2] = 255; src[i2 * 4 + 3] = 255;
        }
        for (r = 0; r < 4; r++)
            for (cc = 0; cc < 6; cc++) {
                memcpy(src + ((2 + r) * 10 + 3 + cc) * 4, rc8[r + 4], 3);
                src[((2 + r) * 10 + 3 + cc) * 4 + 3] = 255;
            }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 10);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 2);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 3);
        glRasterPos2f(8, 80);
        glDrawPixels(6, 4, GL_RGBA, GL_UNSIGNED_BYTE, src);
        /* (C) GL_RGB 5×3, ALIGNMENT 2, ROW_LENGTH 7, SKIP_ROWS 1, SKIP_PIXELS 2
           (pas = 22 octets) */
        memset(src, 0, sizeof(src));
        for (i2 = 0; i2 < 22 * 4; i2++)
            src[i2] = (i2 % 22 < 21 && (i2 % 22) % 3 == 1) ? 0 : 255;
        for (r = 0; r < 3; r++)
            for (cc = 0; cc < 5; cc++)
                memcpy(src + (1 + r) * 22 + (2 + cc) * 3, rc8[r + 1], 3);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 7);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 2);
        glRasterPos2f(60, 80);
        glDrawPixels(5, 3, GL_RGB, GL_UNSIGNED_BYTE, src);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        /* (D) glBitmap : couleur raster rouge (glColor vert APRÈS
           glRasterPos), 9×6 en ALIGNMENT 1 puis 8 ; 40×4 dans une image de
           48 de large, SKIP_ROWS 1, SKIP_PIXELS 3, LSB_FIRST */
        for (i2 = 0; i2 < 2; i2++) {
            al = i2 ? 8 : 1;
            stride = i2 ? 8 : 2;
            memset(src, 0xFF, sizeof(src));     /* remplissage : bits allumés */
            for (r = 0; r < 6; r++) {
                unsigned char b0 = 0, b1 = 0x7F;       /* bits 9..15 : hors image */
                for (cc = 0; cc < 9; cc++)
                    if ((cc + r) % 3 == 0) {
                        if (cc < 8) b0 |= (unsigned char)(0x80 >> cc);
                        else b1 |= 0x80;
                    }
                src[r * stride] = b0;
                src[r * stride + 1] = b1;
            }
            glPixelStorei(GL_UNPACK_ALIGNMENT, al);
            glColor3f(1, 0, 0);
            glRasterPos2f((float)(120 + i2 * 20), 120);
            glColor3f(0, 1, 0);
            glBitmap(9, 6, 0, 0, 0, 0, src);
        }
        memset(src, 0xFF, sizeof(src));
        for (r = 0; r < 4; r++)
            for (cc = 0; cc < 40; cc++) {
                int bi = 3 + cc;
                unsigned char *byte = src + (1 + r) * 8 + bi / 8;
                if ((cc + 2 * r) % 5 < 2) *byte |= (unsigned char)(1 << (bi & 7));
                else *byte &= (unsigned char)~(1 << (bi & 7));
            }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 48);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 3);
        glPixelStorei(GL_UNPACK_LSB_FIRST, 1);
        glColor3f(0, 0, 1);
        glRasterPos2f(120, 80);
        glColor3f(1, 1, 1);
        glBitmap(40, 4, 0, 0, 0, 0, src);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        glPixelStorei(GL_UNPACK_LSB_FIRST, 0);
        /* (F) profondeur : glDrawPixels FLOAT 7×3, ALIGNMENT 8, ROW_LENGTH 9
           (36 octets, arrondis à 40 : 10 flottants par ligne), SKIP_ROWS 1,
           SKIP_PIXELS 1 ; relue plus bas par PACK_* */
        for (i2 = 0; i2 < 64; i2++) fsrc[i2] = 0.95f;
        for (r = 0; r < 3; r++)
            for (cc = 0; cc < 7; cc++)
                fsrc[(1 + r) * 10 + 1 + cc] = 0.1f + 0.2f * r + 0.05f * cc;
        glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 9);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 1);
        glDepthMask(GL_TRUE);
        glEnable(GL_DEPTH_TEST);            /* test coupé = profondeur non écrite */
        glDepthFunc(GL_ALWAYS);
        glRasterPos2f(200, 200);
        glDrawPixels(7, 3, GL_DEPTH_COMPONENT, GL_FLOAT, fsrc);
        glDisable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        glFinish();
        /* témoins des dessins (y depuis le haut : la ligne r d'une image posée
           en (X, Y) est à Y − 1 − r) */
        for (i2 = 0; i2 < 4; i2++)
            for (r = 0; r < 5; r++) {
                char lbl[64];
                unsigned long c = ((unsigned long)rc8[r][0] << 16) |
                                  ((unsigned long)rc8[r][1] << 8) | rc8[r][2];
                sprintf(lbl, "A align %d ligne %d gauche", 1 << i2, r);
                check(lbl, 8 + i2 * 40, 40 - 1 - r, c);
                sprintf(lbl, "A align %d ligne %d droite", 1 << i2, r);
                check(lbl, 8 + i2 * 40 + 12, 40 - 1 - r, c);
            }
        check("A rien après la ligne", 8 + 13, 39, 0);
        for (r = 0; r < 4; r++) {
            char lbl[64];
            unsigned long c = ((unsigned long)rc8[r + 4][0] << 16) |
                              ((unsigned long)rc8[r + 4][1] << 8) | rc8[r + 4][2];
            sprintf(lbl, "B ligne %d gauche", r);
            check(lbl, 8, 80 - 1 - r, c);
            sprintf(lbl, "B ligne %d droite", r);
            check(lbl, 13, 80 - 1 - r, c);
        }
        for (r = 0; r < 3; r++) {
            char lbl[64];
            unsigned long c = ((unsigned long)rc8[r + 1][0] << 16) |
                              ((unsigned long)rc8[r + 1][1] << 8) | rc8[r + 1][2];
            sprintf(lbl, "C ligne %d gauche", r);
            check(lbl, 60, 80 - 1 - r, c);
            sprintf(lbl, "C ligne %d droite", r);
            check(lbl, 64, 80 - 1 - r, c);
        }
        bad = 0;
        for (i2 = 0; i2 < 2; i2++)
            for (r = 0; r < 6; r++)
                for (cc = 0; cc < 11; cc++) {
                    unsigned long want = (cc < 9 && (cc + r) % 3 == 0) ? 0xFF0000 : 0;
                    if (px(120 + i2 * 20 + cc, 120 - 1 - r) != want) bad++;
                }
        printf("bitmap 9x6 : %d pixel(s) faux\n", bad);
        check_cond("D bitmap 9x6 align 1 et 8, couleur raster", bad == 0);
        bad = 0;
        for (r = 0; r < 4; r++)
            for (cc = 0; cc < 42; cc++) {
                unsigned long want = (cc < 40 && (cc + 2 * r) % 5 < 2) ? 0x0000FF : 0;
                if (px(120 + cc, 80 - 1 - r) != want) bad++;
            }
        printf("bitmap 40x4 : %d pixel(s) faux\n", bad);
        check_cond("D bitmap 40x4 ROW_LENGTH SKIP LSB_FIRST", bad == 0);
        check("D bitmap 40x4 premier pixel", 120, 79, 0x0000FF);
        /* (E) glReadPixels de l'image (A) align 1 : GL_RGB 13×5 en
           PACK_ALIGNMENT 1, 2, 8, puis GL_RGBA 6×4 en ROW_LENGTH 17,
           SKIP_ROWS 1, SKIP_PIXELS 2 */
        for (i2 = 0; i2 < 3; i2++) {
            int pa = i2 == 0 ? 1 : i2 == 1 ? 2 : 8, badg = 0;
            stride = (39 + pa - 1) / pa * pa;
            memset(dst, 0xA5, sizeof(dst));
            glPixelStorei(GL_PACK_ALIGNMENT, pa);
            glReadPixels(8, H - 40, 13, 5, GL_RGB, GL_UNSIGNED_BYTE, dst);
            bad = 0;
            for (r = 0; r < 5; r++)
                for (cc = 0; cc < 13; cc++)
                    if (memcmp(dst + r * stride + cc * 3, rc8[r], 3)) bad++;
            for (r = 0; r < 5; r++)
                for (cc = 39; cc < stride; cc++)
                    if (dst[r * stride + cc] != 0xA5) badg++;
            for (cc = 4 * stride + 39; cc < 4 * stride + 39 + 64; cc++)
                if (dst[cc] != 0xA5) badg++;
            {
                char lbl[80];
                printf("readpixels RGB align %d : %d pixel(s) faux, %d octet(s) hors image écrits\n",
                       pa, bad, badg);
                sprintf(lbl, "E ReadPixels RGB align %d", pa);
                check_cond(lbl, bad == 0 && badg == 0);
            }
        }
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        {
            int badg = 0;
            memset(dst, 0xA5, sizeof(dst));
            glPixelStorei(GL_PACK_ROW_LENGTH, 17);
            glPixelStorei(GL_PACK_SKIP_ROWS, 1);
            glPixelStorei(GL_PACK_SKIP_PIXELS, 2);
            glReadPixels(8, H - 40, 6, 4, GL_RGBA, GL_UNSIGNED_BYTE, dst);
            bad = 0;
            for (i2 = 0; i2 < 17 * 6; i2++) {
                int rr = i2 / 17 - 1, c2 = i2 % 17 - 2;
                if (rr >= 0 && rr < 4 && c2 >= 0 && c2 < 6) {
                    if (memcmp(dst + i2 * 4, rc8[rr], 3) || dst[i2 * 4 + 3] != 255) bad++;
                } else if (dst[i2 * 4] != 0xA5 || dst[i2 * 4 + 1] != 0xA5 ||
                           dst[i2 * 4 + 2] != 0xA5 || dst[i2 * 4 + 3] != 0xA5) badg++;
            }
            printf("readpixels RGBA ROW_LENGTH/SKIP : %d pixel(s) faux, %d hors image écrit(s)\n",
                   bad, badg);
            check_cond("E ReadPixels RGBA ROW_LENGTH 17 SKIP 1/2", bad == 0 && badg == 0);
        }
        /* profondeur relue : PACK_ROW_LENGTH 11, SKIP_ROWS 1, SKIP_PIXELS 2 */
        {
            int badg = 0;
            for (i2 = 0; i2 < 128; i2++) fdst[i2] = -1.0f;
            glPixelStorei(GL_PACK_ROW_LENGTH, 11);
            glPixelStorei(GL_PACK_SKIP_ROWS, 1);
            glPixelStorei(GL_PACK_SKIP_PIXELS, 2);
            glReadPixels(200, H - 200, 7, 3, GL_DEPTH_COMPONENT, GL_FLOAT, fdst);
            bad = 0;
            for (i2 = 0; i2 < 11 * 5; i2++) {
                int rr = i2 / 11 - 1, c2 = i2 % 11 - 2;
                if (rr >= 0 && rr < 3 && c2 >= 0 && c2 < 7) {
                    float want = 0.1f + 0.2f * rr + 0.05f * c2, d = fdst[i2] - want;
                    if (d < -0.002f || d > 0.002f) {
                        if (bad < 4) printf("  profondeur (%d,%d) = %g, attendu %g\n", rr, c2,
                                            fdst[i2], want);
                        bad++;
                    }
                } else if (fdst[i2] != -1.0f) badg++;
            }
            printf("profondeur : %d valeur(s) fausse(s), %d hors image écrite(s)\n", bad, badg);
            check_cond("F DrawPixels/ReadPixels profondeur ROW_LENGTH SKIP ALIGNMENT 8",
                       bad == 0 && badg == 0);
        }
        /* (G) stencil (tampon de 8 bits demandé pour cette scène) :
           glDrawPixels STENCIL_INDEX 5×3 en ALIGNMENT 1, ROW_LENGTH 6,
           SKIP_ROWS 1, SKIP_PIXELS 1 ; relu en PACK_ALIGNMENT 2, ROW_LENGTH 7
           (pas de 8 octets), SKIP_ROWS 1, SKIP_PIXELS 1 */
        {
            GLint sbits = 0;
            int badg = 0;
            glGetIntegerv(GL_STENCIL_BITS, &sbits);
            if (sbits >= 8) {
                memset(src, 0xEE, 64);
                for (r = 0; r < 3; r++)
                    for (cc = 0; cc < 5; cc++)
                        src[(1 + r) * 6 + 1 + cc] = (unsigned char)((r * 5 + cc + 1) * 7);
                glClearStencil(0);
                glClear(GL_STENCIL_BUFFER_BIT);
                glStencilMask(0xFF);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glPixelStorei(GL_UNPACK_ROW_LENGTH, 6);
                glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
                glPixelStorei(GL_UNPACK_SKIP_PIXELS, 1);
                glRasterPos2f(220, 150);
                glDrawPixels(5, 3, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, src);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
                glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
                glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
                memset(dst, 0xA5, 64);
                glPixelStorei(GL_PACK_ALIGNMENT, 2);
                glPixelStorei(GL_PACK_ROW_LENGTH, 7);
                glPixelStorei(GL_PACK_SKIP_ROWS, 1);
                glPixelStorei(GL_PACK_SKIP_PIXELS, 1);
                glReadPixels(220, H - 150, 5, 3, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE, dst);
                bad = 0;
                for (i2 = 0; i2 < 64; i2++) {
                    int rr = i2 / 8 - 1, c2 = i2 % 8 - 1;
                    if (rr >= 0 && rr < 3 && c2 >= 0 && c2 < 5) {
                        if (dst[i2] != (unsigned char)((rr * 5 + c2 + 1) * 7)) bad++;
                    } else if (dst[i2] != 0xA5) badg++;
                }
                printf("stencil : %d valeur(s) fausse(s), %d octet(s) hors image écrit(s)\n",
                       bad, badg);
                check_cond("G DrawPixels/ReadPixels stencil ROW_LENGTH SKIP ALIGNMENT 1/2",
                           bad == 0 && badg == 0);
                glPixelStorei(GL_PACK_ALIGNMENT, 4);
            } else
                printf("stencil : pas de tampon de stencil (%d bits), partie G sautée\n",
                       (int)sbits);
        }
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    } else if (!strcmp(scene, "pixsonde")) {
        /* RELEVÉ de l'état de glPixelStorei (07/10, docs/re/pixelstore.md) :
           un réglage par étape, puis un glDrawPixels, un glBitmap, un
           glReadPixels et un glClear. Avec POMPPC_GLTRACE=<dossier> et
           POMPPC_GLTRACE_STATE=1, sous le rendu d'Apple (POMPPC_GL_DISABLE=1),
           chaque glClear vide le bloc d'état : `tools/re/diffstate.py diff
           <dossier>` montre le mot que chaque étape a bougé. */
        static const struct { GLenum e; GLint v; const char *n; } st[] = {
            { 0, 0, "défaut" },
            { GL_UNPACK_ALIGNMENT, 1, "UNPACK_ALIGNMENT 1" },
            { GL_UNPACK_ALIGNMENT, 8, "UNPACK_ALIGNMENT 8" },
            { GL_UNPACK_ROW_LENGTH, 17, "UNPACK_ROW_LENGTH 17" },
            { GL_UNPACK_SKIP_ROWS, 3, "UNPACK_SKIP_ROWS 3" },
            { GL_UNPACK_SKIP_PIXELS, 5, "UNPACK_SKIP_PIXELS 5" },
            { GL_UNPACK_SWAP_BYTES, 1, "UNPACK_SWAP_BYTES 1" },
            { GL_UNPACK_LSB_FIRST, 1, "UNPACK_LSB_FIRST 1" },
            { GL_UNPACK_IMAGE_HEIGHT, 11, "UNPACK_IMAGE_HEIGHT 11" },
            { GL_UNPACK_SKIP_IMAGES, 2, "UNPACK_SKIP_IMAGES 2" },
            { GL_PACK_ALIGNMENT, 2, "PACK_ALIGNMENT 2" },
            { GL_PACK_ALIGNMENT, 8, "PACK_ALIGNMENT 8" },
            { GL_PACK_ROW_LENGTH, 19, "PACK_ROW_LENGTH 19" },
            { GL_PACK_SKIP_ROWS, 6, "PACK_SKIP_ROWS 6" },
            { GL_PACK_SKIP_PIXELS, 9, "PACK_SKIP_PIXELS 9" },
            { GL_PACK_SWAP_BYTES, 1, "PACK_SWAP_BYTES 1" },
            { GL_PACK_LSB_FIRST, 1, "PACK_LSB_FIRST 1" },
            { GL_PACK_IMAGE_HEIGHT, 13, "PACK_IMAGE_HEIGHT 13" },
            { GL_PACK_SKIP_IMAGES, 4, "PACK_SKIP_IMAGES 4" },
        };
        static unsigned char big[64 * 64 * 4], rb[64 * 64 * 4];
        int i2;
        for (i2 = 0; i2 < (int)(sizeof(st) / sizeof(st[0])); i2++) {
            if (st[i2].e)
                glPixelStorei(st[i2].e, st[i2].v);
            printf("étape %d : %s\n", i2, st[i2].n);
            glRasterPos2f(8, 8);
            glDrawPixels(4, 4, GL_RGBA, GL_UNSIGNED_BYTE, big);
            glBitmap(32, 2, 0, 0, 0, 0, big);
            glReadPixels(0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, rb);
            glClear(GL_COLOR_BUFFER_BIT);
            glFinish();
        }
    } else if (!strcmp(scene, "zoomsonde")) {
        /* RELEVÉ de l'état de glPixelZoom (05/12, docs/re/pixelzoom.md),
           même méthode que pixsonde : un zoom par étape, un glDrawPixels, un
           glClear qui vide le bloc d'état (POMPPC_GLTRACE_STATE=1, sous
           POMPPC_GL_DISABLE=1), puis `tools/re/diffstate.py diff`. Valeurs
           reconnaissables : chaque flottant est distinct des autres. */
        static const float zs[][2] = {
            { 1.0f, 1.0f }, { 1.0f, -1.0f }, { 2.0f, 3.0f }, { -1.0f, 1.0f },
            { 0.5f, 0.25f }, { -2.5f, 7.0f }, { 1.0f, 1.0f },
        };
        static unsigned char big[16 * 16 * 4];
        int i2;
        for (i2 = 0; i2 < (int)(sizeof(zs) / sizeof(zs[0])); i2++) {
            glPixelZoom(zs[i2][0], zs[i2][1]);
            printf("étape %d : glPixelZoom(%g, %g)\n", i2, zs[i2][0], zs[i2][1]);
            glRasterPos2f((float)(W / 2), (float)(H / 2));
            glDrawPixels(4, 4, GL_RGBA, GL_UNSIGNED_BYTE, big);
            glClear(GL_COLOR_BUFFER_BIT);
            glFinish();
        }
        glPixelZoom(1.0f, 1.0f);
    } else if (!strcmp(scene, "pixzoom")) {
        /* glPixelZoom sous glDrawPixels / glCopyPixels (05/12, iTunes Artwork
           à l'envers : docs/re/pixelzoom.md). Image 5×3 dont chaque pixel a
           sa couleur ; zooms entiers, fractionnaires, négatifs, nuls, avec
           GL_CULL_FACE ; glBitmap après un zoom (il ne se zoome pas). Repère
           y vers le HAUT (fenêtre GL). Référence : le même programme sous le
           rendu d'Apple (POMPPC_GL_DISABLE=1), comparé à l'octet sur l'hôte.
           Taille prévue : 256×256. */
        static const struct { float zx, zy; int x, y, cull, fmt; } cs[] = {
            {  1.0f,  1.0f,  10,  10, 0, 0 },   /* A témoin */
            {  1.0f, -1.0f,  30,  40, 0, 0 },   /* B iTunes Artwork */
            {  2.0f,  3.0f,  50,  10, 0, 0 },   /* C */
            { -1.0f,  1.0f,  90,  10, 0, 0 },   /* D */
            { -2.0f, -1.0f, 120,  40, 0, 0 },   /* E */
            {  1.5f,  0.5f,  10,  60, 0, 0 },   /* F fractionnaire */
            {  3.0f, -2.0f,  60, 100, 0, 0 },   /* G */
            {  1.0f, -1.0f, 150,  40, 1, 0 },   /* H CULL_FACE BACK */
            {  1.0f,  1.0f, 150,  60, 2, 0 },   /* I CULL_FACE FRONT */
            { -1.0f,  1.0f, 185,  60, 3, 0 },   /* J FrontFace CW, BACK */
            {  0.5f, -0.5f, 200, 100, 0, 0 },   /* K */
            {  1.0f, -1.0f, 130, 150, 0, 1 },   /* L GL_RGB, ALIGNMENT 1, ROW_LENGTH 7 */
            {  0.0f,  1.0f, 100, 200, 0, 0 },   /* M zoom nul : rien */
            {  2.0f, -3.0f,  20, 220, 0, 1 },   /* N GL_RGB zoomé */
        };
        unsigned char img[3 * 5 * 4], rgb[3 * 7 * 3];
        static const GLubyte bm[4] = { 0xA0, 0x50, 0xF0, 0x81 };
        int x2, y2, i2;
        for (y2 = 0; y2 < 3; y2++)
            for (x2 = 0; x2 < 5; x2++) {
                unsigned char *q = img + (y2 * 5 + x2) * 4;
                q[0] = (unsigned char)(40 + 50 * x2);
                q[1] = (unsigned char)(40 + 80 * y2);
                q[2] = 170; q[3] = 255;
            }
        memset(rgb, 0x33, sizeof(rgb));
        for (y2 = 0; y2 < 3; y2++)
            for (x2 = 0; x2 < 5; x2++) {
                unsigned char *q = rgb + (y2 * 7 + x2) * 3;
                q[0] = (unsigned char)(240 - 50 * x2);
                q[1] = (unsigned char)(40 + 80 * y2);
                q[2] = 60;
            }
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, 0, H, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        for (i2 = 0; i2 < (int)(sizeof(cs) / sizeof(cs[0])); i2++) {
            if (cs[i2].cull) {
                glEnable(GL_CULL_FACE);
                glCullFace(cs[i2].cull == 2 ? GL_FRONT : GL_BACK);
                glFrontFace(cs[i2].cull == 3 ? GL_CW : GL_CCW);
            }
            glPixelZoom(cs[i2].zx, cs[i2].zy);
            glRasterPos2i(cs[i2].x, cs[i2].y);
            if (cs[i2].fmt) {
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glPixelStorei(GL_UNPACK_ROW_LENGTH, 7);
                glDrawPixels(5, 3, GL_RGB, GL_UNSIGNED_BYTE, rgb);
                glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            } else
                glDrawPixels(5, 3, GL_RGBA, GL_UNSIGNED_BYTE, img);
            glDisable(GL_CULL_FACE);
            glCullFace(GL_BACK);
            glFrontFace(GL_CCW);
        }
        /* glCopyPixels du témoin A (10,10 5×3), zoomé */
        glPixelZoom(1.0f, -1.0f);
        glRasterPos2i(220, 40);
        glCopyPixels(10, 10, 5, 3, GL_COLOR);
        glPixelZoom(2.0f, 2.0f);
        glRasterPos2i(220, 60);
        glCopyPixels(10, 10, 5, 3, GL_COLOR);
        glPixelZoom(-1.0f, 1.0f);
        glRasterPos2i(240, 130);
        glCopyPixels(10, 10, 5, 3, GL_COLOR);
        glPixelZoom(1.0f, 1.0f);            /* sans zoom : l'orientation de la copie */
        glRasterPos2i(220, 170);
        glCopyPixels(10, 10, 5, 3, GL_COLOR);
        /* glBitmap sous un zoom : ne se zoome pas */
        glPixelZoom(3.0f, -2.0f);
        glColor3f(1.0f, 1.0f, 0.0f);
        glRasterPos2i(100, 170);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glBitmap(8, 4, 0, 0, 0, 0, bm);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelZoom(1.0f, 1.0f);
        glFinish();
    } else if (!strcmp(scene, "drawpack")) {
        /* P2 — glDrawPixels d'une image GL_RGB de largeur IMPAIRE avec
           GL_UNPACK_ALIGNMENT = 1 (39 octets par ligne) ; le plugin codait
           l'alignement 4 en dur et lisait 40 octets par ligne : image oblique
           et lecture hors du tampon source. Cinq lignes d'une couleur unie
           chacune : chaque couleur doit se retrouver EXACTEMENT 13 fois. */
        static const unsigned char rowc[5][3] = {
            { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 },
            { 255, 255, 0 }, { 0, 255, 255 }
        };
        unsigned char img2[13 * 5 * 3];
        int x2, y2, i2;
        for (y2 = 0; y2 < 5; y2++)
            for (x2 = 0; x2 < 13; x2++) {
                img2[(y2 * 13 + x2) * 3 + 0] = rowc[y2][0];
                img2[(y2 * 13 + x2) * 3 + 1] = rowc[y2][1];
                img2[(y2 * 13 + x2) * 3 + 2] = rowc[y2][2];
            }
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glRasterPos2f((float)(W / 4), (float)(H / 2));
        glDrawPixels(13, 5, GL_RGB, GL_UNSIGNED_BYTE, img2);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glFinish();
        for (i2 = 0; i2 < 5; i2++) {
            char lbl[64];
            unsigned long c = ((unsigned long)rowc[i2][0] << 16) |
                              ((unsigned long)rowc[i2][1] << 8) | rowc[i2][2];
            long n2 = count_color(c);
            sprintf(lbl, "drawpack ligne %d : 13 pixels (%ld)", i2, n2);
            check_cond(lbl, n2 == 13);
        }
    } else if (!strcmp(scene, "texdelmid")) {
        /* P10 — glDeleteTextures ENTRE deux primitives. Le plugin fermait la
           série de dessins bruts APRÈS avoir écrit TEX_DESTROY : l'hôte
           exécutait le dessin qui utilise la texture une fois celle-ci
           détruite. La moitié gauche doit rester rouge. */
        static const GLubyte one_r[3] = { 255, 0, 0 };
        static const GLubyte one_g[3] = { 0, 255, 0 };
        GLuint id[2];
        int i2;
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glGenTextures(2, id);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        for (i2 = 0; i2 < 2; i2++) {
            glBindTexture(GL_TEXTURE_2D, id[i2]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 1, 1, 0, GL_RGB, GL_UNSIGNED_BYTE,
                         i2 ? one_g : one_r);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glColor3ub(255, 255, 255);
        glTexCoord2f(0.5f, 0.5f);
        glBindTexture(GL_TEXTURE_2D, id[0]);
        glBegin(GL_QUADS);
        glVertex2f(0, 0); glVertex2f((float)W / 2, 0);
        glVertex2f((float)W / 2, (float)H); glVertex2f(0, (float)H);
        glEnd();
        /* ICI : aucun glFinish, aucun vidage — la suppression tombe entre les
           deux primitives, comme dans un jeu qui libère un atlas. */
        glDeleteTextures(1, &id[0]);
        glBindTexture(GL_TEXTURE_2D, id[1]);
        glBegin(GL_QUADS);
        glVertex2f((float)W / 2, 0); glVertex2f((float)W, 0);
        glVertex2f((float)W, (float)H); glVertex2f((float)W / 2, (float)H);
        glEnd();
        glFinish();
        glDisable(GL_TEXTURE_2D);
        check("texdelmid avant la suppression", W / 4, H / 2, 0xFF0000);
        check("texdelmid après la suppression", 3 * W / 4, H / 2, 0x00FF00);
        glDeleteTextures(1, &id[1]);
    } else if (!strcmp(scene, "vbocolor")) {
        /* P13 — le MÊME tampon de sommets dessiné trois fois avec trois
           glColor différents. La clé du cache de tampons hôte de la v14 ne
           retenait que (format, vmin, nverts), et QGPU_VF_COLOR était toujours
           posé : les deuxième et troisième passages reprenaient la couleur du
           premier. Trois carrés : rouge, vert, bleu.
           (POMPPC_GL_VBO=0 contourne le cache : la scène doit alors passer.) */
        typedef void (*GenBuffersFn)(GLsizei, GLuint *);
        typedef void (*BindBufferFn)(GLenum, GLuint);
        typedef void (*BufferDataFn)(GLenum, long, const GLvoid *, GLenum);
        typedef void (*DeleteBuffersFn)(GLsizei, const GLuint *);
        GenBuffersFn gen_buffers = (GenBuffersFn)gl_sym("glGenBuffers", "glGenBuffersARB");
        BindBufferFn bind_buffer = (BindBufferFn)gl_sym("glBindBuffer", "glBindBufferARB");
        BufferDataFn buffer_data = (BufferDataFn)gl_sym("glBufferData", "glBufferDataARB");
        DeleteBuffersFn delete_buffers =
            (DeleteBuffersFn)gl_sym("glDeleteBuffers", "glDeleteBuffersARB");
        float cellw = W / 8.0f, q[8];
        GLuint vbuf;
        int i2;
        if (!gen_buffers || !bind_buffer || !buffer_data || !delete_buffers) {
            fprintf(stderr, "VBO entry points unavailable\n");
            return 4;
        }
        q[0] = 0;     q[1] = 0;
        q[2] = cellw; q[3] = 0;
        q[4] = cellw; q[5] = cellw;
        q[6] = 0;     q[7] = cellw;
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        gen_buffers(1, &vbuf);
        bind_buffer(0x8892, vbuf);
        buffer_data(0x8892, sizeof(q), q, 0x88E4);
        glEnableClientState(GL_VERTEX_ARRAY);
        glVertexPointer(2, GL_FLOAT, 0, 0);
        for (i2 = 0; i2 < 3; i2++) {
            glPushMatrix();
            glTranslatef(i2 * 2 * cellw + cellw / 2, H / 2.0f - cellw / 2, 0);
            glColor3ub((GLubyte)(i2 == 0 ? 255 : 0), (GLubyte)(i2 == 1 ? 255 : 0),
                       (GLubyte)(i2 == 2 ? 255 : 0));
            glDrawArrays(GL_QUADS, 0, 4);
            glPopMatrix();
        }
        glDisableClientState(GL_VERTEX_ARRAY);
        bind_buffer(0x8892, 0);
        delete_buffers(1, &vbuf);
        glFinish();
        check("vbocolor passage 1 rouge", (int)(cellw), H / 2, 0xFF0000);
        check("vbocolor passage 2 vert", (int)(3 * cellw), H / 2, 0x00FF00);
        check("vbocolor passage 3 bleu", (int)(5 * cellw), H / 2, 0x0000FF);
    } else if (!strcmp(scene, "rawprim")) {
        /* S2 — points et lignes TEXTURÉS par glDrawArrays (chemin brut v7).
           Le repli logiciel les dessinait avec le chemin « sans texture » :
           sprites de particules unis. Texture rouge unie, couleur primaire
           VERTE, étage en GL_REPLACE : tout ce qui est dessiné est ROUGE, et
           du vert quelque part signe le chemin non texturé. */
        static const GLubyte one_r[3] = { 255, 0, 0 };
        GLfloat vp2[8], tc2[8];
        GLuint id;
        int px1 = W / 4, px2 = W / 2, py = H / 4, ly = H / 2, i2;
        glClearColor(0, 0, 0.25f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 1, 1, 0, GL_RGB, GL_UNSIGNED_BYTE, one_r);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glColor3ub(0, 255, 0);
        vp2[0] = px1 + 0.5f; vp2[1] = py + 0.5f;        /* deux points */
        vp2[2] = px2 + 0.5f; vp2[3] = py + 0.5f;
        vp2[4] = 8.5f;       vp2[5] = ly + 0.5f;        /* un segment */
        vp2[6] = W - 8.5f;   vp2[7] = ly + 0.5f;
        for (i2 = 0; i2 < 4; i2++) { tc2[i2 * 2] = 0.5f; tc2[i2 * 2 + 1] = 0.5f; }
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glVertexPointer(2, GL_FLOAT, 0, vp2);
        glTexCoordPointer(2, GL_FLOAT, 0, tc2);
        glPointSize(1.0f);
        glDrawArrays(GL_POINTS, 0, 2);
        glDrawArrays(GL_LINES, 2, 2);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);
        glFinish();
        glDisable(GL_TEXTURE_2D);
        check("rawprim point 1 texturé", px1, py, 0xFF0000);
        check("rawprim point 2 texturé", px2, py, 0xFF0000);
        check("rawprim ligne texturée", W / 2, ly, 0xFF0000);
        check_cond("rawprim : aucun pixel vert (chemin non texturé)",
                   count_color(0x00FF00) == 0);
        glDeleteTextures(1, &id);
    } else if (!strcmp(scene, "offset")) {
        /* H4 — un argument hors bornes fait répondre BAD_ARG au cœur, qui
           abandonne TOUT LE RESTE du flux, SURF_PRESENT compris : ce qui est
           dessiné APRÈS disparaît. Ici, un glPolygonOffset extrême puis un
           glPolygonOffset NaN, chacun suivi d'un témoin. Le test de
           profondeur est éteint : l'offset ne peut pas changer l'image, seule
           la survie du flux est en jeu. */
        union { unsigned int u; float f; } nanv;
        float band = H / 4.0f;
        nanv.u = 0x7FC00000u;                    /* NaN silencieux */
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(1.0e6f, 1.0e6f);
        glColor3ub(255, 128, 0);                 /* bande 0 : peut disparaître */
        glRectf(0, 0, (float)W, band);
        glColor3ub(255, 0, 255);                 /* bande 1 : TÉMOIN */
        glRectf(0, band, (float)W, 2 * band);
        glPolygonOffset(nanv.f, nanv.f);
        glColor3ub(0, 255, 255);                 /* bande 2 : peut disparaître */
        glRectf(0, 2 * band, (float)W, 3 * band);
        glPolygonOffset(0, 0);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glColor3ub(255, 255, 0);                 /* bande 3 : TÉMOIN */
        glRectf(0, 3 * band, (float)W, (float)H);
        glFinish();
        printf("  bandes : %06lx %06lx %06lx %06lx\n",
               px(W / 2, (int)(band / 2)), px(W / 2, (int)(band * 1.5f)),
               px(W / 2, (int)(band * 2.5f)), px(W / 2, (int)(band * 3.5f)));
        check("offset : témoin après un offset extrême", W / 2, (int)(band * 1.5f), 0xFF00FF);
        check("offset : témoin après un offset NaN", W / 2, (int)(band * 3.5f), 0xFFFF00);
    } else if (!strcmp(scene, "forkdraw")) {
        /* P8 — un fork() SANS exec (Safari et WebKit le font) : l'enfant
           hérite la tranche, le port Mach et tout l'état du plugin, et écrit
           dans LE MÊME flux que le père. Sans pthread_atfork, le père voit
           son flux mélangé à celui de l'enfant. L'enfant efface en blanc et
           dessine, puis _exit ; le père redessine ensuite SON image et la
           vérifie.
           ATTENTION : si l'enfant hérite un verrou déjà pris, il peut se
           bloquer — l'attente est donc bornée (10 s) et suivie d'un kill.
           Cette scène est la dernière de la liste des jobs pour cette
           raison. */
        pid_t pid;
        int st = 0, i2 = 0;
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glColor3ub(255, 0, 0);
        glRectf(0, 0, (float)W / 2, (float)H);
        glFinish();
        fflush(stdout);
        pid = fork();
        if (pid == 0) {
            glClearColor(1, 1, 1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glColor3ub(0, 0, 0);
            glRectf(0, 0, (float)W, (float)H);
            glFinish();
            _exit(0);                /* jamais exit() : pas d'atexit hérité */
        }
        if (pid < 0) {
            printf("forkdraw : fork impossible\n");
            failures++;
        } else {
            for (i2 = 0; i2 < 100; i2++) {
                if (waitpid(pid, &st, WNOHANG) == pid) break;
                usleep(100000);
            }
            if (i2 >= 100) {
                printf("forkdraw : l'enfant ne rend pas la main (10 s), tué\n");
                kill(pid, SIGKILL);
                waitpid(pid, &st, 0);
                failures++;
            }
            glClearColor(0, 0, 1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glColor3ub(0, 255, 0);
            glRectf(0, 0, (float)W / 2, (float)H);
            glFinish();
            check("forkdraw : image du père après le fork", W / 4, H / 2, 0x00FF00);
            check("forkdraw : fond du père intact", 3 * W / 4, H / 2, 0x0000FF);
        }
    } else if (!strcmp(scene, "spin")) {
        int frames = 60, f, i;
        double t0;
        glEnable(GL_DEPTH_TEST);
        glMatrixMode(GL_PROJECTION); glLoadIdentity();
        glFrustum(-1, 1, -1, 1, 1.5, 10);
        glMatrixMode(GL_MODELVIEW);
        t0 = now();
        for (f = 0; f < frames; f++) {
            glClearColor(0.1f, 0.1f, 0.2f, 1);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glLoadIdentity();
            glTranslatef(0, 0, -4);
            glRotatef(f * 6.0f, 1, 1, 0);
            glBegin(GL_TRIANGLES);
            for (i = 0; i < 400; i++) {
                float a = i * 0.0157f, b = a + 0.0157f;
                glColor3f(1, (i % 20) / 20.0f, 0); glVertex3f(0, 0, 1);
                glColor3f(0, 1, (i % 7) / 7.0f); glVertex3f((float)__builtin_cos(a), (float)__builtin_sin(a), 0);
                glColor3f(0, 0, 1); glVertex3f((float)__builtin_cos(b), (float)__builtin_sin(b), 0);
            }
            glEnd();
            glFinish();
        }
        printf("spin : %d images %dx%d, 400 triangles chacune : %.2f img/s\n",
               frames, W, H, frames / (now() - t0));
    } else {
        /* Scène inconnue : un nom mal tapé dans la liste d'un job rendait 0,
           « OK (0 échec) » et un PPM noir — un faux vert parfait (T2). */
        printf("scène inconnue : « %s »\n", scene);
        CGLSetCurrentContext(0);
        CGLDestroyContext(ctx);
        return 5;
    }

    {
        FILE *fp = fopen(out, "wb");
        fprintf(fp, "P6\n%d %d\n255\n", W, H);
        int x;
        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++) {
                unsigned long c = px(x, y);
                unsigned char rgb[3];
                rgb[0] = (unsigned char)(c >> 16);
                rgb[1] = (unsigned char)(c >> 8);
                rgb[2] = (unsigned char)c;
                fwrite(rgb, 1, 3, fp);
            }
        fclose(fp);
    }
    CGLSetCurrentContext(0);
    CGLDestroyContext(ctx);
    printf("%s (%d échec(s))\n", failures ? "ÉCHEC" : "OK", failures);
    return failures ? 1 : 0;
    }
}
