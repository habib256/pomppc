/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 VERHILLE Arnaud */
/*
 * qgpu_proto.h — contrat hôte ↔ invité du GPU paravirtuel « qgpu » (POMPPC).
 *
 * DEUX FICHIERS, DEUX MOITIÉS (v19, chantier A1) :
 *   qgpu_abi.h    — le TRANSPORT : registres, doorbell, barrières, tranches de
 *                   clients, interface du user client. C'est tout ce que le
 *                   kext POMPPCGPU connaît (copie identique dans
 *                   kext/POMPPCGPU/, vérifiée par tests/run-all.sh).
 *   qgpu_proto.h  — la SÉMANTIQUE (ce fichier) : opcodes, clés d'état,
 *                   formats, limites d'objets. Partagé par le device QEMU, ses
 *                   tests et le plugin OpenGL de l'invité ; le kext ne
 *                   l'inclut PAS. Le modifier ne demande de reconstruire que
 *                   QEMU et le plugin.
 *
 * Ce fichier ne contient QUE des macros : il doit se compiler tel quel dans
 * QEMU (C11) et dans un programme Tiger userland (gcc 4.0, C89). Aucun
 * typedef ; un seul include, celui de l'ABI.
 *
 * ── Architecture ────────────────────────────────────────────────────────────
 *
 *   Le device est un COPROCESSEUR DE COMMANDES, pas un écran : il n'a pas de
 *   scanout à lui. L'invité écrit un flux de commandes dans la fenêtre partagée
 *   (BAR0, de la RAM côté QEMU), déclare (offset, longueur) dans les registres
 *   (BAR1), frappe le doorbell ; l'hôte exécute le flux sur son backend de
 *   rendu (logiciel de référence, ou OpenGL — cf. QGPU_CAP_*), met à jour le
 *   compteur FENCE et le STATUS, et lève l'interruption DONE si elle est
 *   démasquée. Les surfaces vivent côté hôte ; l'invité les lit avec
 *   SURF_READBACK (hôte → BAR0) et les remplit avec SURF_UPLOAD (BAR0 → hôte).
 *   Depuis la v13, SURF_PRESENT écrit la surface liée dans la VRAM de l'écran
 *   (propriété `scanout` du device : VGA d'abord, qfb-pci sinon), sans que le
 *   pixel traverse l'invité (QGPU_CAP_SCANOUT).
 *
 *   Depuis la v9 le doorbell a DEUX modes : synchrone (valeur 1, celui de
 *   v1–v8, inchangé au bit près) et asynchrone (valeur 3, la soumission est
 *   mise en file et la main est rendue tout de suite). Voir la section « v9 »
 *   en fin de fichier : c'est là qu'est écrit le contrat mémoire.
 *
 * ── Endianness ──────────────────────────────────────────────────────────────
 *
 *   L'invité est un PowerPC big-endian. Les registres (BAR1) sont déclarés
 *   DEVICE_BIG_ENDIAN côté QEMU, et le flux de commandes est défini comme une
 *   suite de mots de 32 bits BIG-ENDIAN : l'invité ne fait AUCUN échange
 *   d'octets, jamais. Les flottants sont IEEE 754 simple précision, big-endian.
 *   Les pixels 32 bpp sont des mots xRGB big-endian (octets : x, R, G, B), soit
 *   exactement le format du framebuffer QFB et du WindowServer Tiger.
 */

#ifndef QGPU_PROTO_H
#define QGPU_PROTO_H

#include "qgpu_abi.h"   /* identité PCI, registres, doorbell, statuts, user client */

#define QGPU_PROTO_MIN          12  /* plus ancienne version de device à laquelle
                                       un kext / plugin compilé contre CE fichier
                                       s'attache encore : les opcodes v13/v14 sont
                                       optionnels (QGPU_CAP_SCANOUT, BUF_*, xfer 16). */
#define QGPU_PROTO_VERSION      22  /* v22 : ATI_texture_env_combine3 (ABI transport inchangée).
                                      v2 : profondeur, état GL ; v3 : textures ;
                                       v4 : brouillard, 2e unité, lignes, points ;
                                       v5 : 4 unités, GL_COMBINE ;
                                       v6 : stencil ;
                                       v7 : géométrie brute (matrices, éclairage,
                                            texgen, découpe, DRAW_RAW) ;
                                       v8 : fin du pipeline fixe (mélange à couleur
                                            constante, MIN/MAX, opérations logiques,
                                            modes de polygone, pointillés,
                                            requêtes d'occlusion) ;
                                       v9 : doorbell asynchrone (file de
                                            soumissions, thread de rendu hôte) ;
                                       v10 : ce qui manquait à OpenGL 1.2–1.4 :
                                            textures 1D, 3D, cube, rectangle,
                                            profondeur et comparaison, S3TC,
                                            formats de l'application convertis
                                            par l'hôte, sous-images, LOD ;
                                            couleur secondaire, paramètres de
                                            point ;
                                       v11 : couleur secondaire sur le chemin
                                            hérité (DRAW_TRIANGLES_SEC) ;
                                       v12 : sources croisées de GL_COMBINE
                                            (QGPU_CS_TEXTURE0 + n) ;
                                       v13 : SURF_PRESENT (hôte → VRAM qfb),
                                             COPY_TEX (CopyTexSubImage sur l'hôte) ;
                                       v14 : tampons hôte (BUF_CREATE / DESTROY /
                                             SUBDATA) et DRAW_RAW_BUF ;
                                       v15 : SURF/DEPTH_UPLOAD/READBACK 16 bits
                                             (conversion 1555 / UNORM16 par l'hôte) ;
                                       v16 : programmes ARB de sommets et de
                                             fragments (PROG_*), attributs
                                             génériques QGPU_VF_GEN(k),
                                             QGPU_CAP_PROGRAMS ;
                                       v17 : 8 unités de texture (DOOM 3 :
                                             interaction.vfp lit texture[0..6]) :
                                             clés QGPU_SK_TEXTURE4.., bits
                                             QGPU_VF_TEX(4..7), matrices et
                                             valeurs courantes 4..7 ; 4096
                                             textures (1024 par client) ;
                                             puis, SANS changer de version,
                                             QGPU_CAP_GEN_SIZES : génériques à
                                             taille déclarée (clé
                                             QGPU_SK_GEN_SIZES, cf. section
                                             « génériques à taille déclarée ») ;
                                       v18 : DRAW_NATIVE (l'hôte lit les
                                             tampons de sommets tels que
                                             l'application les a remplis :
                                             types GL, pas, décalages),
                                             QGPU_CAP_NATIVE, cf. section
                                             « v18 : DRAW_NATIVE » ;
                                       v19 : transport séparé (qgpu_abi.h) :
                                             le device publie la disposition
                                             des clients (QGPU_REG_CLIENTS,
                                             QGPU_REG_LAYOUT) et détruit
                                             lui-même les objets d'un client
                                             (QGPU_REG_CLIENT_RESET),
                                             QGPU_CAP_CLIENTS ; le kext ne
                                             compile plus rien de ce fichier.
                                             docs/protocole-v19-transport.md ;
                                       v20 : SURF_TEX — la couleur d'une
                                             surface rendue par l'hôte devient
                                             le niveau d'une texture, sans
                                             passer par l'invité
                                             (aglSurfaceTexture de Colin
                                             McRae), QGPU_CAP_SURF_TEX.
                                             docs/protocole-v20-surface-texture.md ;
                                       v21 : programmes GLSL (texte GLSL 1.10
                                             compilé et lié par l'hôte, uniforms
                                             par emplacements de GLEngine,
                                             attributs liés par nom), unités
                                             d'image 8..15, QGPU_CAP_GLSL.
                                             docs/protocole-v21-glsl.md */

/* ── Capacités (QGPU_REG_CAPS) ────────────────────────────────────────────────
 * Les bits DE TRANSPORT (QGPU_CAP_ASYNC, QGPU_CAP_CLIENTS) sont définis dans
 * qgpu_abi.h ; ceux-ci ne regardent que le plugin et le device. */
#define QGPU_CAP_SOFT           0x00000001  /* backend logiciel de référence */
#define QGPU_CAP_GL             0x00000002  /* backend OpenGL (rendu sur le GPU hôte) */
/* v8 : le backend actif sait compter les échantillons (QUERY_*). Le backend de
 * référence le sait toujours ; le backend OpenGL ne l'annonce que s'il a résolu
 * glGenQueries/glBeginQuery/glEndQuery/glGetQueryObjectuiv (GL 1.5 ou
 * ARB_occlusion_query). Sans ce bit, les opcodes QUERY_* répondent
 * QGPU_ST_BACKEND : l'invité se replie, il ne plante pas. */
#define QGPU_CAP_OCCLUSION      0x00000004
/* (0x00000008 : QGPU_CAP_ASYNC, transport — qgpu_abi.h.) */
/* v10 : le backend actif tient ce que la v10 demande au GPU : cibles et
 * paramètres de texture (1D, 3D, cube, rectangle, profondeur et comparaison,
 * MIRRORED_REPEAT, CLAMP_TO_BORDER, LOD) et paramètres de point. Le backend de
 * référence le tient toujours ; le backend OpenGL ne l'annonce que si l'hôte
 * est en OpenGL 1.4 au moins et qu'il a résolu glTexImage3D et
 * glPointParameterf(v). Sans ce bit, TEX_CREATE3 d'une autre cible que 2D, toute
 * image de profondeur, les paramètres de texture v10 et des paramètres de
 * point autres qu'initiaux répondent QGPU_ST_BACKEND. Les conversions de
 * format, la décompression S3TC, TEX_SUBIMAGE et la génération des mipmaps
 * sont faites par le CŒUR : elles ne dépendent pas de ce bit. */
#define QGPU_CAP_GL14           0x00000010
/* v13 : le device a une cible de scanout (VRAM de l'écran lié : VGA ou qfb-pci,
   cf. qgpu-pci.c) et tient SURF_PRESENT. Bit du DEVICE, posé au lien de l'écran.
   Sans ce bit, l'opcode répond QGPU_ST_BAD_ARG : l'invité se replie sur
   SURF_READBACK + copie, il ne plante pas. */
#define QGPU_CAP_SCANOUT        0x00000020
/* v16 : le backend actif compile et exécute les programmes ARB (PROG_*, clés
   QGPU_SK_VERTEX_PROGRAM / _FRAGMENT_PROGRAM, attributs génériques
   QGPU_VF_GEN(k)). Le backend de référence ne le sait pas ; le backend OpenGL
   ne l'annonce que si l'hôte expose GL_ARB_vertex_program ET
   GL_ARB_fragment_program et qu'un programme d'essai compile à l'init. Sans ce
   bit : les opcodes PROG_* et l'activation d'un programme (clé à 1) répondent
   QGPU_ST_BACKEND, un format de sommet portant un QGPU_VF_GEN(k) vaut
   QGPU_ST_BAD_ARG (dessin jeté, non fatal). L'invité n'émet rien de v16 sans
   version >= 16 ET ce bit. */
#define QGPU_CAP_PROGRAMS       0x00000040
/* v17+ : génériques à TAILLE DÉCLARÉE (clé QGPU_SK_GEN_SIZES). Annoncé par le
   CŒUR dès que QGPU_CAP_PROGRAMS l'est : c'est lui qui complète les
   composantes absentes, les backends reçoivent toujours 4 flottants par
   générique. Ajouté sans changer QGPU_PROTO_VERSION : un device qui ne
   l'annonce pas refuse la clé (BAD_ARG, clé inconnue), et l'invité ne
   l'émet jamais sans ce bit. Détail : section « génériques à taille
   déclarée », docs/protocole-v17-generiques-tailles.md. */
#define QGPU_CAP_GEN_SIZES      0x00000080
/* v18 : le device tient QGPU_OP_DRAW_NATIVE (sommets lus tels quels dans les
   tampons hôte, dans leurs types d'origine). Annoncé par le CŒUR pour tout
   backend qui sait DRAW_RAW : la conversion vers la forme DRAW_RAW est faite
   par lui, les backends n'en voient rien. L'invité n'émet DRAW_NATIVE que si
   version >= 18 ET ce bit (un device v17 répond BAD_OPCODE, qui ARRÊTE la
   soumission). Détail : section « v18 : DRAW_NATIVE »,
   docs/protocole-v18-natif.md. */
#define QGPU_CAP_NATIVE         0x00000100
/* (0x00000200 : QGPU_CAP_CLIENTS, transport — qgpu_abi.h. Annoncé par le CŒUR :
   la disposition des clients et QGPU_REG_CLIENT_RESET ne dépendent d'aucun
   backend.) */
/* v20 : le device tient QGPU_OP_SURF_TEX (surface hôte → niveau de texture).
   Annoncé par le CŒUR pour tout backend qui sait relire une surface : la copie
   est faite par lui (ou par le backend s'il sait copier sur le GPU). L'invité
   n'émet SURF_TEX que si version >= 20 ET ce bit (un device v19 répond
   BAD_OPCODE, qui ARRÊTE la soumission). Détail : section « v20 ». */
#define QGPU_CAP_SURF_TEX       0x00000400
/* v20 : le device tient QGPU_OP_TEX_READBACK (niveau de texture → BAR0).
   Annoncé par le CŒUR (il garde une copie de chaque niveau). C'est un OUTIL :
   le vidage autonome du plugin (POMPPC_GL_DUMP) y relit, au déclenchement, les
   textures dont l'image n'existe que sur l'hôte (COPY_TEX, SURF_TEX) pour que
   le rejeu natif n'ait besoin de rien d'antérieur. */
#define QGPU_CAP_TEX_READBACK   0x00000800
/* v21 : le backend actif compile, lie et exécute les programmes GLSL
   (QGPU_PT_GLSL : GLSL_SOURCE, GLSL_ATTRIB, GLSL_UNIFORM, GLSL_LINK,
   GLSL_UNIFORMS, GLSL_INFO_LOG) et tient les unités d'image 8..15
   (QGPU_SK_UNIT(8..15)). Le backend de référence ne le sait pas ; le backend
   OpenGL ne l'annonce que si l'hôte a les points d'entrée d'OpenGL 2.0,
   QGPU_MAX_IMAGE_UNITS unités d'image, et qu'un programme d'essai se lie à
   l'init. Sans ce bit : ces opcodes, PROG_CREATE d'un QGPU_PT_GLSL et
   PROG_BIND de cette cible répondent QGPU_ST_BACKEND ; les clés des unités
   8..15 n'acceptent que 0 (BACKEND sinon), sauf avec QGPU_CAP_ARB16.
   L'invité n'émet pas les opcodes GLSL sans
   version >= 21 ET ce bit. docs/protocole-v21-glsl.md. */
#define QGPU_CAP_GLSL           0x00001000
#define QGPU_CAP_COMBINE3       0x00002000  /* v22 : opérations ATI et sources ZERO/ONE */
/* v22+ : GLSL_UNIFORM accepte un nom COMPOSÉ, tel que le rend le linker d'un
   pilote GL 2.0 pour les membres de struct et les éléments de tableaux de
   struct : « s.m », « l[2].pos », « a[1].b.c ». Grammaire stricte :
   identifiant ( '.' identifiant | '[' entier décimal ≤ 99999 ']' )*, sans
   segment en « gl_ », QGPU_MAX_GLSL_NAME octets au plus. Annoncé par le
   CŒUR avec QGPU_CAP_GLSL (c'est sa validation qui change ; le backend GL
   passe le nom tel quel à glGetUniformLocation). Sans ce bit, un tel nom
   vaut BAD_ARG (FATAL pour la soumission) : l'invité ne l'émet pas.
   GLSL_ATTRIB reste limité aux identifiants. Ajouté sans changer
   QGPU_PROTO_VERSION (même règle que QGPU_CAP_GEN_SIZES). */
#define QGPU_CAP_GLSL_PATHS     0x00004000
/* A4 (bloc d'état) : STATE_BLOCK — l'invité envoie les octets bruts de
   l'état de GLEngine (fenêtres QGPU_SB_W*) et le CŒUR en tire lui-même les
   clés QGPU_SK_* (hors unités et programmes), puis les pose comme autant de
   SET_STATE, seulement celles qui changent. Annoncé par le cœur quel que soit
   le backend. Sans ce bit : BAD_OPCODE ; l'invité garde SET_STATE. Ajouté sans
   changer QGPU_PROTO_VERSION (même règle que QGPU_CAP_GEN_SIZES). Cf. la
   section « A4 » en fin de fichier. */
#define QGPU_CAP_STATE_BLOCK    0x00008000
/* A4, volet géométrie (30/09/2026) : le travail par sommet passe à l'hôte.
   (1) QGPU_OP_DRAW_RAW_SANE : DRAW_RAW dont l'HÔTE trie les sommets fous
   (NaN, infini, |v| >= 1e9, w ≈ 0) comme le plugin le faisait sur le G4 ;
   (2) un descripteur de DRAW_NATIVE peut désigner BAR0 (buf =
   QGPU_BUF_SHMEM, offset absolu dans la fenêtre) : des tableaux CLIENTS
   partent aux octets de l'application, l'hôte convertit. Annoncé par le
   CŒUR avec QGPU_CAP_NATIVE. Sans ce bit : DRAW_RAW_SANE = BAD_OPCODE
   (FATAL), descripteur BAR0 = BAD_ARG (non fatal) ; l'invité n'émet ni l'un
   ni l'autre. Ajouté sans changer QGPU_PROTO_VERSION (même règle que
   QGPU_CAP_GEN_SIZES). docs/protocole-v23-geometrie.md. */
#define QGPU_CAP_GEOM_HOST      0x00020000
/* 02/10/2026 : le backend GL ne tient que QUATRE unités de texture au pipeline
   FIXE (GL_MAX_TEXTURE_UNITS de l'hôte = 4 : NVIDIA ; Apple en donne 8). Les
   unités 4..7 restent entières sous programme ARB ou GLSL (coordonnées,
   matrices, textures : GL_MAX_TEXTURE_COORDS et _IMAGE_UNITS de l'hôte ≥ 8).
   L'invité annonce alors GL_MAX_TEXTURE_UNITS = 4, comme un GeForce FX, et
   rend en logiciel un dessin du pipeline fixe qui allume une 5ᵉ unité. NVIDIA
   IGNORE ces unités sans la moindre erreur GL : sans ce bit, c'est l'image qui
   serait fausse. Ajouté sans changer QGPU_PROTO_VERSION (même règle que
   QGPU_CAP_GEN_SIZES) : un plugin qui l'ignore annonce 8 unités, et l'hôte le
   signale (stderr) au premier dessin qui en allume une au-delà de 4. */
#define QGPU_CAP_FIXED4         0x00040000
/* 07/10/2026 : QGPU_REG_ERRORS PAR CLIENT. QGPU_REG_ERRORS est global au
   device : la sonde attendue ou le flux fautif d'un AUTRE processus le fait
   bouger, et le plugin, qui ne voit que lui en asynchrone, repassait en
   synchrone et invalidait ses miroirs sans faute de sa part. Avec ce bit, le
   device tient en plus UN compteur par tranche de BAR0 :
   QGPU_REG_CLIENT_ERRORS(i) = soumissions TERMINÉES avec un statut ≠ OK dont
   le flux est dans la tranche i (même règle que QGPU_REG_ERRORS : pas un
   QUEUE_FULL, pas un doorbell synchrone abandonné par l'échéance D2 ; un
   QGPU_REG_CLIENT_RESET compte, s'il échouait, pour la tranche qu'il vise).
   La somme des compteurs vaut QGPU_REG_ERRORS, sauf une soumission hors de
   toute tranche (QGPU_ST_BAD_SUBMIT au-delà de la dernière), qui ne compte
   que dans le global.

   La tranche d'un flux se déduit de son offset ABSOLU dans BAR0 par le
   découpage du kext : QGPU_CLIENT_SLOT_BYTES ci-dessous, celui de
   POMPPCGPU.cpp (fSlotSize) depuis la v19. Le device ne le reçoit pas — l'ABI
   du kext n'a pas bougé pour ce bit — : le plugin VÉRIFIE donc à l'ouverture
   que sa tranche (GET_INFO, GET_SLOT) est bien celle que le device calcule
   depuis QGPU_REG_SHMEM_SIZE et QGPU_REG_CLIENTS, et se passe du compteur par
   client si ce n'est pas le cas (un autre kext) : il retombe alors sur la
   règle globale d'avant.

   Le kext ne lit ni le bit ni les registres (le plugin les lit par
   QGPU_UC_READ_REG) : ajouté sans changer QGPU_PROTO_VERSION ni qgpu_abi.h.
   Un plugin qui l'ignore garde la règle globale ; un plugin qui le connaît,
   sur un device sans lui, aussi (les registres y valent 0). Usage : le
   plugin garde QGPU_REG_ERRORS, rendu gratuitement à chaque doorbell
   asynchrone, comme DÉCLENCHEUR, et ne relit SON compteur que quand le global
   a bougé. docs/protocole-v19-transport.md, « Erreurs par client ». */
#define QGPU_CAP_CLIENT_ERRORS  0x00080000
/* 28/10/2026 : TEX_READBACK accepte aussi la longueur
   QGPU_LEN_TEX_READBACK_ROWS : une FENÊTRE DE LIGNES [y0, y0 + lignes) du
   niveau. Le vidage autonome relit ainsi par bandes une texture plus grande
   que l'arène de transfert de l'invité (Colin McRae en 1920×1080 : 7,9 Mio
   par cible). Annoncé par le CŒUR avec QGPU_CAP_TEX_READBACK. Sans ce bit :
   BAD_ARG (longueur inconnue) ; l'invité ne l'émet pas. Ajouté sans changer
   QGPU_PROTO_VERSION (même règle que QGPU_CAP_GEN_SIZES). */
#define QGPU_CAP_TEX_READBACK_ROWS 0x00100000
/* 29/10 (Quartz Extreme P3) : QGPU_OP_TEX_PRESENT — niveau 0 d'une texture
   2D ou RECTANGLE (ligne 0 = haut, l'orientation de SURF_TEX) vers la VRAM de
   scanout, mêmes arguments et mêmes contrôles que SURF_PRESENT, la texture à
   la place de la surface. Le kext présente ainsi, au Flush du WindowServer,
   l'INSTANTANÉ qu'un jeu en fenêtre a copié à son échange (SURF_TEX) — pas sa
   surface, qu'il redessine déjà : le jeu n'attend plus le WindowServer.
   Ajouté sans changer QGPU_PROTO_VERSION (même règle que GEN_SIZES). */
#define QGPU_CAP_TEX_PRESENT    0x00200000
/* 29/10 (Quartz Extreme P3) : l'HÔTE recommande Quartz Extreme (propriété
   `qe` du device, posée par run_tiger.sh là où QE est prouvé : Darwin:arm64
   au 29/10, Linux:x86_64 au 30/10). Le kext en personnalité « auto » (le défaut d'install.sh) publie
   alors AccelCaps ; QE=1 / QE=0 à l'installation forcent. Bit du DEVICE, pas
   du cœur ; ajouté sans changer QGPU_PROTO_VERSION. */
#define QGPU_CAP_QE_DEFAULT     0x00400000

/* Statistiques natives des programmes ARB compilés par le backend actif.
   Sans ce bit, PROG_GETINFO répond BACKEND. Ne promet pas Core Image. */
#define QGPU_CAP_PROG_GETINFO   0x00800000
/* Programmes ARB de fragments : 16 unités d'image, toujours 8 coordonnées.
   Réutilise QGPU_SK_UNIT(8..15) et QGPU_SB_F_GLSL pour leurs clés d'état.
   ENABLE signifie texture utilisable par le programme, comme en 0..7.
   Annoncé après limite hôte >=16 et compilation d'une sonde texture[15]. */
#define QGPU_CAP_ARB16          0x01000000
#define QGPU_REG_CLIENT_ERRORS_BASE 0xC8  /* après QGPU_REG_LAYOUT (0x88..0xC4) */
#define QGPU_REG_CLIENT_ERRORS(i)   (QGPU_REG_CLIENT_ERRORS_BASE + 4 * (i))
/* Taille d'une tranche de BAR0 : la fenêtre partagée en `n` parts égales,
   arrondies à la page (POMPPCGPU.cpp, fSlotSize). */
#define QGPU_CLIENT_SLOT_BYTES(shmem, n) (((shmem) / (n)) & ~0xFFFUL)

/* ── Statuts : QGPU_ST_* dans qgpu_abi.h ─────────────────────────────────── */
/* ── Limites ─────────────────────────────────────────────────────────────── */
#define QGPU_MAX_CTX            128 /* 26/09 : 32 par client (Colin McRae en crée 11 dès le menu) */
#define QGPU_MAX_SURF           128 /* 26/09 : 32 par client, un par contexte au moins */
#define QGPU_MAX_SURF_DIM       4096
#define QGPU_MAX_CMD_WORDS      (1 << 20)   /* 4 Mio par soumission */
#define QGPU_MAX_VERTS          (1 << 16)
#define QGPU_MAX_TEX            4096        /* v3 : 512 ; v17 : 4096 (1024 par client).
                                               Prey et DOOM 3 lient plusieurs centaines
                                               de textures par image : à 128 par client,
                                               milliers d'évictions et de retéléversements
                                               par image (2-4 img/s, 23/09/2026). */
#define QGPU_MAX_TEX_DIM        2048
#define QGPU_MAX_TEX_LEVELS     12
#define QGPU_MAX_TEX_3D_DIM     256         /* v10 : largeur, hauteur et profondeur */
#define QGPU_MAX_LOD_BIAS       16          /* v10 : |biais de texture + biais d'unité| */
#define QGPU_MAX_UNITS          8           /* v5 : 4 unités de texture ; v17 : 8.
                                               Un device < 17 n'en tient que 4 :
                                               les clés, bits de format, matrices
                                               et valeurs courantes des unités
                                               4..7 lui sont inconnus (BAD_ARG). */
/* v21 : unités d'IMAGE (échantillonneurs des programmes GLSL). Les unités
   0..QGPU_MAX_UNITS-1 sont complètes (coordonnées, matrices, environnement) ;
   les unités QGPU_MAX_UNITS..QGPU_MAX_IMAGE_UNITS-1 ne portent qu'une texture
   liée, qu'un programme GLSL lit (sampler* dont la valeur est l'unité), ou
   un programme ARB de fragments si QGPU_CAP_ARB16 est annoncé.
   C'est GL_MAX_TEXTURE_IMAGE_UNITS ; GL_MAX_TEXTURE_COORDS reste
   QGPU_MAX_UNITS. DarkPlaces lie ses cartes de lumière en 9. */
#define QGPU_MAX_IMAGE_UNITS    16
#define QGPU_MAX_LIGHTS         8           /* v7 : GL_LIGHT0..GL_LIGHT7 */
#define QGPU_MAX_CLIP_PLANES    6           /* v7 : GL_CLIP_PLANE0..5 */
/* v8 : requêtes d'occlusion. Le découpage est celui des textures : l'espace
   d'identifiants est GLOBAL au device et le kext en donne une tranche à chaque
   client (query_base = index × QGPU_CLIENT_QUERY_IDS), pour qu'aucun client ne
   puisse lire ni écraser la requête d'un autre. 16 requêtes en vol par client
   est très au-delà de ce que GLEngine demande (une à la fois par contexte). */
#define QGPU_MAX_QUERIES        64
#define QGPU_MAX_BUF            256         /* v14 : tampons hôte */
#define QGPU_MAX_BUF_SIZE       (16u * 1024u * 1024u)
#define QGPU_BUF_SHMEM          0xFFFFFFFFu /* DRAW_RAW_BUF : cet offset est BAR0 */
/* v16 : programmes ARB, PAR CONTEXTE (un identifiant ne vaut que dans le
   contexte qui l'a créé : rien à découper entre clients). */
#define QGPU_MAX_PROG           256         /* identifiants par contexte (v16 : 64 ;
                                               v21 : 256, DarkPlaces compile une
                                               permutation GLSL par combinaison) */
#define QGPU_PROG_NONE          0xFFFFFFFFu /* PROG_BIND : aucun programme */
#define QGPU_MAX_PROG_LEN       65536       /* octets de texte, en-tête compris */
#define QGPU_MAX_PROG_PARAMS    256         /* program.env et program.local, par
                                               cible (l'hôte en a au moins 96) */
/* v21 : programmes GLSL (cf. section v21). */
#define QGPU_MAX_GLSL_SRC       8           /* textes par programme (tous étages) */
#define QGPU_MAX_GLSL_LEN       (256u * 1024u)  /* octets par texte, sans NUL */
#define QGPU_MAX_GLSL_UNIFORMS  256         /* déclarations par programme */
#define QGPU_MAX_GLSL_SLOTS     1024        /* emplacements (vec4) par programme */
#define QGPU_MAX_GLSL_NAME      128         /* octets d'un nom, sans NUL */
#define QGPU_MAX_GLSL_ATTRIBS   16          /* emplacements d'attribut 0..15 */
#define QGPU_MAX_GLSL_LOG       (64u * 1024u)
/* v7 : les commandes de géométrie sont longues (SET_LIGHT en fait 26), et la v8
   ajoute SET_POLYGON_STIPPLE, qui en fait 32. Le cœur recopie les arguments
   dans un tableau de cette taille : la borne est NOMMÉE ici pour que l'hôte et
   l'invité ne puissent pas en avoir deux idées. */
#define QGPU_MAX_CMD_ARGS       32
/* A4 : STATE_BLOCK est plus long (QGPU_LEN_STATE_BLOCK_CHECK) ; le cœur
   recopie ses arguments dans un tableau de cette taille. */
#define QGPU_MAX_CMD_ARGS_LONG  320

/* ── Flux de commandes ───────────────────────────────────────────────────────
 *
 *   mot 0 (en-tête) : opcode << 16 | longueur en MOTS, en-tête compris.
 *   mots 1..n-1     : arguments, dans l'ordre documenté ci-dessous.
 *   Une longueur incompatible avec l'opcode = QGPU_ST_BAD_ARG.
 */
#define QGPU_CMD_HDR(op, len)   (((unsigned long)(op) << 16) | ((unsigned long)(len) & 0xFFFF))
#define QGPU_CMD_OP(hdr)        (((unsigned long)(hdr) >> 16) & 0xFFFF)
#define QGPU_CMD_LEN(hdr)       ((unsigned long)(hdr) & 0xFFFF)

#define QGPU_OP_NOP             0x0000  /* [] */

#define QGPU_OP_CTX_CREATE      0x0001  /* [ctx]  ctx dans 0..QGPU_MAX_CTX-1 */
#define QGPU_OP_CTX_DESTROY     0x0002  /* [ctx] */
#define QGPU_OP_CTX_BIND        0x0003  /* [ctx]  contexte courant de la soumission */

#define QGPU_OP_SURF_CREATE     0x0010  /* [surf, width, height, format] */
#define QGPU_OP_SURF_DESTROY    0x0011  /* [surf] */
#define QGPU_OP_SURF_BIND       0x0012  /* [surf]  cible de rendu du contexte courant */
#define QGPU_OP_SURF_READBACK   0x0013  /* [surf, off, stride, x, y, w, h (, fmt)] */
#define QGPU_OP_SURF_UPLOAD     0x0014  /* [surf, off, stride, x, y, w, h (, fmt)] */
#define QGPU_OP_DEPTH_READBACK  0x0015  /* v2, [surf, off, stride, x, y, w, h (, df)] */
#define QGPU_OP_DEPTH_UPLOAD    0x0016  /* v2, idem, BAR0 → hôte */
#define QGPU_OP_STENCIL_READBACK 0x0017 /* v6, idem, valeurs de stencil, cf. ci-dessous */
#define QGPU_OP_STENCIL_UPLOAD  0x0018  /* v6, idem, BAR0 → hôte */
#define QGPU_OP_TEX_PRESENT     0x0023  /* QGPU_CAP_TEX_PRESENT, [tex, off, stride, x, y, w, h, format] */
#define QGPU_OP_SURF_PRESENT    0x0019  /* v13, [surf, off, stride, x, y, w, h, format]
                                           hôte → VRAM de scanout, cf. section v13 */
#define QGPU_OP_COPY_TEX        0x001A  /* v13, [tex, cible, niveau, x, y, z,
                                           sx, sy, w, h]  surface liée → texture */
#define QGPU_OP_BUF_CREATE      0x001B  /* v14, [id, size] */
#define QGPU_OP_SURF_TEX        0x001E  /* v20, [tex, cible d'image, niveau, surf]
                                           surface (couleur) → niveau de texture */
#define QGPU_OP_TEX_READBACK    0x001F  /* v20, [tex, cible d'image, niveau, off, taille max]
                                           niveau de texture → BAR0 (outil de vidage) */
#define QGPU_OP_BUF_DESTROY     0x001C  /* v14, [id] */
#define QGPU_OP_BUF_SUBDATA     0x001D  /* v14, [id, dst_off, src_off, len]
                                           BAR0 → tampon hôte */

#define QGPU_OP_CLEAR           0x0020  /* [mask, color 0xxxRRGGBB, depth f32] */
#define QGPU_OP_VIEWPORT        0x0021  /* [x, y, w, h]  (réservé : accepté, sans effet) */
#define QGPU_OP_SET_STATE       0x0022  /* v2, [clé QGPU_SK_*, valeur] du contexte courant */
#define QGPU_OP_DRAW_TRIANGLES  0x0030  /* [nverts, off]  sommets dans BAR0, cf. ci-dessous */
#define QGPU_OP_DRAW_TRIANGLES_TEX 0x0031 /* v3, [nverts, off]  sommets texturés, cf. ci-dessous */
#define QGPU_OP_DRAW_TRIANGLES_TEX2 0x0032 /* v4, [nverts, off]  deux unités de texture */
#define QGPU_OP_DRAW_LINES      0x0033  /* v4, [nverts, off]  segments (paires), sommets de 8 mots */
#define QGPU_OP_DRAW_POINTS     0x0034  /* v4, [nverts, off]  points, sommets de 8 mots */
#define QGPU_OP_DRAW_TRIANGLES_TEXN 0x0035 /* v5, [nverts, off, nunits]  1 à 4 unités, cf. ci-dessous */
#define QGPU_OP_DRAW_TRIANGLES_SEC 0x0036 /* v11, [nverts, off, nunits]  0 à 4 unités, plus la
                                            couleur secondaire, cf. section v11 */

#define QGPU_OP_TEX_CREATE      0x0040  /* v3, [tex] */
#define QGPU_OP_TEX_DESTROY     0x0041  /* v3, [tex] */
#define QGPU_OP_TEX_IMAGE       0x0042  /* v3, [tex, niveau, w, h, format de base, off] texels 0xAARRGGBB BE, w×h */
#define QGPU_OP_TEX_PARAM       0x0043  /* v3, [tex, clé QGPU_TP_*, valeur] */
/* v10 : textures générales. Détail du contrat plus bas, section « v10 ». */
#define QGPU_OP_TEX_CREATE3     0x0044  /* [tex, cible] */
#define QGPU_OP_TEX_IMAGE3      0x0045  /* [tex, cible d'image, niveau, w, h, d,
                                           format de base, format, type, off,
                                           octets par ligne, octets par tranche] */
#define QGPU_OP_TEX_SUBIMAGE    0x0046  /* [tex, cible d'image, niveau, x, y, z,
                                           w, h, d, format, type, off,
                                           octets par ligne, octets par tranche] */

/* v7 : géométrie brute. Détail du contrat plus bas, section « v7 ». */
#define QGPU_OP_SET_MATRIX      0x0050  /* [quelle, 16 flottants, ordre colonne] */
#define QGPU_OP_DEPTH_RANGE     0x0051  /* [proche, lointain] flottants dans [0,1] */
#define QGPU_OP_SET_LIGHT       0x0052  /* [i, actif, amb4, diff4, spec4, pos4, spot3,
                                           exposant, coupure, att3] */
#define QGPU_OP_SET_MATERIAL    0x0053  /* [face, amb4, diff4, spec4, emis4, brillance] */
#define QGPU_OP_SET_LIGHT_MODEL 0x0054  /* [ambiante4 du modèle d'éclairage] */
#define QGPU_OP_SET_TEXGEN      0x0055  /* [unité, coord, actif, mode, plan objet4, plan œil4] */
#define QGPU_OP_SET_CLIP_PLANE  0x0056  /* [i, actif, équation4 en coordonnées œil] */
#define QGPU_OP_SET_CURRENT     0x0057  /* [quoi QGPU_CUR_*, x, y, z, w] */
#define QGPU_OP_DRAW_RAW        0x0058  /* [mode, n, voff, pas, format, ioff, itype,
                                           premier, nverts] */
#define QGPU_OP_DRAW_RAW_BUF    0x0059  /* v14, [mode, n, vbuf, voff, pas, format,
                                           ibuf, ioff, itype, premier, nverts] */
/* A4 (QGPU_CAP_GEOM_HOST) : DRAW_RAW + [drapeaux QGPU_RAWS_*], cf. section
   « A4 : DRAW_RAW_SANE ». Opcodes 0x0090..0x0097 réservés au volet géométrie. */
#define QGPU_OP_DRAW_RAW_SANE   0x0090  /* [mode, n, voff, pas, format, ioff, itype,
                                           premier, nverts, drapeaux] */
#define QGPU_OP_DRAW_NATIVE     0x005A  /* v18, [mode, n, ibuf, ioff, itype, premier,
                                           nattr, aoff], cf. section v18 */

/* v8 : fin du pipeline fixe. Détail du contrat plus bas, section « v8 ». */
#define QGPU_OP_SET_POLYGON_STIPPLE 0x0060 /* [32 mots de 32 bits, cf. ci-dessous] */
#define QGPU_OP_QUERY_BEGIN     0x0061  /* [id] */
#define QGPU_OP_QUERY_END       0x0062  /* [id] */
#define QGPU_OP_QUERY_RESULT    0x0063  /* [id, off] : 2 mots BE écrits à `off` */
/* v16 : programmes ARB (cf. la section v16 ci-dessous) */
#define QGPU_OP_PROG_CREATE     0x0070  /* [id, cible QGPU_PT_*] */
#define QGPU_OP_PROG_STRING     0x0071  /* [id, len, off] texte ASCII dans BAR0 */
#define QGPU_OP_PROG_DESTROY    0x0072  /* [id] */
#define QGPU_OP_PROG_BIND       0x0073  /* [cible, id | QGPU_PROG_NONE] */
#define QGPU_OP_PROG_ENV        0x0074  /* [cible, premier, n, off] n × 4 flottants */
#define QGPU_OP_PROG_LOCAL      0x0075  /* [id, premier, n, off] n × 4 flottants */
#define QGPU_OP_PROG_GETINFO    0x007C  /* [id, pname, off] résultat u32 BE */
/* v21 : programmes GLSL (cf. la section v21 ci-dessous) */
#define QGPU_OP_GLSL_SOURCE     0x0076  /* [id, étage, len, off] texte GLSL */
#define QGPU_OP_GLSL_ATTRIB     0x0077  /* [id, emplacement, len, off] nom */
#define QGPU_OP_GLSL_UNIFORM    0x0078  /* [id, emplacement, type, n, len, off] nom */
#define QGPU_OP_GLSL_LINK       0x0079  /* [id] */
#define QGPU_OP_GLSL_UNIFORMS   0x007A  /* [id, premier, n, off] n × 4 mots */
#define QGPU_OP_GLSL_INFO_LOG   0x007B  /* [id, max, off] journal de l'hôte → BAR0 */
/* A4 : bloc d'état (QGPU_CAP_STATE_BLOCK ; opcodes 0x0080..0x0087 réservés) */
#define QGPU_OP_STATE_BLOCK     0x0080  /* [drapeaux, largeur, hauteur, bits de stencil,
                                           fenêtres QGPU_SB_W* (, vecteur de contrôle)] */

/* Longueurs (en mots, en-tête compris) attendues par opcode. */
#define QGPU_LEN_NOP            1
#define QGPU_LEN_CTX            2
#define QGPU_LEN_SURF_CREATE    5
#define QGPU_LEN_SURF           2
#define QGPU_LEN_SURF_XFER      8
#define QGPU_LEN_SURF_XFER_PF   9           /* v15 : + format (QGPU_PF_* / QGPU_DF_*) */
#define QGPU_LEN_SURF_PRESENT   9           /* v13 */
#define QGPU_LEN_TEX_PRESENT    9           /* 29/10, QGPU_CAP_TEX_PRESENT */
#define QGPU_LEN_COPY_TEX       11          /* v13 */
#define QGPU_LEN_SURF_TEX       5           /* v20 */
#define QGPU_LEN_TEX_READBACK   6           /* v20 */
#define QGPU_LEN_TEX_READBACK_ROWS 8        /* 28/10 : + y0, lignes */
#define QGPU_LEN_BUF_CREATE     3           /* v14 */
#define QGPU_LEN_BUF            2           /* v14 DESTROY */
#define QGPU_LEN_BUF_SUBDATA    5           /* v14 */
#define QGPU_LEN_CLEAR          4
#define QGPU_LEN_VIEWPORT       5
#define QGPU_LEN_DRAW           3
#define QGPU_LEN_DRAW_N         4
#define QGPU_LEN_SET_STATE      3
#define QGPU_LEN_TEX            2
#define QGPU_LEN_TEX_IMAGE      7
#define QGPU_LEN_TEX_PARAM      4
#define QGPU_LEN_TEX_CREATE3    3           /* v10 */
#define QGPU_LEN_TEX_IMAGE3     13
#define QGPU_LEN_TEX_SUBIMAGE   15
#define QGPU_LEN_SET_MATRIX     18          /* v7 */
#define QGPU_LEN_DEPTH_RANGE    3
#define QGPU_LEN_SET_LIGHT      27
#define QGPU_LEN_SET_MATERIAL   19
#define QGPU_LEN_SET_LIGHT_MODEL 5
#define QGPU_LEN_SET_TEXGEN     13
#define QGPU_LEN_SET_CLIP_PLANE 7
#define QGPU_LEN_SET_CURRENT    6
#define QGPU_LEN_DRAW_RAW       10
#define QGPU_LEN_DRAW_RAW_BUF   12          /* v14 */
#define QGPU_LEN_DRAW_NATIVE    9           /* v18 */
#define QGPU_LEN_DRAW_RAW_SANE  11          /* A4 */
#define QGPU_LEN_SET_POLYGON_STIPPLE 33     /* v8 : la plus longue commande */
#define QGPU_LEN_QUERY          2
#define QGPU_LEN_QUERY_RESULT   3
#define QGPU_LEN_PROG_CREATE    3           /* v16 */
#define QGPU_LEN_PROG_STRING    4
#define QGPU_LEN_PROG           2           /* DESTROY */
#define QGPU_LEN_PROG_BIND      3
#define QGPU_LEN_PROG_PARAMS    5           /* ENV et LOCAL */
#define QGPU_LEN_PROG_GETINFO   4
#define QGPU_LEN_GLSL_SOURCE    5           /* v21 */
#define QGPU_LEN_GLSL_ATTRIB    5
#define QGPU_LEN_GLSL_UNIFORM   7
#define QGPU_LEN_GLSL_LINK      2
#define QGPU_LEN_GLSL_UNIFORMS  5
#define QGPU_LEN_GLSL_INFO_LOG  4
#define QGPU_LEN_STATE_BLOCK    (1 + QGPU_SB_HDR + QGPU_SB_WORDS)            /* A4 : 109 */
#define QGPU_LEN_STATE_BLOCK_CHECK (QGPU_LEN_STATE_BLOCK + QGPU_SK_COUNT)    /* 271 */

/* Formats de surface. Le mot de pixel échangé est 0xAARRGGBB big-endian :
 * l'octet « x » du framebuffer Tiger EST l'alpha (v2 ; v1 l'ignorait). */
#define QGPU_FMT_XRGB8888       1   /* 32 bpp ARGB big-endian */
#define QGPU_FMT_MASK           0xFF
#define QGPU_FMT_FLAG_DEPTH     0x100  /* v2 : la surface a un tampon de profondeur */
/* v6 : la surface a un tampon de stencil de 8 bits. IL EXIGE LA PROFONDEUR
 * (QGPU_FMT_FLAG_STENCIL seul = QGPU_ST_BAD_ARG) : le stencil sans profondeur
 * n'a aucun usage dans GLEngine, et l'imposer laisse l'hôte OpenGL n'allouer
 * qu'UN tampon combiné GL_DEPTH24_STENCIL8 — le seul format de stencil garanti
 * partout (EXT_packed_depth_stencil, GL 3.0), et le seul qui rende un FBO
 * complet sur tous les pilotes testés. */
#define QGPU_FMT_FLAG_STENCIL   0x200

/* v13 : format de pixel de SURF_PRESENT (la VRAM de destination, pas la
 * surface hôte — celle-ci reste QGPU_FMT_XRGB8888). */
#define QGPU_PF_XRGB8888        0   /* 32 bpp, mêmes octets que SURF_READBACK */
#define QGPU_PF_RGB1555         1   /* 16 bpp big-endian, « milliers » QFB */
#define QGPU_DF_FLOAT32         0   /* DEPTH_* : float IEEE, comme avant */
#define QGPU_DF_UNORM16         1   /* v15 : u16 BE 0..65535 ↔ [0,1] */

/* CLEAR : masque. Comme glClear, l'effacement respecte les ciseaux, le
 * masque de couleur et le masque de profondeur du contexte courant. */
#define QGPU_CLEAR_COLOR        0x1
#define QGPU_CLEAR_DEPTH        0x2   /* sans effet si la surface n'a pas de profondeur */
/* v6 : efface le stencil à QGPU_SK_STENCIL_CLEAR, en respectant le masque
 * d'écriture QGPU_SK_STENCIL_WRITE_MASK et les ciseaux, comme glClear. La
 * valeur d'effacement est une CLÉ D'ÉTAT et non un mot de la commande : la
 * longueur de CLEAR reste QGPU_LEN_CLEAR (4 mots), donc un hôte v6 accepte
 * tels quels les flux v1–v5. */
#define QGPU_CLEAR_STENCIL      0x4

/* SET_STATE : clés. Les valeurs d'énumération sont celles d'OpenGL
 * (GL_LESS, GL_SRC_ALPHA, GL_FUNC_ADD…), l'invité les recopie telles quelles.
 * État initial = état initial d'OpenGL (tests désactivés, LESS, écriture de
 * profondeur active, masque de couleur 0xF, ONE/ZERO, FUNC_ADD, ALWAYS, 0). */
#define QGPU_SK_DEPTH_TEST      1   /* booléen */
#define QGPU_SK_DEPTH_FUNC      2   /* GL_NEVER..GL_ALWAYS (0x0200..0x0207) */
#define QGPU_SK_DEPTH_WRITE     3   /* booléen */
#define QGPU_SK_COLOR_MASK      4   /* bit0 R, bit1 G, bit2 B, bit3 A */
#define QGPU_SK_BLEND           5   /* booléen */
#define QGPU_SK_BLEND_SRC_RGB   6
#define QGPU_SK_BLEND_DST_RGB   7
#define QGPU_SK_BLEND_SRC_A     8
#define QGPU_SK_BLEND_DST_A     9
#define QGPU_SK_BLEND_EQ_RGB    10  /* GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT */
#define QGPU_SK_BLEND_EQ_A      11
#define QGPU_SK_ALPHA_TEST      12  /* booléen */
#define QGPU_SK_ALPHA_FUNC      13  /* GL_NEVER..GL_ALWAYS */
#define QGPU_SK_ALPHA_REF       14  /* flottant (bits IEEE) */
#define QGPU_SK_SCISSOR         15  /* booléen */
#define QGPU_SK_SCISSOR_X       16  /* rectangle en coordonnées de surface, origine en haut à gauche */
#define QGPU_SK_SCISSOR_Y       17
#define QGPU_SK_SCISSOR_W       18
#define QGPU_SK_SCISSOR_H       19
#define QGPU_SK_TEXTURE         20  /* v3, booléen : texturage de l'unité unique */
#define QGPU_SK_TEX_BIND        21  /* v3, identifiant de texture */
#define QGPU_SK_TEX_ENV_MODE    22  /* v3, GL_MODULATE, GL_DECAL, GL_BLEND, GL_REPLACE, GL_ADD ;
                                       v5 : GL_COMBINE (cf. QGPU_SK_COMBINE*) */
#define QGPU_SK_TEX_ENV_COLOR   23  /* v3, 0xAARRGGBB */
#define QGPU_SK_FOG             24  /* v4, booléen : le mot w du sommet est le facteur f */
#define QGPU_SK_FOG_COLOR       25  /* v4, 0xAARRGGBB */
#define QGPU_SK_LINE_WIDTH      26  /* v4, flottant (bits IEEE), > 0 */
#define QGPU_SK_POINT_SIZE      27  /* v4, flottant (bits IEEE), > 0 */
#define QGPU_SK_TEXTURE1        28  /* v4, texturage de la 2e unité */
#define QGPU_SK_TEX1_BIND       29
#define QGPU_SK_TEX1_ENV_MODE   30
#define QGPU_SK_TEX1_ENV_COLOR  31
#define QGPU_SK_POLY_OFFSET     32  /* v4, booléen : décalage des triangles pleins */
#define QGPU_SK_POLY_FACTOR     33  /* v4, flottant (bits IEEE) */
#define QGPU_SK_POLY_UNITS      34  /* v4, flottant (bits IEEE) */
#define QGPU_SK_TEXTURE2        35  /* v5, unités 2 et 3 : mêmes quatre clés */
#define QGPU_SK_TEX2_BIND       36
#define QGPU_SK_TEX2_ENV_MODE   37
#define QGPU_SK_TEX2_ENV_COLOR  38
#define QGPU_SK_TEXTURE3        39
#define QGPU_SK_TEX3_BIND       40
#define QGPU_SK_TEX3_ENV_MODE   41
#define QGPU_SK_TEX3_ENV_COLOR  42
#define QGPU_SK_COMBINE0        43  /* v5, unités 0..3 : fonctions et échelles, QGPU_COMBINE() ;
                                       4..7 : QGPU_SK_COMBINE4 (v17) */
#define QGPU_SK_COMBINE_SRC0    47  /* v5, unités 0..3 : sources et opérandes, QGPU_COMBINE_SRC_*() ;
                                       4..7 : QGPU_SK_COMBINE_SRC4 (v17) */
/* v6 : stencil. Sans tampon de stencil sur la surface, le test est inopérant
 * (le fragment passe) et rien n'est écrit, comme en OpenGL. REF, les deux
 * masques et la valeur d'effacement sont bornés à 0..255 (stencil de 8 bits) ;
 * la comparaison est (REF & VALUE_MASK) fonc (stencil & VALUE_MASK). */
#define QGPU_SK_STENCIL_TEST    51  /* booléen ; initial 0 */
#define QGPU_SK_STENCIL_FUNC    52  /* GL_NEVER..GL_ALWAYS ; initial GL_ALWAYS */
#define QGPU_SK_STENCIL_REF     53  /* 0..255 ; initial 0 */
#define QGPU_SK_STENCIL_VALUE_MASK 54  /* 0..255 ; initial 0xFF */
#define QGPU_SK_STENCIL_WRITE_MASK 55  /* 0..255 ; initial 0xFF */
#define QGPU_SK_STENCIL_OP_FAIL 56  /* QGPU_SOP_* ; initial GL_KEEP */
#define QGPU_SK_STENCIL_OP_ZFAIL 57 /* idem ; test de stencil réussi, profondeur échouée */
#define QGPU_SK_STENCIL_OP_ZPASS 58 /* idem ; les deux réussis, OU pas de test de
                                       profondeur (le fragment « passe » la profondeur) */
#define QGPU_SK_STENCIL_CLEAR   59  /* 0..255 ; valeur lue par QGPU_CLEAR_STENCIL */
/* v7 : étage géométrique. Ces clés ne servent QU'À DRAW_RAW — les opcodes de
 * dessin antérieurs reçoivent des sommets déjà transformés, éclairés, aplatis
 * et découpés, et continuent de les prendre tels quels quelles que soient ces
 * valeurs. Une seule exception assumée, dite là où elle est : le brouillard. */
#define QGPU_SK_LIGHTING        60  /* booléen ; initial 0 */
#define QGPU_SK_NORMALIZE       61  /* booléen (GL_NORMALIZE) */
#define QGPU_SK_RESCALE_NORMAL  62  /* booléen (GL_RESCALE_NORMAL) ; ignoré si NORMALIZE */
#define QGPU_SK_SHADE_MODEL     63  /* GL_FLAT 0x1D00 / GL_SMOOTH 0x1D01 ; initial SMOOTH */
#define QGPU_SK_CULL_FACE       64  /* booléen */
#define QGPU_SK_CULL_MODE       65  /* GL_FRONT 0x0404, GL_BACK 0x0405, GL_FRONT_AND_BACK 0x0408 */
#define QGPU_SK_FRONT_FACE      66  /* GL_CW 0x0900 / GL_CCW 0x0901 ; initial CCW */
#define QGPU_SK_COLOR_MATERIAL  67  /* booléen */
#define QGPU_SK_COLOR_MAT_FACE  68  /* GL_FRONT, GL_BACK, GL_FRONT_AND_BACK ; initial les deux */
#define QGPU_SK_COLOR_MAT_MODE  69  /* GL_EMISSION 0x1600, GL_AMBIENT 0x1200, GL_DIFFUSE 0x1201,
                                       GL_SPECULAR 0x1202, GL_AMBIENT_AND_DIFFUSE 0x1602 (initial) */
#define QGPU_SK_LOCAL_VIEWER    70  /* booléen : observateur local */
#define QGPU_SK_TWO_SIDE        71  /* booléen : éclairage deux faces */
#define QGPU_SK_COLOR_CONTROL   72  /* GL_SINGLE_COLOR 0x81F9 (initial) /
                                       GL_SEPARATE_SPECULAR_COLOR 0x81FA */
/* Brouillard calculé par l'hôte (v7). QGPU_SK_FOG_MODE vaut initialement
 * QGPU_FOG_VERTEX : le facteur vient du sommet, comme en v4 — c'est ce qui
 * garde les flux v4–v6 valides. Avec GL_LINEAR / GL_EXP / GL_EXP2, DRAW_RAW
 * calcule f depuis la coordonnée de brouillard du sommet si le format en a
 * une, sinon depuis |z œil| (GL_FRAGMENT_DEPTH). Les opcodes antérieurs
 * ignorent ce mode et gardent le facteur par sommet. */
#define QGPU_SK_FOG_MODE        73  /* QGPU_FOG_VERTEX, GL_LINEAR, GL_EXP, GL_EXP2 */
#define QGPU_SK_FOG_DENSITY     74  /* flottant (bits IEEE), >= 0 ; initial 1.0 */
#define QGPU_SK_FOG_START       75  /* flottant ; initial 0.0 */
#define QGPU_SK_FOG_END         76  /* flottant ; initial 1.0 */
/* ── v8 : ce qui manquait au pipeline fixe ──────────────────────────────────
 *
 * Contrairement aux clés v7, celles-ci valent pour TOUS les chemins de dessin :
 * elles agissent au fragment (mélange, opération logique, pointillé de polygone)
 * ou sur l'assemblage des triangles (mode de polygone, pointillé de ligne), donc
 * après l'endroit où les deux chemins se rejoignent. Un flux v1–v7 qui ne les
 * pose jamais garde exactement son rendu : leurs valeurs initiales sont celles
 * d'OpenGL, et elles sont toutes neutres. */
#define QGPU_SK_BLEND_COLOR     77  /* 0xAARRGGBB ; couleur constante de mélange
                                       (GL_CONSTANT_COLOR & co.) ; initial 0 */
/* Opération logique. Quand elle est active, elle REMPLACE le mélange (le
 * mélange est ignoré, comme le dit la spécification d'OpenGL) ; elle travaille
 * sur les quatre canaux de 8 bits du pixel et son résultat passe par le masque
 * de couleur. glClear n'en dépend pas. */
#define QGPU_SK_LOGIC_OP        78  /* booléen (GL_COLOR_LOGIC_OP) ; initial 0 */
#define QGPU_SK_LOGIC_OP_MODE   79  /* GL_CLEAR 0x1500 … GL_SET 0x150F ; initial GL_COPY */
/* Modes de polygone. Ils s'appliquent aux triangles de DRAW_RAW comme à ceux
 * des DRAW_TRIANGLES* antérieurs (pour ceux-là, la face avant est établie sur
 * le sens trigonométrique À L'ÉCRAN, comme en v7 pour le chemin brut). */
#define QGPU_SK_POLYGON_MODE_FRONT 80  /* GL_POINT 0x1B00, GL_LINE 0x1B01,
                                          GL_FILL 0x1B02 (initial) */
#define QGPU_SK_POLYGON_MODE_BACK  81  /* idem */
#define QGPU_SK_POLY_OFFSET_LINE   82  /* booléen ; décalage en mode LINE */
#define QGPU_SK_POLY_OFFSET_POINT  83  /* booléen ; décalage en mode POINT.
                                          Facteur et unités sont ceux de la v4
                                          (QGPU_SK_POLY_FACTOR / _UNITS). */
/* Pointillé de ligne. Le compteur repart de 0 à chaque primitive et à chaque
 * SEGMENT de GL_LINES (et de l'ancien DRAW_LINES) ; il court le long d'un
 * GL_LINE_STRIP et d'un GL_LINE_LOOP. Bit employé : (compteur / facteur) & 15. */
#define QGPU_SK_LINE_STIPPLE       84  /* booléen ; initial 0 */
#define QGPU_SK_LINE_STIPPLE_FACTOR 85 /* 1..256 ; initial 1 */
#define QGPU_SK_LINE_STIPPLE_PATTERN 86 /* 16 bits ; initial 0xFFFF */
#define QGPU_SK_POLYGON_STIPPLE    87  /* booléen ; motif posé par
                                          QGPU_OP_SET_POLYGON_STIPPLE */
/* v10 : biais de LOD de l'UNITÉ u (GL_TEXTURE_FILTER_CONTROL /
 * GL_TEXTURE_LOD_BIAS de glTexEnv, OpenGL 1.4), flottant (bits IEEE), initial
 * 0. Il s'ajoute au biais de la texture (QGPU_TP_LOD_BIAS), cf. section v10. */
#define QGPU_SK_TEX_LOD_BIAS0      88  /* unités 0..3 : + u ; 4..7 : QGPU_SK_TEX_LOD_BIAS4 (v17) */
/* v10 : couleur secondaire et paramètres de point (OpenGL 1.4). Comme les clés
 * v7, elles ne servent QU'À DRAW_RAW : les sommets des anciens opcodes n'ont pas
 * de couleur secondaire, et leur taille de point est déjà calculée. */
#define QGPU_SK_COLOR_SUM          92  /* QGPU_CSUM_* ; initial QGPU_CSUM_FORMAT */
#define QGPU_SK_POINT_SIZE_MIN     93  /* flottant dans [0, 64] ; initial 0 */
#define QGPU_SK_POINT_SIZE_MAX     94  /* flottant dans ]0, 64] ; initial 64 */
#define QGPU_SK_POINT_FADE         95  /* flottant ≥ 0 ; initial 1. Sans effet :
                                          le fondu n'existe qu'en
                                          multiéchantillonnage (GL 1.4 §3.3) */
#define QGPU_SK_POINT_ATT_CONST    96  /* flottants ≥ 0 : a, b, c de
                                          GL_POINT_DISTANCE_ATTENUATION ; */
#define QGPU_SK_POINT_ATT_LINEAR   97  /* initial 1, 0, 0 */
#define QGPU_SK_POINT_ATT_QUAD     98
/* v16 : programmes ARB (booléens, initial 0 = glEnable(GL_VERTEX_PROGRAM_ARB)
 * / GL_FRAGMENT_PROGRAM_ARB). Ne jouent que sur DRAW_RAW et DRAW_RAW_BUF, et
 * seulement si un programme est lié à la cible (PROG_BIND) ; cf. section v16.
 * Poser 1 sans QGPU_CAP_PROGRAMS vaut QGPU_ST_BACKEND (rien n'est écrit). */
#define QGPU_SK_VERTEX_PROGRAM     99
#define QGPU_SK_FRAGMENT_PROGRAM   100
/* v17 : unités 4..7, à la suite de tout ce qui précède (un flux v16 ne les
 * touche jamais). Même groupe de quatre clés que QGPU_SK_TEXTURE2, puis les
 * GL_COMBINE et biais de LOD : on adresse une unité par QGPU_SK_UNIT(u),
 * QGPU_SK_COMBINE(u), QGPU_SK_COMBINE_SRC(u), QGPU_SK_TEX_LOD_BIAS(u). */
#define QGPU_SK_TEXTURE4        101 /* v17, unités 4..7 : 4 clés chacune, 101..116 */
#define QGPU_SK_COMBINE4        117 /* v17, unités 4..7 : 117..120 */
#define QGPU_SK_COMBINE_SRC4    121 /* v17, unités 4..7 : 121..124 */
#define QGPU_SK_TEX_LOD_BIAS4   125 /* v17, unités 4..7 : 125..128 */
/* QGPU_CAP_GEN_SIZES : nombre de composantes de chaque générique dans les
 * sommets des DRAW_RAW / DRAW_RAW_BUF qui suivent, 2 bits par générique k
 * (bits 2k..2k+1) : 0 = 4 composantes (initial, = la v16/v17), 1..3 = 1..3.
 * Toutes les valeurs sur 32 bits sont valides ; poser une valeur non nulle
 * sans QGPU_CAP_GEN_SIZES vaut QGPU_ST_BACKEND (rien n'est écrit), comme
 * l'activation d'un programme sans QGPU_CAP_PROGRAMS. Cf. QGPU_GS_*. */
#define QGPU_SK_GEN_SIZES       129
/* v21 : unités d'IMAGE 8..15 (QGPU_CAP_GLSL), même groupe de quatre clés que
 * les unités 0..7, adressé par QGPU_SK_UNIT(u) : +0 une texture est liée
 * (booléen), +1 la texture, +2 et +3 (mode et couleur d'environnement)
 * acceptés et sans effet — ces unités n'ont ni coordonnées ni environnement :
 * seul un programme GLSL les échantillonne. Sans QGPU_CAP_GLSL, poser une
 * valeur non nulle vaut QGPU_ST_BACKEND (rien n'est écrit). */
#define QGPU_SK_TEXTURE8        130 /* v21, unités 8..15 : 4 clés chacune, 130..161 */
#define QGPU_SK_COUNT           162

/* Valeurs d'énumération d'OpenGL utilisées par les clés v7, nommées pour que
 * l'invité n'ait pas à les recopier à la main. */
#define QGPU_FOG_VERTEX         0       /* v7 : « le sommet fournit le facteur » (v4) */
#define QGPU_FOG_EXP            0x0800  /* GL_EXP */
#define QGPU_FOG_EXP2           0x0801  /* GL_EXP2 */
#define QGPU_FOG_LINEAR         0x2601  /* GL_LINEAR */

/* Opérations de stencil (valeurs OpenGL, recopiées telles quelles). */
#define QGPU_SOP_ZERO           0x0000
#define QGPU_SOP_INVERT         0x150A
#define QGPU_SOP_KEEP           0x1E00
#define QGPU_SOP_REPLACE        0x1E01  /* met REF (non masqué par VALUE_MASK) */
#define QGPU_SOP_INCR           0x1E02  /* sature à 255 */
#define QGPU_SOP_DECR           0x1E03  /* sature à 0 */
#define QGPU_SOP_INCR_WRAP      0x8507  /* v6, GL 1.4 / EXT_stencil_wrap */
#define QGPU_SOP_DECR_WRAP      0x8508

/* Groupe de quatre clés de l'unité u (0..15 ; 8..15 : v21) : +0 texturage,
 * +1 texture, +2 mode d'environnement, +3 couleur d'environnement. */
#define QGPU_SK_UNIT(u)         ((u) == 0 ? QGPU_SK_TEXTURE : (u) == 1 ? QGPU_SK_TEXTURE1 : \
                                 (u) < 4 ? QGPU_SK_TEXTURE2 + 4 * ((u) - 2) : \
                                 (u) < 8 ? QGPU_SK_TEXTURE4 + 4 * ((u) - 4) : \
                                 QGPU_SK_TEXTURE8 + 4 * ((u) - 8))
/* v17 : GL_COMBINE et biais de LOD de l'unité u (0..7) */
#define QGPU_SK_COMBINE(u)      ((u) < 4 ? QGPU_SK_COMBINE0 + (u) : QGPU_SK_COMBINE4 + ((u) - 4))
#define QGPU_SK_COMBINE_SRC(u)  ((u) < 4 ? QGPU_SK_COMBINE_SRC0 + (u) : QGPU_SK_COMBINE_SRC4 + ((u) - 4))
#define QGPU_SK_TEX_LOD_BIAS(u) ((u) < 4 ? QGPU_SK_TEX_LOD_BIAS0 + (u) : QGPU_SK_TEX_LOD_BIAS4 + ((u) - 4))
#define QGPU_SK_U_ENABLE        0
#define QGPU_SK_U_BIND          1
#define QGPU_SK_U_ENV_MODE      2
#define QGPU_SK_U_ENV_COLOR     3

/* GL_COMBINE (v5, ARB_texture_env_combine + dot3), actif quand le mode
 * d'environnement de l'unité vaut GL_COMBINE (0x8570).
 *   QGPU_SK_COMBINE<u>     = fonction RGB | fonction alpha << 4
 *                            | log2(RGB_SCALE) << 8 | log2(ALPHA_SCALE) << 10
 *   QGPU_SK_COMBINE_SRC<u> = pour i = 0..2 : (source | opérande << 3) << 5i pour RGB,
 *                            puis (source | opérande << 3) << (15 + 4i) pour alpha.
 * Valeur initiale d'OpenGL : MODULATE/MODULATE, échelles 1 ;
 * sources TEXTURE, PREVIOUS, CONSTANT ; opérandes RGB SRC_COLOR, SRC_COLOR,
 * SRC_ALPHA ; opérandes alpha SRC_ALPHA. */
#define QGPU_CB_REPLACE         0
#define QGPU_CB_MODULATE        1
#define QGPU_CB_ADD             2
#define QGPU_CB_ADD_SIGNED      3
#define QGPU_CB_INTERPOLATE     4
#define QGPU_CB_SUBTRACT        5
#define QGPU_CB_DOT3_RGB        6   /* RGB seulement */
#define QGPU_CB_DOT3_RGBA       7   /* RGB seulement ; l'alpha prend aussi le produit */
#define QGPU_CB_MODULATE_ADD    8   /* v22 : Arg0 * Arg2 + Arg1 (RGB et alpha) */
#define QGPU_CB_MODULATE_SIGNED_ADD 9 /* Arg0 * Arg2 + Arg1 - 0.5 */
#define QGPU_CB_MODULATE_SUBTRACT 10 /* Arg0 * Arg2 - Arg1 */
/* v22 : deux bits par argument dans COMBINE : 0 = source habituelle,
 * 1 = ZERO, 2 = ONE, 3 = invalide. Une source littérale ignore les trois bits
 * source de COMBINE_SRC mais conserve son opérande (couleur/alpha/inverse).
 * RGB : bits 12..17 ; alpha : 18..23 ; bits 24..31 réservés, nuls. */
#define QGPU_COMBINE_LITERAL_RGB(i, value) ((unsigned long)(value) << (12 + 2 * (i)))
#define QGPU_COMBINE_LITERAL_A(i, value) ((unsigned long)(value) << (18 + 2 * (i)))
#define QGPU_CL_ZERO            1
#define QGPU_CL_ONE             2
#define QGPU_CS_TEXTURE         0
#define QGPU_CS_CONSTANT        1
#define QGPU_CS_PRIMARY         2
#define QGPU_CS_PREVIOUS        3
#define QGPU_CS_TEXTURE0        4   /* v12 : + n, la texture de l'unité n (crossbar) ;
                                       n < 4 seulement : le champ source fait 3 bits,
                                       les unités 4..7 de la v17 n'y tiennent pas */
#define QGPU_CO_COLOR           0   /* opérandes RGB */
#define QGPU_CO_ONE_MINUS_COLOR 1
#define QGPU_CO_ALPHA           2
#define QGPU_CO_ONE_MINUS_ALPHA 3
#define QGPU_CA_ALPHA           0   /* opérandes alpha */
#define QGPU_CA_ONE_MINUS_ALPHA 1
#define QGPU_COMBINE(rgb, a, rgb_shift, a_shift) \
    ((unsigned long)(rgb) | ((unsigned long)(a) << 4) | \
     ((unsigned long)(rgb_shift) << 8) | ((unsigned long)(a_shift) << 10))
#define QGPU_COMBINE_SRC_RGB(i, src, op) \
    (((unsigned long)(src) | ((unsigned long)(op) << 3)) << (5 * (i)))
#define QGPU_COMBINE_SRC_A(i, src, op) \
    (((unsigned long)(src) | ((unsigned long)(op) << 3)) << (15 + 4 * (i)))
#define QGPU_COMBINE_DEFAULT    QGPU_COMBINE(QGPU_CB_MODULATE, QGPU_CB_MODULATE, 0, 0)
#define QGPU_COMBINE_SRC_DEFAULT \
    (QGPU_COMBINE_SRC_RGB(0, QGPU_CS_TEXTURE, QGPU_CO_COLOR) | \
     QGPU_COMBINE_SRC_RGB(1, QGPU_CS_PREVIOUS, QGPU_CO_COLOR) | \
     QGPU_COMBINE_SRC_RGB(2, QGPU_CS_CONSTANT, QGPU_CO_ALPHA) | \
     QGPU_COMBINE_SRC_A(0, QGPU_CS_TEXTURE, QGPU_CA_ALPHA) | \
     QGPU_COMBINE_SRC_A(1, QGPU_CS_PREVIOUS, QGPU_CA_ALPHA) | \
     QGPU_COMBINE_SRC_A(2, QGPU_CS_CONSTANT, QGPU_CA_ALPHA))

/* Textures (v3) : une seule unité, cible 2D. TEX_IMAGE reçoit toujours des
 * texels ARGB ; le format de base (GL_ALPHA, GL_RGB, GL_RGBA, GL_LUMINANCE,
 * GL_LUMINANCE_ALPHA, GL_INTENSITY) dit quels canaux la texture garde, comme
 * le paramètre internalformat d'OpenGL : L et I viennent du canal rouge. Une
 * texture incomplète (filtre de réduction avec mipmaps et chaîne de niveaux
 * incomplète) désactive le texturage, comme en OpenGL. (v10 : autres cibles,
 * autres formats et paramètres ci-dessous, section « v10 ».) */
#define QGPU_TP_MIN_FILTER      1   /* GL_NEAREST, GL_LINEAR, GL_*_MIPMAP_* */
#define QGPU_TP_MAG_FILTER      2   /* GL_NEAREST, GL_LINEAR */
#define QGPU_TP_WRAP_S          3   /* GL_REPEAT, GL_CLAMP, GL_CLAMP_TO_EDGE ;
                                       v10 : GL_MIRRORED_REPEAT, GL_CLAMP_TO_BORDER */
#define QGPU_TP_WRAP_T          4
/* v10 */
#define QGPU_TP_WRAP_R          5   /* comme WRAP_S ; ne sert qu'aux textures 3D */
#define QGPU_TP_BORDER_COLOR    6   /* 0xAARRGGBB ; initial 0 */
#define QGPU_TP_MIN_LOD         7   /* flottant (bits IEEE) ; initial −1000 */
#define QGPU_TP_MAX_LOD         8   /* flottant ; initial 1000 ; MIN_LOD ≤ MAX_LOD
                                       n'est PAS exigé (OpenGL ne l'exige pas) */
#define QGPU_TP_BASE_LEVEL      9   /* 0..QGPU_MAX_TEX_LEVELS−1 ; initial 0 */
#define QGPU_TP_MAX_LEVEL       10  /* 0..1000 ; initial 1000 */
#define QGPU_TP_LOD_BIAS        11  /* flottant, |biais| ≤ QGPU_MAX_LOD_BIAS ; initial 0 */
#define QGPU_TP_COMPARE_MODE    12  /* GL_NONE 0 (initial) / GL_COMPARE_R_TO_TEXTURE 0x884E */
#define QGPU_TP_COMPARE_FUNC    13  /* GL_NEVER..GL_ALWAYS ; initial GL_LEQUAL */
#define QGPU_TP_DEPTH_MODE      14  /* GL_LUMINANCE (initial), GL_INTENSITY, GL_ALPHA */
#define QGPU_TP_GENERATE_MIPMAP 15  /* booléen ; initial 0 */

/* DRAW_TRIANGLES : nverts multiple de 3 ; à `off` dans BAR0, nverts sommets de
 * QGPU_VERTEX_WORDS mots chacun, tous des flottants big-endian :
 *   x, y  : coordonnées en PIXELS de la surface, origine en haut à gauche,
 *           y vers le bas (convention QuickDraw/Quartz, et glOrtho(0,w,h,0)) ;
 *   z     : profondeur fenêtre dans [0,1] (v2, utilisée si la surface en a) ;
 *   f     : facteur de brouillard dans [0,1] (v4, 1 = pas de brouillard), utilisé
 *           seulement si QGPU_SK_FOG : couleur = f·C + (1−f)·couleur du brouillard.
 *           (Ce mot était « w, réservé, 1.0 » : les flux v1–v3 restent valides.)
 *   r, g, b, a : couleur 0.0..1.0, interpolée (Gouraud) ; a sert au mélange
 *           et au test alpha (v2).
 */
#define QGPU_VERTEX_WORDS       8
#define QGPU_VERTEX_BYTES       (QGPU_VERTEX_WORDS * 4)

/* DRAW_TRIANGLES_TEX (v3) : les 8 mots ci-dessus, puis s, t, r, q. Ces
 * coordonnées sont interpolées linéairement en espace écran, puis s/q et t/q
 * adressent la texture : c'est la forme que produit GLEngine (déjà divisée
 * par w), et le texturage reste correct en perspective. r était ignoré
 * jusqu'à la v9 ; depuis la v10, r/q sert aux textures 3D (troisième
 * coordonnée), aux cartes de cube ((s, t, r) est la direction) et à la
 * comparaison des textures de profondeur (valeur de référence). */
#define QGPU_VERTEX_TEX_WORDS   12
#define QGPU_VERTEX_TEX_BYTES   (QGPU_VERTEX_TEX_WORDS * 4)

/* DRAW_TRIANGLES_TEX2 (v4) : les 12 mots ci-dessus (unité 0), puis s, t, r, q
 * de l'unité 1. L'unité 1 s'applique au résultat de l'unité 0, comme
 * GL_TEXTURE1 en OpenGL 1.3. */
#define QGPU_VERTEX_TEX2_WORDS  16
#define QGPU_VERTEX_TEX2_BYTES  (QGPU_VERTEX_TEX2_WORDS * 4)

/* DRAW_TRIANGLES_TEXN (v5) : les 8 mots de base, puis s, t, r, q de chaque
 * unité 0..nunits-1 (1 ≤ nunits ≤ QGPU_MAX_UNITS : 4 avant la v17, 8 depuis).
 * Une unité dont le texturage est coupé garde ses quatre mots, ignorés. Les
 * unités s'appliquent dans l'ordre, comme GL_TEXTURE0..7. */
#define QGPU_VERTEX_TEXN_WORDS(n) (8 + 4 * (n))
#define QGPU_VERTEX_MAX_WORDS   QGPU_VERTEX_TEXN_WORDS(QGPU_MAX_UNITS)

/* DRAW_TRIANGLES_SEC (v11) : les mots de DRAW_TRIANGLES_TEXN (0 à 4 unités),
 * puis la couleur SECONDAIRE r, g, b. Cf. section « v11 ». */
#define QGPU_VERTEX_SEC_WORDS(n) (QGPU_VERTEX_TEXN_WORDS(n) + 3)

/* DRAW_LINES / DRAW_POINTS (v4) : sommets de QGPU_VERTEX_WORDS mots, sans
 * texture. Lignes : largeur QGPU_SK_LINE_WIDTH, chaque paire est un segment.
 * Points : carrés de QGPU_SK_POINT_SIZE pixels centrés sur le sommet. */

/* STENCIL_READBACK / STENCIL_UPLOAD (v6) : mêmes sept arguments et même
 * longueur QGPU_LEN_SURF_XFER que DEPTH_*. Sur le fil, UN MOT DE 32 BITS
 * BIG-ENDIAN PAR PIXEL, de valeur 0..255 (les 24 bits de poids fort sont nuls
 * en relecture, ignorés en envoi). Un octet par pixel aurait été plus compact,
 * mais ce choix garde le pas (stride) et les offsets multiples de 4 — donc les
 * MÊMES contraintes que tous les autres transferts, et aucun cas particulier
 * ni côté invité PowerPC ni dans la validation du cœur. Les deux commandes
 * exigent QGPU_FMT_FLAG_STENCIL sur la surface (sinon QGPU_ST_BAD_ARG). */

/* ── v7 : la géométrie sur l'hôte ────────────────────────────────────────────
 *
 *   Jusqu'à la v6, l'invité envoyait des sommets DÉJÀ transformés, éclairés,
 *   découpés et aplatis par GLEngine sur le PowerPC émulé. C'est ce travail-là
 *   qui limite les jeux. La v7 ajoute de quoi confier TOUT le pipeline fixe
 *   d'OpenGL 1.x à l'hôte : matrices, viewport, éclairage, matériaux,
 *   génération de coordonnées, plans de découpe, et un dessin indexé de
 *   sommets BRUTS (coordonnées objet, normales, couleurs, coordonnées de
 *   texture non divisées).
 *
 *   Règle de compatibilité, comme à chaque version : rien n'est retiré, aucune
 *   longueur de commande existante ne change. Les opcodes de dessin v1–v6
 *   ignorent tout l'état ci-dessous et gardent exactement leur sémantique.
 *
 * REPÈRES ET SENS DE L'IMAGE (le point à ne pas se tromper)
 *
 *   Le chemin existant travaille en PIXELS DE SURFACE : origine EN HAUT à
 *   gauche, y vers le BAS. Le chemin brut travaille en coordonnées OpenGL :
 *   l'invité recopie ses matrices et son viewport tels que GL les lui donne,
 *   donc en repère GL (origine du viewport EN BAS à gauche, y vers le HAUT).
 *   L'hôte fait la couture : une coordonnée fenêtre GL yw devient la ligne de
 *   surface (hauteur de la surface − yw). Autrement dit, LE VIEWPORT EST
 *   RAPPORTÉ AU BAS DE LA SURFACE, et les deux chemins produisent une image
 *   dans le même sens — l'invité relit la surface de la même façon dans les
 *   deux cas.
 *
 *   Conséquence pratique : pour dessiner en pixels par le chemin brut, il
 *   suffit de poser modèle-vue = identité et projection = glOrtho(0, w, h, 0,
 *   0, −1), c'est-à-dire exactement la projection que le plugin utilise déjà.
 *   Un sommet (x, y, z) y donne le pixel (x, y) et la profondeur fenêtre z.
 *
 *   Le sens des faces suit OpenGL : il est établi sur les coordonnées fenêtre
 *   GL (y vers le haut), AVANT le retournement, pour que GL_CCW veuille dire
 *   la même chose côté invité et côté hôte.
 *
 * VIEWPORT ET PROFONDEUR
 *
 *   QGPU_OP_VIEWPORT [x, y, w, h] — jusqu'ici « réservé, sans effet » — porte
 *   maintenant le viewport GL du chemin brut : x et y sont comptés depuis le
 *   coin BAS-GAUCHE de la surface, comme glViewport. Sans VIEWPORT, le chemin
 *   brut prend toute la surface. Le chemin existant, lui, continue d'ignorer
 *   ce rectangle : il est déjà en pixels de surface.
 *   QGPU_OP_DEPTH_RANGE [proche, lointain] : comme glDepthRange, deux
 *   flottants bornés à [0,1], initialement 0 et 1.
 *
 * MATRICES
 *
 *   QGPU_OP_SET_MATRIX [quelle, m0..m15] : 16 flottants big-endian dans
 *   L'ORDRE COLONNE d'OpenGL (m0..m3 = première colonne), c'est-à-dire la
 *   disposition que glLoadMatrixf attend et que GLEngine range en mémoire :
 *   l'invité recopie, il ne transpose pas.
 */
#define QGPU_MTX_MODELVIEW      0
#define QGPU_MTX_PROJECTION     1
#define QGPU_MTX_TEXTURE0       2   /* unités 0..7 (0..3 avant la v17) : QGPU_MTX_TEXTURE0 + u */
#define QGPU_MTX_COUNT          (QGPU_MTX_TEXTURE0 + QGPU_MAX_UNITS)

/* LUMIÈRES — QGPU_OP_SET_LIGHT
 *
 *   [i (0..7), actif, ambiante4, diffuse4, spéculaire4, position4,
 *    direction de spot3, exposant, angle de coupure, atténuation constante,
 *    linéaire, quadratique]
 *
 *   La position ET la direction de spot sont EN COORDONNÉES ŒIL : OpenGL les
 *   transforme par la modèle-vue au moment de glLight, et c'est la valeur
 *   transformée que GLEngine garde. L'invité envoie donc ce qu'il lit dans
 *   l'état GL, sans rien retransformer. position[3] = 0 : lumière
 *   directionnelle (pas d'atténuation, pas de spot). Angle de coupure : 0..90,
 *   ou exactement 180 (pas de spot). Exposant : 0..128.
 *
 * MATÉRIAU — QGPU_OP_SET_MATERIAL
 *
 *   [face, ambiante4, diffuse4, spéculaire4, émission4, brillance]
 *   face : GL_FRONT, GL_BACK ou GL_FRONT_AND_BACK. Brillance : 0..128.
 *   L'ambiante du MODÈLE d'éclairage est à part (QGPU_OP_SET_LIGHT_MODEL,
 *   [ambiante4]) ; observateur local, deux faces et spéculaire séparée sont
 *   des clés d'état (QGPU_SK_LOCAL_VIEWER, _TWO_SIDE, _COLOR_CONTROL).
 *
 * TEXGEN — QGPU_OP_SET_TEXGEN
 *
 *   [unité (0..3), coordonnée (0=S, 1=T, 2=R, 3=Q), actif, mode,
 *    plan objet4, plan œil4]
 *   Le plan œil est DÉJÀ en coordonnées œil, pour la même raison que la
 *   position des lumières. Le plan objet, lui, est pris tel quel.
 */
#define QGPU_TG_S               0
#define QGPU_TG_T               1
#define QGPU_TG_R               2
#define QGPU_TG_Q               3
#define QGPU_TG_OBJECT_LINEAR   0x2401
#define QGPU_TG_EYE_LINEAR      0x2400
#define QGPU_TG_SPHERE_MAP      0x2402
#define QGPU_TG_NORMAL_MAP      0x8511
#define QGPU_TG_REFLECTION_MAP  0x8512

/* PLANS DE DÉCOUPE — QGPU_OP_SET_CLIP_PLANE [i (0..5), actif, équation4]
 *   L'équation est en coordonnées œil (même raison). Un point est gardé si
 *   (a,b,c,d)·(x,y,z,w) >= 0, comme en OpenGL.
 *
 * VALEURS COURANTES — QGPU_OP_SET_CURRENT [quoi, x, y, z, w]
 *   L'équivalent de glColor / glNormal / glTexCoord hors tableau : un attribut
 *   ABSENT du format de sommet prend cette valeur pour tous les sommets du
 *   dessin. Les composantes inutilisées par `quoi` sont ignorées (mais doivent
 *   être des flottants valides : la commande a toujours la même longueur). */
#define QGPU_CUR_NORMAL         0   /* x, y, z ; initial (0, 0, 1) */
#define QGPU_CUR_COLOR          1   /* r, g, b, a ; initial (1, 1, 1, 1) */
#define QGPU_CUR_SEC_COLOR      2   /* r, g, b ; initial (0, 0, 0) */
#define QGPU_CUR_FOG            3   /* x ; initial 1.0 (pas de brouillard) */
#define QGPU_CUR_TEXCOORD0      4   /* s, t, r, q ; unités 0..7 (0..3 avant la v17) : +u ; initial (0,0,0,1) */
#define QGPU_CUR_COUNT          (QGPU_CUR_TEXCOORD0 + QGPU_MAX_UNITS)

/* DESSIN BRUT — QGPU_OP_DRAW_RAW
 *
 *   [mode, n, voff, pas, format, ioff, itype, premier, nverts]
 *
 *   mode     : un des dix modes d'OpenGL (QGPU_PRIM_MODE_* ci-dessous, valeurs
 *              d'OpenGL recopiées telles quelles).
 *   n        : nombre de sommets dessinés (itype = AUCUN) ou d'indices lus.
 *   voff     : offset des sommets dans BAR0 (multiple de 4).
 *   pas      : pas d'un sommet EN MOTS ; 0 = serré (= QGPU_VF_WORDS(format),
 *              ou QGPU_VF_WORDS_GS(format, clé QGPU_SK_GEN_SIZES) quand la clé
 *              déclare des génériques courts). Un pas inférieur au format est
 *              refusé.
 *   format   : masque QGPU_VF_* ; dit quels attributs sont présents.
 *   ioff     : offset des indices dans BAR0 (ignoré si itype = AUCUN).
 *   itype    : QGPU_IDX_NONE, QGPU_IDX_U16 ou QGPU_IDX_U32, big-endian.
 *   premier  : premier sommet dessiné (comme glDrawArrays) ; doit valoir 0
 *              quand des indices sont donnés.
 *   nverts   : NOMBRE DE SOMMETS PRÉSENTS dans le tableau à partir de voff.
 *              C'est contre lui que les indices sont validés : un indice >=
 *              nverts vaut QGPU_ST_BAD_ARG, et l'hôte ne lit jamais hors de
 *              BAR0. Il est explicite plutôt que déduit parce qu'un tableau
 *              indexé ne dit pas sa propre taille.
 *
 *   FORMAT DE SOMMET. Des flottants big-endian, dans un ordre FIXE, chaque
 *   attribut n'occupant de la place que s'il est présent :
 *      position (2, 3 ou 4 composantes — champ de 2 bits, toujours présente),
 *      normale (3), couleur (4), couleur secondaire (3), brouillard (1),
 *      puis coordonnées de texture des unités 0, 1, 2, 3 (4 chacune).
 *   Un attribut absent prend la valeur courante (QGPU_OP_SET_CURRENT).
 *   Une position à 2 composantes complète z = 0 et w = 1 ; à 3, w = 1.
 *   Comme pour les autres dessins, un NaN ou un infini dans les sommets vaut
 *   QGPU_ST_BAD_ARG. */
#define QGPU_PRIM_MODE_POINTS         0x0000
#define QGPU_PRIM_MODE_LINES          0x0001
#define QGPU_PRIM_MODE_LINE_LOOP      0x0002
#define QGPU_PRIM_MODE_LINE_STRIP     0x0003
#define QGPU_PRIM_MODE_TRIANGLES      0x0004
#define QGPU_PRIM_MODE_TRIANGLE_STRIP 0x0005
#define QGPU_PRIM_MODE_TRIANGLE_FAN   0x0006
#define QGPU_PRIM_MODE_QUADS          0x0007
#define QGPU_PRIM_MODE_QUAD_STRIP     0x0008
#define QGPU_PRIM_MODE_POLYGON        0x0009

#define QGPU_IDX_NONE           0
#define QGPU_IDX_U16            1
#define QGPU_IDX_U32            2

/* Masque de format. Les deux bits de poids faible portent le nombre de
   composantes de position moins deux (0 → 2, 1 → 3, 2 → 4) ; 3 est invalide. */
#define QGPU_VF_POS(n)          ((unsigned long)((n) - 2))
#define QGPU_VF_POS_MASK        0x0003
#define QGPU_VF_POS_COUNT(m)    ((int)((m) & QGPU_VF_POS_MASK) + 2)
#define QGPU_VF_NORMAL          0x0004
#define QGPU_VF_COLOR           0x0008
#define QGPU_VF_SEC_COLOR       0x0010
#define QGPU_VF_FOG             0x0020
#define QGPU_VF_TEX0            0x0040      /* unités 0..3 : bits 6..9 */
#define QGPU_VF_TEX4            0x4000000   /* v17, unités 4..7 : bits 26..29, APRÈS les
                                               génériques (un flux v16 ne les pose jamais) */
#define QGPU_VF_TEX(u)          ((u) < 4 ? (QGPU_VF_TEX0 << (u)) : (QGPU_VF_TEX4 << ((u) - 4)))
#define QGPU_VF_TEX_MASK        0x3C0003C0
/* v16 : attributs génériques 0..7 (vertex.attrib[k] des programmes ARB), 4
   flottants chacun, APRÈS les coordonnées de texture. Ils n'ont de sens que
   sous QGPU_CAP_PROGRAMS (sinon BAD_ARG) ; sans programme de sommets lié et
   actif, ils sont lus et ignorés. L'attribut 0 et la position conventionnelle
   sont le MÊME état d'OpenGL (aliasing ARB) : si QGPU_VF_GEN(0) est présent,
   c'est LUI la position et le champ de position du sommet est ignoré. */
#define QGPU_VF_GEN0            0x0400      /* génériques 0..15 : QGPU_VF_GEN(k) (bits 10..25 ;
                                               DOOM 3 met ses tangentes en 8..11) */
#define QGPU_VF_GEN(k)          (QGPU_VF_GEN0 << (k))
#define QGPU_VF_GEN_MAX         16
#define QGPU_VF_GEN_MASK        0x3FFFC00
#define QGPU_VF_ALL             0x3FFFFFFF  /* tout bit hors de là = QGPU_ST_BAD_ARG
                                               (v16 : 0x3FFFFFF, sans les unités 4..7) */

/* Taille d'un sommet, en mots, dans l'ordre fixe : position, normale, couleur,
   couleur secondaire, brouillard, unités de texture 0..7, génériques 0..15. */
#define QGPU_VF_GEN_WORDS(m) \
    ((((m) & QGPU_VF_GEN(0)) ? 4 : 0) + (((m) & QGPU_VF_GEN(1)) ? 4 : 0) + \
     (((m) & QGPU_VF_GEN(2)) ? 4 : 0) + (((m) & QGPU_VF_GEN(3)) ? 4 : 0) + \
     (((m) & QGPU_VF_GEN(4)) ? 4 : 0) + (((m) & QGPU_VF_GEN(5)) ? 4 : 0) + \
     (((m) & QGPU_VF_GEN(6)) ? 4 : 0) + (((m) & QGPU_VF_GEN(7)) ? 4 : 0) + \
     (((m) & QGPU_VF_GEN(8)) ? 4 : 0) + (((m) & QGPU_VF_GEN(9)) ? 4 : 0) + \
     (((m) & QGPU_VF_GEN(10)) ? 4 : 0) + (((m) & QGPU_VF_GEN(11)) ? 4 : 0) + \
     (((m) & QGPU_VF_GEN(12)) ? 4 : 0) + (((m) & QGPU_VF_GEN(13)) ? 4 : 0) + \
     (((m) & QGPU_VF_GEN(14)) ? 4 : 0) + (((m) & QGPU_VF_GEN(15)) ? 4 : 0))
#define QGPU_VF_WORDS(m) \
    (QGPU_VF_POS_COUNT(m) + \
     (((m) & QGPU_VF_NORMAL)    ? 3 : 0) + \
     (((m) & QGPU_VF_COLOR)     ? 4 : 0) + \
     (((m) & QGPU_VF_SEC_COLOR) ? 3 : 0) + \
     (((m) & QGPU_VF_FOG)       ? 1 : 0) + \
     (((m) & QGPU_VF_TEX(0))    ? 4 : 0) + \
     (((m) & QGPU_VF_TEX(1))    ? 4 : 0) + \
     (((m) & QGPU_VF_TEX(2))    ? 4 : 0) + \
     (((m) & QGPU_VF_TEX(3))    ? 4 : 0) + \
     (((m) & QGPU_VF_TEX(4))    ? 4 : 0) + \
     (((m) & QGPU_VF_TEX(5))    ? 4 : 0) + \
     (((m) & QGPU_VF_TEX(6))    ? 4 : 0) + \
     (((m) & QGPU_VF_TEX(7))    ? 4 : 0) + \
     QGPU_VF_GEN_WORDS(m))
/* ── Génériques à taille déclarée (QGPU_CAP_GEN_SIZES) ──────────────────────
 *
 *   La clé QGPU_SK_GEN_SIZES (état du contexte, initial 0) porte 2 bits par
 *   générique : code 0 = 4 composantes, 1..3 = 1..3 composantes. Elle ne
 *   change QUE la place qu'un générique PRÉSENT dans le format (QGPU_VF_GEN(k))
 *   occupe dans le sommet d'un DRAW_RAW / DRAW_RAW_BUF : QGPU_GS_COUNT(gs, k)
 *   flottants au lieu de 4, toujours à sa place dans l'ordre fixe. Les codes
 *   des génériques absents du format sont ignorés. Le cœur complète comme
 *   OpenGL (y = 0, z = 0, w = 1) avant de remettre le sommet au backend :
 *   pour lui, et pour le programme, rien ne change. Le pas (0 = serré) et
 *   les bornes de BAR0 / du tampon hôte se comptent en mots DÉCLARÉS :
 *   QGPU_VF_WORDS_GS(format, gs). Avec gs = 0, c'est QGPU_VF_WORDS : un flux
 *   qui ne pose jamais la clé est lu bit pour bit comme avant.
 *
 *   Les autres opcodes de dessin (hérités) ne lisent pas la clé. */
#define QGPU_GS_CODE(gs, k)     ((int)(((gs) >> (2 * (k))) & 3))
#define QGPU_GS_COUNT(gs, k)    (QGPU_GS_CODE(gs, k) ? QGPU_GS_CODE(gs, k) : 4)
/* champ du générique k pour n composantes (1..4 ; 4 → code 0) */
#define QGPU_GS(k, n)           ((unsigned long)((n) & 3) << (2 * (k)))
#define QGPU_GS_FIELD(k)        ((unsigned long)3 << (2 * (k)))
/* mots économisés par le générique k s'il est présent : (4 − code) mod 4 */
#define QGPU_GS_SAVED_K(m, gs, k) \
    (((m) & QGPU_VF_GEN(k)) ? ((4 - QGPU_GS_CODE(gs, k)) & 3) : 0)
#define QGPU_VF_GEN_SAVED(m, gs) \
    (QGPU_GS_SAVED_K(m, gs, 0) + QGPU_GS_SAVED_K(m, gs, 1) + \
     QGPU_GS_SAVED_K(m, gs, 2) + QGPU_GS_SAVED_K(m, gs, 3) + \
     QGPU_GS_SAVED_K(m, gs, 4) + QGPU_GS_SAVED_K(m, gs, 5) + \
     QGPU_GS_SAVED_K(m, gs, 6) + QGPU_GS_SAVED_K(m, gs, 7) + \
     QGPU_GS_SAVED_K(m, gs, 8) + QGPU_GS_SAVED_K(m, gs, 9) + \
     QGPU_GS_SAVED_K(m, gs, 10) + QGPU_GS_SAVED_K(m, gs, 11) + \
     QGPU_GS_SAVED_K(m, gs, 12) + QGPU_GS_SAVED_K(m, gs, 13) + \
     QGPU_GS_SAVED_K(m, gs, 14) + QGPU_GS_SAVED_K(m, gs, 15))
/* taille d'un sommet sur le fil, en mots, sous la clé gs */
#define QGPU_VF_WORDS_GS(m, gs) (QGPU_VF_WORDS(m) - QGPU_VF_GEN_SAVED(m, gs))

/* Sommet le plus gros : 4 + 3 + 4 + 3 + 1 + 8×4 (= 31 jusqu'à la v15 avec
   4 unités, 95 en v16) + 16×4 génériques. Écrit en clair, parce que
   QGPU_VF_WORDS(QGPU_VF_ALL) lirait un champ de position invalide (3). */
#define QGPU_VF_MAX_WORDS       111

/* ── v8 : ce qui manquait au pipeline fixe ───────────────────────────────────
 *
 *   Rien n'est retiré, aucune longueur de commande existante ne change : la v8
 *   n'ajoute que des clés d'état et quatre opcodes. Les valeurs initiales sont
 *   celles d'OpenGL, et toutes neutres : un flux v1–v7 rend exactement pareil.
 *
 * MÉLANGE À COULEUR CONSTANTE (GL 1.4 / ARB_imaging)
 *
 *   Les quatre clés de facteurs existantes (QGPU_SK_BLEND_SRC_RGB et sœurs)
 *   acceptent en plus GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR,
 *   GL_CONSTANT_ALPHA et GL_ONE_MINUS_CONSTANT_ALPHA ; la constante est
 *   QGPU_SK_BLEND_COLOR, un 0xAARRGGBB comme les autres couleurs du fil.
 *
 * ÉQUATIONS MINIMUM ET MAXIMUM (GL 1.4 / EXT_blend_minmax)
 *
 *   Les deux clés d'équation acceptent GL_MIN et GL_MAX. Rappel de la
 *   spécification : avec MIN et MAX, LES FACTEURS SONT IGNORÉS — la sortie est
 *   min(source, destination) ou max(source, destination), canal par canal.
 */
#define QGPU_BF_CONSTANT_COLOR      0x8001
#define QGPU_BF_ONE_MINUS_CONSTANT_COLOR 0x8002
#define QGPU_BF_CONSTANT_ALPHA      0x8003
#define QGPU_BF_ONE_MINUS_CONSTANT_ALPHA 0x8004
#define QGPU_BEQ_ADD                0x8006  /* GL_FUNC_ADD (v2) */
#define QGPU_BEQ_MIN                0x8007  /* v8 */
#define QGPU_BEQ_MAX                0x8008  /* v8 */
#define QGPU_BEQ_SUBTRACT           0x800A
#define QGPU_BEQ_REVERSE_SUBTRACT   0x800B

/* OPÉRATIONS LOGIQUES (les 16 d'OpenGL, valeurs recopiées telles quelles).
 *   s = fragment, d = pixel de la surface, sur 8 bits par canal. */
#define QGPU_LO_CLEAR           0x1500  /* 0 */
#define QGPU_LO_AND             0x1501  /* s & d */
#define QGPU_LO_AND_REVERSE     0x1502  /* s & ~d */
#define QGPU_LO_COPY            0x1503  /* s (initial) */
#define QGPU_LO_AND_INVERTED    0x1504  /* ~s & d */
#define QGPU_LO_NOOP            0x1505  /* d */
#define QGPU_LO_XOR             0x1506  /* s ^ d */
#define QGPU_LO_OR              0x1507  /* s | d */
#define QGPU_LO_NOR             0x1508  /* ~(s | d) */
#define QGPU_LO_EQUIV           0x1509  /* ~(s ^ d) */
#define QGPU_LO_INVERT          0x150A  /* ~d */
#define QGPU_LO_OR_REVERSE      0x150B  /* s | ~d */
#define QGPU_LO_COPY_INVERTED   0x150C  /* ~s */
#define QGPU_LO_OR_INVERTED     0x150D  /* ~s | d */
#define QGPU_LO_NAND            0x150E  /* ~(s & d) */
#define QGPU_LO_SET             0x150F  /* tous les bits à 1 */

/* MODES DE POLYGONE (valeurs d'OpenGL). */
#define QGPU_POLY_POINT         0x1B00
#define QGPU_POLY_LINE          0x1B01
#define QGPU_POLY_FILL          0x1B02  /* initial */

/* POINTILLÉ DE POLYGONE — QGPU_OP_SET_POLYGON_STIPPLE [m0..m31]
 *
 *   32 mots de 32 bits big-endian, un par ligne du motif 32×32. Deux
 *   conventions, à ne pas confondre :
 *
 *   - EN X, le bit de POIDS FORT du mot (bit 31) est la colonne x = 0 du motif,
 *     comme le premier octet d'un octet de glPolygonStipple (MSB à gauche).
 *     Le motif se répète tous les 32 pixels : colonne = x mod 32.
 *
 *   - EN Y, le mot 0 est la ligne yw = 0 de la COORDONNÉE FENÊTRE OpenGL,
 *     c'est-à-dire le BAS de l'image — la convention de glPolygonStipple. Or le
 *     protocole range les surfaces avec la ligne 0 EN HAUT (QuickDraw). L'hôte
 *     fait donc la même couture qu'en v7 pour la géométrie : la ligne de
 *     surface ys emploie le mot (hauteur_de_la_surface − ys) mod 32. Les deux
 *     chemins de dessin, brut et hérité, suivent cette même règle : un motif
 *     donné produit la même image, quel que soit l'opcode employé.
 *
 *   Le pointillé de polygone ne s'applique qu'aux polygones REMPLIS : en mode
 *   GL_LINE ou GL_POINT, c'est le pointillé de ligne (ou rien) qui vaut, comme
 *   en OpenGL.
 *
 * REQUÊTES D'OCCLUSION (OpenGL 1.5 / ARB_occlusion_query)
 *
 *   QGPU_OP_QUERY_BEGIN [id] ouvre la requête `id` (0..QGPU_MAX_QUERIES-1) sur
 *   le contexte courant et remet son compte à zéro ; QGPU_OP_QUERY_END [id] la
 *   ferme. UNE SEULE requête active à la fois par contexte : ouvrir une requête
 *   alors qu'une autre court, ou fermer une requête qui ne court pas, vaut
 *   QGPU_ST_BAD_ARG — c'est la règle d'OpenGL, dite ici plutôt que laissée au
 *   backend.
 *
 *   QGPU_OP_QUERY_RESULT [id, off] écrit à `off` dans BAR0 DEUX mots de 32 bits
 *   big-endian : « disponible » (0 ou 1) puis le nombre d'échantillons passés,
 *   saturé à 2^32−1. Le device est synchrone : le résultat est toujours
 *   disponible après un QUERY_END, et il peut être relu autant de fois qu'on
 *   veut. `off` doit être multiple de 4 et laisser 8 octets dans la fenêtre,
 *   sinon QGPU_ST_OOB. Une requête jamais ouverte vaut QGPU_ST_BAD_ARG.
 *
 *   Est compté tout fragment qui passe TOUS les tests — ciseaux, alpha,
 *   stencil, profondeur —, que le masque de couleur soit ouvert ou fermé (c'est
 *   précisément l'usage : dessiner une boîte englobante sans rien peindre).
 */

/* ── v9 : le doorbell asynchrone ─────────────────────────────────────────────
 *
 *   Jusqu'à la v8, l'hôte exécutait le flux DANS l'écriture MMIO du doorbell :
 *   le vCPU restait gelé pendant tout le rendu. Le profil de Marble Blast le
 *   disait sans détour — 14 % du temps invité passé à attendre le device. La
 *   v9 ajoute une FILE DE SOUMISSIONS et un THREAD DE RENDU côté hôte : le
 *   vCPU dépose, l'hôte dessine pendant que l'invité continue.
 *
 *   RIEN N'EST RETIRÉ. Un invité v1–v8 qui écrit 1 dans QGPU_REG_DOORBELL puis
 *   lit QGPU_REG_STATUS / QGPU_REG_FENCE juste après voit exactement ce qu'il
 *   voyait : l'écriture ne rend la main qu'une fois la soumission terminée.
 *   Le mode synchrone reste le DÉFAUT ; l'asynchrone se demande par soumission.
 *
 * LES DEUX MODES
 *
 *   QGPU_DOORBELL_GO (1)                 : exécution SYNCHRONE. Au retour du
 *     `stw`, FENCE, STATUS, STATUS_PC et toutes les relectures de la
 *     soumission sont à jour. Si des soumissions asynchrones sont encore en
 *     file, celle-ci passe APRÈS elles (une seule file, l'ordre est l'ordre de
 *     soumission), donc l'écriture attend aussi leur fin. Si la file est
 *     pleine, elle ATTEND une place — un doorbell synchrone n'est jamais
 *     refusé, c'est ce qui garde les invités v1–v8 exacts.
 *
 *   QGPU_DOORBELL_GO|QGPU_DOORBELL_ASYNC (3) : la soumission (SUBMIT_OFF,
 *     SUBMIT_LEN, lus au moment du doorbell) est mise en FILE et l'écriture
 *     rend la main tout de suite. Si la file est pleine, RIEN n'est mis en
 *     file : QGPU_REG_SUBMIT_ST vaut QGPU_ST_QUEUE_FULL et l'invité réessaie
 *     (ou se replie sur le mode synchrone). Toute autre valeur portant le bit 0
 *     sans le bit 1 est un doorbell synchrone ; une valeur sans le bit 0 ne
 *     fait rien, comme en v1.
 *
 * LES COMPTEURS
 *
 *   QGPU_REG_FENCE_SUBMITTED  soumissions ACCEPTÉES (mises en file).
 *   QGPU_REG_FENCE            soumissions TERMINÉES. Toujours ≤ SUBMITTED.
 *   QGPU_REG_DOORBELL (lu)    SUBMITTED − FENCE : en attente ou en cours.
 *                             0 = l'hôte n'a plus rien à faire.
 *   QGPU_REG_QUEUE_FREE       QGPU_REG_QUEUE_DEPTH − QGPU_REG_DOORBELL.
 *   QGPU_REG_ERRORS           soumissions terminées avec un statut ≠ OK.
 *   QGPU_REG_STATUS/_PC       statut de la DERNIÈRE TERMINÉE (inchangé).
 *
 *   ORDRE DE LECTURE. L'hôte publie FENCE EN DERNIER, après le statut et après
 *   les relectures : FENCE >= n GARANTIT que tout ce qu'a produit la soumission
 *   n° n est visible. L'invité lit donc FENCE D'ABORD, STATUS/STATUS_PC
 *   ensuite — dans l'autre sens il pourrait attribuer à la soumission n° n un
 *   statut plus ancien qu'elle. (Avec plusieurs soumissions en vol, le statut
 *   ainsi lu peut au contraire venir d'une soumission PLUS RÉCENTE : c'est
 *   inévitable, et c'est pourquoi QGPU_REG_ERRORS existe, cf. plus bas.)
 *
 *   ATTENDRE UNE SOUMISSION : noter f = QGPU_REG_FENCE_SUBMITTED juste après
 *   avoir frappé le doorbell (c'est le numéro de barrière de CETTE
 *   soumission), puis attendre QGPU_REG_FENCE ≥ f. Les compteurs sont des
 *   entiers de 32 bits qui bouclent : comparer par (SInt32)(fence − f) >= 0.
 *
 *   ERREURS. Chaque soumission est indépendante, comme en v8 : une soumission
 *   qui échoue n'empêche pas les suivantes de la file de s'exécuter. Elle
 *   avance FENCE comme les autres, pose son statut dans QGPU_REG_STATUS et
 *   incrémente QGPU_REG_ERRORS. Avec plusieurs soumissions en vol, STATUS ne
 *   suffit donc plus à conclure « tout s'est bien passé » : c'est QGPU_REG_ERRORS
 *   qui fait foi — le lire avant la rafale et après la barrière dit s'il y a eu
 *   une erreur, et STATUS/STATUS_PC disent laquelle pour la dernière.
 *   QGPU_REG_ERRORS est GLOBAL : avec QGPU_CAP_CLIENT_ERRORS (07/10/2026),
 *   QGPU_REG_CLIENT_ERRORS(i) dit la même chose pour la seule tranche i.
 *
 *   INTERRUPTION. QGPU_IRQ_DONE est levée à CHAQUE soumission terminée, comme
 *   en v8, et se démasque de la même façon (QGPU_REG_IRQ_MASK). Elle est de
 *   niveau et se coalesce : une seule interruption peut couvrir plusieurs
 *   soumissions terminées. Le gestionnaire acquitte puis relit FENCE — il ne
 *   compte pas les interruptions.
 *
 * CONTRAT MÉMOIRE (le point à ne pas se tromper)
 *
 *   Tant que QGPU_REG_FENCE n'a pas dépassé une soumission, elle est « en
 *   vol » et l'hôte peut lire ou écrire à tout moment les zones de BAR0
 *   qu'elle désigne. L'invité doit donc, pour une soumission de barrière n,
 *   ET JUSQU'À CE QUE FENCE ≥ n :
 *
 *   1. NE PAS MODIFIER le flux de commandes [SUBMIT_OFF, SUBMIT_OFF+SUBMIT_LEN)
 *      ni aucune zone qu'il désigne : sommets et indices de DRAW_* / DRAW_RAW,
 *      texels de TEX_IMAGE, pixels de SURF_UPLOAD / DEPTH_UPLOAD /
 *      STENCIL_UPLOAD. Concrètement, l'invité qui veut vraiment recouvrir le
 *      rendu et la préparation double (ou triple) ces tampons.
 *   2. NE PAS LIRE les zones de destination : les relectures (SURF_READBACK,
 *      DEPTH_READBACK, STENCIL_READBACK, QUERY_RESULT) n'apparaissent dans
 *      BAR0 qu'à l'avancement de FENCE. Avant, leur contenu est indéterminé —
 *      ancien, partiel ou en cours d'écriture.
 *   3. NE PAS RÉUTILISER SUBMIT_OFF / SUBMIT_LEN comme mémoire : le device les
 *      a lus au doorbell et n'y revient pas. Les réécrire pour la soumission
 *      suivante est donc sans danger, même file pleine.
 *
 *   OBJETS ET ORDRE. Contextes, surfaces, textures et requêtes sont partagés
 *   par toutes les soumissions ; il n'y a qu'UNE file et UN thread de rendu, et
 *   l'exécution suit l'ordre de soumission — sans réordonnancement, y compris
 *   entre clients différents du kext. Une soumission voit donc l'état laissé
 *   par celle qui la précède, exactement comme en v8. Le device reste
 *   mono-contexte courant : chaque soumission commence par un CTX_BIND.
 *
 *   RESET. Écrire QGPU_REG_MAGIC vide la file (les soumissions en attente sont
 *   JETÉES, elles n'avanceront jamais FENCE) et attend la fin de celle qui est
 *   en cours, puis remet tous les compteurs à zéro. (29/09, GL3 : attente
 *   bornée à 5 s ; au-delà le device passe « cassé », CAPS = CLIENTS = 0,
 *   jusqu'au prochain reset qui aboutit — qgpu-pci.c, qgpu_soft_reset.) Une soumission jetée ne
 *   touche plus BAR0 après le retour de l'écriture : c'est ce qui rend le reset
 *   sûr avant de rendre la mémoire d'un client.
 *
 *   HORS PÉRIMÈTRE. La migration et le retrait à chaud du device ne sont pas
 *   tenus en v9 (ils ne l'étaient pas davantage avant : les objets hôte ne
 *   migrent pas). Le device draine sa file avant de sauver son état, et
 *   l'invité repart d'un device vide au chargement. (Depuis D3, un blocage de
 *   migration refuse savevm, loadvm et migrate tant que qgpu-pci est là.)
 */

/* ── v10 : les textures d'OpenGL 1.2 à 1.5 ───────────────────────────────────
 *
 *   Jusqu'à la v9, une texture était 2D, ses texels arrivaient en ARGB déjà
 *   convertis par l'invité, et seuls trois modes de répétition existaient. Ce
 *   qui manquait bloquait l'annonce d'OpenGL 1.2 (textures 3D), 1.3 (cartes de
 *   cube, compression, CLAMP_TO_BORDER) et 1.4 (textures de profondeur et
 *   comparaison, MIRRORED_REPEAT, biais de LOD, mipmaps automatiques).
 *
 *   RIEN N'EST RETIRÉ, aucune longueur de commande existante ne change.
 *   TEX_CREATE crée une texture 2D, TEX_IMAGE envoie des texels ARGB, comme
 *   avant ; les valeurs initiales des nouveaux paramètres sont celles
 *   d'OpenGL et elles sont neutres.
 *
 * CIBLES — QGPU_OP_TEX_CREATE3 [tex, cible]
 *
 *   La cible d'une texture est fixée À SA CRÉATION, comme par le premier
 *   glBindTexture : c'est elle qui dit quels paramètres ont un sens et quelles
 *   images la texture accepte. TEX_CREATE [tex] vaut TEX_CREATE3 [tex, 2D].
 *   Valeurs d'OpenGL, recopiées telles quelles : */
#define QGPU_TT_1D              0x0DE0  /* images de hauteur 1 ; t est ignoré */
#define QGPU_TT_2D              0x0DE1
#define QGPU_TT_3D              0x806F
#define QGPU_TT_CUBE_MAP        0x8513  /* images : une par face, cf. ci-dessous */
#define QGPU_TT_RECTANGLE       0x84F5  /* coordonnées en texels, sans mipmap */
#define QGPU_TT_CUBE_FACE(f)    (0x8515 + (f))  /* f : 0 +X, 1 −X, 2 +Y, 3 −Y, 4 +Z, 5 −Z */
/*
 *   Valeurs initiales propres à la cible, comme en OpenGL : une texture
 *   RECTANGLE part en GL_LINEAR / GL_CLAMP_TO_EDGE, toutes les autres en
 *   GL_NEAREST_MIPMAP_LINEAR / GL_REPEAT. Une texture RECTANGLE refuse
 *   (QGPU_ST_BAD_ARG) les filtres avec mipmaps, REPEAT, MIRRORED_REPEAT, un
 *   niveau de base autre que 0, et MIN_LOD / MAX_LOD (sans objet sans mipmaps,
 *   et refusés par des pilotes hôtes).
 *
 * IMAGES — QGPU_OP_TEX_IMAGE3
 *
 *   [tex, cible d'image, niveau, w, h, d, format de base, format, type, off,
 *    octets par ligne, octets par tranche]
 *
 *   Définit (ou redéfinit) un niveau, comme glTexImage1D/2D/3D.
 *   cible d'image : la cible de la texture, sauf pour une carte de cube où
 *                   c'est la FACE (QGPU_TT_CUBE_FACE(f)). Toute autre valeur
 *                   vaut QGPU_ST_BAD_ARG.
 *   w, h, d       : 1D : h = d = 1 ; 2D, cube, rectangle : d = 1 ; face de
 *                   cube : w = h. Bornes : QGPU_MAX_TEX_DIM (1D, 2D, cube,
 *                   rectangle), QGPU_MAX_TEX_3D_DIM (3D). Tailles quelconques,
 *                   pas seulement des puissances de 2.
 *   format de base: GL_ALPHA, GL_RGB, GL_RGBA, GL_LUMINANCE,
 *                   GL_LUMINANCE_ALPHA, GL_INTENSITY comme en v3, et
 *                   GL_DEPTH_COMPONENT (0x1902 : 1D, 2D et rectangle
 *                   seulement, et seulement avec un format de profondeur).
 *   format, type  : les DONNÉES, telles que l'application les a données à
 *                   glTexImage — l'hôte fait la conversion que l'invité faisait
 *                   jusqu'ici sur le PowerPC émulé. Couples acceptés :
 *
 *     GL_UNSIGNED_BYTE (0x1401) avec GL_RGBA, GL_RGB, GL_BGRA, GL_BGR,
 *         GL_LUMINANCE, GL_LUMINANCE_ALPHA, GL_ALPHA, GL_RED ;
 *     GL_UNSIGNED_INT_8_8_8_8 (0x8035) et _REV (0x8367) avec GL_RGBA, GL_BGRA ;
 *     GL_UNSIGNED_SHORT_5_6_5 (0x8363) et _REV (0x8364) avec GL_RGB ;
 *     GL_UNSIGNED_SHORT_4_4_4_4 (0x8033) avec GL_RGBA, _REV (0x8365) avec GL_BGRA ;
 *     GL_UNSIGNED_SHORT_5_5_5_1 (0x8034) avec GL_RGBA, _1_5_5_5_REV (0x8366)
 *         avec GL_BGRA ;
 *     GL_DEPTH_COMPONENT (0x1902) avec GL_FLOAT (0x1406, borné à [0,1]),
 *         GL_UNSIGNED_INT (0x1405), GL_UNSIGNED_SHORT (0x1403) ;
 *     les formats COMPRESSÉS S3TC, avec type = 0 : QGPU_TF_DXT1_RGB,
 *         QGPU_TF_DXT1_RGBA, QGPU_TF_DXT3, QGPU_TF_DXT5 (2D et faces de cube
 *         seulement ; le format de base doit être GL_RGB pour le premier,
 *         GL_RGBA pour les trois autres).
 *
 *   Les types compactés (USHORT, UINT, FLOAT) sont des mots BIG-ENDIAN, comme
 *   tout le fil ; les octets de GL_UNSIGNED_BYTE sont dans l'ordre de la
 *   mémoire. GL_BGRA + GL_UNSIGNED_INT_8_8_8_8_REV est exactement le mot ARGB
 *   de TEX_IMAGE : c'est ainsi que TEX_IMAGE se réécrit en v10.
 *
 *   off           : offset des données dans BAR0, multiple de 4 ; ou
 *                   QGPU_TEX_NO_DATA : le niveau est défini, à zéro (comme
 *                   glTexImage avec un pointeur nul — une sous-image le
 *                   remplira ensuite).
 *   octets par ligne / par tranche : pas des données, pour les données
 *                   alignées (GL_UNPACK_ALIGNMENT, _ROW_LENGTH, _IMAGE_HEIGHT
 *                   déjà appliqués par l'invité) ; 0 = serré. Un pas plus petit
 *                   qu'une ligne (ou qu'une tranche) vaut QGPU_ST_BAD_ARG.
 *                   Ignorés pour un format compressé : les blocs de 4×4
 *                   sont serrés, ceil(w/4)·ceil(h/4) blocs de 8 (DXT1) ou 16
 *                   octets.
 *
 *   Un niveau garde son format de base : la texture est complète quand les
 *   niveaux requis ont tous le format de base du niveau de base (règle
 *   d'OpenGL). Pour une carte de cube, les six faces doivent en plus être
 *   carrées, de même taille et de même format à chaque niveau.
 *
 * SOUS-IMAGES — QGPU_OP_TEX_SUBIMAGE
 *
 *   [tex, cible d'image, niveau, x, y, z, w, h, d, format, type, off,
 *    octets par ligne, octets par tranche]
 *
 *   Remplace la boîte [x, x+w) × [y, y+h) × [z, z+d) d'un niveau DÉJÀ défini,
 *   comme glTexSubImage. La boîte doit tenir dans le niveau. Le format de
 *   profondeur n'est accepté que sur un niveau de profondeur, et inversement.
 *   Format compressé : x et y multiples de 4, w et h multiples de 4 ou
 *   atteignant le bord du niveau.
 *
 * PARAMÈTRES (QGPU_OP_TEX_PARAM, clés QGPU_TP_* ci-dessus)
 *
 *   Répétition : GL_MIRRORED_REPEAT (0x8370) et GL_CLAMP_TO_BORDER (0x812D)
 *   s'ajoutent. GL_CLAMP et GL_CLAMP_TO_BORDER prennent la COULEUR DE BORDURE
 *   (QGPU_TP_BORDER_COLOR) — c'était le noir transparent jusqu'ici, qui est
 *   aussi la valeur initiale : rien ne change pour un flux v9.
 *
 *   LOD (OpenGL 1.2 et 1.4). Avec λb = log2 ρ :
 *     λ' = λb + borné(biais de texture + biais d'unité, ±QGPU_MAX_LOD_BIAS)
 *     λ  = λ' borné à [MIN_LOD, MAX_LOD]
 *   Les niveaux employés vont du niveau de base b à q = min(b + p, MAX_LEVEL),
 *   p = log2 de la plus grande dimension du niveau b ; ce sont eux que la
 *   complétude exige quand le filtre de réduction emploie les mipmaps.
 *
 *   Profondeur (OpenGL 1.4, ARB_depth_texture et ARB_shadow). Une texture de
 *   format de base GL_DEPTH_COMPONENT rend sa valeur D, ou, en mode
 *   GL_COMPARE_R_TO_TEXTURE, le résultat 0 ou 1 de « r fonc D » (r = r/q,
 *   borné à [0,1]) ; avec un filtre linéaire, chacun des texels est comparé
 *   PUIS pondéré. Le résultat devient une luminance, une intensité ou un alpha
 *   selon QGPU_TP_DEPTH_MODE, et l'environnement de texture le voit comme une
 *   texture de ce format de base. La bordure d'une texture de profondeur vaut
 *   la composante rouge de QGPU_TP_BORDER_COLOR.
 *
 *   Mipmaps automatiques (OpenGL 1.4). Avec QGPU_TP_GENERATE_MIPMAP, toute
 *   image ou sous-image du NIVEAU DE BASE recalcule les niveaux b+1..q (bornés
 *   à QGPU_MAX_TEX_LEVELS−1), par moyenne des blocs de 2×2 (2×2×2 en 3D) du
 *   niveau précédent, sur l'HÔTE — donc identiques pour tous les backends.
 */
#define QGPU_TEX_NO_DATA        0xFFFFFFFFUL
#define QGPU_TF_DXT1_RGB        0x83F0  /* GL_COMPRESSED_RGB_S3TC_DXT1_EXT */
#define QGPU_TF_DXT1_RGBA       0x83F1  /* GL_COMPRESSED_RGBA_S3TC_DXT1_EXT */
#define QGPU_TF_DXT3            0x83F2  /* GL_COMPRESSED_RGBA_S3TC_DXT3_EXT */
#define QGPU_TF_DXT5            0x83F3  /* GL_COMPRESSED_RGBA_S3TC_DXT5_EXT */
#define QGPU_TW_MIRRORED_REPEAT 0x8370
#define QGPU_TW_CLAMP_TO_BORDER 0x812D
#define QGPU_TC_NONE            0x0000
#define QGPU_TC_COMPARE_R       0x884E  /* GL_COMPARE_R_TO_TEXTURE */

/* COULEUR SECONDAIRE — QGPU_SK_COLOR_SUM (OpenGL 1.4)
 *
 *   Jusqu'à la v9, DRAW_RAW ajoutait la couleur secondaire dès que le format
 *   de sommet en portait une (QGPU_VF_SEC_COLOR) : l'invité ne pouvait donc pas
 *   l'envoyer sans allumer GL_COLOR_SUM. La clé le dit maintenant :
 *     QGPU_CSUM_OFF    : coupée, comme glDisable(GL_COLOR_SUM) ;
 *     QGPU_CSUM_ON     : allumée — la couleur secondaire du sommet, ou à défaut
 *                        la valeur courante (QGPU_CUR_SEC_COLOR), s'ajoute ;
 *     QGPU_CSUM_FORMAT : comportement v7–v9, la valeur INITIALE : allumée si et
 *                        seulement si le format porte QGPU_VF_SEC_COLOR.
 *   Éclairage allumé : c'est l'éclairage qui fournit la couleur secondaire (la
 *   spéculaire en GL_SEPARATE_SPECULAR_COLOR, zéro sinon), et elle s'ajoute
 *   toujours, quelle que soit la clé — règle d'OpenGL.
 *
 * PARAMÈTRES DE POINT — QGPU_SK_POINT_* (OpenGL 1.4, ARB_point_parameters)
 *
 *   Taille dérivée d'un point de DRAW_RAW, d étant la distance à l'œil en
 *   coordonnées œil (sqrt(x² + y² + z²)) :
 *     taille · sqrt(1 / (a + b·d + c·d²)), bornée à [MIN, MAX]
 *   (un dénominateur nul ou négatif donne MAX). Elle vaut pour GL_POINTS comme
 *   pour les sommets d'un polygone en mode GL_POINT. Les valeurs initiales
 *   rendent la taille de QGPU_SK_POINT_SIZE telle quelle : un flux v9 ne voit
 *   aucune différence. */
#define QGPU_CSUM_OFF           0
#define QGPU_CSUM_ON            1
#define QGPU_CSUM_FORMAT        2

/* ── v11 : la couleur secondaire sur le chemin hérité ────────────────────────
 *
 *   Sous la couleur spéculaire séparée (OpenGL 1.2), GLEngine éclaire lui-même
 *   et range la spéculaire À PART de la couleur primaire dans ses sommets ; la
 *   somme des couleurs d'OpenGL l'ajoute APRÈS l'environnement de texture et
 *   AVANT le brouillard. Les opcodes hérités n'avaient pas de place pour elle :
 *   la spéculaire séparée n'était tenue que par DRAW_RAW (l'hôte éclaire).
 *
 *   QGPU_OP_DRAW_TRIANGLES_SEC [nverts, off, nunits] : comme
 *   DRAW_TRIANGLES_TEXN, mais nunits va de 0 à 4 et chaque sommet porte en plus,
 *   après ses coordonnées de texture, la couleur secondaire r, g, b (flottants
 *   big-endian, bornés à [0,1] par l'hôte comme la couleur primaire). La somme
 *   est TOUJOURS faite pour ce dessin : l'invité n'emploie cet opcode que quand
 *   OpenGL la ferait. Aucune clé d'état nouvelle ; rien ne change pour les
 *   opcodes v1–v10.
 */

/* ── v12 : sources croisées de GL_COMBINE (ARB_texture_env_crossbar) ─────────
 *
 *   OpenGL 1.4 permet à l'environnement d'une unité de prendre comme source la
 *   texture d'une AUTRE unité (GL_TEXTUREn dans GL_SOURCEi_RGB/_ALPHA). Le
 *   champ de source de QGPU_SK_COMBINE_SRC<u> a 3 bits et n'employait que 0..3 :
 *   les valeurs 4..7 désignent maintenant la texture de l'unité 0..3
 *   (QGPU_CS_TEXTURE0 + n), vue comme la voit GL_TEXTURE dans sa propre unité
 *   (format de base, mode de profondeur). QGPU_CS_TEXTURE0 + u dans l'unité u
 *   vaut QGPU_CS_TEXTURE. Une unité désignée sans texture, ou dont la texture
 *   est incomplète : résultat INDÉFINI (règle d'OpenGL). Le backend doit tenir
 *   OpenGL 1.4 (QGPU_CAP_GL14) ; avant la v12, ces valeurs se lisaient modulo 4.
 *   Aucun opcode ni clé nouveaux.
 */

/* ── v13 : présentation dans la VRAM (zero-copy) ─────────────────────────────
 *
 *   SURF_PRESENT — QGPU_OP_SURF_PRESENT
 *     [surf, off, stride, x, y, w, h, format]
 *
 *   Relit le rectangle [x, x+w) × [y, y+h) de la surface `surf` (comme
 *   SURF_READBACK) et l'écrit dans la cible de scanout du device, à l'octet
 *   `off`, `stride` octets par ligne. `format` est QGPU_PF_XRGB8888 (32 bpp,
 *   mêmes octets big-endian que SURF_READBACK) ou QGPU_PF_RGB1555 (16 bpp
 *   big-endian, « milliers de couleurs » QFB). `off` est relatif à l'origine
 *   de la FENÊTRE VISIBLE de l'écran lié (base du mode courant, ce que le
 *   plugin calcule par `vram − D.base`), pas à la fenêtre partagée qgpu ni à
 *   l'octet 0 de la VRAM — le texte v13 disait « origine de la VRAM qfb (BAR0) »,
 *   ce qui ne valait que tant que la base du mode était 0 (corrigé v16, Q3).
 *
 *   Sans QGPU_CAP_SCANOUT, l'opcode rend QGPU_ST_BAD_ARG. Un rectangle qui
 *   déborde de la fenêtre visible rend QGPU_ST_OOB. v16 (Q3) : quand le
 *   device connaît la géométrie de l'écran, un `stride` ou une profondeur qui
 *   ne sont pas les siens rendent QGPU_ST_BAD_ARG — c'est le symptôme de Q1
 *   (image présentée au pas d'un autre écran) rendu visible ; l'invité coupe
 *   alors la présentation directe et laisse l'échange à Apple (Q2). Un flux v12 ignore cet opcode
 *   (BAD_OPCODE) : l'invité ne l'émet que si version >= 13 et le bit est là.
 *
 *   La conversion 32 → 1555 est faite par l'HÔTE. L'invité n'écrit plus un
 *   pixel à la présentation : plus de SURF_READBACK, plus de memcpy, plus de
 *   pack 1555 sur le G4.
 *
 *   COPY_TEX — QGPU_OP_COPY_TEX
 *     [tex, cible d'image, niveau, x, y, z, sx, sy, w, h]
 *
 *   Relit le rectangle [sx, sx+w) × [sy, sy+h) de la surface LIÉE (origine
 *   haut-gauche, comme SURF_READBACK) et l'écrit dans le niveau `niveau` de
 *   la texture `tex`, à (x, y, z). `cible` est une cible d'IMAGE (même
 *   convention que TEX_SUBIMAGE). Le niveau doit déjà exister. w = 0 ou
 *   h = 0 : sans effet, comme OpenGL. Un rectangle qui déborde de la
 *   surface ou du niveau rend QGPU_ST_BAD_ARG. Un flux v12 ignore cet
 *   opcode (BAD_OPCODE) : l'invité ne l'émet que si version >= 13.
 *
 *   Aucun texel ne traverse la fenêtre partagée : c'est le pendant, pour
 *   glCopyTexSubImage, de SURF_PRESENT à l'échange.
 */

/* ── v20 : surface rendue par l'hôte utilisée comme texture ─────────────────
 *
 *   SURF_TEX — QGPU_OP_SURF_TEX [tex, cible d'image, niveau, surf]
 *
 *   Le niveau `niveau` de la texture `tex` devient une COPIE de la couleur de
 *   la surface `surf` telle qu'elle est à ce point du flux : il est (re)défini
 *   à la taille de la surface (w × h × 1), format de base GL_RGBA, alpha
 *   compris, comme par un glCopyTexImage2D — mais la surface n'a pas à être
 *   liée, ni même à appartenir au contexte courant (les textures sont
 *   partagées ; la surface est celle d'un AUTRE contexte, un drawable hors
 *   écran). `cible` est une cible d'IMAGE : QGPU_TT_2D ou QGPU_TT_RECTANGLE,
 *   celle de la texture. Aucun texel ne traverse la fenêtre partagée.
 *
 *   ORIENTATION : la ligne 0 de la texture est la ligne du HAUT de la
 *   surface (sa ligne 0, origine haut-gauche comme SURF_READBACK). C'est
 *   l'inverse de COPY_TEX, et c'est voulu : c'est ce que rend
 *   aglSurfaceTexture (le rendu logiciel d'Apple échantillonne la mémoire de
 *   la fenêtre, rangée de haut en bas), et ce qu'IndirectX attend — son
 *   chemin sans aglSurfaceTexture (glCopyTexImage2D) retourne l'image par un
 *   dessin supplémentaire pour retrouver cette orientation
 *   (docs/re/cmr-rendu-vers-texture.md).
 *
 *   Le plugin l'émet à l'ÉCHANGE du contexte source (aglSwapBuffers : son
 *   tampon avant change) pour chaque texture qui vise son drawable, et quand
 *   une texture sert sans avoir été copiée depuis le dernier échange.
 *
 *   Refus : texture, surface ou niveau inconnus, cible d'image qui n'est pas
 *   celle de la texture, texture 3D ou cube, niveau ≠ 0 pour un rectangle,
 *   surface plus grande que QGPU_MAX_TEX_DIM (QGPU_MAX_SURF_DIM pour un
 *   rectangle, 02/11) : QGPU_ST_BAD_ARG. Sans QGPU_CAP_SURF_TEX : l'opcode est
 *   inconnu (BAD_OPCODE).
 *
 *   TEX_READBACK — QGPU_OP_TEX_READBACK [tex, cible d'image, niveau, off, max]
 *
 *   Écrit à `off` (BAR0, multiple de 4) : w, h, d et le format de base du
 *   niveau (4 mots), puis ses w·h·d texels en mots ARGB big-endian (ligne 0
 *   d'abord, comme TEX_IMAGE : GL_BGRA + GL_UNSIGNED_INT_8_8_8_8_REV). Un
 *   niveau non défini rend w = h = d = 0. Plus de `max` octets, niveau de
 *   profondeur : QGPU_ST_BAD_ARG ; hors de la fenêtre : QGPU_ST_OOB. Sert au
 *   vidage autonome (outil), jamais au rendu. Sans QGPU_CAP_TEX_READBACK :
 *   BAD_OPCODE.
 *
 *   Longueur QGPU_LEN_TEX_READBACK_ROWS (QGPU_CAP_TEX_READBACK_ROWS) :
 *   [tex, cible d'image, niveau, off, max, y0, lignes]. L'en-tête est le même
 *   (taille ENTIÈRE du niveau) ; suivent seulement les w·lignes texels des
 *   lignes y0..y0+lignes-1. lignes = 0 : l'en-tête seul (taille du niveau).
 *   Niveau 3D (d > 1) ou fenêtre hors du niveau : QGPU_ST_BAD_ARG ; niveau
 *   non défini : en-tête nul, quelle que soit la fenêtre.
 */

/* ── v14 : tampons hôte (maillages statiques hors de BAR0) ───────────────────
 *
 *   BUF_CREATE  [id, size]     alloue `size` octets sur l'hôte (zéro).
 *   BUF_DESTROY [id]
 *   BUF_SUBDATA [id, dst_off, src_off, len]
 *     copie `len` octets de BAR0 (`src_off`) dans le tampon `id` à `dst_off`.
 *     len = 0 : sans effet. Un débordement du tampon ou de BAR0 = OOB.
 *     Recréer un id déjà pris = LIMIT. size = 0 ou size > QGPU_MAX_BUF_SIZE
 *     = BAD_ARG.
 *
 *   DRAW_RAW_BUF — mêmes règles que DRAW_RAW, mais voff / ioff sont relatifs
 *   au tampon hôte `vbuf` / `ibuf`. `QGPU_BUF_SHMEM` à la place d'un
 *   identifiant veut dire « offset dans BAR0 », pour mixer sommets hôte et
 *   indices encore dans la fenêtre. Un flux v13 ignore ces opcodes
 *   (BAD_OPCODE) : l'invité ne les émet que si version >= 14.
 */

/* ── v15 : transfert 16 bits (conversion par l'hôte, pas par le G4) ──────────
 *
 *   SURF_READBACK / SURF_UPLOAD et DEPTH_READBACK / DEPTH_UPLOAD acceptent
 *   encore la longueur 8 (xRGB8888 / float32, inchangé au bit près).
 *   Longueur 9 : le 8e argument est le format :
 *     couleur  QGPU_PF_XRGB8888 (0) ou QGPU_PF_RGB1555 (1, u16 BE)
 *     profondeur  QGPU_DF_FLOAT32 (0) ou QGPU_DF_UNORM16 (1, u16 BE 0..65535)
 *   L'hôte convertit. Un flux v14 refuse LEN 9 (WANT exacte → BAD_ARG) :
 *   l'invité n'émet LEN 9 que si version >= 15. STENCIL_* reste en mots 32.
 */

/* ── v16 : programmes ARB de sommets et de fragments ─────────────────────────
 *
 *   Pourquoi. Un port Direct3D (Colin McRae Rally, Feral/IndirectX) ne dessine
 *   qu'avec des programmes ARB (!!ARBvp1.0 / !!ARBfp1.0) et des attributs
 *   génériques ; GLEngine 10.4.6 les émule en logiciel si le pilote ne les
 *   annonce pas. L'hôte, lui, les compile tels quels : le texte traverse le
 *   fil sans traduction.
 *
 *   OBJETS — par contexte, identifiants 0..QGPU_MAX_PROG-1.
 *
 *   PROG_CREATE  [id, cible]   cible QGPU_PT_VERTEX (0x8620) ou
 *                              QGPU_PT_FRAGMENT (0x8804). Id déjà pris = LIMIT.
 *   PROG_STRING  [id, len, off]
 *       `len` octets de texte ASCII (1..QGPU_MAX_PROG_LEN, sans NUL) à `off`
 *       dans BAR0. Le texte doit commencer par l'en-tête de sa cible
 *       (« !!ARBvp1.0 » / « !!ARBfp1.0 ») ; tout autre octet que ASCII
 *       imprimable, tabulation ou fin de ligne vaut BAD_ARG. L'hôte compile.
 *       Un refus du compilateur de l'hôte vaut QGPU_ST_BAD_ARG **non fatal**
 *       (comme un dessin mal formé : la soumission continue, le statut final
 *       le rapporte, status_pc désigne la commande) et le programme est
 *       marqué CASSÉ : tout dessin qui le trouve lié ET actif vaut BAD_ARG
 *       (non fatal, dessin jeté). Un nouveau PROG_STRING le remplace.
 *   PROG_DESTROY [id]          un programme lié est délié.
 *   PROG_BIND    [cible, id]   id = QGPU_PROG_NONE délie. Le programme doit
 *                              être de cette cible.
 *   PROG_ENV     [cible, premier, n, off]
 *       n × 4 flottants big-endian à `off` → program.env[premier ..
 *       premier+n-1] de la cible, état DU CONTEXTE (pas du programme).
 *       premier + n <= QGPU_MAX_PROG_PARAMS. n = 0 : sans effet. NaN/inf =
 *       BAD_ARG.
 *   PROG_LOCAL   [id, premier, n, off]   idem, program.local du programme.
 *
 *   ACTIVATION — clés QGPU_SK_VERTEX_PROGRAM / QGPU_SK_FRAGMENT_PROGRAM
 *   (booléens, initial 0). Un programme n'agit que lié ET clé à 1, et
 *   seulement sur DRAW_RAW / DRAW_RAW_BUF : les opcodes hérités
 *   (DRAW_TRIANGLES…) ne passent jamais par un programme.
 *
 *   SÉMANTIQUE — celle d'OpenGL :
 *     - programme de sommets actif : l'hôte n'applique ni matrices, ni
 *       éclairage, ni texgen, ni plans de découpe (sauf OPTION
 *       ARB_position_invariant, qui garde la transformation fixe de la
 *       position) ; le programme lit state.matrix.*, program.env/local,
 *       vertex.attrib[k] (QGPU_VF_GEN(k)) et les attributs conventionnels du
 *       format. Le test « w ≈ 0 » du cœur (H4) ne s'applique pas : la
 *       position du sommet n'est pas la position de découpe.
 *     - programme de fragments actif : l'environnement de texture
 *       (QGPU_SK_*_ENV_MODE, COMBINE) est ignoré ; texture[u] est la texture
 *       LIÉE à l'unité u (QGPU_SK_TEXu_BIND), complète, que l'unité soit
 *       « allumée » ou non (QGPU_SK_TEXTUREu n'est pas consulté : Direct3D
 *       n'allume rien). Le mélange, l'alpha, la profondeur, le stencil, le
 *       brouillard restent ceux des clés.
 *     - l'axe y : le cœur rend la ligne 0 EN HAUT ; le backend réécrit
 *       result.position (y ← −y) dans le texte qu'il compile pour qu'un
 *       programme écrit pour OpenGL rende comme le pipeline fixe. Invisible
 *       sur le fil. fragment.position n'est PAS retourné (non tenu).
 *
 *   FORMAT DE SOMMET — QGPU_VF_GEN(k), cf. ci-dessus.
 *
 *   Un flux v15 ignore les opcodes (BAD_OPCODE), refuse les clés (BAD_ARG) et
 *   les bits de format (BAD_ARG) : l'invité n'émet rien de v16 sans
 *   version >= 16 et QGPU_CAP_PROGRAMS.
 */
#define QGPU_PT_VERTEX          0x8620  /* GL_VERTEX_PROGRAM_ARB */
#define QGPU_PT_FRAGMENT        0x8804  /* GL_FRAGMENT_PROGRAM_ARB */

/* PROG_GETINFO : objet ARB existant, compilé, non cassé ; résultat u32 BE
   à off aligné sur 4, fenêtre de 4 octets dans BAR0. Aucun octet écrit en
   erreur. Les valeurs sont celles du programme hôte (réécrit si nécessaire),
   sans estimation ni substitution. PROG_STRING doit précéder la requête ;
   aucun dessin ou PROG_BIND n'est requis. BAD_ARG : objet/pname invalide,
   GLSL, programme sans texte ou refusé ; OOB : fenêtre invalide ; BACKEND :
   capacité absente ou erreur du pilote hôte.
   [B] Khronos ARB_vertex_program rev. 46, §6.1.12 ; ARB_fragment_program
   rev. 28, §6.1.12 (registry.khronos.org/OpenGL/extensions/ARB/).
   Pnames acceptés : 0x88a2 (native instructions), 0x88a6 (temporaries),
   0x88aa (parameters), 0x88ae (attribs), 0x88b6 (under native limits) ;
   VP seulement : 0x88b2 (address registers) ; FP seulement :
   0x8808 (native ALU), 0x8809 (native TEX), 0x880a (native indirections). */

/* ── v21 : programmes GLSL (OpenGL 2.0 / ARB_shader_objects) ─────────────────
 *
 *   Pourquoi. DarkPlaces (Nexuiz) ne prend son chemin de rendu GLSL que si
 *   GL_ARB_fragment_shader est annoncée, et le rendu logiciel d'Apple ne sait
 *   pas exécuter un programme de fragments GLSL. GLEngine compile et lie
 *   LUI-MÊME (compilateur 3Dlabs de libGLProgrammability : c'est lui qui
 *   répond à COMPILE_STATUS, LINK_STATUS, glGetUniformLocation…) ; l'invité
 *   relit dans les objets de GLEngine le texte des shaders attachés, les
 *   uniforms actifs et leurs emplacements, les attributs et leurs
 *   emplacements, et envoie tout à l'hôte, qui recompile le même texte.
 *   docs/protocole-v21-glsl.md, docs/re/glsl-glengine.md.
 *
 *   OBJET — un programme GLSL est un programme du contexte (même espace
 *   d'identifiants que la v16) créé par PROG_CREATE [id, QGPU_PT_GLSL]. Il
 *   se DÉFINIT par une suite de commandes, puis GLSL_LINK :
 *
 *   GLSL_SOURCE  [id, étage, len, off]
 *       `len` octets (1..QGPU_MAX_GLSL_LEN, sans NUL) de texte GLSL à `off`
 *       dans BAR0, pour l'étage QGPU_GLSL_VERTEX (0x8B31) ou
 *       QGPU_GLSL_FRAGMENT (0x8B30) : un « shader object » attaché. Octets
 *       admis : ASCII imprimable, tabulation, fins de ligne (sinon BAD_ARG).
 *       QGPU_MAX_GLSL_SRC textes au plus (LIMIT au-delà). Sur un programme
 *       déjà lié (ou cassé), le premier GLSL_SOURCE COMMENCE UNE NOUVELLE
 *       DÉFINITION : textes, attributs, uniforms et valeurs sont oubliés.
 *   GLSL_ATTRIB  [id, emplacement, len, off]
 *       le nom (1..QGPU_MAX_GLSL_NAME octets, identificateur GLSL) de
 *       l'attribut que l'hôte lie à l'emplacement générique 0..15
 *       (glBindAttribLocation avant l'édition des liens) : c'est l'emplacement
 *       que GLEngine a donné, donc celui des QGPU_VF_GEN(k) du format.
 *   GLSL_UNIFORM [id, emplacement, type, n, len, off]
 *       déclare un uniform actif : nom (sans « [0] »), type GL (QGPU_GT_*),
 *       taille de tableau n >= 1, et son EMPLACEMENT de base dans la table de
 *       valeurs du programme (celui de GLEngine). Un élément occupe 1
 *       emplacement (vec4), 2 pour mat2, 3 pour mat3, 4 pour mat4 (colonnes)
 *       — QGPU_GT_SLOTS(type) ; l'élément j est à emplacement + j ×
 *       QGPU_GT_SLOTS(type). emplacement + n × QGPU_GT_SLOTS(type) <=
 *       QGPU_MAX_GLSL_SLOTS, QGPU_MAX_GLSL_UNIFORMS déclarations au plus
 *       (LIMIT). Un nom commençant par « gl_ » vaut BAD_ARG : l'état intégré
 *       vient des clés, des matrices et des lumières.
 *   GLSL_LINK    [id]
 *       l'hôte compile chaque texte, lie les attributs, édite les liens et
 *       résout les uniforms déclarés. Refus du compilateur ou de l'éditeur de
 *       liens de l'hôte : QGPU_ST_BAD_ARG NON FATAL (comme PROG_STRING), le
 *       programme est CASSÉ et son journal est gardé (GLSL_INFO_LOG). Un
 *       uniform déclaré que l'hôte n'a pas gardé actif est ignoré.
 *   GLSL_UNIFORMS [id, premier, n, off]
 *       n × 4 mots big-endian à `off` → emplacements [premier, premier + n)
 *       de la table du programme. Un mot est lu selon le type déclaré qui le
 *       couvre : flottant IEEE (float, vec, mat) ou entier signé (int, ivec,
 *       bool, bvec : 0 / non 0 ; sampler : l'unité, 0..QGPU_MAX_IMAGE_UNITS-1).
 *       Tout ou rien : un flottant NaN/infini/démesuré ou une unité hors
 *       bornes vaut BAD_ARG et rien n'est écrit. Accepté avant comme après
 *       GLSL_LINK : les valeurs survivent à l'édition des liens.
 *   GLSL_INFO_LOG [id, max, off]
 *       journal de l'hôte du dernier GLSL_LINK (compilation et liens), octets
 *       ASCII terminés par NUL, tronqué à `max` (1..QGPU_MAX_GLSL_LOG) octets,
 *       écrit à `off` : l'invité peut noter POURQUOI l'hôte refuse.
 *
 *   LIAISON — PROG_BIND [QGPU_PT_GLSL, id | QGPU_PROG_NONE]. Un programme
 *   GLSL lié (PROG_BIND) et accepté par l'hôte AGIT sur DRAW_RAW,
 *   DRAW_RAW_BUF et DRAW_NATIVE (pas sur les opcodes hérités), et il PRIME
 *   sur les programmes ARB : les clés QGPU_SK_VERTEX_PROGRAM /
 *   _FRAGMENT_PROGRAM ne sont pas lues. Un étage sans shader reste au
 *   pipeline fixe (OpenGL 2.0). Lié mais cassé, ou jamais lié : tout dessin
 *   vaut BAD_ARG non fatal (jeté).
 *
 *   SÉMANTIQUE — celle d'OpenGL 2.0 :
 *     - l'état intégré que lisent les shaders (gl_ModelViewMatrix…,
 *       gl_TextureMatrix[u], gl_LightSource, gl_FrontMaterial, gl_Fog,
 *       gl_ClipPlane, gl_DepthRange…) est celui des clés, matrices et lumières
 *       du contexte, comme pour le pipeline fixe ;
 *     - attributs : gl_Vertex, gl_Normal, gl_Color, gl_SecondaryColor,
 *       gl_FogCoord, gl_MultiTexCoord0..7 viennent des champs conventionnels
 *       du format (ou des valeurs courantes), les attributs nommés des
 *       QGPU_VF_GEN(k) de leur emplacement (GEN(0) : la position) ;
 *     - échantillonneurs : sampler* = u lit la texture de l'unité u
 *       (QGPU_SK_UNIT(u) : texturage à 1, texture complète), de la cible du
 *       type ; une unité échantillonnée sans texture rend la texture 0 (noir).
 *       Unités 0..QGPU_MAX_IMAGE_UNITS-1 ;
 *     - l'axe y : le backend réécrit les textes pour que le programme rende
 *       comme le pipeline fixe (gl_Position.y retourné après le main du
 *       shader de sommets ; gl_FragCoord.y compté depuis le bas de la
 *       surface). Invisible sur le fil.
 *
 *   Un flux v20 ignore les opcodes (BAD_OPCODE, fatal) et les clés 130..161
 *   (BAD_ARG) : l'invité n'émet rien de v21 sans version >= 21 et
 *   QGPU_CAP_GLSL.
 */
#define QGPU_PT_GLSL            0x8B40  /* GL_PROGRAM_OBJECT_ARB */
#define QGPU_GLSL_FRAGMENT      0x8B30  /* GL_FRAGMENT_SHADER_ARB */
#define QGPU_GLSL_VERTEX        0x8B31  /* GL_VERTEX_SHADER_ARB */
/* Types d'uniform (valeurs d'OpenGL 2.0) */
#define QGPU_GT_FLOAT           0x1406
#define QGPU_GT_FLOAT_VEC2      0x8B50
#define QGPU_GT_FLOAT_VEC3      0x8B51
#define QGPU_GT_FLOAT_VEC4      0x8B52
#define QGPU_GT_INT             0x1404
#define QGPU_GT_INT_VEC2        0x8B53
#define QGPU_GT_INT_VEC3        0x8B54
#define QGPU_GT_INT_VEC4        0x8B55
#define QGPU_GT_BOOL            0x8B56
#define QGPU_GT_BOOL_VEC2       0x8B57
#define QGPU_GT_BOOL_VEC3       0x8B58
#define QGPU_GT_BOOL_VEC4       0x8B59
#define QGPU_GT_FLOAT_MAT2      0x8B5A
#define QGPU_GT_FLOAT_MAT3      0x8B5B
#define QGPU_GT_FLOAT_MAT4      0x8B5C
#define QGPU_GT_SAMPLER_1D      0x8B5D
#define QGPU_GT_SAMPLER_2D      0x8B5E
#define QGPU_GT_SAMPLER_3D      0x8B5F
#define QGPU_GT_SAMPLER_CUBE    0x8B60
#define QGPU_GT_SAMPLER_1D_SHADOW 0x8B61
#define QGPU_GT_SAMPLER_2D_SHADOW 0x8B62
#define QGPU_GT_SAMPLER_2D_RECT 0x8B63
#define QGPU_GT_SAMPLER_2D_RECT_SHADOW 0x8B64
#define QGPU_GT_IS_SAMPLER(t)   ((t) >= QGPU_GT_SAMPLER_1D && (t) <= QGPU_GT_SAMPLER_2D_RECT_SHADOW)
#define QGPU_GT_IS_MAT(t)       ((t) >= QGPU_GT_FLOAT_MAT2 && (t) <= QGPU_GT_FLOAT_MAT4)
/* emplacements (vec4) par élément */
#define QGPU_GT_SLOTS(t)        ((t) == QGPU_GT_FLOAT_MAT2 ? 2 : (t) == QGPU_GT_FLOAT_MAT3 ? 3 : \
                                 (t) == QGPU_GT_FLOAT_MAT4 ? 4 : 1)

/* ── v18 : DRAW_NATIVE — sommets lus dans leur format d'origine ──────────────
 *
 *   Pourquoi. DOOM 3 (idTech4) donne ses sommets par des VBO entrelacés
 *   (idDrawVert, 60 octets : xyz 3f @0, st 2f @12, normale 3f @20, tangentes
 *   3f @32 et @44, couleur 4ub @56). Avec DRAW_RAW(_BUF), le plugin devait
 *   REPACKER chaque sommet en flottants qgpu sur le PowerPC émulé (79 000
 *   sommets et ~7 Mo par image) : premier poste de temps. Avec DRAW_NATIVE,
 *   l'invité recopie le VBO tel quel dans un tampon hôte (BUF_SUBDATA, une
 *   fois tant qu'il ne change pas) et décrit sa disposition ; c'est l'hôte
 *   qui convertit.
 *
 *   QGPU_OP_DRAW_NATIVE [mode, n, ibuf, ioff, itype, premier, nattr, aoff]
 *
 *   mode    : QGPU_PRIM_MODE_*, comme DRAW_RAW.
 *   n       : nombre d'indices lus (indexé) ou de sommets dessinés.
 *             1..QGPU_MAX_VERTS.
 *   ibuf    : tampon hôte des indices, ou QGPU_BUF_SHMEM : `ioff` est alors
 *             un offset dans BAR0 (multiple de 4, comme DRAW_RAW). Ignoré
 *             quand itype = QGPU_IDX_NONE.
 *   ioff    : offset des indices en octets dans ce tampon.
 *   itype   : QGPU_IDX_NONE / _U16 / _U32 ; indices GRAND-BOUTISTES (écrits
 *             par l'invité, jamais permutés par l'hôte).
 *   premier : non indexé : premier sommet dessiné (glDrawArrays) ; indexé :
 *             doit valoir 0 (réservé, BAD_ARG sinon) — sauf sous
 *             QGPU_CAP_GEOM_HOST (A4) : BASE des indices, l'indice i désigne
 *             le sommet i − premier des descripteurs (un indice < premier =
 *             BAD_ARG). L'invité recopie un tableau client à partir de son
 *             plus petit sommet cité sans réécrire les indices.
 *   nattr   : nombre de descripteurs, 1..QGPU_NATIVE_MAX_ATTRS.
 *   aoff    : offset dans BAR0 (multiple de 4) d'une table de nattr
 *             descripteurs de QGPU_NATIVE_DESC_WORDS mots big-endian :
 *
 *     [code, buf, offset, pas, type, taille | drapeaux]
 *
 *     code   : attribut qgpu — QGPU_NA_POSITION (0), _NORMAL (1), _COLOR (2),
 *              _SEC_COLOR (3), _FOG (4), QGPU_NA_TEX(u) = 8 + u (u 0..7),
 *              QGPU_NA_GEN(k) = 16 + k (k 0..15). Au plus une fois chacun.
 *     buf    : tampon hôte (BUF_CREATE). QGPU_BUF_SHMEM seulement sous
 *              QGPU_CAP_GEOM_HOST (A4) : `offset` est alors un offset
 *              ABSOLU dans BAR0, et les bornes (point 3 ci-dessous) se
 *              comptent sur la fenêtre entière ; sans le bit, des sommets
 *              encore dans BAR0 passent par DRAW_RAW.
 *     offset : octet du premier sommet (sommet d'indice 0) dans le tampon.
 *     pas    : octets d'un sommet au suivant ; 0 = serré (taille × octets du
 *              type), comme OpenGL. Aucun alignement exigé.
 *     type   : énumération d'OpenGL — QGPU_NT_BYTE 0x1400, _UBYTE 0x1401,
 *              _SHORT 0x1402, _USHORT 0x1403, _INT 0x1404, _UINT 0x1405,
 *              _FLOAT 0x1406, _DOUBLE 0x140A. Données GRAND-BOUTISTES.
 *     taille : 8 bits bas = nombre de composantes 1..4 ; bit 8
 *              (QGPU_NA_NORMALIZED) = entier normalisé : non signé → c/(2^b−1)
 *              dans [0,1], signé → (2c+1)/(2^b−1) dans [−1,1] (règle
 *              d'OpenGL 2.1, celle de l'hôte). Sans le bit, un entier vaut sa
 *              valeur. Le bit est sans effet sur FLOAT et DOUBLE. Les autres
 *              bits sont réservés (non nuls = BAD_ARG). Attention : OpenGL
 *              normalise TOUJOURS glColorPointer, glSecondaryColorPointer et
 *              glNormalPointer entiers ; c'est à l'invité de poser le bit.
 *
 *   SÉMANTIQUE. Le cœur calcule la plage [lo, hi] des sommets lus (indexé :
 *   min et max des indices ; sinon premier .. premier + n − 1), vérifie que
 *   chaque attribut y reste dans son tampon (offset + pas × hi + taille ×
 *   octets <= taille du tampon), convertit CES sommets — et, si les indices
 *   sont épars (hi − lo + 1 > n), seulement ceux qu'ils citent — vers la forme
 *   DRAW_RAW (flottants, ordre fixe du protocole), rebase les indices sur lo,
 *   puis prend exactement le chemin de DRAW_RAW : même programme, mêmes
 *   valeurs courantes pour les attributs absents, même assainissement (NaN →
 *   0, saturation, cf. sane_coord), même test w ≈ 0 sur les sommets cités,
 *   mêmes backends. Formes remises au backend :
 *     position  : `taille` composantes (2, 3 ou 4 ; 1 = BAD_ARG) ;
 *     normale 3, couleur 4, secondaire 3, brouillard 1, texcoord 4,
 *     générique 4 : les composantes manquantes sont complétées comme OpenGL,
 *     (0, 0, 0, 1) ; une taille supérieure à la forme (normale à 4…) ne lit
 *     que les premières composantes.
 *   Sans code 0, la position est le générique 0 (QGPU_NA_GEN(0), aliasing
 *   ARB) ; sans l'un ni l'autre = BAD_ARG. Un générique exige
 *   QGPU_CAP_PROGRAMS (sinon BAD_ARG), comme QGPU_VF_GEN(k). La clé
 *   QGPU_SK_GEN_SIZES n'est PAS lue : la taille vient du descripteur.
 *
 *   REFUS. Tout refus de DRAW_NATIVE vaut QGPU_ST_BAD_ARG NON FATAL (dessin
 *   jeté, la soumission continue, comme un dessin mal formé) — y compris les
 *   bornes (aoff ou indices hors de BAR0, plage hors d'un tampon), qui valent
 *   OOB pour DRAW_RAW : un VBO mal dimensionné par le jeu ne doit coûter que
 *   son dessin. Liste : mode, itype, n = 0 ou > QGPU_MAX_VERTS, premier ≠ 0
 *   indexé, premier + n débordant 32 bits, nattr hors de 1..24, aoff hors de
 *   BAR0 ou non aligné, code inconnu (5..7, > 31) ou en double, buf inexistant
 *   ou QGPU_BUF_SHMEM sans QGPU_CAP_GEOM_HOST, type inconnu, taille 0 ou > 4, drapeaux réservés,
 *   position à 1 composante, ni position ni générique 0, générique sans
 *   QGPU_CAP_PROGRAMS, indices hors de leur tampon, plage d'un attribut hors
 *   de son tampon, hi − lo + 1 > QGPU_MAX_VERTS. Un index n'a pas d'autre
 *   borne que celle de chaque tampon.
 *
 *   Un device v17 répond QGPU_ST_BAD_OPCODE (FATAL : la soumission s'arrête) :
 *   l'invité ne l'émet que si version >= 18 et QGPU_CAP_NATIVE.
 */
#define QGPU_NATIVE_MAX_ATTRS   24
#define QGPU_NATIVE_DESC_WORDS  6
#define QGPU_NA_POSITION        0
#define QGPU_NA_NORMAL          1
#define QGPU_NA_COLOR           2
#define QGPU_NA_SEC_COLOR       3
#define QGPU_NA_FOG             4
#define QGPU_NA_TEX(u)          (8 + (u))       /* u 0..QGPU_MAX_UNITS-1 */
#define QGPU_NA_GEN(k)          (16 + (k))      /* k 0..QGPU_VF_GEN_MAX-1 */
#define QGPU_NA_CODE_MAX        31
#define QGPU_NA_SIZE_MASK       0xFF
#define QGPU_NA_NORMALIZED      0x100
#define QGPU_NT_BYTE            0x1400
#define QGPU_NT_UBYTE           0x1401
#define QGPU_NT_SHORT           0x1402
#define QGPU_NT_USHORT          0x1403
#define QGPU_NT_INT             0x1404
#define QGPU_NT_UINT            0x1405
#define QGPU_NT_FLOAT           0x1406
#define QGPU_NT_DOUBLE          0x140A

/* ── A4 : DRAW_RAW_SANE — le tri des sommets fous, fait par l'hôte ──────────
 *
 *   Pourquoi. Le chemin Begin/End (GLEngine écrit les sommets directement dans
 *   BAR0) passait chaque mot de chaque sommet au crible sur le G4 émulé
 *   (raw_scan_nan du plugin) : 12,8 % du fil principal de Nexuiz ARB au
 *   30/09 (bench/a4/depart), des centaines de milliers de sommets par image.
 *
 *   QGPU_OP_DRAW_RAW_SANE [mode, n, voff, pas, format, ioff, itype, premier,
 *                          nverts, drapeaux]
 *
 *   Les neuf premiers mots : exactement DRAW_RAW (mêmes règles, mêmes refus,
 *   BAR0 seulement). drapeaux : QGPU_RAWS_KEEP_W0 (sous programme de sommets :
 *   w = 0 n'est pas fou, volumes d'ombre projetés à l'infini) ; autres bits
 *   réservés (BAD_ARG). La clé QGPU_SK_GEN_SIZES doit valoir 0 pour les
 *   génériques du format (sinon BAD_ARG).
 *
 *   Un sommet (parmi les nverts) est FOU si l'un de ses mots a des bits
 *   IEEE |u| >= 0x4e6e6b28 (NaN, infini, |v| >= 1e9), ou, sans
 *   QGPU_RAWS_KEEP_W0 et avec une position à 4 composantes, |w| < 1e-6
 *   (bits < 0x358637bd). Sans sommet fou : DRAW_RAW. Sinon :
 *     GL_TRIANGLES indexé : les triangles dont un indice est >= nverts ou
 *       cite un sommet fou sont retirés, le reste dessiné dans l'ordre
 *       (un reste de moins de 3 indices en fin de liste est ignoré) ;
 *     GL_TRIANGLES non indexé : les triangles entiers gardés sont recopiés
 *       bout à bout (premier + 3t…) et dessinés sans indices ;
 *     autre mode : le dessin est jeté (statut OK) ;
 *     rien à dessiner : statut OK.
 *   Les mots fous d'un sommet fou non cité mais converti valent 0. C'est à la
 *   lettre ce que faisait raw_fix_nan dans le plugin : le backend reçoit les
 *   mêmes sommets et les mêmes indices (tests/qgpu_core_test.c, A4).
 *   Un refus est un BAD_ARG non fatal, comme DRAW_RAW ; un device sans
 *   QGPU_CAP_GEOM_HOST répond BAD_OPCODE (fatal) — l'invité ne l'émet pas. */
#define QGPU_RAWS_KEEP_W0       0x00000001
#define QGPU_RAWS_ON            0x80000000  /* interne au cœur, jamais sur le fil */

/* ── Tranches de clients : la DISPOSITION que le device publie ──────────────
 *
 *   Plusieurs processus (une application OpenGL = un client) partagent le
 *   device. Le kext découpe BAR0 en QGPU_REG_CLIENTS tranches égales (ABI,
 *   qgpu_abi.h) ; le DEVICE découpe ses identifiants d'objets en autant de
 *   plages, une par classe d'objets, et publie le nombre d'identifiants par
 *   client de chaque classe dans la table QGPU_REG_LAYOUT (registre
 *   QGPU_REG_LAYOUT_CLASS(k)) : le client de la tranche i possède
 *   [i·n, (i+1)·n). Les macros ci-dessous sont ce que le device de CE fichier
 *   publie ; le plugin les compare aux registres à l'ouverture et refuse un
 *   device qui dit autre chose (QEMU d'un autre en-tête). Le kext, lui, ne les
 *   connaît pas : à la fermeture d'un client il écrit l'index de la tranche
 *   dans QGPU_REG_CLIENT_RESET, et c'est le device qui détruit les objets des
 *   plages (contextes avec leurs programmes et leur requête ouverte, surfaces,
 *   textures, requêtes, tampons).
 *
 *   Les classes 0 et 1 sont, par convention d'ABI, les contextes et les
 *   surfaces (sorties ctx_base / surf_base de QGPU_UC_GET_SLOT).
 */
#define QGPU_CLASS_CTX          0
#define QGPU_CLASS_SURF         1
#define QGPU_CLASS_TEX          2
#define QGPU_CLASS_QUERY        3
#define QGPU_CLASS_BUF          4
#define QGPU_CLASS_COUNT        5   /* ≤ QGPU_REG_LAYOUT_CLASSES */

#define QGPU_MAX_CLIENTS        4
#define QGPU_CLIENT_CTX_IDS     (QGPU_MAX_CTX / QGPU_MAX_CLIENTS)    /* 32 (4 jusqu au 26/09) */
#define QGPU_CLIENT_SURF_IDS    (QGPU_MAX_SURF / QGPU_MAX_CLIENTS)   /* 32 (16 jusqu au 26/09) */
#define QGPU_CLIENT_TEX_IDS     (QGPU_MAX_TEX / QGPU_MAX_CLIENTS)    /* 1024 */
#define QGPU_CLIENT_QUERY_IDS   (QGPU_MAX_QUERIES / QGPU_MAX_CLIENTS) /* 16, v8 */
#define QGPU_CLIENT_BUF_IDS     (QGPU_MAX_BUF / QGPU_MAX_CLIENTS)     /* 64, v14 */

/* ── A4 : bloc d'état (QGPU_CAP_STATE_BLOCK) ────────────────────────────────
 *
 *   Jusqu'ici, à chaque dessin dont l'état a pu changer, l'invité (le G4
 *   émulé, ~10 fois plus lent que l'hôte) lisait l'état de GLEngine,
 *   calculait les clés QGPU_SK_* et les comparait à l'ombre du dernier envoi
 *   (compute_state, send_state du plugin). STATE_BLOCK déplace ce travail
 *   dans le cœur : l'invité ne fait plus que RECOPIER quatre fenêtres de
 *   l'état de GLEngine de Tiger 10.4 (octets gros-boutistes, tels quels),
 *   le cœur en tire les clés et ne pose que celles qui diffèrent de l'état
 *   courant du contexte. La commande porte les octets : le cœur ne lit
 *   JAMAIS la mémoire de l'invité hors du flux, et toute clé qu'il en tire
 *   passe la même validation qu'un SET_STATE.
 *
 *   QGPU_OP_STATE_BLOCK [drapeaux, largeur, hauteur, sbits, W0, W1, W2, W3, LOD
 *                        (, vecteur de contrôle : QGPU_SK_COUNT mots)]
 *
 *   drapeaux  QGPU_SB_F_* ci-dessous ; un bit inconnu = BAD_ARG.
 *   largeur, hauteur : taille de la surface vue par l'invité (ciseaux).
 *   sbits     bits de stencil du drawable (0 = pas de stencil).
 *   W0..W3    fenêtres de l'état de GLEngine (base = QGPU_SB_W*_OFF, octets
 *             relatifs au bloc d'état de GLEngine, QGPU_SB_W*_N mots).
 *   LOD       les 8 biais de LOD d'unité (glTexEnv GL_TEXTURE_LOD_BIAS),
 *             mot à QGPU_SB_LOD_OFF + u × QGPU_SB_LOD_STRIDE.
 *
 *   Clés tirées : toutes celles des plages que l'invité enverrait par
 *   SET_STATE (géométrie si F_V7, v8 si F_V8, 1.4 si F_TEX14, unités 4..7
 *   si F_UNITS8, 8..15 si F_GLSL), SAUF les clés « chaudes » : les quatre
 *   clés de chaque unité 0..15, GL_COMBINE et ses sources (0..7), et
 *   l'activation des programmes. Celles-là viennent du verdict de l'invité
 *   (identifiants de texture, programmes connus de l'hôte) et partent
 *   toujours par SET_STATE, AVANT le bloc. Les règles de calcul sont celles
 *   de compute_state (guest/gldriver/pomppc_accel.c) ; les valeurs
 *   « conservées » (couleur de brouillard sans brouillard, facteur et unités
 *   de décalage sans décalage) sont l'état courant du contexte si F_VALID,
 *   0 sinon. Ordre de pose : celui des plages, clé croissante ; au premier
 *   refus (validation de SET_STATE), le statut de ce refus, et les clés
 *   suivantes ne sont pas posées — comme la suite de SET_STATE qu'il
 *   remplace.
 *
 *   F_CHECK (contrôle) : le vecteur calculé par l'invité (QGPU_SK_COUNT
 *   mots, index = clé) suit les fenêtres ; le cœur compare clé à clé ce
 *   qu'il a tiré, compte les écarts (journal de QEMU, lignes « qgpu: bloc
 *   d'état ») et pose le vecteur de l'INVITÉ : le rendu est celui de
 *   l'ancienne voie, l'écart est seulement mesuré.
 */
#define QGPU_SB_HDR             4       /* drapeaux, largeur, hauteur, sbits */
#define QGPU_SB_W0_OFF          0x24ac  /* normalisation (0x24ad, 0x24ae) */
#define QGPU_SB_W0_N            1
#define QGPU_SB_W1_OFF          0x2d44  /* éclairage, alpha, mélange, profondeur,
                                           brouillard, lignes, masques */
#define QGPU_SB_W1_N            65      /* .. 0x2e48 */
#define QGPU_SB_W2_OFF          0x30bc  /* taille et paramètres de point */
#define QGPU_SB_W2_N            7       /* .. 0x30d8 */
#define QGPU_SB_W3_OFF          0x3168  /* décalage, modes de polygone, faces,
                                           ciseaux, ombrage, stencil */
#define QGPU_SB_W3_N            23      /* .. 0x31c4 */
#define QGPU_SB_LOD_OFF         (0x31c4 + 0x3c) /* unité 0 : GS_TEXUNIT0 + TU_LOD_BIAS */
#define QGPU_SB_LOD_STRIDE      0x7c
#define QGPU_SB_LOD_N           8
#define QGPU_SB_WORDS           (QGPU_SB_W0_N + QGPU_SB_W1_N + QGPU_SB_W2_N + \
                                 QGPU_SB_W3_N + QGPU_SB_LOD_N)       /* 104 */
#define QGPU_SB_F_RAW           0x0001  /* dessin du chemin brut (modes de polygone) */
#define QGPU_SB_F_VALID         0x0002  /* valeurs conservées = état courant */
#define QGPU_SB_F_STENCIL       0x0004  /* la surface a un stencil suivi */
#define QGPU_SB_F_CHECK         0x0008  /* vecteur de contrôle joint */
#define QGPU_SB_F_V7            0x0100  /* plages envoyées : géométrie (v7) */
#define QGPU_SB_F_V8            0x0200  /* fin du pipeline fixe (v8) */
#define QGPU_SB_F_TEX14         0x0400  /* OpenGL 1.4 (v10) */
#define QGPU_SB_F_PROG          0x0800  /* programmes ARB (v16) */
#define QGPU_SB_F_UNITS8        0x1000  /* unités 4..7 (v17) */
#define QGPU_SB_F_GLSL          0x2000  /* unités d'image 8..15 (v21) */
#define QGPU_SB_F_ALL           0x3F0F

#endif /* QGPU_PROTO_H */
