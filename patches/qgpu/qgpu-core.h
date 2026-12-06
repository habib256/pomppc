/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 VERHILLE Arnaud */
/*
 * qgpu-core.h — exécuteur du flux de commandes « qgpu », indépendant de QEMU.
 *
 * Le cœur analyse le flux (mots big-endian, cf. qgpu_proto.h), tient les
 * objets (contextes, surfaces) et délègue le rendu à un backend :
 *   - qgpu_backend_soft : rasteriseur logiciel de référence (toujours présent) ;
 *   - qgpu_backend_gl   : OpenGL hors écran (CGL sur macOS, EGL sur Linux),
 *                         c'est LUI qui fait travailler le GPU hôte.
 *
 * Aucune dépendance QEMU : le même code est lié dans le device qgpu-pci.c et
 * dans tests/qgpu_core_test.c, qui l'exécute nativement sur l'hôte.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 */
#ifndef QGPU_CORE_H
#define QGPU_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "qgpu_proto.h"

typedef struct QgpuCore QgpuCore;

enum { QGPU_PRIM_TRIANGLES = 0, QGPU_PRIM_LINES = 1, QGPU_PRIM_POINTS = 2 };

typedef struct QgpuSurface {
    bool     used;
    bool     has_depth;            /* v2 : QGPU_FMT_FLAG_DEPTH */
    bool     has_stencil;          /* v6 : QGPU_FMT_FLAG_STENCIL (implique has_depth) */
    uint32_t width, height, format;
    void    *priv;                 /* propriété du backend */
} QgpuSurface;

/* État GL d'un contexte (v2), indexé par QGPU_SK_*. ALPHA_REF est gardé en
   bits IEEE, comme sur le fil. */
typedef struct QgpuState {
    uint32_t v[QGPU_SK_COUNT];
} QgpuState;

/* Texture (v3, v10). Les niveaux sont tenus par le cœur, en ARGB hôte-natif
   — ou, pour une texture de profondeur, en flottants hôte-natifs rangés bit à
   bit dans les mêmes mots (qgpu_u2f) : le backend logiciel les échantillonne
   directement, le backend GL les recopie dans ses objets texture (dirty). Les
   conversions de format et la décompression S3TC sont faites par le cœur :
   un backend ne voit jamais que ces deux formes. */
#define QGPU_TEX_FACES 6            /* cartes de cube ; les autres cibles : face 0 */

typedef struct QgpuTexLevel {
    uint32_t  w, h, d;              /* d = 1 sauf en 3D */
    uint32_t  fmt;                  /* v10 : format de base de CE niveau */
    uint32_t *px;                   /* NULL si le niveau n'est pas défini ;
                                       w·h·d mots, tranche par tranche */
    /* 27/09 (copie GPU) : le contenu de ce niveau n'existe que dans l'objet
       texture du backend (SURF_TEX / COPY_TEX faits par be->tex_copy) ; px
       est PÉRIMÉ — taille et format restent justes. Le cœur le rapatrie
       (be->tex_fetch) avant d'y lire ou d'y écrire en partie. */
    bool      gpu;
} QgpuTexLevel;

typedef struct QgpuTexture {
    bool         used;
    uint32_t     target;            /* v10 : QGPU_TT_* (QGPU_TT_2D en v3–v9) */
    uint32_t     nfaces;            /* 6 pour une carte de cube, 1 sinon */
    uint32_t     base_format;       /* format de base du niveau de base (face 0) */
    uint32_t     min_filter, mag_filter, wrap_s, wrap_t;
    /* v10 */
    uint32_t     wrap_r;
    uint32_t     border;            /* 0xAARRGGBB */
    float        min_lod, max_lod, lod_bias;
    uint32_t     base_level, max_level;
    uint32_t     compare_mode, compare_func, depth_mode;
    bool         gen_mipmap;
    QgpuTexLevel level[QGPU_TEX_FACES][QGPU_MAX_TEX_LEVELS];
    uint32_t     dirty[QGPU_TEX_FACES];  /* bit n : niveau n de la face modifié
                                            depuis la dernière synchro */
    bool         params_dirty;
    /* Reste du 29/09 : bit n = le niveau n de la face a été refusé par le
       plafond mémoire (QGPU_ST_NO_MEM) à sa dernière définition. Ses
       sous-mises à jour (TEX_SUBIMAGE, COPY_TEX) rendent alors NO_MEM, non
       fatal, au lieu d'un BAD_ARG qui arrêterait la soumission. */
    uint32_t     nomem[QGPU_TEX_FACES];
    void        *priv;              /* propriété du backend */
} QgpuTexture;

/* Nombre de niveaux utilisables À PARTIR DU NIVEAU DE BASE (0 = texture
   incomplète : le texturage de l'unité est coupé, comme en OpenGL). */
uint32_t qgpu_texture_levels(const QgpuTexture *t);

/* v10 : vrai si la texture rend une valeur de profondeur (format de base
   GL_DEPTH_COMPONENT) ; son environnement la voit alors avec le format
   qgpu_texture_env_format(). */
static inline bool qgpu_texture_is_depth(const QgpuTexture *t)
{
    return t->base_format == 0x1902;
}

/* v10 : format de base VU PAR L'ENVIRONNEMENT de texture : le format de base,
   sauf pour une texture de profondeur, qui se présente selon son
   QGPU_TP_DEPTH_MODE (luminance, intensité ou alpha). */
static inline uint32_t qgpu_texture_env_format(const QgpuTexture *t)
{
    return qgpu_texture_is_depth(t) ? t->depth_mode : t->base_format;
}

/* v8 : requête d'occlusion. Le cœur tient l'état d'ouverture (une seule active
   par contexte, cf. qgpu_proto.h) ; le backend tient le COMPTE, parce que lui
   seul sait quels fragments passent : le backend de référence incrémente
   `samples` au fil de la rastérisation, le backend OpenGL le lit dans son objet
   de requête à la fermeture. */
typedef struct QgpuQuery {
    bool     used;                 /* un QUERY_BEGIN a déjà eu lieu sur cet id */
    bool     active;               /* entre BEGIN et END */
    uint64_t samples;              /* fragments passés (saturé sur le fil) */
    void    *priv;                 /* propriété du backend */
} QgpuQuery;

/* v8 : motif de pointillé de polygone d'un contexte, 32 lignes de 32 bits,
   ligne 0 = yw 0 = BAS de l'image (convention glPolygonStipple). */
typedef struct QgpuStipple {
    uint32_t row[32];
} QgpuStipple;

/* ── v7 : état de l'étage géométrique, par contexte ──────────────────────────
 *
 * Tout est en flottants hôte-natifs, déjà validé par le cœur (pas de NaN, pas
 * d'infini, bornes d'OpenGL respectées) : un backend lit et applique.
 * Les matrices sont dans l'ORDRE COLONNE d'OpenGL (m[0..3] = 1re colonne),
 * comme sur le fil et comme glLoadMatrixf les veut. */
typedef struct QgpuLight {
    bool  enabled;
    float ambient[4], diffuse[4], specular[4];
    float position[4];             /* EN COORDONNÉES ŒIL ; w = 0 : directionnelle */
    float spot_dir[3];             /* idem, coordonnées œil */
    float spot_exp, spot_cutoff;   /* cutoff : 0..90, ou 180 = pas de spot */
    float att[3];                  /* constante, linéaire, quadratique */
} QgpuLight;

typedef struct QgpuMaterial {
    float ambient[4], diffuse[4], specular[4], emission[4];
    float shininess;
} QgpuMaterial;

typedef struct QgpuTexgen {
    bool     enabled;
    uint32_t mode;                 /* QGPU_TG_* */
    float    obj_plane[4];
    float    eye_plane[4];         /* déjà en coordonnées œil */
} QgpuTexgen;

typedef struct QgpuClipPlane {
    bool  enabled;
    float eq[4];                   /* coordonnées œil ; garde eq·p >= 0 */
} QgpuClipPlane;

typedef struct QgpuGeom {
    float mtx[QGPU_MTX_COUNT][16];         /* modèle-vue, projection, textures 0..3 */
    QgpuLight     light[QGPU_MAX_LIGHTS];
    QgpuMaterial  mat[2];                  /* 0 = face avant, 1 = face arrière */
    float         lm_ambient[4];           /* ambiante du modèle d'éclairage */
    QgpuTexgen    texgen[QGPU_MAX_UNITS][4];   /* [unité][S,T,R,Q] */
    QgpuClipPlane clip[QGPU_MAX_CLIP_PLANES];
    /* valeurs courantes des attributs absents du format de sommet */
    float cur_normal[3], cur_color[4], cur_sec[3], cur_fog;
    float cur_tex[QGPU_MAX_UNITS][4];
    int32_t vp[4];                         /* viewport GL : origine EN BAS à gauche */
    bool    vp_set;                        /* un VIEWPORT a été posé */
    float   depth_near, depth_far;
} QgpuGeom;

/* ── v16 : programmes ARB, par contexte ──────────────────────────────────────
 *
 * Le cœur tient le texte (validé : ASCII, en-tête de la cible), les
 * paramètres locaux et l'état lié/actif ; le backend compile (prog_string) et
 * garde son objet dans `priv`. Les paramètres d'environnement sont ceux du
 * CONTEXTE (un jeu par cible). Les drapeaux `dirty` sont posés par le cœur et
 * effacés par le backend quand il a poussé les valeurs, comme pour les
 * textures. Les indices : 0 = sommets, 1 = fragments (QGPU_PROG_VP / _FP). */
enum { QGPU_PROG_VP = 0, QGPU_PROG_FP = 1, QGPU_PROG_GLSL = 2 };

/* v21 : un uniform déclaré d'un programme GLSL (GLSL_UNIFORM). `dirty` : ses
   valeurs ont changé depuis que le backend les a poussées (posé par le cœur,
   effacé par le backend). */
typedef struct QgpuGlslUniform {
    char     name[QGPU_MAX_GLSL_NAME + 1];
    uint32_t type;                 /* QGPU_GT_* */
    uint32_t count;                /* taille de tableau, >= 1 */
    uint32_t slot;                 /* emplacement de base (vec4) */
    bool     dirty;
    int32_t  host_loc;             /* backend : emplacement hôte, -1 = inactif */
} QgpuGlslUniform;

/* v21 : définition d'un programme GLSL. Le cœur garde les textes, les noms et
   les valeurs ; le backend compile au GLSL_LINK et range son objet dans
   QgpuProgram.priv. `val` : table de QGPU_MAX_GLSL_SLOTS emplacements de 4
   mots, bruts (flottants IEEE ou entiers selon le type qui les couvre). */
typedef struct QgpuGlsl {
    uint32_t  nsrc;
    uint32_t  stage[QGPU_MAX_GLSL_SRC];      /* QGPU_GLSL_VERTEX / _FRAGMENT */
    char     *src[QGPU_MAX_GLSL_SRC];        /* NUL-terminés */
    uint32_t  src_len[QGPU_MAX_GLSL_SRC];
    char     *attr[QGPU_MAX_GLSL_ATTRIBS];   /* nom lié à l'emplacement k, ou NULL */
    uint32_t  nunif;
    QgpuGlslUniform *unif;                   /* QGPU_MAX_GLSL_UNIFORMS, alloué */
    uint32_t (*val)[4];                      /* QGPU_MAX_GLSL_SLOTS, alloué */
    uint16_t *slot_unif;                     /* emplacement → 1 + uniform, 0 = aucun */
    bool      has_vs, has_fs;                /* posés au GLSL_LINK */
    bool      defined;                       /* GLSL_LINK vu depuis le dernier SOURCE */
    char     *log;                           /* journal de l'hôte (GLSL_LINK) */
    /* cibles échantillonnées par unité d'image (QGPU_FPS_*), d'après les
       samplers déclarés et leurs valeurs ; refait par le cœur quand une valeur
       de sampler change (samples_dirty). */
    uint8_t   samples[QGPU_MAX_IMAGE_UNITS];
    bool      samples_dirty;
} QgpuGlsl;

typedef struct QgpuProgram {
    bool      used;
    uint32_t  target;              /* QGPU_PT_VERTEX / QGPU_PT_FRAGMENT */
    char     *text;                /* NUL-terminé, NULL tant que PROG_STRING n'a
                                      pas été reçu */
    uint32_t  len;
    bool      compiled;            /* le backend a accepté `text` */
    bool      broken;              /* le backend a REFUSÉ `text` : dessin jeté */
    float   (*local)[4];           /* QGPU_MAX_PROG_PARAMS × 4, alloué à la création */
    uint32_t  local_hi;            /* 1 + plus grand indice jamais posé */
    bool      local_dirty;
    /* 27/09 : cibles que le texte de fragments ÉCHANTILLONNE, par unité
       (« texture[u], 2D » : bits QGPU_FPS_*), lues au PROG_STRING. Une unité
       échantillonnée sans texture liée doit rendre la texture 0 (noir), pas
       ce qu'un dessin précédent y a laissé (carrosserie de Colin McRae). */
    uint8_t   fp_samples[QGPU_MAX_IMAGE_UNITS];
    QgpuGlsl *glsl;                /* v21 : cible QGPU_PT_GLSL, sinon NULL */
    void     *priv;                /* propriété du backend */
    uint32_t  mem;                 /* 29/09 : octets comptés (QgpuCore.mem_*) */
    /* Bug hunt 3 : refus de mémoire (QGPU_ST_NO_MEM) sur ce programme.
       Case LIBRE (used faux) : PROG_CREATE refusé — la case se souvient de la
       cible, et toute commande qui la vise rend NO_MEM (non fatal) au lieu
       d'un BAD_ARG fatal ; liée, elle jette les dessins (broken posé).
       Case PRISE : un texte de la définition en cours a été refusé — GLSL_LINK
       rend NO_MEM et laisse le programme cassé. glsl_restart l'efface. */
    bool      nomem;
} QgpuProgram;
#define QGPU_FPS_1D     0x01
#define QGPU_FPS_2D     0x02
#define QGPU_FPS_3D     0x04
#define QGPU_FPS_CUBE   0x08
#define QGPU_FPS_RECT   0x10

typedef struct QgpuProgSet {
    QgpuProgram prog[QGPU_MAX_PROG];
    int32_t     bound[3];          /* [VP, FP, GLSL] : id lié, -1 si aucun */
    float       env[2][QGPU_MAX_PROG_PARAMS][4];
    uint32_t    env_hi[2];         /* 1 + plus grand indice jamais posé */
    bool        env_dirty[2];
} QgpuProgSet;

typedef struct QgpuContext {
    bool        used;
    int32_t     surf;              /* surface liée, -1 si aucune */
    QgpuState   st;
    QgpuGeom    gm;                /* v7 */
    QgpuStipple stip;              /* v8 : pointillé de polygone */
    int32_t     query;             /* v8 : requête ouverte, -1 si aucune */
    QgpuProgSet prg;               /* v16 : programmes ARB */
} QgpuContext;

/* v16 : le programme qui AGIT sur la cible `which` (QGPU_PROG_VP / _FP) : lié,
   clé d'activation à 1, texte accepté. NULL sinon. Un programme lié, actif et
   CASSÉ rend aussi NULL : c'est le cœur qui jette le dessin avant d'appeler le
   backend (garde « programme cassé » du dessin brut, BAD_ARG non fatal). */
static inline QgpuProgram *qgpu_prog_active(const QgpuState *st, QgpuProgSet *pg,
                                            int which)
{
    uint32_t key = which == QGPU_PROG_VP ? QGPU_SK_VERTEX_PROGRAM
                                         : QGPU_SK_FRAGMENT_PROGRAM;
    QgpuProgram *p;
    if (!pg || !st->v[key] || pg->bound[which] < 0) {
        return NULL;
    }
    p = &pg->prog[pg->bound[which]];
    /* Bug hunt 4 : la cible aussi — un lien ne doit jamais faire exécuter un
       programme GLSL ou de l'autre étage (prog_retarget, ceinture). */
    if (p->target != (which == QGPU_PROG_VP ? QGPU_PT_VERTEX : QGPU_PT_FRAGMENT)) {
        return NULL;
    }
    return (p->used && p->compiled && !p->broken) ? p : NULL;
}

/* v21 : le programme GLSL qui AGIT sur les dessins bruts : lié, défini et
   accepté par l'hôte. NULL sinon (un programme lié mais cassé ou jamais lié
   fait jeter le dessin par le cœur avant le backend). */
static inline QgpuProgram *qgpu_glsl_active(QgpuProgSet *pg)
{
    QgpuProgram *p;
    if (!pg || pg->bound[QGPU_PROG_GLSL] < 0) {
        return NULL;
    }
    p = &pg->prog[pg->bound[QGPU_PROG_GLSL]];
    return (p->used && p->glsl && p->compiled && !p->broken) ? p : NULL;
}

void qgpu_state_init(QgpuState *st);
/* v10 : paramètres de point (chemin brut). */
bool  qgpu_points_plain(const QgpuState *st);
/* A4 : clés tirées d'un STATE_BLOCK (a = ses arguments ; v reçoit
   QGPU_SK_COUNT mots, les clés chaudes à 0). */
void  qgpu_state_block_compute(const uint32_t *a, const QgpuState *cur, uint32_t *v);
float qgpu_point_size(const QgpuState *st, float d);
void qgpu_geom_init(QgpuGeom *gm);              /* v7 : valeurs initiales d'OpenGL */
void qgpu_stipple_init(QgpuStipple *sp);        /* v8 : tout à 1, comme en OpenGL */

/* v8 : mot du motif de pointillé à employer pour la ligne de SURFACE `ys`
   d'une surface de hauteur `h`. Le motif est indexé par la coordonnée fenêtre
   OpenGL yw = h − ys (cf. qgpu_proto.h) ; la fonction est ici pour que les deux
   backends ne puissent pas en avoir deux idées. */
static inline uint32_t qgpu_stipple_row(const QgpuStipple *sp, uint32_t h, int ys)
{
    return sp->row[(uint32_t)(((int)h - ys) % 32 + 32) % 32];
}

/* v8 : le bit du motif pour la colonne x (bit 31 = x 0, cf. qgpu_proto.h). */
static inline bool qgpu_stipple_bit(uint32_t row, int x)
{
    return (row >> (31 - (uint32_t)(((x) % 32 + 32) % 32))) & 1u;
}

/* v7 : offset (en mots) de l'attribut `bit` (QGPU_VF_*) dans un sommet de
 * format `fmt`, ou -1 s'il est absent. La position est à l'offset 0. */
int qgpu_vf_offset(uint32_t fmt, uint32_t bit);
/* QGPU_CAP_GEN_SIZES : la même chose sur le FIL, génériques comptés selon la
 * clé QGPU_SK_GEN_SIZES `gs`. qgpu_vf_offset(f, b) = qgpu_vf_offset_gs(f, 0, b).
 * Les backends n'en ont pas besoin : ils reçoivent la forme à 4 composantes. */
int qgpu_vf_offset_gs(uint32_t fmt, uint32_t gs, uint32_t bit);

/*
 * Contrat d'un backend. Les pixels échangés avec le cœur sont des uint32_t
 * HÔTE-NATIFS 0xAARRGGBB, ligne par ligne, sans padding ; les profondeurs des
 * float dans [0,1] ; les sommets des float hôte-natifs, QGPU_VERTEX_WORDS par
 * sommet (x y z w r g b a, x/y en pixels, origine en haut à gauche, z dans
 * [0,1]). `st` est l'état GL du contexte courant (v2). Le cœur a déjà validé
 * toutes les bornes et toutes les valeurs d'état : un backend ne revérifie
 * rien, il renvoie false sur erreur interne.
 */
typedef struct QgpuBackend {
    const char *name;              /* 'soft', 'gl' */
    uint32_t    cap;               /* QGPU_CAP_* */
    bool (*init)(QgpuCore *c);     /* false = backend indisponible sur cet hôte */
    void (*fini)(QgpuCore *c);
    bool (*surf_create)(QgpuCore *c, QgpuSurface *s);
    void (*surf_destroy)(QgpuCore *c, QgpuSurface *s);
    bool (*clear)(QgpuCore *c, QgpuSurface *s, const QgpuState *st,
                  uint32_t mask, uint32_t argb, float depth);
    /* Dessin (v5). prim : QGPU_PRIM_*. `words` mots par sommet (8 + 4 par
       unité) : x y z f r g b a, puis s t r q de chaque unité, cf.
       qgpu_proto.h. tex[u] (u < QGPU_MAX_UNITS) : texture à appliquer par
       l'unité u (liée, complète, texturage actif) ou NULL ; ses coordonnées
       sont aux mots 8 + 4u … 11 + 4u. */
    bool (*draw)(QgpuCore *c, QgpuSurface *s, const QgpuState *st, uint32_t prim,
                 QgpuTexture *const *tex,
                 const float *verts, uint32_t nverts, uint32_t words);
    /* Dessin de sommets BRUTS (v7). Le cœur a tout validé et tout remis à plat :
       `verts` tient `nverts` sommets SERRÉS de `words` = QGPU_VF_WORDS(fmt)
       flottants hôte-natifs, dans l'ordre fixe du format (génériques
       TOUJOURS à 4 flottants : le cœur a complété ceux que QGPU_SK_GEN_SIZES
       déclarait plus courts) ; `idx` tient `count`
       indices hôte-natifs déjà bornés à nverts, ou vaut NULL et le dessin est
       séquentiel de `first` à `first + count - 1`. `gm` porte matrices,
       lumières, matériaux, texgen et plans de découpe ; `mode` est le mode GL.
       C'est au backend de faire (ou de faire faire) transformation, éclairage,
       découpe, division perspective et viewport. */
    bool (*draw_raw)(QgpuCore *c, QgpuSurface *s, const QgpuState *st,
                     const QgpuGeom *gm, QgpuTexture *const *tex,
                     uint32_t mode, uint32_t fmt, const float *verts,
                     uint32_t nverts, uint32_t words,
                     const uint32_t *idx, uint32_t count, uint32_t first);
    bool (*readback)(QgpuCore *c, QgpuSurface *s, uint32_t x, uint32_t y,
                     uint32_t w, uint32_t h, uint32_t *dst);
    bool (*upload)(QgpuCore *c, QgpuSurface *s, uint32_t x, uint32_t y,
                   uint32_t w, uint32_t h, const uint32_t *src);
    bool (*depth_readback)(QgpuCore *c, QgpuSurface *s, uint32_t x, uint32_t y,
                           uint32_t w, uint32_t h, float *dst);
    bool (*depth_upload)(QgpuCore *c, QgpuSurface *s, uint32_t x, uint32_t y,
                         uint32_t w, uint32_t h, const float *src);
    /* v6 : stencil, un OCTET par pixel côté cœur (le fil en fait un mot de 32
       bits, cf. qgpu_proto.h). Appelés seulement si s->has_stencil. */
    bool (*stencil_readback)(QgpuCore *c, QgpuSurface *s, uint32_t x, uint32_t y,
                             uint32_t w, uint32_t h, uint8_t *dst);
    bool (*stencil_upload)(QgpuCore *c, QgpuSurface *s, uint32_t x, uint32_t y,
                           uint32_t w, uint32_t h, const uint8_t *src);
    void (*tex_destroy)(QgpuCore *c, QgpuTexture *t);    /* libère t->priv */
    /* v8 : requêtes d'occlusion. Le cœur a validé l'identifiant et
       l'imbrication ; le backend remet le compte à zéro (begin), l'arrête
       (end) et le publie dans q->samples (result, synchrone). Absents ou
       init() n'ayant pas annoncé QGPU_CAP_OCCLUSION : les opcodes QUERY_*
       répondent QGPU_ST_BACKEND, ils ne plantent pas. */
    bool (*query_begin)(QgpuCore *c, QgpuQuery *q);
    bool (*query_end)(QgpuCore *c, QgpuQuery *q);
    bool (*query_result)(QgpuCore *c, QgpuQuery *q);
    void (*query_destroy)(QgpuCore *c, QgpuQuery *q);    /* libère q->priv */
    /* v16 : programmes ARB. prog_string compile p->text (déjà validé par le
       cœur : ASCII, en-tête de la cible) et rend false si le compilateur de
       l'hôte le refuse — le cœur marque alors le programme cassé, ce n'est pas
       une panne. prog_destroy libère p->priv. Absents, ou init() n'ayant pas
       annoncé QGPU_CAP_PROGRAMS : les opcodes PROG_* répondent
       QGPU_ST_BACKEND. Les paramètres (env du contexte, local du programme)
       sont poussés par le backend au dessin, d'après les drapeaux dirty. */
    bool (*prog_string)(QgpuCore *c, QgpuProgram *p);
    /* PROG_GETINFO : pname validé par le cœur, programme compilé ; ne doit
       pas changer les liaisons ni les paramètres du programme. */
    bool (*prog_getinfo)(QgpuCore *c, QgpuProgram *p, uint32_t pname,
                         uint32_t *value);
    void (*prog_destroy)(QgpuCore *c, QgpuProgram *p);
    /* v21 : glsl_link compile et lie p->glsl (textes validés par le cœur) ;
       false = refus de l'hôte (le cœur marque le programme cassé), le journal
       va dans p->glsl->log (malloc, libéré par le cœur). prog_destroy libère
       aussi l'objet GLSL. Les valeurs des uniforms sont poussées par le
       backend au dessin, d'après QgpuGlslUniform.dirty. Absent, ou init()
       n'ayant pas annoncé QGPU_CAP_GLSL : les opcodes GLSL_* répondent
       QGPU_ST_BACKEND. */
    bool (*glsl_link)(QgpuCore *c, QgpuProgram *p);
    /* 27/09 (copie GPU, facultatifs) : tex_copy copie le rectangle (sx, sy,
       w, h) de la couleur de la surface `s` — lignes de SURFACE, ligne 0 en
       haut — dans le niveau `lvl` de la face `face` de `t`, à (x, y, z), SANS
       passer par la mémoire de l'hôte. `flip` : la ligne sy + h − 1 va en y
       (orientation OpenGL de COPY_TEX) ; sinon la ligne sy va en y (SURF_TEX).
       Le cœur a validé les bornes et posé la géométrie du niveau (w, h, d,
       fmt) ; le bit dirty du niveau est effacé si la copie le recouvre en
       entier (son px est périmé), sinon le backend synchronise d'abord.
       false : rien n'est garanti, le cœur refait la copie par relecture.
       tex_fetch rapatrie un niveau tenu par le GPU dans son px (texels du
       format du niveau, relus par le pilote). Absents : tout passe par
       readback, comme avant. */
    bool (*tex_copy)(QgpuCore *c, QgpuSurface *s, QgpuTexture *t, uint32_t face,
                     uint32_t lvl, uint32_t x, uint32_t y, uint32_t z,
                     uint32_t sx, uint32_t sy, uint32_t w, uint32_t h, bool flip);
    bool (*tex_fetch)(QgpuCore *c, QgpuTexture *t, uint32_t face, uint32_t lvl);
    /* 29/10 (TEX_PRESENT, facultatif) : rectangle du niveau 0 d'une texture
       2D/RECTANGLE en mots xRGB, ligne 0 = ligne y de la texture, SANS changer
       l'état du niveau. Absent ou false : le cœur passe par tex_fetch. */
    bool (*tex_readback)(QgpuCore *c, QgpuTexture *t, uint32_t x, uint32_t y,
                         uint32_t w, uint32_t h, uint32_t *dst);
    /* 30/09 (attente de l'invité, docs/backend-gl-attente.md ; facultatif) :
       fin d'une soumission, appelé par qgpu_core_submit_end APRÈS la
       publication de sa barrière. Le backend GL y confie au GPU ce qu'il a
       encodé (glFlush) : sinon le travail attend la prochaine synchronisation
       (relecture de présentation, requête d'occlusion), qui paie alors tout
       le rendu de l'image d'un coup. Ne change aucun état ni aucun compte ;
       l'arrondi d'un pixel mélangé peut varier d'une unité (passe coupée). */
    void (*submit_end)(QgpuCore *c);
} QgpuBackend;

/* 27/09 : compteurs des copies surface → texture (rejeu, épreuves). Temps
   hôte du thread de rendu, en nanosecondes, relecture ou copie GPU comprise. */
typedef struct QgpuCopyStats {
    uint64_t surf_tex, surf_tex_ns, surf_tex_gpu;    /* SURF_TEX : tous, ns, par le GPU */
    uint64_t copy_tex, copy_tex_ns, copy_tex_gpu;    /* COPY_TEX : idem */
    uint64_t fetch, fetch_ns;                        /* niveaux rapatriés (tex_fetch) */
    uint64_t present, present_ns;                    /* 30/09 (A4, G8) : SURF_PRESENT */
} QgpuCopyStats;

struct QgpuCore {
    const QgpuBackend *be;
    void              *be_priv;
    /* QGPU_CAP_* réellement tenus : ceux du backend, plus ce que son init() a
       pu résoudre à chaud (v8 : QGPU_CAP_OCCLUSION). */
    uint32_t           caps;

    uint8_t  *shmem;               /* fenêtre partagée (BAR0), côté hôte */
    uint32_t  shmem_size;

    QgpuContext ctx[QGPU_MAX_CTX];
    QgpuSurface surf[QGPU_MAX_SURF];
    QgpuTexture tex[QGPU_MAX_TEX];
    QgpuQuery   query[QGPU_MAX_QUERIES];   /* v8 */
    int32_t     cur_ctx;           /* -1 si aucun */

    /* v8 : posés par le cœur juste avant chaque dessin, pour que le backend de
       référence n'ait pas à remonter au contexte courant. */
    const QgpuStipple *cur_stip;   /* motif de pointillé de polygone */
    QgpuQuery         *cur_query;  /* requête ouverte, ou NULL */
    int32_t            cur_sec;    /* v11 : mot de la couleur secondaire dans les
                                      sommets du dessin hérité en cours, ou -1 */
    QgpuProgSet       *cur_prg;    /* v16 : programmes du contexte courant ; ne
                                      jouent que pour draw_raw */

    uint32_t status;               /* QGPU_ST_* de la dernière exécution */
    uint32_t status_pc;            /* index (mots) de la commande fautive */
    uint32_t ncmds;                /* commandes exécutées en tout (stats) */
    /* 27/09 : SURF_TEX et COPY_TEX par be->tex_copy (GPU de l'hôte) quand le
       backend le sait faire. Vrai par défaut ; QGPU_GPU_COPY=0 dans
       l'environnement (lu par qgpu_core_init) garde l'ancien chemin — la
       relecture CPU —, pour l'A/B et la preuve. */
    bool     gpu_copy;
    QgpuCopyStats cstats;
    /* 29/09 — PLAFOND DE MÉMOIRE HÔTE. Textures (niveaux px), surfaces,
       tampons, textes et tables de programmes : tout ce que le flux invité
       fait allouer, compté par tranche (celle de l'identifiant de l'objet ;
       d'un programme, celle de son contexte) et en tout. Au-delà d'un
       plafond : QGPU_ST_NO_MEM (non fatal), rien d'alloué. Plafonds posés par
       qgpu_core_init (moitié de la RAM de l'hôte, ¾ de cela par tranche ;
       QGPU_MEM_MB dans l'environnement pour un autre total). */
    uint64_t mem_total, mem_slot[QGPU_MAX_CLIENTS];
    uint64_t mem_cap_total, mem_cap_slot;
    uint64_t mem_refused;          /* refus depuis le démarrage (stats) */
    uint32_t nomem_cmds;           /* commandes rendues QGPU_ST_NO_MEM depuis le
                                      démarrage : QGPU_REG_NOMEM (lu par le vCPU,
                                      écrit par le thread de rendu : atomique) */
    bool     trace;                /* journalise chaque commande sur stderr */
    /* A4 : STATE_BLOCK. Compteurs depuis le démarrage (thread de rendu
       seulement) : blocs reçus, clés posées, blocs de contrôle (F_CHECK),
       blocs de contrôle en écart, écarts déjà dits sur stderr. */
    uint64_t sb_blocks, sb_sets, sb_checked, sb_diff;
    uint32_t sb_told;

    /* v13 : cible de SURF_PRESENT et TEX_PRESENT (VRAM de l'écran choisi par
       la propriété `scanout` côté QEMU — VGA d'abord, qfb-pci sinon —, tampon
       de test en natif). N'appartient pas au cœur : reset ne la touche pas. */
    uint8_t *scanout;
    uint32_t scanout_size;
    void   (*scanout_dirty)(void *opaque, uint32_t off, uint32_t len);
    void    *scanout_opaque;
    /* v16 (Q3) : géométrie de la fenêtre de scanout, posée par le device.
       stride == 0 = « inconnue, ne compare rien ». */
    uint32_t scanout_stride, scanout_width, scanout_height, scanout_depth;

    /* tampons de travail, agrandis à la demande */
    float    *vbuf; uint32_t vbuf_cap;   /* en floats */
    uint32_t *pbuf; uint32_t pbuf_cap;   /* en pixels */
    float    *dbuf; uint32_t dbuf_cap;   /* en pixels (profondeur) */
    uint8_t  *sbuf; uint32_t sbuf_cap;   /* en pixels (stencil, v6) */
    uint32_t *ibuf; uint32_t ibuf_cap;   /* en indices (v7, DRAW_RAW) */

    /* v14 : tampons persistants hors BAR0 */
    struct {
        bool     used;
        bool     nomem;                  /* reste du 29/09 : BUF_CREATE refusé par
                                            le plafond — BUF_SUBDATA/BUF_DESTROY
                                            rendent NO_MEM (non fatal), pas BAD_ARG */
        uint8_t *data;
        uint32_t size;
    } buf[QGPU_MAX_BUF];
};

/* Accès big-endian, sans dépendre des helpers QEMU. */
static inline uint32_t qgpu_ld32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
static inline void qgpu_st32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}
static inline uint16_t qgpu_ld16(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}
static inline void qgpu_st16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
static inline float qgpu_u2f(uint32_t u)
{
    union { uint32_t u; float f; } x; x.u = u; return x.f;
}
static inline uint32_t qgpu_f2u(float f)
{
    union { uint32_t u; float f; } x; x.f = f; return x.u;
}

/* Choisit et initialise le backend : "soft", "gl", ou "auto" (gl si
 * disponible, sinon soft). Renvoie false si aucun backend ne démarre. */
bool     qgpu_core_init(QgpuCore *c, const char *backend,
                        uint8_t *shmem, uint32_t shmem_size);
void     qgpu_core_fini(QgpuCore *c);
void     qgpu_core_reset(QgpuCore *c);       /* détruit tous les objets */

/* v13 : pose (ou retire, ram == NULL) la cible de SURF_PRESENT. Le pointeur
 * n'est pas copié : l'appelant en reste propriétaire. */
void     qgpu_core_set_scanout(QgpuCore *c, uint8_t *ram, uint32_t size,
                               void (*dirty)(void *opaque, uint32_t off,
                                             uint32_t len),
                               void *opaque);

/* v16 (Q3) : géométrie de la fenêtre de scanout liée par le device. Sert à
 * REFUSER un SURF_PRESENT dont le pas n'est pas celui de l'écran — le symptôme
 * de Q1 (image écrite au pas d'un autre écran : figée ou en diagonale, statut
 * OK). stride == 0 veut dire « géométrie inconnue, ne compare rien » (repli VGA
 * quand la surface de la console est une copie). Appelé juste après
 * qgpu_core_set_scanout, sous BQL, file drainée ; qgpu_core_set_scanout(NULL)
 * l'efface. */
void     qgpu_core_set_scanout_geom(QgpuCore *c, uint32_t stride, uint32_t width,
                                    uint32_t height, uint32_t depth);
#define QGPU_CORE_HAS_SCANOUT_GEOM 1

/* Exécute un flux ; renvoie le statut (aussi dans c->status / status_pc).
 * off/len en octets dans la fenêtre partagée. */
uint32_t qgpu_core_execute(QgpuCore *c, uint32_t off, uint32_t len);

/* 30/09 : fin d'une soumission (QgpuBackend.submit_end), à appeler par qui
 * exécute les soumissions — le thread de rendu, après la publication de la
 * barrière ; le rejeu, après chaque soumission. */
void     qgpu_core_submit_end(QgpuCore *c);
#define QGPU_CORE_HAS_SUBMIT_END 1

/* Nom du backend actif, empaqueté pour QGPU_REG_BACKEND_NAME. */
uint32_t qgpu_core_backend_tag(const QgpuCore *c);

/* v19 : identifiants par client de la classe `cls` (QGPU_CLASS_*), 0 si la
 * classe est inconnue — ce que le device publie dans QGPU_REG_LAYOUT. */
uint32_t qgpu_core_client_ids(uint32_t cls);
/* v19 : détruit tous les objets de la tranche `slot` (QGPU_REG_CLIENT_RESET).
 * QGPU_ST_OK, ou QGPU_ST_BAD_ARG si slot >= QGPU_MAX_CLIENTS. Par le thread
 * de rendu, comme qgpu_core_execute. */
uint32_t qgpu_core_client_reset(QgpuCore *c, uint32_t slot);

/* 27/09 : texels d'un niveau de texture tels que le cœur les tient, rapatriés
 * du GPU d'abord si une copie GPU les y a laissés (QgpuTexLevel.gpu). NULL si
 * le niveau n'existe pas ou si le rapatriement échoue. Pour les épreuves et
 * les outils ; par le thread de rendu. */
const uint32_t *qgpu_core_tex_px(QgpuCore *c, uint32_t tex, uint32_t face,
                                 uint32_t lvl);

extern const QgpuBackend qgpu_backend_soft;
extern const QgpuBackend qgpu_backend_gl;    /* stub si non compilé avec GL */
/* 07/10/2026 : v22 traduit en NV_texture_env_combine4 (hôte sans l'extension
   ATI) : MODULATE_SUBTRACT y est approché. Pour les tests. */
bool qgpu_gl_combine4(const QgpuCore *c);

#endif /* QGPU_CORE_H */
