/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 VERHILLE Arnaud */
/*
 * pomppc_accel.c — accélération du plugin OpenGL POMPPC par le GPU de l'hôte.
 *
 * Principe (docs/gpu-3d-tiger.md §5) :
 *
 *   GLEngine transforme, éclaire, découpe et élimine les faces, puis appelle
 *   les procédures de rastérisation installées par gldInitDispatch avec des
 *   sommets en coordonnées fenêtre. Le plugin remplace celles qu'il sait
 *   rendre (effacement, triangles, bandes, éventails, quads, polygones) par des
 *   versions qui traduisent en commandes qgpu, exécutées sur le GPU hôte dans
 *   une surface qui double le tampon de dessin logiciel.
 *
 *   Tout le reste (textures, brouillard, stencil, points, lignes, pixels…)
 *   continue d'être rendu par le GLDriver d'Apple, dans son tampon. Les deux
 *   copies (tampon invité, surface hôte) sont tenues cohérentes par un
 *   drapeau de fraîcheur par tampon (couleur, profondeur) :
 *
 *     SYNCED      les deux copies sont identiques ;
 *     HOST_NEWER  l'hôte a dessiné depuis : relire avant tout usage invité ;
 *     SW_NEWER    l'invité a dessiné (ou contenu inconnu) : téléverser avant
 *                 tout dessin hôte.
 *
 *   Les points de synchronisation vers l'invité sont les procédures d'échange
 *   et de vidage (0x58/0x5c/0x60), gldFlush/gldFinish, et chaque procédure
 *   logicielle qui lit ou écrit le tampon. Un effacement complet rend la copie
 *   précédente inutile : il ne déclenche aucun téléversement.
 *
 * Le module est sûr par défaut : si le device est absent, si un état GL sort
 * du domaine accéléré ou si une soumission échoue, on retombe sur le code
 * d'Apple, qui est exact.
 *
 * Variables d'environnement :
 *   POMPPC_GL_DISABLE=1   ne jamais accélérer (le plugin reste un mandataire)
 *   POMPPC_GL_STATS=1     bilan sur stderr à la fin du processus
 *   POMPPC_GL_DIRECT=0    pas de présentation directe (voir present_direct) ;
 *                         =f en plein écran seulement, =c même sous un curseur
 *                         en mouvement. Sous Quartz Extreme, plein écran
 *                         seulement quoi qu'on pose ; sans effet dans le
 *                         WindowServer (direct_init)
 *   POMPPC_GL_PRESENT=0   pas de SURF_PRESENT (relecture + copie G4, pour A/B)
 *   POMPPC_GL_STATS=/chemin  (absolu) bilan ajouté au fichier toutes les 5 s, en
 *                         plus de celui de stderr (images/s,
 *                         relectures, replis, temps passé à soumettre et à copier)
 *   POMPPC_GL_GEOM=0/1/2  chemin brut : 0 coupé, 1 activé (défaut), 2 activé
 *                         avec un format de sommet fixe et large (mesure)
 *   POMPPC_GL_ARRAY=0/1/2 tableaux de sommets (RenderVertexArray / Buffer) :
 *                         0 coupé (défaut) — GLEngine déroule via Begin/End ;
 *                         1 mixte : GL_VERTEX_ARRAY actif pose cfg+0x78,
 *                         DrawArrays/DrawElements quittent Begin/End ; le
 *                         descripteur cfg+0x11c reste pour glBegin ;
 *                         2 forcé GeForce3 : cfg+0x11c retiré (glBegin jeté
 *                         tant qu'il n'a pas forcé le repli mixte)
 *   POMPPC_GL_ASYNC=0/1   doorbell asynchrone (défaut : activé si le device et
 *                         le kext le tiennent ; voir « soumission » plus bas)
 *   POMPPC_GL_VBO=0       pas de tampons hôte v14 (DRAW_RAW retraverse BAR0) ;
 *                         coupe aussi DRAW_NATIVE, qui en dépend
 *   POMPPC_GL_NATIVE=0    pas de DRAW_NATIVE (v18, QGPU_CAP_NATIVE) : les
 *                         tableaux adossés à des VBO sont de nouveau empaquetés
 *   POMPPC_GL_NATIVE_RANGE=0  ne pas croire la plage (ptr, longueur) de
 *                         gldFlushBuffer : tout le VBO devient sale (seul ce
 *                         que les dessins lisent est recopié, cf. raw_sync)
 *   POMPPC_GL_RAWSANE=0   A4 : les séries Begin/End partent en DRAW_RAW_SANE
 *                         (QGPU_CAP_GEOM_HOST) — l'hôte trie les sommets fous,
 *                         raw_fix_nan ne tourne plus sur le G4. Allumé par
 *                         défaut depuis le 30/09 ; =0 revient au tri du G4.
 *   POMPPC_GL_NATSHM=0    A4 : un dessin arrivé à RenderVertexArray avec des
 *                         tableaux CLIENTS (plage VAR de Colin McRae, mélange
 *                         VBO/client) part aux octets de l'application
 *                         (DRAW_NATIVE depuis BAR0, l'hôte convertit) au lieu
 *                         d'être empaqueté sommet par sommet. Allumé par
 *                         défaut depuis le 30/09 ; =0 revient à l'empaquetage.
 *   POMPPC_GL_XFER16=0    pas de transfert 16 bits hôte (v15) : fenêtre 16 bits
 *                         et Z 16 restent sans aller-retour
 *   POMPPC_GL_NOTE=chemin journal d'appoint (gl_note). SANS elle, rien n'est
 *                         écrit : le plugin tourne aussi dans le WindowServer,
 *                         en root. Ouvert une fois, O_EXCL|O_NOFOLLOW.
 *   POMPPC_GLTRACE=dir    trace (voir pomppc_gld.c) ; POMPPC_GLTRACE_STATE (état
 *                         GL vidé à chaque effacement, pas seulement au premier)
 *                         et POMPPC_GLTRACE_VERTS (sommets vidés en binaire)
 *
 * Index des autres variables, préfixe POMPPC_GL_ omis (01/11 ; détail au point
 * de lecture, getenv, et près des *_DEFAULT). Lues une fois pour la plupart ;
 * sauf mention, « =0 » coupe et le défaut
 * est allumé, à condition que le device annonce la capacité concernée :
 *
 *   Capacités et annonce : TEX3 (conversion des texels par l'hôte, v10), TEX3D,
 *     CUBE, RECT, SURFTEX (v20), TEX13, TEX14, XBAR (v12), COMBINE3 (v22),
 *     PIXEL (opérations de pixels, v13), PROG (programmes ARB, v16), GLSL (v21),
 *     GLSLPP (retouche du source GLSL avant glShaderSourceARB), GENSIZES, S3TC et
 *     VAR (extensions annoncées), ANNOUNCE (=0 : annonce d'Apple intacte), HIDDEN
 *     (échange d'un drawable caché sans présentation), RDIRTY (cfg+0x7a),
 *     TRIFILTER, VPNEED, VPIMM, MERGE (fusion des primitives), PENDCLOSE, TEXPAGE
 *     (pagination des textures, R5), TCLLOST, QFLUSH (soumission anticipée des
 *     requêtes ; =<n> : seuil en mots).
 *   Allégement du plugin (défaut *_DEFAULT = 1 ; « 2 » = contrôle, le calcul
 *     complet refait et comparé, là où il existe) : LAZYAPPLE, VERDICT,
 *     WHITELIST, TEXMEMO, STSKIP, STATEBLK, WLUNIF, IDXLAZY (0-2), IDXVEC (0-2),
 *     DISPONE, UNITVD, UVWIDE (0-2), PACKBITS (01/11), DISPFAST (0-2), PROGMEMO,
 *     MTXDIRTY (0-2), DISPLOCK, STUNIT (0-2), BEGINVD (0-2), LIGHTDIRTY (0-2),
 *     ZONES (0-2, défaut 1 ; ZONES_FORCE=1), et le bloc du levier B plus bas
 *     (TEXDEFER, SWAPLITE, DISPSEED, WINSEED ; PRESENTQ éteint, =1 l'allume).
 *   Quartz Extreme : QE_HZ (cadence des avis, défaut 60, 0 = sans limite),
 *     QE_ASYNC (=0 : avis synchrone), QE_DIRECT (=0 : pas de présentation par
 *     le noyau, méthode 5), QE_NONSIMPLE (=0 : pas d'avis pour une surface non
 *     simple, méthode 6), QE_NONSIMPLE_HZ (cadence de ces avis, défaut 20).
 *   Mesure et preuves : FRAMES=/chemin (frames.csv), DUMP=/dossier,
 *     DUMP_FRAMES=n (défaut 400), DUMP_TRIGGER=fichier|@image, DUMPFAIL=dossier,
 *     CAPTURE=chemin et CAPTURE_DELAY=n (défaut 2) : capture de la matrice.
 *   Sondes, éteintes sans la variable : COUNT, VERDICTCHECK, STATECHECK,
 *     BLOCKDUMP=a[:n], GEOMCHECK, GEOMDUMP=/chemin, GEOMDUMP_AT=n,
 *     GEOM_SLOTS=n, T3DDUMP, UNITPROBE=1, CMRPROBE=n, TEXALWAYS=1, NOCULL,
 *     FLIPFACE, GLYPHTEST=1|2, ALLEXT=1, TRYCUBE=n, TRY3D=n, VRAM_MB=n (défaut
 *     64), DP7B=1, ARRAY_STUB_SYNC ; CUBEPROBE (allumée, armée par le fichier
 *     du vidage déclenché, =0 la coupe).
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <pthread.h>
#include <sys/time.h>
#include <dlfcn.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <setjmp.h>
#include <sys/ucontext.h>
#include <mach-o/dyld.h>
#include <crt_externs.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOAccelTypes.h>

#include "qgpu_proto.h"
#include "pomppc_gld.h"
#include "pomppc_qgpu.h"
#include "pomppc_stpatch.h"

/* [B] SDK Tiger IOAccelTypes.h : IOAccelSurfaceInformation (68 octets PPC).
 * [C] IOKit Tiger IOAccelCreateSurface 0x90afbd8c : IOAccelConnect est le
 * port IOServiceOpen ; SurfaceControl 0x90afbf7c = méthode16, 2 scalaires→1.
 * Les fonctions sont résolues sans dépendance sur un header privé. */
static struct {
    io_service_t service;
    int made;                          /* G.mu : un backing PB a existé ici */
    IOReturn (*create)(io_service_t, UInt32, UInt32, io_connect_t *);
    IOReturn (*read)(io_connect_t, IOAccelSurfaceInformation *, UInt32);
    IOReturn (*write)(io_connect_t, IOAccelSurfaceInformation *, UInt32);
    IOReturn (*read_end)(io_connect_t);
    IOReturn (*write_end)(io_connect_t);
    IOReturn (*destroy)(io_connect_t);
} PB;
static pthread_once_t pb_once = PTHREAD_ONCE_INIT;
static void pb_init(void)
{
    CFTypeRef value;
    int version = 0;
    io_service_t service = IOServiceGetMatchingService(kIOMasterPortDefault,
                                      IOServiceMatching("POMPPCAccelerator"));
    if (!service)
        return;
    value = IORegistryEntryCreateCFProperty(service, CFSTR("POMPPCRGBAPBuffers"),
                                            kCFAllocatorDefault, 0);
    if (value) {
        if (CFGetTypeID(value) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &version);
        CFRelease(value);
    }
    PB.create = dlsym(RTLD_DEFAULT, "IOAccelCreateSurface");
    PB.read = dlsym(RTLD_DEFAULT, "IOAccelReadLockSurface");
    PB.write = dlsym(RTLD_DEFAULT, "IOAccelWriteLockSurface");
    PB.read_end = dlsym(RTLD_DEFAULT, "IOAccelReadUnlockSurface");
    PB.write_end = dlsym(RTLD_DEFAULT, "IOAccelWriteUnlockSurface");
    PB.destroy = dlsym(RTLD_DEFAULT, "IOAccelDestroySurface");
    if (version == 1 && PB.create && PB.read && PB.write && PB.read_end &&
        PB.write_end && PB.destroy)
        PB.service = service;
    else
        IOObjectRelease(service);
}
static int pb_available(void)
{
    pthread_once(&pb_once, pb_init);
    return PB.service != IO_OBJECT_NULL;
}
static int pb_control(io_connect_t port, UInt32 selector)
{
    UInt32 result = 0;
    return IOConnectMethodScalarIScalarO(port, 16, 2, 1, selector, (UInt32)0,
                                        &result) == KERN_SUCCESS && result == 1;
}
static io_connect_t pb_lookup(unsigned long sid)
{
    io_connect_t port = IO_OBJECT_NULL;
    /* Sans MAKE dans ce processus, aucun backing privé ne peut exister :
     * ne pas payer trois IPC par texture CGS (SURFTEX des jeux). Ce témoin
     * reste posé après détachement/destruction de contexte : le propriétaire
     * CGL peut encore vivre et son SID reste lisible par alias. Sous G.mu. */
    if (!PB.made || !sid || !pb_available() ||
        PB.create(PB.service, sid, 4, &port) != KERN_SUCCESS)
        return IO_OBJECT_NULL;
    if (!pb_control(port, POMPPC_SURFACE_LOOKUP_RGBA8)) {
        PB.destroy(port);
        return IO_OBJECT_NULL;
    }
    return port;
}
static int pb_exists(unsigned long sid)
{
    io_connect_t port = pb_lookup(sid);
    if (!port)
        return 0;
    PB.destroy(port);
    return 1;
}

/* v18 — DRAW_NATIVE : dessin depuis des tampons hôte BRUTS (copies telles
   quelles des VBO de l'application), sans empaquetage par l'invité. Contrat
   partagé avec le cœur ; ces définitions provisoires cèdent la place au vrai
   qgpu_proto.h dès qu'il les porte (fusion à faire).
     QGPU_OP_DRAW_NATIVE [mode, count, ibuf, ioff, itype, first, nattr, aoff]
     descripteur (6 mots, nattr à aoff dans BAR0) :
       [code, buf, offset, stride, type GL, taille | QGPU_NATTR_NORMALIZED] */
#ifndef QGPU_OP_DRAW_NATIVE
#define QGPU_OP_DRAW_NATIVE     0x005A
#define QGPU_LEN_DRAW_NATIVE    9
#define QGPU_CAP_NATIVE         0x00000100
#define QGPU_NATTR_WORDS        6
#define QGPU_NATTR_MAX          24
#define QGPU_NATTR_POSITION     0
#define QGPU_NATTR_NORMAL       1
#define QGPU_NATTR_COLOR        2
#define QGPU_NATTR_SEC_COLOR    3
#define QGPU_NATTR_FOG          4
#define QGPU_NATTR_TEX(u)       (8 + (u))
#define QGPU_NATTR_GEN(k)       (16 + (k))
#define QGPU_NATTR_NORMALIZED   0x100
#endif

/* Noms provisoires de l'agent plugin → noms du contrat v18 (qgpu_proto.h) */
#ifndef QGPU_NATTR_WORDS
#define QGPU_NATTR_WORDS        QGPU_NATIVE_DESC_WORDS
#define QGPU_NATTR_MAX          QGPU_NATIVE_MAX_ATTRS
#define QGPU_NATTR_POSITION     QGPU_NA_POSITION
#define QGPU_NATTR_NORMAL       QGPU_NA_NORMAL
#define QGPU_NATTR_COLOR        QGPU_NA_COLOR
#define QGPU_NATTR_SEC_COLOR    QGPU_NA_SEC_COLOR
#define QGPU_NATTR_FOG          QGPU_NA_FOG
#define QGPU_NATTR_TEX(u)       QGPU_NA_TEX(u)
#define QGPU_NATTR_GEN(k)       QGPU_NA_GEN(k)
#define QGPU_NATTR_NORMALIZED   QGPU_NA_NORMALIZED
#endif
#define POMPPC_PLUGIN_REV "20261205-coreimage-r2"
/* A4 : bloc d'état allumé par défaut depuis l'A/B d'intégration du 30/09
   (bench/matrice/ab-geo-a4tout) ; POMPPC_GL_STATEBLK=0 l'éteint */
#define STATEBLK_DEFAULT 1
/* 03/10, étape 3 (docs/d3-plugin-x86.md) : allumés le 04/10 après preuve
   (gltest, DOOM 3 sous contrôle, matrice avec vidage) et A/B DOOM 3 −3,3 %
   (docs/vitesse-doom3-x86.md §6.2, §7-§8). La variable d'environnement prime
   (POMPPC_GL_IDXLAZY=0 …). */
#define IDXLAZY_DEFAULT 1
#define IDXVEC_DEFAULT  1
#define DISPONE_DEFAULT 1
#define UNITVD_DEFAULT  1
/* 20/10/2026 (docs/d3-plugin-x86.md §9) : zones de la moitié. 0 = disposition
   d'avant ; 1 = indices débordant dans l'arène ; 2 = 1 + flux de 512 Kio.
   Défaut 1 depuis le 20/10 au soir (A/B hôte au repos : DOOM 3 −6,1 %, mieux
   que 2 ; UT2004 et Marble Blast neutres). */
#ifndef ZONES_DEFAULT
#define ZONES_DEFAULT   1
#endif
/* 21/10/2026 (docs/d3-plugin-x86.md §10) : le fil de DOOM 3 dans le plugin.
   HOTINLINE (compilation) : petits utilitaires chauds déclarés inline — gcc
   4.0 à -O2 n'inline que ce qui est déclaré tel (relevé d'instructions :
   gls, gctx_of, unit_mask, wl_extra… ~10 % du plugin en appels). Même calcul,
   sans arithmétique flottante déplacée (clamp01 et put_f ne font que
   comparer, to_u8 garde son expression). -DHOTINLINE_DEFAULT=0 rend l'ancien
   code. Les cinq autres sont des variables (POMPPC_GL_*), allumées par
   défaut depuis le 21/10 (A/B hôte au repos : DOOM 3 −3,8 %, Marble Blast
   −5,6 %, UT2004 neutre ; contrôle à 2 sans écart) : DISPFAST (dispatch),
   PROGMEMO (programmes), MTXDIRTY (matrices), STUNIT (clés d'unités),
   DISPLOCK (un verrou par dispatch). =0 les coupe un par un. */
#ifndef HOTINLINE_DEFAULT
#define HOTINLINE_DEFAULT 1
#endif
#if HOTINLINE_DEFAULT
#define HOT static inline
#else
#define HOT static
#endif
#ifndef DISPFAST_DEFAULT
#define DISPFAST_DEFAULT 1
#endif
#ifndef PROGMEMO_DEFAULT
#define PROGMEMO_DEFAULT 1
#endif
#ifndef MTXDIRTY_DEFAULT
#define MTXDIRTY_DEFAULT 1
#endif
#ifndef STUNIT_DEFAULT
#define STUNIT_DEFAULT 1
#endif
#ifndef DISPLOCK_DEFAULT
#define DISPLOCK_DEFAULT 1
#endif
/* 22/10/2026 (docs/plugin-allegement.md §3) : BEGINVD, verdict du glBegin
   repris du dispatch (clé du lot 2) ; 2 = contrôle. */
#ifndef BEGINVD_DEFAULT
/* allumé le 22/10 après l'A/B de bench/tcg/ab/ab-* (docs/plugin-allegement.md §6) */
#define BEGINVD_DEFAULT 1
#endif
/* 22/10/2026 : LIGHTDIRTY, lumières comparées au dessin seulement si un
   dispatch a signalé glLight (+0x0c 0x4) depuis ; 2 = contrôle. */
#ifndef LIGHTDIRTY_DEFAULT
/* allumé le 22/10 après l'A/B de bench/tcg/ab/ab-* (docs/plugin-allegement.md §6) */
#define LIGHTDIRTY_DEFAULT 1
#endif
/* 23/10/2026 (docs/plugin-allegement.md §7, levier E) : UVWIDE, verdict par
   unité élargi — le dispatch reprend aussi le verdict quand le bloc porte des
   bits d'environnement de texture par unité (+0x10), d'allumage ou de matrice
   de texture (+0x08 0x00ff0000), ou des bits qui n'agissent que sur le format
   (brouillard, éclairage, texgen, biais de LOD) ; 2 = contrôle (le complet est
   refait et comparé). Soumis à UNITVD (donc au verdict unique). */
#ifndef UVWIDE_DEFAULT
/* allumé le 23/10 après l'A/B de bench/tcg/ab/uvw-* (docs/plugin-allegement.md §7.7) */
#define UVWIDE_DEFAULT 1
#endif
#ifndef PACKBITS_DEFAULT
/* 01/11 : empaquetage sans flottants (va_pack_planned, put_f) */
#define PACKBITS_DEFAULT 1
#endif
/* +0x0c du bloc de changements, lumière i : bit 2 + 2i pour ses paramètres
   (glLightfv, glLightf), bit 3 + 2i pour son allumage (relevé R4,
   docs/re/bloc-changements-r4.md §2, complété le 22/10 par la scène
   litdirty : 0x4/0x8 lumière 0, 0x10/0x20 lumière 1…, 0x40000 au-delà est
   GL_COLOR_MATERIAL). */
#define LD_LIGHTS    0x0003fffcUL
/* MTXDIRTY : bits du mot +0x08 du bloc de changements (relevés R4/R5,
   docs/re/bloc-changements-r4.md) — fenêtre et plage de profondeur 0x1,
   projection 0x8, modèle-vue 0x10, matrices (et cibles) de texture
   0x00ff0000, sans répartition par unité supposée. */
#define MD_VIEWPORT  0x00000001UL
#define MD_PROJ      0x00000008UL
#define MD_MODELVIEW 0x00000010UL
#define MD_TEXMAT    0x00ff0000UL
static void gl_note(const char *fmt, ...);
static void crash_hook_install(void);
static void crash_hook_check(void);
static void crash_hook_remove(void);
static int crash_retired;               /* reste du 29/09 : plugin en déchargement */
/* 24/09/2026 — garde de lecture des tableaux de l'application. Les copies
   clientes des VBO d'idTech4 (cache de sommets, memory plugin d'Apple) sont
   paginées : la plage [vmin, vmax] d'un glDrawElements peut déborder sur une
   page non mappée (DOOM 3 : SIGSEGV à page+0x34 dans le chemin flottant de
   l'empaqueteur, 2 à 4 min de jeu). Le crochet SIGSEGV/SIGBUS revient ici par
   siglongjmp quand pack_jmp_on est posé, et le lot est refusé (GLEngine le
   dessine lui-même), comme le fait un vrai pilote qui copie de la mémoire
   utilisateur sous garde de faute. */
/* Relecture du 29/09 (finding 1) : le tampon de saut vit sur la PILE de la
   fonction qui arme (geom_draw_client), pack_jb le désigne. Un tampon global
   était réécrit par le sigsetjmp d'un autre fil pendant que le nôtre, garde
   armée, attendait une moitié verrou relâché (voir guards_park). */
static sigjmp_buf *volatile pack_jb;
static volatile int pack_jmp_on;
/* Même garde pour les LECTURES DE NIVEAUX de texture (empreinte, copie vers
   l'arène) : DOOM 3 crée _currentRender par glTexImage2D(NULL) et GLEngine
   n'engage pas les pages du niveau — lire ses texels faute (SIGSEGV page
   alignée dans tex_lv0_sig). Tampon SÉPARÉ : tex_lv0_sig est appelée depuis
   la région gardée par pack_jmp. */
static sigjmp_buf sig_jmp;
static volatile int sig_jmp_on;
/* Troisième garde : les procédures de rendu à TABLEAU DE POINTEURS que
   GLEngine appelle après SON T&L (RenderPolygonPtr, LinesPtr, PointsPtr).
   Prey (24/09, chargement du Roadhouse) : SIGSEGV dans a_polygon_ptr, un
   des n pointeurs ne menait nulle part. Sur faute : verrou rendu, primitive
   jetée. Tampon à part. Depuis P2 (relecture du 24/09), armée verrou tenu
   autour des seules lectures de l'application (voir PROC_GUARD_ARM). */
static sigjmp_buf *volatile proc_jb;   /* finding 1 (29/09) : tampon sur la pile, voir pack_jb */
static volatile int proc_jmp_on;
static volatile unsigned long proc_fault_n;
/* P3 (relecture du 24/09) : le crochet est global au processus ; chaque garde
   note le fil qui l'arme, et seul ce fil-là y revient par siglongjmp. */
static volatile pthread_t pack_thr, sig_thr, proc_thr;
/* Lot 1 du verdict unique (24/09) : pthread_self() est, sur Darwin 8 PPC, un
   appel système rapide (`sc`) — cher sous QEMU (26 échantillons sur 818 dans
   sample-nat.txt). Les gardes P3 le relisaient à chaque armement (un par
   dessin, un par empreinte de niveau). self_thr() le garde en mémoire avec
   l'adresse de pile où il a été lu : deux lectures du même fil se font à
   quelques Kio de profondeur l'une de l'autre, et les piles de deux fils sont
   des régions disjointes (pile principale de 8 Mio en 0xbf800000-0xc0000000,
   piles secondaires de 512 Kio ailleurs, pages de garde entre elles) — une
   adresse de pile à moins de THR_WIN de la précédente est donc le même fil.
   Hors fenêtre (autre fil, autre profondeur) : pthread_self() et on retient.
   VERROU TENU (toutes les gardes s'arment sous G.mu) ; le gestionnaire de
   signal, lui, relit toujours pthread_self(). */
/* Lot 2 du verdict unique : époque des textures et des objets qu'elles
   désignent. Incrémentée par tout ce qui peut changer ce que texture_ok ou
   geom_ok répondraient sans que GLEngine appelle gldUpdateDispatch : texture
   créée, détruite, modifiée (niveaux ou paramètres), salie, téléversée,
   évincée, remplie par COPY_TEX, état hôte perdu. Elle entre dans la clé du
   verdict (vd_key_of) ; verrou tenu. */
static unsigned long vd_epoch;
#define VD_BUMP() (vd_epoch++)
static unsigned long tex_del_epoch;     /* mémoire des unités : pomppc_texture_deleted */
#define THR_WIN 0x8000UL
static pthread_t thr_last;
static unsigned long thr_sp;            /* 0 : rien de retenu */
HOT pthread_t self_thr(void)
{
    unsigned long sp = (unsigned long)&sp;
    if (thr_sp && sp <= thr_sp + THR_WIN && sp + THR_WIN >= thr_sp)
        return thr_last;
    thr_last = pthread_self();
    thr_sp = sp;
    return thr_last;
}
static volatile unsigned long sig_fault_n;
/* Quatrième garde (02/10/2026) : les copies différées de run_posts écrivent
   dans le tampon de l'APPLICATION (drawable logiciel). UT2004, en quittant :
   NSOpenGLContext clearDrawable → gldAttachDrawable → sync_to_sw_locked →
   run_posts, tampon déjà rendu → faute, verrou tenu ; le gestionnaire du jeu
   appelait exit(), dont le nettoyage SDL revenait dans gldAttachDrawable →
   pomppc_lazy_flush → G.mu : gel. Sur faute, les copies restantes sont
   jetées (leur destination n'existe plus). Tampon sur la pile, vérifiée EN
   PREMIER par le crochet : c'est toujours la plus intérieure. */
static sigjmp_buf *volatile post_jb;
static volatile int post_jmp_on;
static volatile pthread_t post_thr;
static volatile unsigned long post_fault_n, post_fault_addr;
static int upload_blank;                /* COPY_TEX : niveaux noirs, sans lire l'invité */
static volatile unsigned long pack_fault_addr, pack_fault_n;
/* état du dernier empaquetage de tableaux, pour le crochet de plantage (24/09) */
static volatile unsigned long dbg_vtx_i, dbg_vtx_n, dbg_vmin, dbg_words, dbg_fmt;
static const void *volatile dbg_plan;
static const unsigned char *volatile dbg_vao;
/* 20/10/2026 — CAUSE DES VIDAGES : chaque flush() et chaque wait_half() direct
   est compté par numéro de ligne de l'appelant (VD_*, ligne VIDAGE de la note). */
static void flush_at(int line);
static void wait_half_at(int i, int line);
#define flush()       flush_at(__LINE__)
#define wait_half(i)  wait_half_at((i), __LINE__)
static void drain_all(void);
static long submit_probe(void);       /* reste du 29/09 : sonde de SURF_CREATE */
static unsigned long nomem_poll(void); /* 3e passe : ligne de base à l'ouverture */
static unsigned long tex_resident_bytes(void);              /* R5 : pagination */
static void tex_budget_learn(unsigned long held, const char *why);
static void buf_raw_invalidate_from(unsigned long from);

/* ───────────────────── dispositions relevées (Tiger 10.4.6) ─────────────────────
 * Contexte du GLDriver (argument r3 de toutes les procédures) : */
#define CTX_GLSTATE      0x0c     /* état GL de GLEngine */
/* État de glPixelStorei : il vit dans le contexte de GLEngine (gctx = GS −
 * 0x360, gctx_of()), PAS dans le contexte du GLDriver (p->ctx, argument r3 des
 * procédures). Jusqu'au 07/10 le plugin lisait ces offsets sur p->ctx : ~10 Kio
 * au-delà d'un bloc de 0x800 octets (malloc_size), dans le tas — 0 la plupart du
 * temps, 4 par hasard le 22/09, et des valeurs folles dans la session bureau
 * (pixels + 0x5d410000 → plantage de try_draw_pixels). Relevé le 07/10 sur
 * 10.4.11 (scène gltest pixsonde, un réglage par étape, mot qui bouge dans
 * gctx+0x3180..0x3240, plugin et rendu d'Apple identiques) : les offsets
 * UNPACK du 20/09 étaient justes, seule la base était fausse. GLEngine est le
 * même fichier en 10.4.6 et 10.4.11 (docs/re/pixelstore.md). */
#define GC_PACK_ROW_LENGTH     0x31b0   /* u32, défaut 0 */
#define GC_PACK_IMAGE_HEIGHT   0x31b4
#define GC_PACK_SKIP_ROWS      0x31b8
#define GC_PACK_SKIP_PIXELS    0x31bc
#define GC_PACK_SKIP_IMAGES    0x31c0
#define GC_PACK_ALIGNMENT      0x31c4   /* u32, défaut 4 */
#define GC_PACK_SWAP_BYTES     0x31c8   /* u8 */
#define GC_PACK_LSB_FIRST      0x31c9   /* u8 */
#define GC_UNPACK_ROW_LENGTH   0x31cc
#define GC_UNPACK_IMAGE_HEIGHT 0x31d0
#define GC_UNPACK_SKIP_ROWS    0x31d4
#define GC_UNPACK_SKIP_PIXELS  0x31d8
#define GC_UNPACK_SKIP_IMAGES  0x31dc
#define GC_UNPACK_ALIGNMENT    0x31e0
#define GC_UNPACK_SWAP_BYTES   0x31e4   /* u8 */
#define GC_UNPACK_LSB_FIRST    0x31e5   /* u8 */
#define CTX_DEPTH_SCALE  0x14     /* float : valeur de profondeur 1.0 */
#define CTX_WIDTH        0x1c     /* drawable */
#define CTX_HEIGHT       0x20
#define CTX_ROWPIX       0x48     /* pixels par ligne des tampons (pas) */
#define CTX_DEPTHBUF     0x88     /* tampon de profondeur (u32 par pixel) ou 0 */
#define CTX_DRAWSLOT     0x94     /* → mot contenant l'adresse du tampon de dessin */
#define CTX_COLOR_BITS   0xc0     /* 32 : xRGB */
#define CTX_DEPTH_BITS   0xcc     /* 32 : mots de 32 bits */
#define CTX_STENCIL_BITS 0xd0     /* 0 ou 8 : le stencil occupe alors les 8 bits BAS de
                                     chaque mot du tampon de profondeur (24 bits hauts) */
#define CTX_TEXUNITS     0x10     /* table des textures liées : unité·0x14 + cible·4 */
#define CTX_TEXTURING    0x6f4    /* octet : texturage effectif (textures complètes) */
/* Objet texture du GLDriver (créé par gldCreateTexture) : */
#define DT_PARAMS        0x000    /* → paramètres de GLEngine */
#define DT_LEVEL0        0x078    /* niveaux : 0x74 octets chacun, 11 niveaux */
#define DT_LEVEL_SIZE    0x74
#define DT_LEVELS        11
#define DT_BASE_FORMAT   0x578    /* GL_RGB, GL_RGBA, GL_LUMINANCE… */
#define LV_W 0x00                 /* s16 */
#define LV_H 0x02
#define LV_BORDER 0x04
#define LV_ROWPIX 0x06            /* s16 : pixels par ligne des données (alignement) */
#define LV_FORMAT 0x08            /* u16 */
#define LV_TYPE 0x0a              /* u16 */
#define LV_DATA 0x10              /* données dans le format de l'application */
/* Paramètres de GLEngine (DT_PARAMS) : c'est l'objet texture de GLEngine
   lui-même (docs/re/textures-3d.md). */
#define TP_TARGET 0x01            /* u8 : cible, par emplacement de CTX_TEXUNITS
                                     (1 3D, 3 2D, 4 1D) */
#define TP_WRAP_S 0x10
#define TP_WRAP_T 0x12
#define TP_WRAP_R 0x14            /* relevé le 19/09/2026 (sonde t3dprobe) */
#define TP_MIN    0x16
#define TP_MAG    0x18
#define TP_BORDER 0x1c            /* 4 × f32 : GL_TEXTURE_BORDER_COLOR (sonde
                                     wrapprobe, docs/re/bordure-et-compression.md) */
/* Niveaux et LOD (OpenGL 1.2), relevés le 19/09/2026 (sonde t3dprobe, T3D_LOD) */
#define TP_MIN_LOD    0x30        /* f32, initial −1000 */
#define TP_MAX_LOD    0x34        /* f32, initial 1000 */
#define TP_LOD_BIAS   0x38        /* f32 : relayé avec G.tex14, qui annonce
                                     GL_MAX_TEXTURE_LOD_BIAS (cfg+0xb0) ; sinon le
                                     maximum reste 0 et le biais est sans effet */
#define TP_BASE_LEVEL 0x3c        /* u16, initial 0 */
#define TP_MAX_LEVEL  0x3e        /* u16, initial 1000 */
/* Profondeur et ombre (OpenGL 1.4), sonde v14probe (docs/re/opengl-1.4.md) */
#define TP_COMPARE_FUNC 0x40      /* u16, initial GL_LEQUAL */
#define TP_COMPARE_MODE 0x42      /* u16, initial GL_NONE ; 0x884E COMPARE_R_TO_TEXTURE */
#define TP_DEPTH_MODE   0x48      /* u16, initial GL_LUMINANCE */
/* Tableau des niveaux de l'objet texture de GLEngine (pas 0x18). La structure
   de niveau du GLDriver (LV_*) est remplie par le rendu d'Apple, qui ne connaît
   pas la 3D : la PROFONDEUR et la hauteur de tranche ne sont qu'ici. */
#define TP_LEVEL0        0xa4
#define TP_LEVEL_SIZE    0x18
#define PL_W     0x00             /* u16 : largeur */
#define PL_H     0x02             /* u16 : hauteur */
#define PL_D     0x04             /* u16 : profondeur */
#define PL_ROWPIX 0x08            /* u16 : pixels par ligne des données */
#define PL_IMGH  0x0a             /* u16 : lignes par tranche des données */
#define PL_FORMAT 0x0c            /* u16 */
#define PL_TYPE  0x0e             /* u16 */
#define PL_DATA  0x10             /* u32 */
/* Cartes de cube : la face f a SON tableau de niveaux, au pas de 15 entrées
   (relevé le 19/09/2026, sonde cubeprobe) ; le GLDriver, lui, ne voit que la
   face 0 dans ses propres niveaux (LV_*). */
#define TP_FACE_SIZE     0x168
/* État GL de GLEngine : */
#define GS_ALPHA_REF     0x2d60   /* float */
#define GS_ALPHA_FUNC    0x2d64   /* u16 */
#define GS_ALPHA_TEST    0x2d66
#define GS_BLEND_SRC_RGB 0x2d68   /* u16 ×4 */
#define GS_BLEND_DST_RGB 0x2d6a
#define GS_BLEND_SRC_A   0x2d6c
#define GS_BLEND_DST_A   0x2d6e
#define GS_BLEND_EQ_RGB  0x2d80   /* u16 ×2 */
#define GS_BLEND_EQ_A    0x2d82
#define GS_BLEND         0x2d84
#define GS_CLEAR_DEPTH   0x2d88   /* double */
#define GS_CLEAR_COLOR   0x2da0   /* float ×4 */
#define GS_DEPTH_FUNC    0x2dc4   /* u16 */
#define GS_DEPTH_TEST    0x2dc8
#define GS_FOG_COLOR     0x2de0   /* float ×4 */
#define GS_FOG_MODE      0x2e04   /* u16 */
#define GS_FOG           0x2e0a
#define GS_FOG_HINT      0x2e14   /* u16 : GL_NICEST = brouillard par fragment chez Apple */
#define GS_LINE_WIDTH    0x2e20   /* float */
#define GS_LINE_STIPPLE  0x2e2c
#define GS_LINE_SMOOTH   0x2e2d
#define GS_POINT_SIZE    0x30bc   /* float */
#define GS_POINT_SMOOTH  0x30dc
#define GS_POLY_FACTOR   0x3168   /* float */
#define GS_POLY_UNITS    0x316c   /* float */
#define GS_POLY_OFS_PT   0x317b
#define GS_POLY_OFS_LINE 0x317c
#define GS_LOGIC_OP      0x2e33
/* [C] glPixelZoom, relevé le 05/12 dans GLEngine de Tiger 10.4.11 (scène gltest
 * zoomsonde, un zoom par étape, diff des vidages GLTRACE_STATE sous le rendu
 * d'Apple ; docs/re/pixelzoom.md) : deux flottants juste avant le bloc de
 * glPixelStorei (GS+0x2e50), défaut 1.0. GLEngine tient aussi un octet de
 * drapeaux en GS+0x30b6 (0x40 : facteur x ≠ 1, 0x80 : facteur y ≠ 1), que le
 * plugin ne lit pas : les flottants suffisent. */
#define GS_PIXEL_ZOOM_X  0x2e48   /* float : xfactor */
#define GS_PIXEL_ZOOM_Y  0x2e4c   /* float : yfactor */
/* ─── v8 : relevé le 18/09/2026 par la sonde « v8probe » de guest/gltest
 * (un réglage GL par glClear, diff des vidages par tools/re/diffstate.py ;
 * docs/re/etat-v8.md). Tous ces offsets ont été confirmés par un second
 * réglage de valeur différente, et recoupés par glGet dans la même scène. ─── */
#define GS_BLEND_COLOR   0x2d70   /* float ×4 : R, G, B, A (glBlendColor) */
#define GS_LOGIC_OP_MODE 0x2e30   /* u16 : GL_CLEAR 0x1500 … GL_SET 0x150F */
#define GS_LINE_STIP_FACT 0x2e26  /* u16 : facteur 1..256 */
#define GS_LINE_STIP_PAT 0x2e28   /* u16 : motif */
#define GS_POLY_STIP_MASK 0x30e8  /* 128 octets, DANS L'ORDRE de glPolygonStipple :
                                     octet 0 = première ligne du masque = bas de
                                     l'image, MSB à gauche. Le PowerPC étant
                                     gros-boutiste, une lecture de 32 bits donne
                                     déjà le mot que SET_POLYGON_STIPPLE attend :
                                     ni retournement, ni échange d'octets. */
#define GS_COLOR_MASK    0x2e40   /* octets R G B A */
#define GS_DEPTH_MASK    0x2e44
#define GS_POLY_MODE     0x3170   /* u16 avant, u16 arrière */
#define GS_POLY_STIPPLE  0x3178
#define GS_POLY_SMOOTH   0x3179
#define GS_POLY_OFFSET   0x317d
#define GS_SCISSOR_RECT  0x3180   /* i32 x, y, w, h (origine en bas à gauche) */
#define GS_SCISSOR       0x3190
#define GS_SHADE_MODEL   0x3194   /* u32 : 0x1d00 plat, 0x1d01 lisse */
#define GS_STENCIL       0x31c0   /* bit 0 : test de stencil (docs/re/stencil.md) */
#define GS_STENCIL_VMASK 0x3198   /* u32 : masque de valeur */
#define GS_STENCIL_REF   0x319c   /* u32 */
#define GS_STENCIL_FUNC  0x31a0   /* u16 (face avant ; arrière à +0x18) */
#define GS_STENCIL_FAIL  0x31a2   /* u16 ×3 : fail, zfail, zpass */
#define GS_STENCIL_ZFAIL 0x31a4
#define GS_STENCIL_ZPASS 0x31a6
#define GS_STENCIL_WMASK 0x2e38   /* u32 : masque d'écriture */
#define GS_STENCIL_CLEAR 0x2db4   /* u32 : valeur d'effacement */
#define GS_TEXUNIT0      0x31c4   /* unité i : +i·0x7c */
#define GS_TEXUNIT_SIZE  0x7c
#define TU_ENV_COLOR     0x00     /* float ×4 */
#define TU_ENABLE        0x10     /* bits : 1 cube, 2 3D, 4 rectangle, 8 2D, 0x10 1D */
#define TU_ENV_MODE      0x14     /* u16 */
/* GL_COMBINE (relevé par la sonde « combprobe » de guest/gltest) : */
#define TU_COMBINE_RGB   0x18     /* u16 */
#define TU_COMBINE_A     0x1a
#define TU_SRC0_RGB      0x1c     /* u16 ×3 */
#define TU_SRC0_A        0x22     /* u16 ×3 */
#define TU_OP0_RGB       0x28     /* u16 ×3 */
#define TU_OP0_A         0x2e     /* u16 ×3 */
#define TU_RGB_SCALE     0x34     /* float */
#define TU_ALPHA_SCALE   0x38     /* float */
#define TU_LOD_BIAS      0x3c     /* float : GL_TEXTURE_LOD_BIAS de l'unité (glTexEnv
                                     GL_TEXTURE_FILTER_CONTROL), sonde v14probe */
#define GL_MAX_TEXUNITS  8
/* v21 / ARB16 : unités d'IMAGE, 16 dans GLEngine
   (_gleInitTextureState, table des textures liées de 16 × 5 cibles) ; les 8
   premières seules ont coordonnées et environnement. */
#define IMG_UNITS        QGPU_MAX_IMAGE_UNITS
/* Sommet GLEngine (0x100 octets) : */
#define V_X 0x00
#define V_Y 0x04
#define V_Z 0x08
#define V_EYE   0x20              /* x y z w en coordonnées ŒIL (sonde ptprobe) */
#define V_COLOR 0x30              /* r g b a */
#define V_FOG   0x4c              /* facteur de brouillard f (1 = pas de brouillard) */
#define V_SEC   0x50              /* r g b : spéculaire SÉPARÉE (GL_SEPARATE_SPECULAR_COLOR),
                                     relevé le 19/09/2026 (docs/re/textures-3d.md §5) */
#define V_TEX0  0x80              /* s t r q de l'unité 0, déjà divisés par w */
#define V_TEX(u) (V_TEX0 + 0x10 * (u))   /* unités 0 à 7 */

/* ─── État de transformation et d'éclairage de GLEngine (docs/re/etat-tcl.md §10,
 * relevé par sondes le 18/09/2026). Offsets relatifs au bloc d'état GL (GS).
 * Les offsets NÉGATIFS désignent la zone qui précède le bloc (gctx + x). ─── */
#define GS_MAT_PROJ       0x1920   /* float[16], ordre colonne */
#define GS_MAT_MODELVIEW  0x1960
#define GS_MAT_TEXTURE(u) (0x1c60 + (u) * 0x40)
#define GS_VIEWPORT       0x1840   /* i32 ×4 : x, y, largeur, hauteur (origine en bas) */
#define GS_DEPTH_NEAR_F   0x1850   /* float ×3 : proche, lointain, lointain−proche */
#define GS_NORMALIZE      0x24ad   /* u8 */
#define GS_RESCALE_NORMAL 0x24ae   /* u8 */
#define GS_SCENE_AMBIENT  0x24b0   /* float ×4 : GL_LIGHT_MODEL_AMBIENT */
#define GS_LIGHT(i)       (0x24c0 + (i) * 0x80)
#define LT_AMBIENT        0x00     /* float ×4 */
#define LT_DIFFUSE        0x10
#define LT_SPECULAR       0x20
#define LT_POSITION       0x30     /* float ×4, coordonnées ŒIL : ne pas retransformer */
#define LT_SPOT_DIR       0x40     /* float ×3, coordonnées ŒIL */
#define LT_SPOT_COS       0x4c     /* float : COSINUS du seuil ; < 0 = pas un spot */
#define LT_ATT_CONST      0x50
#define LT_ATT_LINEAR     0x54
#define LT_ATT_QUAD       0x58
#define LT_SPOT_EXP       0x5c
#define GS_MATERIAL_FRONT 0x28c0   /* objets de 0x240 octets, DANS le bloc */
#define GS_MATERIAL_BACK  0x2b00
#define MT_AMBIENT        0x00     /* float ×4 */
#define MT_DIFFUSE        0x10
#define MT_SPECULAR       0x20
#define MT_EMISSION       0x30
#define MT_SHININESS      0x40     /* float */
#define GS_LIGHT_MASK     0x2d40   /* u32 : bit i = GL_LIGHT0+i allumée */
#define GS_COLORMAT_FACE  0x2d44   /* u16 */
#define GS_COLORMAT_MODE  0x2d46   /* u16 */
#define GS_COLOR_CONTROL  0x2d48   /* u16 : 0x81f9 SINGLE / 0x81fa SEPARATE_SPECULAR */
#define GS_COLOR_SUM      0x2e0b   /* u8 : glEnable(GL_COLOR_SUM) (sonde v14probe ;
                                      GS+0x4c8a en porte une copie) */
#define GS_LIGHTING       0x2d4a   /* u8 */
#define GS_COLOR_MATERIAL 0x2d4b   /* u8 */
#define GS_TWO_SIDE       0x2d4c   /* u8 */
#define GS_LOCAL_VIEWER   0x2d4d   /* u8 */
#define GS_FOG_DENSITY    0x2df0   /* float */
#define GS_FOG_START      0x2df4
#define GS_FOG_END        0x2df8
#define GS_FOG_COORD_SRC  0x2e06   /* u16 : 0x8451 FOG_COORDINATE / 0x8452 FRAGMENT_DEPTH */
#define GS_POINT_ATT      0x30cc   /* float ×3 : constante, linéaire, quadratique */
#define GS_POINT_SIZE_MIN 0x30c0   /* float, initial 0   (sonde v14probe) */
#define GS_POINT_SIZE_MAX 0x30c4   /* float, initial 1 (!), cf. point_max */
#define GS_POINT_FADE     0x30c8   /* float, initial 1 */
#define GS_FRONT_FACE     0x3174   /* u16 : GL_CW 0x900 / GL_CCW 0x901 */
#define GS_CULL_MODE      0x3176   /* u16 : 0x404 / 0x405 / 0x408 */
#define GS_CULL_FACE      0x317a   /* u8 */
#define GS_TEXGEN(u)      (0x3988 + (u) * 0x94)
#define TG_COORD(c)       ((c) * 0x24)
#define TG_MODE           0x00     /* u16 : énumération GL telle quelle */
#define TG_EYE_PLANE      0x04     /* float ×4, coordonnées ŒIL */
#define TG_OBJ_PLANE      0x14     /* float ×4, brut */
#define TG_ENABLE         0x90     /* u8 ×4 : S, T, R, Q */
#define GS_CLIP_MASK      0x3e28   /* u32 : bit i = GL_CLIP_PLANE0+i */
#define GS_CLIP_PLANE(i)  (0x3e2c + (i) * 0x10)     /* float ×4, coordonnées ŒIL */
/* Valeurs courantes : elles sont AVANT le bloc (gctx = GS − 0x360). */
#define GS_CUR_TEXCOORD(u) (-0x240 + (u) * 0x10)    /* float ×4 */
#define GS_CUR_COLOR      (-0x0c0)                  /* float ×4 */
#define GS_CUR_NORMAL     (-0x0b0)                  /* float ×3 */
#define GS_CUR_SECCOLOR   (-0x0a0)                  /* float ×3 */
#define GS_CUR_FOGCOORD   (-0x094)                  /* float */
/* Objet « tableau de sommets » courant (V), docs/re/tableaux-de-sommets.md §2. */
#define GS_VAO            0x4700
#define VA_SLOT(V, a)     ((unsigned char *)(V) + 0x30 + (a) * 0x18)
#define VA_EN_HI          0x330   /* mot haut du masque 64 bits, bit 16+a */
#define VA_EN_LO          0x334
#define VA_VBO(V, a)      (0x360 + 4 * (a))         /* objet tampon de l'attribut */
#define GC_VA_PTRS        0x48f8  /* gctx : 32 pointeurs résolus */

#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_DEPTH_BUFFER_BIT 0x0100
#define GL_STENCIL_BUFFER_BIT 0x0400
#define GL_FLAT             0x1d00
#define GL_FILL             0x1b02

#define U16(p, o) (*(unsigned short *)((unsigned char *)(p) + (o)))
#define S16(p, o) (*(short *)((unsigned char *)(p) + (o)))
#define I32(p, o) (*(long *)((unsigned char *)(p) + (o)))
#define F64(p, o) (*(double *)((unsigned char *)(p) + (o)))

/* ───────────────────────────── disposition de la tranche ─────────────────────────────
 *
 * La tranche du client (16 Mio sur une fenêtre de 64) est coupée en DEUX
 * MOITIÉS identiques, alternées à chaque soumission. C'est ce que le contrat
 * mémoire de la v9 exige : tant que FENCE n'a pas dépassé une soumission,
 * l'hôte peut lire à tout moment son flux de commandes, ses sommets, ses
 * indices et les texels qu'elle désigne, et écrire dans ses zones de
 * relecture. Écrire l'image n+1 dans la même moitié pendant que l'hôte dessine
 * la n, ce serait des triangles qui clignotent — pas un plantage, ce qui est
 * bien pire à diagnostiquer.
 *
 * DEUX, et pas trois : à 5,3 Mio la troisième moitié ne laisserait plus la
 * place à DEUX transferts plein écran dans l'arène (1024×768×4 = 3 Mio chacun,
 * couleur + profondeur), et chaque manque de place coûte un vidage de plus. Et
 * deux suffisent à ce qu'on cherche : une soumission en vol pendant qu'on
 * prépare la suivante.
 *
 * Les offsets ci-dessous sont RELATIFS à la moitié courante. G.hb en donne le
 * début dans la tranche, G.win/G.base/G.cmd les adresses correspondantes ;
 * SEULE l'arène est adressée en absolu (G.q.win + off), parce que ses copies
 * différées survivent au changement de moitié. */
#define HALVES      2
#define QE_CMD_BYTES 4096               /* 29/10 : fin de tranche réservée (QE, P2) */
/* 20/10/2026 — POMPPC_GL_ZONES=2 : flux de 512 Kio au lieu de 256 (DOOM 3 en
   écrit ~410 Kio par image) ; tout ce qui suit glisse d'autant, tailles des
   sommets et des indices inchangées, l'arène perd 256 Kio. La disposition est
   fixée UNE fois à l'ouverture (G.zl_cmd_bytes), avant toute soumission. */
#define CMD_BYTES_DEF   0x40000
#define CMD_BYTES_BIG   0x80000
#define CMD_WORDS_MAX   (CMD_BYTES_BIG / 4)
#define CMD_WORDS   (G.zl_cmd_bytes / 4)    /* flux : 256 Kio (512 sous ZONES=2) */
#define VTX_OFF     (G.zl_cmd_bytes)        /* sommets : jusqu'à 1,5 Mio */
#define VTX_END     (G.zl_cmd_bytes + 0x1C0000)
/* Les indices de la FUSION (v7 indexée) vivent en HAUT de la zone des sommets :
   ils naissent et meurent avec elle (même vidage, même remise à zéro), et le
   cœur les veut dans la fenêtre partagée comme les sommets. 256 Kio = 131 072
   indices u16, soit largement plus que les ~24 000 d'une image de Marble Blast. */
#define IDX_SIZE    0x40000
#define IDX_OFF     (VTX_END - IDX_SIZE)
#define VTX_LIMIT   IDX_OFF             /* les sommets s'arrêtent là */
#define ARENA_OFF   VTX_END             /* transferts : le reste de la moitié */
#define MAX_POST    16
/* Place de flux que arena_alloc garantit en plus de l'arène : de quoi écrire la
   commande qui désignera l'arène SANS que reserve() vide le flux entre les
   deux. Sinon la commande partirait dans une autre soumission — et, depuis la
   v9, dans une autre MOITIÉ — que la mémoire qu'elle désigne. */
#define ARENA_CMD_ROOM 64

enum { SYNCED = 0, HOST_NEWER = 1, SW_NEWER = 2 };

/* Dernière clé d'état remplie par le plugin, plus un (clés v7 de géométrie). */
#define PLUGIN_SK_END_GEOM (QGPU_SK_FOG_END + 1)
/* Idem pour les clés v8 (mélange constant, opération logique, modes de polygone,
 * pointillés) : elles sont CONTIGUËS et commencent juste après les clés v7. */
#define PLUGIN_SK_END_V8   (QGPU_SK_POLYGON_STIPPLE + 1)

/* Genres de séries de sommets : opcode et taille des sommets. */
enum { RK_TRI = 0, RK_TRI_TEX = 1, RK_TRI_TEX2 = 2, RK_LINES = 3, RK_POINTS = 4,
       RK_TRI_TEX3 = 5, RK_TRI_TEX4 = 6,
       /* v11 : triangles avec couleur secondaire, 0 à 4 unités */
       RK_TRI_SEC0 = 7, RK_COUNT = 12 };
#define RK_IS_SEC(k)  ((k) >= RK_TRI_SEC0)
/* unités de texture portées par le sommet, par genre */
static const int rk_units[RK_COUNT] = { 0, 1, 2, 0, 0, 3, 4, 0, 1, 2, 3, 4 };
static const unsigned long rk_words[RK_COUNT] = {
    QGPU_VERTEX_WORDS, QGPU_VERTEX_TEX_WORDS, QGPU_VERTEX_TEX2_WORDS,
    QGPU_VERTEX_WORDS, QGPU_VERTEX_WORDS,
    QGPU_VERTEX_TEXN_WORDS(3), QGPU_VERTEX_TEXN_WORDS(4),
    QGPU_VERTEX_SEC_WORDS(0), QGPU_VERTEX_SEC_WORDS(1), QGPU_VERTEX_SEC_WORDS(2),
    QGPU_VERTEX_SEC_WORDS(3), QGPU_VERTEX_SEC_WORDS(4),
};

/* ─────────── v16 : programmes ARB de sommets et de fragments ───────────
 * Relevé GLEngine 10.4.6 (docs/re/programmes-arb.md) : un « pipeline program »
 * par objet ARB (gldCreatePipelineProgram, descripteur = ppobj+0x4c8, cible u16
 * à +0) ; le TEXTE n'est jamais poussé vers le pilote, il est dans l'objet
 * (ppobj+0x14, longueur +0x18), les paramètres locaux à *(ppobj+0x4e0) (16 o
 * par paramètre, 256 sommets / 128 fragments) ; gldModifyPipelineProgram dit
 * seulement « texte remplacé » (masque 1) ou « locaux modifiés » (2). Les
 * program.env sont du CONTEXTE : *(gctx+0x4668) (sommets) et *(gctx+0x4670)
 * (fragments). Activation : u8 gctx+0x4664 / +0x466c (GC_VP_ENABLE /
 * GC_FP_ENABLE, glEnable des programmes ARB) ; gctx+0x5434 / +0x5438
 * (_updateShaderState) sont les étages GLSL (GC_GLSL_VS_ON / GC_GLSL_FS_ON,
 * v21) ; objet courant de chaque cible : gctx+0x5420 / +0x5424.
 * Nos poignées sont les nôtres (PPROG_HANDLE) ; celle d'Apple est gardée pour
 * lui transmettre les appels, puisque le rendu d'Apple reste le repli. */
#define PPROG_MAX      256
#define PPROG_HANDLE   0x50500000UL
typedef struct PProg {
    void          *ctx;                 /* contexte pilote (0 : entrée libre) */
    unsigned char *obj;                 /* ppobj = descripteur − 0x4c8 */
    unsigned long  apple;               /* poignée rendue par le rendu d'Apple */
    unsigned long  target;              /* 0x8620 / 0x8804 / 0 (objet par défaut) */
    long           id;                  /* identifiant qgpu dans le contexte, −1 */
    const char    *text_sent;           /* texte compilé par l'hôte : pointeur, */
    unsigned long  len_sent;            /*   longueur et somme de contrôle */
    unsigned long  sum_sent;
    int            text_dirty;          /* masque 1 vu depuis text_sent */
    int            local_dirty;         /* masque 2 vu depuis le dernier envoi */
    int            refused;             /* l'hôte a refusé le texte : hors domaine */
    unsigned long  env_n, local_n;      /* 1 + plus grand indice lu par le texte */
    const char    *parsed_text;         /* texte dont env_n / local_n / fp_unit */
    unsigned long  parsed_len;          /*   ont été tirés (prog_parse) */
    unsigned char  fp_unit[IMG_UNITS];  /* fragments : masque TU_ENABLE de la
                                                cible échantillonnée par unité */
    int            fp_units_bad;        /* fragments : unité hors capacité ou cible inconnue */
    unsigned long  fp_coord_n;          /* préfixe de coordonnées fragment.texcoord nécessaire */
    unsigned long  vp_need;             /* sommets : entrées vertex.* lues par le texte
                                           (VPN_*) ; 0 = pas encore relu */
    unsigned long  vp_attr;             /* sommets : bit k = le texte lit vertex.attrib[k]
                                           EN TOUTES LETTRES (07/10, mode immédiat :
                                           geom_format porte alors QGPU_VF_GEN(k)) */
    unsigned long  ugen;                /* v21 : gldModifyPipelineProgram(masque 2) vus —
                                           un glUniform touche l'étage GLSL */
    int            orphan;              /* ctx détruit, poignée encore détenue par
                                           GLEngine (groupe de partage) : seule la
                                           traduction vers `apple` reste valide */
} PProg;
static PProg pprog[PPROG_MAX];

/* v21 : programmes GLSL, cf. glsl_state (plus bas). */
/* Un programme GLSL de GLEngine vu par un contexte. */
#define GPROG_MAX 512
typedef struct GProg {
    void          *ctx;                 /* contexte pilote (0 : entrée libre) */
    unsigned char *obj;                 /* objet programme de GLEngine (gctx+0x5430) */
    PProg         *rec_v, *rec_f;       /* ses deux étages (pp_create), ou 0 */
    long           id;                  /* identifiant qgpu, -1 */
    unsigned long  sig;                 /* empreinte de la définition envoyée */
    int            sent;                /* définition (et liaison) sur l'hôte */
    int            refused;             /* l'hôte a refusé : hors domaine */
    unsigned long  nslots;              /* emplacements de la table au moment de l'envoi */
    unsigned long *mirror;              /* valeurs envoyées (nslots × 4 mots) */
    unsigned char *kind;                /* par emplacement : 0 non déclaré, 1 flottant,
                                           2 entier, 3 sampler */
    int            mirror_valid;
    unsigned long  ugen_v, ugen_f;      /* générations des étages au dernier envoi */
    unsigned long  units_lo, units_hi;  /* mots d'unités d'image déjà décodés */
    int            units_valid;         /*   … au moins une fois */
    unsigned long  need_sig;            /* empreinte pour laquelle vrec.vp_need est à jour */
    PProg          vrec, frec;          /* vues « programme de sommets / fragments » que
                                           lisent geom_format, unit_mask… (hors pprog[]) */
} GProg;
static GProg gprog[GPROG_MAX];

/* Mots du bloc de changements que GLEngine passe à gldUpdateDispatch (3e
   argument) : +0x00 masque principal, +0x04 et +0x10 unités de texture
   (lus par le GLDriver d'Apple et par glrSetFunctions) ; +0x08, +0x0c
   cumulés aussi, par prudence. */
#define LAZY_WORDS 5
#define LAZY_DEFAULT 1          /* sans POMPPC_GL_LAZYAPPLE */
#define WL_DEFAULT   1          /* lot 3 : sans POMPPC_GL_WHITELIST */
#define TEXMEMO_DEFAULT 1       /* mémoire des unités et des textures : sans POMPPC_GL_TEXMEMO */
#define STSKIP_DEFAULT  1       /* lot 4 : sans POMPPC_GL_STSKIP */
#define WLUNIF_DEFAULT  1       /* 30/09 : sans POMPPC_GL_WLUNIF (glUniform neutre) */

typedef struct PTex {                   /* texture du GLDriver suivie par le plugin */
    struct PTex   *next;
    struct PTex   *hnext;               /* chaînage de la table de hachage */
    void          *drvtex;
    long           qtex;                /* identifiant hôte, -1 si aucun */
    int            dirty;               /* niveaux à (re)téléverser */
    int            host_only;           /* P15 : le contenu hôte est le SEUL à jour
                                           (CopyTexSubImage fait sur l'hôte, jamais
                                           redescendu dans l'invité) — l'évincer le
                                           perdrait, et le rechargement depuis
                                           l'invité remettrait l'ancien contenu */
    unsigned long  lv0_sig;             /* empreinte du niveau 0 déjà téléversé */
    unsigned long  ok_frame;            /* 24/09 : texture_uploadable a dit oui (propre,
                                           téléversée) à l'image ok_frame−1 : DOOM 3 lie la
                                           même texture des dizaines de fois par image, et
                                           l'empreinte relisait des texels à chaque fois */
    unsigned long  up_frame;            /* idem pour upload_texture (paramètres comparés) */
    unsigned long  up_psig;             /* empreinte du bloc de paramètres de GLEngine à
                                           up_frame : un glTexParameter dans l'image
                                           (gldModifyTexture 0x80, qui ne salit pas les
                                           niveaux) doit repartir — gltest tex3d, tex14,
                                           gl15, texlod changent filtre, LOD, biais ou
                                           comparaison entre deux dessins d'une image */
    unsigned long  prm[14];             /* paramètres envoyés : min, mag, wrap s, wrap t,
                                           wrap r (3D), puis (v10) min et max LOD en
                                           bits IEEE, niveau de base, niveau max,
                                           couleur de bordure 0xAARRGGBB, puis
                                           (G.tex14) biais de LOD, mode, fonction
                                           de comparaison, mode de profondeur */
    int            prm_valid;
    uint64_t       last_use;            /* resident texture LRU, under G.mu */
    unsigned long  cp_frame;            /* lot 1 : `cp` vaut pour l'image cp_frame−1 */
    unsigned int   cp;                  /*   CP_COMPLETE | CP_BASE (tex_cp) */
    unsigned long  hook_gen;            /* mémoire par texture (TEXMEMO) : avance à chaque
                                           crochet qui touche l'objet (niveaux, paramètres,
                                           sous-images, vidage de l'état hôte) */
    unsigned long  ok_gen;              /*   hook_gen quand ok_frame a été posé */
    /* v20 — texture de SURFACE (aglSurfaceTexture, docs/re/cmr-rendu-vers-texture.md) :
       son image est le tampon avant du drawable d'un autre contexte, rendu par
       l'hôte ; elle n'a aucun niveau côté invité. */
    int            surf;                /* 1 : texture de surface (vu par tex_cp) */
    int            remote;              /* 29/10 (QE, P2) : dans le WindowServer, surface
                                           d'un AUTRE processus — l'unité lie la texture
                                           d'export du jeu (remote_qtex), pas qtex */
    long           remote_qtex;
    unsigned long  surf_sid;            /*   surface CGS du drawable source */
    unsigned long  surf_gen;            /*   swap_gen de la source à la dernière copie */
    int            surf_copied;         /*   au moins un SURF_TEX émis depuis la création */
    int            dump_rb;             /* vidage autonome : image hôte à relire (TEX_READBACK) */
    unsigned long  nomem_until;         /* reste du 29/09 : l'hôte a refusé sa mémoire
                                           (QGPU_ST_NO_MEM) — rendue par Apple jusqu'à
                                           cette image, puis nouvel essai */
    int            copy_dst;            /* R5 (14/10) : destination de COPY_TEX depuis
                                           sa dernière définition par l'invité — ses
                                           niveaux invité ne disent rien (souvent pas
                                           même alloués : _currentRender de DOOM 3) ;
                                           perdue sur l'hôte, elle repart NOIRE au lieu
                                           d'être relue (faute, CrashReporter) */
    unsigned long  host_bytes;          /* R5 (14/10) : octets que l'hôte tient pour
                                           elle (niveaux en 32 bits, comme le cœur
                                           les compte), estimés au téléversement ;
                                           valent tant que qtex >= 0 (tex_paging) */
    /* 3e passe (bug hunt du 29/09) — PERTE CIBLÉE. up_seq : numéro de la
       dernière soumission qui a porté l'image de la texture (TEX_IMAGE3,
       blanc, COPY_TEX, SURF_TEX) ; invalidate_mirrors_from ne remet à zéro
       que les textures dont l'image a pu être perdue. lost_gen avance à
       chaque remise à zéro (invalidation, NO_MEM) : un téléversement coupé
       par un vidage qui l'a déclarée perdue ne la redit pas propre. */
    unsigned long  up_seq;
    unsigned long  lost_gen;
    const void    *surf_src;            /* v20 : PCtx source de la dernière SURF_TEX */
    unsigned long  surf_note;           /* diagnostic de taille déjà dit (upload_surftex) */
} PTex;

typedef struct TexUnit {
    PTex          *t;                   /* 0 : unité inactive */
    unsigned long  env_mode, env_color;
    unsigned long  combine, combine_src; /* GL_COMBINE empaqueté (v5) */
} TexUnit;

typedef struct TexInfo {                /* textures à appliquer pour le dessin en cours */
    TexUnit        u[IMG_UNITS];        /* v21 : 8..15 sous fragments GLSL */
} TexInfo;

#define VKEY_WORDS 34                   /* lot 2 : mots de la clé du verdict */
/* 22/10 (WINSEED) : ce que la vérification de fenêtre lit de la PCtx et de D. */
typedef struct {
    long          cid, wid, sid;
    unsigned long sw, sh;               /* taille du drawable */
    unsigned long dw, dh;               /* taille de l'écran (D.w, D.h) */
} WinReq;
#define WS_INV 4                        /* WINSEED : fenêtres invisibles suivies */

typedef struct PCtx {
    struct PCtx   *next;
    void          *ctx;                 /* contexte du GLDriver d'Apple */
    void         **procs;               /* table de procédures de GLEngine */
    void          *real[PROC_COUNT];    /* procédures d'Apple pour ce contexte */
    void          *mine[PROC_COUNT];    /* ce que le plugin a installé (0 : rien) */
    /* 03/10 (POMPPC_GL_DISPONE) : la table telle que le dernier crochetage
       complet l'a laissée — hook_locked est sans effet sur elle (point fixe) */
    void          *hook_snap[PROC_COUNT];
    void         **hook_snap_procs;     /* table photographiée ; 0 : aucune */
    long           qctx;                /* identifiant qgpu, -1 si aucun */
    long           surf;                /* surface qgpu, -1 si aucune */
    unsigned long  sw, sh;              /* taille de la surface */
    int            color, depth;        /* fraîcheur */
    int            broken;              /* plus jamais d'accélération */
    unsigned long  nomem_until;         /* reste du 29/09 : surface refusée par le
                                           plafond mémoire de l'hôte — pas de nouvel
                                           essai avant cette image */
    unsigned long  st[QGPU_SK_COUNT];   /* état envoyé au device */
    int            st_valid;
    /* lot 4 (26/09) : compute_state sauté quand aucun dispatch n'a porté, depuis
       le dernier calcul, un bit d'état qu'il lit (st_dirty, relevé R5) et que
       rien d'autre de ce qu'il lit n'a bougé (surface, stencil, chemin) */
    int            st_known, st_dirty, st_raw, st_stencil;
    unsigned long  st_sw, st_sh, st_sbits;
    /* A4 (bloc d'état) : les clés NON chaudes de p->st ne sont plus tenues —
       c'est le device qui les tire de STATE_BLOCK et les compare à son état.
       Seules les clés des unités et des programmes restent exactes. */
    int            st_host;
    /* STPATCH : dernier bloc froid observé. Toute perte/écriture froide hors
       send_state invalide le snapshot ; la génération protège reserve(), qui
       peut rendre G.mu et laisser un autre fil changer cette référence. */
    uint32_t       stp_snap[POMPPC_STPATCH_WORDS];
    unsigned long  stp_gen;
    int            stp_valid;
    /* A4 : verdict des unités de la dernière série de clés chaudes. Même
       contenu (mêmes PTex, environnement, combinaison), même époque des
       textures (vd_epoch : un qtex ne bouge pas sans elle) et p->st valide :
       les clés des unités sont déjà celles du device. */
    TexInfo        hot_ti;
    unsigned long  hot_epoch;
    int            hot_valid;
    unsigned char *draw_seen;           /* tampon de dessin connu */
    unsigned long  direct_at;           /* n° de la dernière image présentée directement */
    /* mémoire des unités (TEXMEMO) : dernier objet de GLEngine vu à chaque
       unité et son PTex, valables tant qu'aucun PTex n'a été libéré */
    void          *us_dt[IMG_UNITS];
    struct PTex   *us_t[IMG_UNITS];
    unsigned long  us_del;
    unsigned long pb_sid;             /* SID, jamais un pointeur CGLPBuffer */
    io_connect_t pb_owner;             /* port emprunté ; propriétaire CGL */
    unsigned char *fullscreen_buf;      /* owned software back buffer for CGL fullscreen */
    unsigned long  fullscreen_w, fullscreen_h;
    /* 29/10 (Quartz Extreme) : zone de la surface d'écran du WindowServer. Le
       compositeur dessine chaque zone sale dans un viewport (0, 0, l, h) ; la
       forme de la surface (IOAccelSetSurfaceShape, relue au nub) la place à
       l'écran. ws_ox/ws_oy : origine en repère GL (bas à gauche). */
    int            ws_rgn, ws_kept;
    /* 29/10 (QE, P2) : fenêtre liée en surface accélérée (glcBindSurface) ;
       chaque échange copie la surface hôte dans la texture d'export qe_tex,
       publiée au kext sous qe_sid pour le WindowServer */
    unsigned long  qe_cid, qe_wid, qe_sid, qe_pw, qe_ph, qe_psurf;
    long           qe_tex;
    int            qe_tex_ok, qe_pub;
    long           ws_ox, ws_oy;
    unsigned long  ws_bx, ws_by, ws_bw, ws_bh;
    int            stencil;             /* la surface hôte a un stencil ; sa fraîcheur est
                                           celle de la profondeur (même mot côté invité) */
    int            sten_used;           /* le contexte s'est VRAIMENT servi du stencil */
    /* ── chemin brut (v7) : la géométrie part non transformée sur l'hôte ── */
    unsigned char *cfg;                 /* bloc de configuration de gldCreateContext */
    unsigned long  desc[16];            /* descripteur de sortie de sommet (cfg+0x11c),
                                           en-tête + 24 entrées u16 (v16 : + génériques) ;
                                           durée de vie = celle du contexte */
    unsigned long  geom_fmt;            /* masque QGPU_VF_* publié */
    unsigned long  geom_words;          /* pas d'un sommet, en mots */
    int            desc_dirty;          /* republié : demander le bit 1 du dispatch */
    int            desc_pos_code;       /* v16 : code de la position publié (0 ou 16) */
    int            geom_on;             /* dernier verdict du domaine */
    int            geom_lost;           /* une primitive a été perdue : plus jamais de brut */
    /* ── v16 : programmes ARB ── */
    int            vp_on, fp_on;        /* GLEngine dit le programme actif (prog_state) */
    PProg         *vp_rec, *fp_rec;     /* l'objet courant, s'il est connu */
    PProg         *cur_vp, *cur_fp;     /* ce que l'hôte a lié (PROG_BIND) */
    /* ── v21 : programmes GLSL ── */
    int            glsl_on;             /* un objet programme GLSL est courant (gctx+0x5430) */
    int            img_n;               /* unités relevées : 16 sous GLSL/ARB16, 8 sinon */
    struct GProg  *glsl_rec;            /* le programme GLSL courant, s'il est suivi */
    struct GProg  *glsl_cur;            /* ce que l'hôte a lié (PROG_BIND GLSL) */
    struct GProg  *glsl_last;           /* dernière recherche objet → GProg */
    unsigned char *glsl_last_obj;
    int            glsl_hooked;         /* glShaderSourceARB interposé (préprocesseur) */
    unsigned char  prog_used[QGPU_MAX_PROG];   /* identifiants qgpu pris */
    unsigned long  c_env[2][QGPU_MAX_PROG_PARAMS][4];  /* miroir des program.env */
    unsigned long  c_gs;                /* QGPU_SK_GEN_SIZES posé sur le device */
    int            c_gs_valid;          /*   … et connu (0 : à renvoyer) */
    unsigned long  c_env_n[2];          /* entrées 0..n-1 du miroir à jour ; au-delà,
                                           jamais envoyées (Prey, 23/09 : un « valide »
                                           global posé par un programme à 5 env laissait
                                           les env 10..16 du suivant hors du vidage) */
    int            array_mix;           /* glBegin vu alors que cfg+0x11c était nul :
                                           le descripteur est remis, plus de canal forcé */
    /* État géométrique déjà posé sur le device. On garde une copie des OCTETS
       SOURCES du bloc GLEngine, pas des arguments envoyés : comparer la source
       coûte un memcmp, fabriquer les arguments pour les comparer coûtait 7 % du
       temps de Marble Blast (relevé `sample`, put_f en tête des feuilles). */
    int            g_sent;
    unsigned long  c_mtx[QGPU_MTX_COUNT][16];        /* 64 o par matrice */
    unsigned long  c_vp[4];                          /* viewport i32 ×4 */
    unsigned long  c_dr[2];                          /* proche, lointain */
    unsigned long  c_lmask;
    unsigned long  c_light[QGPU_MAX_LIGHTS][24];     /* 0x60 o utiles par lumière */
    unsigned long  c_mat[2][17];                     /* 0x44 o par face */
    unsigned long  c_lm[4];
    unsigned long  c_tg[QGPU_MAX_UNITS][37];         /* 0x94 o : modes, plans, actifs */
    unsigned char  c_tg_on[QGPU_MAX_UNITS];          /* du texgen est-il posé sur le device ? */
    unsigned long  c_clip[25];                       /* masque + 6 plans, contigus */
    unsigned long  c_cur[4][4];                      /* couleur, normale, secondaire, brouillard */
    unsigned long  c_curtex[QGPU_MAX_UNITS][4];      /* v21 : coordonnées courantes (GLSL) */
    /* v18 : valeurs courantes posées par DRAW_NATIVE pour un attribut du
       format sans tableau (ce que l'empaqueteur aurait recopié : couleur
       morte → blanche, etc.) ; bit QGPU_CUR_* = nat_cur est ce que l'hôte a */
    unsigned long  nat_cur_ok;
    unsigned long  nat_cur[QGPU_CUR_COUNT][4];
    /* ── v8 ── */
    unsigned long  c_pstip[32];         /* motif de pointillé posé sur le device */
    int            c_pstip_valid;
    long           q_open;              /* requête d'occlusion ouverte, -1 si aucune */
    unsigned long  q_extra;             /* fragments dessinés par le LOGICIEL pendant
                                           la requête : comptés en trop, jamais en
                                           moins (voir q_end) */
    /* ── F2 : BeginPrimitiveBuffer ouvert, PAR CONTEXTE ──
       La case était globale et à une seule place : le geom_begin d'un contexte
       B (autre fil) effaçait le `pend` de A, le geom_end de A effaçait celui de
       B, et la zone de sommets réservée n'était jamais rendue. G.npend compte
       ceux qui sont ouverts — c'est lui qui interdit à flush() de changer de
       moitié et à submit_cur() de soumettre en asynchrone. */
    int            pend_open;
    unsigned long  pend_half;           /* moitié où GLEngine écrit en ce moment */
    unsigned long  pend_off, pend_words, pend_fmt, pend_slots;
    int            pend_drop;
    int            pend_flat;           /* ombrage plat : change l'ordre des indices */
    int            pend_wire;           /* mode de polygone ≠ GL_FILL : pas de fusion
                                           en triangles, elle perdrait le contour */
    /* ── F7 : présentation directe, décidée PAR CONTEXTE ──
       `D` est un singleton (l'écran) mais le rectangle et le verdict, eux,
       appartiennent au contexte : partagés, l'image de B partait dans le
       rectangle de A. */
    int            d_ok;                /* 0 non, 1 plein écran, 2 en fenêtre */
    long           d_x, d_y;            /* rectangle de CE contexte à l'écran */
    unsigned long  d_checked_at;        /* image de la dernière réévaluation */
    /* ── v20 : rendu vers texture ── */
    unsigned long  swap_gen;            /* échanges vus (textures de surface) */
    int            hid;                 /* drawable = fenêtre absente de l'écran */
    unsigned long  hid_wid;             /*   fenêtre évaluée */
    unsigned long  hid_checked_at;      /*   image de l'évaluation (0 : jamais) */
    /* ── 22/10, WINSEED : graines du WindowServer à la dernière vérification
       complète de la fenêtre (winseed_ok) et de « fenêtre cachée » ── */
    int            ws_valid, ws_chk_next, ws_vok, hs_vok;
    unsigned long  ws_chk;              /* d_checked_at posé par cette vérification */
    unsigned long  ws_geo, ws_vis;
    WinReq         ws_q;
    long           ws_ninv, ws_inv[WS_INV];
    int            hs_valid;
    unsigned long  hs_geo, hs_vis;
    /* ── transmission paresseuse au GLDriver d'Apple (POMPPC_GL_LAZYAPPLE,
       docs/re/dispatch-paresseux.md) : masques de changement de GLEngine
       cumulés depuis le dernier gldUpdateDispatch transmis ── */
    unsigned long  lazy_m[LAZY_WORDS];
    int            lazy_pending;
    long           lazy_ret;            /* dernier retour d'Apple (4) */
    /* ── lot 0 du verdict unique (POMPPC_GL_COUNT=1) : compter, rien changer.
       cnt_disp : un dispatch est passé depuis le dernier dessin de ce
       contexte ; cnt_after : le dessin en cours est le premier après un
       dispatch ; cnt_v_* : le verdict que le dernier dispatch a laissé (ok,
       format, signature des unités de texture), comparé à celui que le
       dessin recalcule. ── */
    int            cnt_disp;
    int            cnt_after;
    int            cnt_v_valid;
    int            cnt_v_ok;
    unsigned long  cnt_v_fmt;
    unsigned long  cnt_v_frame;         /* G.n_frames au dispatch */
    unsigned long  cnt_v_ti[QGPU_MAX_UNITS][5];
    /* ── lot 2 du verdict unique (POMPPC_GL_VERDICT, défaut 1) : le verdict
       du dernier dispatch (geom_ok + texture_ok + geom_format + tailles des
       génériques) et la clé de ce qu'il a lu ; le dessin le reprend si la
       clé est la même (vd_take). ── */
    int            vd_valid;
    int            vd_fresh;            /* un dispatch a rangé le verdict depuis le
                                           dernier dessin de ce contexte */
    int            vd_ok;
    TexInfo        vd_ti;
    unsigned long  vd_fmt, vd_gs;
    /* 21/10 (docs/d3-plugin-x86.md §10) */
    unsigned long  md_bits;             /* MTXDIRTY : bits +0x08 (fenêtre, projection,
                                           modèle-vue) reçus depuis la dernière comparaison */
    unsigned long  md_tex;              /* MTXDIRTY : unités dont la matrice de texture
                                           est à comparer (bit u) */
    int            vd_norm;             /* 22/10 (BEGINVD) : unités coupées de vd_ti
                                           remises à zéro (bv_norm) */
    unsigned long  md_light;            /* 22/10 (LIGHTDIRTY) : lumières (bit i) dont un
                                           glLight a été signalé depuis leur dernière
                                           comparaison */
    unsigned long  pm_gen[2];           /* PROGMEMO : génération de la table, objet de
                                           GLEngine et réponse de pprog_find, par étage */
    const unsigned char *pm_obj[2];
    struct PProg  *pm_rec[2];
    unsigned long  vd_key[VKEY_WORDS];
    unsigned long  vd_units[40];        /* lot 3, sous COUNT : table des unités
                                           (8 × 5 cibles) au rangement */
} PCtx;

/* v16 : définies avec la synchronisation des programmes, plus bas ; texture_ok
   et unit_mask (avant) en dépendent. */
static void prog_state(PCtx *p);
static int prog_domain_ok(PCtx *p);
static int prog_sync(PCtx *p);
/* v21 / ARB16 : unités relevées pour le verdict (16 sous ces fragments, 8 sinon ;
   0 = prog_state pas encore passé), et première unité refusée : le device
   n'en tient que G.units au pipeline fixe, 16 sous GLSL ou ARB16. */
#define SCAN_N(p)   ((p)->img_n ? (p)->img_n : GL_MAX_TEXUNITS)
#define UNIT_LIM(p) (SCAN_N(p) > GL_MAX_TEXUNITS ? SCAN_N(p) : \
                     (us_fp(p) ? G.units : G.fixed_units))
static const struct PProg *us_fp(PCtx *p);      /* programme de fragments en vigueur */
HOT unsigned char *gctx_of(PCtx *p);          /* sonde v16 dans close_raw */

static void cube_probe(PCtx *p, const TexInfo *ti, const char *where);
static void draw_probe(PCtx *p, const TexInfo *ti);
static void dump_one(const char *path);
static int dump_trigger(void);                  /* plus bas (vidage) */
static void vd_frame(void);                     /* lot 2, plus bas */
static void vd_check_at(PCtx *p, const char *where, int disp, int ok, const TexInfo *ti,
                        unsigned long fmt, unsigned long gs, int bumped);
static int bd_in(void);                         /* lot 3, relevé R4 */

typedef struct Post {                   /* copie à faire APRÈS la barrière */
    int            depth;               /* 0 couleur, 1 profondeur, 2 stencil */
    int            packed;              /* profondeur 24 bits + stencil 8 bits dans le mot */
    unsigned long  off;                 /* dans l'arène, ABSOLU dans la tranche */
    unsigned char *dst;
    unsigned long  w, h, rowbytes;
    unsigned long  pixbytes;            /* 4 (xRGB/float32) ou 2 (1555/UNORM16) */
    float          scale;
    const void    *ctx;                 /* 4e passe : PCtx relu (comparé, jamais lu) */
} Post;

/* Une moitié de la tranche, et la soumission qui l'occupe (v9). */
typedef struct Half {
    unsigned long  fence;               /* barrière de la soumission en vol */
    int            busy;                /* elle n'est pas encore terminée */
    int            waiting;             /* F9 : un fil attend CETTE barrière, G.mu
                                           relâché — personne d'autre ne doit la
                                           réattendre ni la réécrire */
    Post           post[MAX_POST];      /* relectures à recopier après la barrière */
    int            npost;
    unsigned long  seq;                 /* 3e passe : G.sub_seq de la soumission en vol */
} Half;

typedef struct PBuf PBuf;

/* v18 — réserves de miroirs BRUTS (DRAW_NATIVE). Un client n'a que
   QGPU_CLIENT_BUF_IDS (64) identifiants de tampon hôte, et idTech4 crée un VBO
   par bloc de son cache de sommets (des centaines) : chaque VBO reçoit donc
   une TRANCHE d'un grand tampon hôte (16 Mio), allouée au premier besoin
   (first-fit, fusion des voisins à la libération). */
#define RAWPOOL_MAX     8                       /* 128 Mio hôte au plus */
#define RAWPOOL_BYTES   QGPU_MAX_BUF_SIZE
#define RAW_ALIGN       256UL
#define RAW_CHUNK       0x100000UL              /* BUF_SUBDATA d'au plus 1 Mio */
#define BUF_HASH        1024                    /* vbo+0x30 → PBuf */
#define RD_MAX          16                      /* plages sales suivies par VBO */
typedef struct RawExt {
    struct RawExt  *next;
    unsigned long   off, len;
} RawExt;

static struct {
    pthread_mutex_t mu;
    int             state;              /* 0 inconnu, 1 actif, -1 désactivé */
    QgpuClient      q;
    /* ── moitiés de la tranche (v9) ── */
    Half            h[HALVES];
    int             cur;                /* moitié en cours d'écriture */
    int             nhalf;              /* 2 en asynchrone, 1 sinon */
    unsigned long   half;               /* taille d'une moitié */
    unsigned long   hb;                 /* début de la moitié courante dans la tranche */
    unsigned char  *win;                /* = q.win + hb */
    unsigned long   base;               /* = q.base + hb (offsets écrits DANS le flux) */
    int             async;              /* doorbell asynchrone actif MAINTENANT */
    int             async_avail;        /* … et disponible tout court */
    unsigned long   async_retry_at;     /* image où le reprendre (voir check_errors) */
    const char     *async_why;          /* pourquoi il ne l'est pas */
    unsigned long   errors;             /* QGPU_REG_ERRORS vu à la dernière soumission */
    int             err_valid;
    /* 07/10/2026 : QGPU_REG_CLIENT_ERRORS de NOTRE tranche, relu quand le
       global bouge (voir errors_foreign) ; cerr_ok = le device le tient. */
    unsigned long   cerr;
    int             cerr_ok;
    /* Reste du 29/09 — PLAFOND DE MÉMOIRE HÔTE (QGPU_ST_NO_MEM, non fatal).
       nomem_reg : dernier QGPU_REG_NOMEM lu ; nomem_until : pression mémoire,
       aucun NOUVEL objet hôte (texture, tampon, surface) avant cette image. */
    unsigned long   nomem_reg;
    int             nomem_valid;
    /* 3e passe : numéro de la soumission EN COURS DE CONSTRUCTION (1, 2…) ;
       submit_cur et submit_probe le font avancer. probe_op : opcode de la
       commande refusée par la dernière sonde (0 : aucune). n_posts_lost :
       relectures jetées (sync_to_sw_locked réessaie). */
    unsigned long   sub_seq;
    /* 4e passe : plus ancienne soumission que la dernière lecture PROPRE
       d'ERRORS ne couvre pas (en vol à ce moment-là). Les sondes et les
       soumissions synchrones consomment des numéros entre deux doorbells
       asynchrones : « seq − 2 » ne suffisait pas. */
    unsigned long   err_floor;
    unsigned long   probe_op;
    unsigned long   n_posts_lost;
    unsigned long   nomem_until;
    unsigned long   n_nomem;
    /* R5 (14/10) — PAGINATION DES TEXTURES sous le plafond (POMPPC_GL_TEXPAGE,
       défaut 1). tex_budget : octets de textures que l'hôte a montré pouvoir
       tenir, appris au premier refus (0 = rien appris, pas de limite) ;
       avant chaque téléversement, les textures les moins récemment servies
       sont évincées pour rester dessous — comme un pilote qui pagine sa VRAM.
       Un objet refusé n'est plus rendu à Apple : sous programme ARB, le rendu
       logiciel de GLEngine sortait par exit() (gleBuildInterpolateFunc). */
    int             texpage;
    unsigned long   tex_budget;
    unsigned long   held, held_frame;   /* tex_resident_bytes, recompté une fois par
                                           image (held_frame = image + 1), tenu à
                                           jour entre deux par nos évictions et nos
                                           téléversements */
    unsigned long   n_page_evict, page_evict_kb, n_page_learn, n_page_retry;
    unsigned long  *cmd;                /* = win */
    unsigned long   ncmd;
    unsigned long   vtx;                /* octets utilisés depuis VTX_OFF */
    unsigned long   arena;              /* octets utilisés depuis ARENA_OFF */
    PCtx           *bound;              /* contexte lié dans le flux en cours */
    PCtx           *run_ctx;            /* série de triangles ouverte */
    unsigned long   run_start, run_count;
    int             run_kind;           /* genre de la série : RK_* */
    /* série DRAW_RAW ouverte (chemin brut) : la commande n'est écrite qu'à sa
       fermeture, pour fusionner les EndPrimitiveBuffer contigus */
    PCtx           *raw_ctx;
    unsigned long   raw_start, raw_count, raw_fmt, raw_words;
    unsigned long   raw_mode;
    unsigned long   raw_vend;           /* octet APRÈS le dernier sommet de la série */
    unsigned long   raw_idx;            /* offset des indices dans la fenêtre, 0 = aucun */
    unsigned long   raw_nidx;           /* indices déjà écrits pour cette série */
    unsigned long   raw_lots;           /* lots recollés dans cette série */
    unsigned long   idx;                /* octets d'indices pris depuis IDX_OFF */
    /* 20/10/2026 — POMPPC_GL_ZONES (docs/d3-plugin-x86.md §9) : 1 = les indices
       clients d'un DRAW_NATIVE qui ne tiennent plus dans la zone des indices
       vont dans l'arène au lieu de vider le flux ; 2 = en plus, flux de 512 Kio.
       zl_cmd_bytes : taille du flux, donc début des sommets (disposition). */
    int             zones;
    int             zones_force;        /* POMPPC_GL_ZONES_FORCE=1 (épreuve) : TOUS
                                           les indices clients natifs dans l'arène */
    unsigned long   zl_cmd_bytes;
    unsigned long   n_idxspill, idxspill_bytes;
    /* F2 : tampons rendus par BeginPrimitiveBuffer et pas encore refermés. Le
       DÉTAIL est dans la PCtx (pend_*) ; ici on ne garde que le COMPTE, parce
       que c'est la seule chose dont le flux ait besoin : tant qu'il n'est pas
       nul, flush() ne change pas de moitié et submit_cur() soumet en
       synchrone — GLEngine écrit en ce moment dans la moitié courante, à une
       adresse qu'on lui a déjà donnée. */
    int             npend;
    /* F9 : une (ou plusieurs) attente de barrière est en cours, G.mu relâché.
       Tant que ce n'est pas nul, RIEN ne doit toucher au flux, aux sommets, aux
       indices ni à l'arène : stream_ready() endort les écrivains. */
    int             halt;
    int             wait_miss;          /* F8 : dépassements de barrière CONSÉCUTIFS */
    /* L1 (docs/architecture.md, M3) : l'hôte n'a pas atteint une barrière en
       WAIT_GIVEUP délais consécutifs. La moitié en vol reste EN QUARANTAINE
       (jamais réécrite : un job accepté peut encore lire BAR0), le flux est
       détourné vers `dead_buf` et plus rien ne part vers l'hôte. */
    int             dead;
    unsigned char  *dead_buf;
    unsigned long   ctx_used, surf_used;
    unsigned long   tex_used[(QGPU_CLIENT_TEX_IDS + 31) / 32];
    /* Finding 10 (relecture du 29/09) : textures détruites quand aucun
       contexte hôte ne vivait — TEX_DESTROY impossible (une soumission sans
       CTX_BIND rend QGPU_ST_NO_CTX). L'objet hôte existe encore, le bit de
       tex_used reste pris ; alloc_tex_id les détruit au premier besoin. */
    unsigned long   tex_zombie[(QGPU_CLIENT_TEX_IDS + 31) / 32];
    PCtx           *list;
    PTex           *textures;
    uint64_t        tex_clock;
    uint64_t        tex_clock_frame;    /* R5 : tex_clock au début de l'image (evict_lru) */
    unsigned long   n_texevictions;
    /* statistiques */
    unsigned long   n_tris, n_clears, n_submits, n_uploads, n_readbacks, n_fallback;
    unsigned long   n_textris, n_texuploads, n_lines, n_points;
    unsigned long   n_frames, n_direct, n_tex_incomplete;
    unsigned long   n_rawverts, n_rawdraws, n_geomcmds, n_geomdrop, n_rawmerged;
    /* I9 (relecture du 24/09) : niveaux illisibles envoyés noirs ; lots ou
       primitives jetés sur faute de lecture (gardes pack et proc) */
    unsigned long   n_texblack, n_dropped_fault;
    unsigned long   n_arrayverts, n_arraydraws; /* chemin tableaux, inclus dans brut */
    int             v7;                 /* device v7 ET chemin brut autorisé */
    int             v8;                 /* device v8 : pipeline fixe complet */
    int             v10;                /* device v10 : niveaux au format de
                                           l'application, convertis par l'hôte */
    int             tex3d;              /* textures 3D annoncées et tenues (v10 +
                                           QGPU_CAP_GL14) */
    int             cube;               /* cartes de cube, idem */
    int             tex13;              /* idem : CLAMP_TO_BORDER, MIRRORED_REPEAT,
                                           couleur de bordure, niveaux S3TC */
    int             tex14;              /* idem, OpenGL 1.4 : biais de LOD, textures
                                           de profondeur et ombre, GL_COLOR_SUM */
    int             combine3;           /* ATI_texture_env_combine3, v22 */
    int             xbar;               /* sources croisées de GL_COMBINE (v12 +
                                           QGPU_CAP_GL14) */
    int             scanout;            /* v13 : SURF_PRESENT dans la VRAM qfb */
    int             pixops;             /* v13 : COPY_TEX / ReadPixels / DrawPixels hôte */
    int             prog;               /* v16 : programmes ARB tenus par l'hôte
                                           (QGPU_CAP_PROGRAMS) ; POMPPC_GL_PROG=0 les coupe */
    int             glsl;               /* v21 : programmes GLSL tenus par l'hôte
                                           (QGPU_CAP_GLSL) ; POMPPC_GL_GLSL=0 les coupe */
    int             arb16;              /* QGPU_CAP_ARB16 : 16 samplers ARB, 8 coordonnées */
    int             img_units;          /* unités d'image tenues (GLSL ou ARB16 : 16) */
    int             gensizes;           /* génériques à taille déclarée sur le chemin
                                           tableaux (QGPU_CAP_GEN_SIZES) ;
                                           POMPPC_GL_GENSIZES=0 revient à 4 flottants */
    long            pixtex;             /* texture 2D jetable pour Draw/CopyPixels */
    unsigned long   pixtex_w, pixtex_h;
    unsigned long   n_present;          /* présentations hôte, sans copie G4 */
    unsigned long   n_copytex;          /* CopyTexSubImage sans relecture G4 */
    unsigned long   n_pixread;          /* ReadPixels d'un rectangle, pas du FB */
    unsigned long   n_pixdraw;          /* DrawPixels / CopyPixels / Bitmap sans repli Apple */
    unsigned long   n_pixstore_bad;     /* état glPixelStorei incohérent (pixstore_read) : 0 attendu */
    int             hostbuf;            /* v14 : DRAW_RAW_BUF, maillages hors BAR0 */
    int             v15;                /* v15 : SURF/DEPTH xfer 16 bits par l'hôte */
    int             units;              /* v17 : unités de texture que le device tient
                                           (8 ; 4 avant la v17). Au-delà : rendu d'Apple. */
    int             fixed_units;        /* QGPU_CAP_FIXED4 : celles du pipeline FIXE (4 sur
                                           un hôte NVIDIA, sinon units) ; sous programme ARB
                                           ou GLSL, units reste la borne */
    /* ── v20 : rendu vers texture (Colin McRae, 27/09) ── */
    int             rect;               /* textures rectangle (v10 + QGPU_CAP_GL14) ;
                                           POMPPC_GL_RECT=0 les renvoie à Apple */
    int             surftex;            /* SURF_TEX (v20 + QGPU_CAP_SURF_TEX) ;
                                           POMPPC_GL_SURFTEX=0 le coupe */
    int             hidden;             /* échange d'un drawable caché sans
                                           présentation ni repli ; POMPPC_GL_HIDDEN=0 */
    unsigned long   n_surftex;          /* SURF_TEX émis */
    unsigned long   n_surftex_sw;       /* source plus récente côté invité : non copiée */
    unsigned long   qe_cmdoff;          /* 29/10 : zone réservée en fin de tranche (absolue) */
    unsigned long   n_hidden_swaps;     /* échanges de drawables cachés gardés sur l'hôte */
    int             dump_rb_pending;    /* vidage autonome : textures hôte à relire */
    unsigned long   buf_used[(QGPU_CLIENT_BUF_IDS + 31) / 32];
    unsigned long   buf_base;
    PBuf           *bufs;
    unsigned long   n_vbohits, n_vbomiss;
    /* ── v18 : DRAW_NATIVE, miroirs bruts des VBO ── */
    int             native;             /* QGPU_CAP_NATIVE ; POMPPC_GL_NATIVE=0 le coupe */
    int             rawsane;            /* A4 : DRAW_RAW_SANE (QGPU_CAP_GEOM_HOST,
                                           allumé par défaut, POMPPC_GL_RAWSANE=0
                                           l'éteint) */
    unsigned long   n_rawsane;          /* séries Begin/End vérifiées par l'hôte */
    int             natshm;             /* A4 : tableaux clients en DRAW_NATIVE
                                           (QGPU_CAP_GEOM_HOST ; allumé par défaut,
                                           POMPPC_GL_NATSHM=0 l'éteint) */
    unsigned long   n_natshm_draws, n_natshm_bytes, n_natshm_fall;
    /* ── 03/10, étape 3 de DOOM 3 sur le PC (docs/d3-plugin-x86.md) ──
       Trois leviers (*_DEFAULT ; éteints à la construction, allumés depuis
       le 04/10), chacun avec ses compteurs (ligne D3X de la note, toutes les
       CNT_PERIOD images). */
    int             idxlazy;            /* POMPPC_GL_IDXLAZY : 1 = indices d'un dessin
                                           natif non balayés quand tous les miroirs
                                           lus sont propres ; 2 = de même, mais balayés
                                           quand même pour contrôle (écarts comptés) */
    int             idxvec;             /* POMPPC_GL_IDXVEC : balayage min/max des
                                           indices par AltiVec ; 2 = contrôle scalaire */
    int             dispone;            /* POMPPC_GL_DISPONE : gldUpdateDispatch en une
                                           passe (un verrou, crochetage sauté quand la
                                           table est celle du dernier crochetage) */
    int             unitvd;             /* POMPPC_GL_UNITVD : verdict du dispatch refait
                                           pour les seules unités que le bloc désigne */
    unsigned long   n_idx_scan, n_idx_scan_n;   /* dessins indexés balayés, indices */
    unsigned long   n_idx_vec;          /* … dont balayés par AltiVec */
    unsigned long   n_idx_lazy, n_idx_lazy_n;   /* natifs sans balayage, indices */
    unsigned long   n_idx_late;         /* sans balayage décidé, puis balayés (repli) */
    unsigned long   n_idx_chk, n_idx_chk_diff;  /* IDXLAZY=2 : contrôlés, l'ancienne
                                           voie aurait refusé (indice hors du VBO) */
    unsigned long   n_vec_chk, n_vec_diff;      /* IDXVEC=2 */
    unsigned long   n_hook_skip, n_hook_full;   /* DISPONE */
    unsigned long   n_uv_take, n_uv_units, n_uv_full;   /* UNITVD : repris, unités
                                           refaites, renvois au verdict complet */
    unsigned long   n_uv_chk_same, n_uv_chk_diff;       /* UNITVD + VERDICTCHECK */
    int             packbits;           /* 01/11 : POMPPC_GL_PACKBITS, octets non
                                           signés par table, bornage sur les bits
                                           (0 : va_comp et comparaisons flottantes) */
    int             uvwide;             /* 23/10 : POMPPC_GL_UVWIDE (verdict par unité
                                           élargi) ; 2 = contrôle */
    unsigned long   n_uvw_take, n_uvw_units, n_uvw_off, n_uvw_nounit;  /* UVWIDE :
                                           reprises que seul l'élargissement permet,
                                           unités refaites dans ces reprises, dont
                                           texturage éteint, dont aucune unité
                                           désignée */
    unsigned long   n_uvw_chk_same, n_uvw_chk_diff;     /* UVWIDE=2 (ou VERDICTCHECK) */
    /* 21/10 (docs/d3-plugin-x86.md §10) */
    int             dispfast;           /* POMPPC_GL_DISPFAST : bloc classé en une passe,
                                           clé du verdict par unité reprise au rangement */
    int             progmemo;           /* POMPPC_GL_PROGMEMO : pprog_find mémorisé
                                           (génération de la table des programmes) */
    int             mtxdirty;           /* POMPPC_GL_MTXDIRTY : matrices et fenêtre
                                           comparées seulement si le bloc les a
                                           signalées ; 2 = contrôle (comparées toujours,
                                           écarts comptés) */
    int             displock;           /* POMPPC_GL_DISPLOCK : gldUpdateDispatch courant
                                           sous un seul verrou */
    unsigned long   n_dl_fast;          /* DISPLOCK : dispatches pris */
    int             stunit;             /* POMPPC_GL_STUNIT : clés chaudes refaites pour
                                           les seules unités dont le verdict a bougé ;
                                           2 = contrôle */
    unsigned long   n_df_key, n_df_key_chk, n_df_key_diff;  /* DISPFAST : clés reprises */
    unsigned long   n_pm_hit, n_pm_miss;                    /* PROGMEMO */
    unsigned long   n_md_skip, n_md_cmp, n_md_chk_diff;     /* MTXDIRTY : comparaisons
                                           sautées, faites ; contrôle : changements
                                           que le bloc n'avait pas signalés */
    unsigned long   n_su_part, n_su_units, n_su_chk, n_su_chk_diff; /* STUNIT */
    int             beginvd;            /* 22/10 : POMPPC_GL_BEGINVD, verdict du glBegin
                                           repris ; 2 = contrôle */
    unsigned long   n_bv_take, n_bv_full, n_bv_chk, n_bv_diff;  /* BEGINVD : repris,
                                           refaits (clé changée ou sans verdict ok) ;
                                           contrôle : comparés, écarts */
    int             lightdirty;         /* 22/10 : POMPPC_GL_LIGHTDIRTY ; 2 = contrôle */
    unsigned long   n_ld_skip, n_ld_cmp, n_ld_chk_diff;    /* LIGHTDIRTY : séries de
                                           comparaisons des lumières sautées, faites ;
                                           contrôle : changements non signalés */
    int             tcllost;            /* 07/10 : POMPPC_GL_TCLLOST (défaut 1) */
    unsigned long   n_tcllost;          /* dispatchs « T&L perdu » honorés */
    int             native_range;       /* plage de gldFlushBuffer crue (défaut) */
    PBuf           *buf_hash[BUF_HASH]; /* recherche O(1) de buf_from_vbo */
    long            rp_qid[RAWPOOL_MAX];
    RawExt         *rp_free[RAWPOOL_MAX];   /* trié par offset */
    int             rp_n;
    unsigned long   rp_gen;             /* +1 à chaque libération : réessayer */
    unsigned long   n_native_draws, n_native_verts;
    unsigned long   n_native_bytes, n_native_subdata;   /* recopie brute */
    unsigned long   n_native_fall;      /* VBO présents mais repli sur l'empaquetage */
    unsigned long   query_base;         /* premier identifiant de requête du client */
    double          t_submit, t_copy, t_upload;   /* secondes cumulées */
    /* ── bilan du mode asynchrone ── */
    unsigned long   n_waits;            /* barrières réellement attendues */
    unsigned long   n_qfull;            /* soumissions refusées (file pleine) */
    unsigned long   n_syncfall;         /* retours en synchrone sur ERRORS */
    unsigned long   n_foreign;          /* 07/10 : mouvements d'ERRORS d'un autre client, ignorés */
    unsigned long   n_qsamples, n_qsum; /* profondeur de file échantillonnée */
    double          t_wait;             /* secondes passées à attendre une barrière */
    /* ── 30/09, levier L4 : doorbells SYNCHRONES qui restent (le vCPU est
       gelé et le BQL tenu par le device jusqu'à la fin du rendu), par
       cause ; et doorbells asynchrones, pour comparaison. Sur la période
       (note, lignes SYNC toutes les CNT_PERIOD images) et en tout. */
    unsigned long   n_sync[4], n_sync_all[4];
    double          t_sync[4], t_sync_all[4];
    unsigned long   n_async;            /* doorbells asynchrones acceptés */
    double          t_async;            /* … et leur durée (appel au kext compris) */
    /* ── transmission paresseuse au GLDriver d'Apple ── */
    int             lazy;               /* POMPPC_GL_LAZYAPPLE */
    unsigned long   n_lazy_defer;       /* gldUpdateDispatch gardés pour plus tard */
    unsigned long   n_lazy_eager;       /* transmis tout de suite (tampon de dessin) */
    unsigned long   n_lazy_sync;        /* transmis juste avant une procédure d'Apple */
    /* ── lot 0 du verdict unique (compteurs dans CNT, plus bas) ── */
    int             count;              /* POMPPC_GL_COUNT, lu une fois à l'init */
    int             verdict;            /* lot 2 : POMPPC_GL_VERDICT (défaut 1) */
    int             vcheck;             /* lot 2 : POMPPC_GL_VERDICTCHECK (défaut 0) */
    int             wl;                 /* lot 3 : POMPPC_GL_WHITELIST */
    int             texmemo;            /* POMPPC_GL_TEXMEMO : relevé des unités
                                           fait une fois par verdict (us_get) */
    int             stskip;             /* lot 4 : POMPPC_GL_STSKIP */
    int             stcheck;            /* lot 4 : POMPPC_GL_STATECHECK */
    int             stblk;              /* A4 : POMPPC_GL_STATEBLK (bloc d'état) */
    int             stblk_check;        /* A4 : vecteur de contrôle joint (STATECHECK) */
    int             stpatch;            /* 04/11 : POMPPC_GL_STPATCH, défaut 0, 2 = contrôle */
    unsigned long   n_stp_take, n_stp_keys, n_stp_full, n_stp_chk, n_stp_diff;
    unsigned long   n_stp_race, n_stp_told;
    unsigned long   n_stp_cache, n_stp_header, n_stp_other, n_stp_enum;
    int             wlunif;             /* 30/09 : POMPPC_GL_WLUNIF — le bit
                                           « glUniform » (+0x0c 0x04000000) est
                                           neutre pour la liste blanche et pour
                                           compute_state (wl_extra, st_neutral) */
    unsigned long   bd_a, bd_n;         /* R4 : POMPPC_GL_BLOCKDUMP=a[:n], images [a, a+n) */
    int             bd_on;
} G = { PTHREAD_MUTEX_INITIALIZER };

/* Appelée juste avant d'armer une garde de faute (sig_jmp, pack_jmp,
   proc_jmp). Prey (24/09, 17h49) : le premier EndFrame d'InitGame fait un
   glCopyTexSubImage2D AVANT la première image présentée ; ses gestionnaires,
   posés après l'ouverture du device, étaient devant le nôtre (le réarmement
   par image n'avait pas encore eu lieu) et la faute gardée de tex_lv0_sig
   allait chez lui : dialogue de CrashReporter. Tant qu'aucune image n'est
   passée, on relit donc les gestionnaires à chaque armement (deux sigaction :
   c'est le chargement, pas le rendu) ; ensuite, le coût est nul et
   stats_frame réarme à chaque échange. */
static void crash_hook_fresh(void)
{
    if (!G.n_frames)
        crash_hook_check();
}

/* ─────────── 22/10/2026 — levier B : alléger l'échange de chaque image ───────────
 * (docs/plugin-allegement.md §4). Variables allumées par défaut le 22/10
 * (§6), sauf PRESENTQ ; =0 éteint chacune :
 *
 *   POMPPC_GL_TEXDEFER=1  la destruction d'une texture (TEX_DESTROY) ne vide
 *       plus le flux : elle part avec la soumission suivante, dans l'ordre du
 *       flux. Le vidage qui suivait datait du mode synchrone (18749d3) ; en
 *       asynchrone il faisait une soumission de plus au milieu de l'image
 *       (Marble Blast : 0,67 par image, ligne VIDAGE L4581) et donc une
 *       attente de l'hôte au changement de moitié suivant (W4255,
 *       ~0,4 ms/image).
 *   POMPPC_GL_SWAPLITE=1  coût fixe du bilan par image : la ligne de
 *       frames.csv (POMPPC_GL_FRAMES) écrite sans fprintf (formatage à la main,
 *       même texte), la boucle des textures de surface sautée tant qu'aucune
 *       n'existe. =2 : contrôle — la ligne est aussi formatée par snprintf,
 *       comparée, et c'est celle de snprintf qui part (écarts comptés).
 *   POMPPC_GL_DISPSEED=1  les six lectures CoreGraphics de l'écran (Q6) ne
 *       sont refaites que si CGSDisplayChangedSeed ou
 *       CGSDisplayMappingChangedSeed ont bougé (voir direct_target). =2 :
 *       contrôle.
 *   POMPPC_GL_PRESENTQ=1  présentation par l'hôte (SURF_PRESENT) : l'image n
 *       est mise en file AVANT d'attendre la n−1 ; l'attente se fait au
 *       changement de moitié qui suit, sur la même barrière. L'hôte a l'image
 *       n en file quand il finit la n−1, au lieu d'attendre que le G4 se
 *       réveille, vérifie l'écran et soumette (present_direct).
 *   POMPPC_GL_WINSEED=1  la vérification de fenêtre (et « fenêtre cachée »)
 *       n'est refaite en entier que si la géométrie des fenêtres ou la région
 *       visible de la nôtre ont bougé (graines du WindowServer, winseed_ok) ;
 *       sinon, seuls l'alpha des fenêtres invisibles qui nous touchaient et le
 *       curseur sont revus. =2 : contrôle.
 *   (Un fil veilleur, SWAPWIN, qui faisait ces vérifications à la place du
 *   fil du jeu, a été essayé le 22/10 puis retiré : +8 % d'instructions par
 *   image — il devait demander plus tôt, donc plus souvent — pour un gain que
 *   WINSEED obtient sans fil. Commit 01984aa.) */
#ifndef TEXDEFER_DEFAULT
/* allumé le 22/10 après l'A/B de bench/tcg/ab/ab-* (docs/plugin-allegement.md §6) */
#define TEXDEFER_DEFAULT 1
#endif
#ifndef SWAPLITE_DEFAULT
/* allumé le 22/10 après l'A/B de bench/tcg/ab/ab-* (docs/plugin-allegement.md §6) */
#define SWAPLITE_DEFAULT 1
#endif
#ifndef DISPSEED_DEFAULT
/* allumé le 22/10 après l'A/B de bench/tcg/ab/ab-* (docs/plugin-allegement.md §6) */
#define DISPSEED_DEFAULT 1
#endif
#ifndef PRESENTQ_DEFAULT
#define PRESENTQ_DEFAULT 0
#endif
#ifndef WINSEED_DEFAULT
/* allumé le 22/10 après l'A/B de bench/tcg/ab/ab-* (docs/plugin-allegement.md §6) */
#define WINSEED_DEFAULT 1
#endif
static struct {
    int            init, texdefer, lite;
    int            any_surftex;         /* SWAPLITE : une texture de surface a existé */
    /* compteurs (ligne ECHANGE, cumulés) */
    unsigned long  n_defer;             /* TEXDEFER : vidages évités */
    unsigned long  n_fast, n_fast_diff; /* SWAPLITE : lignes formatées / écarts (=2) */
    unsigned long  n_surf_skip;
    /* DISPSEED : base, pas, profondeur et taille de l'écran gardés tant que
       les graines de CoreGraphics n'ont pas bougé */
    int            dseed, ds_valid, presentq;
    unsigned long  ds1, ds2, ds_at;
    unsigned long  n_ds_skip, n_ds_chk, n_ds_diff;
    unsigned long  n_pq;                /* PRESENTQ : présentations mises en file sans attente */
    int            wseed;               /* WINSEED */
    unsigned long  n_ws_skip, n_ws_full, n_ws_chk, n_ws_diff;
    unsigned long  n_hs_skip, n_hs_chk, n_hs_diff;
} SW;
static void sw_frame(void);
static void sw_line(int total);
static void sw_init(void);

static double now_s(void)
{
    struct timeval tv;
    gettimeofday(&tv, 0);
    return tv.tv_sec + tv.tv_usec * 1e-6;
}

/* F10 : les mesures de temps ne servent qu'au bilan. Deux gettimeofday par LOT
 * dans sync_to_host, sans même que le bilan soit demandé, coûtaient deux appels
 * système par changement d'état. Un static, comme toutes les autres sondes. */
static int stats_timing(void)
{
    static int timing = -1;
    if (timing < 0)
        timing = getenv("POMPPC_GL_STATS") != 0;
    return timing;
}

/* ── F9 : réveil des fils tenus à l'écart pendant une attente de barrière ──
 *
 * `qgpu_wait` dort jusqu'à WAIT_MS dans le kext, en THREAD_UNINT. Le faire
 * sous G.mu bloquait TOUS les fils GL du processus, et avec un kext qui ne se
 * réveille pas (K4) c'était le processus entier. wait_half relâche donc G.mu
 * autour de l'attente ; pendant cette fenêtre :
 *
 *   — G.halt tient à l'écart tout ce qui ÉCRIT dans la tranche (flux, sommets,
 *     indices, arène) : la moitié attendue est peut-être la courante
 *     (switch_half l'a déjà désignée) et celle qu'on vient de soumettre est
 *     encore en vol. C'est stream_ready() qui les endort ;
 *   — `waiting` par moitié empêche deux fils d'attendre la même barrière, et
 *     surtout empêche le second de repartir en croyant la moitié libre.
 *
 * Tout le reste — recherche de contexte, comptabilité des textures, traces,
 * destruction d'objets — passe, ce qui est exactement ce qu'on cherche.
 *
 * La variable de condition vit hors de G pour lui garder son initialiseur
 * statique (PTHREAD_MUTEX_INITIALIZER sur le premier membre).
 */
static pthread_cond_t half_cv = PTHREAD_COND_INITIALIZER;

/* À appeler, VERROU TENU, avant toute écriture dans la moitié courante.
   Au retour, plus aucune attente n'est en cours : tout ce que l'appelant a pu
   lire avant doit être RELU (G.cur, G.win, G.cmd, G.ncmd, G.vtx…). */
/* Finding 1 (relecture du 29/09) — LES GARDES pack ET proc SONT CELLES DU
 * DÉTENTEUR DE G.mu. Elles sont armées verrou tenu, mais leur région peut
 * vider le flux (tri → prim → flush → switch_half → wait_half_ex) et donc
 * RELÂCHER G.mu garde armée. Un autre fil pouvait alors armer la sienne par
 * dessus (proc_thr, tampon de saut) et la désarmer en sortant : notre faute
 * suivante n'était plus gardée, ou revenait par siglongjmp dans le cadre de
 * pile de l'autre fil. Chaque relâchement de G.mu (stream_ready,
 * wait_half_ex) met donc l'état des deux gardes de côté, les désarme, et le
 * rétablit une fois le verrou repris : la garde active est toujours celle du
 * fil qui tient le verrou. Une faute pendant l'attente elle-même n'est pas
 * une lecture de l'application : elle n'a pas à être gardée. */
typedef struct {
    int proc_on, pack_on;
    pthread_t proc_t, pack_t;
    sigjmp_buf *proc_b, *pack_b;
} GuardPark;

static void guards_park(GuardPark *g)
{
    g->proc_on = proc_jmp_on;
    g->pack_on = pack_jmp_on;
    proc_jmp_on = 0;
    pack_jmp_on = 0;
    g->proc_t = proc_thr;
    g->pack_t = pack_thr;
    g->proc_b = proc_jb;
    g->pack_b = pack_jb;
}

static void guards_resume(const GuardPark *g)
{
    proc_thr = g->proc_t;
    pack_thr = g->pack_t;
    proc_jb = g->proc_b;
    pack_jb = g->pack_b;
    proc_jmp_on = g->proc_on;           /* en dernier : état complet d'abord */
    pack_jmp_on = g->pack_on;
}

static void stream_ready(void)
{
    GuardPark gp;
    if (G.halt <= 0)
        return;
    guards_park(&gp);                   /* finding 1 : G.mu relâché ci-dessous */
    while (G.halt > 0)
        pthread_cond_wait(&half_cv, &G.mu);
    guards_resume(&gp);
}

/* F2 — referme la case `pend` du contexte p (verrou tenu). `reclaim` rend la
 * place de sommets que geom_begin avait réservée, mais SEULEMENT si personne
 * n'a alloué par-dessus : avec deux contextes sur deux fils, rendre la place
 * sans regarder écraserait les sommets du voisin. */
static void pend_close(PCtx *p, int reclaim)
{
    if (!p || !p->pend_open)
        return;
    if (reclaim &&
        G.vtx == p->pend_off + p->pend_slots * p->pend_words * 4)
        G.vtx = p->pend_off;
    p->pend_open = 0;
    p->pend_drop = 1;
    if (G.npend > 0)
        G.npend--;
}

/* Motifs de refus de l'accélération : compteurs et détail du premier cas,
 * rapportés par le bilan périodique. */
enum {
    NO_BUFFER, NO_RASTER, NO_FOG, NO_POLYMODE, NO_DEPTH, NO_BLEND, NO_ALPHA,
    NO_SURFACE, NO_TEX_UNITS, NO_TEX_TARGET, NO_TEX_ENV, NO_TEX_UNKNOWN,
    NO_TEX_BASE, NO_TEX_SIZE, NO_TEX_FORMAT, NO_TEX_ID, NO_TEX_COMBINE, NO_STENCIL,
    /* sorties du domaine propres au chemin brut (v7) */
    NO_G_RASTER, NO_G_POINT, NO_G_PROGRAM, NO_G_STRIDE, NO_G_LATE, NO_G_ARRAY,
    /* v8 : ce qui reste hors domaine une fois les fonctions v8 branchées */
    NO_Q_FALLBACK, NO_TEX_PARAM,
    /* v10 */
    NO_G_TEX3D,
    /* 23/09/2026 : source de tableau nulle (Colin McRae) ; sommet NaN retenu
       avant le repli Apple */
    NO_G_SRC, NO_APPLE_NAN, NO_G_GENERIC,
    /* v16 : programme refusé par l'hôte ; programme de fragments hors bornes */
    NO_G_PROG_HOST, NO_G_PROG_UNITS,
    /* v20 : texture de surface dont la source n'est pas rendue par l'hôte */
    NO_TEX_SURF,
    /* reste du 29/09 : plafond de mémoire de l'hôte (QGPU_ST_NO_MEM) */
    NO_TEX_NOMEM,
    NO_COUNT
};
static const char *const no_name[NO_COUNT] = {
    "buffer", "logicop/stipple/smooth", "fog", "polygonmode", "depth",
    "blend", "alphatest", "surface", "units>2", "tex-target", "texenv",
    "unknown-texture", "base-format", "tex-size", "texel-format", "tex-id",
    "combine", "stencil",
    "raw:smooth", "attenuated-point-size", "raw:program",
    "raw:no-vertex", "raw:late-state", "raw:arrays",
    "query:sw-fallback", "tex-param",
    "raw:tex-3d-or-cube",
    "raw:null-array", "apple:nan-vertex", "raw:generic-attribs",
    "prog:host-refused", "prog:units",
    "surface-texture",
    "host-memory",
};
static unsigned long no_count[NO_COUNT];
static char no_detail[NO_COUNT][64];
static unsigned long fb_count[PROC_COUNT];      /* replis par procédure */

static int no(int why, unsigned long a, unsigned long b)
{
    if (!no_count[why]++) {
        snprintf(no_detail[why], sizeof(no_detail[why]), "%lx/%lx", a, b);
        gl_note("fallback %s %lx/%lx\n", no_name[why], a, b);
    }
    return 0;
}

static const char *direct_why(void);
HOT int geom_switch(void);
static void async_rearm(void);
static unsigned long fbits(float f);
/* Requêtes d'occlusion : coupées si l'hôte ne les tient pas (le refus arrive
   par le statut d'une soumission, donc dans broken_all, bien avant la section
   qui les réalise). */
static int qry_off;

/* Optional per-swap trace. Monotonic guest clock, buffered writes, no extra
 * device query. These are application swap intervals, not GPU completion
 * times; filter by context when a process has several drawables. */
static FILE *frame_file;

/* ── 22/10, SWAPLITE : la ligne de frames.csv sans fprintf ──
   vfprintf et ses quatre %.3f (__dtoa, en grands entiers) faisaient ~1 % du
   fil de Zen à chaque image. Même texte, formaté à la main ; =2 le compare à
   snprintf. */
/* 32 bits : la division 64 bits de gcc 4.0 (__udivdi3, __umoddi3) coûtait à
   elle seule plus que ce qu'on retirait (hotblocks, 22/10) */
static char *fx_ul(char *o, unsigned long v)
{
    char t[12];
    int n = 0;
    do {
        t[n++] = (char)('0' + (int)(v % 10));
        v /= 10;
    } while (v);
    while (n)
        *o++ = t[--n];
    return o;
}

static char *fx_ptr(char *o, const void *ptr)      /* %p de Darwin : 0x%lx */
{
    static const char hx[] = "0123456789abcdef";
    unsigned long v = (unsigned long)ptr;
    char t[12];
    int n = 0;
    *o++ = '0';
    *o++ = 'x';
    do {
        t[n++] = hx[v & 15];
        v >>= 4;
    } while (v);
    while (n)
        *o++ = t[--n];
    return o;
}

/* %.3f d'un double positif, arrondi comme printf : au plus près de la valeur
   EXACTE, égalité au pair. d = ip + fr, fr exact (d − ⌊d⌋) ; p = fr × 1000
   arrondi ; e = fr × 1000 − p, exact par fmsub (l'erreur d'un produit est
   représentable) ; la partie fractionnaire exacte de fr × 1000 est r + e,
   comparée à 1/2 sans arrondi (r − 1/2 est exact : Sterbenz pour r ≥ 1/4, et
   pour p ≥ 1 r est un multiple de 2^-52). La parité de l'égalité est celle de
   q (1000 est pair). *ok = 0 hors du domaine (négatif, NaN, ≥ 2^32) :
   l'appelant reprend snprintf. */
static char *fx_fix3(char *o, double d, int *ok)
{
    double fr, p, e, r, t;
    unsigned long ip, q, f;
    if (!(d >= 0.0) || d >= 4294967295.0) {
        *ok = 0;
        return o;
    }
    ip = (unsigned long)d;              /* troncature = partie entière (d ≥ 0) */
    fr = d - (double)ip;
    p = fr * 1000.0;
    __asm__("fmsub %0,%1,%2,%3" : "=f"(e) : "f"(fr), "f"(1000.0), "f"(p));
    q = (unsigned long)(long)p;         /* 0 ≤ p ≤ 1000 */
    r = p - (double)(long)q;
    if (p >= 0.25) {
        t = r - 0.5;
        if (t > -e || (t == -e && (q & 1)))
            q++;
    }
    if (q >= 1000) {
        q -= 1000;
        ip++;
    }
    o = fx_ul(o, ip);
    f = q;
    *o++ = '.';
    *o++ = (char)('0' + (int)(f / 100));
    *o++ = (char)('0' + (int)(f / 10 % 10));
    *o++ = (char)('0' + (int)(f % 10));
    return o;
}

/* La ligne d'une image dans b (au moins 192 octets) ; rend sa longueur, 0 si
   une valeur sort du domaine de fx_fix3. */
static int fx_frame_line(char *b, void *ctx, double el)
{
    char *o = b;
    int ok = 1;
    o = fx_ul(o, G.n_frames); *o++ = ',';
    o = fx_ptr(o, ctx); *o++ = ',';
    o = fx_fix3(o, el, &ok); *o++ = ',';
    o = fx_ul(o, G.n_rawverts); *o++ = ',';
    o = fx_ul(o, G.n_rawdraws); *o++ = ',';
    o = fx_ul(o, G.n_fallback); *o++ = ',';
    o = fx_ul(o, G.n_readbacks); *o++ = ',';
    o = fx_fix3(o, G.t_submit * 1000, &ok); *o++ = ',';
    o = fx_fix3(o, G.t_wait * 1000, &ok); *o++ = ',';
    o = fx_fix3(o, G.t_copy * 1000, &ok); *o++ = '\n';
    return ok ? (int)(o - b) : 0;
}

static void trace_frame(void *ctx)
{
    static int init;
    static mach_timebase_info_data_t tb;
    static uint64_t start, flushed;
    static char buffer[65536];
    uint64_t tick;
    if (!init) {
        const char *path = getenv("POMPPC_GL_FRAMES");
        init = 1;
        if (!path || path[0] != '/') return;
        if (mach_timebase_info(&tb) != KERN_SUCCESS || !tb.denom) return;
        frame_file = fopen(path, "w");
        if (!frame_file) return;
        setvbuf(frame_file, buffer, _IOFBF, sizeof(buffer));
        start = flushed = mach_absolute_time();
        fprintf(frame_file, "frame,context,elapsed_ms,raw_vertices,raw_draws,fallbacks,readbacks,submit_ms,wait_ms,copy_ms\n");
    }
    if (!frame_file) return;
    tick = mach_absolute_time();
    if (SW.lite) {
        char b[192], ref[192];
        double el = (double)(tick - start) * tb.numer / tb.denom / 1e6;
        int n = fx_frame_line(b, ctx, el), nr;
        if (n && SW.lite == 1) {
            fwrite(b, 1, n, frame_file);
            SW.n_fast++;
        } else {
            nr = snprintf(ref, sizeof(ref), "%lu,%p,%.3f,%lu,%lu,%lu,%lu,%.3f,%.3f,%.3f\n",
                          G.n_frames, ctx, el, G.n_rawverts, G.n_rawdraws, G.n_fallback,
                          G.n_readbacks, G.t_submit * 1000, G.t_wait * 1000,
                          G.t_copy * 1000);
            if (n) {
                SW.n_fast++;
                if (n != nr || memcmp(b, ref, n) != 0) {
                    SW.n_fast_diff++;
                    if (SW.n_fast_diff <= 4)
                        gl_note("SWAPLITE contrôle : « %.*s » au lieu de « %.*s »\n",
                                n - 1, b, nr > 0 ? nr - 1 : 0, ref);
                }
            }
            if (nr > 0)
                fwrite(ref, 1, nr < (int)sizeof(ref) ? nr : (int)sizeof(ref) - 1, frame_file);
        }
    } else
    fprintf(frame_file, "%lu,%p,%.3f,%lu,%lu,%lu,%lu,%.3f,%.3f,%.3f\n",
            G.n_frames, ctx, (double)(tick - start) * tb.numer / tb.denom / 1e6,
            G.n_rawverts, G.n_rawdraws, G.n_fallback, G.n_readbacks,
            G.t_submit * 1000, G.t_wait * 1000, G.t_copy * 1000);
    /* Vidé toutes les 5 s ; à CHAQUE image quand POMPPC_GL_DUMP_TRIGGER est
       posé (26/09) : la matrice (A3) peut alors se servir de frames.csv comme
       horloge de la preuve. Un fflush par image : ~70 octets, négligeable. */
    if ((double)(tick - flushed) * tb.numer / tb.denom >= 5e9 || dump_trigger() >= 0) {
        fflush(frame_file);
        flushed = tick;
    }
}

/* ─────────── lot 0 du verdict unique : compter avant d'optimiser ───────────
 * POMPPC_GL_COUNT=1 (TODO.md §2, docs/re/etude-court-circuit-glengine.md §4).
 * Rien ici ne change le comportement : des incréments sous G.mu et, toutes les
 * CNT_PERIOD images, des lignes « COUNT image N … » dans la note :
 *   - dispatches (pomppc_geom_dispatch) et dessins (geom_draw_client, c.-à-d.
 *     RenderVertexArray et RenderVertexBuffer, DRAW_NATIVE compris ;
 *     geom_begin, Begin/End par tampon de primitives, compté à part), par
 *     image et au plus sur une image ; dessins sans dispatch depuis le dessin
 *     précédent du même contexte ; dispatches suivis d'un autre dispatch sans
 *     dessin entre les deux ;
 *   - le verdict (geom_ok + texture_ok + geom_format) laissé par le dernier
 *     dispatch du contexte, comparé à celui que geom_draw_client_unsafe
 *     recalcule dans la même image : identique ou différent (lot 2 ; depuis
 *     le lot 2, seulement quand le dessin recalcule — un verdict repris est
 *     compté dans la ligne VERDICT, « repris » contre « recalculés ») ;
 *   - les motifs des 5 premiers mots du bloc de changements gctx+0x310, BRUTS
 *     (tels que GLEngine les passe à gldUpdateDispatch, sans ses masques), et
 *     la part « env seulement » : +0x0c non nul et contenu dans
 *     0x00800000|0x02000000, les 18 autres mots du bloc nuls (lot 3).
 * Compteurs globaux (tous contextes) ; appariement dispatch/dessin et verdict
 * gardé par contexte (PCtx.cnt_*). */
#define CNT_PERIOD   500                /* le rythme des lignes LAZYAPPLE */
#define CNT_PAT      32                 /* motifs distincts tenus par période */
#define CNT_TOP      8                  /* motifs notés par période */
#define CNT_WORDS    5                  /* mots du bloc qui font le motif */
#define CNT_BLOCK    19                 /* mots du bloc (GLEngine 0xa7d40) */
#define CNT_ENV_BITS 0x02800000UL       /* +0x0c : env de sommets | de fragments */
#define CNT_TOLD     8                  /* écarts de verdict notés en détail */

typedef struct CntPat {
    unsigned long w[CNT_WORDS];
    unsigned long n;
} CntPat;

static struct {
    /* sur la période (remis à zéro à chaque bilan, sauf told) */
    unsigned long disp, disp_noblk, draw, imm;
    unsigned long draw_nodisp, disp_nodraw;
    unsigned long max_disp, max_draw;
    unsigned long v_same, v_same1, v_diff, v_diff1, v_none, v_stale;
    unsigned long d_ok, d_fmt, d_ti;
    unsigned long env_only, hi_words, pat_other;
    int           npat, last;
    CntPat        pat[CNT_PAT];
    unsigned long f_disp, f_draw;       /* image en cours */
    unsigned long f0, nat0;             /* G.n_frames, G.n_native_draws au bilan */
    unsigned long told;                 /* écarts notés en détail (toute la vie) */
    unsigned long bits[CNT_BLOCK][32];  /* lot 3 : dispatches par bit du bloc */
} CNT;

/* Appelé par pomppc_geom_dispatch, verrou tenu. `c` : bloc de changements
   (19 mots), 0 pour gldInitDispatch. */
static void cnt_dispatch(PCtx *p, const unsigned long *c)
{
    unsigned long hi = 0;
    int i, k;

    CNT.disp++;
    CNT.f_disp++;
    if (p) {
        if (p->cnt_disp)
            CNT.disp_nodraw++;
        p->cnt_disp = 1;
    }
    if (!c) {
        CNT.disp_noblk++;
        return;
    }
    for (k = CNT_WORDS; k < CNT_BLOCK; k++)
        hi |= c[k];
    for (k = 0; k < CNT_BLOCK; k++) {   /* lot 3 : quels bits, combien de fois */
        unsigned long w = c[k];
        while (w) {
            int b = 31 - __builtin_clz(w);
            CNT.bits[k][b]++;
            w &= ~(1UL << b);
        }
    }
    if (hi)
        CNT.hi_words++;
    else if (!c[0] && !c[1] && !c[2] && !c[4] && c[3] && !(c[3] & ~CNT_ENV_BITS))
        CNT.env_only++;
    /* le motif précédent d'abord : il se répète d'un dessin à l'autre */
    i = CNT.last;
    if (i >= CNT.npat || memcmp(CNT.pat[i].w, c, sizeof(CNT.pat[i].w)) != 0) {
        for (i = 0; i < CNT.npat; i++)
            if (memcmp(CNT.pat[i].w, c, sizeof(CNT.pat[i].w)) == 0)
                break;
        if (i == CNT.npat) {
            if (CNT.npat == CNT_PAT) {
                CNT.pat_other++;
                return;
            }
            memcpy(CNT.pat[i].w, c, sizeof(CNT.pat[i].w));
            CNT.pat[i].n = 0;
            CNT.npat++;
        }
        CNT.last = i;
    }
    CNT.pat[i].n++;
}

/* Appelé à l'entrée d'un dessin, verrou tenu. imm : Begin/End (geom_begin). */
static void cnt_draw(PCtx *p, int imm)
{
    if (imm) {
        CNT.imm++;
    } else {
        CNT.draw++;
        CNT.f_draw++;
    }
    if (!p)
        return;
    if (!p->cnt_disp)
        CNT.draw_nodisp++;
    p->cnt_after = p->cnt_disp;
    p->cnt_disp = 0;
}

/* Signature d'un TexInfo : seulement les champs posés pour une unité active
   (ceux d'une unité inactive ne sont pas initialisés par texture_unit_ok). */
static void cnt_ti_sig(const TexInfo *ti, unsigned long s[QGPU_MAX_UNITS][5])
{
    int u;

    memset(s, 0, sizeof(unsigned long) * QGPU_MAX_UNITS * 5);
    if (!ti)
        return;
    for (u = 0; u < QGPU_MAX_UNITS; u++) {
        const TexUnit *tu = &ti->u[u];
        if (!tu->t)
            continue;
        s[u][0] = (unsigned long)tu->t;
        s[u][1] = tu->env_mode;
        s[u][2] = tu->env_color;
        s[u][3] = tu->combine;
        s[u][4] = tu->combine_src;
    }
}

/* Le dispatch range son verdict (ok = geom_ok && texture_ok). */
static void cnt_keep(PCtx *p, int ok, const TexInfo *ti, unsigned long fmt)
{
    p->cnt_v_valid = 1;
    p->cnt_v_ok = ok ? 1 : 0;
    p->cnt_v_fmt = ok ? fmt : 0;
    p->cnt_v_frame = G.n_frames;
    cnt_ti_sig(ok ? ti : 0, p->cnt_v_ti);
}

/* Le dessin compare le sien au verdict gardé (même image seulement : la clé
   du lot 2 contient G.n_frames). Ne change rien au dessin. */
static void cnt_check(PCtx *p, int ok, const TexInfo *ti, unsigned long fmt)
{
    unsigned long s[QGPU_MAX_UNITS][5];
    unsigned long du = 0;
    int u, dok, dfmt;

    if (!p->cnt_v_valid) {
        CNT.v_none++;
        return;
    }
    if (p->cnt_v_frame != G.n_frames) {
        CNT.v_stale++;
        return;
    }
    ok = ok ? 1 : 0;
    dok = ok != p->cnt_v_ok;
    dfmt = !dok && ok && fmt != p->cnt_v_fmt;
    if (!dok && ok) {
        cnt_ti_sig(ti, s);
        for (u = 0; u < QGPU_MAX_UNITS; u++)
            if (memcmp(s[u], p->cnt_v_ti[u], sizeof(s[u])) != 0)
                du |= 1UL << u;
    }
    if (!dok && !dfmt && !du) {
        CNT.v_same++;
        if (p->cnt_after)
            CNT.v_same1++;
        return;
    }
    CNT.v_diff++;
    if (p->cnt_after)
        CNT.v_diff1++;
    if (dok)
        CNT.d_ok++;
    if (dfmt)
        CNT.d_fmt++;
    if (du)
        CNT.d_ti++;
    if (CNT.told < CNT_TOLD) {
        CNT.told++;
        gl_note("COUNT verdict différent, image %lu (%s dessin après le dispatch) : "
                "ok %d -> %d, format %08lx -> %08lx, unités différentes 0x%02lx\n",
                G.n_frames, p->cnt_after ? "1er" : "autre", p->cnt_v_ok, ok,
                p->cnt_v_fmt, ok ? fmt : 0UL, du);
    }
}

/* À chaque échange (stats_frame, verrou tenu) ; bilan toutes les CNT_PERIOD
   images. */
static void cnt_frame(void)
{
    unsigned long fr, nat, seen, rest, told;
    unsigned char taken[CNT_PAT];
    int i, k, best;

    if (CNT.f_disp > CNT.max_disp)
        CNT.max_disp = CNT.f_disp;
    if (CNT.f_draw > CNT.max_draw)
        CNT.max_draw = CNT.f_draw;
    CNT.f_disp = 0;
    CNT.f_draw = 0;
    if (G.n_frames % CNT_PERIOD != 0)
        return;
    fr = G.n_frames - CNT.f0;
    if (!fr)
        fr = 1;
    nat = G.n_native_draws - CNT.nat0;
    seen = CNT.v_same + CNT.v_diff + CNT.v_none + CNT.v_stale;
    rest = CNT.draw > seen ? CNT.draw - seen : 0;
    gl_note("COUNT image %lu (%lu images) : %lu dispatch (%lu/image, max %lu ; %lu sans bloc), "
            "%lu dessins tableaux (%lu/image, max %lu ; %lu DRAW_NATIVE), %lu Begin/End ; "
            "%lu dessins sans dispatch, %lu dispatch sans dessin\n",
            G.n_frames, fr, CNT.disp, CNT.disp / fr, CNT.max_disp, CNT.disp_noblk,
            CNT.draw, CNT.draw / fr, CNT.max_draw, nat, CNT.imm,
            CNT.draw_nodisp, CNT.disp_nodraw);
    gl_note("COUNT image %lu verdict : %lu identiques (%lu au 1er dessin après un dispatch), "
            "%lu différents (%lu au 1er dessin ; ok %lu, format %lu, textures %lu), "
            "%lu sans verdict, %lu verdict d'une image antérieure, %lu non comparés\n",
            G.n_frames, CNT.v_same, CNT.v_same1, CNT.v_diff, CNT.v_diff1,
            CNT.d_ok, CNT.d_fmt, CNT.d_ti, CNT.v_none, CNT.v_stale, rest);
    gl_note("COUNT image %lu bloc : %lu dispatch avec bloc, %lu env seulement "
            "(+0x0c dans 02800000, reste nul), %lu avec un mot +0x14..+0x48 non nul ; "
            "%d motifs distincts, %lu hors table\n",
            G.n_frames, CNT.disp - CNT.disp_noblk, CNT.env_only, CNT.hi_words,
            CNT.npat, CNT.pat_other);
    memset(taken, 0, sizeof(taken));
    for (k = 0; k < CNT_TOP; k++) {
        best = -1;
        for (i = 0; i < CNT.npat; i++)
            if (!taken[i] && (best < 0 || CNT.pat[i].n > CNT.pat[best].n))
                best = i;
        if (best < 0)
            break;
        taken[best] = 1;
        gl_note("COUNT image %lu motif %d : %08lx %08lx %08lx %08lx %08lx x %lu\n",
                G.n_frames, k + 1, CNT.pat[best].w[0], CNT.pat[best].w[1],
                CNT.pat[best].w[2], CNT.pat[best].w[3], CNT.pat[best].w[4],
                CNT.pat[best].n);
    }
    for (k = 0; k < CNT_BLOCK; k++) {   /* lot 3 : bits posés, par mot */
        char line[512];
        int n = 0, b;
        for (b = 31; b >= 0; b--)
            if (CNT.bits[k][b] && n < (int)sizeof(line) - 32)
                n += sprintf(line + n, " %08lx x %lu", 1UL << b, CNT.bits[k][b]);
        if (n)
            gl_note("COUNT image %lu bits +0x%02x :%s\n", G.n_frames, k * 4, line);
    }
    told = CNT.told;
    memset(&CNT, 0, sizeof(CNT));
    CNT.told = told;
    CNT.f0 = G.n_frames;
    CNT.nat0 = G.n_native_draws;
}

/* 30/09 — pourquoi un doorbell part SYNCHRONE (compteurs G.n_sync) :
 *   SYNC_NPEND : BeginPrimitiveBuffer ouvert (GLEngine écrit dans la moitié) ;
 *   SYNC_QFULL : file du device pleine deux fois (un autre client l'occupe) ;
 *   SYNC_OFF   : asynchrone coupé (ERRORS a bougé, fenêtre ASYNC_RETRY ;
 *                barrière dépassée ; kext ou device sans asynchrone) ;
 *   SYNC_PROBE : soumission sonde (définition d'un programme : le statut est
 *                la réponse, une par programme). */
enum { SYNC_NPEND, SYNC_QFULL, SYNC_OFF, SYNC_PROBE, SYNC_N };
static const char *const sync_name[SYNC_N] = { "npend", "file pleine", "async coupé", "sonde" };

static void sync_count(int why, double dt)
{
    G.n_sync[why]++;
    G.t_sync[why] += dt;
}

/* 20/10/2026 — CAUSE DES VIDAGES ET DES ATTENTES (ligne VIDAGE de la note).
 * Le profil du 20/10 (DOOM 3, PC) montrait 8 doorbells asynchrones par image
 * et ~5,4 ms/image d'attente de barrière alors que le fil de rendu de l'hôte
 * n'est occupé qu'à 19 % : on attend la LATENCE de la moitié précédente. Chaque
 * flush() est rangé par ligne de l'appelant (> 0), chaque wait_half() direct
 * par la sienne (< 0) ; une attente réelle (moitié encore en vol) est imputée
 * à l'opération en cours, avec l'âge de la soumission attendue quand on
 * commence à l'attendre (latence vue = âge + attente). Coût : quelques
 * additions par vidage, rien par dessin. */
#define VD_MAX 48
static struct {
    int           line[VD_MAX];         /* > 0 flush, < 0 wait_half direct */
    unsigned long n[VD_MAX], nw[VD_MAX];
    double        tw[VD_MAX], age[VD_MAX];
    unsigned long cmdw[VD_MAX], arena[VD_MAX], vtx[VD_MAX];
    int           cur;                  /* entrée de l'opération en cours, -1 */
    double        tsub[HALVES];         /* heure de la soumission de chaque moitié */
    unsigned long nsub_empty;           /* flush sans rien à soumettre */
} FL = { .cur = -1 };

static int fl_slot(int line)
{
    int k;
    for (k = 0; k < VD_MAX; k++) {
        if (FL.line[k] == line)
            return k;
        if (!FL.line[k]) {
            FL.line[k] = line;
            return k;
        }
    }
    return VD_MAX - 1;                  /* table pleine : tout le reste ici */
}

static void fl_frame(void)
{
    char buf[3072];
    int k, n = 0;
    unsigned long tot = 0, totw = 0;
    double tw = 0;
    for (k = 0; k < VD_MAX && FL.line[k]; k++) {
        tot += FL.line[k] > 0 ? FL.n[k] : 0;
        totw += FL.nw[k];
        tw += FL.tw[k];
    }
    for (k = 0; k < VD_MAX && FL.line[k]; k++) {
        if (!FL.n[k] && !FL.nw[k])
            continue;
        if (n < (int)sizeof(buf) - 200)
            n += snprintf(buf + n, sizeof(buf) - n,
                          " | %s%d x%lu (flux %lu mots, arène %lu Kio, sommets %lu Kio)"
                          " attentes %lu %.2f ms âge %.2f ms",
                          FL.line[k] > 0 ? "L" : "W", FL.line[k] > 0 ? FL.line[k] : -FL.line[k],
                          FL.n[k],
                          FL.n[k] ? FL.cmdw[k] / FL.n[k] : 0,
                          FL.n[k] ? (FL.arena[k] / FL.n[k]) >> 10 : 0,
                          FL.n[k] ? (FL.vtx[k] / FL.n[k]) >> 10 : 0,
                          FL.nw[k], FL.tw[k] * 1000,
                          FL.nw[k] ? FL.age[k] * 1000 / FL.nw[k] : 0.0);
    }
    buf[n] = 0;
    gl_note("VIDAGE image %lu (%d images) : %lu vidages (%.2f/image, %lu vides), "
            "%lu barrières attendues, %.2f ms (%.3f ms/image) ; zones %d, %lu dessins aux "
            "indices dans l'arène (%lu Kio, cumul)%s\n",
            G.n_frames, CNT_PERIOD, tot, (double)tot / CNT_PERIOD, FL.nsub_empty,
            totw, tw * 1000, tw * 1000 / CNT_PERIOD, G.zones, G.n_idxspill,
            G.idxspill_bytes >> 10, buf);
    for (k = 0; k < VD_MAX; k++) {
        FL.n[k] = FL.nw[k] = FL.cmdw[k] = FL.arena[k] = FL.vtx[k] = 0;
        FL.tw[k] = FL.age[k] = 0;
    }
    FL.nsub_empty = 0;
}

/* Ligne SYNC de la note, toutes les CNT_PERIOD images (stats_frame). */
static void sync_frame(void)
{
    unsigned long n = 0;
    double t = 0;
    int k;
    if (G.n_frames % CNT_PERIOD != 0)
        return;
    for (k = 0; k < SYNC_N; k++) {
        n += G.n_sync[k];
        t += G.t_sync[k];
    }
    gl_note("SYNC image %lu (%d images) : %lu doorbells synchrones, %.2f ms (%.3f ms/image) — "
            "%s %lu (%.2f ms), %s %lu (%.2f ms), %s %lu (%.2f ms), %s %lu (%.2f ms) ; "
            "%lu asynchrones (%.2f ms)\n",
            G.n_frames, CNT_PERIOD, n, t * 1000, t * 1000 / CNT_PERIOD,
            sync_name[0], G.n_sync[0], G.t_sync[0] * 1000,
            sync_name[1], G.n_sync[1], G.t_sync[1] * 1000,
            sync_name[2], G.n_sync[2], G.t_sync[2] * 1000,
            sync_name[3], G.n_sync[3], G.t_sync[3] * 1000,
            G.n_async, G.t_async * 1000);
    fl_frame();
    if (G.texpage && G.tex_budget)       /* R5 : compteurs cumulés depuis le début */
        gl_note("TEXPAGE image %lu : budget %lu Kio, tenu %lu Kio, %lu évictions (%lu Kio), "
                "%lu téléversements de niveaux, %lu reprises, %lu NO_MEM nommés\n",
                G.n_frames, G.tex_budget >> 10, tex_resident_bytes() >> 10, G.n_page_evict,
                G.page_evict_kb, G.n_texuploads, G.n_page_retry, G.n_nomem);
    for (k = 0; k < SYNC_N; k++) {
        G.n_sync_all[k] += G.n_sync[k];
        G.t_sync_all[k] += G.t_sync[k];
        G.n_sync[k] = 0;
        G.t_sync[k] = 0;
    }
    G.n_async = 0;
    G.t_async = 0;
}

static void qry_frame(int fin);         /* section des requêtes d'occlusion */

/* Bilan périodique (POMPPC_GL_STATS=<fichier>), appelé à chaque échange. */
static void stats_frame(void *ctx)
{
    static const char *path;
    static int init;
    static double t0;
    static unsigned long f0, tr0, rb0, pr0, up0, fb0, sub0, tu0, di0;
    static unsigned long rv0, rd0, gc0, rm0, w0, qf0, av0, ad0;
    static unsigned long nd0, nv0, nb0, nf0;    /* v18 : DRAW_NATIVE */
    static double ts0, tc0, tu_0, tw0;
    double t;

    /* Le jeu a pu remplacer nos gestionnaires. En tête, avant le test de
       POMPPC_GL_STATS : le réarmement vaut sans bilan (P1), et stats_frame
       est appelée à chaque échange, bilan demandé ou non. */
    crash_hook_check();
    if (!init) {
        const char *e = getenv("POMPPC_GL_STATS");
        init = 1;
        path = (e && e[0] == '/') ? e : 0;
        t0 = now_s();
    }
    G.n_frames++;
    G.tex_clock_frame = G.tex_clock;    /* R5 : ce qui suit sert à cette image */
    trace_frame(ctx);
    async_rearm();
    if (G.lazy && G.n_frames % 500 == 0)
        gl_note("LAZYAPPLE image %lu : %lu dispatch gardés, %lu transmis au tampon de dessin, "
                "%lu transmis avant une procédure d'Apple\n",
                G.n_frames, G.n_lazy_defer, G.n_lazy_eager, G.n_lazy_sync);
    if (G.count)
        cnt_frame();
    if (G.verdict)
        vd_frame();
    sync_frame();                       /* 30/09 : lignes SYNC (note) */
    sw_frame();                         /* 22/10 : ligne ECHANGE (levier B) */
    qry_frame(0);                       /* 30/09 : lignes QRY (note, §7 attente) */
    if (!path)
        return;
    /* Profondeur de la file du device, une fois par image et SEULEMENT quand
       le bilan périodique est demandé : c'est un appel au kext de plus. */
    if (G.async) {
        unsigned long inflight = 0, fr = 0, depth = 0;
        if (qgpu_queue(&G.q, &inflight, &fr, &depth) == 0) {
            G.n_qsum += inflight;
            G.n_qsamples++;
        }
    }
    t = now_s();
    if (t - t0 >= 5.0) {
        FILE *f = fopen(path, "a");
        if (f) {
            double dt = t - t0;
            fprintf(f, "%.1f fps | tri %lu/frame | readback %lu | present %lu | upload %lu (tex %lu) | "
                    "fallback %lu | submit %lu | submit %.2f ms/frame | copy %.2f ms/frame | "
                    "upload-prep %.2f ms/frame | direct %lu\n",
                    (G.n_frames - f0) / dt,
                    (G.n_tris - tr0) / (G.n_frames - f0 ? G.n_frames - f0 : 1),
                    G.n_readbacks - rb0, G.n_present - pr0, G.n_uploads - up0, G.n_texuploads - tu0,
                    G.n_fallback - fb0, G.n_submits - sub0,
                    (G.t_submit - ts0) * 1000 / (G.n_frames - f0),
                    (G.t_copy - tc0) * 1000 / (G.n_frames - f0),
                    (G.t_upload - tu_0) * 1000 / (G.n_frames - f0),
                    G.n_direct - di0);
            {   /* v9 : ce que coûte (ou ne coûte plus) l'attente de l'hôte. */
                unsigned long fr = G.n_frames - f0 ? G.n_frames - f0 : 1;
                fprintf(f, "    submit %s: %lu fence wait(s)/frame, "
                        "%.2f ms wait/frame, queue %.2f in flight, %lu QUEUE_FULL, "
                        "%lu sync fallback(s), %lu foreign error move(s)\n",
                        G.async ? "async" : "sync",
                        (G.n_waits - w0) / fr, (G.t_wait - tw0) * 1000 / fr,
                        G.n_qsamples ? (double)G.n_qsum / G.n_qsamples : 0.0,
                        G.n_qfull - qf0, G.n_syncfall, G.n_foreign);
                G.n_qsum = 0; G.n_qsamples = 0;
            }
            {
                unsigned long fr = G.n_frames - f0 ? G.n_frames - f0 : 1;
                if (G.n_rawverts != rv0 || G.n_rawdraws != rd0) {
                    unsigned long nd = G.n_rawdraws - rd0;
                    fprintf(f, "    raw: %lu verts/frame, %lu DRAW_RAW/frame, "
                            "%lu state cmds/frame, %lu merged/frame, "
                            "%lu verts/draw, arrays %lu verts/frame "
                            "%lu draws/frame%s\n",
                            (G.n_rawverts - rv0) / fr, nd / fr,
                            (G.n_geomcmds - gc0) / fr, (G.n_rawmerged - rm0) / fr,
                            nd ? (G.n_rawverts - rv0) / nd : 0,
                            (G.n_arrayverts - av0) / fr,
                            (G.n_arraydraws - ad0) / fr,
                            G.n_geomdrop ? " ! DROPPED PRIMS" : "");
                }
                if (G.n_native_draws != nd0 || G.n_native_fall != nf0)
                    fprintf(f, "    native: %lu draws/frame, %lu verts/frame, "
                            "%lu KiB raw VBO copied/frame, %lu VBO draws packed/frame\n",
                            (G.n_native_draws - nd0) / fr, (G.n_native_verts - nv0) / fr,
                            ((G.n_native_bytes - nb0) >> 10) / fr,
                            (G.n_native_fall - nf0) / fr);
                /* A4, volet géométrie : ce que l'hôte fait à la place du G4 */
                if (G.rawsane || G.natshm) {
                    static unsigned long rs0, sd0, sb0, sf0;
                    fprintf(f, "    geom-host: %lu DRAW_RAW_SANE/frame, %lu client-array native "
                            "draws/frame, %lu KiB client arrays copied/frame, %lu fell back "
                            "to packing/frame\n",
                            (G.n_rawsane - rs0) / fr, (G.n_natshm_draws - sd0) / fr,
                            ((G.n_natshm_bytes - sb0) >> 10) / fr, (G.n_natshm_fall - sf0) / fr);
                    rs0 = G.n_rawsane; sd0 = G.n_natshm_draws;
                    sb0 = G.n_natshm_bytes; sf0 = G.n_natshm_fall;
                }
            }
            {
                int k;
                for (k = 0; k < NO_COUNT; k++)
                    if (no_count[k])
                        fprintf(f, "    reject %s: %lu (first: %s)\n",
                                no_name[k], no_count[k], no_detail[k]);
                if (direct_why()[0])
                    fprintf(f, "    direct present off: %s\n", direct_why());
                if (G.lazy)
                    fprintf(f, "    lazy apple: %lu dispatch kept, %lu sent at draw buffer, "
                            "%lu sent before an Apple proc (cumulative)\n",
                            G.n_lazy_defer, G.n_lazy_eager, G.n_lazy_sync);
                for (k = 0; k < PROC_COUNT; k++)
                    if (fb_count[k])
                        fprintf(f, "    fallback %s: %lu\n", pomppc_proc_name(k), fb_count[k]);
                memset(no_count, 0, sizeof(no_count));
                memset(fb_count, 0, sizeof(fb_count));
            }
            fclose(f);
        }
        t0 = t; f0 = G.n_frames; tr0 = G.n_tris; rb0 = G.n_readbacks; pr0 = G.n_present; up0 = G.n_uploads;
        fb0 = G.n_fallback; sub0 = G.n_submits; tu0 = G.n_texuploads; di0 = G.n_direct;
        ts0 = G.t_submit; tc0 = G.t_copy; tu_0 = G.t_upload;
        rv0 = G.n_rawverts; rd0 = G.n_rawdraws; gc0 = G.n_geomcmds;
        rm0 = G.n_rawmerged; w0 = G.n_waits; qf0 = G.n_qfull; tw0 = G.t_wait;
        av0 = G.n_arrayverts; ad0 = G.n_arraydraws;
        nd0 = G.n_native_draws; nv0 = G.n_native_verts;
        nb0 = G.n_native_bytes; nf0 = G.n_native_fall;
    }
}

/* ────────────────────────────── utilitaires ────────────────────────────── */

HOT float clamp01(float v)
{
    return !(v > 0.0f) ? 0.0f : v > 1.0f ? 1.0f : v;
}

/* Le cœur refuse NaN, infini et |v| ≥ 1e9 (toute la soumission saute). */
static float sane_f(float v)
{
    return (v > -1e9f && v < 1e9f) ? v : 0.0f;
}

/* |f| ≥ 1e9, NaN ou Inf, par les bits IEEE — pas de FPU (FASTFP éteint). */
static int u_insane(unsigned long u)
{
    return (u & 0x7fffffffUL) >= 0x4e6e6b28UL;      /* 1e9 = 0x4e6e6b28 */
}

/* glPolygonOffset : bits IEEE de l'application, bornés à ±POLY_OFFSET_MAX
 * (au-delà le décalage n'a plus de sens). NaN → 0. La borne est STRICTEMENT
 * à l'intérieur de celle du cœur (valid_state : |f| ≤ 1e6) : borner à 1e6
 * exactement quand le cœur exigeait « < 1e6 » faisait refuser le SET_STATE,
 * donc perdre toute la soumission ET ses relectures — image noire, vu en VM le
 * 22/09/2026 (scène `offset`). Le plugin est le côté conservateur. */
#define POLY_OFFSET_MAX 999999.0f
static unsigned long safe_offset(unsigned long bits)
{
    float f = *(float *)&bits;
    if (!(f > -POLY_OFFSET_MAX && f < POLY_OFFSET_MAX))
        f = (f > 0.0f) ? POLY_OFFSET_MAX : (f < 0.0f) ? -POLY_OFFSET_MAX : 0.0f;
    return *(unsigned long *)&f;
}

/* UT2004 laisse des NaN dans DRAW_RAW. Les remettre à 0 dessinait un triangle
   jusqu'à l'origine : fillrate, jeu figé, image « plus belle » (T&L) mais
   rampante. On jette la primitive, on pose 0 sur le mot pour que l'hôte
   accepte le reste. Comparaisons entières. 0 = ne pas soumettre. */
/* Borne du marquage : le plus grand nombre de sommets qu'un DRAW_RAW puisse
   porter (le cœur refuse au-delà). Le chemin TABLEAUX va jusque-là, celui de
   Begin/End s'arrête bien avant (GEOM_MAX_MERGE). */
#define RAW_NAN_MAX QGPU_MAX_VERTS
static unsigned char raw_bad[RAW_NAN_MAX];

/* Cœur commun aux deux chemins bruts (P12) : assainit nv sommets de `words`
 * mots à partir de `w`, marque dans raw_bad[] ceux qu'il faut jeter (mot fou
 * remis à 0, ou w ≈ 0) et rend leur nombre. Aucun accès aux globales : le
 * chemin TABLEAUX s'en sert aussi, lui qui ne passe pas par G.raw_*. */
static unsigned long raw_scan_nan(unsigned long *w, unsigned long nv,
                                  unsigned long words, unsigned long fmt,
                                  int keep_w0)
{
    unsigned long i, j, nbad = 0;

    for (i = 0; i < nv; i++) {
        unsigned char b = 0;
        unsigned long *v = w + i * words;
        /* w ≈ 0 : après projection, clip infini → triangles géants (ciel
           Colin McRae). On jette le sommet, comme un NaN, plutôt que de
           forcer w=1 (ça collerait le ciel à la caméra). SAUF sous un
           programme de sommets (keep_w0) : les volumes d'ombre de DOOM 3 et
           Prey (shadow.vp) sont des paires (x,y,z,1)/(x,y,z,0), le w=0 est
           le sommet projeté à l'infini par la matrice de projection infinie —
           l'hôte les découpe en homogène comme une vraie carte. Les jeter
           supprimait toutes les ombres ; les refuser envoyait chaque volume
           chez Apple (5 replis et relectures par image, 24/09/2026). */
        if (!keep_w0 && QGPU_VF_POS_COUNT(fmt) == 4 &&
            (v[3] & 0x7fffffffUL) < 0x358637bdUL)        /* |w| < 1e-6 */
            b = 1;
        for (j = 0; j < words; j++) {
            if (u_insane(v[j])) {
                v[j] = 0;
                b = 1;
            }
        }
        raw_bad[i] = b;
        nbad += b;
    }
    return nbad;
}

static int raw_fix_nan(void)
{
    unsigned long nv, i, words, nbad;
    unsigned long *w;
    unsigned char *bad = raw_bad;

    words = G.raw_words;
    if (!words)
        return 0;
    nv = (G.raw_vend - G.raw_start) / (words * 4);
    if (nv == 0 || nv > RAW_NAN_MAX)
        return 0;
    w = (unsigned long *)(G.win + VTX_OFF + G.raw_start);
    /* S3 (relecture du 24/09) : sous programme, w = 0 est gardé ici aussi
       (volumes d'ombre dessinés par Begin/End ou le déroulage de GLEngine) */
    nbad = raw_scan_nan(w, nv, words, G.raw_fmt,
                        G.raw_ctx && G.prog && G.raw_ctx->vp_on);
    if (!nbad)
        return 1;

    if (G.raw_idx && G.raw_mode == QGPU_PRIM_MODE_TRIANGLES) {
        unsigned short *idx = (unsigned short *)(G.win + G.raw_idx);
        unsigned long n = G.raw_count, o = 0, a, b0, c;
        for (i = 0; i + 2 < n; i += 3) {
            a = idx[i];
            b0 = idx[i + 1];
            c = idx[i + 2];
            if (a < nv && b0 < nv && c < nv && !bad[a] && !bad[b0] && !bad[c]) {
                idx[o] = (unsigned short)a;
                idx[o + 1] = (unsigned short)b0;
                idx[o + 2] = (unsigned short)c;
                o += 3;
            }
        }
        G.raw_count = o;
        G.raw_nidx = o;
        return o > 0;
    }
    if (!G.raw_idx && G.raw_mode == QGPU_PRIM_MODE_TRIANGLES) {
        unsigned long o = 0;
        for (i = 0; i + 2 < nv; i += 3) {
            if (!bad[i] && !bad[i + 1] && !bad[i + 2]) {
                if (o != i)
                    memcpy(w + o * words, w + i * words, words * 12);
                o += 3;
            }
        }
        G.raw_count = o;
        G.raw_vend = G.raw_start + o * words * 4;
        return o > 0;
    }
    /* ruban / éventail / quads : un sommet fou gâche la série */
    return 0;
}

HOT unsigned long to_u8(float v)
{
    v = clamp01(v);
    return (unsigned long)(v * 255.0f + 0.5f);
}

HOT unsigned char *gls(PCtx *p)
{
    return (unsigned char *)GLD_U32(p->ctx, CTX_GLSTATE);
}

HOT unsigned char *sw_color(PCtx *p)
{
    unsigned long slot = GLD_U32(p->ctx, CTX_DRAWSLOT);
    return slot ? (unsigned char *)GLD_U32(slot, 0) : 0;
}

static unsigned char *sw_depth(PCtx *p)
{
    return (unsigned char *)GLD_U32(p->ctx, CTX_DEPTHBUF);
}

static unsigned long sw_rowbytes(PCtx *p)
{
    /* Drawable mémoire plein écran : toujours 4 octets/pixel, même si le
       pixel format (et l'écran QFB) sont en 16 bits. */
    if (p->fullscreen_buf)
        return GLD_U32(p->ctx, CTX_ROWPIX) * 4;
    return GLD_U32(p->ctx, CTX_ROWPIX) *
           (GLD_U32(p->ctx, CTX_COLOR_BITS) <= 16 ? 2 : 4);
}

static int color16(PCtx *p)
{
    return !p->fullscreen_buf && GLD_U32(p->ctx, CTX_COLOR_BITS) <= 16;
}

static int depth16(PCtx *p)
{
    return GLD_U32(p->ctx, CTX_DEPTH_BITS) == 16;
}

static unsigned long color_bpp(PCtx *p)
{
    return color16(p) ? 2 : 4;
}

static unsigned long depth_bpp(PCtx *p)
{
    return depth16(p) ? 2 : 4;
}

static unsigned long depth_rowbytes(PCtx *p)
{
    return GLD_U32(p->ctx, CTX_ROWPIX) * depth_bpp(p);
}

static PCtx *find_ctx(void *ctx)
{
    PCtx *p;
    for (p = G.list; p; p = p->next)
        if (p->ctx == ctx)
            return p;
    return 0;
}

static void on_exit_stats(void)
{
    /* Mineur §8.1 : le bilan sortait DEUX fois quand le plugin était déchargé
       avant la fin du processus — une fois par pomppc_backend_fini, une fois
       par l'atexit. Le premier qui passe gagne. */
    static int done;
    if (done)
        return;
    done = 1;
    if (getenv("POMPPC_GL_STATS")) {
        int k;
        fprintf(stderr, "POMPPC GL: texture cache: %lu evictions\n", G.n_texevictions);
        if (G.texpage)
            fprintf(stderr, "POMPPC GL: texture paging: budget %lu KiB (%lu learned), "
                    "%lu evictions (%lu KiB), %lu retries, %lu NO_MEM\n",
                    G.tex_budget >> 10, G.n_page_learn, G.n_page_evict,
                    G.page_evict_kb, G.n_page_retry, G.n_nomem);
        for (k = 0; k < NO_COUNT; k++)
            if (no_count[k])
                fprintf(stderr, "POMPPC GL: reject %s: %lu (first: %s)\n",
                        no_name[k], no_count[k], no_detail[k]);
    }
    if (getenv("POMPPC_GL_STATS"))
        fprintf(stderr, "POMPPC GL: %lu triangles (%lu textured), %lu lines, %lu points "
                "and %lu clears on host, %lu submits, %lu uploads, "
                "%lu tex levels, %lu readbacks, %lu host presents, "
                "%lu host CopyTex, %lu rect ReadPixels, %lu host Draw/CopyPixels/Bitmap, "
                "%lu synced software calls; "
                "raw: %lu verts in %lu DRAW_RAW (%lu / %lu from arrays), "
                "%lu host VBO hits / %lu packs, %lu dropped prims "
                "(%lu on read fault), %lu tex levels sent black; "
                "submit %s: %lu fences waited (%.0f ms), %lu QUEUE_FULL, "
                "%lu sync fallback(s), %lu foreign error move(s)\n",
                G.n_tris, G.n_textris, G.n_lines, G.n_points, G.n_clears, G.n_submits,
                G.n_uploads, G.n_texuploads, G.n_readbacks, G.n_present,
                G.n_copytex, G.n_pixread, G.n_pixdraw, G.n_fallback,
                G.n_rawverts, G.n_rawdraws, G.n_arrayverts, G.n_arraydraws,
                G.n_vbohits, G.n_vbomiss, G.n_geomdrop,
                G.n_dropped_fault, G.n_texblack,     /* I9 (relecture du 24/09) */
                G.async ? "async" : "sync", G.n_waits, G.t_wait * 1000,
                G.n_qfull, G.n_syncfall, G.n_foreign);
    if (getenv("POMPPC_GL_STATS"))      /* 07/10 : vérification de la table GC_*PACK_* */
        fprintf(stderr, "POMPPC GL: %lu incoherent glPixelStorei state(s) (software)\n",
                G.n_pixstore_bad);
    if (getenv("POMPPC_GL_STATS")) {    /* 30/09 : doorbells synchrones (vCPU gelé, BQL tenu) */
        int k;
        fprintf(stderr, "POMPPC GL: synchronous doorbells:");
        for (k = 0; k < SYNC_N; k++)
            fprintf(stderr, " %s %lu (%.1f ms)%s", sync_name[k],
                    G.n_sync_all[k] + G.n_sync[k],
                    (G.t_sync_all[k] + G.t_sync[k]) * 1000, k + 1 < SYNC_N ? "," : "\n");
    }
    if (getenv("POMPPC_GL_STATS"))      /* 30/09 : dernière ligne QRY (note) */
        qry_frame(1);
    if (getenv("POMPPC_GL_STATS"))      /* v20 */
        fprintf(stderr, "POMPPC GL: render to texture: %lu SURF_TEX (%s), %lu skipped "
                "(guest newer), %lu hidden-drawable swaps kept on host; rectangle %s\n",
                G.n_surftex, G.surftex ? "on" : ((G.q.caps & QGPU_CAP_SURF_TEX) ? "cut" : "not offered"),
                G.n_surftex_sw, G.n_hidden_swaps, G.rect ? "on" : "off");
    if (getenv("POMPPC_GL_STATS"))      /* v18 */
        fprintf(stderr, "POMPPC GL: %lu native draws (%lu verts, DRAW_NATIVE %s), "
                "%lu KiB of raw VBO copied in %lu BUF_SUBDATA, %d host pool(s), "
                "%lu VBO draws packed anyway\n",
                G.n_native_draws, G.n_native_verts,
                G.native ? "on" : ((G.q.caps & QGPU_CAP_NATIVE) ? "cut" : "not offered"),
                G.n_native_bytes >> 10, G.n_native_subdata, G.rp_n, G.n_native_fall);
}

/* gldTerminateLibrary : GLEngine décharge le plugin (NSUnLinkModule suit).
   La tranche du kext est rendue tout de suite — le kext draine la file du
   client avant de détruire ses objets — au lieu de rester prise jusqu'à la fin
   du processus. Vu sur l'installation de la tâche 4.2 : une copie restée dans
   Resources est rejetée par GLEngine juste après son gldInitializeLibrary. */
void pomppc_backend_fini(void)
{
    pthread_mutex_lock(&G.mu);
    if (frame_file) {
        fclose(frame_file);
        frame_file = NULL;
    }
    if (G.state > 0) {
        /* Mineur §8.1 : rien ne doit rester en vol quand la tranche est
           rendue. Les copies différées visent des tampons de l'invité (et une
           mémoire vidéo) ; qgpu_close démappe la fenêtre sous elles, et le
           kext détruit les objets du client.
           G.state passe à -1 AVANT le vidage : drain_all peut relâcher G.mu
           (F9), et tous les points d'entrée qui testent G.state doivent alors
           déjà se retirer plutôt que d'écrire dans une tranche qu'on est en
           train de rendre. */
        G.state = -1;
        flush();
        drain_all();
        if (getenv("POMPPC_GL_STATS"))
            on_exit_stats();
        qgpu_close(&G.q);
        pomppc_log("POMPPC: plugin déchargé, tranche %lu rendue\n", G.q.index);
    }
    G.state = -1;
    crash_hook_remove();                /* reste du 29/09 : NSUnLinkModule suit */
    pthread_mutex_unlock(&G.mu);
}

/* P8 — fork() SANS exec (Safari/WebKit lancent leurs aides ainsi). L'enfant
 * hérite de la tranche MAPPÉE (mémoire du device, partagée, pas copiée), du
 * port Mach du kext et de G tout entier : il écrirait dans le MÊME flux que le
 * père, et sa première soumission ferait exécuter deux fois la trame du père.
 * Le handler enfant n'a le droit de rien libérer (malloc et les verrous ne
 * sont pas sûrs après fork, et fermer le user client détruirait les objets du
 * PÈRE) : il OUBLIE. G.mu est relâché ici parce que le handler « prepare » l'a
 * pris dans le fil qui appelle fork(), et que c'est ce fil-là qui continue. */
static pid_t owner_pid;                 /* processus qui a ouvert la tranche */

static void backend_forget_locked(void)
{
    G.state = -1;
    G.async = 0;
    G.async_avail = 0;
    G.ncmd = 0;
    G.npend = 0;
    G.halt = 0;
    G.list = 0;
    G.textures = 0;
    G.bufs = 0;
    /* v18 : oublier aussi les miroirs bruts (sans rien libérer, cf. plus haut) */
    memset(G.buf_hash, 0, sizeof(G.buf_hash));
    memset(G.rp_free, 0, sizeof(G.rp_free));
    G.rp_n = 0;
    G.native = 0;
    G.cmd = 0;
    G.win = 0;
    G.bound = 0;
    G.run_ctx = 0;
    G.raw_ctx = 0;
    frame_file = NULL;                  /* le FILE* du père : ne pas s'en servir */
    qgpu_forget(&G.q);
}

void pomppc_backend_forget(void)
{
    backend_forget_locked();
    pthread_mutex_unlock(&G.mu);
}

void pomppc_backend_prepare_fork(void)
{
    pthread_mutex_lock(&G.mu);
}

void pomppc_backend_parent_fork(void)
{
    pthread_mutex_unlock(&G.mu);
}

/* Nombre d'unités de texture que l'hôte tient : c'est ce que gldCreateContext
   annonce à GLEngine à la place des 8 du GLDriver d'Apple. Mesuré en VM le
   22/09/2026 (UT2004, DM-Rankin) avec un device à 4 unités : avec 8 annoncées,
   le jeu allume l'unité 4 sur certains matériaux et 1 184 lots partaient en
   rendu logiciel (« units>2 »), 1 088 synchronisations hôte ↔ logiciel — un
   défaut de géométrie visible et du temps perdu. Depuis la v17 (23/09/2026,
   DOOM 3 : interaction.vfp lit texture[0..6]) le device en tient 8 et
   l'annonce d'Apple reste telle quelle ; sur un device plus ancien on
   redescend à 4, comme le GeForce3 de référence. */
int pomppc_backend_units(void)
{
    return G.units ? G.units : 4;
}

/* QGPU_CAP_FIXED4 : unités du pipeline FIXE (GL_MAX_TEXTURE_UNITS annoncé). */
int pomppc_backend_fixed_units(void)
{
    return G.fixed_units ? G.fixed_units : pomppc_backend_units();
}

int pomppc_accel_enabled(void)
{
    return G.state > 0;
}

/* POMPPC_GL_ASYNC : doorbell asynchrone. Défaut ACTIVÉ dès que les quatre
 * preuves passent — device v9, QGPU_CAP_ASYNC annoncé, kext qui sait poser le
 * drapeau (sondé par un « peek » qu'un kext plus ancien refuse proprement), et
 * tranche assez grande pour deux moitiés utilisables. Une seule manque et on
 * reste en synchrone, exactement comme avant : le mode asynchrone n'est pas un
 * repli, c'est un supplément. */
static void async_switch(void)
{
    const char *e = getenv("POMPPC_GL_ASYNC");
    unsigned long half = (G.q.size / HALVES) & ~0xFFFUL;

    G.async = 0;
    if (e && e[0] == '0') {
        G.async_why = "POMPPC_GL_ASYNC=0";
        return;
    }
    if (G.q.version < 9) {
        G.async_why = "device older than v9";
        return;
    }
    if (!(G.q.caps & QGPU_CAP_ASYNC)) {
        G.async_why = "device does not advertise QGPU_CAP_ASYNC";
        return;
    }
    /* Une moitié doit porter le flux, les sommets, les indices et une arène
       d'au moins 1 Mio (ARENA_OFF + 0x100000 ; ~6 Mio sur une tranche de 16).
       Sinon, une seule moitié. */
    if (half < ARENA_OFF + 0x100000) {
        G.async_why = "slot too small for two halves";
        return;
    }
    if (!qgpu_async_ok(&G.q)) {
        G.async_why = "installed kext has no async doorbell";
        return;
    }
    G.half  = half;
    G.nhalf = HALVES;
    G.async = 1;
    G.async_avail = 1;
}

void pomppc_backend_init(void)
{
    const char *why = 0;
    pthread_mutex_lock(&G.mu);
    if (G.state == 0) {
        if (getenv("POMPPC_GL_DISABLE")) {
            G.state = -1;
            why = "POMPPC_GL_DISABLE";
        } else if (qgpu_open(&G.q, &why) == 0) {
            G.state = 1;
            owner_pid = getpid();       /* reste du 29/09 : fork avant atfork */
            crash_hook_install();       /* 24/09 : journal du plantage avant Quit() */
            /* 29/10 (Quartz Extreme, P2) : les 4 derniers Kio de la tranche
               sont à l'écart des moitiés — le kext y écrit les présentations
               d'une fenêtre exportée au Flush du WindowServer (QE_CMD_BYTES,
               POMPPC_QE_CMD_BYTES du kext). Les moitiés y perdent 4 Kio d'arène. */
            if (G.q.size > 2 * QE_CMD_BYTES) {
                G.q.size -= QE_CMD_BYTES;
                G.qe_cmdoff = G.q.base + G.q.size;
            }
            /* Une seule moitié par défaut : le mode synchrone garde alors
               exactement la disposition et le comportement d'avant la v9. */
            G.nhalf = 1;
            G.half  = G.q.size;
            G.cur   = 0;
            G.hb    = 0;
            G.win   = G.q.win;
            G.base  = G.q.base;
            G.cmd   = (unsigned long *)G.win;
            G.zl_cmd_bytes = CMD_BYTES_DEF;
            async_switch();
            {   /* 20/10/2026 : ZONES, fixé avant la première soumission */
                const char *e = getenv("POMPPC_GL_ZONES");
                G.zones = e && e[0] ? (int)(e[0] - '0') : ZONES_DEFAULT;
                if (G.zones < 0 || G.zones > 2)
                    G.zones = ZONES_DEFAULT;
                e = getenv("POMPPC_GL_ZONES_FORCE");
                G.zones_force = G.zones && e && e[0] == '1';
                /* flux élargi seulement si la moitié garde une arène d'au
                   moins 5 Mio (1280×1024×4 en un transfert) */
                if (G.zones >= 2 && G.half >= CMD_BYTES_BIG + 0x1C0000 + 0x500000)
                    G.zl_cmd_bytes = CMD_BYTES_BIG;
            }
            /* Le chemin brut demande un device v7 : sur un device plus ancien,
               les clés de géométrie n'existent pas et les envoyer ferait
               refuser toutes les soumissions (vu en vrai au passage en v6). */
            G.v7 = G.q.version >= 7 && geom_switch() > 0;
            /* La v8 (mélange constant, opération logique, modes de polygone,
               pointillés, requêtes) vaut pour les DEUX chemins de dessin : elle
               ne dépend donc pas de POMPPC_GL_GEOM, seulement du device. */
            G.v8 = G.q.version >= 8;
            /* v17 : 8 unités de texture (DOOM 3 lit texture[0..6]). Un device
               plus ancien n'en tient que 4 : les clés, bits de format et
               matrices des unités 4..7 lui seraient refusés. */
            G.units = G.q.version >= 17 ? QGPU_MAX_UNITS : 4;
            /* QGPU_CAP_FIXED4 (02/10/2026) : l'hôte (NVIDIA) n'a que 4 unités au
               pipeline fixe et IGNORE les suivantes sans erreur. On annonce 4,
               comme un GeForce FX ; un dessin fixe qui en allume une 5ᵉ va au
               rendu d'Apple. Sous programme, les 8 restent. */
            G.fixed_units = (G.q.caps & QGPU_CAP_FIXED4) && G.units > 4 ? 4 : G.units;
            /* v10 : l'hôte convertit les texels (TEX_IMAGE3). POMPPC_GL_TEX3=0
               revient à la conversion par l'invité, pour comparer. */
            G.v10 = G.q.version >= 10 &&
                    !(getenv("POMPPC_GL_TEX3") && getenv("POMPPC_GL_TEX3")[0] == '0');
            /* Textures 3D (OpenGL 1.2) : il n'y a PAS de repli, le rendu d'Apple
               ne sait pas les échantillonner. On ne les annonce donc que si
               l'hôte les tient (docs/re/textures-3d.md). POMPPC_GL_TEX3D=0 les
               coupe. */
            G.tex3d = G.v10 && (G.q.caps & QGPU_CAP_GL14) &&
                      !(getenv("POMPPC_GL_TEX3D") && getenv("POMPPC_GL_TEX3D")[0] == '0');
            /* Cartes de cube (OpenGL 1.3) : pas de repli non plus. */
            G.cube = G.v10 && (G.q.caps & QGPU_CAP_GL14) &&
                     !(getenv("POMPPC_GL_CUBE") && getenv("POMPPC_GL_CUBE")[0] == '0');
            /* Textures rectangle (ARB/EXT_texture_rectangle) : l'hôte v10 les
               tient depuis toujours, le plugin les renvoyait à Apple — qui ne
               sait pas les programmes de fragments (Colin McRae, 27/09). */
            G.rect = G.v10 && (G.q.caps & QGPU_CAP_GL14) &&
                     !(getenv("POMPPC_GL_RECT") && getenv("POMPPC_GL_RECT")[0] == '0');
            /* v20 : textures de surface (aglSurfaceTexture) remplies par
               l'hôte depuis la surface du drawable source. */
            G.surftex = G.q.version >= 20 && (G.q.caps & QGPU_CAP_SURF_TEX) &&
                        !(getenv("POMPPC_GL_SURFTEX") && getenv("POMPPC_GL_SURFTEX")[0] == '0');
            G.hidden = !(getenv("POMPPC_GL_HIDDEN") && getenv("POMPPC_GL_HIDDEN")[0] == '0');
            /* Répétitions et couleur de bordure (1.3, 1.4), niveaux S3TC
               relayés tels quels : l'hôte v10 les tient. POMPPC_GL_TEX13=0
               revient au refus (repli sur Apple). */
            G.tex13 = G.v10 && (G.q.caps & QGPU_CAP_GL14) &&
                      !(getenv("POMPPC_GL_TEX13") && getenv("POMPPC_GL_TEX13")[0] == '0');
            /* OpenGL 1.4 (docs/re/opengl-1.4.md) : biais de LOD de texture et
               d'unité, textures de profondeur et comparaison, GL_COLOR_SUM.
               POMPPC_GL_TEX14=0 revient au comportement 1.3. */
            G.tex14 = G.v10 && (G.q.caps & QGPU_CAP_GL14) &&
                      !(getenv("POMPPC_GL_TEX14") && getenv("POMPPC_GL_TEX14")[0] == '0');
            /* Crossbar (OpenGL 1.4) : protocole v12. Le rendu d'Apple se trompe
               dès qu'une source croisée entre dans une opération (scène tex14). */
            G.xbar = G.q.version >= 12 && (G.q.caps & QGPU_CAP_GL14) &&
                     !(getenv("POMPPC_GL_XBAR") && getenv("POMPPC_GL_XBAR")[0] == '0');
            G.combine3 = G.q.version >= 22 && (G.q.caps & QGPU_CAP_COMBINE3) &&
                         !(getenv("POMPPC_GL_COMBINE3") && getenv("POMPPC_GL_COMBINE3")[0] == '0');
            G.scanout = G.q.version >= 13 && (G.q.caps & QGPU_CAP_SCANOUT) &&
                        !(getenv("POMPPC_GL_PRESENT") &&
                          getenv("POMPPC_GL_PRESENT")[0] == '0');
            G.pixops = G.q.version >= 13 &&
                       !(getenv("POMPPC_GL_PIXEL") &&
                         getenv("POMPPC_GL_PIXEL")[0] == '0');
            G.hostbuf = G.q.version >= 14 &&
                        !(getenv("POMPPC_GL_VBO") &&
                          getenv("POMPPC_GL_VBO")[0] == '0');
            G.v15 = G.q.version >= 15 &&
                    !(getenv("POMPPC_GL_XFER16") &&
                      getenv("POMPPC_GL_XFER16")[0] == '0');
            /* v16 : programmes ARB — seulement avec le chemin brut (c'est lui
               qui porte les attributs génériques et les clés) et si l'hôte
               compile (QGPU_CAP_PROGRAMS). POMPPC_GL_PROG=0 revient à
               l'émulation par GLEngine (repli sur Apple pour ces dessins). */
            G.prog = G.v7 && G.q.version >= 16 && (G.q.caps & QGPU_CAP_PROGRAMS) &&
                     !(getenv("POMPPC_GL_PROG") && getenv("POMPPC_GL_PROG")[0] == '0');
            /* v21 : programmes GLSL (DarkPlaces) — sur la machinerie des
               programmes ARB (génériques, descripteur), et seulement si l'hôte
               les tient. POMPPC_GL_GLSL=0 revient au refus d'avant (rendu
               d'Apple, sans GL_ARB_fragment_shader). */
            G.glsl = G.prog && G.q.version >= 21 && (G.q.caps & QGPU_CAP_GLSL) &&
                     !(getenv("POMPPC_GL_GLSL") && getenv("POMPPC_GL_GLSL")[0] == '0');
            G.arb16 = G.prog && (G.q.caps & QGPU_CAP_ARB16);
            G.img_units = (G.glsl || G.arb16) ? IMG_UNITS : G.units;
            /* Transmission paresseuse des gldUpdateDispatch au GLDriver
               d'Apple (docs/re/dispatch-paresseux.md) : POMPPC_GL_LAZYAPPLE=1
               l'allume, =0 l'éteint ; sans la variable, LAZY_DEFAULT. */
            {
                const char *lz = getenv("POMPPC_GL_LAZYAPPLE");
                G.lazy = lz && lz[0] ? lz[0] != '0' : LAZY_DEFAULT;
            }
            /* Lot 0 du verdict unique (TODO.md §2) : compteurs de dispatch et
               de dessin, motifs du bloc de changements, verdicts comparés,
               notés toutes les 500 images (lignes COUNT). Éteint, il ne coûte
               qu'un test d'entier par dispatch et par dessin. */
            {
                const char *cn = getenv("POMPPC_GL_COUNT");
                G.count = cn && cn[0] && cn[0] != '0';
            }
            /* Lot 2 du verdict unique : le dessin reprend le verdict du
               dispatch si la clé (vd_key_of) n'a pas bougé. POMPPC_GL_VERDICT=0
               le recalcule à chaque dessin, comme avant ; VERDICTCHECK=1 le
               recalcule quand même et note chaque écart (lignes VERDICT). */
            {
                const char *e = getenv("POMPPC_GL_VERDICT");
                G.verdict = !(e && e[0] == '0');
                e = getenv("POMPPC_GL_VERDICTCHECK");
                G.vcheck = e && e[0] && e[0] != '0';
                /* Lot 3 : le dispatch rend le verdict gardé sans le recalculer
                   quand le bloc de changements ne porte que des bits neutres
                   (wl_neutral, relevé R4 : docs/re/bloc-changements-r4.md).
                   POMPPC_GL_WHITELIST=0 recalcule à chaque dispatch. */
                e = getenv("POMPPC_GL_WHITELIST");
                G.wl = G.verdict && (e && e[0] ? e[0] != '0' : WL_DEFAULT);
                /* Mémoire des unités (26/09) : texturing_on, geom_texture_ok,
                   texture_unit_ok et geom_format lisent le relevé des unités
                   fait une fois par verdict (us_get) au lieu de relire la
                   table de GLEngine unité par unité, geom_format en N².
                   POMPPC_GL_TEXMEMO=0 relit comme avant. */
                e = getenv("POMPPC_GL_TEXMEMO");
                G.texmemo = e && e[0] ? e[0] != '0' : TEXMEMO_DEFAULT;
                /* Lot 4 : compute_state sauté quand le bloc de changements ne
                   porte, depuis le dernier calcul, que des bits d'état qu'il
                   ne lit pas (st_neutral, relevé R5 :
                   docs/re/verdict-lots-4-5.md §3). STATECHECK=1
                   calcule quand même et note les écarts (lignes STATE). */
                e = getenv("POMPPC_GL_STSKIP");
                G.stskip = e && e[0] ? e[0] != '0' : STSKIP_DEFAULT;
                e = getenv("POMPPC_GL_STATECHECK");
                G.stcheck = e && e[0] && e[0] != '0';
                /* 07/10 : bloc de changements +0x0c bit 0x10000000 (« T&L
                   perdu », _gleForceToSoftwareTCL) honoré : ce dispatch rend
                   le pilote sans T&L (geom_dispatch_locked). =0 : comme avant. */
                e = getenv("POMPPC_GL_TCLLOST");
                G.tcllost = e && e[0] ? e[0] != '0' : 1;
                /* A4 (30/09) : bloc d'état — au lieu de compute_state et du
                   différentiel, les fenêtres brutes de l'état de GLEngine
                   partent dans STATE_BLOCK et le device en tire les clés
                   (docs/protocole-v23-etat.md). Seulement si le device
                   l'annonce. Sous STATECHECK=1, le vecteur de compute_state
                   est joint : le device compte les écarts (journal de QEMU)
                   et pose le vecteur de l'invité. Les sondes NOCULL, FLIPFACE
                   et GLYPHTEST retouchent le vecteur : elles gardent
                   l'ancienne voie. Allumé par défaut (STATEBLK_DEFAULT) ;
                   POMPPC_GL_STATEBLK=0 l'éteint. */
                e = getenv("POMPPC_GL_STATEBLK");
                G.stblk = (e && e[0] ? e[0] != '0' : STATEBLK_DEFAULT) &&
                          (G.q.caps & QGPU_CAP_STATE_BLOCK) &&
                          !getenv("POMPPC_GL_NOCULL") && !getenv("POMPPC_GL_FLIPFACE") &&
                          !getenv("POMPPC_GL_GLYPHTEST");
                e = getenv("POMPPC_GL_STPATCH");
                G.stpatch = G.stblk && e && e[0] && e[0] != '0' ?
                            (e[0] == '2' ? 2 : 1) : 0;
                /* =2 : la voie complète reste envoyée, avec son vecteur de
                   contrôle ; les deltas qu'on aurait envoyés sont comparés
                   aux clés froides exactes tenues dans p->st. */
                G.stblk_check = G.stblk && (G.stcheck || G.stpatch == 2);
                /* 30/09 : glUniform (Nexuiz GLSL, 154 298 dispatches
                   recalculés sur 173 572) — le bit +0x0c 0x04000000 ne fait
                   plus recalculer ; ce qu'il peut changer au verdict (unités
                   échantillonnées, programme courant, étages, relecture de
                   liaison) est dans la clé (vd_key_of). POMPPC_GL_WLUNIF=0 :
                   comme avant. */
                e = getenv("POMPPC_GL_WLUNIF");
                G.wlunif = e && e[0] ? e[0] != '0' : WLUNIF_DEFAULT;
                /* Relevé R4 : POMPPC_GL_BLOCKDUMP=a[:n] écrit sur stderr le
                   bloc de chaque dispatch (mots non nuls) et chaque dessin
                   des images [a, a+n) (n = 1 par défaut). */
                e = getenv("POMPPC_GL_BLOCKDUMP");
                if (e && *e) {
                    char *end;
                    G.bd_on = 1;
                    G.bd_a = strtoul(e, &end, 0);
                    G.bd_n = *end == ':' ? strtoul(end + 1, 0, 0) : 1;
                }
            }
            /* Génériques à taille déclarée (clé QGPU_SK_GEN_SIZES) : le chemin
               tableaux envoie chaque générique à la taille de son tableau
               (DOOM 3 / Prey : génériques en 11 mots au lieu de 16). Seulement si
               le device l'annonce — un device qui ne le sait pas refuserait
               la clé. POMPPC_GL_GENSIZES=0 revient aux 4 flottants. */
            G.gensizes = G.prog && (G.q.caps & QGPU_CAP_GEN_SIZES) &&
                         !(getenv("POMPPC_GL_GENSIZES") &&
                           getenv("POMPPC_GL_GENSIZES")[0] == '0');
            /* v18 : DRAW_NATIVE — les tableaux adossés à des VBO partent tels
               quels (miroirs bruts sur l'hôte), sans empaquetage. Il lui faut
               les tampons hôte v14 et le chemin brut. POMPPC_GL_NATIVE=0
               revient à l'empaquetage. */
            G.native = G.hostbuf && G.v7 && (G.q.caps & QGPU_CAP_NATIVE) &&
                       !(getenv("POMPPC_GL_NATIVE") &&
                         getenv("POMPPC_GL_NATIVE")[0] == '0');
            G.native_range = !(getenv("POMPPC_GL_NATIVE_RANGE") &&
                               getenv("POMPPC_GL_NATIVE_RANGE")[0] == '0');
            /* A4, volet géométrie : le tri des sommets fous de Begin/End
               (raw_fix_nan, 12,8 % du fil de Nexuiz ARB) fait par l'hôte.
               Allumé par défaut s'il est annoncé (A/B d'intégration du 30/09) ;
               POMPPC_GL_RAWSANE=0 l'éteint. */
            G.rawsane = G.v7 && (G.q.caps & QGPU_CAP_GEOM_HOST) &&
                        !(getenv("POMPPC_GL_RAWSANE") && getenv("POMPPC_GL_RAWSANE")[0] == '0');
            /* A4 : les tableaux CLIENTS qui arrivent à RenderVertexArray (plage
               VAR, mélange VBO/client) partent aux octets de l'application en
               DRAW_NATIVE (l'hôte convertit) au lieu de l'empaquetage.
               Allumé par défaut s'il est annoncé ; POMPPC_GL_NATSHM=0 l'éteint. */
            G.natshm = G.native && (G.q.caps & QGPU_CAP_GEOM_HOST) &&
                       !(getenv("POMPPC_GL_NATSHM") && getenv("POMPPC_GL_NATSHM")[0] == '0');
            /* 03/10, étape 3 (docs/d3-plugin-x86.md). Aucun ne change le
               protocole ; 0 = comme avant, au bit près. */
            {
                const char *e;
                e = getenv("POMPPC_GL_IDXLAZY");
                G.idxlazy = G.native ? (e && e[0] ? (int)(e[0] - '0') : IDXLAZY_DEFAULT) : 0;
                if (G.idxlazy < 0 || G.idxlazy > 2)
                    G.idxlazy = 1;
                e = getenv("POMPPC_GL_IDXVEC");
                G.idxvec = e && e[0] ? (int)(e[0] - '0') : IDXVEC_DEFAULT;
                if (G.idxvec < 0 || G.idxvec > 2)
                    G.idxvec = 1;
                if (G.idxvec && !pomppc_vec_available()) {
                    gl_note("IDXVEC : pas d'unité AltiVec annoncée (hw.vectorunit) : "
                            "balayage scalaire\n");
                    G.idxvec = 0;
                }
                e = getenv("POMPPC_GL_DISPONE");
                G.dispone = e && e[0] ? e[0] != '0' : DISPONE_DEFAULT;
                /* R5 (14/10) : pagination des textures sous le plafond
                   mémoire de l'hôte (tex_make_room). =0 : l'ancien repli
                   « objet refusé → Apple pendant NOMEM_BACKOFF images ». */
                e = getenv("POMPPC_GL_TEXPAGE");
                G.texpage = e && e[0] ? e[0] != '0' : 1;
                e = getenv("POMPPC_GL_UNITVD");
                G.unitvd = (e && e[0] ? e[0] != '0' : UNITVD_DEFAULT) &&
                           G.verdict && G.wl && G.texmemo;
                /* 23/10 (docs/plugin-allegement.md §7) */
                e = getenv("POMPPC_GL_UVWIDE");
                G.uvwide = G.unitvd ? (e && e[0] ? (int)(e[0] - '0') : UVWIDE_DEFAULT) : 0;
                if (G.uvwide < 0 || G.uvwide > 2)
                    G.uvwide = 0;
                /* 01/11 (docs/plugin-allegement.md §8) */
                e = getenv("POMPPC_GL_PACKBITS");
                G.packbits = e && e[0] ? e[0] != '0' : PACKBITS_DEFAULT;
                /* 21/10 (docs/d3-plugin-x86.md §10) */
                e = getenv("POMPPC_GL_DISPFAST");
                G.dispfast = G.verdict ? (e && e[0] ? (int)(e[0] - '0') : DISPFAST_DEFAULT) : 0;
                if (G.dispfast < 0 || G.dispfast > 2)
                    G.dispfast = 0;
                e = getenv("POMPPC_GL_PROGMEMO");
                G.progmemo = e && e[0] ? e[0] != '0' : PROGMEMO_DEFAULT;
                e = getenv("POMPPC_GL_MTXDIRTY");
                G.mtxdirty = e && e[0] ? (int)(e[0] - '0') : MTXDIRTY_DEFAULT;
                if (G.mtxdirty < 0 || G.mtxdirty > 2)
                    G.mtxdirty = 0;
                e = getenv("POMPPC_GL_DISPLOCK");
                G.displock = e && e[0] ? e[0] != '0' : DISPLOCK_DEFAULT;
                e = getenv("POMPPC_GL_STUNIT");
                G.stunit = e && e[0] ? (int)(e[0] - '0') : STUNIT_DEFAULT;
                if (G.stunit < 0 || G.stunit > 2)
                    G.stunit = 0;
                /* 22/10 (docs/plugin-allegement.md §3) */
                e = getenv("POMPPC_GL_BEGINVD");
                G.beginvd = G.verdict ? (e && e[0] ? (int)(e[0] - '0') : BEGINVD_DEFAULT) : 0;
                if (G.beginvd < 0 || G.beginvd > 2)
                    G.beginvd = 0;
                e = getenv("POMPPC_GL_LIGHTDIRTY");
                G.lightdirty = e && e[0] ? (int)(e[0] - '0') : LIGHTDIRTY_DEFAULT;
                if (G.lightdirty < 0 || G.lightdirty > 2)
                    G.lightdirty = 0;
            }
            G.pixtex = -1;
            G.pixtex_w = G.pixtex_h = 0;
            /* 3e passe : numéros de soumission (perte ciblée) à partir de 1 —
               0 veut dire « tout » pour invalidate_mirrors_from. Et la ligne
               de base de QGPU_REG_NOMEM lue MAINTENANT : lue au premier refus,
               elle comptait déjà les refus de ce lot-là (d = 0), et les
               autres textures refusées du lot n'étaient jamais renvoyées. */
            G.sub_seq = 1;
            nomem_poll();
            G.buf_base = G.q.buf_base;       /* v19 : plages lues dans le device */
            G.query_base = G.q.query_base;
            /* Seulement si le bilan est demandé : un atexit pointe dans NOTRE
               code, et GLEngine peut décharger le plugin (NSUnLinkModule) avant
               la fin du processus — le bilan est alors écrit par
               pomppc_backend_fini, et le processus planterait à sa sortie. */
            if (getenv("POMPPC_GL_STATS"))
                atexit(on_exit_stats);
        } else {
            G.state = -1;
        }
        if (G.state > 0) {
            gl_note("plugin " POMPPC_PLUGIN_REV " qgpu v%lu caps 0x%lx v10=%d lazyapple=%d "
                    "native=%d (plages %d) count=%d verdict=%d verdictcheck=%d whitelist=%d "
                    "texmemo=%d stskip=%d statecheck=%d wlunif=%d stateblk=%d "
                    "rawsane=%d natshm=%d idxlazy=%d idxvec=%d dispone=%d unitvd=%d texpage=%d "
                    "zones=%d (flux %lu Kio) dispfast=%d progmemo=%d mtxdirty=%d stunit=%d "
                    "displock=%d hotinline=%d uvwide=%d packbits=%d stpatch=%d\n",
                    G.q.version, G.q.caps, G.v10, G.lazy, G.native, G.native_range,
                    G.count, G.verdict, G.vcheck, G.wl, G.texmemo, G.stskip, G.stcheck,
                    G.wlunif, G.stblk + G.stblk_check, G.rawsane, G.natshm,
                    G.idxlazy, G.idxvec, G.dispone, G.unitvd, G.texpage,
                    G.zones, G.zl_cmd_bytes >> 10, G.dispfast, G.progmemo, G.mtxdirty,
                    G.stunit, G.displock, HOTINLINE_DEFAULT, G.uvwide, G.packbits, G.stpatch);
            /* 21/10 : adresse d'un symbole exporté, pour nommer les blocs d'un
               profil d'instructions (greffon TCG hotblocks, tools/re/hotplug.py) */
            gl_note("plugin : pomppc_geom_dispatch à 0x%08lx\n",
                    (unsigned long)&pomppc_geom_dispatch);
            pomppc_log("POMPPC: qgpu actif (tranche %lu à 0x%lx, %lu Mio, v%lu, caps 0x%lx,"
                       " chemin brut %s, pipeline fixe v8 %s, textures %s, soumission %s%s%s%s%s%s%s%s%s)\n",
                       G.q.index, G.q.base, G.q.size >> 20, G.q.version, G.q.caps,
                       G.v7 ? "actif" : "coupé", G.v8 ? "actif" : "coupé",
                       G.v10 ? "converties par l'hôte" : "converties ici",
                       G.async ? "asynchrone (2 moitiés)" : "synchrone",
                       G.async ? "" : " : ", G.async ? "" : G.async_why,
                       G.scanout ? ", présentation hôte" : "",
                       G.pixops ? ", pixels hôte" : "",
                       G.hostbuf ? ", VBO hôte" : "",
                       G.v15 ? ", host 16-bit xfer" : "",
                       G.gensizes ? ", génériques à taille déclarée" : "",
                       G.native ? ", VBO bruts (DRAW_NATIVE)" : "");
        } else
            pomppc_log("POMPPC: accélération désactivée : %s\n", why);
    }
    pthread_mutex_unlock(&G.mu);
}

/* ───────────────────────────── flux de commandes ───────────────────────────── */


static void close_run(void)
{
    if (G.run_ctx && G.run_count) {
        unsigned long *c = G.cmd + G.ncmd;
        static const unsigned long ops[RK_COUNT] = {
            QGPU_OP_DRAW_TRIANGLES, QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_OP_DRAW_TRIANGLES_TEX2,
            QGPU_OP_DRAW_LINES, QGPU_OP_DRAW_POINTS,
            QGPU_OP_DRAW_TRIANGLES_TEXN, QGPU_OP_DRAW_TRIANGLES_TEXN,
            QGPU_OP_DRAW_TRIANGLES_SEC, QGPU_OP_DRAW_TRIANGLES_SEC, QGPU_OP_DRAW_TRIANGLES_SEC,
            QGPU_OP_DRAW_TRIANGLES_SEC, QGPU_OP_DRAW_TRIANGLES_SEC,
        };
        int n = rk_units[G.run_kind], wide = n >= 3 || RK_IS_SEC(G.run_kind);
        c[0] = QGPU_CMD_HDR(ops[G.run_kind], wide ? QGPU_LEN_DRAW_N : QGPU_LEN_DRAW);
        c[1] = G.run_count;
        c[2] = G.base + VTX_OFF + G.run_start;
        if (wide) {
            c[3] = n;                   /* TEXN, SEC (v11) : nombre d'unités */
            G.ncmd += QGPU_LEN_DRAW_N;
        } else {
            G.ncmd += QGPU_LEN_DRAW;
        }
    }
    G.run_ctx = 0;
    G.run_count = 0;
}

/* Ferme la série DRAW_RAW en cours (chemin brut) : la commande n'est écrite
 * qu'ici, pour pouvoir fusionner les EndPrimitiveBuffer contigus. La place est
 * garantie par la marge de reserve(). */
static void geom_check(const char *where, PCtx *p, unsigned long mode, unsigned long n,
                       unsigned long words, unsigned long off, unsigned long extra);
static void va_probe(PCtx *p, const unsigned char *V, unsigned long fmt,
                     const char *tag, int bad);
static void close_raw(void)
{
    /* A4 (POMPPC_GL_RAWSANE) : le tri des sommets fous passe à l'hôte
       (DRAW_RAW_SANE) — raw_fix_nan ne relit plus chaque mot sur le G4. */
    if (G.raw_ctx && G.raw_count && (G.rawsane || raw_fix_nan())) {
        unsigned long *c;
        /* Un vidage a pu survenir entre l'ouverture de la série et ici :
           geom_begin vide le flux APRÈS avoir envoyé l'état, quand la place des
           sommets manque. Le flux est alors neuf et plus aucun contexte n'y est
           lié — sans ce CTX_BIND, le DRAW_RAW serait la première commande d'une
           soumission et l'hôte répondrait QGPU_ST_NO_CTX (le device est
           mono-contexte courant : chaque soumission commence par un CTX_BIND). */
        if (G.bound != G.raw_ctx) {
            c = G.cmd + G.ncmd;
            c[0] = QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX);
            c[1] = G.raw_ctx->qctx;
            G.ncmd += QGPU_LEN_CTX;
            G.bound = G.raw_ctx;
        }
        c = G.cmd + G.ncmd;
        geom_check("Send", G.raw_ctx, G.raw_mode, (G.raw_vend - G.raw_start) / (G.raw_words * 4),
                   G.raw_words, G.raw_start, (G.raw_lots << 16) | (G.raw_fmt & 0xffff));
        {   /* 23/09/2026 : savoir de quel chemin viennent les DRAW_RAW d'un
               vidage (Begin/End ici, tableaux dans emit_draw_client) */
            static unsigned long said, said_big, said_gen;
            unsigned long nv = (G.raw_vend - G.raw_start) / (G.raw_words * 4);
            /* v16 : aussi les premiers lots à génériques 3/4 (Colin McRae en
               course : sommets reçus aux valeurs courantes) */
            int gen34 = (G.raw_fmt & (QGPU_VF_GEN(3) | QGPU_VF_GEN(4))) != 0;
            if (said < 3 || (nv >= 200 && said_big < 6) || (gen34 && said_gen < 4)) {
                const float *v0 = (const float *)(G.win + VTX_OFF + G.raw_start);
                unsigned char *g = gls(G.raw_ctx);
                const unsigned char *V = g ? (const unsigned char *)GLD_U32(g, GS_VAO) : 0;
                said++;
                if (nv >= 200)
                    said_big++;
                if (gen34)
                    said_gen++;
                gl_note("DRAW_RAW Begin/End #%lu image %lu : mode %lu n %lu fmt %lx mots %lu v0 %g %g %g %g v1 %g %g %g %g\n",
                        said, G.n_frames, G.raw_mode, G.raw_count, G.raw_fmt, G.raw_words,
                        v0[0], v0[1], v0[2], v0[3],
                        nv > 1 ? v0[G.raw_words] : 0.0f, nv > 1 ? v0[G.raw_words + 1] : 0.0f,
                        nv > 1 ? v0[G.raw_words + 2] : 0.0f, nv > 1 ? v0[G.raw_words + 3] : 0.0f);
                /* le descripteur de tableaux de GLEngine à cet instant : ce sont
                   ces tableaux qu'il déroule dans notre tampon */
                if (V)
                    va_probe(G.raw_ctx, V, G.raw_fmt, nv >= 200 ? "Begin/End grand lot" : "Begin/End", -1);
                /* v16 : pointeurs résolus de GLEngine (GC_VA_PTRS) pour les
                   emplacements 0..3 et 16..19, et les 8 premiers mots des
                   sommets 0 et 1 tels qu'écrits — à comparer entre gltest
                   (juste) et Colin McRae (valeurs courantes) */
                if (gen34) {
                    unsigned char *gc = gctx_of(G.raw_ctx);
                    const unsigned long *w0 = (const unsigned long *)v0;
                    int q;
                    if (gc) {
                        gl_note("  VA_PTRS :");
                        for (q = 0; q < 4; q++) gl_note(" [%d]=%08lx", q, GLD_U32(gc, GC_VA_PTRS + 4 * q));
                        for (q = 16; q < 20; q++) gl_note(" [%d]=%08lx", q, GLD_U32(gc, GC_VA_PTRS + 4 * q));
                        gl_note(" | gctx+0x4e1c=%08lx stride=%u desc=%08lx\n", GLD_U32(gc, 0x4e1c),
                                GLD_U16(gc, 0x4880), GLD_U32(gc, 0x48d0));   /* GC_VTX_STRIDE, GC_VTX_DESC, définis plus bas */
                    }
                    if (V)
                        gl_note("  V+0x300..0x33c : %08lx %08lx %08lx %08lx | %08lx %08lx %08lx %08lx | %08lx %08lx %08lx %08lx | %08lx %08lx %08lx %08lx\n",
                                GLD_U32(V, 0x300), GLD_U32(V, 0x304), GLD_U32(V, 0x308), GLD_U32(V, 0x30c),
                                GLD_U32(V, 0x310), GLD_U32(V, 0x314), GLD_U32(V, 0x318), GLD_U32(V, 0x31c),
                                GLD_U32(V, 0x320), GLD_U32(V, 0x324), GLD_U32(V, 0x328), GLD_U32(V, 0x32c),
                                GLD_U32(V, 0x330), GLD_U32(V, 0x334), GLD_U32(V, 0x338), GLD_U32(V, 0x33c));
                    if (V) {
                        /* la MÉMOIRE des tableaux génériques 0 et 1 à cet instant (sommet 0) */
                        const unsigned char *g0 = (const unsigned char *)GLD_U32(VA_SLOT(V, 16), 0);
                        const unsigned char *g1 = (const unsigned char *)GLD_U32(VA_SLOT(V, 17), 0);
                        if (g0 && g1)
                            gl_note("  tableau gen0 @%p : %08lx %08lx %08lx  gen1 @%p : %08lx %08lx %08lx (pas %lu)\n",
                                    (const void *)g0, ((const unsigned long *)g0)[0], ((const unsigned long *)g0)[1],
                                    ((const unsigned long *)g0)[2], (const void *)g1, ((const unsigned long *)g1)[0],
                                    ((const unsigned long *)g1)[1], ((const unsigned long *)g1)[2],
                                    GLD_U32(VA_SLOT(V, 16), 4));
                    }
                    gl_note("  mots v0 :");
                    for (q = 0; q < 8 && q < (int)G.raw_words; q++) gl_note(" %08lx", w0[q]);
                    gl_note(" | v1 :");
                    for (q = 0; q < 8 && q < (int)G.raw_words && nv > 1; q++) gl_note(" %08lx", w0[G.raw_words + q]);
                    gl_note("\n");
                }
                else
                    gl_note("  (pas de descripteur VAO)\n");
            }
        }
        c[0] = G.rawsane ? QGPU_CMD_HDR(QGPU_OP_DRAW_RAW_SANE, QGPU_LEN_DRAW_RAW_SANE)
                         : QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW);
        c[1] = G.raw_mode;
        c[2] = G.raw_count;             /* sommets, ou INDICES si la série est indexée */
        c[3] = G.base + VTX_OFF + G.raw_start;
        c[4] = 0;                       /* pas serré : le format donne le pas */
        c[5] = G.raw_fmt;
        c[6] = G.raw_idx ? G.base + G.raw_idx : 0;
        c[7] = G.raw_idx ? QGPU_IDX_U16 : QGPU_IDX_NONE;
        c[8] = 0;                       /* premier : toujours 0, et le cœur l'exige
                                           quand des indices sont donnés */
        /* nverts : le cœur valide les indices contre lui, et relit tout le
           tableau. C'est l'étendue des sommets de la série, pas le nombre
           d'indices — les deux coïncident quand la série n'est pas indexée. */
        c[9] = (G.raw_vend - G.raw_start) / (G.raw_words * 4);
        if (G.rawsane) {
            /* S3 : sous programme de sommets, w = 0 n'est pas fou */
            c[10] = (G.prog && G.raw_ctx->vp_on) ? QGPU_RAWS_KEEP_W0 : 0;
            G.ncmd += QGPU_LEN_DRAW_RAW_SANE;
            G.n_rawsane++;
        } else {
            G.ncmd += QGPU_LEN_DRAW_RAW;
        }
        G.n_rawdraws++;
        if (G.raw_lots > 1)
            G.n_rawmerged += G.raw_lots - 1;
    }
    G.raw_ctx = 0;
    G.raw_count = 0;
    G.raw_idx = 0;
    G.raw_nidx = 0;
    G.raw_lots = 0;
}

/* L1 : abandonne les séries ouvertes sans rien écrire (hôte muet). */
static void close_run_drop(void)
{
    G.run_ctx = 0;
    G.run_count = 0;
    G.raw_ctx = 0;
    G.raw_count = 0;
    G.raw_idx = 0;
    G.raw_nidx = 0;
    G.raw_lots = 0;
}

/* Réserve `words` mots de flux pour le contexte p (CTX_BIND inclus au besoin).
   La marge couvre ce que close_run et close_raw peuvent encore écrire, leurs
   CTX_BIND compris (4 mots : deux liaisons possibles). */
static unsigned long *reserve(PCtx *p, unsigned long words)
{
    unsigned long *c;
    /* ≥ 3 fils : même règle qu'arena_alloc — la place se constate verrou
       tenu, sans attente en cours ; aucun relâchement entre elle et l'écriture.
       Après stream_dead, G.cmd est le tampon privé : on y écrit dans le vide. */
    for (;;) {
        stream_ready();                 /* F9 : G.cmd/G.ncmd relus après */
        close_run();
        close_raw();
        if (G.dead) {
            if (G.ncmd + words + 4 > CMD_WORDS)
                G.ncmd = 0;
            break;
        }
        if (G.ncmd + words + 4 + QGPU_LEN_DRAW_N + QGPU_LEN_DRAW_RAW_BUF <= CMD_WORDS)
            break;
        flush();
    }
    if (G.bound != p) {
        c = G.cmd + G.ncmd;
        c[0] = QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX);
        c[1] = p->qctx;
        G.ncmd += QGPU_LEN_CTX;
        G.bound = p;
    }
    c = G.cmd + G.ncmd;
    G.ncmd += words;
    return c;
}

/* Réserve n octets d'arène (alignés sur 4) ET la place de flux de la commande
 * qui les désignera ; peut vider le flux. 0 = impossible.
 *
 * La place de flux est réservée ICI, et c'est essentiel : tous les appelants
 * font « arena_alloc puis reserve », et si reserve vidait le flux entre les
 * deux, la commande partirait dans une soumission — depuis la v9, dans une
 * MOITIÉ — différente de la mémoire qu'elle désigne. L'hôte lirait alors une
 * arène qu'on est déjà en train de réécrire. */
/* L'arène pourrait-elle contenir n octets, même VIDE ? Non = ce n'est pas un
 * manque de place passager mais la limite de la moitié (6 Mio : au-delà de
 * 1280×1024 en 32 bits). La distinction compte pour P16 : sur un refus
 * PASSAGER il faut réessayer — et surtout ne pas se déclarer synchronisé —,
 * mais sur une limite DÉFINITIVE réessayer coûterait un vidage par dessin. */
static int arena_fits(unsigned long n)
{
    return ARENA_OFF + ((n + 3) & ~3UL) <= G.half;
}

static long arena_alloc(unsigned long n, unsigned long *off)
{
    n = (n + 3) & ~3UL;
    if (ARENA_OFF + n > G.half)
        return 0;
    /* ≥ 3 fils : on reteste APRÈS le vidage, flux à nous. flush() rend la
       main avec G.halt nul (wait_half_ex n'admet qu'un attendant), mais
       stream_ready() peut encore dormir et laisser d'autres fils remplir la
       moitié : la place n'est acquise que si le test passe verrou tenu, sans
       attente en cours — et alors le reserve() de l'appelant ne relâche plus
       G.mu avant d'écrire sa commande. */
    for (;;) {
        stream_ready();                 /* F9 : G.arena/G.hb relus après */
        if (G.dead)                     /* L1 : l'arène n'est plus à nous */
            return 0;
        if (ARENA_OFF + G.arena + n <= G.half && G.h[G.cur].npost < MAX_POST &&
            G.ncmd + ARENA_CMD_ROOM <= CMD_WORDS)
            break;
        flush();
    }
    /* ABSOLU dans la tranche : une copie différée peut survivre au changement
       de moitié, et se relit alors par G.q.win + off. */
    *off = G.hb + ARENA_OFF + G.arena;
    G.arena += n;
    return 1;
}

/* P9 — L'HÔTE FAIT `break` SUR LE PREMIER REFUS (H4) : tout ce qui SUIT la
 * commande fautive dans la soumission est perdu — SET_STATE, SET_MATRIX,
 * TEX_IMAGE3, CTX_BIND, tout. Nos miroirs (« ce que l'hôte a déjà ») décrivent
 * alors un état que l'hôte n'a jamais reçu, et l'image reste fausse
 * DURABLEMENT : c'est le `TEX_DESTROY BAD_ARG` de la sortie d'UT2004
 * (docs/re/ut2004-demo.md). On les invalide donc TOUS, dans les trois branches
 * qui gardent l'accélération. Coût : une image entière d'état renvoyé.
 *
 * 3e passe (bug hunt du 29/09) — PERTE CIBLÉE. Tout remettre à zéro à chaque
 * mouvement d'ERRORS (le compteur est global : sondes refusées, NO_MEM, ménage
 * d'un autre client) retéléversait TOUTES les textures, resondait TOUS les
 * programmes, et surtout effaçait les textures dont l'image n'existe que sur
 * l'hôte (cibles de COPY_TEX, textures de surface) : reflet de la carrosserie
 * de Colin McRae, rendu une fois au chargement, perdu jusqu'à la fin de la
 * course. `from` borne ce qui a pu être perdu : les soumissions de numéro
 * ≥ from. L'état par contexte (matrices, liaisons…) repart toujours — il est
 * petit ; l'image d'une texture et le miroir brut d'un tampon ne repartent que
 * s'ils ont été portés par une soumission ≥ from ; le texte d'un programme ne
 * repart qu'en remise à zéro TOTALE (from == 0 : vidage autonome) — il part
 * toujours par une sonde synchrone dont le verdict est exact. */
static void invalidate_mirrors_from(unsigned long from)
{
    PCtx *p;
    PTex *t;

    for (p = G.list; p; p = p->next) {
        p->st_valid = 0;
        p->stp_valid = 0;
        p->stp_gen++;
        p->g_sent = 0;
        p->md_bits = ~0UL;              /* 21/10 (MTXDIRTY) : tout à comparer */
        p->md_tex = 0xffUL;
        p->md_light = 0xffUL;           /* 22/10 (LIGHTDIRTY) */
        p->c_pstip_valid = 0;
        p->c_lmask = 0;
        memset(p->c_mtx, 0, sizeof(p->c_mtx));
        memset(p->c_vp, 0, sizeof(p->c_vp));
        memset(p->c_dr, 0, sizeof(p->c_dr));
        memset(p->c_light, 0, sizeof(p->c_light));
        memset(p->c_mat, 0, sizeof(p->c_mat));
        memset(p->c_lm, 0, sizeof(p->c_lm));
        memset(p->c_tg, 0, sizeof(p->c_tg));
        memset(p->c_tg_on, 0, sizeof(p->c_tg_on));
        memset(p->c_clip, 0, sizeof(p->c_clip));
        memset(p->c_cur, 0, sizeof(p->c_cur));
        memset(p->c_curtex, 0, sizeof(p->c_curtex));
        memset(p->c_pstip, 0, sizeof(p->c_pstip));
        /* v16 : liaisons et program.env repartent ; les objets, eux, sont
           supposés créés (comme les textures) */
        p->cur_vp = p->cur_fp = 0;
        p->glsl_cur = 0;                /* v21 : PROG_BIND GLSL à refaire */
        p->c_env_n[0] = p->c_env_n[1] = 0;
        p->c_gs_valid = 0;              /* tailles des génériques : à renvoyer */
        p->nat_cur_ok = 0;              /* v18 : valeurs courantes de DRAW_NATIVE */
    }
    /* v18 : un BUF_SUBDATA perdu laisserait un miroir brut faux pour de bon
       (on ne recopie que ce qui change) : tout est à recopier */
    buf_raw_invalidate_from(from);
    {
        int k;
        for (k = 0; k < PPROG_MAX; k++)
            if (pprog[k].ctx) {
                pprog[k].local_dirty = 1;
                /* Prey (23/09) : le texte compilé avant le vidage doit repartir
                   (PROG_STRING), sinon le rejeu natif ne connaît pas le
                   programme et jette la soumission au premier PROG_BIND. */
                if (!from) {
                    pprog[k].text_sent = 0;
                    pprog[k].len_sent = pprog[k].sum_sent = 0;
                }
            }
        /* v21 : la définition des programmes GLSL repart aussi (le rejeu crée
           le programme au premier GLSL_SOURCE), et toutes leurs valeurs */
        for (k = 0; k < GPROG_MAX; k++)
            if (gprog[k].ctx) {
                if (!from)
                    gprog[k].sent = 0;
                gprog[k].mirror_valid = 0;
            }
    }
    for (t = G.textures; t; t = t->next) {
        t->prm_valid = 0;
        t->cp_frame = 0;                /* lot 1 */
        t->hook_gen++;
        VD_BUMP();                      /* lot 2 */
        if (from && t->up_seq < from)
            continue;                   /* son image est arrivée : on la garde */
        t->surf_copied = 0;             /* v20 : SURF_TEX à refaire (vidage autonome) */
        t->dirty = 1;                   /* le TEX_IMAGE3 perdu doit repartir */
        t->lv0_sig = 0;
        t->host_only = 0;
        t->lost_gen++;
    }
    /* try_copy_pixels réutilise sa texture de travail tant que la taille ne
       change pas (COPY_TEX seul) : si son TEX_IMAGE3 est perdu, chaque
       CopyPixels suivant viserait un niveau absent — BAD_ARG en boucle. */
    G.pixtex_w = G.pixtex_h = 0;
    G.bound = 0;                        /* le CTX_BIND perdu doit repartir */
}

/* Remise à zéro TOTALE : vidage autonome et refus dont on ne sait rien. */
static void invalidate_mirrors(void)
{
    invalidate_mirrors_from(0);
}

/* 3e passe : draw_op() du cœur (qgpu-core.c) — les opcodes dont un BAD_ARG
   n'arrête PAS le flux : le lot est allé au bout, relectures comprises. */
static int plugin_draw_op(unsigned long op)
{
    return (op >= QGPU_OP_DRAW_TRIANGLES && op <= QGPU_OP_DRAW_TRIANGLES_SEC) ||
           op == QGPU_OP_DRAW_RAW || op == QGPU_OP_DRAW_RAW_BUF ||
           op == QGPU_OP_DRAW_NATIVE || op == QGPU_OP_PROG_STRING ||
           op == QGPU_OP_DRAW_RAW_SANE ||                  /* A4 */
           op == QGPU_OP_GLSL_LINK;
}

/* `seq` : numéro de la soumission refusée (synchrone : statut et pc exacts).
   Un BAD_ARG de dessin n'a rien arrêté — rien n'est perdu que ce dessin ;
   sinon, la suite de CETTE soumission l'est, et elle seule. */
static void broken_all(const char *why, long st, unsigned long pc, unsigned long seq)
{
    PCtx *p;
    unsigned long from = (st == QGPU_ST_BAD_ARG && pc < CMD_WORDS &&
                          plugin_draw_op(QGPU_CMD_OP(G.cmd[pc]))) ? seq + 1 : seq;
    gl_note("broken_all %s : statut %ld commande %lu, image %lu\n", why, st, pc, G.n_frames);
    {   /* lot 11 : la commande fautive et la tête du lot, quelle que soit la branche */
        char hb2[260]; int a2 = 0; unsigned long k2, n2 = 0;
        if (pc < CMD_WORDS) {
            n2 = QGPU_CMD_LEN(G.cmd[pc]);
            if (n2 == 0 || n2 > 16 || pc + n2 > CMD_WORDS) n2 = 1;
            for (k2 = 0; k2 < n2 && a2 < (int)sizeof(hb2) - 12; k2++)
                a2 += snprintf(hb2 + a2, sizeof(hb2) - a2, " %lx", G.cmd[pc + k2]);
        }
        a2 += snprintf(hb2 + a2, sizeof(hb2) - a2, " | tete :");
        for (k2 = 0; k2 < 12 && k2 < G.ncmd && a2 < (int)sizeof(hb2) - 12; k2++)
            a2 += snprintf(hb2 + a2, sizeof(hb2) - a2, " %lx", G.cmd[k2]);
        hb2[a2] = 0;
        gl_note("FAUTIVE pc %lu (%lu mots) :%s\n", pc, G.ncmd, hb2);
    }
    /* Q2 — un SURF_PRESENT refusé tombait dans « lot ignoré, accélération
       gardée » (BAD_ARG) ou coupait toute la 3D du processus (autre statut) ;
       dans les deux cas present_direct continuait de rendre 1 et Apple
       n'échangeait rien : ÉCRAN FIGÉ POUR TOUJOURS, statut OK, zéro message
       (c'est le symptôme de QFB=1, §8.3 Q1). On coupe la présentation hôte, et
       elle seule : le chemin normal (relecture + échange d'Apple) reprend à
       l'image suivante, et la 3D continue. */
    if (pc < CMD_WORDS && QGPU_CMD_OP(G.cmd[pc]) == QGPU_OP_SURF_PRESENT) {
        pomppc_log("POMPPC: SURF_PRESENT refusé (statut %ld, commande %lu) : "
                   "présentation hôte coupée\n", st, pc);
        fprintf(stderr, "POMPPC GL: host present rejected (status %ld), "
                "falling back to the normal swap\n", st);
        G.scanout = 0;
        invalidate_mirrors_from(from);
        return;
    }
    /* v18 : un DRAW_NATIVE refusé (ou la recopie d'un miroir brut) ne coupe
       QUE DRAW_NATIVE : les tableaux adossés à des VBO repartent par
       l'empaquetage, qui a fait ses preuves. */
    if (pc < CMD_WORDS && G.native &&
        (QGPU_CMD_OP(G.cmd[pc]) == QGPU_OP_DRAW_NATIVE ||
         QGPU_CMD_OP(G.cmd[pc]) == QGPU_OP_BUF_SUBDATA)) {
        {   /* A4 : vidage de la soumission fautive, une fois (comme DRAW_RAW) */
            static int done;
            const char *fd = getenv("POMPPC_GL_DUMPFAIL");
            if (fd && *fd && !done) {
                char fp[300];
                done = 1;
                snprintf(fp, sizeof(fp), "%s/fail-native-%06lu.bin", fd, G.n_frames);
                dump_one(fp);
                gl_note("DUMPFAIL %s : op %lx pc %lu statut %ld ncmd %lu\n",
                        fp, (unsigned long)QGPU_CMD_OP(G.cmd[pc]), pc, st, G.ncmd);
            }
        }
        pomppc_log("POMPPC: %s refusé (statut %ld, commande %lu) : DRAW_NATIVE coupé\n",
                   QGPU_CMD_OP(G.cmd[pc]) == QGPU_OP_DRAW_NATIVE ? "DRAW_NATIVE" : "BUF_SUBDATA",
                   st, pc);
        fprintf(stderr, "POMPPC GL: host rejected native draw (status %ld), "
                "back to vertex packing\n", st);
        G.native = 0;
        invalidate_mirrors_from(from);
        return;
    }
    /* Un DRAW_RAW refusé vient presque toujours d'un sommet que l'application
       a laissé indéfini (NaN, infini, coordonnée démesurée) : GLEngine les
       découpait avant de nous les donner, plus maintenant. Couper le chemin
       brut suffit — l'accélération de la rastérisation, elle, reste bonne. */
    if (pc < CMD_WORDS &&
        (QGPU_CMD_OP(G.cmd[pc]) == QGPU_OP_DRAW_RAW ||
         QGPU_CMD_OP(G.cmd[pc]) == QGPU_OP_DRAW_RAW_BUF ||
         QGPU_CMD_OP(G.cmd[pc]) == QGPU_OP_DRAW_RAW_SANE)) {
        {   /* lot 11 : vidage de la soumission fautive, une fois */
            static int done;
            const char *fd = getenv("POMPPC_GL_DUMPFAIL");
            if (fd && *fd && !done) {
                char fp[300];
                done = 1;
                snprintf(fp, sizeof(fp), "%s/fail-%06lu.bin", fd, G.n_frames);
                dump_one(fp);
                gl_note("DUMPFAIL %s : op %lx pc %lu statut %ld ncmd %lu\n",
                        fp, (unsigned long)QGPU_CMD_OP(G.cmd[pc]), pc, st, G.ncmd);
            }
        }
        pomppc_log("POMPPC: DRAW_RAW refusé (statut %ld, commande %lu) : "
                   "chemin brut coupé\n", st, pc);
        fprintf(stderr, "POMPPC GL: host rejected raw geometry "
                "(status %ld), falling back to rasterization\n", st);
        for (p = G.list; p; p = p->next)
            p->geom_lost = 1;
        G.v7 = 0;
        invalidate_mirrors_from(from);
        return;
    }
    /* Un opcode de requête refusé veut dire que l'hôte ne tient pas
       QGPU_CAP_OCCLUSION (le bit n'est pas encore publié dans QGPU_REG_CAPS,
       cf. docs/protocole-v8 §5 : on le reconnaît au statut). On coupe les
       requêtes, et rien d'autre : le dessin, lui, marche. */
    if (pc < CMD_WORDS && QGPU_CMD_OP(G.cmd[pc]) >= QGPU_OP_QUERY_BEGIN &&
        QGPU_CMD_OP(G.cmd[pc]) <= QGPU_OP_QUERY_RESULT) {
        pomppc_log("POMPPC: opcode de requête refusé (statut %ld) : "
                   "requêtes d'occlusion coupées\n", st);
        qry_off = 1;
        for (p = G.list; p; p = p->next)
            p->q_open = -1;
        invalidate_mirrors_from(from);
        return;
    }
    {   /* Dire QUELLE commande, avec ses arguments : sans cela un refus coûte
           un aller-retour dans l'invité pour deviner. */
        unsigned long k, n = 0, op = 0;
        char buf[160];
        int at = 0;
        if (pc < CMD_WORDS) {
            op = QGPU_CMD_OP(G.cmd[pc]);
            n = QGPU_CMD_LEN(G.cmd[pc]);
            if (n == 0 || n > 16 || pc + n > CMD_WORDS)
                n = 1;
        }
        for (k = 0; k < n && at < (int)sizeof(buf) - 10; k++)
            at += snprintf(buf + at, sizeof(buf) - at, " %lx", G.cmd[pc + k]);
        buf[at] = 0;
        pomppc_log("POMPPC: commande fautive (op %lx) :%s\n", op, buf);
        {   /* lot 11 : tête du lot fautif, pour voir ce qui précède */
            char hb2[200]; int a2 = 0; unsigned long k2;
            for (k2 = 0; k2 < 20 && k2 < G.ncmd && a2 < (int)sizeof(hb2) - 12; k2++)
                a2 += snprintf(hb2 + a2, sizeof(hb2) - a2, " %lx", G.cmd[k2]);
            hb2[a2] = 0;
            gl_note("REJET statut %ld pc %lu op %lx :%s | tete du lot (%lu mots) :%s\n",
                    st, pc, op, buf, G.ncmd, hb2);
        }
        /* UT2004 : un BAD_ARG (filtre mipmap, sommet, etc.) tuait toute
           l'accélération → menu en quads blancs/jaunes, logiciel PPC.
           On jette CE lot et on continue : le texte peut encore partir. */
        if (st == QGPU_ST_BAD_ARG) {
            static unsigned n_badarg;
            pomppc_log("POMPPC: soumission %s refusée (BAD_ARG, pc %lu, op 0x%lx) : "
                       "lot ignoré, accélération gardée\n", why, pc, op);
            if (n_badarg < 8)
                fprintf(stderr, "POMPPC GL: batch rejected (BAD_ARG, pc %lu, op 0x%lx)%s, "
                        "acceleration kept\n", pc, op, buf);
            else if (n_badarg == 8)
                fprintf(stderr, "POMPPC GL: further BAD_ARG batches omitted\n");
            n_badarg++;
            invalidate_mirrors_from(from);
            return;
        }
    }
    pomppc_log("POMPPC: soumission refusée (%s, statut %ld, commande %lu) : "
               "accélération coupée\n", why, st, pc);
    fprintf(stderr, "POMPPC GL: submit rejected (status %ld, command %lu), "
            "falling back to software\n", st, pc);
    for (p = G.list; p; p = p->next)
        p->broken = 1;
}

/* ─────────────────────────── soumission (v9) ───────────────────────────────
 *
 * MODE SYNCHRONE (v1–v8, et repli). `qgpu_submit` ne rend la main qu'une fois
 * la soumission TERMINÉE : les relectures sont là, on les recopie tout de
 * suite, la moitié est libre. Une image = une attente du GPU hôte par
 * soumission.
 *
 * MODE ASYNCHRONE. `qgpu_submit_async` dépose et rend la main. La moitié qui
 * porte le flux, les sommets, les indices et l'arène reste EN VOL jusqu'à ce
 * que FENCE dépasse sa barrière : on n'y touche plus, et on écrit la suite
 * dans l'autre. Il n'y a donc jamais plus d'UNE de nos soumissions en vol, ce
 * qui est exactement ce qu'on cherche — l'hôte dessine l'image n pendant que
 * l'invité prépare la n+1.
 *
 * QUAND ON ATTEND, ET SEULEMENT ALORS :
 *   — au moment de REPRENDRE une moitié (wait_half depuis switch_half) ;
 *   — quand l'invité a BESOIN d'une relecture (sync_to_sw_locked avant un
 *     chemin logiciel, q_info pour un compte d'occlusion) ;
 *   — à la présentation directe, pour l'image PRÉCÉDENTE (present_direct).
 * Une soumission sans relecture — dessins, changements d'état, téléversements,
 * c'est-à-dire l'immense majorité — n'est jamais attendue.
 *
 * ERREURS. Avec plusieurs soumissions en vol, QGPU_REG_STATUS ne décrit que la
 * dernière TERMINÉE : il ne dit plus « tout s'est bien passé ». C'est
 * QGPU_REG_ERRORS qui fait foi, et le kext le rend à chaque soumission
 * asynchrone (à la place de status_pc, qui n'a pas de sens à la soumission).
 * Voir check_errors : on ne peut pas nommer la fautive après coup, on repasse
 * en synchrone pour que la prochaine se nomme elle-même. (Depuis le 07/10,
 * sous QGPU_CAP_CLIENT_ERRORS, le global n'est qu'un déclencheur : le compte
 * de NOTRE tranche dit si l'erreur est la nôtre.)
 */
#define WAIT_MS   5000                  /* délai maximal d'une barrière */

/* Recopie ce qu'une soumission terminée a déposé dans l'arène. */
static void run_posts(Half *h)
{
    double t;
    int i;
    sigjmp_buf jb;
    sigjmp_buf *volatile prev_jb = post_jb;
    volatile int prev_on = post_jmp_on;
    volatile pthread_t prev_thr = post_thr;

    if (!h->npost)
        return;
    t = now_s();
    crash_hook_fresh();
    if (sigsetjmp(jb, 0) != 0) {
        post_jmp_on = 0;
        post_thr = prev_thr;
        post_jb = prev_jb;
        post_jmp_on = prev_on;
        gl_note("relecture jetée : destination illisible (0x%08lx), %d copie(s) perdue(s)",
                (unsigned long)post_fault_addr, h->npost);
        h->npost = 0;
        G.t_copy += now_s() - t;
        return;
    }
    post_jmp_on = 0;
    post_jb = &jb;
    post_thr = self_thr();
    post_jmp_on = 1;
    for (i = 0; i < h->npost; i++) {
        Post *po = &h->post[i];
        /* arène = offset ABSOLU dans la tranche : la moitié courante a pu
           changer depuis que la relecture a été demandée. */
        unsigned char *srcb = G.q.win + po->off;
        unsigned long bpp = po->pixbytes ? po->pixbytes : 4;
        unsigned long y, x;
        for (y = 0; y < po->h; y++) {
            unsigned char *s = srcb + y * po->w * bpp;
            unsigned char *d = po->dst + y * po->rowbytes;
            if (!po->depth || bpp == 2) {
                memcpy(d, s, po->w * bpp);
            } else {
                unsigned long *ss = (unsigned long *)s;
                unsigned long *dd = (unsigned long *)d;
                if (po->depth == 2) {           /* stencil : 8 bits bas du mot */
                    for (x = 0; x < po->w; x++)
                        dd[x] = (dd[x] & 0xFFFFFF00UL) | (ss[x] & 0xFF);
                } else if (po->packed) {        /* profondeur : 24 bits hauts */
                    for (x = 0; x < po->w; x++) {
                        float f = *(float *)(ss + x);
                        unsigned long z = (unsigned long)(clamp01(f) * po->scale + 0.5f);
                        dd[x] = (z & 0xFFFFFF00UL) | (dd[x] & 0xFF);
                    }
                } else {
                    for (x = 0; x < po->w; x++) {
                        float f = *(float *)(ss + x);
                        dd[x] = (unsigned long)(clamp01(f) * po->scale + 0.5f);
                    }
                }
            }
        }
    }
    post_jmp_on = 0;
    post_thr = prev_thr;
    post_jb = prev_jb;
    post_jmp_on = prev_on;
    h->npost = 0;
    G.t_copy += now_s() - t;
}

/* Attend la barrière de la moitié i (si elle est en vol), puis fait ses copies
   différées. Après quoi la moitié est libre : on peut la réécrire. */
/* F8 : dépassements CONSÉCUTIFS avant de couper toute l'accélération. Un seul
 * suffisait, et il suffit qu'une AUTRE application 3D se ferme pour le
 * provoquer (212 doorbells synchrones côté kext, BQL tenu côté device : K5 +
 * D2) sans que rien ne soit cassé chez nous. */
#define WAIT_GIVEUP   3

/* `unlock` : le seul cas où l'on ne relâche PAS G.mu est l'attente de
 * submit_cur sur QUEUE_FULL — la moitié courante y est en cours de
 * soumission, son flux ne doit ni grandir ni repartir dans une autre
 * soumission. Voir stream_ready(). */
static void stream_dead(void);
static void check_errors(unsigned long errors, unsigned long seq, const Half *done);
static void posts_lost(Half *h);
static void err_floor_update(const Half *done);

static void wait_half_ex(int i, int unlock)
{
    Half *h = &G.h[i];
    unsigned long fence;
    int ok;
    GuardPark gp;

    guards_park(&gp);                   /* finding 1 : G.mu peut être relâché ici */

    /* ≥ 3 FILS (reste du 29/09) — UN SEUL ATTENDANT VERROU RELÂCHÉ À LA FOIS.
       Les appelants directs (drain_all, wait_half(i) des relectures) n'ont
       pas de stream_ready() en amont : ils pouvaient entrer PENDANT l'attente
       de switch_half, lever G.halt à leur tour et y rester après elle. flush()
       rendait alors la main avec G.halt > 0 ; le stream_ready() du reserve()
       suivant relâchait G.mu, un troisième fil vidait le flux, et l'offset
       d'arène (ou de sommets) déjà calculé par l'appelant désignait une
       moitié soumise — M1. On attend donc ici, SANS lever G.halt (on n'a
       encore rien désigné), qu'aucune autre attente ne soit en cours : au
       retour de flush(), G.halt est nul et le flux est à nous jusqu'à ce que
       NOUS relâchions le verrou. `unlock == 0` garde G.mu : invisible. */
    if (unlock)
        while (G.halt > 0)
            pthread_cond_wait(&half_cv, &G.mu);

    /* INVARIANT F9 : dès l'entrée et jusqu'à la sortie, G.halt est levé. Toute
       sortie de G.mu depuis cette fonction — le pthread_cond_wait ci-dessous
       comme l'attente elle-même — se fait donc FLUX GELÉ : stream_ready()
       endort quiconque voudrait écrire dans la tranche, y compris dans la
       moitié qu'on attend (switch_half l'a déjà désignée courante) et dans
       celle qu'on vient de soumettre. Tout le reste passe. */
    G.halt++;
    /* Un autre fil attend peut-être déjà CETTE barrière, verrou relâché. On
       dort sur la condition plutôt que d'attendre en double — et surtout
       plutôt que de repartir en croyant la moitié libre. */
    while (h->waiting)
        pthread_cond_wait(&half_cv, &G.mu);
    if (G.dead) {
        h->npost = 0;                   /* L1 : quarantaine, plus rien n'arrive */
        goto done;
    }
    if (!h->busy) {
        run_posts(h);                   /* mode synchrone : rien à attendre */
        goto done;
    }
    {
        double t = now_s();
        fence = h->fence;
        if (FL.cur >= 0) {
            FL.nw[FL.cur]++;
            FL.age[FL.cur] += t - FL.tsub[i];
        }
        for (;;) {
            if (unlock) {
                h->waiting = 1;
                pthread_mutex_unlock(&G.mu);
                ok = qgpu_wait(&G.q, fence, WAIT_MS) == 0;
                pthread_mutex_lock(&G.mu);
                h->waiting = 0;
                pthread_cond_broadcast(&half_cv);
            } else {
                /* submit_cur sur QUEUE_FULL : la moitié COURANTE est en cours
                   de soumission. On garde G.mu, sinon un autre fil pourrait
                   allonger son flux — ou le soumettre une seconde fois. */
                ok = qgpu_wait(&G.q, fence, WAIT_MS) == 0;
            }
            if (ok)
                break;
            /* L1 — DÉLAI N'EST PAS ANNULATION (M3). On effaçait h->busy et
               les relectures : la moitié repartait à l'écriture alors que le
               job accepté pouvait encore la lire. Elle reste désormais en
               quarantaine : on RÉATTEND. On coupe l'asynchrone au premier
               dépassement (F8), et au bout de WAIT_GIVEUP on déclare l'hôte
               mort — la moitié n'est alors JAMAIS rendue (stream_dead). */
            pomppc_log("POMPPC: barrière %lu jamais atteinte (%d ms), "
                       "dépassement %d/%d\n", fence, WAIT_MS,
                       G.wait_miss + 1, WAIT_GIVEUP);
            G.async = 0;
            G.async_avail = 0;
            G.async_why = "barrière dépassée";
            if (++G.wait_miss >= WAIT_GIVEUP) {
                fprintf(stderr, "POMPPC GL: host did not finish a submit "
                        "in %d ms (%d times), falling back to software\n",
                        WAIT_MS, G.wait_miss);
                G.t_wait += now_s() - t;
                G.n_waits++;
                h->npost = 0;
                stream_dead();
                goto done;
            }
            fprintf(stderr, "POMPPC GL: host submit took more than %d ms, "
                    "asynchronous doorbell disabled\n", WAIT_MS);
        }
        /* Rien de ce qu'on avait lu n'a pu bouger : G.halt interdisait d'écrire
           dans cette moitié, de la désigner courante et d'y ajouter une
           relecture ; `waiting` interdisait de l'attendre en double. h->busy et
           h->post sont donc encore ceux de NOTRE soumission. */
        G.t_wait += now_s() - t;
        G.n_waits++;
        if (FL.cur >= 0)
            FL.tw[FL.cur] += now_s() - t;
        G.wait_miss = 0;
        /* 3e passe — relectures d'une soumission ASYNCHRONE : rien ne disait
           si elle s'était arrêtée avant elles (arène indéterminée, recopiée
           quand même et marquée SYNCED). ERRORS a-t-il bougé depuis le
           dernier doorbell ? Alors on ne sait pas : les copies sont jetées
           (l'hôte redevient la référence) et la fenêtre synchrone s'ouvre —
           la relecture suivante sera exacte. Un aller-retour au kext, et
           seulement quand il y a des relectures. */
        if (h->npost && G.err_valid) {
            unsigned long e2 = 0, st2 = 0, pc2 = 0;
            /* check_errors jette les relectures de toute moitié encore en vol
               — h l'est toujours ici — si l'erreur est la nôtre ; sinon (ERRORS
               immobile, ou mouvement d'un autre client) h a fini proprement
               (4e passe : err_floor_update(h)). */
            if (qgpu_peek(&G.q, &e2, &st2, &pc2) == 0)
                check_errors(e2, h->seq, h);
        }
    }
    h->busy = 0;
    run_posts(h);
done:
    G.halt--;
    pthread_cond_broadcast(&half_cv);
    guards_resume(&gp);
}

static void wait_half_at(int i, int line)
{
    int save = FL.cur;
    FL.cur = fl_slot(-line);
    FL.n[FL.cur]++;
    wait_half_ex(i, 1);
    FL.cur = save;
}

/* ── détection d'erreur en asynchrone ────────────────────────────────────────
 *
 * QGPU_REG_ERRORS a-t-il bougé ? Le kext le rend à chaque soumission
 * asynchrone, à la place de status_pc — qui n'a pas de sens à la soumission.
 * C'est le seul verdict utilisable : avec plusieurs soumissions en vol,
 * QGPU_REG_STATUS ne décrit que la DERNIÈRE TERMINÉE, qui n'est pas forcément
 * la nôtre.
 *
 * MAIS ERRORS EST GLOBAL AU DEVICE, et il bouge sans que personne n'ait de
 * bogue. Vu en vrai au premier essai : 8 877 erreurs comptées sur une VM qui
 * rend des images justes depuis des heures. C'est le balayage de fermeture du
 * kext (destroyClientObjects détruit les 148 identifiants de la plage d'un
 * client, dont la plupart n'existent pas — une erreur chacun, attendue et sans
 * conséquence). Chaque application GL qui se ferme en ajoute donc ~148.
 *
 * On ne peut ni nommer la soumission fautive après coup (sa moitié a pu être
 * réécrite), ni attribuer le compteur à quelqu'un. D'où la règle, bornée et
 * qui se répare toute seule : ERRORS bouge → on repasse en SYNCHRONE pendant
 * ASYNC_RETRY images. Si l'erreur était la nôtre, elle est déterministe (un
 * sommet indéfini, un opcode que l'hôte ne tient pas, un paramètre hors
 * domaine) : la prochaine image la reproduit, et broken_all a alors SON statut
 * et SON pc, exacts, comme avant la v9. Si elle ne revient pas — c'était le
 * ménage d'un autre client — on reprend l'asynchrone et on se recale.
 *
 * 07/10/2026 : depuis la v19 le ménage de fermeture est fait par le device
 * (CLIENT_RESET, sans erreur), mais la sonde attendue d'un autre processus
 * (PROG, NOMEM) ou son flux fautif faisait encore tomber TOUS les clients en
 * synchrone, miroirs invalidés. Avec QGPU_CAP_CLIENT_ERRORS le global n'est
 * plus qu'un DÉCLENCHEUR : errors_foreign relit alors le compteur de NOTRE
 * tranche, et la règle ci-dessus ne s'applique qu'à nos propres erreurs.
 */
#define ASYNC_RETRY   120               /* images de synchrone avant de réessayer */

/* Reste du 29/09 — QGPU_ST_NO_MEM. Relit QGPU_REG_NOMEM (commandes refusées
   par le plafond de mémoire de l'hôte, tous clients) ; rend le nombre de
   refus nouveaux depuis la dernière lecture et, s'il y en a, ouvre une
   fenêtre de pression mémoire : aucun NOUVEL objet hôte pendant
   NOMEM_BACKOFF images (repli local : Apple pour les textures et surfaces,
   empaquetage pour les tampons). */
#define NOMEM_BACKOFF 120
static unsigned long nomem_poll(void)
{
    unsigned long v = 0, d;
    if (qgpu_read_reg(&G.q, QGPU_REG_NOMEM, &v) != 0 || v == 0xFFFFFFFFUL)
        return 0;                       /* device plus ancien : pas de registre */
    if (!G.nomem_valid) {
        G.nomem_valid = 1;
        G.nomem_reg = v;
        return 0;
    }
    d = v - G.nomem_reg;
    G.nomem_reg = v;
    if (d) {
        G.nomem_until = G.n_frames + NOMEM_BACKOFF;
        gl_note("NOMEM : %lu refus du plafond mémoire hôte, image %lu\n", d, G.n_frames);
    }
    return d;
}

static void buf_nomem(long id, unsigned long until);

/* Soumission SYNCHRONE rendue QGPU_ST_NO_MEM : le cœur l'a exécutée EN ENTIER
   (un arrêt ultérieur se serait dit lui-même) et `pc` désigne la PREMIÈRE
   commande refusée. L'objet qu'elle vise cesse d'être résident ; s'il y a eu
   d'autres refus dans le lot (QGPU_REG_NOMEM), on ne sait pas lesquels :
   tous les miroirs repartent, le mode synchrone les nommera un par un. */
static void nomem_seen(unsigned long pc, unsigned long seq)
{
    unsigned long op = pc < CMD_WORDS ? QGPU_CMD_OP(G.cmd[pc]) : 0;
    long id = pc + 1 < CMD_WORDS ? (long)G.cmd[pc + 1] : -1;
    unsigned long until = G.n_frames + NOMEM_BACKOFF;
    PTex *t;
    PCtx *p;

    G.n_nomem++;
    G.nomem_until = until;
    switch (op) {
    case QGPU_OP_TEX_IMAGE3:
    case QGPU_OP_TEX_SUBIMAGE:
    case QGPU_OP_COPY_TEX:
    case QGPU_OP_SURF_TEX:
        for (t = G.textures; t; t = t->next)
            if (t->qtex == id) {
                /* R5 : ce que nos textures tenaient, sans elle, est au plus
                   ce que l'hôte peut tenir */
                unsigned long held = tex_resident_bytes();
                if (G.tex_budget && held <= G.tex_budget) {
                    /* Elle avait été évincée pour tenir dans le budget :
                       l'écart vient d'ailleurs (tampons, réserves, mipmaps
                       de l'hôte), d'une taille inconnue. Sans elle, on
                       retranchait sa taille entière — 11 Mio d'un coup à
                       128 Mio (DOOM 3), et 4 Mio retéléversés à chaque
                       image ensuite. Un quart, 1 Mio au moins. */
                    unsigned long step = t->host_bytes / 4;
                    if (step < (1UL << 20))
                        step = 1UL << 20;
                    tex_budget_learn(G.tex_budget > step ? G.tex_budget - step : 0,
                                     "texture refusée dans le budget");
                } else {
                    tex_budget_learn(held > t->host_bytes ? held - t->host_bytes : 0,
                                     "texture refusée");
                }
                t->nomem_until = until;
                t->dirty = 1;           /* niveau absent ou à l'ancienne taille */
                t->lost_gen++;          /* 3e passe : upload_texture ne la redit pas propre */
                t->host_only = 0;
                /* 4e passe : pour une texture de surface, dirty ne veut rien
                   dire (upload_surftex le remet à 0) — c'est surf_copied qui
                   fait refaire la SURF_TEX. Sans cela, une cible rendue une
                   seule fois (reflet de Colin McRae) restait vide. */
                t->surf_copied = 0;
                t->surf_src = 0;
                t->cp_frame = 0;
                t->hook_gen++;
                VD_BUMP();
                break;
            }
        break;
    case QGPU_OP_BUF_CREATE:
    case QGPU_OP_BUF_SUBDATA:
        /* Le tampon n'existe pas sur l'hôte : son identifiant est libre (le
           cœur accepte un BUF_CREATE neuf dessus). */
        buf_nomem(id, until);
        /* R5 : les textures lui laissent sa taille (BUF_CREATE [id, size]) ;
           un BUF_SUBDATA refusé vise un tampon déjà refusé : rien à apprendre */
        if (op == QGPU_OP_BUF_CREATE && pc + 2 < CMD_WORDS) {
            unsigned long held = tex_resident_bytes(), sz = G.cmd[pc + 2];
            tex_budget_learn(held > sz ? held - sz : 0, "tampon refusé");
        }
        break;
    case QGPU_OP_SURF_CREATE:           /* sondé par ensure_surface ; filet */
        for (p = G.list; p; p = p->next)
            if (p->surf == id) {
                G.surf_used &= ~(1UL << (p->surf - G.q.surf_base));
                p->surf = -1;
                p->color = p->depth = SW_NEWER;
                p->nomem_until = until;
                break;
            }
        break;
    default:
        break;
    }
    gl_note("NOMEM op %lx id %ld (pc %lu), image %lu : objet rendu localement "
            "pendant %d images\n", op, id, pc, G.n_frames, NOMEM_BACKOFF);
    /* 3e passe : les autres refus du lot ne peuvent viser que ce lot-ci */
    if (nomem_poll() > 1)
        invalidate_mirrors_from(seq);
}

/* 3e passe — RELECTURES PERDUES. Une soumission arrêtée avant ses
   relectures laisse l'arène indéterminée : les contextes qui s'étaient dits
   SYNCED (sync_to_sw_locked, en posant la relecture) ne le sont pas —
   l'hôte redevient la référence, et sync_to_sw_locked, qui compte
   n_posts_lost, relit (en synchrone, la fenêtre de repli étant ouverte). */
static void posts_lost(Half *h)
{
    PCtx *q;
    int i;
    if (!h->npost)
        return;
    /* 4e passe : seuls les contextes (et les canaux) dont une relecture est
       perdue. Basculer TOUS les SYNCED rendait « hôte plus récent » un
       contexte synchronisé par un TÉLÉVERSEMENT : la relecture suivante
       écrasait alors la bonne image de l'invité par celle, périmée, de l'hôte. */
    for (q = G.list; q; q = q->next) {
        if (q->qctx < 0 || q->surf < 0)
            continue;
        for (i = 0; i < h->npost; i++) {
            if (h->post[i].ctx != (const void *)q)
                continue;
            if (!h->post[i].depth && q->color == SYNCED)
                q->color = HOST_NEWER;
            if (h->post[i].depth && q->depth == SYNCED)
                q->depth = HOST_NEWER;
        }
    }
    h->npost = 0;
    G.n_posts_lost++;
}

/* 4e passe : plancher des soumissions non couvertes par une lecture propre
   d'ERRORS — la plus ancienne encore en vol (hors `done`, qui vient de
   finir), sinon la prochaine à partir. */
static void err_floor_update(const Half *done)
{
    unsigned long f = G.sub_seq;
    int i;
    for (i = 0; i < HALVES; i++)
        if (&G.h[i] != done && G.h[i].busy && G.h[i].seq < f)
            f = G.h[i].seq;
    G.err_floor = f;
}

/* 07/10/2026 — QGPU_REG_ERRORS a bougé : est-ce NOUS ? Avec
   QGPU_CAP_CLIENT_ERRORS, le device compte aussi les erreurs par tranche de
   BAR0 (QGPU_REG_CLIENT_ERRORS) : un aller-retour au kext, seulement quand le
   global a bougé. Le nôtre immobile → l'erreur est celle d'un autre client (sa
   sonde attendue, son flux fautif) : on se recale et on reste en asynchrone,
   miroirs intacts. Lu APRÈS le global : toute soumission à nous finie avant
   cette lecture y est comptée, et une faute à nous plus récente que `errors`
   est prise pour la nôtre dès maintenant (prudent) ; le prochain mouvement du
   global sera alors reconnu étranger. Rend 1 si étranger. Sans le compteur
   (device plus ancien, autre découpage de BAR0) : 0, la règle globale d'avant. */
static int errors_foreign(unsigned long errors)
{
    unsigned long mine = 0;

    if (!G.cerr_ok || qgpu_client_errors(&G.q, &mine) != 0)
        return 0;
    if (mine != G.cerr) {
        G.cerr = mine;
        return 0;
    }
    G.n_foreign++;
    pomppc_log("POMPPC: QGPU_REG_ERRORS %lu → %lu, aucune de notre tranche "
               "(%lu) : asynchrone conservé\n", G.errors, errors, mine);
    gl_note("ERRORS %lu -> %lu : autre client (tranche %lu : %lu), image %lu\n",
            G.errors, errors, G.q.index, mine, G.n_frames);
    G.errors = errors;
    nomem_poll();                       /* le plafond mémoire, lui, est commun */
    return 1;
}

/* `seq` : numéro de la soumission dont le doorbell a rendu `errors`. Au plus
   une de nos soumissions est en vol pendant qu'on en construit une autre
   (switch_half attend l'autre moitié) : le compteur n'a pu bouger, de notre
   fait, que pour seq − 2 (en vol au contrôle précédent), seq − 1 (en vol
   jusqu'ici) ou seq elle-même (déjà finie, rare). Rien avant n'est perdu.
   `done` : moitié qui vient de finir (wait_half), 0 depuis le doorbell. */
static void check_errors(unsigned long errors, unsigned long seq, const Half *done)
{
    unsigned long e2 = 0, status = 0, pc = 0, from;
    int i;

    if (!G.err_valid) {
        G.errors = errors;
        G.err_valid = 1;
        G.cerr_ok = qgpu_client_errors(&G.q, &G.cerr) == 0;
        err_floor_update(done);
        return;
    }
    if (errors == G.errors || errors_foreign(errors)) {
        err_floor_update(done);         /* 4e passe : ce qui a fini est propre */
        return;
    }
    /* 4e passe : toute moitié encore en vol a pu s'arrêter avant ses
       relectures — la nôtre (seq, finie en erreur dès son doorbell) comme
       l'autre (la faute de A vue au doorbell de B : switch_half aurait
       ensuite recopié l'arène de A comme bonne, G.errors étant déjà recalé). */
    for (i = 0; i < HALVES; i++)
        if (G.h[i].busy)
            posts_lost(&G.h[i]);
    pomppc_log("POMPPC: QGPU_REG_ERRORS %lu → %lu", G.errors, errors);
    qgpu_peek(&G.q, &e2, &status, &pc);
    /* reste du 29/09 : pression mémoire ? R5 : refus en asynchrone, objets
       inconnus — le budget part d'un seizième sous ce que nous tenions, la
       fenêtre synchrone nommera les refus suivants (nomem_seen). */
    if (nomem_poll())
        tex_budget_learn(tex_resident_bytes() / 16 * 15, "refus asynchrone");
    /* Note (POMPPC_GL_NOTE) : une soumission asynchrone terminée en erreur
       est une série de dessins PERDUE (mur qui disparaît une image) — 22/09. */
    gl_note("ERRORS %lu -> %lu : statut %lu commande %lu, image %lu\n",
            G.errors, errors, status, pc, G.n_frames);
    G.errors = errors;
    pomppc_log(" (dernier statut %lu, commande %lu) : synchrone pendant %d images "
               "pour retrouver la fautive\n", status, pc, ASYNC_RETRY);
    G.async = 0;
    G.n_syncfall++;
    G.async_retry_at = G.n_frames + ASYNC_RETRY;
    /* Finding 3 (relecture du 29/09) : P9 n'invalidait les miroirs que dans
       broken_all. Or le cœur arrête le flux sur la commande fautive, en
       asynchrone comme en synchrone : tout ce qui la suivait (TEX_IMAGE3,
       matrices, program.env…) est perdu, et nos miroirs le croyaient livré
       — texture fausse jusqu'à sa prochaine modification. Même geste que
       broken_all ; quand ERRORS bouge par le ménage d'un autre client, le
       coût est une image d'état renvoyé.
       3e passe : et seulement ce que les soumissions seq − 2 … seq ont porté
       (textures, miroirs bruts) — plus toute l'image de toutes les textures,
       ni les textures qui n'existent que sur l'hôte.
       4e passe : et jusqu'au plancher — une soumission asynchrone suivie de
       sondes (qui prennent des numéros) sortait sinon de la fenêtre. */
    from = seq > 2 ? seq - 2 : 0;
    if (G.err_floor < from)
        from = G.err_floor;
    invalidate_mirrors_from(from);
    G.err_floor = G.sub_seq;
}

/* Reprend l'asynchrone si la fenêtre de synchrone n'a rien trouvé. */
static void async_rearm(void)
{
    if (G.async || !G.async_avail || !G.async_retry_at)
        return;
    if (G.n_frames < G.async_retry_at)
        return;
    G.async_retry_at = 0;
    G.err_valid = 0;                    /* on se recale sur ERRORS */
    G.async = 1;
    pomppc_log("POMPPC: aucune erreur de notre fait en %d images : "
               "doorbell asynchrone repris\n", ASYNC_RETRY);
}

/* Soumet la moitié courante. Pose sa barrière (asynchrone) ou fait ses copies
   tout de suite (synchrone). */

/* POMPPC_GL_DUMP=<dossier> — vidage de chaque soumission (traînées d'UT2004,
   22/09/2026) pour la REJOUER en natif sur l'hôte (tests/qgpu_replay.c) :
   en-tête, puis les zones utilisées de la moitié courante (flux de commandes,
   sommets, indices, arène) avec leurs offsets ABSOLUS dans BAR0, tels que le
   flux les désigne. POMPPC_GL_DUMP_FRAMES=n borne le nombre d'images (400). */
struct dump_hdr {
    unsigned long magic;                /* 'PQD1' */
    unsigned long frame;
    unsigned long base;                 /* G.base : offset absolu de la moitié */
    unsigned long ncmd_bytes;
    unsigned long vtx_off, vtx_len;     /* relatifs à la moitié */
    unsigned long idx_off, idx_len;
    unsigned long arena_off, arena_len;
    unsigned long reserved[6];
};
/* POMPPC_GL_DUMP_TRIGGER=<fichier> : 1 dès que le fichier existe (et pour
   toujours), 0 tant qu'il n'existe pas, -1 sans déclencheur. Le fichier n'est
   regardé qu'une fois par image : un access() par soumission et par dessin
   texturé coûtait cher tant qu'il manquait (DOOM 3 77 → 139 ms/image, relevé
   de la matrice A3, 26/09). Partagé par le vidage, la sonde cube et draw_probe.
   POMPPC_GL_DUMP_TRIGGER=@<n> (27/09) : 1 à partir de l'image n, sans fichier.
   Une démo rejouée image par image (timedemo de Nexuiz) donne alors le MÊME
   vidage à chaque tour ; un fichier posé par ssh tombe une ou deux images plus
   loin selon le moment. */
static int dump_trigger(void)
{
    static const char *trig = (const char *)-1;
    static unsigned long checked = ~0UL, at;
    static int seen;
    if (trig == (const char *)-1) {
        trig = getenv("POMPPC_GL_DUMP_TRIGGER");
        if (trig && trig[0] == '@')
            at = strtoul(trig + 1, 0, 10);
    }
    if (!trig || !*trig)
        return -1;
    if (!seen && checked != G.n_frames) {
        checked = G.n_frames;
        seen = at ? G.n_frames >= at : access(trig, F_OK) == 0;
    }
    return seen;
}

static unsigned long dump_first_frame = ~0UL, dump_last_frame = ~0UL;

static void dump_submit(void)
{
    static int on = -1;
    static char dir[300];
    static unsigned long seq, maxf;
    struct dump_hdr h;
    char path[400];
    FILE *f;
    if (on < 0) {
        const char *e = getenv("POMPPC_GL_DUMP"), *m = getenv("POMPPC_GL_DUMP_FRAMES");
        on = 0;
        if (e && *e == '/') {
            snprintf(dir, sizeof(dir), "%s", e);
            on = 1;
        }
        maxf = (m && *m) ? (unsigned long)atol(m) : 400;
    }
    if (!on || !G.ncmd)
        return;
    {   /* POMPPC_GL_DUMP_TRIGGER=<fichier> : ne vider qu'à partir du moment où
           ce fichier existe (posé par ssh quand la scène voulue est à
           l'écran), pendant POMPPC_GL_DUMP_FRAMES images. Sans déclencheur :
           depuis le début, jusqu'à POMPPC_GL_DUMP_FRAMES. */
        static unsigned long from = ~0UL;
        int trig = dump_trigger();
        if (trig >= 0) {
            if (from == ~0UL) {
                if (!trig)
                    return;
                from = G.n_frames;
                /* Vidage AUTONOME : réémettre tout l'état et retéléverser
                   toutes les textures, pour que le rejeu natif n'ait besoin de
                   rien d'antérieur (même geste que broken_all, P9). La
                   soumission EN COURS a été bâtie avec les anciens miroirs
                   (textures déjà à l'hôte, jamais réémises) : on ne vide qu'à
                   partir de la soumission SUIVANTE. Pas de l'image suivante
                   (lot 11) : les textes des programmes (Prey, 23/09) et les
                   textures réutilisées avant la fin de cette image repartent
                   DANS cette image, et le rejeu ne les aurait jamais. */
                {
                    /* 27/09 : une texture dont l'image n'existe que sur l'hôte
                       (COPY_TEX, SURF_TEX) ne peut pas repartir de l'invité ;
                       elle est relue (TEX_READBACK) au prochain échange et
                       renvoyée DANS le vidage (dump_readback_textures). */
                    PTex *t;
                    for (t = G.textures; t; t = t->next)
                        t->dump_rb = t->qtex >= 0 && (t->host_only || t->surf) &&
                                     (G.q.caps & QGPU_CAP_TEX_READBACK) && G.q.version >= 20;
                    invalidate_mirrors();
                    for (t = G.textures; t; t = t->next)
                        if (t->dump_rb) {
                            t->host_only = 1;
                            t->dirty = 0;
                            t->surf_copied = 1;   /* l'image relue EST la copie */
                            G.dump_rb_pending = 1;
                        }
                }
                /* 27/09 : les surfaces hôte vivantes (taille, contexte) — le
                   rejeu ne les voit jamais créer ; plusieurs contextes, des
                   tailles autres que la présentée (cibles de rendu d'IndirectX,
                   SURF_TEX) : tests/qgpu_replay.c les recrée d'après ceci. */
                {
                    char sp[400];
                    FILE *sf;
                    PCtx *q;
                    snprintf(sp, sizeof(sp), "%s/surfaces.txt", dir);
                    sf = fopen(sp, "w");
                    if (sf) {
                        for (q = G.list; q; q = q->next)
                            if (q->qctx >= 0 && q->surf >= 0)
                                fprintf(sf, "ctx %ld surf %ld %lu %lu %d\n", (long)q->qctx,
                                        (long)q->surf, q->sw, q->sh, q->stencil);
                        fclose(sf);
                    }
                }
                return;
            }
            if (G.n_frames > from + maxf)
                return;
        } else if (G.n_frames > maxf) {
            return;
        }
    }
    snprintf(path, sizeof(path), "%s/%06lu.bin", dir, seq++);
    f = fopen(path, "wb");
    if (!f)
        return;
    memset(&h, 0, sizeof(h));
    h.magic = 0x50514431UL; h.frame = G.n_frames; h.base = G.base;
    h.ncmd_bytes = G.ncmd * 4;
    h.vtx_off = VTX_OFF; h.vtx_len = G.vtx;
    h.idx_off = IDX_OFF; h.idx_len = G.idx;
    h.arena_off = ARENA_OFF; h.arena_len = G.arena;
    fwrite(&h, sizeof(h), 1, f);
    fwrite(G.win, 1, h.ncmd_bytes, f);
    fwrite(G.win + VTX_OFF, 1, h.vtx_len, f);
    fwrite(G.win + IDX_OFF, 1, h.idx_len, f);
    fwrite(G.win + ARENA_OFF, 1, h.arena_len, f);
    {
        int ok = !ferror(f);
        if (fclose(f) != 0) ok = 0;
        if (ok) {
            if (dump_first_frame == ~0UL) dump_first_frame = G.n_frames;
            dump_last_frame = G.n_frames;
        }
    }
}

/* Lot 11 : vider LA soumission courante (autonome pour un DRAW_RAW : sommets et
   indices sont dans la fenêtre) quand elle vient d'être refusée, pour la
   rejouer en natif. Même format que dump_submit. */
static void dump_one(const char *path)
{
    struct dump_hdr h;
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    memset(&h, 0, sizeof(h));
    h.magic = 0x50514431UL; h.frame = G.n_frames; h.base = G.base;
    h.ncmd_bytes = G.ncmd * 4;
    h.vtx_off = VTX_OFF; h.vtx_len = G.vtx;
    h.idx_off = IDX_OFF; h.idx_len = G.idx;
    h.arena_off = ARENA_OFF; h.arena_len = G.arena;
    fwrite(&h, sizeof(h), 1, f);
    fwrite(G.win, 1, h.ncmd_bytes, f);
    fwrite(G.win + VTX_OFF, 1, h.vtx_len, f);
    fwrite(G.win + IDX_OFF, 1, h.idx_len, f);
    fwrite(G.win + ARENA_OFF, 1, h.arena_len, f);
    fclose(f);
}
static void submit_cur(void)
{
    Half *h = &G.h[G.cur];
    double t = now_s();
    unsigned long pc = 0, fence = 0, errors = 0;
    unsigned long seq = G.sub_seq++;    /* 3e passe : la suite part dans seq + 1 */
    long st;
    /* Pendant un BeginPrimitiveBuffer, GLEngine écrit dans CETTE moitié à une
       adresse qu'on lui a déjà donnée : on ne peut pas en changer, donc pas la
       laisser en vol non plus. Synchrone, comme avant la v9. C'est rare —
       geom_begin fait la place avant d'ouvrir — et c'est la seule façon
       d'être exact (vu en vrai : un téléversement de texture au milieu d'une
       primitive vide le flux). */
    int async = G.async && !G.npend;

    dump_submit();
    if (async) {
        st = qgpu_submit_async(&G.q, G.hb, G.ncmd * 4, &fence, &errors);
        if (st == QGPU_ST_QUEUE_FULL) {
            /* Rien n'a été mis en file, et SUBMIT_OFF/SUBMIT_LEN se réécrivent
               sans danger : on attend notre plus ancienne barrière (il n'y en a
               qu'une : l'autre moitié) et on réessaie.
               G.mu reste TENU pendant cette attente (F9) : le flux de la moitié
               courante est en cours de soumission, personne ne doit y écrire ni
               le soumettre une seconde fois. */
            G.n_qfull++;
            wait_half_ex(G.cur ^ 1, 0);
            if (G.dead)                 /* L1 : hôte muet, rien ne part */
                return;
            st = qgpu_submit_async(&G.q, G.hb, G.ncmd * 4, &fence, &errors);
        }
        if (st == QGPU_ST_QUEUE_FULL) {
            /* File toujours pleine (un autre client l'occupe) : le doorbell
               SYNCHRONE, lui, n'est jamais refusé — il attend sa place. */
            G.n_qfull++;
            async = 0;
        } else if (st != QGPU_ST_OK) {
            /* F12 — on ne resoumet QUE sur QUEUE_FULL. Sur tout autre statut
               (kext qui annonce l'asynchrone sans le tenir, K6), la trame a pu
               être PRISE puis refusée : la rejouer en synchrone l'exécuterait
               DEUX fois. On l'abandonne et on repasse en synchrone pour que la
               prochaine se nomme elle-même, exactement comme sur un mouvement
               d'ERRORS. */
            pomppc_log("POMPPC: doorbell asynchrone refusé (statut %ld) : trame "
                       "abandonnée, synchrone pendant %d images\n", st, ASYNC_RETRY);
            G.async = 0;
            G.n_syncfall++;
            G.async_retry_at = G.n_frames + ASYNC_RETRY;
            G.t_submit += now_s() - t;
            G.n_submits++;
            /* Finding 3 (relecture du 29/09) :
               — M1/M3 : la trame a pu être prise. st ≥ 0 : le kext a écrit
                 le doorbell et rendu FENCE_SUBMITTED, qui couvre la trame si
                 elle a été acceptée (sinon il désigne une soumission
                 précédente : l'attendre ne coûte rien). La moitié reste donc
                 EN VOL jusque-là ; switch_half l'attendra avant de la
                 réécrire. st < 0 : l'appel a échoué dans le kext avant le
                 doorbell (bornes, arrêt, tranche rendue) — rien n'est parti.
               — C3 : ses relectures ne sont pas faites (l'hôte a pu s'arrêter
                 avant) : un contexte qui se croyait SYNCED ne l'est plus,
                 l'hôte redevient la référence.
               — P9 : ce qui suivait la faute est perdu : miroirs invalidés. */
            h->busy = st >= 0;
            h->fence = fence;
            h->seq = seq;
            posts_lost(h);
            {   /* 4e passe : jusqu'au plancher d'ERRORS, comme check_errors */
                unsigned long from = seq > 1 ? seq - 1 : 0;
                if (G.err_floor < from)
                    from = G.err_floor;
                invalidate_mirrors_from(from);
                G.err_floor = G.sub_seq;
            }
            return;
        }
    }
    if (async) {
        double dt = now_s() - t;
        G.t_submit += dt;
        G.n_submits++;
        G.n_async++;
        G.t_async += dt;
        h->fence = fence;
        h->busy = 1;
        h->seq = seq;
        FL.tsub[G.cur] = now_s();
        check_errors(errors, seq, 0);
        return;
    }
    {
        /* 30/09 : cause du doorbell synchrone (levier L4) */
        int why = !G.async ? SYNC_OFF : G.npend ? SYNC_NPEND : SYNC_QFULL;
        double ts = now_s();
        st = qgpu_submit(&G.q, G.hb, G.ncmd * 4, &pc);
        sync_count(why, now_s() - ts);
    }
    G.t_submit += now_s() - t;
    G.n_submits++;
    h->busy = 0;
    h->seq = seq;
    /* 3e passe : un refus SYNCHRONE fait avancer QGPU_REG_ERRORS (global) ;
       on le sait, on le compte — sinon le prochain doorbell asynchrone
       prendrait notre propre refus, déjà traité, pour une nouvelle faute.
       07/10 : et notre compteur de tranche ; st < 0 (le kext a refusé
       l'appel), rien n'est parti et rien n'a bougé. */
    if (st > 0 && G.err_valid) {
        G.errors++;
        G.cerr++;
    }
    if (st == QGPU_ST_NO_MEM) {
        /* reste du 29/09 : non fatal, et le lot est allé AU BOUT (le cœur
           dit un arrêt ultérieur à la place) — ses relectures sont bonnes */
        nomem_seen(pc, seq);
        run_posts(h);
        return;
    }
    if (st != QGPU_ST_OK) {
        /* 3e passe : un BAD_ARG de DESSIN n'arrête pas le cœur — le lot est
           allé au bout, ses relectures sont bonnes ; ne les jeter que si le
           flux s'est arrêté avant elles. */
        int ran = st == QGPU_ST_BAD_ARG && pc < CMD_WORDS &&
                  plugin_draw_op(QGPU_CMD_OP(G.cmd[pc]));
        broken_all("flush", st, pc, seq);
        if (ran)
            run_posts(h);
        else
            posts_lost(h);
        return;
    }
    run_posts(h);
}

/* L1 — l'hôte ne rend plus ses barrières : on ne sait pas quand il cessera
   de lire la tranche. Aucune moitié n'est plus jamais rendue à l'écriture ;
   G.win/G.cmd pointent sur un tampon privé pour que l'appelant en cours (qui
   a peut-être déjà un pointeur de flux) écrive dans le vide, et G.state = -1
   retire tous les points d'entrée, comme au déchargement. Verrou tenu. */
static void stream_dead(void)
{
    PCtx *p;
    if (G.dead)
        return;
    G.dead = 1;
    for (p = G.list; p; p = p->next)
        p->broken = 1;
    static unsigned long dead_cmd[CMD_WORDS_MAX];
    G.cmd = dead_cmd;                   /* toujours : le flux ne touche plus BAR0 */
    G.dead_buf = (unsigned char *)calloc(1, G.half);
    if (G.dead_buf)
        G.win = G.dead_buf;             /* sommets et indices écrits par G.win */
    G.ncmd = 0;
    G.arena = 0;
    G.bound = 0;
    close_run_drop();
    G.state = -1;
    pomppc_log("POMPPC: hôte muet, tranche en quarantaine, accélération retirée\n");
}

/* Passe à l'autre moitié, en attendant qu'elle soit libre. */
static void switch_half(void)
{
    if (G.nhalf < 2 || G.dead)
        return;
    G.cur ^= 1;
    G.hb   = (unsigned long)G.cur * G.half;
    G.win  = G.q.win + G.hb;
    G.base = G.q.base + G.hb;
    G.cmd  = (unsigned long *)G.win;
    /* La moitié qu'on reprend peut encore être en vol : contrat mémoire,
       point 1. C'est ici, et seulement ici, que le pipeline se referme. */
    wait_half(G.cur);
}

static void flush_locked(void);
static void flush_at(int line)
{
    int save = FL.cur;
    FL.cur = fl_slot(line);
    FL.n[FL.cur]++;
    FL.cmdw[FL.cur] += G.ncmd;
    FL.arena[FL.cur] += G.arena;
    FL.vtx[FL.cur] += G.vtx;
    if (!G.ncmd)
        FL.nsub_empty++;
    flush_locked();
    FL.cur = save;
}

static void flush_locked(void)
{
    stream_ready();                     /* F9 : tout est relu après */
    if (G.dead) {                       /* L1 : rien ne part plus, rien ne bouge */
        close_run_drop();
        G.ncmd = 0;
        G.arena = 0;
        G.bound = 0;
        if (!G.npend) {
            G.vtx = 0;
            G.idx = 0;
        }
        return;
    }
    close_run();
    close_raw();
    if (G.ncmd)
        submit_cur();
    if (G.dead) {                       /* l'attente de submit_cur a tout arrêté */
        G.ncmd = 0;
        G.arena = 0;
        G.bound = 0;
        return;
    }
    G.ncmd = 0;
    G.arena = 0;
    G.bound = 0;
    /* Un BeginPrimitiveBuffer ouvert occupe déjà la zone des sommets : GLEngine
       y écrit pendant ce temps, on ne peut ni la rendre ni changer de moitié
       (submit_cur a soumis en synchrone pour cette raison). */
    if (G.npend)
        return;
    G.vtx = 0;
    G.idx = 0;
    switch_half();
}

/* Attend et recopie tout ce qui reste en vol (fin de contexte, changement de
   tampon) : après quoi l'invité voit tout ce que l'hôte a dessiné. */
static void drain_all(void)
{
    int i;
    for (i = 0; i < HALVES; i++)
        wait_half(i);
}

/* ───────────────────────────── objets qgpu ───────────────────────────── */

static long alloc_id(unsigned long *used, unsigned long base, unsigned long n)
{
    unsigned long i;
    for (i = 0; i < n; i++) {
        if (!(*used & (1UL << i))) {
            *used |= 1UL << i;
            return base + i;
        }
    }
    return -1;
}

static void *unit_drvtex(PCtx *p, int u, unsigned long *mask);

/* Évince la texture résidente la moins récemment servie (LRU) : TEX_DESTROY
 * écrit, identifiant rendu À L'APPELANT (son bit reste pris). -1 : aucune
 * victime. Extrait d'alloc_tex_id le 14/10 (R5) : la pagination sous le
 * plafond mémoire (tex_make_room) évince par le même choix.
 * Protect every effective unit, including units not uploaded yet. A
 * texture bound by another context may be evicted: that context will
 * reload it when drawn again. Guest storage remains owned by GLEngine.
 * `keep` (R5) : la texture en cours de téléversement, jamais victime. */
static long evict_lru(PCtx *p, const PTex *keep, unsigned long *bytes)
{
    PTex *t, *victim = NULL, *mru = NULL;
    PCtx *ctx;
    void *protected[IMG_UNITS];
    unsigned long mask, *c;
    long id;
    int u;

    for (u = 0; u < IMG_UNITS; u++)
        protected[u] = u < SCAN_N(p) ? unit_drvtex(p, u, &mask) : 0;
    for (t = G.textures; t; t = t->next) {
        /* P15 : une texture remplie par COPY_TEX n'existe QUE sur l'hôte — le
           niveau de l'invité n'a jamais été mis à jour. L'évincer perdrait son
           contenu, et le rechargement depuis l'invité remettrait l'ANCIEN
           (reflets et ombres périmés). Elle n'est jamais une victime. */
        if (t->qtex < 0 || t->host_only || t == keep ||
            (victim && t->last_use >= victim->last_use &&
             (!bytes || (mru && t->last_use <= mru->last_use))))
            continue;
        for (u = 0; u < IMG_UNITS; u++)
            if (protected[u] == t->drvtex)
                break;
        if (u < IMG_UNITS)
            continue;
        if (!victim || t->last_use < victim->last_use)
            victim = t;
        if (bytes && (!mru || t->last_use > mru->last_use))
            mru = t;
    }
    if (!victim)
        return -1;
    /* R5 (14/10) : sous pression (bytes non nul : tex_make_room), si même la
       plus ancienne a servi à CETTE image, l'image entière ne tient pas dans
       le budget — le LRU évincerait alors chaque texture avant son retour
       (accès cyclique : tout repart à chaque image, vu à 42 Mio : 60 Mio
       retéléversés par image). On prend alors la PLUS récente : le début de
       l'image reste résident, seule la queue tourne. */
    if (bytes && mru && victim->last_use > G.tex_clock_frame)
        victim = mru;
    id = victim->qtex;
    if (bytes)
        *bytes = victim->host_bytes;    /* R5 : ce que l'hôte va rendre */
    victim->host_bytes = 0;
    victim->qtex = -1;                  /* morte AVANT reserve() : plus personne
                                           ne peut la choisir comme victime */
    victim->dirty = 1;
    victim->prm_valid = 0;
    VD_BUMP();                          /* lot 2 */
    victim->host_only = 0;
    c = reserve(p, QGPU_LEN_TEX);
    c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_DESTROY, QGPU_LEN_TEX);
    c[1] = id;
    for (ctx = G.list; ctx; ctx = ctx->next) {
        ctx->st_valid = 0;
        ctx->stp_valid = 0;
        ctx->stp_gen++;
    }
    return id;
}

static long alloc_tex_id(PCtx *p)
{
    unsigned long i, *c;
    long id;
    /* Finding 10 (relecture du 29/09) : les textures détruites sans contexte
       vivant partent maintenant, sous le contexte p. reserve() peut relâcher
       G.mu : le bit zombie est retiré AVANT, le bit tex_used après que la
       commande est écrite (règle P14). Les appelants revalident au retour
       (tex_id_reserve). */
    for (i = 0; i < QGPU_CLIENT_TEX_IDS; i++) {
        if (G.tex_zombie[i / 32] & (1UL << (i % 32))) {
            G.tex_zombie[i / 32] &= ~(1UL << (i % 32));
            c = reserve(p, QGPU_LEN_TEX);
            c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_DESTROY, QGPU_LEN_TEX);
            c[1] = G.q.tex_base + i;
            G.tex_used[i / 32] &= ~(1UL << (i % 32));
        }
    }
    for (i = 0; i < QGPU_CLIENT_TEX_IDS; i++) {
        if (!(G.tex_used[i / 32] & (1UL << (i % 32)))) {
            G.tex_used[i / 32] |= 1UL << (i % 32);
            return G.q.tex_base + i;
        }
    }
    /* Finding 4 (relecture du 29/09) : plus de flush() + drain_all() ici.
     * Ils relâchaient G.mu (wait_half_ex) pendant que l'appelant tenait son
     * PTex encore sans identifiant — détruite entre-temps par
     * pomppc_texture_deleted (libérée sans rien émettre, qtex < 0), ou dotée
     * d'un identifiant par un autre fil (fuite pour toujours). Ils ne
     * servaient pas l'ordre : la file de l'hôte est FIFO, donc les dessins
     * déjà soumis s'exécutent avant le TEX_DESTROY, et reserve() ferme les
     * séries en attente (run, DRAW_RAW) avant de l'écrire — DESTROY précède
     * CREATE dans le flux. reserve() peut encore relâcher G.mu (F9) : la
     * victime est marquée morte AVANT, et les appelants revalident leur
     * PTex au retour (tex_id_reserve). */
    id = evict_lru(p, NULL, NULL);
    if (id >= 0)
        G.n_texevictions++;
    return id;                          /* bitmap bit stays allocated */
}

/* Rend un identifiant obtenu d'alloc_tex_id et finalement inutilisé : rien
   n'existe sous ce nom sur l'hôte (bit libre, ou TEX_DESTROY de la victime
   déjà dans le flux). */
static void free_tex_id(long id)
{
    unsigned long i = (unsigned long)(id - (long)G.q.tex_base);
    if (id >= 0 && i < QGPU_CLIENT_TEX_IDS)
        G.tex_used[i / 32] &= ~(1UL << (i % 32));
}

static PTex *find_tex(void *drvtex);

/* Finding 4 (relecture du 29/09) — dote t d'un identifiant et réserve les
 * `words` mots de sa commande de création. alloc_tex_id (éviction) et
 * reserve() peuvent relâcher G.mu : au retour, t a pu être détruite, ou dotée
 * par un autre fil. L'identifiant n'est posé dans t qu'ICI, après la
 * réservation — sinon un autre fil pouvait voir qtex ≥ 0 et écrire un
 * TEX_IMAGE3 avant notre TEX_CREATE.
 *   1 : t->qtex posé, écrire la création dans *c ;
 *   2 : un autre fil l'a dotée entre-temps, rien à créer ;
 *   0 : échec — plus d'identifiant, ou t DÉTRUITE (ne plus y toucher). */
static int tex_id_reserve(PCtx *p, PTex *t, unsigned long words, unsigned long **c)
{
    void *drvtex = t->drvtex;
    unsigned long epoch = tex_del_epoch;
    long id = alloc_tex_id(p);
    if (id < 0)
        return 0;
    *c = reserve(p, words);
    /* Rien n'a été écrit depuis reserve() (verrou tenu) : on peut rendre les
       mots. Un CTX_BIND qu'il aurait ajouté reste, sans effet. */
    if (tex_del_epoch != epoch && find_tex(drvtex) != t) {
        G.ncmd -= words;
        free_tex_id(id);
        return 0;
    }
    if (t->qtex >= 0) {
        G.ncmd -= words;
        free_tex_id(id);
        return 2;
    }
    t->qtex = id;
    return 1;
}

/* Textures par adresse d'objet du GLDriver. Une recherche par unité de
 * texture et par dessin : une liste suffisait aux tests, pas à un jeu qui
 * garde des centaines de textures (vu en vrai : 8 % du temps de Zenerchi). */
#define TEX_HASH 512
static PTex *tex_hash[TEX_HASH];

static unsigned long tex_bucket(void *drvtex)
{
    unsigned long a = (unsigned long)drvtex;
    return ((a >> 4) ^ (a >> 13)) & (TEX_HASH - 1);
}

static PTex *find_tex(void *drvtex)
{
    PTex *t;
    for (t = tex_hash[tex_bucket(drvtex)]; t; t = t->hnext)
        if (t->drvtex == drvtex)
            return t;
    return 0;
}

/* Verrou déjà tenu. WC3 (et d'autres) peuvent TexImage avant que
 * gldCreateTexture ait été vu, ou passer un objet que CreateTextureLevel
 * est le premier à nommer : sans ça, le premier lot de glyphes tombe en
 * NO_TEX_UNKNOWN, geom_lost, et le texte n'apparaît qu'au redraw logiciel. */
static PTex *intern_tex(void *drvtex)
{
    PTex *t;
    if (!drvtex)
        return 0;
    t = find_tex(drvtex);
    if (t)
        return t;
    t = calloc(1, sizeof(*t));
    if (!t)
        return 0;
    t->drvtex = drvtex;
    t->qtex = -1;
    t->dirty = 1;
    VD_BUMP();                          /* lot 2 */
    t->next = G.textures;
    G.textures = t;
    t->hnext = tex_hash[tex_bucket(drvtex)];
    tex_hash[tex_bucket(drvtex)] = t;
    return t;
}

void pomppc_texture_created(void *drvtex)
{
    if (G.state <= 0 || !drvtex)
        return;
    pthread_mutex_lock(&G.mu);
    intern_tex(drvtex);
    pthread_mutex_unlock(&G.mu);
}

/* La série et le flux en cours peuvent référencer la texture : on vide d'abord. */
void pomppc_texture_deleted(void *drvtex)
{
    PTex **pp, *t;
    unsigned long *c;
    if (G.state <= 0)
        return;
    pthread_mutex_lock(&G.mu);
    VD_BUMP();                          /* lot 2 */
    tex_del_epoch++;                    /* mémoire des unités : PTex libéré */
    for (pp = &G.textures; *pp; pp = &(*pp)->next) {
        if ((*pp)->drvtex != drvtex)
            continue;
        t = *pp;
        *pp = t->next;
        {
            PTex **hp = &tex_hash[tex_bucket(drvtex)];
            while (*hp && *hp != t)
                hp = &(*hp)->hnext;
            if (*hp)
                *hp = t->hnext;
        }
        if (t->qtex >= 0) {
            unsigned long i = t->qtex - G.q.tex_base;
            /* P10 : close_run() seul fermait la série de triangles mais PAS la
               série DRAW_RAW — c'est flush() qui l'écrivait, donc APRÈS le
               TEX_DESTROY de la texture qu'elle emploie. reserve() ferme les
               deux, garantit la place, et relie le contexte (une soumission
               qui commencerait par TEX_DESTROY aurait QGPU_ST_NO_CTX).
               L'identifiant n'est rendu que si la commande est bien écrite —
               même règle que P14. */
            PCtx *bp = (G.bound && G.bound->qctx >= 0) ? G.bound : G.list;
            while (bp && bp->qctx < 0)
                bp = bp->next;
            if (bp) {
                c = reserve(bp, QGPU_LEN_TEX);
                c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_DESTROY, QGPU_LEN_TEX);
                c[1] = t->qtex;
                /* 22/10, TEXDEFER : la destruction part avec la soumission
                   suivante. Le flux est ordonné : ce qui l'emploie la précède,
                   un TEX_CREATE qui reprendrait l'identifiant la suit. */
                sw_init();
                if (SW.texdefer)
                    SW.n_defer++;
                else
                    flush();
                G.tex_used[i / 32] &= ~(1UL << (i % 32));
            } else if (i < QGPU_CLIENT_TEX_IDS) {
                /* finding 10 : ni rendu ni détruit — à détruire plus tard */
                G.tex_zombie[i / 32] |= 1UL << (i % 32);
            }
        }
        free(t);
        break;
    }
    pthread_mutex_unlock(&G.mu);
}

void pomppc_texture_changed(void *drvtex, int levels)
{
    PTex *t;
    if (G.state <= 0 || !drvtex)
        return;
    pthread_mutex_lock(&G.mu);
    t = intern_tex(drvtex);
    VD_BUMP();                          /* lot 2 : niveaux ou paramètres */
    if (t) {
        t->cp_frame = 0;                /* lot 1 : complétude à relire */
        t->hook_gen++;                  /* mémoire par texture */
    }
    if (t && levels) {
        t->dirty = 1;
        t->copy_dst = 0;                /* R5 : l'invité redonne des niveaux */
    }
    pthread_mutex_unlock(&G.mu);
}

/* Couples (format, type) que convert_level sait traduire. Le chemin brut doit
 * le savoir SANS convertir : le domaine est décidé à chaque changement d'état,
 * bien avant le dessin. Toute entrée ajoutée ici doit avoir son cas ci-dessous. */
/* v10 : octets par texel des couples que le cœur convertit lui-même (liste de
   qgpu_proto.h, section v10) ; 0 = couple inconnu de l'hôte. */
static unsigned long host_texel_bytes(unsigned int fmt, unsigned int type)
{
    switch (type) {
    case 0x1401:                                         /* octets */
        switch (fmt) {
        case 0x1908: case 0x80E1: return 4;
        case 0x1907: case 0x80E0: return 3;
        case 0x190A: return 2;
        case 0x1909: case 0x1906: case 0x1903: return 1;
        case 0x1900: case 0x80E5: case 0x8049: return 1; /* COLOR_INDEX, INDEX8, INTENSITY */
        }
        return 0;
    case 0x8035: case 0x8367:
        return (fmt == 0x1908 || fmt == 0x80E1) ? 4 : 0;
    case 0x8363: case 0x8364:
        return fmt == 0x1907 ? 2 : 0;
    case 0x8033: case 0x8034:
        return (fmt == 0x1908 || fmt == 0x80E1) ? 2 : 0;
    case 0x8365: case 0x8366:
        return (fmt == 0x80E1 || fmt == 0x1908) ? 2 : 0;
    case 0x1406: case 0x1405:                            /* profondeur (G.tex14) */
        return (fmt == 0x1902 && G.tex14) ? 4 : 0;
    case 0x1403:
        return (fmt == 0x1902 && G.tex14) ? 2 : 0;
    }
    return 0;
}

/* Profondeur : l'hôte n'accepte le format GL_DEPTH_COMPONENT que sur une texture
 * de format de base GL_DEPTH_COMPONENT, et inversement — sinon il refuserait la
 * soumission entière. GLEngine range bien les deux ensemble (relevé : niveau
 * 0x1902/0x1405, base 0x1902), mais un niveau d'un autre format peut s'ajouter. */
static int depth_pair_ok(unsigned long base, unsigned int fmt)
{
    return (fmt == 0x1902) == (base == 0x1902);
}

/* H1 — GL_ALPHA part désormais TEL QUEL vers le cœur.
 *
 * Le plugin blanchissait lui-même les niveaux GL_ALPHA (« blanc + A », en
 * RGBA) pour contourner un hôte GL qui promeut le BGRA R=G=B=0 et noircit les
 * glyphes. Conséquence : le cœur ne voyait JAMAIS 0x1906, son propre bogue
 * (GL_ALPHA décodé en « blanc + A », donc REPLACE/ADD/BLEND rendus blancs)
 * restait invisible en VM, et le test natif restait rouge. Le correctif est en
 * QUATRE endroits ou rien (§9, ligne H1) : cœur:516 → argb(a,0,0,0),
 * cœur:2248/2262 sans promotion RGBA, backend GL avec GL_ALPHA en format
 * interne, et ICI : plus de pack_alpha_as_rgba, plus de cas 0x1906 dans
 * convert_level, plus d'override de format à l'envoi. Ne retirer qu'une part
 * des quatre rendrait les polices noires.
 *
 * Sans device v10 (TEX_IMAGE hérité, qui ne transporte que du xRGB8888), il
 * n'y a aucun moyen de faire voir 0x1906 au cœur : base_format_ok refuse
 * alors GL_ALPHA et c'est le rendu d'Apple — exact — qui s'en charge.
 */

/* S3TC : GLEngine range les blocs tels quels (format 0x83F0..0x83F3, type 0),
 * qu'ils viennent de glCompressedTexImage2D ou de sa propre compression d'un
 * format générique (GL_COMPRESSED_RGB → DXT1). L'hôte v10 les décode. */
static int dxt_format(unsigned int fmt, unsigned int type)
{
    return type == 0 && fmt >= 0x83F0 && fmt <= 0x83F3;
}

/* Octets des données d'un niveau compressé de w × h : blocs de 4×4 serrés. */
static unsigned long dxt_bytes(unsigned int fmt, unsigned long w, unsigned long h)
{
    return ((w + 3) / 4) * ((h + 3) / 4) * (fmt <= 0x83F1 ? 8 : 16);
}

/* Format de base pour l'hôte. Après glCompressedTexImage2D, le GLDriver range
 * le format COMPRESSÉ comme format de base (0x83F0…) ; après une compression
 * par GLEngine, c'est le vrai format de base (GL_RGB). */
static unsigned long host_base(unsigned long base)
{
    if (base == 0x83F0)
        return 0x1907;
    if (base >= 0x83F1 && base <= 0x83F3)
        return 0x1908;
    return base;
}

/* Un niveau S3TC est-il accepté par l'hôte avec ce format de base ? DXT1 RGB
 * veut GL_RGB, les trois autres GL_RGBA (qgpu_proto.h, section v10) : tout
 * autre couple ferait REFUSER la soumission, pas seulement la texture. */
static int dxt_ok(unsigned long base, unsigned int fmt)
{
    return G.tex13 && host_base(base) == (fmt == 0x83F0 ? 0x1907UL : 0x1908UL);
}

static int level_convertible(unsigned int fmt, unsigned int type)
{
    if (G.v10)
        return host_texel_bytes(fmt, type) != 0;
    switch ((fmt << 16) | type) {
    case (0x1908 << 16) | 0x1401: case (0x1907 << 16) | 0x1401:
    case (0x80E1 << 16) | 0x1401: case (0x80E0 << 16) | 0x1401:
    case (0x80E1 << 16) | 0x8367: case (0x1908 << 16) | 0x8035:
    case (0x80E1 << 16) | 0x8035: case (0x1908 << 16) | 0x8367:
    case (0x80E1 << 16) | 0x8366: case (0x1907 << 16) | 0x8363:
    case (0x1908 << 16) | 0x8033: case (0x1909 << 16) | 0x1401:
    case (0x190A << 16) | 0x1401:       /* H1 : plus de 0x1906 ici — voir plus haut */
    case (0x1903 << 16) | 0x1401: case (0x1900 << 16) | 0x1401:
    case (0x80E5 << 16) | 0x1401: case (0x8049 << 16) | 0x1401:
        return 1;
    default:
        return 0;
    }
}

/* Convertit un niveau (format de l'application) en mots ARGB ; 0 si non géré. */
static int convert_level(const unsigned char *lv, unsigned long *out)
{
    unsigned long w = S16(lv, LV_W), h = S16(lv, LV_H), n = w * h, i;
    const unsigned char *d = (const unsigned char *)GLD_U32(lv, LV_DATA);
    unsigned int fmt = U16(lv, LV_FORMAT), type = U16(lv, LV_TYPE);

    if (!d || S16(lv, LV_ROWPIX) != (short)w)
        return 0;
    switch ((fmt << 16) | type) {
    case (0x1908 << 16) | 0x1401:                        /* RGBA, octets */
        for (i = 0; i < n; i++, d += 4)
            out[i] = ((unsigned long)d[3] << 24) | (d[0] << 16) | (d[1] << 8) | d[2];
        return 1;
    case (0x1907 << 16) | 0x1401:                        /* RGB */
        for (i = 0; i < n; i++, d += 3)
            out[i] = 0xFF000000UL | (d[0] << 16) | (d[1] << 8) | d[2];
        return 1;
    case (0x80E1 << 16) | 0x1401:                        /* BGRA */
        for (i = 0; i < n; i++, d += 4)
            out[i] = ((unsigned long)d[3] << 24) | (d[2] << 16) | (d[1] << 8) | d[0];
        return 1;
    case (0x80E0 << 16) | 0x1401:                        /* BGR */
        for (i = 0; i < n; i++, d += 3)
            out[i] = 0xFF000000UL | (d[2] << 16) | (d[1] << 8) | d[0];
        return 1;
    case (0x80E1 << 16) | 0x8367:                        /* BGRA, UINT_8_8_8_8_REV : ARGB BE */
        memcpy(out, d, n * 4);
        return 1;
    case (0x1908 << 16) | 0x8035: {                      /* RGBA, UINT_8_8_8_8 */
        const unsigned long *wd = (const unsigned long *)d;
        for (i = 0; i < n; i++)
            out[i] = (wd[i] >> 8) | ((wd[i] & 0xFF) << 24);
        return 1;
    }
    case (0x80E1 << 16) | 0x8035: {                      /* BGRA, UINT_8_8_8_8 (Zenerchi) */
        const unsigned long *wd = (const unsigned long *)d;
        for (i = 0; i < n; i++) {
            unsigned long v = wd[i];                     /* B G R A → A R G B */
            out[i] = (v >> 24) | ((v >> 8) & 0xFF00) | ((v & 0xFF00) << 8) | (v << 24);
        }
        return 1;
    }
    case (0x1908 << 16) | 0x8367: {                      /* RGBA, UINT_8_8_8_8_REV */
        const unsigned long *wd = (const unsigned long *)d;
        for (i = 0; i < n; i++) {
            unsigned long v = wd[i];                     /* A B G R → A R G B */
            out[i] = (v & 0xFF00FF00UL) | ((v & 0xFF) << 16) | ((v >> 16) & 0xFF);
        }
        return 1;
    }
    case (0x80E1 << 16) | 0x8366: {                      /* BGRA, USHORT_1_5_5_5_REV (ARGB1555) */
        const unsigned short *wd = (const unsigned short *)d;
        for (i = 0; i < n; i++) {
            unsigned long v = wd[i];
            unsigned long r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
            out[i] = ((v & 0x8000) ? 0xFF000000UL : 0) | (((r << 3) | (r >> 2)) << 16) |
                     (((g << 3) | (g >> 2)) << 8) | ((b << 3) | (b >> 2));
        }
        return 1;
    }
    case (0x1907 << 16) | 0x8363: {                      /* RGB, USHORT_5_6_5 */
        const unsigned short *wd = (const unsigned short *)d;
        for (i = 0; i < n; i++) {
            unsigned long v = wd[i];
            unsigned long r = v >> 11, g = (v >> 5) & 63, b = v & 31;
            out[i] = 0xFF000000UL | (((r << 3) | (r >> 2)) << 16) |
                     (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
        }
        return 1;
    }
    case (0x1908 << 16) | 0x8033: {                      /* RGBA, USHORT_4_4_4_4 */
        const unsigned short *wd = (const unsigned short *)d;
        for (i = 0; i < n; i++) {
            unsigned long v = wd[i];
            out[i] = (((v & 15) * 17) << 24) | (((v >> 12) * 17) << 16) |
                     ((((v >> 8) & 15) * 17) << 8) | (((v >> 4) & 15) * 17);
        }
        return 1;
    }
    case (0x1909 << 16) | 0x1401:                        /* LUMINANCE */
    case (0x8049 << 16) | 0x1401:                        /* INTENSITY (octet) */
    case (0x1900 << 16) | 0x1401:                        /* COLOR_INDEX */
    case (0x80E5 << 16) | 0x1401:                        /* COLOR_INDEX8_EXT */
        for (i = 0; i < n; i++)
            out[i] = 0xFF000000UL | (d[i] * 0x010101UL);
        return 1;
    case (0x190A << 16) | 0x1401:                        /* LUMINANCE_ALPHA */
        for (i = 0; i < n; i++, d += 2)
            out[i] = ((unsigned long)d[1] << 24) | (d[0] * 0x010101UL);
        return 1;
    /* H1 : GL_ALPHA n'a plus de cas ici. Le TEX_IMAGE hérité ne transporte que
       du xRGB8888 : blanchir (ou noircir) le niveau serait décider à la place
       du cœur. base_format_ok refuse GL_ALPHA sans la v10 et le rendu d'Apple
       s'en charge. */
    case (0x1903 << 16) | 0x1401:                        /* RED */
        for (i = 0; i < n; i++)
            out[i] = 0xFF000000UL | ((unsigned long)d[i] << 16);
        return 1;
    default:
        return 0;
    }
}

static int base_format_ok(unsigned long f)
{
    /* COLOR_INDEX / INDEX8 : sans la table de couleurs, les envoyer en
       luminance donnait le monde blanc/bruité de Colin McRae (comme les
       quads blancs d'UT2004). On refuse : GLEngine reprend, palette comprise. */
    if (f == 0x1900 || f == 0x80E5)
        return 0;
    f = host_base(f);
    /* H1 : sans la v10, TEX_IMAGE ne transporte que du xRGB8888 — le cœur ne
       pourrait pas recevoir 0x1906 tel quel, et convertir ici reviendrait à
       inventer une couleur. Le rendu d'Apple, lui, est exact. */
    if (f == 0x1906 && !G.v10)
        return 0;
    return (f >= 0x1906 && f <= 0x190A) || f == 0x8049 || (f == 0x1902 && G.tex14);
}

/* Les quatre paramètres que le plugin transmet tels quels (QGPU_TP_*). Le cœur
 * n'accepte que GL_REPEAT, GL_CLAMP et GL_CLAMP_TO_EDGE pour la répétition, et
 * les six filtres d'OpenGL : tout le reste ferait REFUSER LA SOUMISSION, donc
 * couper l'accélération pour tout le processus.
 *
 * VU EN VRAI (scène « v15 ») : un seul glTexParameteri(GL_TEXTURE_WRAP_S,
 * GL_MIRRORED_REPEAT) — une extension que ni GLEngine ni nous ne tenons, mais
 * qu'une application a le droit de DEMANDER — suffisait à faire rejeter le
 * flux et à faire retomber tout le processus sur le rendu logiciel. Un refus
 * propre (repli sur Apple pour cette texture) coûte infiniment moins. */
static int tex_filter_ok(unsigned long f)
{
    return f == 0x2600 || f == 0x2601 || (f >= 0x2700 && f <= 0x2703);
}

static int tex_wrap_ok(unsigned long w)
{
    return w == 0x2900 || w == 0x2901 || w == 0x812F ||
           (G.tex13 && (w == 0x812D || w == 0x8370));   /* v10 : BORDER, MIRRORED */
}

/* Biais de LOD pour l'hôte, qui refuse |biais| > QGPU_MAX_LOD_BIAS. OpenGL
 * borne la SOMME des biais de texture et d'unité à ±GL_MAX_TEXTURE_LOD_BIAS ;
 * chacun est ici borné séparément, ce qui ne change le résultat que pour des
 * sommes au-delà de ±16 — soit plus que les 12 niveaux d'une texture. */
static float lod_bias_clamp(float b)
{
    if (!(b == b))
        return 0.0f;
    return b > QGPU_MAX_LOD_BIAS ? QGPU_MAX_LOD_BIAS :
           b < -QGPU_MAX_LOD_BIAS ? -QGPU_MAX_LOD_BIAS : b;
}

/* Couleur de bordure de GLEngine en mot 0xAARRGGBB (QGPU_TP_BORDER_COLOR). */
static unsigned long tex_border(const unsigned char *gp)
{
    unsigned long v = 0;
    int i;
    for (i = 0; i < 4; i++) {
        float f = GLD_F32(gp, TP_BORDER + 4 * i);
        unsigned long b = f > 0.0f ? (f >= 1.0f ? 255 : (unsigned long)(f * 255.0f + 0.5f)) : 0;
        v |= b << (i == 3 ? 24 : 16 - 8 * i);
    }
    return v;
}

/* Niveaux et bornes de LOD (OpenGL 1.2). Avant la v10 l'hôte ne les connaît
 * pas : il faut alors qu'ils soient à leurs valeurs initiales, sinon le rendu
 * d'Apple reprend la main — jusqu'ici ils étaient IGNORÉS en silence. En v10 ils
 * partent à l'hôte, dans les bornes que le cœur accepte. */
static int tex_lod_ok(const unsigned char *gp)
{
    float mn = GLD_F32(gp, TP_MIN_LOD), mx = GLD_F32(gp, TP_MAX_LOD);
    unsigned long b = U16(gp, TP_BASE_LEVEL), m = U16(gp, TP_MAX_LEVEL);
    if (!G.v10 || !(G.q.caps & QGPU_CAP_GL14))
        return mn == -1000.0f && mx == 1000.0f && b == 0 && m == 1000;
    return mn == mn && mx == mx && mn >= -1e6f && mn <= 1e6f && mx >= -1e6f && mx <= 1e6f &&
           b < DT_LEVELS && m <= 1000;
}

static int tex_params_ok(const unsigned char *gp)
{
    int t3 = GLD_U8(gp, TP_TARGET) == 1;
    /* Avant la v10, GL_CLAMP prend le noir transparent chez l'hôte : une autre
       couleur de bordure reste au rendu d'Apple. */
    if (!G.tex13 && tex_border(gp) &&
        (U16(gp, TP_WRAP_S) == 0x2900 || U16(gp, TP_WRAP_T) == 0x2900 ||
         (t3 && U16(gp, TP_WRAP_R) == 0x2900)))
        return 0;
    if (G.tex14) {
        unsigned long cm = U16(gp, TP_COMPARE_MODE), cf = U16(gp, TP_COMPARE_FUNC);
        unsigned long dm = U16(gp, TP_DEPTH_MODE);
        float lb = GLD_F32(gp, TP_LOD_BIAS);
        if ((cm != 0 && cm != 0x884E) || cf < 0x0200 || cf > 0x0207 ||
            (dm != 0x1909 && dm != 0x8049 && dm != 0x1906) || lb != lb)
            return 0;
    }
    return tex_filter_ok(U16(gp, TP_MIN)) && tex_filter_ok(U16(gp, TP_MAG)) &&
           tex_wrap_ok(U16(gp, TP_WRAP_S)) && tex_wrap_ok(U16(gp, TP_WRAP_T)) &&
           (!t3 || tex_wrap_ok(U16(gp, TP_WRAP_R))) &&
           tex_lod_ok(gp);
}

/* v10 : carte de cube (cible 0 de l'objet de GLEngine) ? */
static int tex_is_cube(const PTex *t)
{
    const unsigned char *gp = (const unsigned char *)GLD_U32(t->drvtex, DT_PARAMS);
    return gp && GLD_U8(gp, TP_TARGET) == 0;
}

/* Texture rectangle (cible 2 de l'objet de GLEngine) ? */
static int tex_is_rect(const PTex *t)
{
    const unsigned char *gp = (const unsigned char *)GLD_U32(t->drvtex, DT_PARAMS);
    return gp && GLD_U8(gp, TP_TARGET) == 2;
}

/* v20 — texture de SURFACE (aglSurfaceTexture → CGLSetParameter 999 →
 * gliSetInteger de GLEngine, docs/re/cmr-rendu-vers-texture.md) : le demi-mot
 * de tête de l'objet de GLEngine porte la sorte en 0x3C00 (0x0400 = surface),
 * le mot +0x08 l'identifiant de la surface CGS du drawable source. Ses niveaux
 * n'ont pas de données : l'image est le tampon avant de ce drawable. */
#define TP_KIND     0x00          /* u8 : bits 0x3c ; 0x04 = texture de surface */
#define TP_SURF_SID 0x08          /* u32 : surface CGS du drawable source */
static int tex_surface(const PTex *t, unsigned long *sid)
{
    const unsigned char *gp = (const unsigned char *)GLD_U32(t->drvtex, DT_PARAMS);
    if (!G.surftex || !gp || (GLD_U8(gp, TP_KIND) & 0x3c) != 0x04)
        return 0;
    if (sid)
        *sid = GLD_U32(gp, TP_SURF_SID);
    return 1;
}
static PCtx *surf_source(unsigned long sid);
static int upload_surftex(PCtx *p, PTex *t, unsigned long sid);
static int upload_pbtex(PCtx *p, PTex *t, io_connect_t port, PCtx *src);

/* Entrée du niveau l de la face f, dans l'objet de GLEngine. */
static const unsigned char *cube_level(const void *drvtex, int f, int l)
{
    const unsigned char *gp = (const unsigned char *)GLD_U32(drvtex, DT_PARAMS);
    return gp + TP_LEVEL0 + f * TP_FACE_SIZE + l * TP_LEVEL_SIZE;
}


/* Complétude d'OpenGL 1.2 : niveau de base, puis, si le filtre de réduction
 * emploie les mipmaps, les niveaux b+1..q avec q = min(b + log2(max(w, h, d)),
 * MAX_LEVEL), chacun de la moitié du précédent. C'est la règle que le cœur de
 * l'hôte applique ; le verdict d'Apple (CTX_TEXTURING) ignore niveau de base
 * et niveau max, et ne connaît pas la 3D (vu en vrai, scène texlod). */
static int tex_complete(const void *drvtex)
{
    const unsigned char *gp = (const unsigned char *)GLD_U32(drvtex, DT_PARAMS);
    const unsigned char *lv;
    unsigned long b, q, w, h, d = 1, m, n, minf;
    int t3;

    if (!gp)
        return 0;
    b = U16(gp, TP_BASE_LEVEL);
    if (b >= DT_LEVELS)
        return 0;
    if (GLD_U8(gp, TP_TARGET) == 0) {
        /* carte de cube : six faces carrées, de même taille, à chaque niveau */
        const unsigned char *e0 = cube_level(drvtex, 0, b);
        int f;
        w = U16(e0, PL_W);
        if (!w || U16(e0, PL_H) != w)
            return 0;
        minf = U16(gp, TP_MIN);
        m = w;
        for (q = b; m > 1; m >>= 1)
            q++;
        if (minf == 0x2600 || minf == 0x2601)
            q = b;
        else if (U16(gp, TP_MAX_LEVEL) < q)
            q = U16(gp, TP_MAX_LEVEL);
        if (q < b || q >= DT_LEVELS)
            return 0;
        for (n = b; n <= q; n++, w = w > 1 ? w / 2 : 1)
            for (f = 0; f < 6; f++) {
                const unsigned char *e = cube_level(drvtex, f, n);
                if (U16(e, PL_W) != w || U16(e, PL_H) != w || !GLD_U32(e, PL_DATA) ||
                    U16(e, PL_FORMAT) != U16(e0, PL_FORMAT))
                    return 0;
            }
        return 1;
    }
    lv = (const unsigned char *)drvtex + DT_LEVEL0 + b * DT_LEVEL_SIZE;
    w = S16(lv, LV_W); h = S16(lv, LV_H);
    if (!w || !h || !GLD_U32(lv, LV_DATA))
        return 0;
    t3 = GLD_U8(gp, TP_TARGET) == 1;
    if (t3) {
        d = U16(gp + TP_LEVEL0 + b * TP_LEVEL_SIZE, PL_D);
        if (!d)
            return 0;
    }
    minf = U16(gp, TP_MIN);
    if (minf == 0x2600 || minf == 0x2601)
        return 1;
    m = w > h ? w : h;
    if (d > m)
        m = d;
    for (q = b; m > 1; m >>= 1)
        q++;
    if (U16(gp, TP_MAX_LEVEL) < q)
        q = U16(gp, TP_MAX_LEVEL);
    if (q < b)
        return 0;
    for (n = b + 1; n <= q; n++) {
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; d = d > 1 ? d / 2 : 1;
        if (n >= DT_LEVELS)
            return 0;
        lv = (const unsigned char *)drvtex + DT_LEVEL0 + n * DT_LEVEL_SIZE;
        if ((unsigned long)S16(lv, LV_W) != w || (unsigned long)S16(lv, LV_H) != h ||
            !GLD_U32(lv, LV_DATA) ||
            (t3 && U16(gp + TP_LEVEL0 + n * TP_LEVEL_SIZE, PL_D) != d))
            return 0;
    }
    return 1;
}

/* Niveau de base défini, même si la chaîne de mipmaps est incomplète.
 * Le MIN_FILTER par défaut d'OpenGL est NEAREST_MIPMAP_LINEAR : une texture
 * à un seul niveau (polices et curseur d'UT2004) est alors « incomplète ».
 * Couper le texturage dessinait des quads de la couleur du sommet — blancs.
 * On garde le niveau de base ; upload_texture rabat le filtre vers LINEAR
 * ou NEAREST, que l'hôte accepte sans mipmaps. */
static int tex_base_ok(const void *drvtex)
{
    const unsigned char *gp = (const unsigned char *)GLD_U32(drvtex, DT_PARAMS);
    const unsigned char *lv;
    unsigned long b;

    if (!gp)
        return 0;
    b = U16(gp, TP_BASE_LEVEL);
    if (b >= DT_LEVELS)
        return 0;
    if (GLD_U8(gp, TP_TARGET) == 0) {
        const unsigned char *e0 = cube_level(drvtex, 0, b);
        return U16(e0, PL_W) && U16(e0, PL_H) == U16(e0, PL_W) && GLD_U32(e0, PL_DATA);
    }
    lv = (const unsigned char *)drvtex + DT_LEVEL0 + b * DT_LEVEL_SIZE;
    return S16(lv, LV_W) > 0 && S16(lv, LV_H) > 0 && GLD_U32(lv, LV_DATA);
}

/* Lot 1 du verdict unique (24/09) : complétude mémorisée par texture et par
 * image. tex_complete relit toute la chaîne de niveaux dans la mémoire de
 * GLEngine, et texturing_on (appelée par unit_textured pour CHAQUE unité),
 * geom_texture_ok et texture_unit_ok la redemandaient plusieurs fois par
 * unité, au dispatch puis au dessin : 26-31 échantillons propres. La réponse
 * ne change qu'avec l'objet de GLEngine, et tout ce qui le touche passe par un
 * crochet qui efface la mémoire (pomppc_texture_changed — niveaux créés,
 * modifiés, détruits, et paramètres —, procédures qui salissent une texture,
 * vidage de l'état hôte). */
#define CP_COMPLETE 1U
#define CP_BASE     2U
static unsigned int tex_cp_fill(PTex *t);
/* HOTINLINE : le cas courant (déjà relevé cette image) en ligne */
HOT unsigned int tex_cp(PTex *t)
{
    return t->cp_frame == G.n_frames + 1 ? t->cp : tex_cp_fill(t);
}
static unsigned int tex_cp_fill(PTex *t)
{
    {
        /* v20 : une texture de surface est complète par construction (un
           niveau, sans mipmaps) ; son image vient de l'hôte (SURF_TEX). */
        t->surf = tex_surface(t, &t->surf_sid);
        if (t->surf)
            SW.any_surftex = 1;         /* 22/10, SWAPLITE */
        if (t->surf)
            t->cp = CP_COMPLETE | CP_BASE;
        else
            t->cp = (tex_complete(t->drvtex) ? CP_COMPLETE : 0) |
                    (tex_base_ok(t->drvtex) ? CP_BASE : 0);
        /* 27/09 (Colin McRae) : cible d'une copie d'écran (glCopyTexImage2D
           d'un rectangle) — le niveau n'a pas de données côté invité, il
           n'existe que sur l'hôte (COPY_TEX, host_only). Sans ceci l'unité était
           coupée : le quad de réduction d'IndirectX partait sans coordonnées de
           texture, et ses cibles 400×300 et 200×150 sortaient blanches. */
        if (!t->surf && t->host_only && t->qtex >= 0 && !(t->cp & CP_BASE)) {
            const unsigned char *gp = (const unsigned char *)GLD_U32(t->drvtex, DT_PARAMS);
            unsigned long minf = gp ? U16(gp, TP_MIN) : 0x2601;
            t->cp = CP_BASE | ((tex_is_rect(t) || minf == 0x2600 || minf == 0x2601) ? CP_COMPLETE : 0);
        }
        t->cp_frame = G.n_frames + 1;
    }
    return t->cp;
}

/* v10 : la texture est-elle une texture 3D (cible de l'objet de GLEngine) ? */
static int tex_is_3d(const PTex *t)
{
    const unsigned char *gp = (const unsigned char *)GLD_U32(t->drvtex, DT_PARAMS);
    return gp && GLD_U8(gp, TP_TARGET) == 1;
}

/* Profondeur et hauteur de tranche du niveau l, dans l'objet de GLEngine. */
static void tex_level_depth(const PTex *t, int l, unsigned long *d, unsigned long *imgh)
{
    const unsigned char *gp = (const unsigned char *)GLD_U32(t->drvtex, DT_PARAMS);
    const unsigned char *pl = gp + TP_LEVEL0 + l * TP_LEVEL_SIZE;
    *d = U16(pl, PL_D);
    *imgh = U16(pl, PL_IMGH);
}

/* ─── R5 (14/10/2026) : PAGINATION DES TEXTURES sous le plafond de l'hôte ───
 *
 * Avec QGPU_MEM_MB=128 (96 Mio par tranche), DOOM 3 essuyait 201 NO_MEM au
 * chargement de Mars City ; chaque texture refusée partait ensuite chez Apple
 * (NO_TEX_NOMEM) et, sous programme ARB, le rendu logiciel de GLEngine
 * découpait les interactions jusqu'à l'exit() de gleBuildInterpolateFunc
 * (docs/re/glengine-exit-interpolateur.md). Un vrai pilote ne rend pas le
 * dessin au logiciel quand sa VRAM est pleine : il évince. Ici de même :
 *  - tex_host_est : ce que le cœur alloue pour la texture (chaque niveau de
 *    chaque face en 32 bits par texel, S3TC décompressé : tex_alloc_level) ;
 *  - G.tex_budget : appris au refus (tex_budget_learn) — les octets de
 *    textures que l'hôte tenait quand il a dit non ;
 *  - tex_make_room : avant un téléversement qui ferait dépasser le budget,
 *    TEX_DESTROY des textures les moins récemment servies (evict_lru, mêmes
 *    protections que l'éviction par identifiants : unités du dessin, textures
 *    « hôte seulement »). Le flux est FIFO : les dessins déjà écrits qui les
 *    échantillonnaient passent avant ; l'invité garde les niveaux, la texture
 *    revient au prochain dessin qui la lie.
 * Ce qui reste refusé malgré tout (rien à évincer) est dessiné par l'hôte
 * avec l'unité coupée (texture incomplète, comme en OpenGL), jamais rendu à
 * Apple. POMPPC_GL_TEXPAGE=0 : l'ancien repli, pour comparer. */
static unsigned long tex_host_est(const PTex *t)
{
    const unsigned char *dt = t->drvtex;
    unsigned long n = 0;
    int l, f;

    if (tex_is_cube(t)) {
        for (f = 0; f < 6; f++)
            for (l = 0; l < DT_LEVELS; l++) {
                const unsigned char *e = cube_level(dt, f, l);
                n += (unsigned long)U16(e, PL_W) * U16(e, PL_H) * 4;
            }
        return n;
    }
    for (l = 0; l < DT_LEVELS; l++) {
        const unsigned char *lv = dt + DT_LEVEL0 + l * DT_LEVEL_SIZE;
        unsigned long w = (unsigned short)S16(lv, LV_W), h = (unsigned short)S16(lv, LV_H);
        unsigned long d = 1, imgh;
        if (!w || !h)
            continue;
        if (l > 0 && tex_is_rect(t))
            break;
        if (tex_is_3d(t))
            tex_level_depth(t, l, &d, &imgh);
        n += w * h * (d ? d : 1) * 4;
    }
    return n;
}

/* Octets de textures tenus par l'hôte, selon nos estimations. */
static unsigned long tex_resident_bytes(void)
{
    const PTex *t;
    unsigned long n = 0;
    for (t = G.textures; t; t = t->next)
        if (t->qtex >= 0)
            n += t->host_bytes;
    return n;
}

#define TEX_BUDGET_MIN (8UL << 20)      /* plancher : ne jamais tout jeter */

/* L'hôte vient de refuser de la mémoire alors que nos textures en tenaient
   `held` octets (sans l'objet refusé) : c'est au plus ce qu'il tient. */
static void tex_budget_learn(unsigned long held, const char *why)
{
    if (!G.texpage)
        return;
    if (held < TEX_BUDGET_MIN)
        held = TEX_BUDGET_MIN;
    if (G.tex_budget && held >= G.tex_budget)
        return;
    G.tex_budget = held;
    G.n_page_learn++;
    gl_note("TEXPAGE budget %lu Kio (%s), image %lu\n", held >> 10, why, G.n_frames);
}

/* Évince (LRU) jusqu'à ce que `need` octets de plus tiennent dans le budget —
   ou, budget inconnu, jusqu'à `force` octets rendus (sondes de surface et de
   programme refusées). `keep` n'est jamais victime. reserve() peut relâcher
   G.mu : l'appelant revalide sa texture. Rend les octets libérés. */
static unsigned long tex_make_room(PCtx *p, const PTex *keep, unsigned long need,
                                   unsigned long force)
{
    unsigned long held, freed = 0;

    if (!G.texpage || (!G.tex_budget && !force))
        return 0;
    if (G.held_frame != G.n_frames + 1) {
        G.held = tex_resident_bytes();  /* une marche de la liste par image */
        G.held_frame = G.n_frames + 1;
    }
    held = G.held;
    for (;;) {
        unsigned long vb = 0;
        long id;
        if (force ? freed >= force : held + need <= G.tex_budget)
            break;
        id = evict_lru(p, keep, &vb);
        if (id < 0)
            break;                      /* plus rien d'évinçable */
        free_tex_id(id);                /* TEX_DESTROY déjà dans le flux */
        freed += vb;
        held = held > vb ? held - vb : 0;
        G.n_page_evict++;
        G.page_evict_kb += vb >> 10;
    }
    G.held = held + need;               /* l'appelant va prendre `need` */
    return freed;
}

/* Empreinte du niveau 0 : pointeur, taille, format, et un échantillon des
 * texels. WC3 remplit l'atlas de polices EN PLACE (même pointeur, mêmes
 * dimensions) : sans les octets, on ne reremplissait jamais et le texte
 * n'apparaissait qu'après un autre dirty (souvent des secondes plus tard). */
static unsigned long tex_lv0_sig(const PTex *t)
{
    const unsigned char *lv = (const unsigned char *)t->drvtex + DT_LEVEL0;
    const unsigned char *d = (const unsigned char *)GLD_U32(lv, LV_DATA);
    unsigned long w = (unsigned short)S16(lv, LV_W);
    unsigned long h = (unsigned short)S16(lv, LV_H);
    unsigned int fmt = U16(lv, LV_FORMAT), type = U16(lv, LV_TYPE);
    unsigned long sig = GLD_U32(lv, LV_DATA) ^ (w << 16) ^ h ^
                        ((unsigned long)fmt << 8) ^ type;
    /* S1 (relecture du 24/09) : sigsetjmp hors d'un &&, et l'empreinte de
       base gardée dans un volatile (un local modifié après sigsetjmp est
       indéterminé au retour de siglongjmp). */
    volatile unsigned long vsig = sig;
    unsigned long n;
    /* (24/09, vitres) : l'empreinte doit être la MÊME au COPY_TEX et au
       dessin suivant, sinon la texture paraît modifiée à chaque copie et
       repart en noir avant chaque COPY_TEX de bord, qui n'écrit qu'une
       colonne : la copie 640×480 était effacée.
       Prey (24/09, 17h49) : sur la cible d'une copie d'écran (_currentRender,
       glTexImage2D(NULL)), la borne calculée dépasse ce que GLEngine a
       réellement alloué (faute en bord de page), et la structure de niveau
       n'a pas de taille en octets connue (docs/re/textures-3d.md) pour la
       borner. Ces texels ne disent de toute façon rien : le contenu à jour
       est sur l'hôte. On ne les lit donc pas quand le niveau part noir
       (upload_blank) ni tant que la texture est « hôte seulement ». Les deux
       côtés restent cohérents (I1) : try_copy_tex pose host_only AVANT de
       recalculer l'empreinte, et host_only ne retombe à 0 qu'avec un dirty
       ou un recalcul (upload_texture, éviction). Une vraie respécification
       (glTexImage2D, glTexSubImage2D) passe par les crochets, qui posent
       dirty : on ne perd que le remplissage en place d'une mémoire cliente,
       sans objet pour une cible de copie. */
    if (d && w && h && !upload_blank && !t->host_only && !(G.texpage && t->copy_dst)) {
        crash_hook_fresh();             /* Prey : gestionnaires avant la 1re image */
        if (sigsetjmp(sig_jmp, 0) != 0) {
            sig_jmp_on = 0;             /* niveau illisible (24/09, DOOM 3) */
            return vsig ^ 0x5a5a5a5aUL;
        }
        sig_thr = self_thr();           /* P3 (relecture du 24/09) ; lot 1 */
        sig_jmp_on = 1;
        /* P4 — `n` est un index d'OCTET, pas un compte de TEXELS. Un niveau
           DXT1 fait 0,5 octet par texel : lire d[w·h−1] lisait à DEUX FOIS la
           taille du niveau — 512 Kio au-delà sur 1024², et à CHAQUE dessin
           (texture_uploadable appelle ceci). Bus error sur UT2004 (S3TC).
           Taille réelle : blocs serrés pour S3TC ; sinon (Prey, 24/09)
           jusqu'au dernier texel de la dernière ligne, LV_ROWPIX × (h − 1) + w
           texels, comme la copie d'upload_texture : le bourrage de fin de la
           dernière ligne n'a pas à être alloué. */
        if (dxt_format(fmt, type)) {
            n = dxt_bytes(fmt, w, h);
        } else {
            unsigned long rp = (unsigned short)S16(lv, LV_ROWPIX);
            unsigned long tb = host_texel_bytes(fmt, type);
            if (rp < w)
                rp = w;
            if (!tb)
                tb = 1;                 /* couple inconnu : la borne la plus basse */
            n = (rp * (h - 1) + w) * tb;
        }
        if (n >= 4)
            sig ^= GLD_U32(d, 0);
        if (n >= 12)
            sig ^= GLD_U32(d, 8);
        if (n > 32)
            sig ^= d[n / 2] | ((unsigned long)d[n - 1] << 16);
        sig_jmp_on = 0;
    }
    return sig;
}

/* Empreinte des paramètres de GLEngine que upload_texture relaie : les mots de
 * TP_WRAP_S (0x10) à TP_DEPTH_MODE (0x48) compris — répétition, filtres,
 * bordure, LOD, biais, niveaux de base et max, comparaison, mode de profondeur.
 * Quinze lectures, sans toucher aux texels : c'est ce qui invalide la mémoire
 * « une fois par image » quand un paramètre change entre deux dessins. */
static unsigned long tex_prm_sig(const unsigned char *gp)
{
    unsigned long s = 0x9e3779b9UL;
    int o;
    for (o = TP_WRAP_S; o <= TP_DEPTH_MODE; o += 4)
        s = ((s << 5) | (s >> 27)) ^ GLD_U32(gp, o);
    return s;
}

/* upload_texture réussira-t-il ? Prédicat PUR (aucune commande, aucune
 * conversion) : le chemin brut doit trancher au changement d'état, où il ne
 * peut plus se dédire. Une texture déjà téléversée et propre est connue bonne. */
static int texture_uploadable_full(PTex *t);
#define US_TOLD 24                      /* écarts TEXMEMO notés en détail */
static struct {
    unsigned long fill, hit, same, diff, told, diff_all, tex_hit, tex_same, unit_hit;
} USC;
static int texture_uploadable(PTex *t)
{
    int memo = 0;

    /* Mémoire par texture et par époque (TEXMEMO) : déjà dite bonne à cette
       image, et aucun crochet (niveaux, paramètres, sous-images) ne l'a
       touchée depuis — le format de base et les paramètres (tex_params_ok)
       n'ont pas pu changer. VERDICTCHECK refait tout et compare. */
    if (G.texmemo && t->qtex >= 0 && !t->dirty && t->ok_frame == G.n_frames + 1 &&
        t->ok_gen == t->hook_gen) {
        if (!G.vcheck) {
            USC.tex_hit++;
            return 1;
        }
        memo = 1;
    }
    if (memo) {
        int r = texture_uploadable_full(t);
        if (r == 1)
            USC.tex_same++;
        else {
            USC.diff++;
            USC.diff_all++;
            if (USC.told < US_TOLD) {
                USC.told++;
                gl_note("TEXMEMO écart texture, image %lu : %08lx gardée bonne, recalcul %d\n",
                        G.n_frames, (unsigned long)t->drvtex, r);
            }
        }
        return r;
    }
    return texture_uploadable_full(t);
}

static int texture_uploadable_full(PTex *t)
{
    /* R5 : une destination de COPY_TEX repart noire (upload_texture) */
    int blank = upload_blank || (G.texpage && t->copy_dst);
    unsigned char *dt = t->drvtex;
    unsigned long base = GLD_U32(dt, DT_BASE_FORMAT);
    unsigned long sid;
    int l;

    /* v20 : texture de surface — ni niveaux ni format côté invité ; il faut
       que le drawable source soit rendu par l'hôte. */
    if (tex_surface(t, &sid)) {
        PCtx *src = surf_source(sid);
        /* Une source attachée connue non-PB suit directement SURFTEX. */
        if ((!src || src->pb_sid == sid) && pb_exists(sid))
            return 1;
        /* 3e passe : SURF_TEX refusé par le plafond (nomem_seen) — Apple
           jusqu'à l'échéance, comme une texture ordinaire */
        if (!G.texpage && t->nomem_until > G.n_frames)
            return no(NO_TEX_NOMEM, (unsigned long)t->qtex, t->nomem_until);
        /* 29/10 (QE, P2) : dans le WindowServer, la source est dans un autre
           processus — toujours servie par l'hôte (upload_remote_surftex) ;
           jamais par Apple, qui lirait la surface comme de la VRAM */
        if (!src && pomppc_ws_process())
            return 1;
        if (!src || src->qctx < 0) {
            /* 3e passe : l'hôte tient la dernière image — voir upload_surftex */
            if (t->qtex >= 0 && t->surf_copied)
                return 1;
            return no(NO_TEX_SURF, sid, src ? 1 : 0);
        }
        if (src->sw > QGPU_MAX_TEX_DIM || src->sh > QGPU_MAX_TEX_DIM)
            return no(NO_TEX_SIZE, src->sw, src->sh);
        return 1;
    }
    /* Reste du 29/09 : l'hôte a refusé sa mémoire (ou toute allocation
       nouvelle en période de pression) — rendue par Apple, nouvel essai à
       l'échéance. */
    /* R5 (14/10) : sous pagination (G.texpage), plus de repli — le
       téléversement évince ce qu'il faut (tex_make_room), et ce que l'hôte
       refuserait encore est dessiné unité coupée, jamais par Apple. */
    if (!G.texpage &&
        (t->nomem_until > G.n_frames || (t->qtex < 0 && G.nomem_until > G.n_frames)))
        return no(NO_TEX_NOMEM, (unsigned long)t->qtex, t->nomem_until);
    if (!GLD_U32(dt, DT_PARAMS) || !base_format_ok(base))
        return no(NO_TEX_BASE, base, 0);
    if (!tex_params_ok((const unsigned char *)GLD_U32(dt, DT_PARAMS)))
        return no(NO_TEX_PARAM, U16((unsigned char *)GLD_U32(dt, DT_PARAMS), TP_WRAP_S),
                  U16((unsigned char *)GLD_U32(dt, DT_PARAMS), TP_MIN));
    if (t->qtex >= 0 && !t->dirty && t->ok_frame == G.n_frames + 1)
        return 1;                       /* déjà vérifiée à cette image */
    if (t->qtex >= 0 && !t->dirty) {
        /* Sonde POMPPC_GL_TEXALWAYS : l'empreinte à quatre points peut manquer
           un remplissage en place (atlas de polices). Tout retéléverser est
           lent mais dit si c'est bien la détection qui laisse l'hôte périmé. */
        static long always = -1;
        if (always < 0) {
            const char *e = getenv("POMPPC_GL_TEXALWAYS");
            always = (e && *e && *e != '0') ? 1 : 0;
        }
        if (always || tex_lv0_sig(t) != t->lv0_sig) {
            t->dirty = 1;
            VD_BUMP();                  /* lot 2 */
        } else {
            t->ok_frame = G.n_frames + 1;
            t->ok_gen = t->hook_gen;
            return 1;
        }
    }
    /* Residency is a cache, not a domain restriction: at most four textures
     * are protected for a draw, out of 128 host slots. */
    if (tex_is_3d(t) && !G.tex3d)
        return no(NO_TEX_TARGET, 2, 0);
    if (tex_is_cube(t)) {
        int f;
        if (!G.cube || S16(dt + DT_LEVEL0, LV_BORDER))
            return no(NO_TEX_TARGET, 1, 0);
        for (f = 0; f < 6; f++)
            for (l = 0; l < DT_LEVELS; l++) {
                const unsigned char *e = cube_level(dt, f, l);
                unsigned long w = U16(e, PL_W), h = U16(e, PL_H);
                if (!w || !h)
                    continue;
                if (w != h || w > QGPU_MAX_TEX_DIM || !GLD_U32(e, PL_DATA) ||
                    U16(e, PL_FORMAT) == 0x1902 ||              /* profondeur : 1D, 2D */
                    (dxt_format(U16(e, PL_FORMAT), U16(e, PL_TYPE))
                         ? !dxt_ok(base, U16(e, PL_FORMAT))
                         : U16(e, PL_ROWPIX) < w ||
                           !host_texel_bytes(U16(e, PL_FORMAT), U16(e, PL_TYPE))))
                    return no(NO_TEX_FORMAT, (U16(e, PL_FORMAT) << 16) | U16(e, PL_TYPE),
                              (f << 16) | w);
            }
        return 1;
    }
    if (tex_is_rect(t) && !G.rect)
        return no(NO_TEX_TARGET, 4, 0);
    for (l = 0; l < DT_LEVELS; l++) {
        unsigned char *lv = dt + DT_LEVEL0 + l * DT_LEVEL_SIZE;
        unsigned long w = S16(lv, LV_W), h = S16(lv, LV_H);
        if (w == 0 || h == 0)
            continue;
        if (l > 0 && tex_is_rect(t))
            break;                      /* rectangle : un seul niveau */
        if (S16(lv, LV_BORDER) || w > QGPU_MAX_TEX_DIM || h > QGPU_MAX_TEX_DIM)
            return no(NO_TEX_SIZE, w, h);
        if (G.v10 && dxt_format(U16(lv, LV_FORMAT), U16(lv, LV_TYPE))) {
            /* S3TC : 2D seulement, format de base assorti */
            if (tex_is_3d(t) || tex_is_rect(t) || !GLD_U32(lv, LV_DATA) ||
                !dxt_ok(base, U16(lv, LV_FORMAT)))
                return no(NO_TEX_FORMAT, (unsigned long)U16(lv, LV_FORMAT) << 16,
                          (host_base(base) << 16) | w);
            continue;
        }
        if (tex_is_3d(t)) {
            unsigned long d, imgh;
            tex_level_depth(t, l, &d, &imgh);
            if (d == 0 || w > QGPU_MAX_TEX_3D_DIM || h > QGPU_MAX_TEX_3D_DIM ||
                d > QGPU_MAX_TEX_3D_DIM || imgh < h)
                return no(NO_TEX_SIZE, w, (h << 16) | d);
        }
        if ((!GLD_U32(lv, LV_DATA) && !blank) ||
            (!blank &&
             (G.v10 ? S16(lv, LV_ROWPIX) < (short)w : S16(lv, LV_ROWPIX) != (short)w)) ||
            !level_convertible(U16(lv, LV_FORMAT), U16(lv, LV_TYPE)) ||
            !depth_pair_ok(host_base(base), U16(lv, LV_FORMAT)) ||
            (U16(lv, LV_FORMAT) == 0x1902 && tex_is_3d(t)))
            return no(NO_TEX_FORMAT, (U16(lv, LV_FORMAT) << 16) | U16(lv, LV_TYPE),
                      ((unsigned long)S16(lv, LV_ROWPIX) << 16) | w);
    }
    return 1;
}

/* Téléverse les niveaux et les paramètres de t si besoin ; 0 = logiciel. */
static int upload_texture_levels(PCtx *p, PTex *t);
/* R5 (14/10) : une destination de COPY_TEX perdue par l'hôte (refus NO_MEM,
   invalidation) repart NOIRE, comme à sa création par try_copy_tex : relire
   ses niveaux invité faisait faute (1024×512 de _currentRender, DOOM 3 à
   128 Mio) — la faute est rattrapée, mais CrashReporter ouvre « a quitté
   inopinément » par-dessus la fenêtre, et toute la présentation directe
   tombait (Swap60 chez Apple à chaque image). La copie suivante la remplit. */
static int upload_texture(PCtx *p, PTex *t)
{
    int blank = upload_blank, r;
    if (G.texpage && t->copy_dst && !t->host_only && (t->dirty || t->qtex < 0))
        upload_blank = 1;
    r = upload_texture_levels(p, t);
    upload_blank = blank;
    return r;
}

/* Contrat logiciel qgpu-core.c, tex_src/unpack_texel : ces formats source
   tous nuls donnent exactement le mot ARGB 0 de QGPU_TEX_NO_DATA. RGB et
   luminance ajoutent un alpha opaque ; S3TC et profondeur gardent leur voie.
   Liste explicite pour qu'une extension de types ne soit pas admise sans
   preuve contre le décodeur réel. */
static int texture_zero_argb(unsigned int fmt, unsigned int type)
{
    if (fmt != 0x1908 && fmt != 0x80E1) /* RGBA, BGRA */
        return 0;
    return type == 0x1401 || type == 0x8035 || type == 0x8367 ||
           type == 0x8033 || type == 0x8034 || type == 0x8365 || type == 0x8366;
}

static int upload_texture_levels(PCtx *p, PTex *t)
{
    unsigned char *dt = t->drvtex;
    unsigned char *gp = (unsigned char *)GLD_U32(dt, DT_PARAMS);
    unsigned long base = GLD_U32(dt, DT_BASE_FORMAT), prm[14], off, *c;
    static const unsigned long keys[14] = {
        QGPU_TP_MIN_FILTER, QGPU_TP_MAG_FILTER, QGPU_TP_WRAP_S, QGPU_TP_WRAP_T,
        QGPU_TP_WRAP_R, QGPU_TP_MIN_LOD, QGPU_TP_MAX_LOD, QGPU_TP_BASE_LEVEL,
        QGPU_TP_MAX_LEVEL, QGPU_TP_BORDER_COLOR, QGPU_TP_LOD_BIAS, QGPU_TP_COMPARE_MODE,
        QGPU_TP_COMPARE_FUNC, QGPU_TP_DEPTH_MODE };
    int l, k, t3 = tex_is_3d(t), rect = tex_is_rect(t);
    unsigned long sid, lost0, est;

    if (tex_surface(t, &sid))
        return upload_surftex(p, t, sid);   /* v20 */
    t->remote = 0;                      /* redevenue ordinaire : sa propre image */
    if (t->qtex >= 0 && !t->dirty && t->prm_valid && t->up_frame == G.n_frames + 1 &&
        gp && t->up_psig == tex_prm_sig(gp))
        return 1;                       /* déjà synchronisée à cette image (24/09),
                                           paramètres inchangés depuis */
    VD_BUMP();                          /* lot 2 : qtex, niveaux, paramètres peuvent bouger */
    if (gp && base_format_ok(base) && !tex_params_ok(gp))
        return no(NO_TEX_PARAM, U16(gp, TP_WRAP_S), U16(gp, TP_MIN));
    if (!gp || !base_format_ok(base)) {
        const unsigned char *lv0 = dt + DT_LEVEL0;
        unsigned long lmask = 0;
        int li;
        for (li = 0; li < DT_LEVELS; li++) {
            const unsigned char *lv = dt + DT_LEVEL0 + li * DT_LEVEL_SIZE;
            if (S16(lv, LV_W) && GLD_U32(lv, LV_DATA))
                lmask |= 1UL << li;
        }
        return no(NO_TEX_BASE, base | (lmask << 16),
                  ((unsigned long)(unsigned short)S16(lv0, LV_W) << 16) |
                  (unsigned short)S16(lv0, LV_H));
    }
    /* R5 (14/10) : pagination — ce que l'hôte va devoir allouer tient-il
       dans le budget appris ? Sinon, évincer d'abord (tex_make_room). Même
       taille qu'avant : le cœur réutilise les niveaux, rien à prendre. */
    est = (t->qtex < 0 || t->dirty) ? tex_host_est(t) : t->host_bytes;
    if (G.texpage && G.tex_budget && (t->qtex < 0 || (t->dirty && est != t->host_bytes))) {
        void *drvtex = t->drvtex;
        unsigned long epoch = tex_del_epoch;
        tex_make_room(p, t, est, 0);
        if (tex_del_epoch != epoch && find_tex(drvtex) != t)
            return no(NO_TEX_ID, 1, 0); /* détruite par un autre fil pendant reserve() */
    }
    if (t->qtex < 0) {
        int three = t3 || tex_is_cube(t) || rect;
        int r = tex_id_reserve(p, t, three ? QGPU_LEN_TEX_CREATE3 : QGPU_LEN_TEX, &c);
        if (!r)
            return no(NO_TEX_ID, 0, 0);
        if (r == 1) {
            if (three) {
                c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_CREATE3, QGPU_LEN_TEX_CREATE3);
                c[1] = t->qtex;
                c[2] = t3 ? QGPU_TT_3D : rect ? QGPU_TT_RECTANGLE : QGPU_TT_CUBE_MAP;
            } else {
                c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX);
                c[1] = t->qtex;
            }
            t->dirty = 1;
            t->prm_valid = 0;
        }
    }
    if (t->dirty)
        t->host_bytes = est;            /* R5 : ce que l'hôte tiendra */
    t->last_use = ++G.tex_clock;
    /* 3e passe (bug hunt du 29/09) : chaque niveau fait arena_alloc, qui peut
       vider le flux ; la soumission peut alors rendre NO_MEM pour CETTE
       texture (nomem_seen) ou faire invalider les miroirs — qui la déclarent
       perdue (lost_gen). La redire propre en fin de boucle effaçait cette
       perte : niveau 0 absent sur l'hôte, pour toujours. */
    lost0 = t->lost_gen;
    /* 4e passe : up_seq n'était posé qu'APRÈS la boucle. Un vidage au milieu
       qui invalidait (broken_all, nomem_seen, check_errors) sautait donc cette
       texture (up_seq ancien < from), lost_gen ne bougeait pas, et la fin de
       boucle la redisait propre. « En cours » = toujours dans la fenêtre ;
       la vraie valeur est posée en fin de boucle. Une texture propre n'est
       pas touchée (sinon toute invalidation la viserait pour toujours). */
    if (t->dirty)
        t->up_seq = ~0UL;
    if (t->dirty) {
        static unsigned texlog;
        const unsigned char *lv0 = dt + DT_LEVEL0;
        if (texlog < 16) {
            gl_note("tex#%u %dx%d base=%lx fmt=%04x type=%04x\n",
                    texlog, (int)S16(lv0, LV_W), (int)S16(lv0, LV_H),
                    base, U16(lv0, LV_FORMAT), U16(lv0, LV_TYPE));
            texlog++;
        }
    }
    if (t->dirty && tex_is_cube(t)) {
        /* carte de cube : les six faces, niveaux lus dans l'objet de GLEngine */
        int f;
        for (f = 0; f < 6; f++)
            for (l = 0; l < DT_LEVELS; l++) {
                const unsigned char *e = cube_level(dt, f, l);
                unsigned long w = U16(e, PL_W), h = U16(e, PL_H);
                unsigned int fmt = U16(e, PL_FORMAT), type = U16(e, PL_TYPE);
                unsigned long bpp = host_texel_bytes(fmt, type);
                unsigned long row = U16(e, PL_ROWPIX) * bpp, size;
                int dxt = dxt_format(fmt, type);
                if (!w || !h)
                    continue;
                if (dxt) {
                    if (!dxt_ok(base, fmt))
                        return no(NO_TEX_FORMAT, (unsigned long)fmt << 16, w);
                    row = 0;
                    size = dxt_bytes(fmt, w, h);
                } else {
                    size = row * (h - 1) + w * bpp;
                }
                if ((!bpp && !dxt) || !GLD_U32(e, PL_DATA) || !arena_alloc(size, &off))
                    return no(NO_TEX_SIZE, w, h);
                memcpy(G.q.win + off, (const void *)GLD_U32(e, PL_DATA), size);
                c = reserve(p, QGPU_LEN_TEX_IMAGE3);
                c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE3, QGPU_LEN_TEX_IMAGE3);
                c[1] = t->qtex; c[2] = QGPU_TT_CUBE_FACE(f); c[3] = l;
                c[4] = w; c[5] = h; c[6] = 1; c[7] = host_base(base); c[8] = fmt; c[9] = type;
                c[10] = G.q.base + off; c[11] = row; c[12] = 0;
                G.n_texuploads++;
            }
        t->up_seq = G.sub_seq;          /* 3e passe : perte ciblée */
        if (t->lost_gen == lost0) {
            t->dirty = 0;
            /* P15 : l'invité vient de redonner le contenu — il n'est plus
               « hôte seulement », la texture redevient évinçable. */
            t->host_only = 0;
            t->lv0_sig = tex_lv0_sig(t);
        }
    }
    if (t->dirty && !tex_is_cube(t)) {  /* cube perdu en route : nouvel essai au prochain */
        for (l = 0; l < DT_LEVELS; l++) {
            unsigned char *lv = dt + DT_LEVEL0 + l * DT_LEVEL_SIZE;
            unsigned long w = S16(lv, LV_W), h = S16(lv, LV_H);
            if (w == 0 || h == 0)
                continue;
            if (l > 0 && rect)
                break;                  /* rectangle : un seul niveau */
            if (S16(lv, LV_BORDER) || w > QGPU_MAX_TEX_DIM || h > QGPU_MAX_TEX_DIM)
                return no(NO_TEX_SIZE, w, h);
            if (G.v10) {
                /* v10 : les données telles quelles, pas de ligne compris ; le
                   cœur de l'hôte convertit (TEX_IMAGE3, 2D). */
                unsigned int fmt = U16(lv, LV_FORMAT), type = U16(lv, LV_TYPE);
                unsigned long bpp = host_texel_bytes(fmt, type);
                unsigned long row = (unsigned long)S16(lv, LV_ROWPIX) * bpp;
                unsigned long dep = 1, imgh = h, img, size;
                int zero_level;
                const unsigned char *d = (const unsigned char *)GLD_U32(lv, LV_DATA);
                if (upload_blank && (unsigned long)S16(lv, LV_ROWPIX) < w)
                    row = w * bpp;          /* niveau sans données : notre pas */
                if (t3)                 /* 3D : profondeur dans l'objet de GLEngine */
                    tex_level_depth(t, l, &dep, &imgh);
                img = row * imgh;
                size = img * (dep - 1) + row * (h - 1) + w * bpp;
                if (dxt_format(fmt, type) && !t3 && d && dxt_ok(base, fmt)) {
                    /* S3TC : les blocs serrés, tels quels */
                    row = 0;
                    size = dxt_bytes(fmt, w, h);
                } else if (!bpp || (!d && !upload_blank) ||
                           (!upload_blank && S16(lv, LV_ROWPIX) < (short)w) || !dep || imgh < h ||
                           !depth_pair_ok(host_base(base), fmt) || (fmt == 0x1902 && t3))
                    return no(NO_TEX_FORMAT, (fmt << 16) | type,
                              ((unsigned long)S16(lv, LV_ROWPIX) << 16) | w);
                /* H1 : GL_ALPHA part tel quel (plus de « blanc + A » ici) —
                   c'est le cœur qui décide de son décodage, et le backend GL
                   qui le prend en format interne GL_ALPHA. */
                if ((fmt == 0x1900 || fmt == 0x80E5 || fmt == 0x8049) && type == 0x1401) {
                    fmt = 0x1909;
                }
                /* Un niveau vierge RGBA/BGRA est défini à zéro par le
                   cœur, sans tampon de taille w*h dans l'arène. En deux
                   moitiés, 1920*1080*4 > l'arène de ~6 Mio ; COPY_TEX
                   était alors refusé avant même de demander le niveau hôte.
                   Ne touche ni cube (branche précédente), ni 3D, ni les
                   formats dont les octets nuls donnent un autre ARGB. */
                zero_level = upload_blank && !t3 && texture_zero_argb(fmt, type);
                if (!zero_level && !arena_alloc(size, &off))
                    return no(NO_TEX_SIZE, w, h);
                if (!upload_blank)
                    crash_hook_fresh();     /* garde sig_jmp ci-dessous */
                if (zero_level) {
                    static unsigned long told;
                    if (told++ < 8)
                        gl_note("TEXTURE vierge sans arene : qtex %ld niveau %d %lux%lu "
                                "base %lx format/type %x/%x (%lu octets source)\n",
                                t->qtex, l, w, h, host_base(base), fmt, type, size);
                    off = QGPU_TEX_NO_DATA;
                } else if (upload_blank) {
                    memset(G.q.win + off, 0, size);     /* COPY_TEX écrasera */
                } else if (sigsetjmp(sig_jmp, 0) == 0) {
                    sig_thr = self_thr();       /* P3 (relecture du 24/09) ; lot 1 */
                    sig_jmp_on = 1;
                    memcpy(G.q.win + off, d, size);
                    sig_jmp_on = 0;
                } else {
                    /* niveau illisible (pages non engagées : cible de copie
                       d'écran dont la copie hôte a été refusée) : NOIR plutôt
                       qu'un refus — refusé, le dessin partait chez Apple, qui
                       lit la même page (Prey, 24/09 : SIGSEGV dans a_quads →
                       rendu d'Apple). */
                    static unsigned long told;
                    sig_jmp_on = 0;
                    if (t->host_only) {
                        /* cible de copie d'écran : le contenu à jour est sur
                           l'hôte (COPY_TEX) — ne pas l'écraser de noir
                           (vitres de DOOM 3, 24/09) */
                        continue;       /* l'espace d'arène réservé est perdu, c'est rare */
                    }
                    memset(G.q.win + off, 0, size);
                    G.n_texblack++;     /* I9 (relecture du 24/09) : compté au bilan */
                    if (told < 3) {
                        told++;
                        gl_note("TEXTURE niveau %lu illisible (%lux%lu) : envoye noir\n", l, w, h);
                    }
                }
                c = reserve(p, QGPU_LEN_TEX_IMAGE3);
                c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE3, QGPU_LEN_TEX_IMAGE3);
                c[1] = t->qtex; c[2] = t3 ? QGPU_TT_3D : rect ? QGPU_TT_RECTANGLE : QGPU_TT_2D;
                c[3] = l;
                c[4] = w; c[5] = h; c[6] = dep; c[7] = host_base(base); c[8] = fmt; c[9] = type;
                c[10] = zero_level ? QGPU_TEX_NO_DATA : G.q.base + off;
                c[11] = row; c[12] = t3 ? img : 0;
                G.n_texuploads++;
                /* 28/10 (Quartz Extreme) : format des textures du compositeur */
                if (pomppc_tracing() && pomppc_ws_process() && G.n_texuploads < 64)
                    pomppc_log("  TEX_IMAGE3 tex %ld %s niveau %lu %lux%lu base %x "
                               "format %x type %x rangée %lu octets\n", t->qtex,
                               t3 ? "3D" : rect ? "rect" : "2D", l, w, h, base, fmt, type, row);
                continue;
            }
            if (!arena_alloc(w * h * 4, &off))
                return no(NO_TEX_SIZE, w, h);
            if (!convert_level(lv, (unsigned long *)(G.q.win + off)))
                return no(NO_TEX_FORMAT, (U16(lv, LV_FORMAT) << 16) | U16(lv, LV_TYPE),
                          ((unsigned long)S16(lv, LV_ROWPIX) << 16) | w);
            c = reserve(p, QGPU_LEN_TEX_IMAGE);
            c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE);
            c[1] = t->qtex; c[2] = l; c[3] = w; c[4] = h;
            /* H1 : plus d'override en 0x1908. GL_ALPHA n'arrive plus jusqu'ici
               (base_format_ok le refuse sans la v10, convert_level ne le sait
               plus convertir) : le format de base part tel quel. */
            c[5] = host_base(base);
            c[6] = G.q.base + off;
            G.n_texuploads++;
        }
        t->up_seq = G.sub_seq;          /* 3e passe : perte ciblée */
        if (t->lost_gen == lost0) {
            t->dirty = 0;
            /* P15 : l'invité vient de redonner le contenu — il n'est plus
               « hôte seulement », la texture redevient évinçable. */
            t->host_only = 0;
            t->lv0_sig = tex_lv0_sig(t);
        }
    }
    prm[0] = U16(gp, TP_MIN);
    /* Filtre mipmap sans la chaîne : l'hôte refuserait la soumission
       (qgpu_texture_levels = 0) et UT2004 n'aurait plus que des quads blancs. */
    if (!(tex_cp(t) & CP_COMPLETE) && prm[0] != 0x2600 && prm[0] != 0x2601)
        prm[0] = (U16(gp, TP_MAG) == 0x2600) ? 0x2600 : 0x2601;
    prm[1] = U16(gp, TP_MAG);
    prm[2] = U16(gp, TP_WRAP_S);
    prm[3] = U16(gp, TP_WRAP_T);
    prm[4] = U16(gp, TP_WRAP_R);
    prm[5] = GLD_U32(gp, TP_MIN_LOD);                 /* bits IEEE, tels quels */
    prm[6] = GLD_U32(gp, TP_MAX_LOD);
    prm[7] = U16(gp, TP_BASE_LEVEL);
    prm[8] = U16(gp, TP_MAX_LEVEL);
    prm[9] = tex_border(gp);
    prm[10] = fbits(lod_bias_clamp(GLD_F32(gp, TP_LOD_BIAS)));
    prm[11] = U16(gp, TP_COMPARE_MODE);
    prm[12] = U16(gp, TP_COMPARE_FUNC);
    prm[13] = U16(gp, TP_DEPTH_MODE);
    if (rect) {
        /* Rectangle : pas de mipmaps, répétitions bornées seulement (le cœur
           refuse le reste, et un refus arrêterait la soumission). */
        if (prm[0] != 0x2600 && prm[0] != 0x2601)
            prm[0] = (prm[0] == 0x2700 || prm[0] == 0x2702) ? 0x2600 : 0x2601;
        if (prm[2] == 0x2901 || prm[2] == 0x8370)
            prm[2] = 0x812F;
        if (prm[3] == 0x2901 || prm[3] == 0x8370)
            prm[3] = 0x812F;
    }
    for (k = 0; k < 14; k++) {
        /* wrap r : 3D seulement ; LOD et niveaux : v10 seulement (avant, ils
           sont forcés aux valeurs initiales par tex_lod_ok) ; bordure : avec
           G.tex13 (sinon, seule la valeur initiale passe, cf. tex_params_ok) ;
           biais et profondeur : avec G.tex14 (sinon le biais est sans effet,
           GL_MAX_TEXTURE_LOD_BIAS valant 0, et la profondeur est refusée).
           Finding 5 (relecture du 29/09) : LOD et niveaux demandent AUSSI
           QGPU_CAP_GL14 — le cœur rend QGPU_ST_BACKEND pour toute clé de
           WRAP_R à DEPTH_MODE sans elle (refus fatal, broken_all dès la
           première texture). Même garde que tex_lod_ok. */
        if ((k == 4 && !t3) || (k >= 5 && !(G.v10 && (G.q.caps & QGPU_CAP_GL14))) ||
            (k == 9 && !G.tex13) ||
            (k >= 10 && !G.tex14))
            continue;
        if (rect && (k == 5 || k == 6 || k == 7 || k == 10))
            continue;                   /* LOD, niveau de base, biais : sans objet */
        if (t->prm_valid && t->prm[k] == prm[k])
            continue;
        c = reserve(p, QGPU_LEN_TEX_PARAM);
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_PARAM, QGPU_LEN_TEX_PARAM);
        c[1] = t->qtex; c[2] = keys[k]; c[3] = prm[k];
        t->prm[k] = prm[k];
    }
    t->prm_valid = 1;
    t->up_frame = G.n_frames + 1;
    t->up_psig = tex_prm_sig(gp);
    return 1;
}

/* ─────────────────────── GL_COMBINE → état qgpu (v5) ───────────────────────
 * GLEngine range les paramètres de combinaison dans le bloc de l'unité
 * (offsets TU_*, relevés par la scène « combprobe » de guest/gltest).
 * Les valeurs hors du domaine du device (fonction inconnue, source croisée
 * d'une autre unité, échelle autre que 1, 2 ou 4) font retomber le dessin sur
 * le rendu d'Apple, comme tout le reste. */
static int combine_fn_code(unsigned long e, int rgb)
{
    switch (e) {
    case 0x1E01: return QGPU_CB_REPLACE;
    case 0x2100: return QGPU_CB_MODULATE;
    case 0x0104: return QGPU_CB_ADD;
    case 0x8574: return QGPU_CB_ADD_SIGNED;
    case 0x8575: return QGPU_CB_INTERPOLATE;
    case 0x84E7: return QGPU_CB_SUBTRACT;
    case 0x86AE: case 0x8740: return rgb ? QGPU_CB_DOT3_RGB : -1;
    case 0x86AF: case 0x8741: return rgb ? QGPU_CB_DOT3_RGBA : -1;
    case 0x8744: return G.combine3 ? QGPU_CB_MODULATE_ADD : -1;
    case 0x8745: return G.combine3 ? QGPU_CB_MODULATE_SIGNED_ADD : -1;
    case 0x8746: return G.combine3 ? QGPU_CB_MODULATE_SUBTRACT : -1;
    default:     return -1;
    }
}

static int combine_src_code(unsigned long e, int unit)
{
    switch (e) {
    case 0x1702: return QGPU_CS_TEXTURE;          /* GL_TEXTURE */
    case 0x8576: return QGPU_CS_CONSTANT;
    case 0x8577: return QGPU_CS_PRIMARY;
    case 0x8578: return QGPU_CS_PREVIOUS;
    default:
        /* GL_TEXTUREn (crossbar, OpenGL 1.4) : sa propre unité est GL_TEXTURE ;
           une autre, jusqu'à la 4e, passe au device v12 (QGPU_CS_TEXTURE0 + n) ;
           au-delà, ou avant la v12, le rendu d'Apple reprend la main. */
        if (e >= 0x84C0 && e < 0x84C0 + GL_MAX_TEXUNITS) {
            int n = (int)(e - 0x84C0);
            if (n == unit)
                return QGPU_CS_TEXTURE;
            if (G.xbar && n < 4)                /* champ source de 3 bits : unités 0..3 */
                return QGPU_CS_TEXTURE0 + n;
        }
        return -1;
    }
}

static int combine_scale_code(float f)
{
    if (f > 0.5f && f < 1.5f) return 0;
    if (f > 1.5f && f < 2.5f) return 1;
    if (f > 3.5f && f < 4.5f) return 2;
    return -1;
}

/* Remplit tu->combine et tu->combine_src ; 0 si l'unité sort du domaine. */
static int combine_ok(const unsigned char *us, int unit, TexUnit *tu)
{
    int frgb = combine_fn_code(U16(us, TU_COMBINE_RGB), 1);
    int fa = combine_fn_code(U16(us, TU_COMBINE_A), 0);
    int rs = combine_scale_code(GLD_F32(us, TU_RGB_SCALE));
    int as = combine_scale_code(GLD_F32(us, TU_ALPHA_SCALE));
    unsigned long src = 0, literals = 0;
    int i;

    if (frgb < 0 || fa < 0 || rs < 0 || as < 0)
        return no(NO_TEX_COMBINE, (U16(us, TU_COMBINE_RGB) << 16) | U16(us, TU_COMBINE_A), unit);
    for (i = 0; i < 3; i++) {
        int sr = combine_src_code(U16(us, TU_SRC0_RGB + 2 * i), unit);
        int sa = combine_src_code(U16(us, TU_SRC0_A + 2 * i), unit);
        if (G.combine3 && U16(us, TU_SRC0_RGB + 2 * i) <= 1) {
            literals |= QGPU_COMBINE_LITERAL_RGB(i, U16(us, TU_SRC0_RGB + 2 * i) + 1);
            sr = 0;
        }
        if (G.combine3 && U16(us, TU_SRC0_A + 2 * i) <= 1) {
            literals |= QGPU_COMBINE_LITERAL_A(i, U16(us, TU_SRC0_A + 2 * i) + 1);
            sa = 0;
        }
        unsigned long orgb = U16(us, TU_OP0_RGB + 2 * i);
        unsigned long oa = U16(us, TU_OP0_A + 2 * i);
        if (sr < 0 || sa < 0 || orgb < 0x300 || orgb > 0x303 || (oa != 0x302 && oa != 0x303))
            return no(NO_TEX_COMBINE, (orgb << 16) | oa, unit);
        src |= QGPU_COMBINE_SRC_RGB(i, sr, orgb - 0x300);
        src |= QGPU_COMBINE_SRC_A(i, sa, oa == 0x303 ? QGPU_CA_ONE_MINUS_ALPHA : QGPU_CA_ALPHA);
    }
    tu->combine = QGPU_COMBINE(frgb, fa, rs, as) | literals;
    tu->combine_src = src;
    return 1;
}

/* Sonde (relevé seulement, POMPPC_GL_T3DDUMP=1 avec POMPPC_GLTRACE) : quand
   une unité a une cible cube, 3D ou rectangle active, vide la table des
   textures liées de l'unité, son bloc d'état, et pour chaque emplacement non
   nul l'objet texture du GLDriver, ses paramètres et le début des données des
   deux premiers niveaux. C'est ce qui établit, sans rien deviner, où GLEngine
   range une texture 3D et sa profondeur (docs/re/textures-3d.md). */
static void target_probe(PCtx *p, int u, unsigned long mask, unsigned long units)
{
    static int shots, on = -1;          /* lot 1 : getenv une fois, pas par unité */
    char tag[32];
    int k, l;
    if (on < 0)
        on = getenv("POMPPC_GL_T3DDUMP") != 0;
    if (!on || shots++ >= 2 || !units)
        return;
    pomppc_log("SONDE cible : unité %d masque %02lx table %08lx\n", u, mask, units);
    for (k = 0; k < 5; k++)
        pomppc_log("  emplacement %d : %08lx\n", k, GLD_U32(units, u * 0x14 + k * 4));
    pomppc_dump("cible-unite", gls(p) + GS_TEXUNIT0 + u * GS_TEXUNIT_SIZE, GS_TEXUNIT_SIZE);
    for (k = 0; k < 5; k++) {
        unsigned char *dt = (unsigned char *)GLD_U32(units, u * 0x14 + k * 4);
        if (!dt)
            continue;
        sprintf(tag, "cible-dt%d", k);
        pomppc_dump(tag, dt, 0x600);
        if (GLD_U32(dt, DT_PARAMS)) {
            sprintf(tag, "cible-prm%d", k);
            pomppc_dump(tag, (void *)GLD_U32(dt, DT_PARAMS), 0x100);
        }
        for (l = 0; l < 2; l++) {
            unsigned char *lv = dt + DT_LEVEL0 + l * DT_LEVEL_SIZE;
            if (!GLD_U32(lv, LV_DATA))
                continue;
            sprintf(tag, "cible-dt%d-niv%d", k, l);
            pomppc_dump(tag, (void *)GLD_U32(lv, LV_DATA), 0x100);
        }
    }
}

/* Objet texture du GLDriver lié à l'unité u pour la cible active, ou 0.
 * `*mask` reçoit les cibles activées (bits TU_ENABLE). */
/* Emplacement de CTX_TEXUNITS de la cible EFFECTIVE d'une unité, selon la
 * priorité d'OpenGL (cube > 3D > rectangle > 2D > 1D) : le bit 1<<k de
 * TU_ENABLE correspond à l'emplacement k (relevé, docs/re/textures-3d.md).
 * -1 : la cible effective n'est pas tenue (cube, rectangle ; 3D sans l'hôte). */
HOT int unit_slot(unsigned long m)
{
    if (m & 1)
        return G.cube ? 0 : -1;                     /* carte de cube (v10) */
    if (m & 2)
        return G.tex3d ? 1 : -1;                    /* 3D (v10) */
    if (m & 4)
        return G.rect ? 2 : -1;                     /* rectangle (v20 côté plugin) */
    return (m & 8) ? 3 : 4;                         /* 2D, 1D */
}

/* v16 : masque de cibles de l'unité u — TU_ENABLE, ou, sous un programme de
 * fragments actif, la cible que le TEXTE échantillonne (texture[u], 2D…) :
 * Direct3D n'allume jamais GL_TEXTURE_2D, et sous programme glEnable ne
 * compte pas. Une unité que le texte ne lit pas est coupée. */
HOT unsigned long unit_mask(PCtx *p, int u)
{
    if (G.prog && p->fp_on && p->fp_rec && !p->fp_rec->refused)
        return u < IMG_UNITS ? p->fp_rec->fp_unit[u] : 0;
    return GLD_U32(gls(p) + GS_TEXUNIT0 + u * GS_TEXUNIT_SIZE, TU_ENABLE) & 0x1f;
}

static void *unit_drvtex(PCtx *p, int u, unsigned long *mask)
{
    unsigned long m = unit_mask(p, u);
    unsigned long units = GLD_U32(p->ctx, CTX_TEXUNITS);
    *mask = m;
    if (m & 0x7)
        target_probe(p, u, m, units);
    if (!m || unit_slot(m) < 0 || !units)
        return 0;
    return (void *)GLD_U32(units, u * 0x14 + unit_slot(m) * 4);
}

/* ─── Mémoire des unités (POMPPC_GL_TEXMEMO, 26/09) ───
 * Un verdict (pomppc_geom_dispatch, ou geom_draw_client_unsafe qui recalcule)
 * relisait la table des unités de GLEngine une dizaine de fois : texturing_on
 * dans geom_texture_ok, dans texture_ok, puis une fois PAR UNITÉ dans
 * geom_format (unit_textured : N², 8 × 8 unit_mask, find_tex, tex_cp), et
 * unit_drvtex / intern_tex / find_tex dans chaque boucle. Rien de tout cela ne
 * bouge pendant un verdict (G.mu tenu, fil de l'application dans le plugin) :
 * le relevé est fait une fois (us_fill) et relu. Il n'est valable qu'entre
 * us_open et us_close, pour le même contexte, le même programme de fragments
 * (unit_mask le lit, prog_sync peut le refuser), la même table d'unités, et
 * tant qu'aucune texture n'a été détruite (tex_del_epoch : un PTex libéré).
 * Hors verdict (autres appelants), tout se relit comme avant.
 * VERDICTCHECK=1 refait le relevé à chaque reprise et compte les écarts
 * (lignes TEXMEMO de la note). */
typedef struct UScan {
    PCtx          *p;
    unsigned long  seq, del;            /* verdict, destructions au relevé */
    const PProg   *fp_rec;              /* programme dont unit_mask a lu les unités */
    unsigned long  units;               /* CTX_TEXUNITS */
    int            on;                  /* texturing_on */
    unsigned long  mask[IMG_UNITS];         /* unit_mask (v21 : 16 unités d'image) */
    void          *dt[IMG_UNITS];           /* unit_drvtex */
    PTex          *t[IMG_UNITS];            /* find_tex(dt) ; intern_tex à la demande */
} UScan;
static UScan US;
static unsigned long us_seq;            /* un par verdict ouvert */
static int us_now;                      /* un verdict est ouvert */
/* tex_del_epoch : déclaré avec vd_epoch */

HOT const PProg *us_fp(PCtx *p)
{
    return (G.prog && p->fp_on && p->fp_rec && !p->fp_rec->refused) ? p->fp_rec : 0;
}

static void us_fill(PCtx *p, UScan *s)
{
    unsigned long units = GLD_U32(p->ctx, CTX_TEXUNITS);
    int u;
    /* 22/10 — UTILISATION APRÈS LIBÉRATION. us_del était remis à l'époque
       courante à chaque unité parcourue, même quand l'unité n'avait pas de
       texture (rien relu) : le couple (us_dt, us_t) d'avant une destruction y
       survivait, déclaré frais. GLEngine redonne volontiers la même adresse à
       la texture suivante (créer, employer, détruire à chaque image :
       swapbench SWB_TEXDEL=1, défaut de 20261021-d3p) : même `dt`, PTex
       libéré repris, tex_cp_fill → tex_surface sur la mémoire rendue (SIGBUS
       dans gldUpdateDispatch, aussi sans aucun levier ; POMPPC_GL_TEXMEMO=0
       l'évitait). Une mémoire d'une époque passée est maintenant effacée pour
       toute unité qui n'est pas relue. */
    int stale = s == &US && p->us_del != tex_del_epoch;
    s->p = p;
    s->seq = us_seq;
    s->del = tex_del_epoch;
    s->fp_rec = us_fp(p);
    s->units = units;
    s->on = 0;
    for (u = SCAN_N(p); u < IMG_UNITS; u++) {       /* v21 : hors relevé */
        s->mask[u] = 0;
        s->dt[u] = 0;
        s->t[u] = 0;
        if (stale) {
            p->us_dt[u] = 0;
            p->us_t[u] = 0;
        }
    }
    for (u = 0; u < SCAN_N(p); u++) {
        unsigned long m = unit_mask(p, u);
        void *dt = 0;
        PTex *t = 0;
        if (m & 0x7)
            target_probe(p, u, m, units);
        if (m && unit_slot(m) >= 0 && units)
            dt = (void *)GLD_U32(units, u * 0x14 + unit_slot(m) * 4);
        if (dt) {
            /* même objet qu'au dernier relevé de cette unité, aucun PTex
               libéré depuis : même PTex, sans passer par la table */
            if (s != &US) {
                t = find_tex(dt);       /* relevé de contrôle : tout relire */
            } else if (p->us_dt[u] == dt && p->us_t[u] && p->us_del == tex_del_epoch) {
                t = p->us_t[u];
                USC.unit_hit++;
            } else {
                t = find_tex(dt);
                p->us_dt[u] = dt;
                p->us_t[u] = t;
            }
        } else if (stale) {
            p->us_dt[u] = 0;            /* 22/10 : voir plus haut */
            p->us_t[u] = 0;
        }
        s->mask[u] = m;
        s->dt[u] = dt;
        s->t[u] = t;
        if (s == &US)
            p->us_del = tex_del_epoch;
        /* texturing_on, sans s'arrêter à la première unité (même résultat) */
        if (!s->on && m) {
            if (unit_slot(m) < 0 || !units)
                s->on = 1;
            else if (dt && (t ? tex_cp(t) != 0 : (tex_complete(dt) || tex_base_ok(dt))))
                s->on = 1;
        }
    }
}

static void us_open(void)
{
    us_seq++;
    us_now = G.texmemo;
}

static void us_close(void)
{
    us_now = 0;
}

/* Le relevé du verdict en cours, ou 0 (mémoire éteinte, hors verdict). */
static UScan *us_get(PCtx *p)
{
    if (!us_now)
        return 0;
    if (US.p != p || US.seq != us_seq || US.del != tex_del_epoch || US.fp_rec != us_fp(p) ||
        US.units != GLD_U32(p->ctx, CTX_TEXUNITS)) {
        us_fill(p, &US);
        USC.fill++;
        return &US;
    }
    USC.hit++;
    if (G.vcheck) {                     /* contrôle : le relevé tient-il encore ? */
        UScan f;
        int u, d;
        us_fill(p, &f);
        d = f.on != US.on;
        for (u = 0; u < SCAN_N(p); u++)
            if (f.mask[u] != US.mask[u] || f.dt[u] != US.dt[u] ||
                (f.t[u] && f.t[u] != US.t[u]))
                d |= 2 << u;
        if (!d) {
            USC.same++;
        } else {
            USC.diff++;
            USC.diff_all++;
            if (USC.told < US_TOLD) {
                USC.told++;
                gl_note("TEXMEMO écart, image %lu : 0x%x (texturage %d -> %d)\n",
                        G.n_frames, d, US.on, f.on);
            }
            US = f;                     /* on continue sur le relevé frais */
        }
    }
    return &US;
}

/* PTex de l'unité u (intern_tex à la demande, comme les boucles d'origine). */
static PTex *us_tex(UScan *s, int u)
{
    if (!s->t[u] && s->dt[u]) {
        s->t[u] = intern_tex(s->dt[u]);
        if (s == &US && s->p) {
            s->p->us_dt[u] = s->dt[u];
            s->p->us_t[u] = s->t[u];
        }
    }
    return s->t[u];
}

/* Texturage effectif. CTX_TEXTURING est calculé par le rendu d'Apple, qui ne
 * connaît pas la 3D : une unité dont la seule texture est 3D l'y laisse à 0
 * (vu en vrai, sonde t3dprobe). On le complète donc nous-mêmes. */
static int texturing_on(PCtx *p)
{
    unsigned long units;
    int u;
    UScan *sc = us_get(p);
    if (sc)
        return sc->on;
    units = GLD_U32(p->ctx, CTX_TEXUNITS);
    for (u = 0; u < SCAN_N(p); u++) {
        unsigned long m = unit_mask(p, u);
        void *dt;
        if (!m)
            continue;
        /* cible que nous ne tenons pas : laisser texture_ok / geom_texture_ok
           la refuser (repli sur Apple), jamais la dessiner sans texture */
        if (unit_slot(m) < 0 || !units)
            return 1;
        dt = (void *)GLD_U32(units, u * 0x14 + unit_slot(m) * 4);
        if (dt) {
            PTex *t = find_tex(dt);     /* lot 1 : mémoire par image */
            if (t ? tex_cp(t) != 0 : (tex_complete(dt) || tex_base_ok(dt)))
                return 1;
        }
    }
    return 0;
}

/* Unité u : texture et environnement ; 0 = hors domaine (logiciel). */
static int texture_unit_ok(PCtx *p, int u, TexUnit *tu)
{
    unsigned char *g = gls(p);
    unsigned char *us = g + GS_TEXUNIT0 + u * GS_TEXUNIT_SIZE;
    UScan *sc = us_get(p);
    unsigned long mask = sc ? sc->mask[u] : unit_mask(p, u);
    unsigned long units = sc ? sc->units : GLD_U32(p->ctx, CTX_TEXUNITS);
    unsigned long env = u < QGPU_MAX_UNITS ? U16(us, TU_ENV_MODE) : 0x2100;
    /* v16 : sous un programme de fragments, l'environnement est ignoré par
       l'hôte — on ne le valide pas, il peut porter n'importe quoi */
    int fp = G.prog && p->fp_on && p->fp_rec && !p->fp_rec->refused;
    const float *ec;
    void *dt;

    tu->t = 0;
    if (!mask)
        return 1;                                   /* unité coupée */
    if (unit_slot(mask) < 0 || !units) {             /* cube, rectangle (3D sans v10) */
        target_probe(p, u, mask, units);
        return no(NO_TEX_TARGET, mask, units);
    }
    if (fp)
        env = 0x2100;                               /* ignoré par l'hôte : MODULATE */
    if (env != 0x2100 && env != 0x2101 && env != 0x0BE2 && env != 0x1E01 &&
        env != 0x0104 && env != 0x8570)
        return no(NO_TEX_ENV, env, u);
    tu->combine = QGPU_COMBINE_DEFAULT;
    tu->combine_src = QGPU_COMBINE_SRC_DEFAULT;
    if (env == 0x8570 && !combine_ok(us, u, tu))
        return 0;
    if (sc) {
        dt = sc->dt[u];
        tu->t = us_tex(sc, u);
    } else {
        dt = (void *)GLD_U32(units, u * 0x14 + unit_slot(mask) * 4);
        tu->t = dt ? intern_tex(dt) : 0;
    }
    if (!tu->t)
        return no(NO_TEX_UNKNOWN, (unsigned long)dt, mask);
    /* Texture sans image (jamais définie) : OpenGL la dit incomplète et coupe
       le texturage de CETTE unité, sans toucher aux autres. Marble Blast
       laisse ainsi des unités actives sans texture. S'il y a un niveau de
       base, on s'en sert (filtre mipmap rabattu) au lieu de dessiner blanc. */
    if (!(tex_cp(tu->t) & CP_COMPLETE)) {
        if (!(tex_cp(tu->t) & CP_BASE)) {
            static int probe = -1, nseen;
            static void *seen[64];
            int k;
            if (probe < 0)
                probe = getenv("POMPPC_GL_UNITPROBE") && getenv("POMPPC_GL_UNITPROBE")[0] == '1';
            for (k = 0; k < nseen && seen[k] != tu->t->drvtex; k++)
                ;
            if (probe && k == nseen && nseen < 64) {
                /* 27/09, sonde POMPPC_GL_UNITPROBE=1 : unité coupée faute de
                   niveau — ce qu'est la texture, une fois par objet */
                const unsigned char *gp0 = (const unsigned char *)GLD_U32(tu->t->drvtex, DT_PARAMS);
                const unsigned char *lv0 = (const unsigned char *)tu->t->drvtex + DT_LEVEL0;
                seen[nseen++] = tu->t->drvtex;
                gl_note("UNITE coupée u%d masque %lx fp %d : dt %p cible %u sorte %02x niv0 %dx%d données %08lx "
                        "(GLEngine %ux%u %08lx) qtex %ld host_only %d image %lu\n",
                        u, mask, fp, tu->t->drvtex, gp0 ? GLD_U8(gp0, TP_TARGET) : 99,
                        gp0 ? GLD_U8(gp0, TP_KIND) : 0, (int)S16(lv0, LV_W), (int)S16(lv0, LV_H),
                        GLD_U32(lv0, LV_DATA), gp0 ? U16(gp0 + TP_LEVEL0, PL_W) : 0,
                        gp0 ? U16(gp0 + TP_LEVEL0, PL_H) : 0, gp0 ? GLD_U32(gp0 + TP_LEVEL0, PL_DATA) : 0,
                        (long)tu->t->qtex, tu->t->host_only, G.n_frames);
            }
            tu->t = 0;
            G.n_tex_incomplete++;
            return 1;
        }
        G.n_tex_incomplete++;
    }
    if (!upload_texture(p, tu->t))
        return 0;
    tu->env_mode = env;
    tu->env_color = 0;
    if (u < QGPU_MAX_UNITS) {
        ec = (const float *)(us + TU_ENV_COLOR);
        tu->env_color = (to_u8(ec[3]) << 24) | (to_u8(ec[0]) << 16) | (to_u8(ec[1]) << 8) | to_u8(ec[2]);
    }
    return 1;
}

/* Le texturage en cours relève-t-il du domaine accéléré ? Remplit ti. */
static int texture_ok(PCtx *p, TexInfo *ti)
{
    int i;
    UScan *sc;

    for (i = 0; i < IMG_UNITS; i++)
        ti->u[i].t = 0;
    prog_state(p);                                  /* v16 : unit_mask en dépend */
    if (!texturing_on(p))
        return 1;                                   /* pas de texture : dessin simple */
    sc = us_get(p);
    for (i = UNIT_LIM(p); i < SCAN_N(p); i++)
        if (sc ? sc->mask[i] : unit_mask(p, i))
            return no(NO_TEX_UNITS, i, 0);          /* au-delà du device : logiciel */
    for (i = 0; i < SCAN_N(p); i++)
        if (!texture_unit_ok(p, i, &ti->u[i]))
            return 0;
    cube_probe(p, ti, "texture_ok");
    draw_probe(p, ti);
    return 1;
}

static void destroy_surface(PCtx *p)
{
    unsigned long *c;
    if (p->surf < 0)
        return;
    c = reserve(p, QGPU_LEN_SURF);
    c[0] = QGPU_CMD_HDR(QGPU_OP_SURF_DESTROY, QGPU_LEN_SURF);
    c[1] = p->surf;
    G.surf_used &= ~(1UL << (p->surf - G.q.surf_base));
    p->surf = -1;
}

/* Surface hôte à la taille du drawable ; 0 si impossible. */
static int ensure_surface(PCtx *p)
{
    unsigned long w = GLD_U32(p->ctx, CTX_WIDTH), h = GLD_U32(p->ctx, CTX_HEIGHT);
    unsigned long *c;
    int want_stencil, surf_retry = 0;

    if (p->qctx < 0 || w == 0 || h == 0 || w > QGPU_MAX_SURF_DIM || h > QGPU_MAX_SURF_DIM)
        return 0;
    /* stencil de 8 bits logé dans une profondeur de 32 bits (cas du GLDriver d'Apple) */
    /* (le tampon invité lui-même n'est alloué par Apple qu'à son premier usage :
       ne pas l'exiger ici — la synchronisation saute un tampon absent) */
    want_stencil = GLD_U32(p->ctx, CTX_STENCIL_BITS) == 8 &&
                   GLD_U32(p->ctx, CTX_DEPTH_BITS) == 32;
    if (p->surf >= 0 && p->sw == w && p->sh == h && p->stencil == want_stencil)
        return 1;
    /* reste du 29/09 : plafond mémoire hôte — pas de nouvelle surface avant
       l'échéance ; le contexte est rendu par Apple en attendant. */
    if (!G.texpage && (p->nomem_until > G.n_frames || G.nomem_until > G.n_frames))
        return 0;
    destroy_surface(p);
retry_surf:
    p->surf = alloc_id(&G.surf_used, G.q.surf_base, QGPU_CLIENT_SURF_IDS);
    if (p->surf < 0)
        return 0;
    /* SONDE (reste du 29/09) : un SURF_CREATE refusé par le plafond (NO_MEM,
       non fatal) laisserait le SURF_BIND et les dessins qui suivent sans
       surface — NO_SURF, fatal. On le soumet seul, synchrone, et on ne lie
       que si l'hôte l'a créée. Rare : à la création et au redimensionnement. */
    {
        long st;
        flush();
        if (G.dead || p->broken || p->qctx < 0) {
            G.surf_used &= ~(1UL << (p->surf - G.q.surf_base));
            p->surf = -1;
            return 0;
        }
        c = reserve(p, QGPU_LEN_SURF_CREATE);
        c[0] = QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE);
        c[1] = p->surf;
        c[2] = w;
        c[3] = h;
        c[4] = QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH |
               (want_stencil ? QGPU_FMT_FLAG_STENCIL : 0);
        st = submit_probe();
        if (st != QGPU_ST_OK) {
            G.surf_used &= ~(1UL << (p->surf - G.q.surf_base));
            gl_note("SURF_CREATE %ld (%lux%lu) refusé : statut %ld\n", p->surf, w, h, st);
            p->surf = -1;
            if (st == QGPU_ST_NO_MEM) {
                /* R5 (14/10) : sous pagination, des textures cèdent la
                   place (couleur + profondeur, 8 octets par pixel) et la
                   surface est redemandée une fois — un contexte rendu par
                   Apple, c'est tout son rendu au logiciel. */
                if (G.texpage && !surf_retry) {
                    surf_retry = 1;
                    G.n_page_retry++;
                    tex_budget_learn(tex_resident_bytes() / 16 * 15, "surface refusée");
                    if (tex_make_room(p, NULL, 0, w * h * 8))
                        goto retry_surf;
                }
                p->nomem_until = G.n_frames + NOMEM_BACKOFF;
                G.nomem_until = p->nomem_until;
            } else {
                p->broken = 1;          /* comme broken_all l'aurait fait */
            }
            return 0;
        }
        c = reserve(p, QGPU_LEN_SURF);
        c[0] = QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF);
        c[1] = p->surf;
    }
    p->stencil = want_stencil;
    p->sw = w;
    p->sh = h;
    p->color = SW_NEWER;
    p->depth = SW_NEWER;
    p->draw_seen = sw_color(p);
    return 1;
}

/* ───────────────────────────── synchronisation ───────────────────────────── */

/* 3e passe — TRANSFERTS PAR BANDES. Au-delà d'une moitié d'arène (6 Mio :
 * 1600×1200 en 32 bits), P16 laissait encore passer « SYNCED sans rien
 * transférer » : le téléversement ou la relecture d'une image entière ne
 * tenait pas, et on se déclarait synchronisé pour ne pas vider le flux à
 * chaque dessin — l'hôte dessinait alors sur un contenu non initialisé.
 * SURF/DEPTH/STENCIL_UPLOAD et les READBACK prennent x, y, w, h : on découpe
 * en bandes de lignes qui tiennent dans l'arène, chacune sa commande (et, en
 * relecture, sa copie différée — arena_alloc vide le flux quand MAX_POST est
 * atteint). Lignes de l'invité et de l'hôte ont la même origine (y = 0 : haut
 * de l'image), comme pour le transfert entier. */
static unsigned long band_rows(unsigned long rowbytes)
{
    unsigned long room = G.half > ARENA_OFF ? G.half - ARENA_OFF : 0;
    unsigned long n = rowbytes ? room / ((rowbytes + 3) & ~3UL) : 0;
    return n ? n : 1;
}

/* Téléverse l'image de la surface depuis `src` (pas `srow`), par bandes.
   `kind` : 0 couleur, 1 profondeur, 2 stencil. Rend 1 si tout est parti. */
static int upload_bands(PCtx *p, int kind, const unsigned char *src, unsigned long srow,
                        unsigned long bpp)
{
    unsigned long w = p->sw, h = p->sh, y0, n, rows = band_rows(w * bpp), off, y, x, *c;
    /* 29/10 (QE, P2) : tampon privé plus petit que la surface (fenêtre
       agrandie sans rattachement) — ne jamais lire au-delà ; vu en vrai,
       Marble Blast en fenêtre 800×600 lu en 1024×768 */
    if (p->fullscreen_buf && kind == 0 &&
        (w > p->fullscreen_w || h > p->fullscreen_h || srow > p->fullscreen_w * 4)) {
        static int told;
        if (told++ < 4)
            pomppc_log("POMPPC: tampon privé %lux%lu, surface %lux%lu au pas %lu : copie refusée\n",
                       p->fullscreen_w, p->fullscreen_h, w, h, srow);
        return 1;
    }
    float inv = (kind == 1 && bpp == 4) ? 1.0f / GLD_F32(p->ctx, CTX_DEPTH_SCALE) : 0.0f;
    for (y0 = 0; y0 < h; y0 += n) {
        n = h - y0 < rows ? h - y0 : rows;
        if (!arena_alloc(n * w * bpp, &off))
            return 0;
        for (y = 0; y < n; y++) {
            const unsigned char *sl = src + (y0 + y) * srow;
            unsigned char *d = G.q.win + off + y * w * bpp;
            if (kind == 0 || bpp == 2) {
                memcpy(d, sl, w * bpp);
            } else if (kind == 1) {
                const unsigned long *sv = (const unsigned long *)sl;
                float *df = (float *)d;
                if (p->stencil) {
                    for (x = 0; x < w; x++)
                        df[x] = clamp01((sv[x] & 0xFFFFFF00UL) * inv);
                } else {
                    for (x = 0; x < w; x++)
                        df[x] = clamp01(sv[x] * inv);
                }
            } else {
                const unsigned long *sv = (const unsigned long *)sl;
                unsigned long *dd = (unsigned long *)d;
                for (x = 0; x < w; x++)
                    dd[x] = sv[x] & 0xFF;
            }
        }
        {
            unsigned long op = kind == 0 ? QGPU_OP_SURF_UPLOAD :
                               kind == 1 ? QGPU_OP_DEPTH_UPLOAD : QGPU_OP_STENCIL_UPLOAD;
            int pf = bpp == 2;
            c = reserve(p, pf ? QGPU_LEN_SURF_XFER_PF : QGPU_LEN_SURF_XFER);
            c[0] = QGPU_CMD_HDR(op, pf ? QGPU_LEN_SURF_XFER_PF : QGPU_LEN_SURF_XFER);
            c[1] = p->surf; c[2] = G.q.base + off; c[3] = w * bpp;
            c[4] = 0; c[5] = y0; c[6] = w; c[7] = n;
            if (pf)
                c[8] = kind == 0 ? QGPU_PF_RGB1555 : QGPU_DF_UNORM16;
        }
        G.n_uploads++;
    }
    return 1;
}

static void sync_to_host(PCtx *p, int color, int depth)
{
    int tm = stats_timing();            /* F10 : plus de gettimeofday par lot */
    double t0 = tm ? now_s() : 0.0;

    if (color && p->color == SW_NEWER) {
        unsigned char *src = sw_color(p);
        unsigned long bpp = color_bpp(p);
        /* Rien à téléverser (pas de tampon invité, 16 bits sans la v15) :
           c'est « fait ». Sinon SYNCED seulement si TOUTES les bandes sont
           parties (P16 : SYNCED veut dire « les deux copies sont identiques »). */
        int can = src && (bpp == 4 || G.v15);
        if (!can || upload_bands(p, 0, src, sw_rowbytes(p), bpp))
            p->color = SYNCED;
    }
    if (depth && p->depth == SW_NEWER) {
        unsigned char *src = sw_depth(p);
        unsigned long dbpp = depth_bpp(p);
        unsigned long drow = depth_rowbytes(p);
        int done;
        if (!src || (dbpp == 2 && !G.v15))
            done = 1;                   /* rien à porter, ou jamais portable */
        else
            done = upload_bands(p, 1, src, drow, dbpp);
        /* Le stencil de l'invité vit dans les 8 bits bas des mêmes mots. On ne
           le téléverse QUE si le contexte s'en sert vraiment : sur une surface
           hôte combinée, QGPU_OP_STENCIL_UPLOAD abîme la PROFONDEUR déjà posée
           (vu en vrai, scène « mixte » avec un format de pixel à stencil : tout
           ce qui suivait le premier repli logiciel disparaissait ; le seul fait
           de sauter ce téléversement rend l'image exacte). Beaucoup
           d'applications — GLUT, Marble Blast — demandent un stencil sans
           jamais s'en servir : elles ne paient plus ni le bogue ni le transfert.
           P16 : stencil non porté = pas synchronisé. */
        if (done && src && p->stencil && p->sten_used && dbpp == 4)
            done = upload_bands(p, 2, src, drow, 4);
        if (done)
            p->depth = SYNCED;
    }
    if (tm)
        G.t_upload += now_s() - t0;
}

/* P16 : rend 1 si la relecture est bien en file, 0 si elle n'a PAS pu l'être
 * (arène pleine, format que l'hôte ne sait pas rendre). L'appelant ne doit
 * alors surtout pas se déclarer synchronisé — ni se dire qu'il a présenté. */
static int queue_readback_to(PCtx *p, int depth, unsigned char *dst, unsigned long rowbytes)
{
    unsigned long off, *c, bpp, fmt, len, op;
    unsigned long w = p->sw, h = p->sh;
    if (depth == 2) {
        bpp = 4; fmt = 0; len = QGPU_LEN_SURF_XFER; op = QGPU_OP_STENCIL_READBACK;
    } else if (depth) {
        bpp = depth_bpp(p);
        fmt = (bpp == 2) ? QGPU_DF_UNORM16 : QGPU_DF_FLOAT32;
        len = (bpp == 2) ? QGPU_LEN_SURF_XFER_PF : QGPU_LEN_SURF_XFER;
        op = QGPU_OP_DEPTH_READBACK;
        if (bpp == 2 && !G.v15)
            return 0;
    } else {
        bpp = color_bpp(p);
        fmt = (bpp == 2) ? QGPU_PF_RGB1555 : QGPU_PF_XRGB8888;
        len = (bpp == 2) ? QGPU_LEN_SURF_XFER_PF : QGPU_LEN_SURF_XFER;
        op = QGPU_OP_SURF_READBACK;
        if (bpp == 2 && !G.v15)
            return 0;
    }
    {   /* 3e passe : par bandes (voir band_rows) — une bande = une commande
           et une copie différée ; arena_alloc vide le flux quand l'arène ou
           MAX_POST sont pleins, les bandes précédentes partant avec leur
           moitié. */
        unsigned long rows = band_rows(w * bpp), y0, n;
        for (y0 = 0; y0 < h; y0 += n) {
            n = h - y0 < rows ? h - y0 : rows;
            if (!arena_alloc(n * w * bpp, &off))
                return 0;
            c = reserve(p, len);
            c[0] = QGPU_CMD_HDR(op, len);
            c[1] = p->surf; c[2] = G.q.base + off; c[3] = w * bpp;
            c[4] = 0; c[5] = y0; c[6] = w; c[7] = n;
            if (len == QGPU_LEN_SURF_XFER_PF)
                c[8] = fmt;
            {   /* La copie appartient à la MOITIÉ qui porte la soumission : elle
                   ne se fera qu'une fois sa barrière atteinte (contrat mémoire,
                   point 2 — avant, le contenu de l'arène est indéterminé). */
                Half *hf = &G.h[G.cur];
                Post *po = &hf->post[hf->npost];
                po->depth = depth;
                po->packed = p->stencil;
                po->off = off;
                po->dst = dst + y0 * rowbytes;
                po->w = w;
                po->h = n;
                po->rowbytes = rowbytes;
                po->pixbytes = bpp;
                po->scale = GLD_F32(p->ctx, CTX_DEPTH_SCALE);
                po->ctx = p;
                hf->npost++;
            }
        }
    }
    G.n_readbacks++;
    return 1;
}

static void queue_present(PCtx *p, unsigned long dest_off, unsigned long stride,
                          unsigned long fmt)
{
    unsigned long *c;
    unsigned long w = p->sw, h = p->sh, x = 0, y = 0;
    if (p->ws_rgn) {                    /* Quartz Extreme : la zone seulement */
        x = p->ws_bx; y = p->ws_by; w = p->ws_bw; h = p->ws_bh;
        dest_off += y * stride + x * (fmt == QGPU_PF_RGB1555 ? 2 : 4);
    }
    c = reserve(p, QGPU_LEN_SURF_PRESENT);
    c[0] = QGPU_CMD_HDR(QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT);
    c[1] = p->surf;
    c[2] = dest_off;
    c[3] = stride;
    c[4] = x;
    c[5] = y;
    c[6] = w;
    c[7] = h;
    c[8] = fmt;
    G.n_present++;
}

static int queue_readback(PCtx *p, int depth, unsigned char *dst)
{
    return queue_readback_to(p, depth, dst,
                             depth ? depth_rowbytes(p) : sw_rowbytes(p));
}

/* Recopie dans le tampon invité ce que l'hôte a dessiné (verrou tenu).
 * La profondeur n'est relue que si `want_depth` : un échange ou un vidage n'en
 * a pas besoin, et la relire à chaque image coûtait autant que la couleur. */
static void sync_to_sw_locked(PCtx *p, int want_depth)
{
    int any = 0, tries;
    if (p->surf < 0)
        return;
    /* 3e passe : si la soumission s'est arrêtée avant ses relectures
       (posts_lost), l'hôte redevient la référence — on relit une fois de plus ;
       la fenêtre synchrone est alors ouverte, la seconde passe est exacte. */
    for (tries = 0; tries < 2; tries++) {
        unsigned long lost = G.n_posts_lost;
        any = 0;
        if (p->color == HOST_NEWER) {
            unsigned char *dst = p->draw_seen;
            /* Ne pas déverser du xRGB 32 bits dans un tampon invité 16 bits
               tant que l'hôte ne sait pas packer (v15). P16 : SYNCED seulement
               si la relecture est vraiment partie — par bandes (3e passe),
               elle part toujours, sauf flux mort. */
            /* 4e passe : SYNCED AVANT de poser les bandes. Un vidage entre deux
               bandes peut perdre les premières (posts_lost) ; posé après, SYNCED
               effaçait ce verdict et la reprise ne relisait rien. */
            if (dst && (color_bpp(p) == 4 || G.v15)) {
                p->color = SYNCED;
                if (queue_readback(p, 0, dst))
                    any = 1;
                else if (p->color == SYNCED)
                    p->color = HOST_NEWER;
            }
        }
        if (want_depth && p->depth == HOST_NEWER) {
            unsigned char *dst = sw_depth(p);
            if (dst && (depth_bpp(p) == 4 || G.v15)) {
                p->depth = SYNCED;
                if (queue_readback(p, 1, dst)) {
                    if (p->stencil && p->sten_used)
                        queue_readback(p, 2, dst);
                    any = 1;
                } else if (p->depth == SYNCED) {
                    p->depth = HOST_NEWER;
                }
            }
            /* Pas (encore) de tampon de profondeur invité : le rendu d'Apple ne
               l'alloue qu'à son premier usage, et plus tard encore quand il porte
               un stencil. On garde alors HOST_NEWER : se dire « synchronisé » ici,
               c'était perdre la profondeur de l'hôte — le repli logiciel allouait
               ensuite un tampon au contenu indéfini, marqué SW_NEWER, téléversé
               par-dessus, et tout ce que l'hôte dessinait après était éliminé par
               le test de profondeur. Vu en vrai : scène « mixte » avec un format de
               pixel à stencil, toute la géométrie postérieure au premier repli
               disparaissait. */
        }
        if (any) {
            /* C'est LE point où l'invité a besoin du résultat : le chemin logiciel
               qui suit va lire ces pixels. On soumet, puis on attend la barrière de
               cette soumission-là et on fait ses copies. Ailleurs, on ne les attend
               jamais — c'est tout l'intérêt du mode asynchrone. */
            int i = G.cur;
            flush();
            wait_half(i);
        } else if (G.ncmd) {
            flush();
        }
        if (!any || G.n_posts_lost == lost || G.dead)
            break;
    }
}

static void sync_to_sw(void *ctx, int want_depth)
{
    PCtx *p;
    if (G.state <= 0)
        return;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    /* gldFlush / gldFinish : en plein écran l'image part à l'échange, pas
       dans le tampon invité. Relire à chaque vidage (Colin McRae) tuait le
       débit, et le scanout 16 bits n'est pas le drawable 32 bits. */
    if (p && !want_depth && p->fullscreen_buf && p->color == HOST_NEWER) {
        if (G.ncmd)
            flush();
        pthread_mutex_unlock(&G.mu);
        return;
    }
    /* v20 : drawable CACHÉ (cible de rendu d'IndirectX) — son image n'existe
       que sur l'hôte, où les textures de surface la prennent ; personne ne
       lit le tampon invité. Ni au glFlush, ni au rattachement (IndirectX
       rattache la même fenêtre à chaque image : 400×300 couleur ET profondeur
       relues pour rien). Une lecture réelle (glReadPixels, repli) passe par
       son propre chemin, qui relit ce qu'il faut. */
    if (p && p->hid && !p->fullscreen_buf && G.hidden && p->color != SW_NEWER) {
        if (G.ncmd)
            flush();
        pthread_mutex_unlock(&G.mu);
        return;
    }
    if (p)
        sync_to_sw_locked(p, want_depth);
    pthread_mutex_unlock(&G.mu);
}

/* gldFlush / gldFinish : l'application attend l'image, pas la profondeur. */
void pomppc_sync_to_sw(void *ctx)
{
    sync_to_sw(ctx, 0);
}

/* Le tampon de dessin a-t-il changé d'adresse (glDrawBuffer, réallocation) ? */
static void check_draw_buffer(PCtx *p)
{
    unsigned char *cur = sw_color(p);
    if (cur != p->draw_seen) {
        /* l'ancien tampon a été servi par sync_to_sw avant le changement */
        p->draw_seen = cur;
        p->color = SW_NEWER;
    }
}

/* ───────────────────────────── état GL ───────────────────────────── */

static int blend_factor_ok(unsigned long f)
{
    /* v8 : les quatre facteurs à couleur constante (GL_CONSTANT_COLOR 0x8001 …
       GL_ONE_MINUS_CONSTANT_ALPHA 0x8004) passent dans les clés que le plugin
       remplissait déjà ; seule la couleur est une clé neuve. */
    return f <= 1 || (f >= 0x300 && f <= 0x308) ||
           (G.v8 && f >= QGPU_BF_CONSTANT_COLOR && f <= QGPU_BF_ONE_MINUS_CONSTANT_ALPHA);
}

static int blend_eq_ok(unsigned long e)
{
    /* v8 : GL_MIN et GL_MAX. Rappel de la spécification, tenu par l'hôte :
       avec eux les FACTEURS SONT IGNORÉS (docs/protocole-v8 §1). */
    return e == QGPU_BEQ_ADD || e == QGPU_BEQ_SUBTRACT || e == QGPU_BEQ_REVERSE_SUBTRACT ||
           (G.v8 && (e == QGPU_BEQ_MIN || e == QGPU_BEQ_MAX));
}

static int logic_op_ok(unsigned long m)
{
    return m >= QGPU_LO_CLEAR && m <= QGPU_LO_SET;
}

static int poly_mode_ok(unsigned long m)
{
    return m == QGPU_POLY_POINT || m == QGPU_POLY_LINE || m == QGPU_POLY_FILL;
}

static int stencil_op_ok(unsigned long op)
{
    return op == 0 || op == 0x150A || (op >= 0x1E00 && op <= 0x1E03) ||
           op == 0x8507 || op == 0x8508;
}

/* Test de stencil actif ET tampon présent (sinon le test n'a aucun effet).
 * Note au passage que le contexte se sert du stencil : tant qu'il ne s'en sert
 * pas, on n'échange pas le stencil avec l'hôte (voir sync_to_host). */
static int stencil_active(PCtx *p)
{
    int on = (GLD_U32(gls(p), GS_STENCIL) & 1) && GLD_U32(p->ctx, CTX_STENCIL_BITS) != 0;
    if (on)
        p->sten_used = 1;
    return on;
}

/* L'état courant relève-t-il du domaine rendu par l'hôte ?
 * `raw` : on juge pour le chemin BRUT (v7), qui calcule le brouillard sur
 * l'hôte — GL_NICEST n'est donc plus une raison de refuser. */
/* POMPPC_GL_CMRPROBE=n (26/09, Colin McRae) : sondes de diagnostic, éteintes
   par défaut ; n borne le nombre de lignes par sonde. */
static long cmr_probe(void)
{
    static long v = -1;
    if (v < 0) {
        const char *e = getenv("POMPPC_GL_CMRPROBE");
        v = e ? atol(e) : 0;
    }
    return v;
}

static int accel_ok_for(PCtx *p, int raw)
{
    unsigned char *g;

    if (G.state <= 0 || p->broken || p->qctx < 0)
        return 0;
    g = gls(p);
    /* 16 bits : Warcraft III et Colin McRae demandent « milliers de couleurs ».
       En plein écran le drawable mémoire reste xRGB 32 bits, convertis à la
       présentation. En fenêtre, v15 téléverse/relit le 1555 tel quel. */
    {
        unsigned long cbits = GLD_U32(p->ctx, CTX_COLOR_BITS);
        if (!g || !sw_color(p) ||
            (cbits != 32 && cbits != 16) ||
            GLD_U32(p->ctx, CTX_ROWPIX) < GLD_U32(p->ctx, CTX_WIDTH))
            return no(NO_BUFFER, cbits, GLD_U32(p->ctx, CTX_ROWPIX));
    }
    /* v8 : l'opération logique et le pointillé de polygone sont des étages de
       FRAGMENT — ils agissent après l'endroit où les deux chemins de dessin se
       rejoignent, donc ils valent pour le chemin brut comme pour l'ancien. Le
       lissage de polygone, lui, reste hors périmètre (protocole v8 §6). */
    if (GLD_U8(g, GS_POLY_SMOOTH) ||
        (!G.v8 && (GLD_U8(g, GS_LOGIC_OP) || GLD_U8(g, GS_POLY_STIPPLE))))
        return no(NO_RASTER, (GLD_U8(g, GS_LOGIC_OP) << 8) | GLD_U8(g, GS_POLY_STIPPLE),
                  GLD_U8(g, GS_POLY_SMOOTH));
    if (G.v8 && GLD_U8(g, GS_LOGIC_OP) && !logic_op_ok(U16(g, GS_LOGIC_OP_MODE)))
        return no(NO_RASTER, U16(g, GS_LOGIC_OP_MODE), 0);
    /* stencil : sans tampon, le test passe toujours (OpenGL) ; avec, il faut le
       format que l'on sait synchroniser (8 bits dans la profondeur de 32) */
    if (stencil_active(p)) {
        if (GLD_U32(p->ctx, CTX_STENCIL_BITS) != 8 || GLD_U32(p->ctx, CTX_DEPTH_BITS) != 32 ||
            U16(g, GS_STENCIL_FUNC) < 0x200 || U16(g, GS_STENCIL_FUNC) > 0x207 ||
            !stencil_op_ok(U16(g, GS_STENCIL_FAIL)) || !stencil_op_ok(U16(g, GS_STENCIL_ZFAIL)) ||
            !stencil_op_ok(U16(g, GS_STENCIL_ZPASS)))
            return no(NO_STENCIL, U16(g, GS_STENCIL_FUNC), GLD_U32(p->ctx, CTX_STENCIL_BITS));
    }
    /* brouillard : GLEngine fournit le facteur par sommet, sauf en GL_NICEST
       où le GLDriver le calcule par fragment */
    if (!raw && GLD_U8(g, GS_FOG) && U16(g, GS_FOG_HINT) == 0x1102)
        return no(NO_FOG, U16(g, GS_FOG_MODE), 0);
    /* Modes de polygone : réservés au chemin BRUT. Sur le chemin de
       rastérisation, GLEngine nous a déjà donné des TRIANGLES décomposés — le
       contour du quadrilatère ou du polygone d'origine est perdu avant l'hôte,
       et en mode GL_LINE les diagonales de la décomposition seraient tracées
       (docs/protocole-v8-pipeline-fixe.md §3, « écart assumé »). Mesuré dans
       l'invité : la scène « polymode » par le chemin hérité montre bien la
       diagonale du quadrilatère. On préfère donc le repli exact d'Apple. */
    if (U16(g, GS_POLY_MODE) != GL_FILL || U16(g, GS_POLY_MODE + 2) != GL_FILL) {
        if (!raw || !G.v8 || !poly_mode_ok(U16(g, GS_POLY_MODE)) ||
            !poly_mode_ok(U16(g, GS_POLY_MODE + 2)))
            return no(NO_POLYMODE, U16(g, GS_POLY_MODE), U16(g, GS_POLY_MODE + 2));
    }
    /* Profondeur 16 : l'hôte a toujours un tampon float 32 bits. v15 échange
       UNORM16 sans conversion G4 ; avant v15 on refuse (repli Apple). */
    {
        unsigned long dbits = GLD_U32(p->ctx, CTX_DEPTH_BITS);
        if (GLD_U8(g, GS_DEPTH_TEST) &&
            ((dbits != 32 && dbits != 16) || U16(g, GS_DEPTH_FUNC) < 0x200 ||
             U16(g, GS_DEPTH_FUNC) > 0x207))
            return no(NO_DEPTH, dbits, U16(g, GS_DEPTH_FUNC));
        if (GLD_U8(g, GS_DEPTH_TEST) && dbits == 16 && !G.v15)
            return no(NO_DEPTH, dbits, 0);
    }
    if (GLD_U8(g, GS_BLEND) &&
        (!blend_factor_ok(U16(g, GS_BLEND_SRC_RGB)) || !blend_factor_ok(U16(g, GS_BLEND_DST_RGB)) ||
         !blend_factor_ok(U16(g, GS_BLEND_SRC_A)) || !blend_factor_ok(U16(g, GS_BLEND_DST_A)) ||
         !blend_eq_ok(U16(g, GS_BLEND_EQ_RGB)) || !blend_eq_ok(U16(g, GS_BLEND_EQ_A))))
        return no(NO_BLEND, (U16(g, GS_BLEND_SRC_RGB) << 16) | U16(g, GS_BLEND_DST_RGB),
                  (U16(g, GS_BLEND_EQ_RGB) << 16) | U16(g, GS_BLEND_EQ_A));
    if (GLD_U8(g, GS_ALPHA_TEST) && (U16(g, GS_ALPHA_FUNC) < 0x200 || U16(g, GS_ALPHA_FUNC) > 0x207))
        return no(NO_ALPHA, U16(g, GS_ALPHA_FUNC), 0);
    return 1;
}

static int accel_ok(PCtx *p)
{
    return accel_ok_for(p, 0);
}

static void compute_geom_state(PCtx *p, unsigned long *v);

/* ─── v8 : la fin du pipeline fixe (docs/protocole-v8-pipeline-fixe.md) ───
 *
 * Ces clés agissent au FRAGMENT (mélange, opération logique, pointillé de
 * polygone) ou à l'assemblage des triangles (mode de polygone, pointillé de
 * ligne) : elles valent pour les deux chemins de dessin, contrairement aux
 * clés de géométrie de la v7. Seuls les modes de polygone dépendent du chemin,
 * parce que l'ancien reçoit des triangles déjà décomposés (cf. accel_ok_for).
 */
static void compute_v8_state(PCtx *p, unsigned long *v, int raw)
{
    unsigned char *g = gls(p);
    const float *bc = (const float *)(g + GS_BLEND_COLOR);
    unsigned long fr = U16(g, GS_POLY_MODE), bk = U16(g, GS_POLY_MODE + 2);
    unsigned long fact = U16(g, GS_LINE_STIP_FACT);

    /* Couleur constante : toujours envoyée, qu'un facteur s'en serve ou non.
       C'est une valeur d'état comme la couleur de brouillard, et l'envoyer
       inconditionnellement évite un cas de plus dans le cache. */
    v[QGPU_SK_BLEND_COLOR] = (to_u8(bc[3]) << 24) | (to_u8(bc[0]) << 16) |
                             (to_u8(bc[1]) << 8) | to_u8(bc[2]);
    v[QGPU_SK_LOGIC_OP] = GLD_U8(g, GS_LOGIC_OP) != 0;
    v[QGPU_SK_LOGIC_OP_MODE] = logic_op_ok(U16(g, GS_LOGIC_OP_MODE))
                               ? U16(g, GS_LOGIC_OP_MODE) : QGPU_LO_COPY;
    /* Hors chemin brut, on laisse GL_FILL : le domaine a déjà refusé le dessin
       si l'application demandait autre chose (accel_ok_for), et poser la clé
       ferait rendre en fil de fer les triangles que l'ancien chemin envoie. */
    v[QGPU_SK_POLYGON_MODE_FRONT] = (raw && poly_mode_ok(fr)) ? fr : QGPU_POLY_FILL;
    v[QGPU_SK_POLYGON_MODE_BACK] = (raw && poly_mode_ok(bk)) ? bk : QGPU_POLY_FILL;
    v[QGPU_SK_POLY_OFFSET_LINE] = GLD_U8(g, GS_POLY_OFS_LINE) != 0;
    v[QGPU_SK_POLY_OFFSET_POINT] = GLD_U8(g, GS_POLY_OFS_PT) != 0;
    v[QGPU_SK_LINE_STIPPLE] = GLD_U8(g, GS_LINE_STIPPLE) != 0;
    /* Le cœur borne le facteur à 1..256 ; GLEngine le range sur 16 bits et
       glLineStipple l'a déjà écrêté, mais une clé fautive ferait refuser TOUTE
       la soumission : on borne ici aussi. */
    if (fact < 1) fact = 1;
    if (fact > 256) fact = 256;
    v[QGPU_SK_LINE_STIPPLE_FACTOR] = fact;
    v[QGPU_SK_LINE_STIPPLE_PATTERN] = U16(g, GS_LINE_STIP_PAT);
    v[QGPU_SK_POLYGON_STIPPLE] = GLD_U8(g, GS_POLY_STIPPLE) != 0;
}

/* `raw` : l'état est calculé pour un dessin du chemin BRUT (DRAW_RAW). Seuls
 * les modes de polygone en dépendent — cf. accel_ok_for. */
/* Borne haute de la taille de point. GLEngine part de POINT_SIZE_MAX = 1 —
 * la valeur de la table d'OpenGL 1.4, alors qu'ARB_point_parameters et tous
 * les pilotes partent de la plus grande taille (le rendu d'Apple, lui, ignore
 * ces paramètres). Le couple initial intact (MIN 0, MAX 1) vaut donc « pas de
 * borne » : 64, le maximum de l'hôte. */
static float point_max(const unsigned char *g)
{
    float mn = GLD_F32(g, GS_POINT_SIZE_MIN), mx = GLD_F32(g, GS_POINT_SIZE_MAX);
    if ((mx == 1.0f && mn == 0.0f) || !(mx <= 64.0f))
        mx = 64.0f;
    return mx > 0.0f ? mx : 64.0f;
}

/* Paramètres de point que l'hôte v10 accepte (flottants finis ≥ 0) ? */
static int point_params_ok(const unsigned char *g)
{
    const float *att = (const float *)(g + GS_POINT_ATT);
    float mn = GLD_F32(g, GS_POINT_SIZE_MIN), fd = GLD_F32(g, GS_POINT_FADE);
    int i;
    for (i = 0; i < 3; i++)
        if (!(att[i] >= 0.0f && att[i] < 1e9f))
            return 0;
    return mn >= 0.0f && mn <= 64.0f && fd >= 0.0f && fd < 1e9f;
}

static int point_att_default(const unsigned char *g)
{
    const float *att = (const float *)(g + GS_POINT_ATT);
    return att[0] == 1.0f && att[1] == 0.0f && att[2] == 0.0f;
}

/* Texture hôte à lier pour t. Dans le WindowServer, une texture de surface
 * d'un autre processus (QE) se lie à la texture d'EXPORT du jeu, jamais à sa
 * propre qtex, vide : un identifiant recyclé y montrait du blanc, du noir ou
 * l'image d'un ancien jeu sous les ombres et dans les fenêtres GL qui ne sont
 * pas au premier plan (30/10). Toutes les liaisons passent par ici. */
static unsigned long tex_bind_id(const PTex *t)
{
    return t->remote ? (unsigned long)t->remote_qtex : (unsigned long)t->qtex;
}

/* Clés des unités de texture (liaison, environnement, combinaison), tirées du
 * verdict `ti` : partie de compute_state que le lot 4 refait toujours. */
static void state_units(PCtx *p, const TexInfo *ti, unsigned long *v)
{
    int u, kb;
    for (u = 0; u < QGPU_MAX_UNITS; u++) {
        const TexUnit *tu = ti ? &ti->u[u] : 0;
        kb = QGPU_SK_UNIT(u);
        v[kb + QGPU_SK_U_ENABLE] = tu && tu->t;
        v[kb + QGPU_SK_U_BIND] = p->st_valid ? p->st[kb + QGPU_SK_U_BIND] : 0;
        v[kb + QGPU_SK_U_ENV_MODE] = p->st_valid ? p->st[kb + QGPU_SK_U_ENV_MODE] : 0x2100;
        v[kb + QGPU_SK_U_ENV_COLOR] = p->st_valid ? p->st[kb + QGPU_SK_U_ENV_COLOR] : 0;
        v[QGPU_SK_COMBINE(u)] = p->st_valid ? p->st[QGPU_SK_COMBINE(u)]
                                            : QGPU_COMBINE_DEFAULT;
        v[QGPU_SK_COMBINE_SRC(u)] = p->st_valid ? p->st[QGPU_SK_COMBINE_SRC(u)]
                                                : QGPU_COMBINE_SRC_DEFAULT;
        if (tu && tu->t) {
            v[kb + QGPU_SK_U_BIND] = tex_bind_id(tu->t);
            v[kb + QGPU_SK_U_ENV_MODE] = tu->env_mode;
            v[kb + QGPU_SK_U_ENV_COLOR] = tu->env_color;
            v[QGPU_SK_COMBINE(u)] = tu->combine;
            v[QGPU_SK_COMBINE_SRC(u)] = tu->combine_src;
        }
    }
    /* v21 : unités d'image 8..15 (texturage et texture seulement) */
    for (u = QGPU_MAX_UNITS; u < G.img_units; u++) {
        const TexUnit *tu = ti ? &ti->u[u] : 0;
        kb = QGPU_SK_UNIT(u);
        v[kb + QGPU_SK_U_ENABLE] = tu && tu->t;
        v[kb + QGPU_SK_U_BIND] = tu && tu->t ? tex_bind_id(tu->t)
                                             : p->st_valid ? p->st[kb + QGPU_SK_U_BIND] : 0;
        v[kb + QGPU_SK_U_ENV_MODE] = 0x2100;
        v[kb + QGPU_SK_U_ENV_COLOR] = 0;
    }
}

/* Clés des programmes ARB (même règle que compute_geom_state). */
static void state_progs(PCtx *p, unsigned long *v)
{
    /* v21 : sous GLSL, le programme lié (PROG_BIND GLSL) prime : clés ARB à 0 */
    int arb = !p->glsl_on;
    v[QGPU_SK_VERTEX_PROGRAM] = (arb && G.prog && p->vp_on && p->vp_rec && !p->vp_rec->refused) ? 1 : 0;
    v[QGPU_SK_FRAGMENT_PROGRAM] = (arb && G.prog && p->fp_on && p->fp_rec && !p->fp_rec->refused) ? 1 : 0;
}

/* Contrat logiciel : meme ciseau pour le vecteur scalaire et le bloc.
   Les regions WS ne font pas partie du GS de GLEngine. */
static void compute_scissor(PCtx *p, unsigned long *v)
{
    unsigned char *g = gls(p);
    long sx = I32(g, GS_SCISSOR_RECT), sy = I32(g, GS_SCISSOR_RECT + 4);
    long sw = I32(g, GS_SCISSOR_RECT + 8), sh = I32(g, GS_SCISSOR_RECT + 12);
    long top;
    int scissor = GLD_U8(g, GS_SCISSOR) != 0;

    int k;
    for (k = QGPU_SK_SCISSOR; k <= QGPU_SK_SCISSOR_H; k++)
        v[k] = 0;
    if (p->ws_rgn) {
        /* Quartz Extreme : le drawable est la zone de la surface d'écran — les
           ciseaux du compositeur y sont relatifs, et rien ne déborde (un
           effacement sans ciseaux n'efface que la zone, comme sur la carte) */
        long rx = p->ws_ox, ry = p->ws_oy, rw = (long)p->ws_bw, rh = (long)p->ws_bh;
        if (scissor) {
            long x1 = sx + rx, y1 = sy + ry, x2 = x1 + sw, y2 = y1 + sh;
            if (x1 < rx) x1 = rx;
            if (y1 < ry) y1 = ry;
            if (x2 > rx + rw) x2 = rx + rw;
            if (y2 > ry + rh) y2 = ry + rh;
            sx = x1; sy = y1; sw = x2 - x1; sh = y2 - y1;
        } else {
            sx = rx; sy = ry; sw = rw; sh = rh;
        }
        scissor = 1;
    }
    if (scissor) {
        /* GL : origine en bas à gauche ; qgpu : en haut à gauche. Borné à la surface. */
        if (sx < 0) { sw += sx; sx = 0; }
        if (sy < 0) { sh += sy; sy = 0; }
        if (sw < 0) sw = 0;
        if (sh < 0) sh = 0;
        if (sx > (long)p->sw) sx = p->sw;
        if (sy > (long)p->sh) sy = p->sh;
        if (sw > (long)p->sw - sx) sw = p->sw - sx;
        if (sh > (long)p->sh - sy) sh = p->sh - sy;
        top = (long)p->sh - (sy + sh);
        v[QGPU_SK_SCISSOR] = 1;
        v[QGPU_SK_SCISSOR_X] = sx;
        v[QGPU_SK_SCISSOR_Y] = top;
        v[QGPU_SK_SCISSOR_W] = sw;
        v[QGPU_SK_SCISSOR_H] = sh;
    }
}

/* STATE_BLOCK transporte une copie, jamais GS lui-meme. Canonicaliser le
   ciseau WS dans cette copie : le decodeur hote retrouve les cinq cles
   exactes, sans changer les cles froides conservees ni st_valid. */
static void stateblk_ws_scissor(PCtx *p, uint32_t *args)
{
    unsigned long v[QGPU_SK_SCISSOR_H + 1];
    uint32_t *w;
    if (!p->ws_rgn)
        return;
    compute_scissor(p, v);
    w = args + QGPU_SB_HDR + QGPU_SB_W0_N + QGPU_SB_W1_N + QGPU_SB_W2_N;
    w[(GS_SCISSOR_RECT - QGPU_SB_W3_OFF) / 4] = (uint32_t)v[QGPU_SK_SCISSOR_X];
    w[(GS_SCISSOR_RECT + 4 - QGPU_SB_W3_OFF) / 4] =
        (uint32_t)(p->sh - v[QGPU_SK_SCISSOR_Y] - v[QGPU_SK_SCISSOR_H]);
    w[(GS_SCISSOR_RECT + 8 - QGPU_SB_W3_OFF) / 4] = (uint32_t)v[QGPU_SK_SCISSOR_W];
    w[(GS_SCISSOR_RECT + 12 - QGPU_SB_W3_OFF) / 4] = (uint32_t)v[QGPU_SK_SCISSOR_H];
    /* GS_SCISSOR est le premier octet du mot big-endian ; conserver le reste. */
    w[(GS_SCISSOR - QGPU_SB_W3_OFF) / 4] =
        (w[(GS_SCISSOR - QGPU_SB_W3_OFF) / 4] & 0x00ffffffu) | 0x01000000u;
}

static void compute_state(PCtx *p, const TexInfo *ti, unsigned long *v, int raw)
{
    unsigned char *g = gls(p);

    memset(v, 0, QGPU_SK_COUNT * sizeof(*v));
    v[QGPU_SK_DEPTH_TEST] = GLD_U8(g, GS_DEPTH_TEST) != 0;
    v[QGPU_SK_DEPTH_FUNC] = v[QGPU_SK_DEPTH_TEST] ? U16(g, GS_DEPTH_FUNC) : 0x0201;
    v[QGPU_SK_DEPTH_WRITE] = GLD_U8(g, GS_DEPTH_MASK) != 0;
    v[QGPU_SK_COLOR_MASK] = (GLD_U8(g, GS_COLOR_MASK) ? 1 : 0) | (GLD_U8(g, GS_COLOR_MASK + 1) ? 2 : 0) |
                            (GLD_U8(g, GS_COLOR_MASK + 2) ? 4 : 0) | (GLD_U8(g, GS_COLOR_MASK + 3) ? 8 : 0);
    v[QGPU_SK_BLEND] = GLD_U8(g, GS_BLEND) != 0;
    if (v[QGPU_SK_BLEND]) {
        v[QGPU_SK_BLEND_SRC_RGB] = U16(g, GS_BLEND_SRC_RGB);
        v[QGPU_SK_BLEND_DST_RGB] = U16(g, GS_BLEND_DST_RGB);
        v[QGPU_SK_BLEND_SRC_A] = U16(g, GS_BLEND_SRC_A);
        v[QGPU_SK_BLEND_DST_A] = U16(g, GS_BLEND_DST_A);
        v[QGPU_SK_BLEND_EQ_RGB] = U16(g, GS_BLEND_EQ_RGB);
        v[QGPU_SK_BLEND_EQ_A] = U16(g, GS_BLEND_EQ_A);
    } else {                            /* valeurs neutres : moins d'envois */
        v[QGPU_SK_BLEND_SRC_RGB] = v[QGPU_SK_BLEND_SRC_A] = 1;
        v[QGPU_SK_BLEND_EQ_RGB] = v[QGPU_SK_BLEND_EQ_A] = 0x8006;
    }
    v[QGPU_SK_ALPHA_TEST] = GLD_U8(g, GS_ALPHA_TEST) != 0;
    v[QGPU_SK_ALPHA_FUNC] = v[QGPU_SK_ALPHA_TEST] ? U16(g, GS_ALPHA_FUNC) : 0x0207;
    v[QGPU_SK_ALPHA_REF] = v[QGPU_SK_ALPHA_TEST] ? GLD_U32(g, GS_ALPHA_REF) : 0;
    compute_scissor(p, v);
    /* textures : liaison et environnement conservés quand l'unité est coupée */
    state_units(p, ti, v);
    /* stencil (v6) : le device borne tout à 8 bits ; test coupé = valeurs neutres,
       mais masque d'écriture et valeur d'effacement réels (l'effacement s'en sert) */
    v[QGPU_SK_STENCIL_TEST] = p->stencil && stencil_active(p);
    v[QGPU_SK_STENCIL_FUNC] = 0x0207;
    v[QGPU_SK_STENCIL_VALUE_MASK] = 0xFF;
    v[QGPU_SK_STENCIL_OP_FAIL] = v[QGPU_SK_STENCIL_OP_ZFAIL] = v[QGPU_SK_STENCIL_OP_ZPASS] = 0x1E00;
    v[QGPU_SK_STENCIL_WRITE_MASK] = GLD_U32(g, GS_STENCIL_WMASK) & 0xFF;
    v[QGPU_SK_STENCIL_CLEAR] = GLD_U32(g, GS_STENCIL_CLEAR) & 0xFF;
    if (v[QGPU_SK_STENCIL_TEST]) {
        v[QGPU_SK_STENCIL_FUNC] = U16(g, GS_STENCIL_FUNC);
        v[QGPU_SK_STENCIL_REF] = GLD_U32(g, GS_STENCIL_REF) & 0xFF;
        v[QGPU_SK_STENCIL_VALUE_MASK] = GLD_U32(g, GS_STENCIL_VMASK) & 0xFF;
        v[QGPU_SK_STENCIL_OP_FAIL] = U16(g, GS_STENCIL_FAIL);
        v[QGPU_SK_STENCIL_OP_ZFAIL] = U16(g, GS_STENCIL_ZFAIL);
        v[QGPU_SK_STENCIL_OP_ZPASS] = U16(g, GS_STENCIL_ZPASS);
    }
    v[QGPU_SK_FOG] = GLD_U8(g, GS_FOG) != 0;
    if (v[QGPU_SK_FOG]) {
        const float *fc = (const float *)(g + GS_FOG_COLOR);
        v[QGPU_SK_FOG_COLOR] = (to_u8(fc[3]) << 24) | (to_u8(fc[0]) << 16) |
                               (to_u8(fc[1]) << 8) | to_u8(fc[2]);
    } else {
        v[QGPU_SK_FOG_COLOR] = p->st_valid ? p->st[QGPU_SK_FOG_COLOR] : 0;
    }
    {
        float lw = GLD_F32(g, GS_LINE_WIDTH), ps = GLD_F32(g, GS_POINT_SIZE);
        /* bornes du device : ]0, 64] ; GL arrondit la largeur des lignes non lissées */
        if (!(lw >= 1.0f)) lw = 1.0f;
        if (lw > 64.0f) lw = 64.0f;
        /* 1.4 : sans atténuation, la taille est bornée par MIN/MAX — ici, pour
           les deux chemins ; avec, c'est l'hôte qui borne la taille DÉRIVÉE */
        if (G.tex14 && point_att_default(g) && point_params_ok(g)) {
            float mn = GLD_F32(g, GS_POINT_SIZE_MIN), mx = point_max(g);
            if (ps > mx) ps = mx;
            if (ps < mn) ps = mn;
        }
        if (!(ps >= 1.0f)) ps = 1.0f;
        if (ps > 64.0f) ps = 64.0f;
        lw = (float)(int)(lw + 0.5f);
        ps = (float)(int)(ps + 0.5f);
        v[QGPU_SK_LINE_WIDTH] = *(unsigned long *)&lw;
        v[QGPU_SK_POINT_SIZE] = *(unsigned long *)&ps;
    }
    v[QGPU_SK_POLY_OFFSET] = GLD_U8(g, GS_POLY_OFFSET) != 0;
    if (v[QGPU_SK_POLY_OFFSET]) {
        /* Mineur §2 : le facteur et les unités partaient BRUTS. Un NaN ou un
           ±1e6 (scène « offset ») fait refuser toute la soumission par le cœur
           (|v| ≥ 1e9 interdit), et avec H4 tout le reste du flux est perdu. */
        v[QGPU_SK_POLY_FACTOR] = safe_offset(GLD_U32(g, GS_POLY_FACTOR));
        v[QGPU_SK_POLY_UNITS] = safe_offset(GLD_U32(g, GS_POLY_UNITS));
    } else {
        v[QGPU_SK_POLY_FACTOR] = p->st_valid ? p->st[QGPU_SK_POLY_FACTOR] : 0;
        v[QGPU_SK_POLY_UNITS] = p->st_valid ? p->st[QGPU_SK_POLY_UNITS] : 0;
    }
    if (G.v7)
        compute_geom_state(p, v);
    if (G.v8)
        compute_v8_state(p, v, raw);
    if (G.tex14) {
        int u;
        for (u = 0; u < QGPU_MAX_UNITS; u++)
            v[QGPU_SK_TEX_LOD_BIAS(u)] = fbits(lod_bias_clamp(
                GLD_F32(g, GS_TEXUNIT0 + u * GS_TEXUNIT_SIZE + TU_LOD_BIAS)));
        /* Explicite, jamais QGPU_CSUM_FORMAT : la couleur secondaire du sommet
           ne part que si la somme est allumée (geom_format), mais la valeur
           courante doit s'ajouter aussi. Éclairage allumé, l'hôte suit la règle
           d'OpenGL quelle que soit la clé. */
        v[QGPU_SK_COLOR_SUM] = GLD_U8(g, GS_COLOR_SUM) ? QGPU_CSUM_ON : QGPU_CSUM_OFF;
        /* Paramètres de point (1.4), pour DRAW_RAW seulement. Hors domaine,
           geom_ok refuse l'atténuation : on envoie alors les valeurs neutres. */
        if (point_params_ok(g)) {
            const float *att = (const float *)(g + GS_POINT_ATT);
            v[QGPU_SK_POINT_SIZE_MIN] = GLD_U32(g, GS_POINT_SIZE_MIN);
            v[QGPU_SK_POINT_SIZE_MAX] = fbits(point_max(g));
            v[QGPU_SK_POINT_FADE] = GLD_U32(g, GS_POINT_FADE);
            v[QGPU_SK_POINT_ATT_CONST] = fbits(att[0]);
            v[QGPU_SK_POINT_ATT_LINEAR] = fbits(att[1]);
            v[QGPU_SK_POINT_ATT_QUAD] = fbits(att[2]);
        } else {
            v[QGPU_SK_POINT_SIZE_MIN] = fbits(0.0f);
            v[QGPU_SK_POINT_SIZE_MAX] = fbits(64.0f);
            v[QGPU_SK_POINT_FADE] = fbits(1.0f);
            v[QGPU_SK_POINT_ATT_CONST] = fbits(1.0f);
            v[QGPU_SK_POINT_ATT_LINEAR] = v[QGPU_SK_POINT_ATT_QUAD] = fbits(0.0f);
        }
    }
}

/* Le motif de pointillé de polygone : 32 mots pris dans le bloc de GLEngine,
 * décalés d'UNE LIGNE. En x il n'y a rien à faire — le bit de poids fort est la
 * colonne 0 des deux côtés, et le PowerPC est gros-boutiste comme le fil.
 *
 * En y, le protocole dit que la ligne de surface `ys` emploie le mot
 * `(hauteur − ys) mod 32` (docs/protocole-v8-pipeline-fixe.md §4). Or la
 * coordonnée fenêtre OpenGL de cette ligne est `hauteur − 1 − ys`, et c'est
 * elle que la spécification indexe. Les deux formules diffèrent d'une ligne :
 * le plugin envoie donc `motif[(j − 1) mod 32]` au mot `j`.
 *
 * VU EN VRAI (scène « stipple », motif de 16 lignes allumées sur 32) : sans ce
 * décalage, exactement 384 pixels — les 6 lignes de changement de bande du
 * quadrilatère de 64 de large — diffèrent du rendu d'Apple, et l'écart y est de
 * 255/255. Avec, l'image est identique. Le motif en COLONNES, lui, était déjà
 * juste : c'est bien un décalage vertical d'une ligne, pas une erreur de sens. */
static void send_polygon_stipple(PCtx *p)
{
    const unsigned long *src = (const unsigned long *)(gls(p) + GS_POLY_STIP_MASK);
    unsigned long *c;
    int j;
    if (p->c_pstip_valid && !memcmp(p->c_pstip, src, sizeof(p->c_pstip)))
        return;
    memcpy(p->c_pstip, src, sizeof(p->c_pstip));
    p->c_pstip_valid = 1;
    c = reserve(p, QGPU_LEN_SET_POLYGON_STIPPLE);
    c[0] = QGPU_CMD_HDR(QGPU_OP_SET_POLYGON_STIPPLE, QGPU_LEN_SET_POLYGON_STIPPLE);
    for (j = 0; j < 32; j++)
        c[1 + j] = p->c_pstip[(j + 31) & 31];
}

/* Lot 4 : compteurs (note, lignes STATE, toutes les CNT_PERIOD images). */
static struct {
    unsigned long skip, full, same, diff, diff_all, told;
    unsigned long blk, hot;             /* A4 : blocs envoyés, clés chaudes envoyées */
    unsigned long blk_all;              /* A4 : blocs depuis le début */
    unsigned long hot_skip, hot_diff, hot_diff_all;  /* A4 : unités reprises ; contrôle */
    unsigned long hot_chk;              /* A4 : reprises contrôlées (sous STATECHECK) */
} STC;
#define ST_TOLD 24

static void send_state_blk(PCtx *p, const TexInfo *ti, int raw);

static void send_state(PCtx *p, const TexInfo *ti, int raw)
{
    unsigned long v[QGPU_SK_COUNT], *c;
    int k, r, nr = 0, skip;
    if (G.stblk) {                      /* A4 : bloc d'état */
        send_state_blk(p, ti, raw);
        return;
    }
    struct { int lo, hi; } rg[6];       /* géométrie, v8, 1.4, programmes, unités 4..7,
                                           unités d'image 8..15 */
    unsigned long sbits = GLD_U32(p->ctx, CTX_STENCIL_BITS);
    /* Lot 4 : sauter compute_state ? Tout ce qu'il lit de l'état GL fait poser
       à GLEngine un bit du bloc de changements (relevés R4 et R5) ; un bit
       qu'il lit, reçu par pomppc_geom_dispatch depuis le dernier calcul, pose
       st_dirty. Le reste de ce qu'il lit est ici : la surface (taille,
       stencil), les bits de stencil du drawable, le chemin (raw), p->st
       lui-même (st_valid), le verdict `ti` (unités, refaites à chaque fois)
       et les programmes (refaits aussi). */
    skip = G.stskip && raw && p->st_valid && p->st_known && !p->st_dirty &&
           p->st_raw == raw && p->st_sw == p->sw && p->st_sh == p->sh &&
           p->st_stencil == p->stencil && p->st_sbits == sbits;
    if (skip) {
        state_units(p, ti, v);          /* seules clés qui peuvent avoir bougé */
        state_progs(p, v);
        STC.skip++;
    } else {
        compute_state(p, ti, v, raw);
        p->st_known = 1;
        p->st_dirty = 0;
        p->st_raw = raw;
        p->st_sw = p->sw;
        p->st_sh = p->sh;
        p->st_stencil = p->stencil;
        p->st_sbits = sbits;
        STC.full++;
    }
    /* Sans le chemin brut, seulement les clés de rastérisation (v1–v6) : les
       clés de géométrie de la v7 gardent leur valeur initiale sur le device,
       et les envoyer à zéro serait invalide (vu en vrai au passage en v6, où
       toutes les soumissions ont été refusées). Avec, compute_geom_state les
       remplit toutes — et les anciens opcodes de dessin les ignorent (vérifié
       dans patches/qgpu : gl_apply_state remet l'ombrage, l'éclairage,
       l'élimination des faces et le brouillard à plat avant chaque dessin
       v1–v6, et qgpu-soft.c ne lit QGPU_SK_FOG_MODE que dans soft_draw_raw). */
    /* Bornes EXPLICITES : jamais QGPU_SK_COUNT, qui grandit à chaque version du
       protocole — les clés que compute_state ne remplit pas partiraient à zéro,
       valeur souvent invalide, et tout le flux serait refusé (vu en vrai à
       chaque changement de version : v6, puis v7, puis v8). D'où deux plages :
       les clés de géométrie (v7) ne partent qu'avec le chemin brut, les clés de
       fragment (v8) partent dès que le device est un v8 — elles servent aux
       deux chemins. Quand les deux sont là, les plages se touchent. */
    rg[nr].lo = 1; rg[nr].hi = G.v7 ? PLUGIN_SK_END_GEOM : QGPU_SK_LIGHTING; nr++;
    if (G.v8) { rg[nr].lo = QGPU_SK_BLEND_COLOR; rg[nr].hi = PLUGIN_SK_END_V8; nr++; }
    /* v10, OpenGL 1.4 : biais d'unité (les deux chemins), GL_COLOR_SUM et
       paramètres de point (brut) */
    if (G.tex14) { rg[nr].lo = QGPU_SK_TEX_LOD_BIAS0; rg[nr].hi = QGPU_SK_POINT_ATT_QUAD + 1; nr++; }
    /* v16 : activation des programmes ARB (brut seulement ; l'hôte les ignore
       sur les anciens opcodes, et poser 1 sans la capacité serait refusé) */
    if (G.prog) { rg[nr].lo = QGPU_SK_VERTEX_PROGRAM; rg[nr].hi = QGPU_SK_FRAGMENT_PROGRAM + 1; nr++; }
    /* v17 : les unités 4..7 (texturage, GL_COMBINE, biais de LOD), les deux
       chemins ; un device plus ancien refuserait ces clés */
    if (G.units > 4) { rg[nr].lo = QGPU_SK_TEXTURE4; rg[nr].hi = QGPU_SK_TEX_LOD_BIAS4 + 4; nr++; }
    /* v21 : unités d'image 8..15 (GLSL) */
    if (G.img_units > QGPU_MAX_UNITS) { rg[nr].lo = QGPU_SK_TEXTURE8; rg[nr].hi = QGPU_SK_UNIT(IMG_UNITS - 1) + 4; nr++; }
    if (skip && !G.stcheck) {
        /* Lot 4 : seules les clés des unités (verdict) et des programmes
           peuvent différer de p->st ; on ne compare qu'elles, dans l'ordre des
           plages (même flux qu'avec le calcul complet). Liste faite une fois :
           les plages ne dépendent que des capacités du device. */
        static int hot[QGPU_MAX_UNITS * 6 + (IMG_UNITS - QGPU_MAX_UNITS) * 4 + 2], nhot = -1;
        int i;
        if (nhot < 0) {
            static unsigned char is_hot[QGPU_SK_COUNT];
            int u;
            for (u = 0; u < QGPU_MAX_UNITS; u++) {
                int kb = QGPU_SK_UNIT(u);
                is_hot[kb + QGPU_SK_U_ENABLE] = is_hot[kb + QGPU_SK_U_BIND] = 1;
                is_hot[kb + QGPU_SK_U_ENV_MODE] = is_hot[kb + QGPU_SK_U_ENV_COLOR] = 1;
                is_hot[QGPU_SK_COMBINE(u)] = is_hot[QGPU_SK_COMBINE_SRC(u)] = 1;
            }
            for (u = QGPU_MAX_UNITS; u < IMG_UNITS; u++) {     /* v21 */
                int kb = QGPU_SK_UNIT(u);
                is_hot[kb + QGPU_SK_U_ENABLE] = is_hot[kb + QGPU_SK_U_BIND] = 1;
                is_hot[kb + QGPU_SK_U_ENV_MODE] = is_hot[kb + QGPU_SK_U_ENV_COLOR] = 1;
            }
            is_hot[QGPU_SK_VERTEX_PROGRAM] = is_hot[QGPU_SK_FRAGMENT_PROGRAM] = 1;
            nhot = 0;
            for (r = 0; r < nr; r++)
                for (k = rg[r].lo; k < rg[r].hi; k++)
                    if (is_hot[k] && nhot < (int)(sizeof(hot) / sizeof(hot[0])))
                        hot[nhot++] = k;
        }
        for (i = 0; i < nhot; i++) {
            k = hot[i];
            if (p->st[k] == v[k])
                continue;
            c = reserve(p, QGPU_LEN_SET_STATE);
            c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
            c[1] = k;
            c[2] = v[k];
            p->st[k] = v[k];
        }
        if (G.v8 && p->st[QGPU_SK_POLYGON_STIPPLE])
            send_polygon_stipple(p);
        return;
    }
    if (skip) {                         /* lot 4, contrôle : calcul complet comparé */
        unsigned long w[QGPU_SK_COUNT],
                      hv[QGPU_MAX_UNITS * 6 + (IMG_UNITS - QGPU_MAX_UNITS) * 4 + 2];
        int d = 0, first = -1, u, n = 0;
        /* le vecteur sauté : p->st, plus les clés refaites */
        for (u = 0; u < QGPU_MAX_UNITS; u++) {
            int kb = QGPU_SK_UNIT(u);
            hv[n++] = v[kb + QGPU_SK_U_ENABLE]; hv[n++] = v[kb + QGPU_SK_U_BIND];
            hv[n++] = v[kb + QGPU_SK_U_ENV_MODE]; hv[n++] = v[kb + QGPU_SK_U_ENV_COLOR];
            hv[n++] = v[QGPU_SK_COMBINE(u)]; hv[n++] = v[QGPU_SK_COMBINE_SRC(u)];
        }
        for (u = QGPU_MAX_UNITS; u < IMG_UNITS; u++) {        /* v21 */
            int kb = QGPU_SK_UNIT(u);
            hv[n++] = v[kb + QGPU_SK_U_ENABLE]; hv[n++] = v[kb + QGPU_SK_U_BIND];
            hv[n++] = v[kb + QGPU_SK_U_ENV_MODE]; hv[n++] = v[kb + QGPU_SK_U_ENV_COLOR];
        }
        hv[n++] = v[QGPU_SK_VERTEX_PROGRAM];
        hv[n++] = v[QGPU_SK_FRAGMENT_PROGRAM];
        memcpy(v, p->st, sizeof(v));
        for (u = 0, n = 0; u < QGPU_MAX_UNITS; u++) {
            int kb = QGPU_SK_UNIT(u);
            v[kb + QGPU_SK_U_ENABLE] = hv[n++]; v[kb + QGPU_SK_U_BIND] = hv[n++];
            v[kb + QGPU_SK_U_ENV_MODE] = hv[n++]; v[kb + QGPU_SK_U_ENV_COLOR] = hv[n++];
            v[QGPU_SK_COMBINE(u)] = hv[n++]; v[QGPU_SK_COMBINE_SRC(u)] = hv[n++];
        }
        for (u = QGPU_MAX_UNITS; u < IMG_UNITS; u++) {        /* v21 */
            int kb = QGPU_SK_UNIT(u);
            v[kb + QGPU_SK_U_ENABLE] = hv[n++]; v[kb + QGPU_SK_U_BIND] = hv[n++];
            v[kb + QGPU_SK_U_ENV_MODE] = hv[n++]; v[kb + QGPU_SK_U_ENV_COLOR] = hv[n++];
        }
        v[QGPU_SK_VERTEX_PROGRAM] = hv[n++];
        v[QGPU_SK_FRAGMENT_PROGRAM] = hv[n++];
        compute_state(p, ti, w, raw);
        for (r = 0; r < nr; r++)
            for (k = rg[r].lo; k < rg[r].hi; k++)
                if (w[k] != v[k]) {
                    if (first < 0)
                        first = k;
                    d++;
                }
        if (!d) {
            STC.same++;
        } else {
            STC.diff++;
            STC.diff_all++;
            if (STC.told < ST_TOLD) {
                STC.told++;
                gl_note("STATE écart, image %lu : %d clés, première %d : sautée %08lx, "
                        "calculée %08lx\n", G.n_frames, d, first, v[first], w[first]);
            }
            memcpy(v, w, sizeof(v));    /* on envoie le vrai */
        }
    }
    for (r = 0; r < nr; r++)
        for (k = rg[r].lo; k < rg[r].hi; k++) {
            if (p->st_valid && p->st[k] == v[k])
                continue;
            c = reserve(p, QGPU_LEN_SET_STATE);
            c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
            c[1] = k;
            c[2] = v[k];
            p->st[k] = v[k];
        }
    p->st_valid = 1;
    /* Le motif ne part que s'il sert : 33 mots de flux, c'est la commande la
       plus longue du protocole. */
    if (G.v8 && v[QGPU_SK_POLYGON_STIPPLE])
        send_polygon_stipple(p);
}

/* ── A4 : bloc d'état (QGPU_OP_STATE_BLOCK, docs/protocole-v23-etat.md) ──
 *
 * Même contrat que send_state, travail déplacé vers l'hôte : les clés
 * CHAUDES (unités, depuis le verdict `ti` ; programmes) sont faites ici et
 * envoyées par SET_STATE quand elles diffèrent de p->st (comme le chemin
 * sauté du lot 4) ; tout le reste — ce que compute_state lisait de GLEngine —
 * part en octets bruts dans STATE_BLOCK, quand le lot 4 ne l'aurait pas
 * sauté. Le device en tire les clés et ne pose que celles qui changent. */
static int state_ranges(int lo[6], int hi[6])
{
    int nr = 0;
    lo[nr] = 1; hi[nr] = G.v7 ? PLUGIN_SK_END_GEOM : QGPU_SK_LIGHTING; nr++;
    if (G.v8) { lo[nr] = QGPU_SK_BLEND_COLOR; hi[nr] = PLUGIN_SK_END_V8; nr++; }
    if (G.tex14) { lo[nr] = QGPU_SK_TEX_LOD_BIAS0; hi[nr] = QGPU_SK_POINT_ATT_QUAD + 1; nr++; }
    if (G.prog) { lo[nr] = QGPU_SK_VERTEX_PROGRAM; hi[nr] = QGPU_SK_FRAGMENT_PROGRAM + 1; nr++; }
    if (G.units > 4) { lo[nr] = QGPU_SK_TEXTURE4; hi[nr] = QGPU_SK_TEX_LOD_BIAS4 + 4; nr++; }
    if (G.img_units > QGPU_MAX_UNITS) { lo[nr] = QGPU_SK_TEXTURE8; hi[nr] = QGPU_SK_UNIT(IMG_UNITS - 1) + 4; nr++; }
    return nr;
}

static unsigned char st_is_hot[QGPU_SK_COUNT];

/* Clés chaudes des plages, dans l'ordre (liste faite une fois : les plages
   ne dépendent que des capacités du device). */
static const int *hot_list(int *n)
{
    static int hot[QGPU_MAX_UNITS * 6 + (IMG_UNITS - QGPU_MAX_UNITS) * 4 + 2], nhot = -1;
    if (nhot < 0) {
        int u, r, k, nr, lo[6], hi[6];
        for (u = 0; u < QGPU_MAX_UNITS; u++) {
            int kb = QGPU_SK_UNIT(u);
            st_is_hot[kb + QGPU_SK_U_ENABLE] = st_is_hot[kb + QGPU_SK_U_BIND] = 1;
            st_is_hot[kb + QGPU_SK_U_ENV_MODE] = st_is_hot[kb + QGPU_SK_U_ENV_COLOR] = 1;
            st_is_hot[QGPU_SK_COMBINE(u)] = st_is_hot[QGPU_SK_COMBINE_SRC(u)] = 1;
        }
        for (u = QGPU_MAX_UNITS; u < IMG_UNITS; u++) {
            int kb = QGPU_SK_UNIT(u);
            st_is_hot[kb + QGPU_SK_U_ENABLE] = st_is_hot[kb + QGPU_SK_U_BIND] = 1;
            st_is_hot[kb + QGPU_SK_U_ENV_MODE] = st_is_hot[kb + QGPU_SK_U_ENV_COLOR] = 1;
        }
        st_is_hot[QGPU_SK_VERTEX_PROGRAM] = st_is_hot[QGPU_SK_FRAGMENT_PROGRAM] = 1;
        nr = state_ranges(lo, hi);
        nhot = 0;
        for (r = 0; r < nr; r++)
            for (k = lo[r]; k < hi[r]; k++)
                if (st_is_hot[k] && nhot < (int)(sizeof(hot) / sizeof(hot[0])))
                    hot[nhot++] = k;
    }
    *n = nhot;
    return hot;
}

/* ── 21/10 (POMPPC_GL_STUNIT, docs/d3-plugin-x86.md §10) ──
 * Quand le verdict `ti` diffère de la dernière série (hot_ti), la voie
 * d'avant refait les clés de TOUTES les unités (state_units, 8 + 8) et
 * compare toute la liste chaude ; DOOM 3 ne relie que 1 à 3 unités par
 * interaction. Ici : seules les unités dont le TexUnit a changé sont
 * refaites, et seules leurs clés (et celles des programmes) sont comparées,
 * DANS L'ORDRE de la liste chaude — même flux. Une unité dont le TexUnit
 * n'a pas changé (même époque des textures) redonnerait les clés de la
 * série précédente, déjà dans p->st : c'est l'hypothèse même de la reprise
 * « verdict identique » (hot_ti), restreinte à l'unité. STUNIT=2 : la voie
 * complète est jouée aussi, et toute différence d'envoi est comptée
 * (n_su_chk_diff) ; c'est la complète qui part. */
#define SU_KEYS 6
static int su_n[IMG_UNITS], su_idx[IMG_UNITS][SU_KEYS], su_prog[2], su_nprog = -1, su_bad;

static void su_init(void)
{
    const int *hot;
    int n, i, u;
    if (su_nprog >= 0)
        return;
    hot = hot_list(&n);
    su_nprog = 0;
    for (i = 0; i < n; i++) {
        int k = hot[i], found = -1;
        if (k == QGPU_SK_VERTEX_PROGRAM || k == QGPU_SK_FRAGMENT_PROGRAM) {
            if (su_nprog < 2)
                su_prog[su_nprog++] = i;
            else
                su_bad = 1;
            continue;
        }
        for (u = 0; u < IMG_UNITS && found < 0; u++) {
            int kb = QGPU_SK_UNIT(u);
            if (k == kb + QGPU_SK_U_ENABLE || k == kb + QGPU_SK_U_BIND ||
                k == kb + QGPU_SK_U_ENV_MODE || k == kb + QGPU_SK_U_ENV_COLOR ||
                (u < QGPU_MAX_UNITS && (k == QGPU_SK_COMBINE(u) || k == QGPU_SK_COMBINE_SRC(u))))
                found = u;
        }
        if (found >= 0 && su_n[found] < SU_KEYS)
            su_idx[found][su_n[found]++] = i;
        else
            su_bad = 1;                 /* clé chaude inattendue : levier coupé */
    }
}

/* Les clés de l'unité u, exactement comme state_units (st_valid supposé). */
static void state_unit_one(PCtx *p, const TexInfo *ti, int u, unsigned long *v)
{
    const TexUnit *tu = &ti->u[u];
    int kb = QGPU_SK_UNIT(u);
    if (u < QGPU_MAX_UNITS) {
        v[kb + QGPU_SK_U_ENABLE] = tu->t != 0;
        v[kb + QGPU_SK_U_BIND] = p->st[kb + QGPU_SK_U_BIND];
        v[kb + QGPU_SK_U_ENV_MODE] = p->st[kb + QGPU_SK_U_ENV_MODE];
        v[kb + QGPU_SK_U_ENV_COLOR] = p->st[kb + QGPU_SK_U_ENV_COLOR];
        v[QGPU_SK_COMBINE(u)] = p->st[QGPU_SK_COMBINE(u)];
        v[QGPU_SK_COMBINE_SRC(u)] = p->st[QGPU_SK_COMBINE_SRC(u)];
        if (tu->t) {
            v[kb + QGPU_SK_U_BIND] = tex_bind_id(tu->t);
            v[kb + QGPU_SK_U_ENV_MODE] = tu->env_mode;
            v[kb + QGPU_SK_U_ENV_COLOR] = tu->env_color;
            v[QGPU_SK_COMBINE(u)] = tu->combine;
            v[QGPU_SK_COMBINE_SRC(u)] = tu->combine_src;
        }
    } else {
        v[kb + QGPU_SK_U_ENABLE] = tu->t != 0;
        v[kb + QGPU_SK_U_BIND] = tu->t ? tex_bind_id(tu->t) : p->st[kb + QGPU_SK_U_BIND];
        v[kb + QGPU_SK_U_ENV_MODE] = 0x2100;
        v[kb + QGPU_SK_U_ENV_COLOR] = 0;
    }
}

/* TexUnit égaux (cinq mots, sans bourrage : même réponse que memcmp). */
HOT int tu_same(const TexUnit *a, const TexUnit *b)
{
    return a->t == b->t && a->env_mode == b->env_mode && a->env_color == b->env_color &&
           a->combine == b->combine && a->combine_src == b->combine_src;
}

/* Unités dont le TexUnit diffère (bit u). */
static unsigned long su_diff(const TexInfo *a, const TexInfo *b)
{
    unsigned long m = 0;
    int u;
    for (u = 0; u < IMG_UNITS; u++)
        if (!tu_same(&a->u[u], &b->u[u]))
            m |= 1UL << u;
    return m;
}

/* Série partielle (chm : unités changées) : rend 1 si elle a eu lieu (sinon
   la voie complète suit). */
#define SU_HW ((IMG_UNITS * SU_KEYS + 2 + 31) / 32)
static int su_partial(PCtx *p, const TexInfo *tk, unsigned long *v, unsigned long chm)
{
    unsigned long hm[SU_HW];            /* positions de la liste chaude à comparer */
    int u, j, w, nu = 0;
    const int *hot;
    unsigned long *c;
    su_init();
    if (su_bad)
        return 0;
    hot = hot_list(&j);
    for (w = 0; w < SU_HW; w++)
        hm[w] = 0;
    for (u = 0; u < IMG_UNITS; u++) {
        if (!(chm & (1UL << u)))
            continue;
        p->hot_ti.u[u] = tk->u[u];
        if (!su_n[u])
            continue;                   /* unité hors des plages : aucune clé */
        state_unit_one(p, tk, u, v);
        for (j = 0; j < su_n[u]; j++)
            hm[su_idx[u][j] >> 5] |= 0x80000000UL >> (su_idx[u][j] & 31);
        nu++;
    }
    if (su_nprog) {
        state_progs(p, v);
        for (j = 0; j < su_nprog; j++)
            hm[su_prog[j] >> 5] |= 0x80000000UL >> (su_prog[j] & 31);
    }
    for (w = 0; w < SU_HW; w++)         /* ordre de la liste chaude */
      while (hm[w]) {
        int b = __builtin_clz(hm[w]), k = hot[w * 32 + b];
        hm[w] &= ~(0x80000000UL >> b);
        if (p->st[k] == v[k])
            continue;
        c = reserve(p, QGPU_LEN_SET_STATE);
        c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
        c[1] = k;
        c[2] = v[k];
        p->st[k] = v[k];
        STC.hot++;
      }
    G.n_su_part++;
    G.n_su_units += nu;
    return 1;
}

/* STUNIT=2 : ce que la série partielle enverrait, comparé à la complète
   (sans rien envoyer ni toucher). 1 = identique. */
static int su_check(PCtx *p, const TexInfo *ti, const TexInfo *tk)
{
    unsigned long v[QGPU_SK_COUNT], w[QGPU_SK_COUNT];
    unsigned char sent_p[QGPU_SK_COUNT];
    const int *hot;
    int n, i, u, j, d = 0;
    su_init();
    if (su_bad)
        return 1;
    hot = hot_list(&n);
    memset(sent_p, 0, sizeof(sent_p));
    for (u = 0; u < IMG_UNITS; u++) {
        if (!su_n[u] || tu_same(&tk->u[u], &p->hot_ti.u[u]))
            continue;
        state_unit_one(p, tk, u, v);
        for (j = 0; j < su_n[u]; j++) {
            int k = hot[su_idx[u][j]];
            if (p->st[k] != v[k])
                sent_p[k] = 1;
        }
    }
    state_progs(p, v);
    for (j = 0; j < su_nprog; j++) {
        int k = hot[su_prog[j]];
        if (p->st[k] != v[k])
            sent_p[k] = 1;
    }
    state_units(p, ti, w);
    state_progs(p, w);
    for (i = 0; i < n; i++) {
        int k = hot[i];
        int sent_f = p->st[k] != w[k];
        if (sent_f != sent_p[k] || (sent_f && v[k] != w[k]))
            d++;
    }
    return d == 0;
}

/* La même photographie que celle écrite dans STATE_BLOCK. Le masque du
 * helper n'autorise que des différences cull/stencil (et les mots arrière
 * que le décodeur du bloc ignore). Les autres champs restent identiques. */
static void stpatch_snapshot(uint32_t *a, unsigned long fl, PCtx *p,
                             unsigned long sbits, const unsigned char *g)
{
    uint32_t *w = a + QGPU_SB_HDR;
    int i;
    a[0] = fl; a[1] = p->sw; a[2] = p->sh; a[3] = sbits;
    memcpy(w, g + QGPU_SB_W0_OFF, QGPU_SB_W0_N * 4); w += QGPU_SB_W0_N;
    memcpy(w, g + QGPU_SB_W1_OFF, QGPU_SB_W1_N * 4); w += QGPU_SB_W1_N;
    memcpy(w, g + QGPU_SB_W2_OFF, QGPU_SB_W2_N * 4); w += QGPU_SB_W2_N;
    memcpy(w, g + QGPU_SB_W3_OFF, QGPU_SB_W3_N * 4); w += QGPU_SB_W3_N;
    for (i = 0; i < QGPU_SB_LOD_N; i++)
        *w++ = GLD_U32(g, QGPU_SB_LOD_OFF + i * QGPU_SB_LOD_STRIDE);
    if (p->ws_rgn)
        stateblk_ws_scissor(p, a);
}

static int stpatch_try(PCtx *p, const TexInfo *ti, int raw, unsigned long fl,
                       unsigned long sbits, const unsigned char *g)
{
    uint32_t next[POMPPC_STPATCH_WORDS];
    PomppcStatePatch patch;
    unsigned long gen = p->stp_gen, *c;
    unsigned i;
    if (!p->st_valid || !p->stp_valid) {
        G.n_stp_cache++;
        return 0;
    }
    stpatch_snapshot(next, fl, p, sbits, g);
    if (!pomppc_stpatch_make(p->stp_snap, next, &patch)) {
        if (patch.why == 1) G.n_stp_header++;
        else if (patch.why == 3) G.n_stp_enum++;
        else G.n_stp_other++;
        return 0;
    }
    if (G.stblk_check) {
        unsigned long ref[QGPU_SK_COUNT], pred[QGPU_SK_COUNT];
        int lo[6], hi[6], nr = state_ranges(lo, hi), r, k, nhot, diff = 0;
        /* Mode 2 : p->st froid exact, maintenu par STATE_BLOCK_CHECK. La
           voie pleine rend l'image, même si une hypothèse est prise en faute. */
        hot_list(&nhot);
        compute_state(p, ti, ref, raw);
        memcpy(pred, p->st, sizeof(pred));
        for (i = 0; i < patch.n; i++)
            pred[patch.key[i]] = patch.val[i];
        for (r = 0; r < nr; r++)
            for (k = lo[r]; k < hi[r]; k++)
                if (!st_is_hot[k] && pred[k] != ref[k])
                    diff++;
        G.n_stp_chk++;
        if (diff) {
            G.n_stp_diff++;
            if (G.n_stp_told++ < 24)
                gl_note("STPATCH écart image %lu : %d clés froides\n", G.n_frames, diff);
        }
        return 0;                       /* toujours la voie de référence */
    }
    /* Même sans clé, conserver la frontière du bloc complet : reserve
       ferme RUN/RAW différés et lie p avant le prochain dessin. L'équivalence
       du vecteur froid ne suffit pas à supprimer ces effets de flux.
       Une seule réservation ; elle peut attendre/vider et relâcher G.mu : un
       changement de référence impose le bloc complet. CTX_BIND peut rester. */
    c = reserve(p, patch.n * QGPU_LEN_SET_STATE);
    if (!p->st_valid || !p->stp_valid || p->stp_gen != gen) {
        G.ncmd -= patch.n * QGPU_LEN_SET_STATE;
        G.n_stp_race++;
        return 0;
    }
    for (i = 0; i < patch.n; i++) {
        c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
        c[1] = patch.key[i]; c[2] = patch.val[i];
        c += QGPU_LEN_SET_STATE;
    }
    pomppc_stpatch_save(p->stp_snap, next);
    p->stp_gen++;
    G.n_stp_take++;
    G.n_stp_keys += patch.n;
    return 1;
}

static void send_state_blk(PCtx *p, const TexInfo *ti, int raw)
{
    unsigned long v[QGPU_SK_COUNT], w[QGPU_SK_COUNT], *c, *sbargs, fl;
    unsigned long sbits = GLD_U32(p->ctx, CTX_STENCIL_BITS);
    unsigned char *g = gls(p);
    const int *hot;
    int i, k, nhot, skip, valid = p->st_valid;

    skip = G.stskip && raw && p->st_valid && p->st_known && !p->st_dirty &&
           p->st_raw == raw && p->st_sw == p->sw && p->st_sh == p->sh &&
           p->st_stencil == p->stencil && p->st_sbits == sbits;
    if (skip && G.stblk_check && G.stcheck) {
        /* lot 4, contrôle : p->st est tenu en entier sous contrôle ; le
           calcul complet doit redonner les clés non chaudes */
        int lo[6], hi[6], nr = state_ranges(lo, hi), r, d = 0, first = -1;
        hot_list(&nhot);
        compute_state(p, ti, w, raw);
        for (r = 0; r < nr; r++)
            for (k = lo[r]; k < hi[r]; k++)
                if (!st_is_hot[k] && w[k] != p->st[k]) {
                    if (first < 0)
                        first = k;
                    d++;
                }
        if (!d) {
            STC.same++;
        } else {
            STC.diff++;
            STC.diff_all++;
            if (STC.told < ST_TOLD) {
                STC.told++;
                gl_note("STATE écart, image %lu : %d clés, première %d : sautée %08lx, "
                        "calculée %08lx\n", G.n_frames, d, first, p->st[first], w[first]);
            }
            skip = 0;                   /* on envoie le vrai */
        }
    }
    /* clés chaudes : verdict et programmes, avant le bloc. Les unités ne
       sont refaites que si leur verdict a changé depuis la dernière série
       (hot_ti) ; sous contrôle, elles le sont toujours et un envoi alors que
       le verdict était « le même » est un écart. */
    {
        static const TexInfo ti_zero;
        const TexInfo *tk = ti ? ti : &ti_zero;
        /* 21/10 (STUNIT) : unités changées relevées une fois, mot à mot ;
           « même verdict » = aucune unité changée (= le memcmp d'avant) */
        int part = G.stunit == 1 && valid && p->hot_valid && p->hot_epoch == vd_epoch &&
                   !G.stblk_check;
        unsigned long chm = part ? su_diff(tk, &p->hot_ti) : 0;
        int same = part ? chm == 0 :
                   valid && p->hot_valid && p->hot_epoch == vd_epoch &&
                   !memcmp(tk, &p->hot_ti, sizeof(TexInfo));
        if (same && !G.stblk_check) {
            STC.hot_skip++;
            if (G.prog) {
                state_progs(p, v);
                for (k = QGPU_SK_VERTEX_PROGRAM; k <= QGPU_SK_FRAGMENT_PROGRAM; k++) {
                    if (p->st[k] == v[k])
                        continue;
                    c = reserve(p, QGPU_LEN_SET_STATE);
                    c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
                    c[1] = k;
                    c[2] = v[k];
                    p->st[k] = v[k];
                    STC.hot++;
                }
            }
        } else if (part && su_partial(p, tk, v, chm)) {
            /* 21/10 : STUNIT, série partielle faite */
        } else {
            int sent = 0;
            if (G.stunit == 2 && valid && p->hot_valid && p->hot_epoch == vd_epoch &&
                !G.stblk_check) {
                G.n_su_chk++;
                if (!su_check(p, ti, tk))
                    G.n_su_chk_diff++;
            }
            state_units(p, ti, v);
            state_progs(p, v);
            hot = hot_list(&nhot);
            for (i = 0; i < nhot; i++) {
                k = hot[i];
                if (valid && p->st[k] == v[k])
                    continue;
                c = reserve(p, QGPU_LEN_SET_STATE);
                c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
                c[1] = k;
                c[2] = v[k];
                p->st[k] = v[k];
                STC.hot++;
                if (k != QGPU_SK_VERTEX_PROGRAM && k != QGPU_SK_FRAGMENT_PROGRAM)
                    sent++;
            }
            if (same)
                STC.hot_chk++;
            if (same && sent) {         /* contrôle : la reprise aurait menti */
                STC.hot_diff++;
                STC.hot_diff_all++;
                if (STC.told < ST_TOLD) {
                    STC.told++;
                    gl_note("STATEBLK écart des unités, image %lu : %d clés\n",
                            G.n_frames, sent);
                }
            }
            p->hot_ti = *tk;
            p->hot_epoch = vd_epoch;
            p->hot_valid = 1;
        }
    }
    if (skip) {
        STC.skip++;
    } else {
        if (G.stblk_check)
            compute_state(p, ti, w, raw);
        fl = (raw ? QGPU_SB_F_RAW : 0) | (valid ? QGPU_SB_F_VALID : 0) |
             (p->stencil ? QGPU_SB_F_STENCIL : 0) | (G.stblk_check ? QGPU_SB_F_CHECK : 0) |
             (G.v7 ? QGPU_SB_F_V7 : 0) | (G.v8 ? QGPU_SB_F_V8 : 0) |
             (G.tex14 ? QGPU_SB_F_TEX14 : 0) | (G.prog ? QGPU_SB_F_PROG : 0) |
             (G.units > 4 ? QGPU_SB_F_UNITS8 : 0) |
             (G.img_units > QGPU_MAX_UNITS ? QGPU_SB_F_GLSL : 0);
        if (G.stpatch && stpatch_try(p, ti, raw, fl, sbits, g))
            goto state_written;
        c = reserve(p, G.stblk_check ? QGPU_LEN_STATE_BLOCK_CHECK : QGPU_LEN_STATE_BLOCK);
        c[0] = QGPU_CMD_HDR(QGPU_OP_STATE_BLOCK,
                            G.stblk_check ? QGPU_LEN_STATE_BLOCK_CHECK : QGPU_LEN_STATE_BLOCK);
        c[1] = fl;
        c[2] = p->sw;
        c[3] = p->sh;
        c[4] = sbits;
        sbargs = c + 1;
        c += 1 + QGPU_SB_HDR;
        memcpy(c, g + QGPU_SB_W0_OFF, QGPU_SB_W0_N * 4);
        c += QGPU_SB_W0_N;
        memcpy(c, g + QGPU_SB_W1_OFF, QGPU_SB_W1_N * 4);
        c += QGPU_SB_W1_N;
        memcpy(c, g + QGPU_SB_W2_OFF, QGPU_SB_W2_N * 4);
        c += QGPU_SB_W2_N;
        memcpy(c, g + QGPU_SB_W3_OFF, QGPU_SB_W3_N * 4);
        c += QGPU_SB_W3_N;
        for (i = 0; i < QGPU_SB_LOD_N; i++)
            *c++ = GLD_U32(g, QGPU_SB_LOD_OFF + i * QGPU_SB_LOD_STRIDE);
        if (p->ws_rgn)
            stateblk_ws_scissor(p, (uint32_t *)sbargs);
        if (G.stpatch) {
            /* Référence = octets VRAIMENT écrits, après reserve (qui peut
               avoir rendu G.mu), et jamais une photographie antérieure. */
            memcpy(p->stp_snap, sbargs, sizeof(p->stp_snap));
            p->stp_valid = 1;
            p->stp_gen++;
            G.n_stp_full++;
        }
        if (G.stblk_check) {
            /* le vecteur de compute_state ; p->st reste tenu en entier (les
               clés chaudes de w sont celles envoyées ci-dessus) */
            memcpy(c, w, sizeof(w));
            memcpy(p->st, w, sizeof(w));
            p->st_host = 0;
        } else {
            p->st_host = 1;
        }
        STC.full++;
        STC.blk++;
state_written:
        p->st_known = 1;
        p->st_dirty = 0;
        p->st_raw = raw;
        p->st_sw = p->sw;
        p->st_sh = p->sh;
        p->st_stencil = p->stencil;
        p->st_sbits = sbits;
    }
    p->st_valid = 1;
    if (G.v8 && GLD_U8(g, GS_POLY_STIPPLE))
        send_polygon_stipple(p);
}

/* ── Génériques à taille déclarée (QGPU_CAP_GEN_SIZES) ──
 * La clé QGPU_SK_GEN_SIZES est un état du contexte qui s'applique à TOUS les
 * DRAW_RAW / DRAW_RAW_BUF qui suivent. Le chemin tableaux déclare la taille
 * des tableaux (va_gen_sizes) ; Begin/End (descripteur de GLEngine) écrit
 * toujours 4 flottants par générique. Seuls les champs des génériques
 * PRÉSENTS dans le format comptent pour le device : on ne renvoie la clé que
 * si ceux-là diffèrent de ce qu'il a. Sans G.gensizes, la clé n'est jamais
 * posée et reste à 0 sur le device. */
static unsigned long gs_fields(unsigned long fmt)
{
    unsigned long m = 0;
    int k;
    for (k = 0; k < QGPU_VF_GEN_MAX; k++)
        if (fmt & QGPU_VF_GEN(k))
            m |= QGPU_GS_FIELD(k);
    return m;
}

/* 1 si le device ne lirait pas les génériques de `fmt` à la taille `gs`
   (gs ne porte que des champs de gs_fields(fmt)). */
static int gs_stale(PCtx *p, unsigned long fmt, unsigned long gs)
{
    if (!G.gensizes || !(fmt & QGPU_VF_GEN_MASK))
        return 0;
    return !p->c_gs_valid || (p->c_gs & gs_fields(fmt)) != gs;
}

/* Écrit SET_STATE(QGPU_SK_GEN_SIZES, gs) dans les 3 mots `c` (place déjà
   prise, contexte déjà lié). */
static void gs_put(unsigned long *c, PCtx *p, unsigned long gs)
{
    c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
    c[1] = QGPU_SK_GEN_SIZES;
    c[2] = gs;
    p->c_gs = gs;
    p->c_gs_valid = 1;
}

/* Le dessin qui suit écrira-t-il la profondeur ? (GL : seulement si le test est actif) */
static int writes_depth(PCtx *p)
{
    unsigned char *g = gls(p);
    /* le stencil partage le mot (et donc la fraîcheur) de la profondeur */
    if (stencil_active(p) && (GLD_U32(g, GS_STENCIL_WMASK) & 0xFF))
        return 1;
    return GLD_U8(g, GS_DEPTH_TEST) && GLD_U8(g, GS_DEPTH_MASK);
}


/* ═══════════════ requêtes d'occlusion (v8, OpenGL 1.5) ═══════════════
 *
 * Relevé par lecture de GLEngine (docs/re/etat-v8.md §3) : le moteur tient
 * l'objet de requête lui-même (table de hachage, compte de références) et ne
 * demande au pilote que cinq choses, une par renderer du contexte :
 *
 *   gldCreateQuery(drvctx, &poignée)                entrée gld n° 45 (+0x1c8)
 *   gldDestroyQuery(drvctx, poignée)                entrée gld n° 46 (+0x1cc)
 *   gldGetQueryInfo(drvctx, poignée, nom, &valeur)  entrée gld n° 47 (+0x1d0)
 *   procédure +0x68 (drvctx, poignée)               glBeginQuery
 *   procédure +0x6c (drvctx, poignée)               glEndQuery
 *
 * Les trois entrées gld du GLDriver d'Apple sont des bouchons (`li r3,0; blr`)
 * et il n'installe rien en +0x68 / +0x6c. Mesuré dans l'invité (scène
 * « qprobe ») : sous le rendu d'Apple seul, glBeginQuery / glEndQuery /
 * glGetQueryObjectuiv ne rendent AUCUNE erreur GL et n'écrivent rien — une
 * application lit le contenu initial de sa variable. C'est donc la seule
 * fonction de ce lot que le repli logiciel ne tient pas du tout : le plugin la
 * tient entièrement, ou elle n'est pas annoncée.
 *
 * La poignée rendue au moteur est `identifiant + 1` : GLEngine range 0 dans
 * l'objet quand il n'y a pas de requête, et le premier client a justement
 * l'identifiant 0 (query_base = index de tranche × QGPU_CLIENT_QUERY_IDS).
 *
 * EXACTITUDE. Le compte de l'hôte ne porte que les fragments qu'il a
 * rastérisés. Si un dessin retombe sur le rendu d'Apple pendant qu'une requête
 * court, ses fragments manqueraient. On ajoute alors l'aire de la surface au
 * compte : sur-estimer est la SEULE direction sans danger, puisqu'une requête
 * d'occlusion se lit « si le compte est nul, je peux sauter l'objet » — un
 * objet déclaré visible est dessiné, donc l'image reste exacte, seule la
 * vitesse souffre. Le bilan compte le cas (« requete:repli-logiciel ») ; il
 * doit rester à zéro sur les scènes et sur les jeux.
 */
#define GL_QUERY_RESULT_AVAILABLE 0x8867

static unsigned long qry_used;                        /* identifiants pris */
static unsigned long qry_extra[QGPU_CLIENT_QUERY_IDS];/* replis pendant la requête */

static unsigned long sat_add(unsigned long a, unsigned long b)
{
    return (a > 0xFFFFFFFFUL - b) ? 0xFFFFFFFFUL : a + b;
}

/* ── 30/09 : SOUMISSION ANTICIPÉE DES REQUÊTES (docs/backend-gl-attente.md §7) ──
 *
 * Où l'invité attend. DarkPlaces (Nexuiz) pose ses ~14 requêtes de halos juste
 * APRÈS ~430 dessins, puis lit leurs comptes. Le premier q_info soumet alors
 * une moitié de ~430 lots, et son wait_half attend que l'hôte les exécute et
 * que le GPU les rende : 2,5 ms/image en GLSL (6 % du temps d'image).
 *
 * La coupe. POMPPC_GL_QFLUSH=1 : au PREMIER QUERY_BEGIN d'une soumission, si
 * la moitié courante porte au moins QCUT_MIN mots de flux, on la soumet
 * (flush, asynchrone) AVANT d'émettre la requête, sans attendre sa barrière.
 * L'hôte rend les 430 lots pendant que le jeu émet ses requêtes ; au premier
 * q_info, il ne reste que les petits dessins des requêtes. flush() fait
 * switch_half, qui attend l'AUTRE moitié : la soumission d'avant, que l'hôte
 * exécute de toute façon avant celle-ci (file dans l'ordre) — cette attente
 * était déjà comprise dans celle du q_info. Protocole inchangé.
 *
 * Cas :
 *   — QUERY_BEGIN répétés : qcut_seq retient la soumission (G.sub_seq, celle
 *     que la moitié courante deviendra) qui porte déjà un QUERY_BEGIN ; on ne
 *     coupe qu'au premier, jamais entre les 14 requêtes ;
 *   — requête ouverte à cheval : la coupe précède le QUERY_END implicite de
 *     q_begin ; une requête qui court d'une soumission à la suivante existait
 *     déjà (moitié pleine) et le cœur la tient par contexte ;
 *   — moitié pleine : reserve() soumet elle-même ; qcut_seq est relevé APRÈS
 *     la réservation du QUERY_BEGIN, donc sur la moitié qui le porte ;
 *   — octets de BAR0 : flush() est le geste ordinaire (arène, sommets et
 *     indices restent dans la moitié soumise, en vol jusqu'à sa barrière) ;
 *   — BeginPrimitiveBuffer ouvert (G.npend), synchrone (G.async nul), une
 *     seule moitié : pas de coupe (flush y soumettrait en synchrone) ;
 *   — G.mu relâché par flush (switch_half) : le contexte est recherché de
 *     nouveau, comme après toute attente ;
 *   — vidage (POMPPC_GL_DUMP) : une soumission de plus par image, vidée comme
 *     les autres ; le rejeu joue des soumissions, il n'en suppose pas le
 *     découpage.
 * Compteurs : ligne QRY de la note (qry_frame), toutes les CNT_PERIOD images
 * et à la sortie. */
#define QCUT_MIN     256                /* mots de flux (1 Kio) : quelques lots */
static int qcut_on = -1;                /* -1 : POMPPC_GL_QFLUSH pas encore lu */
static unsigned long qcut_min = QCUT_MIN;
static unsigned long qcut_seq = ~0UL;   /* soumission qui porte déjà un QUERY_BEGIN */
static struct {
    unsigned long begin, cut, skip, info;       /* période */
    unsigned long info1;                        /* lectures qui soumettent des QUERY_BEGIN */
    double        t_cut, t_info, t_info1, t_wait0;
    double        t_lead, cut_at;               /* avance : de la coupe à la 1re lecture */
    unsigned long a_begin, a_cut, a_info;       /* toute la vie */
    unsigned long f0;                           /* début de la période */
    double        a_t_cut, a_t_info;
} QC;

static void qcut_init(void)
{
    const char *e = getenv("POMPPC_GL_QFLUSH");
    /* allumée par défaut depuis le 01/10 ; POMPPC_GL_QFLUSH=0 l'éteint */
    unsigned long v = e && *e ? strtoul(e, 0, 0) : 1;
    qcut_on = v != 0;
    if (v > 1)
        qcut_min = v;                   /* POMPPC_GL_QFLUSH=<n> : seuil en mots */
}

/* Ligne QRY de la note : toutes les CNT_PERIOD images (stats_frame), et une
   dernière à la sortie (on_exit_stats, POMPPC_GL_STATS) pour les processus
   courts (gltest). Preuve de la coupe sans `sample`. */
static void qry_frame(int fin)
{
    double tw;
    unsigned long nf;
    if (!fin && G.n_frames % CNT_PERIOD != 0)
        return;
    if (qcut_on < 0)
        qcut_init();
    nf = G.n_frames - QC.f0 ? G.n_frames - QC.f0 : 1;
    QC.f0 = G.n_frames;
    tw = G.t_wait - QC.t_wait0;
    QC.t_wait0 = G.t_wait;
    QC.a_begin += QC.begin; QC.a_cut += QC.cut; QC.a_info += QC.info;
    QC.a_t_cut += QC.t_cut; QC.a_t_info += QC.t_info;
    if (qcut_on || QC.a_begin || QC.a_info)
        gl_note("QRY image %lu (%lu images%s) : coupe %s (seuil %lu mots) — %lu QUERY_BEGIN, "
                "%lu coupes (%.2f ms d'attente, %.3f ms/image), %lu non coupées, "
                "%lu lectures (%.2f ms d'attente, %.3f ms/image ; dont %lu premières, "
                "%.3f ms/image ; avance de la coupe %.3f ms/image) ; attente totale "
                "%.3f ms/image ; depuis le début : %lu QUERY_BEGIN, %lu coupes, "
                "%lu lectures, attente coupes %.1f ms, lectures %.1f ms\n",
                G.n_frames, nf, fin ? ", sortie" : "", qcut_on ? "allumée" : "éteinte",
                qcut_min, QC.begin, QC.cut, QC.t_cut * 1000, QC.t_cut * 1000 / nf,
                QC.skip, QC.info, QC.t_info * 1000, QC.t_info * 1000 / nf,
                QC.info1, QC.t_info1 * 1000 / nf, QC.t_lead * 1000 / nf, tw * 1000 / nf,
                QC.a_begin, QC.a_cut, QC.a_info,
                QC.a_t_cut * 1000, QC.a_t_info * 1000);
    QC.begin = QC.cut = QC.skip = QC.info = QC.info1 = 0;
    QC.t_cut = QC.t_info = QC.t_info1 = QC.t_lead = 0;
}

/* Les deux procédures de rastérisation. GLEngine ignore leur valeur de retour. */
static long q_begin(void *ctx, unsigned long h)
{
    PCtx *p;
    unsigned long *c, id;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && G.v8 && !qry_off && h && !p->broken && p->qctx >= 0 &&
        h - 1 < QGPU_CLIENT_QUERY_IDS) {
        if (qcut_on < 0)
            qcut_init();
        QC.begin++;
        if (qcut_on && qcut_seq != G.sub_seq && G.ncmd) {
            if (G.ncmd >= qcut_min && G.async && !G.npend && G.nhalf >= 2 && !G.dead) {
                double w = G.t_wait;
                flush();                /* soumise, PAS attendue (§7) */
                QC.cut++;
                QC.t_cut += G.t_wait - w;
                QC.cut_at = now_s();
                p = find_ctx(ctx);      /* G.mu a pu être relâché */
                if (!p || qry_off || p->broken || p->qctx < 0) {
                    pthread_mutex_unlock(&G.mu);
                    return 0;
                }
            } else {
                QC.skip++;
            }
        }
        id = G.query_base + (h - 1);
        /* Le cœur refuse une seconde ouverture ; GLEngine l'interdit déjà, mais
           un contexte détruit puis recréé pourrait laisser la nôtre ouverte. */
        if (p->q_open >= 0) {
            c = reserve(p, QGPU_LEN_QUERY);
            c[0] = QGPU_CMD_HDR(QGPU_OP_QUERY_END, QGPU_LEN_QUERY);
            c[1] = (unsigned long)p->q_open;
        }
        c = reserve(p, QGPU_LEN_QUERY);
        c[0] = QGPU_CMD_HDR(QGPU_OP_QUERY_BEGIN, QGPU_LEN_QUERY);
        c[1] = id;
        qcut_seq = G.sub_seq;           /* après reserve : la moitié qui le porte */
        qry_extra[h - 1] = 0;
        p->q_open = (long)id;
        p->q_extra = 0;
    }
    pthread_mutex_unlock(&G.mu);
    return 0;
}

static long q_end(void *ctx, unsigned long h)
{
    PCtx *p;
    unsigned long *c;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && p->q_open >= 0 && h && h - 1 < QGPU_CLIENT_QUERY_IDS &&
        (unsigned long)p->q_open == G.query_base + (h - 1) && !p->broken) {
        c = reserve(p, QGPU_LEN_QUERY);
        c[0] = QGPU_CMD_HDR(QGPU_OP_QUERY_END, QGPU_LEN_QUERY);
        c[1] = (unsigned long)p->q_open;
        qry_extra[h - 1] = p->q_extra;
        p->q_open = -1;
        p->q_extra = 0;
    }
    pthread_mutex_unlock(&G.mu);
    return 0;
}

/* gldCreateQuery : GLEngine veut UNE poignée par renderer, écrite à *out. */
static long q_create(void *ctx, unsigned long *out)
{
    unsigned long i;
    if (!out)
        return 0;
    *out = 0;
    pthread_mutex_lock(&G.mu);
    for (i = 0; i < QGPU_CLIENT_QUERY_IDS; i++)
        if (!(qry_used & (1UL << i))) {
            qry_used |= 1UL << i;
            qry_extra[i] = 0;
            *out = i + 1;
            break;
        }
    pthread_mutex_unlock(&G.mu);
    (void)ctx;
    return 0;
}

static long q_destroy(void *ctx, unsigned long h)
{
    PCtx *p;
    pthread_mutex_lock(&G.mu);
    if (h && h - 1 < QGPU_CLIENT_QUERY_IDS) {
        p = find_ctx(ctx);
        /* Détruire une requête encore ouverte : la refermer d'abord, sinon son
           identifiant resterait bloqué côté hôte. */
        if (p && p->q_open >= 0 && (unsigned long)p->q_open == G.query_base + (h - 1) &&
            !p->broken && p->qctx >= 0) {
            unsigned long *c = reserve(p, QGPU_LEN_QUERY);
            c[0] = QGPU_CMD_HDR(QGPU_OP_QUERY_END, QGPU_LEN_QUERY);
            c[1] = (unsigned long)p->q_open;
            p->q_open = -1;
        }
        qry_used &= ~(1UL << (h - 1));
        qry_extra[h - 1] = 0;
    }
    pthread_mutex_unlock(&G.mu);
    return 0;
}

/* gldGetQueryInfo(drvctx, poignée, nom, &valeur). L'application demande le
 * compte : c'est un des rares endroits où l'invité a vraiment besoin d'une
 * relecture, donc un des rares où l'on attend la barrière (v9). On lit le mot
 * « disponible » plutôt que de le supposer, comme le protocole le demande. */
static long q_info(void *ctx, unsigned long h, unsigned long pname, unsigned long *out)
{
    PCtx *p;
    unsigned long off, *c, id, avail = 1, n = 0;

    if (!out)
        return 0;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && G.v8 && !qry_off && h && h - 1 < QGPU_CLIENT_QUERY_IDS &&
        !p->broken && p->qctx >= 0 && arena_alloc(8, &off)) {
        id = G.query_base + (h - 1);
        c = reserve(p, QGPU_LEN_QUERY_RESULT);
        c[0] = QGPU_CMD_HDR(QGPU_OP_QUERY_RESULT, QGPU_LEN_QUERY_RESULT);
        c[1] = id;
        c[2] = G.q.base + off;
        {
            int i = G.cur;
            double w = G.t_wait;
            /* « première » lecture : la moitié qu'elle soumet porte des
               QUERY_BEGIN — c'est elle qui attendait les ~430 lots */
            int first = qcut_seq == G.sub_seq;
            flush();
            wait_half(i);
            QC.info++;
            QC.t_info += G.t_wait - w;
            if (first && QC.cut_at > 0) {
                /* temps laissé à l'hôte entre la coupe et cette lecture */
                QC.t_lead += now_s() - (G.t_wait - w) - QC.cut_at;
                QC.cut_at = 0;
            }
            if (first) {
                QC.info1++;
                QC.t_info1 += G.t_wait - w;
            }
        }
        if (!qry_off && !p->broken) {
            const unsigned long *w = (const unsigned long *)(G.q.win + off);
            avail = w[0] ? 1 : 0;
            n = sat_add(w[1], qry_extra[h - 1]);
        }
    }
    *out = (pname == GL_QUERY_RESULT_AVAILABLE) ? avail : n;
    pthread_mutex_unlock(&G.mu);
    return 0;
}

static void *geom_alloc_vb(void *ctx, unsigned long id, unsigned long *n);
static void  geom_complete_vb(void *ctx, void *buf, unsigned long used);
static void  geom_free_vb(void *ctx, void *buf);

/* ── 2.1 : objets tampon à la GeForce3 (docs/re/tableaux-de-sommets.md §3) ──
 * Poignée non nulle + FlushBuffer qui acquitte les bits 0-1. BufferSubData
 * reste à 0 : GLEngine fait le memcpy puis FlushBuffer. En v14 le paquet
 * DRAW_RAW packed est copié une fois dans un tampon hôte ; les dessins
 * suivants du même intervalle émettent DRAW_RAW_BUF sans retraverser BAR0. */
struct PBuf {
    PBuf           *next;
    void          **data;               /* vbo+0x30 */
    unsigned long  *flags;              /* drapeaux par rendu, vbo+0x48+4i */
    unsigned long   last_len;
    long            qid;                /* identifiant hôte, -1 tant qu'inutile */
    unsigned long   qsize;
    unsigned long   pack_fmt, pack_vmin, pack_nverts;
    unsigned long   pack_gs;            /* QGPU_SK_GEN_SIZES de l'emballage : le
                                           pas des sommets du tampon en dépend */
    unsigned long   pack_key;           /* P13 : récapitulatif de TOUT ce que
                                           va_pack_vertex a lu (pointeurs, pas,
                                           types, et valeurs COURANTES des
                                           attributs inactifs) */
    int             dirty;
    /* ── v18 : miroir BRUT pour DRAW_NATIVE ──
       Tranche [rp_off, rp_off + rp_cap) de la réserve rp (-1 : aucune) ; elle
       contient la copie octet pour octet de la copie cliente du VBO (vbo+0x30,
       longueur logique vbo+0x38), aux plages sales près. */
    PBuf           *hnext;              /* chaîne de G.buf_hash */
    int             rp;
    unsigned long   rp_off, rp_cap;
    int             rp_failed;          /* plus de place : ne réessayer qu'après */
    unsigned long   rp_fail_gen;        /*   une libération (G.rp_gen) */
    unsigned long   raw_base;           /* vbo+0x30 au dernier ajustement */
    unsigned long   nomem_until;        /* reste du 29/09 : BUF_CREATE refusé (plafond
                                           hôte) — empaquetage jusqu'à cette image */
    unsigned long   raw_seq;            /* 3e passe : dernière soumission à porter un
                                           BUF_SUBDATA de son miroir brut */
    int             rd_n;               /* plages SALES, triées, disjointes, */
    unsigned long   rd_lo[RD_MAX], rd_hi[RD_MAX];   /* non contiguës ; hi borné
                                           à la taille logique à l'usage */
    unsigned long   rd_gen;             /* 4e passe : avance à chaque rd_all */
};

/* L'objet tampon de GLEngine (docs/re/tableaux-de-sommets.md §3.2) : */
#define VBO_DATA   0x30                 /* ptr : copie cliente (vm_allocate) */
#define VBO_SIZE   0x38                 /* u32 : taille logique (GL_BUFFER_SIZE) */
#define VA_EBO     0x35c                /* V : GL_ELEMENT_ARRAY_BUFFER lié (A+0x34c) */

static unsigned long buf_hash_of(const void *key)
{
    unsigned long k = (unsigned long)key;
    return ((k >> 4) ^ (k >> 14)) & (BUF_HASH - 1);
}

/* v18 : table de hachage — buf_from_vbo tourne par attribut et par dessin, et
   idTech4 a des centaines de VBO (la liste coûtait un parcours chaque fois). */
static PBuf *buf_from_vbo(unsigned long vbo)
{
    PBuf *b;
    void **key;
    if (!vbo)
        return 0;
    key = (void **)(vbo + VBO_DATA);
    for (b = G.buf_hash[buf_hash_of(key)]; b; b = b->hnext)
        if (b->data == key)
            return b;
    return 0;
}

/* ── v18 : plages sales d'un miroir brut ── */
static void rd_all(PBuf *b)
{
    b->rd_n = 1;
    b->rd_lo[0] = 0;
    b->rd_hi[0] = 0xFFFFFFFFUL;         /* borné à la taille logique à l'usage */
    b->rd_gen++;
}

static void rd_remove(PBuf *b, int i)
{
    for (; i + 1 < b->rd_n; i++) {
        b->rd_lo[i] = b->rd_lo[i + 1];
        b->rd_hi[i] = b->rd_hi[i + 1];
    }
    b->rd_n--;
}

/* Plus de place : les deux plages voisines les plus proches fusionnent (on
   recopiera l'écart entre elles — de trop, jamais de moins). */
static void rd_merge_closest(PBuf *b)
{
    int j, best = -1;
    unsigned long gap, bg = 0;
    for (j = 0; j + 1 < b->rd_n; j++) {
        gap = b->rd_lo[j + 1] - b->rd_hi[j];
        if (best < 0 || gap < bg) {
            best = j;
            bg = gap;
        }
    }
    if (best >= 0) {
        b->rd_hi[best] = b->rd_hi[best + 1];
        rd_remove(b, best + 1);
    }
}

/* Ajoute [lo, hi) : fusion avec les voisines qui la touchent. */
static void rd_add(PBuf *b, unsigned long lo, unsigned long hi)
{
    int i, j;
    if (lo >= hi)
        return;
    if (b->rd_n == RD_MAX)
        rd_merge_closest(b);
    for (i = 0; i < b->rd_n && b->rd_lo[i] < lo; i++)
        ;
    for (j = b->rd_n; j > i; j--) {
        b->rd_lo[j] = b->rd_lo[j - 1];
        b->rd_hi[j] = b->rd_hi[j - 1];
    }
    b->rd_lo[i] = lo;
    b->rd_hi[i] = hi;
    b->rd_n++;
    /* recoudre : chevauchements et contacts */
    for (j = 0; j + 1 < b->rd_n; ) {
        if (b->rd_lo[j + 1] <= b->rd_hi[j]) {
            if (b->rd_hi[j + 1] > b->rd_hi[j])
                b->rd_hi[j] = b->rd_hi[j + 1];
            rd_remove(b, j + 1);
        } else {
            j++;
        }
    }
}

static void buf_raw_invalidate_from(unsigned long from)
{
    PBuf *b;
    for (b = G.bufs; b; b = b->next)
        if (b->rp >= 0 && (!from || b->raw_seq >= from))
            rd_all(b);
}

/* ── v18 : réserves (tampons hôte de RAWPOOL_BYTES découpés en tranches) ── */
static void rp_release(int pool, unsigned long off, unsigned long len)
{
    RawExt **pp, *e, *n;
    if (pool < 0 || pool >= G.rp_n || !len)
        return;
    for (pp = &G.rp_free[pool]; *pp && (*pp)->off < off; pp = &(*pp)->next)
        ;
    n = (RawExt *)malloc(sizeof(*n));
    if (!n)
        return;                         /* tranche perdue : seulement de la place */
    n->off = off;
    n->len = len;
    n->next = *pp;
    *pp = n;
    /* fusion avec la suivante, puis avec la précédente */
    if (n->next && n->off + n->len == n->next->off) {
        e = n->next;
        n->len += e->len;
        n->next = e->next;
        free(e);
    }
    for (e = G.rp_free[pool]; e && e->next != n; e = e->next)
        ;
    if (e && e->off + e->len == n->off) {
        e->len += n->len;
        e->next = n->next;
        free(n);
    }
    G.rp_gen++;
}

static int rp_take(int pool, unsigned long len, unsigned long *off)
{
    RawExt **pp, *e;
    for (pp = &G.rp_free[pool]; (e = *pp); pp = &e->next) {
        if (e->len < len)
            continue;
        *off = e->off;
        e->off += len;
        e->len -= len;
        if (!e->len) {
            *pp = e->next;
            free(e);
        }
        return 1;
    }
    return 0;
}

/* Une nouvelle réserve : BUF_CREATE dans une soumission SYNCHRONE à part
   (comme prog_ensure) — un BUF_CREATE perdu dans un lot refusé laisserait des
   BUF_SUBDATA vers un identifiant inconnu (BAD_ARG à chaque lot) ; confirmée,
   la réserve existe pour de bon. */
static long submit_probe(void);
static long buf_alloc_id(void);
static void buf_free_id(long id);
static int rp_create(PCtx *p)
{
    unsigned long *c;
    RawExt *e;
    long id, st;
    if (G.rp_n >= RAWPOOL_MAX || !p || p->qctx < 0 || p->broken || G.state <= 0)
        return -1;
    /* 3e passe : période de pression mémoire (plafond de l'hôte) — pas de
       nouvelle réserve ; l'empaquetage sert en attendant. */
    if (G.nomem_until > G.n_frames)
        return -1;
    e = (RawExt *)malloc(sizeof(*e));
    if (!e)
        return -1;
    id = buf_alloc_id();
    if (id < 0) {
        free(e);
        return -1;
    }
    flush();                            /* tout ce qui précède part d'abord */
    c = reserve(p, QGPU_LEN_BUF_CREATE);
    c[0] = QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE);
    c[1] = (unsigned long)id;
    c[2] = RAWPOOL_BYTES;
    st = submit_probe();
    if (st == QGPU_ST_NO_MEM) {
        /* R5 (14/10) : PAS d'éviction de textures pour une réserve de plus —
           essayé : à 128 Mio DOOM 3 en demandait deux autres (16 Mio
           chacune), le budget des textures tombait de 77 à 42 Mio et chaque
           image en retéléversait 60 Mio. L'empaquetage est rendu par l'hôte
           aussi ; ce n'est pas un repli logiciel. */
        /* 3e passe : NO_MEM n'alloue rien (le cœur l'assure) — l'identifiant
           est libre, et une pression mémoire PASSAGÈRE ne doit pas couper
           DRAW_NATIVE pour toute la session. Nouvel essai après l'échéance. */
        free(e);
        buf_free_id(id);
        G.nomem_until = G.n_frames + NOMEM_BACKOFF;
        gl_note("NATIVE : BUF_CREATE de la réserve %d refusé (plafond mémoire hôte) : "
                "empaquetage jusqu'à l'image %lu\n", G.rp_n, G.nomem_until);
        return -1;
    }
    if (st != QGPU_ST_OK) {
        /* l'identifiant n'est pas rendu : on ne sait pas s'il a été pris */
        free(e);
        gl_note("NATIVE : BUF_CREATE de la réserve %d refusé (statut %ld) : "
                "DRAW_NATIVE coupé\n", G.rp_n, st);
        G.native = 0;
        return -1;
    }
    e->off = 0;
    e->len = RAWPOOL_BYTES;
    e->next = 0;
    G.rp_qid[G.rp_n] = id;
    G.rp_free[G.rp_n] = e;
    gl_note("NATIVE : réserve %d = tampon hôte %ld (%lu Mio)\n", G.rp_n, id,
            (unsigned long)(RAWPOOL_BYTES >> 20));
    return G.rp_n++;
}

/* Le miroir de b tient-il `size` octets ? Sinon une tranche neuve (contenu à
   recopier en entier). 0 = pas de place : repli sur l'empaquetage. */
static int raw_ensure(PCtx *p, PBuf *b, unsigned long size, unsigned long base)
{
    unsigned long cap, off;
    int k;
    if (b->rp >= 0 && b->rp_cap >= size) {
        if (b->raw_base != base) {      /* réallouée par glBufferData */
            b->raw_base = base;
            rd_all(b);
        }
        return 1;
    }
    if (b->rp_failed && b->rp_fail_gen == G.rp_gen)
        return 0;
    if (b->rp >= 0) {
        rp_release(b->rp, b->rp_off, b->rp_cap);
        b->rp = -1;
    }
    cap = (size + RAW_ALIGN - 1) & ~(RAW_ALIGN - 1);
    if (cap > RAWPOOL_BYTES)
        return 0;
    for (k = 0; k < G.rp_n; k++)
        if (rp_take(k, cap, &off))
            break;
    if (k == G.rp_n) {
        k = rp_create(p);
        if (k < 0 && G.nomem_until > G.n_frames)
            return 0;                   /* 3e passe : pression mémoire, nouvel essai à l'échéance */
        if (k < 0 || !rp_take(k, cap, &off)) {
            b->rp_failed = 1;
            b->rp_fail_gen = G.rp_gen;
            return 0;
        }
    }
    b->rp_failed = 0;
    b->rp = k;
    b->rp_off = off;
    b->rp_cap = cap;
    b->raw_base = base;
    rd_all(b);
    return 1;
}

/* Recopie [lo, hi) de la copie cliente dans le miroir : memcpy vers l'arène
   (LECTURE de la mémoire de l'application : sous la garde pack_jmp de
   l'appelant), puis BUF_SUBDATA. Le memcpy passe AVANT reserve : une faute
   ne laisse aucune commande à moitié écrite. */
static int raw_upload(PCtx *p, PBuf *b, unsigned long base,
                      unsigned long lo, unsigned long hi)
{
    unsigned long n, off, *c;
    while (lo < hi) {
        n = hi - lo;
        if (n > RAW_CHUNK)
            n = RAW_CHUNK;
        if (!arena_alloc(n, &off))
            return 0;
        memcpy(G.q.win + off, (const unsigned char *)base + lo, n);
        c = reserve(p, QGPU_LEN_BUF_SUBDATA);
        c[0] = QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA);
        c[1] = (unsigned long)G.rp_qid[b->rp];
        c[2] = b->rp_off + lo;
        c[3] = G.q.base + off;
        c[4] = n;
        b->raw_seq = G.sub_seq;         /* 3e passe : perte ciblée */
        G.n_native_bytes += n;
        G.n_native_subdata++;
        lo += n;
    }
    return 1;
}

/* Rend propre dans le miroir tout ce qui, de [lo, hi), est sale. Le reste
   des plages sales attend un dessin qui le lise (le cache d'idTech4 écrit
   tout son tampon temporaire, puis chaque dessin n'en lit qu'un morceau). */
static int raw_sync(PCtx *p, PBuf *b, unsigned long base, unsigned long size,
                    unsigned long lo, unsigned long hi)
{
    int i = 0;
    unsigned long a, z, ul, uh;
    if (hi > size)
        hi = size;
    while (i < b->rd_n) {
        a = b->rd_lo[i];
        z = b->rd_hi[i] < size ? b->rd_hi[i] : size;
        if (a >= z) {                   /* au-delà de la taille : sans objet */
            rd_remove(b, i);
            continue;
        }
        if (z <= lo || a >= hi) {
            i++;
            continue;
        }
        ul = a > lo ? a : lo;
        uh = z < hi ? z : hi;
        if (ul != a && uh != z && b->rd_n == RD_MAX) {
            /* pas de place pour couper en deux : fusionner ailleurs et
               reprendre (on ne lit jamais plus que ce que le dessin lit —
               la copie cliente peut avoir des pages non mappées) */
            rd_merge_closest(b);
            i = 0;
            continue;
        }
        {
            /* 4e passe : raw_upload peut vider le flux, et ce vidage invalider
               le miroir (rd_all). i, a, z, ul, uh décriraient alors une liste
               qui n'existe plus : la retoucher déclarait propre ce qui ne
               l'était pas (sommets faux en DRAW_NATIVE). On reprend du début. */
            unsigned long gen = b->rd_gen;
            if (!raw_upload(p, b, base, ul, uh))
                return 0;
            if (b->rd_gen != gen) {
                i = 0;
                continue;
            }
        }
        if (ul == a && uh == z) {
            rd_remove(b, i);
        } else if (ul == a) {
            b->rd_lo[i] = uh;
            b->rd_hi[i] = z;
            i++;
        } else if (uh == z) {
            b->rd_hi[i] = ul;
            i++;
        } else {
            int j;
            for (j = b->rd_n; j > i + 1; j--) {
                b->rd_lo[j] = b->rd_lo[j - 1];
                b->rd_hi[j] = b->rd_hi[j - 1];
            }
            b->rd_hi[i] = ul;
            b->rd_lo[i + 1] = uh;
            b->rd_hi[i + 1] = z;
            b->rd_n++;
            i += 2;
        }
    }
    return 1;
}

static long buf_alloc_id(void)
{
    unsigned long i;
    for (i = 0; i < QGPU_CLIENT_BUF_IDS; i++) {
        unsigned long w = i / 32, bit = 1UL << (i % 32);
        if (!(G.buf_used[w] & bit)) {
            G.buf_used[w] |= bit;
            return (long)(G.buf_base + i);
        }
    }
    return -1;
}

static void buf_free_id(long id)
{
    unsigned long i;
    if (id < (long)G.buf_base)
        return;
    i = (unsigned long)id - G.buf_base;
    if (i >= QGPU_CLIENT_BUF_IDS)
        return;
    G.buf_used[i / 32] &= ~(1UL << (i % 32));
}

/* Reste du 29/09 (nomem_seen) : le tampon hôte `id` n'existe pas — BUF_CREATE
   refusé par le plafond. Son identifiant est libre (le cœur accepte un
   BUF_CREATE neuf dessus) ; le VBO repasse par l'empaquetage jusqu'à `until`. */
static void buf_nomem(long id, unsigned long until)
{
    PBuf *b;
    if (id < 0)
        return;
    for (b = G.bufs; b; b = b->next)
        if (b->qid == id) {
            buf_free_id(b->qid);
            b->qid = -1;
            b->qsize = 0;
            b->pack_fmt = 0;
            b->pack_gs = 0;
            b->pack_nverts = 0;
            b->pack_key = 0;
            b->nomem_until = until;
            return;
        }
}

static void buf_host_destroy(PCtx *p, PBuf *b)
{
    unsigned long *c;
    if (!b || b->qid < 0)
        return;
    /* P14 : l'identifiant ne se rend QUE si le BUF_DESTROY est bien parti.
       Sinon un BUF_CREATE le réutiliserait sur un tampon encore vivant côté
       hôte → QGPU_ST_LIMIT → broken_all coupe l'accélération du processus
       entier. Un identifiant perdu, lui, ne coûte qu'un emplacement. */
    if (p && p->qctx >= 0 && !p->broken && G.state > 0) {
        c = reserve(p, QGPU_LEN_BUF);
        c[0] = QGPU_CMD_HDR(QGPU_OP_BUF_DESTROY, QGPU_LEN_BUF);
        c[1] = (unsigned long)b->qid;
        buf_free_id(b->qid);
    }
    b->qid = -1;
    b->qsize = 0;
    b->pack_fmt = 0;
    b->pack_gs = 0;
    b->pack_nverts = 0;
    b->pack_key = 0;
}

static int buf_host_ensure(PCtx *p, PBuf *b, unsigned long bytes)
{
    unsigned long *c;
    long id;
    if (!p || p->qctx < 0 || p->broken || bytes == 0 || bytes > QGPU_MAX_BUF_SIZE)
        return 0;
    if (b->qid >= 0 && b->qsize >= bytes)
        return 1;
    /* reste du 29/09 : plafond mémoire hôte — empaquetage en attendant */
    if (b->nomem_until > G.n_frames || G.nomem_until > G.n_frames)
        return 0;
    buf_host_destroy(p, b);
    id = buf_alloc_id();
    if (id < 0)
        return 0;
    c = reserve(p, QGPU_LEN_BUF_CREATE);
    c[0] = QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE);
    c[1] = (unsigned long)id;
    c[2] = bytes;
    b->qid = id;
    b->qsize = bytes;
    /* I6 (relecture du 24/09) : tampon neuf, contenu indéfini — aucune clé
       d'emballage ne le décrit (buf_host_destroy le fait déjà quand qid ≥ 0 ;
       ici pour tous les chemins). */
    b->pack_nverts = 0;
    b->pack_key = 0;
    return 1;
}

static long buf_create(void *ctx, unsigned long *handle, void **data,
                       unsigned long *flags)
{
    PBuf *b;
    (void)ctx;
    if (!handle)
        return 0;
    b = calloc(1, sizeof(*b));
    if (!b) {
        *handle = 0;
        return 0;
    }
    b->data = data;
    b->flags = flags;
    b->qid = -1;
    b->dirty = 1;
    b->rp = -1;                         /* v18 : pas encore de miroir brut */
    rd_all(b);
    pthread_mutex_lock(&G.mu);
    b->next = G.bufs;
    G.bufs = b;
    {
        unsigned long h = buf_hash_of(data);
        b->hnext = G.buf_hash[h];
        G.buf_hash[h] = b;
    }
    pthread_mutex_unlock(&G.mu);
    *handle = (unsigned long)b;
    return 0;
}

static long buf_destroy(void *ctx, unsigned long handle)
{
    PBuf *b = (PBuf *)handle, **pp, *pctx_b;
    PCtx *p;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (b) {
        buf_host_destroy(p, b);
        for (pp = &G.bufs; (pctx_b = *pp); pp = &pctx_b->next) {
            if (pctx_b == b) {
                *pp = b->next;
                break;
            }
        }
        for (pp = &G.buf_hash[buf_hash_of(b->data)]; (pctx_b = *pp); pp = &pctx_b->hnext) {
            if (pctx_b == b) {
                *pp = b->hnext;
                break;
            }
        }
        /* v18 : la tranche du miroir brut revient à sa réserve. Aucun
           BUF_* : les dessins déjà émis qui la lisent précèdent, dans le
           flux, toute recopie future dans la même tranche. */
        if (b->rp >= 0)
            rp_release(b->rp, b->rp_off, b->rp_cap);
        free(b);
    }
    pthread_mutex_unlock(&G.mu);
    return 0;
}

/* gldFlushBuffer(ctx, poignée, ptr, longueur) — appelé par GLEngine après
 * glBufferData, glBufferSubData (memcpy du moteur : notre BufferSubData rend 0)
 * et glUnmapBuffer (docs/re/tableaux-de-sommets.md §3.0-3.1). C'est LA
 * notification « la copie cliente a changé » : le moteur pose les bits 0-1 de
 * vbo+0x48+4i après une écriture CPU, le pilote les efface ici.
 *
 * v18 : (ptr, longueur) sert de PLAGE SALE du miroir brut quand elle tombe
 * dans [base, base + taille logique) ; sinon (ou POMPPC_GL_NATIVE_RANGE=0)
 * tout le tampon est sale. Hypothèse à confirmer (sonde ci-dessous, note.txt) :
 * ptr = vbo+0x30 + offset et longueur = taille de glBufferSubData — ce que
 * fait le memcpy du moteur juste avant. Une plage PLUS LARGE que l'écriture
 * reste juste (recopie de trop) ; seule une plage fausse ET incluse dans le
 * tampon tromperait le miroir. */
static long buf_flush(void *ctx, unsigned long handle, void *ptr, unsigned long len)
{
    PBuf *b = (PBuf *)handle;
    (void)ctx;
    pthread_mutex_lock(&G.mu);
    if (b) {
        unsigned long base = b->data ? (unsigned long)*b->data : 0;
        unsigned long size = b->data ? GLD_U32((unsigned char *)b->data - VBO_DATA, VBO_SIZE) : 0;
        unsigned long p0 = (unsigned long)ptr;
        static unsigned long told;
        static int proven;              /* un ptr ≠ base a été vu : ptr porte bien
                                           l'offset (sinon « base, longueur de la
                                           sous-écriture » serait indiscernable) */
        int ranged;
        b->last_len = len;
        b->dirty = 1;
        ranged = G.native_range && base && len && p0 >= base && p0 - base <= size &&
                 len <= size - (p0 - base);
        if (ranged && p0 != base)
            proven = 1;
        if (ranged && p0 == base && len < size && !proven)
            ranged = 0;                 /* ambigu tant que rien n'est prouvé */
        if (ranged)
            rd_add(b, p0 - base, p0 - base + len);
        else
            rd_all(b);                  /* raw_sync ne recopiera que ce que les
                                           dessins lisent */
        if (told < 12) {
            told++;
            gl_note("FlushBuffer #%lu : vbo %08lx base %08lx taille %lu ptr %08lx "
                    "(base%+ld) longueur %lu -> %s\n", told,
                    (unsigned long)b->data - VBO_DATA, base, size, p0,
                    (long)(p0 - base), len, ranged ? "plage" : "tout");
        }
        if (b->flags)
            *b->flags &= ~3UL;          /* GeForce3 : rlwinm bits 0-1 */
    }
    pthread_mutex_unlock(&G.mu);
    return 0;
}

static long buf_reclaim(void *ctx, unsigned long handle)
{
    (void)ctx;
    (void)handle;
    return 0;
}

/* ─────────── sonde : programmes de pipeline (ARB vp/fp) — 23/09/2026 ───────────
 * Colin McRae (IndirectX/ZonicLib) emploie des programmes ARB et des attributs
 * génériques : le protocole doit les apprendre (étape D). On journalise ce que
 * GLEngine dépose (docs/re/tableaux-de-sommets.md §4 : le descripteur reçu est
 * ppobj+0x4c8, cible u16 à +0 ; texte ASCII à ppobj+0x14, longueur +0x18), puis
 * on transmet à Apple tel quel. */
typedef long (*pp_create_fn)(void *, unsigned long *, void *);
typedef long (*pp_modify_fn)(void *, unsigned long, unsigned long);
static void pp_log(const char *what, void *desc, unsigned long mask)
{
    static unsigned long n_text, n_param;
    unsigned char *obj = desc ? (unsigned char *)desc - 0x4c8 : 0;
    unsigned long target = desc ? U16(desc, 0) : 0;
    if (!obj)
        return;
    if (mask & 2)
        n_param++;
    if (mask & 1 || !mask) {
        const char *text = (const char *)GLD_U32(obj, 0x14);
        unsigned long len = GLD_U32(obj, 0x18);
        gl_note("PIPELINE %s cible %04lx type %u masque %lx texte %p len %lu (params vus %lu)\n",
                what, target, U16(desc, 2), mask, (void *)text, len, n_param);
        if (text && len && len < 65536 && n_text < 12) {
            char line[200]; unsigned long i, k = 0;
            n_text++;
            for (i = 0; i < len; i++) {
                char ch = text[i];
                if (ch == '\n' || k >= sizeof(line) - 2) {
                    line[k] = 0; gl_note("  | %s\n", line); k = 0;
                    if (ch != '\n') line[k++] = ch;
                } else if (ch != '\r')
                    line[k++] = ch;
            }
            if (k) { line[k] = 0; gl_note("  | %s\n", line); }
        }
    }
}
typedef long (*pp_destroy_fn)(void *, unsigned long);
typedef long (*pp_info_fn)(void *, unsigned long, unsigned long, void *);

static PProg *pprog_of(unsigned long h)
{
    unsigned long i = h - PPROG_HANDLE - 1;
    /* Une entrée ORPHELINE traduit encore sa poignée : GLEngine peut appeler
       Modify/GetInfo/Destroy sur un programme partagé après la destruction du
       contexte qui l'a créé. Sans elle, PPROG_HANDLE+i partait tel quel au
       pilote d'Apple — ou désignait un programme recréé dans la même case. */
    return ((h & 0xfff00000UL) == PPROG_HANDLE && i < PPROG_MAX &&
            (pprog[i].ctx || pprog[i].orphan))
           ? &pprog[i] : 0;
}

static PProg *pprog_find(void *ctx, const unsigned char *obj)
{
    int i;
    for (i = 0; i < PPROG_MAX; i++)
        if (pprog[i].ctx == ctx && pprog[i].obj == obj)
            return &pprog[i];
    return 0;
}

/* 21/10 (POMPPC_GL_PROGMEMO, docs/d3-plugin-x86.md §10) : pprog_find ne
 * dépend que des couples (ctx, obj) de la table ; ils ne changent qu'à
 * pp_create, pp_destroy et à la mort d'un contexte (entrées orphelines), qui
 * font avancer pprog_gen. prog_state demande la même chose plusieurs fois
 * par dessin (clé du verdict au dispatch et au dessin, prog_sync,
 * texture_ok) : la réponse est gardée par étage, pour la génération, le
 * contexte et l'objet de GLEngine. pprog_gen part de 1 : un PCtx neuf
 * (pm_gen à 0) ne la croit jamais. */
static unsigned long pprog_gen = 1;
static PProg *pprog_find_p(PCtx *p, int t, const unsigned char *obj)
{
    PProg *r;
    if (!G.progmemo)
        return pprog_find(p->ctx, obj);
    if (p->pm_gen[t] == pprog_gen && p->pm_obj[t] == obj &&
        (!p->pm_rec[t] || p->pm_rec[t]->ctx == p->ctx)) {
        G.n_pm_hit++;
        return p->pm_rec[t];
    }
    G.n_pm_miss++;
    r = pprog_find(p->ctx, obj);
    p->pm_gen[t] = pprog_gen;
    p->pm_obj[t] = obj;
    p->pm_rec[t] = r;
    return r;
}

static void gprog_stage_gone(PProg *r);   /* v21 */

/* L'objet hôte meurt : PROG_DESTROY si le contexte qgpu vit encore, et les
   miroirs du contexte oublient ce programme. Sous G.mu. */
static void pprog_release(PProg *r)
{
    PCtx *p = find_ctx(r->ctx);
    gprog_stage_gone(r);                /* v21 : étage d'un programme GLSL */
    if (p) {
        if (p->cur_vp == r) p->cur_vp = 0;
        if (p->cur_fp == r) p->cur_fp = 0;
        if (p->vp_rec == r) p->vp_rec = 0;
        if (p->fp_rec == r) p->fp_rec = 0;
        if (r->id >= 0 && r->id < QGPU_MAX_PROG) {
            p->prog_used[r->id] = 0;
            if (G.state > 0 && p->qctx >= 0 && !p->broken) {
                unsigned long *c = reserve(p, QGPU_LEN_PROG);
                c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_DESTROY, QGPU_LEN_PROG);
                c[1] = (unsigned long)r->id;
            }
        }
    }
    r->id = -1;
}

static long pp_create(void *ctx, unsigned long *handle, void *desc)
{
    unsigned long apple = 0;
    long r = ((pp_create_fn)pomppc_real[GLD_CreatePipelineProgram])(ctx, &apple, desc);
    int i;
    pp_log("create", desc, 0);
    if (!handle)
        return r;
    *handle = apple;
    if (r != 0)
        return r;
    pthread_mutex_lock(&G.mu);
    for (i = 0; i < PPROG_MAX && (pprog[i].ctx || pprog[i].orphan); i++)
        ;
    if (i < PPROG_MAX) {
        pprog_gen++;                    /* 21/10 : PROGMEMO */
        memset(&pprog[i], 0, sizeof(pprog[i]));
        pprog[i].ctx = ctx;
        pprog[i].obj = desc ? (unsigned char *)desc - 0x4c8 : 0;
        pprog[i].apple = apple;
        pprog[i].target = desc ? U16(desc, 0) : 0;
        pprog[i].id = -1;
        *handle = PPROG_HANDLE + (unsigned long)i + 1;
    } else {
        gl_note("PIPELINE : table pleine, poignée d'Apple rendue telle quelle\n");
    }
    pthread_mutex_unlock(&G.mu);
    gl_note("  -> poignée %lx (Apple %lx) retour %ld\n", *handle, apple, r);
    return r;
}
static long pp_modify(void *ctx, unsigned long handle, unsigned long mask)
{
    static unsigned long seen;
    PProg *r;
    long rc;
    pthread_mutex_lock(&G.mu);
    r = pprog_of(handle);
    if (r) {
        if (mask & 1) r->text_dirty = 1;
        if (mask & 2) {
            r->local_dirty = 1;
            r->ugen++;                  /* v21 : glUniform sur un étage GLSL */
        }
        handle = r->apple;
    }
    pthread_mutex_unlock(&G.mu);
    rc = ((pp_modify_fn)pomppc_real[GLD_ModifyPipelineProgram])(ctx, handle, mask);
    if (seen++ < 16 || mask & 1)
        gl_note("PIPELINE modify poignée %lx masque %lx\n", handle, mask);
    return rc;
}
static long pp_destroy(void *ctx, unsigned long handle)
{
    PProg *r;
    pthread_mutex_lock(&G.mu);
    r = pprog_of(handle);
    if (r) {
        handle = r->apple;
        if (!r->orphan)                 /* orphelin : plus rien côté hôte */
            pprog_release(r);
        memset(r, 0, sizeof(*r));
        pprog_gen++;                    /* 21/10 : PROGMEMO */
    }
    pthread_mutex_unlock(&G.mu);
    return ((pp_destroy_fn)pomppc_real[GLD_DestroyPipelineProgram])(ctx, handle);
}
static int prog_native_info(PProg *r, unsigned long pname, unsigned long *out);

static long pp_getinfo(void *ctx, unsigned long handle, unsigned long pname, void *out)
{
    PProg *r;
    pthread_mutex_lock(&G.mu);
    r = pprog_of(handle);
    if (r && out && prog_native_info(r, pname, (unsigned long *)out)) {
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    if (r)
        handle = r->apple;
    pthread_mutex_unlock(&G.mu);
    return ((pp_info_fn)pomppc_real[GLD_GetPipelineProgramInfo])(ctx, handle, pname, out);
}

/* Entrées gld que le plugin réalise lui-même, au lieu de les transmettre au
 * rendu d'Apple. Le crochet pomppc_pre rend l'adresse à appeler : il suffit d'y
 * rendre la nôtre, le trampoline saute dedans avec les arguments d'origine.
 * (C'est aussi ce qui évite de toucher à gld_tramp.s, qui est engendré.) */
void *pomppc_gld_override(int id)
{
    /* F6 — la décision se prenait À CHAQUE APPEL, sur des drapeaux qui
       basculent en vol : broken_all coupe G.v7 (chemin brut refusé) ou pose
       qry_off (requêtes non tenues). Un tampon de sommets NÉ chez nous se
       faisait alors libérer par le code d'Apple, qui recevait notre
       vb_scratch ; un DestroyQuery jamais rendu perdait les 16 identifiants du
       client. La table est donc FIGÉE à la première consultation utile :
       l'objet qui naît chez nous meurt chez nous. */
    static int frozen, use_vb, use_qry;

    if (G.state <= 0)
        return 0;
    if (!frozen) {
        use_vb  = G.v7 != 0;
        use_qry = G.v8 && !qry_off;
        frozen  = 1;
    }
    switch (id) {
    case GLD_CreatePipelineProgram: return (void *)pp_create;
    case GLD_ModifyPipelineProgram: return (void *)pp_modify;
    case GLD_DestroyPipelineProgram: return (void *)pp_destroy;     /* v16 */
    case GLD_GetPipelineProgramInfo: return (void *)pp_getinfo;
    case GLD_CreateBuffer:  return (void *)buf_create;
    case GLD_DestroyBuffer: return (void *)buf_destroy;
    case GLD_FlushBuffer:   return (void *)buf_flush;
    case GLD_ReclaimBuffer: return (void *)buf_reclaim;
    }
    if (use_vb) {
        switch (id) {
        case GLD_AllocVertexBuffer:    return (void *)geom_alloc_vb;
        case GLD_CompleteVertexBuffer: return (void *)geom_complete_vb;
        case GLD_FreeVertexBuffer:     return (void *)geom_free_vb;
        }
    }
    if (!use_qry)
        return 0;
    switch (id) {
    case GLD_CreateQuery:  return (void *)q_create;
    case GLD_DestroyQuery: return (void *)q_destroy;
    case GLD_GetQueryInfo: return (void *)q_info;
    default:               return 0;
    }
}

/* ═════════════ chemin brut : la géométrie sur le GPU de l'hôte (v7) ═════════════
 *
 * Quand l'état courant est DANS LE DOMAINE, gldInitDispatch/gldUpdateDispatch
 * rendent le bit 0 (docs/re/verification-tcl.md §3) : GLEngine cesse de
 * transformer, d'éclairer, de découper et d'éliminer les faces, et remet les
 * attributs BRUTS (coordonnées d'objet) dans le tampon que BeginPrimitiveBuffer
 * lui donne, à la disposition du descripteur publié en cfg+0x11c
 * (docs/re/descripteur-de-sommet.md). Hors domaine, on rend le retour d'Apple
 * tel quel et GLEngine reprend tout le travail : le repli est exact.
 *
 * Deux principes tiennent tout le reste :
 *
 *   — ZÉRO COPIE. Le descripteur est choisi pour que la disposition de GLEngine
 *     SOIT celle de DRAW_RAW (position4, normale3, couleur4, brouillard1,
 *     coordonnées de texture 4 par unité, dans l'ordre fixe du protocole), et
 *     BeginPrimitiveBuffer rend un pointeur DANS la fenêtre partagée, à
 *     VTX_OFF + G.vtx. EndPrimitiveBuffer n'a plus qu'à écrire dix mots.
 *
 *   — UN SEUL PRÉDICAT. geom_ok() décide du domaine, et il est appelé aux DEUX
 *     endroits : au dispatch (où l'on peut encore refuser) et à
 *     BeginPrimitiveBuffer (où l'on ne peut plus : rendre 0 ferait écrire
 *     GLEngine à l'adresse nulle). S'il est vrai au dispatch et faux à Begin,
 *     c'est que l'état a bougé sans passer par gldUpdateDispatch : on compte le
 *     cas (« brut:etat-tardif ») et on quitte le domaine pour de bon. Ce
 *     compteur DOIT rester à zéro ; c'est la garantie d'exactitude.
 *
 *   — TABLEAUX DE SOMMETS (l'autre canal). Si GL_VERTEX_ARRAY est actif,
 *     on pose cfg+0x78 : _gleDrawArraysOrElements_Exec quitte Begin/End et
 *     appelle RenderVertexArray (+0x70, VAR) ou AllocVertexBuffer /
 *     RenderVertexBuffer (+0x4c). Le descripteur cfg+0x11c RESTE : glBegin
 *     continue d'écrire les attributs bruts. ARRAY=2 retire le descripteur
 *     (canal GeForce3 strict) ; un glBegin dans cet état pose array_mix et
 *     le dispatch suivant republie. Le plugin lit GS_VAO et émet un DRAW_RAW
 *     indexé — les sommets uniques ne sont copiés qu'une fois.
 *
 * Tout ce qui peut échouer (téléversement de texture, place dans le flux, dans
 * la zone des sommets) est fait à Begin, AVANT que GLEngine écrive quoi que ce
 * soit — jamais à End.
 */

#define GS_LOW           0x360      /* gctx = GS − 0x360 */
#define GC_VTX_DESC      0x48d0     /* descripteur retenu par GLEngine */
#define GC_VTX_STRIDE    0x4880     /* u16 : pas d'un sommet, en octets */
#define GEOM_MAX_MERGE   16384      /* sommets d'une série fusionnée */
#define GEOM_MAX_SLOTS   8192       /* sommets offerts à un BeginPrimitiveBuffer */
#define GEOM_MIN_SLOTS   512        /* en dessous, on vide le flux avant Begin */

/* Tampon de secours : rendu à GLEngine quand on doit refuser une primitive.
 * BeginPrimitiveBuffer ne peut PAS rendre 0 (écriture à l'adresse nulle). */
static unsigned char geom_scratch[64 * 1024];

static unsigned long fbits(float f)
{
    union { float f; unsigned long u; } v;
    v.f = f;
    return v.u;
}

/* 01/11 (POMPPC_GL_PACKBITS) : le bornage ci-dessous fait sur les bits, sans
 * charger le flottant (sous l'émulateur, lfs, fcmpu et stfs coûtent bien plus
 * que lwz, cmplw et stw). Même résultat au bit près : les flottants positifs se
 * rangent comme leurs bits, donc |v| < 1e9 <=> (b & 0x7fffffff) < bits(1e9f) ;
 * -0.0 reste -0.0, NaN donne 0, le reste (infinis compris) ±1e9. */
#define F1E9_BITS 0x4e6e6b28UL
typedef unsigned long __attribute__((__may_alias__)) ulong_alias;

HOT unsigned long clamp_bits(unsigned long b)
{
    unsigned long a = b & 0x7fffffffUL;
    if (a < F1E9_BITS)
        return b;
    if (a > 0x7f800000UL)
        return 0;
    return (b & 0x80000000UL) | F1E9_BITS;
}

/* Recopie n flottants dans des mots de commande, en bornant ce que le cœur
 * refuse (NaN, infini, |v| > 1e9) : un seul mot fautif ferait rejeter toute la
 * soumission, donc on préfère une valeur nulle à un flux perdu. */
HOT void put_f(unsigned long *dst, const float *src, int n)
{
    int i;
    if (G.packbits) {
        const ulong_alias *b = (const ulong_alias *)src;
        for (i = 0; i < n; i++)
            dst[i] = clamp_bits(b[i]);
        return;
    }
    for (i = 0; i < n; i++) {
        float v = src[i];
        if (!(v > -1e9f && v < 1e9f))
            v = (v > 0.0f) ? 1e9f : (v < 0.0f) ? -1e9f : 0.0f;
        dst[i] = fbits(v);
    }
}

HOT unsigned char *gctx_of(PCtx *p)
{
    unsigned char *g = gls(p);
    return g ? g - GS_LOW : 0;
}

/* POMPPC_GL_GEOM : 0 coupé, 1 activé (défaut), 2 activé avec un format de
 * sommet fixe et large (pour mesurer le coût de la republication). */
HOT int geom_switch(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("POMPPC_GL_GEOM");
        v = (e && *e) ? atoi(e) : 1;
        if (v < 0)
            v = 0;
    }
    return v;
}

/* POMPPC_GL_ARRAY : 0 coupé (défaut), 1 mixte : cfg+0x78 sans retirer
 * cfg+0x11c, 2 forcé GeForce3 (descripteur nul). Le mixte n'est pas le
 * défaut : un DrawElements mal packé ressemble à de la géométrie cassée
 * (Colin McRae, comme le début d'UT2004). */
HOT int array_switch(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("POMPPC_GL_ARRAY");
        v = (e && *e) ? atoi(e) : 0;
        if (v < 0)
            v = 0;
    }
    return v;
}

/* Bit 16+a du masque 64 bits (haut en VA_EN_HI, bas en VA_EN_LO). */
HOT int va_enabled(const unsigned char *V, int a)
{
    if (!V || a < 0 || a > 31)
        return 0;
    if (a < 16)
        return (int)((GLD_U32(V, VA_EN_LO) >> (16 + a)) & 1);
    return (int)((GLD_U32(V, VA_EN_HI) >> (a - 16)) & 1);
}

/* Un tableau de positions est-il actif ? Critère pour poser cfg+0x78
 * (DrawArrays/DrawElements quittent Begin/End). ARRAY=2 force ce canal
 * et retire aussi le descripteur. */
static int geom_va_on(PCtx *p)
{
    unsigned char *g, *V;
    int sw = array_switch();
    if (!p)
        return 0;
    g = gls(p);
    V = g ? (unsigned char *)GLD_U32(g, GS_VAO) : 0;
    /* v16 : sous programme de sommets, DrawArrays/DrawElements passent par le
       canal tableaux (nous packons depuis le VAO, génériques compris) : le
       déroulage T&L de GLEngine lit ses pointeurs résolus périmés et rend
       les valeurs courantes (Colin McRae en course, docs/re/programmes-arb.md
       §3 bis). glBegin garde le descripteur (mode mixte). */
    if (G.prog && p->vp_on && V && (va_enabled(V, 0) || va_enabled(V, 16)))
        return 1;
    /* A4 (30/09) : POMPPC_GL_NATSHM ne touche PAS au routage. Essayé en VM
       (gltest varray) : cfg+0x78 posé en permanence, ou POMPPC_GL_ARRAY=1,
       laisse les tableaux CLIENTS du pipeline fixe au déroulage de GLEngine ;
       POMPPC_GL_ARRAY=2 (descripteur retiré) les perd sans aucun appel au
       pilote. Seuls les VBO et la plage VAR arrivent à RenderVertexArray
       (docs/protocole-v23-geometrie.md §3). */
    if (!sw)
        return 0;
    if (sw >= 2)
        return 1;
    return va_enabled(V, 0);
}

/* Le bloc source a-t-il bougé depuis le dernier envoi ? C'est le test chaud :
 * il tourne à chaque BeginPrimitiveBuffer, et Marble Blast en fait un millier
 * par image. On compare les octets de GLEngine, sans rien fabriquer. */
HOT int changed(PCtx *p, const void *src, void *cache, unsigned long n)
{
    if (p->g_sent && !memcmp(cache, src, n))
        return 0;
    memcpy(cache, src, n);
    return 1;
}

/* Émet une commande dont les arguments viennent d'être construits. */
static void send_cmd(PCtx *p, unsigned long op, unsigned long len,
                     const unsigned long *args)
{
    unsigned long *c = reserve(p, len);
    c[0] = QGPU_CMD_HDR(op, len);
    memcpy(c + 1, args, (len - 1) * sizeof(*args));
    G.n_geomcmds++;
}

/* ─────────── v16 : synchronisation des programmes ARB avec l'hôte ─────────── */

#define GC_PROG_CUR(t)   (0x5420 + 4 * (t))     /* objet courant de la cible t (0 vp, 1 fp) */
#define GC_GLSL_ACTIVE   0x5430                  /* objet shader (GLSL) actif, ou 0 */
#define GC_VP_ENABLE     0x4664                  /* u8 : glEnable(GL_VERTEX_PROGRAM_ARB)
                                                    (_gleGetEnabled 0x22310) */
#define GC_FP_ENABLE     0x466c                  /* u8 : glEnable(GL_FRAGMENT_PROGRAM_ARB)
                                                    (_gleGetEnabled 0x22328) */
#define GC_PROG_ON(gc, t) GLD_U8((gc), (t) ? GC_FP_ENABLE : GC_VP_ENABLE)
#define GC_PROG_ENV(t)   (0x4668 + 8 * (t))     /* ptr : program.env de la cible t */
#define PP_TEXT          0x14                    /* ppobj : texte ASCII (malloc) */
#define PP_LEN           0x18                    /*   longueur */
#define PP_LOCAL         0x4e0                   /*   ptr : program.local, 16 o chacun */
#define PP_PARAMS(t)     ((t) == 0 ? 256UL : 128UL)   /* env et local : 256 vp, 128 fp */

static unsigned long text_sum(const char *s, unsigned long n)
{
    unsigned long h = 5381, i;
    for (i = 0; i < n; i++)
        h = h * 33 + (unsigned char)s[i];
    return h;
}

/* 1 + le plus grand indice littéral de `what[` dans le texte (les plages
   a..b comptent pour b) ; ~0 si un indice n'est pas littéral (registre
   d'adresse : tout est possible) ; 0 si absent. */
static unsigned long text_max_index(const char *s, unsigned long n, const char *what)
{
    unsigned long wl = strlen(what), i, best = 0;
    for (i = 0; i + wl < n; i++) {
        unsigned long j, v = 0, last = 0;
        int any = 0;
        if (memcmp(s + i, what, wl) != 0)
            continue;
        /* ZonicLib écrit « program.env  [0..95] » : des blancs avant le
           crochet (vu en vrai, Colin McRae : env 0 sans ceci) */
        j = i + wl;
        while (j < n && (s[j] == ' ' || s[j] == '\t'))
            j++;
        if (j >= n || s[j] != '[')
            continue;                   /* program.environment, etc. */
        j++;
        while (j < n && (s[j] == ' ' || s[j] == '\t'))
            j++;
        if (j < n && !(s[j] >= '0' && s[j] <= '9'))
            return ~0UL;
        while (j < n) {
            if (s[j] >= '0' && s[j] <= '9') { v = v * 10 + (unsigned long)(s[j] - '0'); any = 1; }
            else if (s[j] == '.' || s[j] == ' ') { if (any) last = v; v = 0; any = 0; }
            else break;
            j++;
        }
        if (any)
            last = v;
        if (last + 1 > best)
            best = last + 1;
    }
    return best;
}

/* Programme de fragments : quelle cible chaque unité échantillonne-t-elle ?
   « texture[u], 2D » → masque TU_ENABLE de la cible. */
static void text_fp_units(PProg *r, const char *s, unsigned long n)
{
    unsigned long i;
    memset(r->fp_unit, 0, sizeof(r->fp_unit));
    r->fp_units_bad = 0;
    for (i = 0; i + 9 < n; i++) {
        unsigned long j, u = 0;
        unsigned char m = 0;
        if (memcmp(s + i, "texture", 7) != 0)
            continue;
        j = i + 7;
        while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;   /* « texture [1] » : ARB valide */
        if (j >= n || s[j] != '[')
            continue;
        j++;
        while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
        if (j >= n || !(s[j] >= '0' && s[j] <= '9')) { r->fp_units_bad = 1; continue; }
        while (j < n && s[j] >= '0' && s[j] <= '9') { u = u * 10 + (unsigned long)(s[j] - '0'); j++; }
        while (j < n && (s[j] == ']' || s[j] == ' ' || s[j] == ','))
            j++;
        if (j + 2 <= n && !memcmp(s + j, "2D", 2)) m = 8;
        else if (j + 2 <= n && !memcmp(s + j, "1D", 2)) m = 0x10;
        else if (j + 2 <= n && !memcmp(s + j, "3D", 2)) m = 2;
        else if (j + 4 <= n && !memcmp(s + j, "CUBE", 4)) m = 1;
        else if (j + 4 <= n && !memcmp(s + j, "RECT", 4)) m = 4;
        if (u >= (unsigned long)(G.arb16 ? IMG_UNITS : pomppc_backend_units()) || !m ||
            (r->fp_unit[u] && r->fp_unit[u] != m))
            r->fp_units_bad = 1;
        else
            r->fp_unit[u] = m;
    }
}

/* Ce que le TEXTE dit (indices lus, unités échantillonnées) : relu dès qu'il
   change — et dès le dispatch, parce que le format de sommet et les unités de
   texture en dépendent AVANT que le lot ne le compile (vu en vrai : la scène
   arbfp perdait sa texture, l'unité n'étant décidée qu'au lot). */
/* 24/09/2026 — quelles entrées vertex.* un programme de sommets lit-il ?
 * DOOM 3 laisse le tableau conventionnel de texcoord 0 ACTIF (menus) avec un
 * pointeur périmé pendant les passes d'interaction, où le programme ne lit
 * que vertex.attrib[8..11], vertex.position et vertex.color : le plugin
 * empaquetait ce tableau fantôme (lecture hors page → SIGSEGV) pour rien.
 * Sous programme, un attribut n'est porté que si le TEXTE le lit. Alias ARB :
 * attrib[0] = position, [2] = normale, [3] = couleur, [4] = secondaire,
 * [5] = brouillard, [8 + u] = texcoord u.
 *
 * I7 (relecture du 24/09) — ce que fait l'hôte (qgpu-gl.c, préparation des
 * tableaux) : GEN(0) seul est aliasé (donné par glVertexPointer) ; normale,
 * couleurs, brouillard et TEX(u) passent par les tableaux conventionnels,
 * GEN(1..15) par glVertexAttribPointerARB(k), sans lien entre les deux. Le
 * masque ne fait donc que NE PAS RETIRER l'autre moitié d'un alias quand son
 * tableau est actif (geom_format ne porte GEN(k) que si le tableau générique
 * est activé, et l'attribut conventionnel que si le sien l'est) :
 *   vertex.normal → NORMAL + GEN(2), vertex.color → COLOR + GEN(3),
 *   vertex.color.secondary → SEC + GEN(4), vertex.fogcoord → FOG + GEN(5),
 *   vertex.texcoord[u] → TEX(u) + GEN(8+u) (données en
 *   glVertexAttribPointerARB(8+u) : le générique reste porté) ;
 *   vertex.attrib[2..5] → générique + conventionnel ;
 *   vertex.attrib[8+u] → GEN(8+u) SEUL : le tableau conventionnel de texcoord
 *   u est justement celui que DOOM 3 laisse périmé.
 * Pas aliasé : un programme hôte qui lit vertex.attrib[3] alors que seul le
 * tableau de couleurs est actif reçoit la valeur courante du générique 3 (il
 * faudrait empaqueter le tableau conventionnel dans GEN(3) ; non fait). Blancs
 * tolérés entre le nom et `[`, et après `[` ; un indice non littéral fait tout
 * garder. */
#define VPN_NORMAL   0x1UL
#define VPN_COLOR    0x2UL
#define VPN_SEC      0x4UL
#define VPN_FOG      0x8UL
#define VPN_TEX(u)   (0x10UL << (u))            /* unités 0..7 : bits 4..11 */
#define VPN_GEN(k)   (0x1000UL << (k))          /* génériques 0..15 : bits 12..27 */
#define VPN_VALID    0x80000000UL
static unsigned long text_vp_inputs(const char *s, unsigned long n, unsigned long *attr)
{
    unsigned long i, need = VPN_VALID;
    *attr = 0;
    for (i = 0; i + 7 < n; i++) {
        unsigned long j, v = 0;
        int any = 0;
        if (memcmp(s + i, "vertex.", 7) != 0)
            continue;
        /* I7 : « tmpvertex.x » (suffixe d'un identificateur) n'est pas une entrée */
        if (i > 0 && ((s[i - 1] >= 'a' && s[i - 1] <= 'z') || (s[i - 1] >= 'A' && s[i - 1] <= 'Z') ||
                      (s[i - 1] >= '0' && s[i - 1] <= '9') || s[i - 1] == '_'))
            continue;
        j = i + 7;
        if (j + 8 <= n && !memcmp(s + j, "position", 8)) continue;
        if (j + 6 <= n && !memcmp(s + j, "normal", 6)) {
            need |= VPN_NORMAL | VPN_GEN(2);    /* I7 : alias gardé */
            continue;
        }
        if (j + 5 <= n && !memcmp(s + j, "color", 5)) {
            /* vertex.color.secondary : la couleur secondaire */
            if (j + 15 <= n && !memcmp(s + j + 5, ".secondary", 10)) need |= VPN_SEC | VPN_GEN(4);
            else need |= VPN_COLOR | VPN_GEN(3);
            continue;
        }
        if (j + 8 <= n && !memcmp(s + j, "fogcoord", 8)) {
            need |= VPN_FOG | VPN_GEN(5);
            continue;
        }
        if (j + 8 <= n && !memcmp(s + j, "texcoord", 8)) {
            j += 8;
            while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
            if (j < n && s[j] == '[') {
                j++;
                while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
                while (j < n && s[j] >= '0' && s[j] <= '9') { v = v * 10 + (unsigned long)(s[j] - '0'); any = 1; j++; }
                if (!any) return need | 0x0FFFFFFF;     /* indice non littéral : tout */
            }
            /* I7 : données en glVertexAttribPointerARB(8+u) — ne pas masquer le générique */
            if (v < QGPU_MAX_UNITS) need |= VPN_TEX(v) | VPN_GEN(8 + v);
            continue;
        }
        if (j + 6 <= n && !memcmp(s + j, "attrib", 6)) {
            j += 6;
            /* I7 (relecture du 24/09) : « attrib [8] » est du ARB valide */
            while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
            if (j >= n || s[j] != '[')
                return need | 0x0FFFFFFF;       /* forme inconnue : tout */
            j++;
            while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
            while (j < n && s[j] >= '0' && s[j] <= '9') { v = v * 10 + (unsigned long)(s[j] - '0'); any = 1; j++; }
            if (!any) return need | 0x0FFFFFFF;
            if (v == 2) need |= VPN_NORMAL;
            else if (v == 3) need |= VPN_COLOR;
            else if (v == 4) need |= VPN_SEC;
            else if (v == 5) need |= VPN_FOG;
            /* attrib[8+u] : le générique porte la donnée, pas le tableau
               conventionnel de texcoord u (c'est lui qui est périmé) */
            if (v < QGPU_VF_GEN_MAX) {
                need |= VPN_GEN(v);
                *attr |= 1UL << v;
            }
            continue;
        }
    }
    return need;
}

static void prog_parse(PProg *r)
{
    const char *text;
    unsigned long len;
    int t;
    if (!r->obj)
        return;
    if (r->target != QGPU_PT_VERTEX && r->target != QGPU_PT_FRAGMENT) {
        r->target = U16(r->obj, 0x4c8);      /* posée au premier glProgramStringARB */
        if (r->target != QGPU_PT_VERTEX && r->target != QGPU_PT_FRAGMENT)
            return;
    }
    text = (const char *)GLD_U32(r->obj, PP_TEXT);
    len = GLD_U32(r->obj, PP_LEN);
    if (!text || !len || len > QGPU_MAX_PROG_LEN)
        return;
    if (text == r->parsed_text && len == r->parsed_len && !r->text_dirty)
        return;
    t = (r->target == QGPU_PT_FRAGMENT) ? 1 : 0;
    r->env_n = text_max_index(text, len, "program.env");
    r->local_n = text_max_index(text, len, "program.local");
    if (r->env_n > PP_PARAMS(t)) r->env_n = PP_PARAMS(t);
    if (r->local_n > PP_PARAMS(t)) r->local_n = PP_PARAMS(t);
    if (t) {
        unsigned long i;
        text_fp_units(r, text, len);
        r->fp_coord_n = text_max_index(text, len, "fragment.texcoord");
        /* Forme sans indice = texcoord[0]. Sur-estimer un commentaire ne
           supprime aucune coordonnée ; un indice non littéral garde les 8. */
        if (!r->fp_coord_n)
            for (i = 0; i + 17 <= len; i++)
                if (!memcmp(text + i, "fragment.texcoord", 17)) {
                    r->fp_coord_n = 1;
                    break;
                }
        if (r->fp_coord_n > QGPU_MAX_UNITS)
            r->fp_coord_n = QGPU_MAX_UNITS;
    } else
        r->vp_need = text_vp_inputs(text, len, &r->vp_attr);
    r->parsed_text = text;
    r->parsed_len = len;
}

/* Ce que GLEngine dit des programmes : actifs ? lesquels ? Aucune commande. */
static int glsl_state(PCtx *p, unsigned char *gc);    /* v21 */

static void prog_state(PCtx *p)
{
    unsigned char *gc = gctx_of(p);
    int t;
    p->vp_on = p->fp_on = 0;
    p->vp_rec = p->fp_rec = 0;
    p->glsl_on = 0;
    p->img_n = GL_MAX_TEXUNITS;
    if (!gc || !G.prog)
        return;
    /* v21 : un objet programme GLSL courant décide seul des étages */
    if (glsl_state(p, gc)) {
        if (G.glsl && p->fp_on)
            p->img_n = IMG_UNITS;
        return;
    }
    for (t = 0; t < 2; t++) {
        unsigned char *obj = (unsigned char *)GLD_U32(gc, GC_PROG_CUR(t));
        PProg *r;
        if (!GC_PROG_ON(gc, t) || !obj)
            continue;
        r = pprog_find_p(p, t, obj);
        if (r)
            prog_parse(r);
        if (t) { p->fp_on = 1; p->fp_rec = r; } else { p->vp_on = 1; p->vp_rec = r; }
    }
    if (G.arb16 && p->fp_on)
        p->img_n = IMG_UNITS;
}

/* Le domaine, côté programmes (après prog_state). */
static int prog_domain_ok(PCtx *p)
{
    unsigned char *gc = gctx_of(p);
    int t;
    if (!gc)
        return 1;
    if (GLD_U32(gc, GC_GLSL_ACTIVE)) {
        /* v21 : sans l'hôte GLSL, le rendu d'Apple (qui ne sait que les
           sommets) ; avec, refusé par l'hôte ou table pleine seulement */
        if (!G.glsl)
            return no(NO_G_PROGRAM, 0x5430, GLD_U32(gc, GC_GLSL_ACTIVE));
        if (!p->glsl_on)
            return 1;                   /* aucun étage actif : pipeline fixe */
        if (!p->glsl_rec)
            return no(NO_G_PROGRAM, 0x5430, 2);
        if (p->glsl_rec->refused && p->glsl_rec->sent)
            return no(NO_G_PROG_HOST, (unsigned long)p->glsl_rec->id, 2);
        if (p->fp_on && p->fp_rec && p->fp_rec->fp_units_bad)
            return no(NO_G_PROG_UNITS, (unsigned long)p->glsl_rec->id, 2);
        return 1;
    }
    for (t = 0; t < 2; t++) {
        int on = t ? p->fp_on : p->vp_on;
        PProg *r = t ? p->fp_rec : p->vp_rec;
        if (!G.prog) {
            /* sans la v16, un programme actif est lisible par gctx+0x4e1c
               (testé avant) ; on ne sait rien de plus ici */
            continue;
        }
        if (!GC_PROG_ON(gc, t))
            continue;
        if (!on || !r)
            return no(NO_G_PROGRAM, GLD_U32(gc, GC_PROG_CUR(t)), (unsigned long)t);
        if (r->refused)
            return no(NO_G_PROG_HOST, (unsigned long)r->id, (unsigned long)t);
        if (t && r->text_sent && r->fp_units_bad)
            return no(NO_G_PROG_UNITS, (unsigned long)r->id, 0);
    }
    return 1;
}

/* Soumission SONDE, synchrone, sans broken_all : le statut est la réponse. */
static long submit_probe(void)
{
    unsigned long pc = 0;
    long st;
    dump_submit();
    {
        double ts = now_s();
        st = qgpu_submit(&G.q, G.hb, G.ncmd * 4, &pc);
        sync_count(SYNC_PROBE, now_s() - ts);
    }
    G.sub_seq++;
    G.n_submits++;
    /* 3e passe : notre refus attendu fait avancer ERRORS (global) — compté,
       pour qu'il ne passe pas pour une faute au doorbell asynchrone suivant ;
       et l'opcode refusé, pour que l'appelant sache quoi rendre. */
    G.probe_op = (st != QGPU_ST_OK && pc < CMD_WORDS) ? QGPU_CMD_OP(G.cmd[pc]) : 0;
    if (st > 0 && G.err_valid) {        /* 07/10 : st < 0 = rien n'est parti */
        G.errors++;
        G.cerr++;
    }
    /* 4e passe : ligne de base de QGPU_REG_NOMEM relue — sinon le nomem_seen
       suivant comptait ce refus-ci comme un second refus de SON lot et
       invalidait tous ses miroirs pour rien. */
    if (st == QGPU_ST_NO_MEM)
        nomem_poll();
    G.h[G.cur].busy = 0;
    G.h[G.cur].npost = 0;
    G.ncmd = 0;
    G.arena = 0;
    G.bound = 0;
    if (st != QGPU_ST_OK)
        gl_note("PROG sonde : statut %ld commande %lu\n", st, pc);
    return st;
}

/* Le texte du programme est-il sur l'hôte, compilé ? Sinon on l'y envoie —
   dans une soumission synchrone à part, pour connaître le verdict du
   compilateur de l'hôte : un texte refusé sort du domaine (Apple l'émule),
   sans rien casser d'autre. */
static int prog_ensure(PCtx *p, PProg *r)
{
    const char *text;
    unsigned long len, off, sum, *c;
    int t, created, prog_retry = 0;
    long st;

    if (!r->obj)
        return 0;
    /* La cible n'est posée dans l'objet (+0x4c8) qu'au premier
       glProgramStringARB : à la création, GLEngine la laisse à 0. */
    if (r->target != QGPU_PT_VERTEX && r->target != QGPU_PT_FRAGMENT) {
        r->target = U16(r->obj, 0x4c8);
        if (r->target != QGPU_PT_VERTEX && r->target != QGPU_PT_FRAGMENT)
            return 0;
    }
    text = (const char *)GLD_U32(r->obj, PP_TEXT);
    len = GLD_U32(r->obj, PP_LEN);
    t = (r->target == QGPU_PT_FRAGMENT) ? 1 : 0;
    if (!text || !len || len > QGPU_MAX_PROG_LEN)
        return 0;
    if (r->id >= 0 && !r->text_dirty && text == r->text_sent && len == r->len_sent)
        return !r->refused;
    sum = text_sum(text, len);
    if (r->id >= 0 && text == r->text_sent && len == r->len_sent && sum == r->sum_sent) {
        r->text_dirty = 0;
        return !r->refused;
    }
    /* 3e passe : pression mémoire de l'hôte — pas de nouveau texte avant
       l'échéance (le programme reste au rendu d'Apple d'ici là, sans être
       déclaré refusé). */
    if (!G.texpage && G.nomem_until > G.n_frames)
        return 0;
retry_prog:
    flush();                            /* tout ce qui précède part d'abord */
    created = 0;
    if (r->id < 0) {
        int i;
        for (i = 0; i < QGPU_MAX_PROG && p->prog_used[i]; i++)
            ;
        if (i == QGPU_MAX_PROG)
            return 0;
        p->prog_used[i] = 1;
        r->id = i;
        created = 1;
        c = reserve(p, QGPU_LEN_PROG_CREATE);
        c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_CREATE, QGPU_LEN_PROG_CREATE);
        c[1] = (unsigned long)i;
        c[2] = r->target;
    }
    if (!arena_alloc(len, &off))
        return 0;
    memcpy(G.q.win + off, text, len);
    c = reserve(p, QGPU_LEN_PROG_STRING);
    c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_STRING, QGPU_LEN_PROG_STRING);
    c[1] = (unsigned long)r->id;
    c[2] = len;
    c[3] = G.q.base + off;
    prog_parse(r);                      /* déjà fait au dispatch, sauf texte tout neuf */
    st = submit_probe();
    if (st == QGPU_ST_NO_MEM) {
        /* 3e passe : refus de MÉMOIRE, pas du compilateur — temporaire. Un
           PROG_CREATE refusé n'a rien créé : l'identifiant est rendu ; un
           PROG_STRING refusé laisse l'objet (vide) à son identifiant, que le
           prochain essai réutilise. Rien n'est « refusé » pour de bon. */
        if (created && G.probe_op == QGPU_OP_PROG_CREATE) {
            p->prog_used[r->id] = 0;
            r->id = -1;
        }
        r->text_sent = 0;
        r->len_sent = r->sum_sent = 0;
        r->refused = 0;
        /* R5 (14/10) : sous pagination, des textures cèdent la place et le
           texte repart une fois — un programme ARB rendu à Apple, c'est le
           T&L logiciel de GLEngine et son exit() sur les interactions. Le
           cœur compte le texte et ses tables : 1 Mio au moins. */
        if (G.texpage && !prog_retry) {
            prog_retry = 1;
            G.n_page_retry++;
            tex_budget_learn(tex_resident_bytes() / 16 * 15, "programme refusé");
            if (tex_make_room(p, NULL, 0, len * 8 > (1UL << 20) ? len * 8 : 1UL << 20))
                goto retry_prog;
        }
        G.nomem_until = G.n_frames + NOMEM_BACKOFF;
        gl_note("PROG cible %04lx : %lu octets refusés par le plafond mémoire hôte, "
                "nouvel essai à l'image %lu\n", r->target, len, G.nomem_until);
        return 0;
    }
    r->text_sent = text;
    r->len_sent = len;
    r->sum_sent = sum;
    r->text_dirty = 0;
    r->local_dirty = 1;                 /* objet hôte neuf : les locaux repartent */
    r->refused = st != QGPU_ST_OK;
    gl_note("PROG %ld cible %04lx : %lu octets, env %lu local %lu%s%s\n", r->id, r->target,
            len, r->env_n, r->local_n, r->refused ? " REFUSÉ par l'hôte" : " compilé",
            (t && r->fp_units_bad) ? " (unités hors bornes)" : "");
    return !r->refused;
}

/* [C] GLEngine 10.4.6, glGetProgramivARB_Exec 0x216f4 : le pname GL est
 * transmis tel quel, la sortie est un u32 ; le retour du pilote est ignoré.
 * [C] GeForce3GLDriver 10.4, 0x6cfec..0x6d01c : compiler à la requête,
 * rendre zéro si la compilation échoue. Aucun compte positif inventé.
 * UNDER_NATIVE_LIMITS est calculé par GLEngine avec ces comptes et cfg.
 * Sous G.mu ; aucune activation de programme ni surface n'est nécessaire. */
static int prog_native_info(PProg *r, unsigned long pname, unsigned long *out)
{
    PCtx *p;
    unsigned long target, off, *c;
    long st;
    if (!G.prog || !(G.q.caps & QGPU_CAP_PROG_GETINFO) || r->orphan || !r->obj)
        return 0;
    target = U16(r->obj, 0x4c8);
    if (target != QGPU_PT_VERTEX && target != QGPU_PT_FRAGMENT)
        return 0;
    switch (pname) {
    case 0x88a2:                       /* NATIVE_INSTRUCTIONS */
    case 0x88a6:                       /* NATIVE_TEMPORARIES */
    case 0x88aa:                       /* NATIVE_PARAMETERS */
    case 0x88ae:                       /* NATIVE_ATTRIBS */
        break;
    case 0x88b2:                       /* NATIVE_ADDRESS_REGISTERS */
        if (target != QGPU_PT_VERTEX) return 0;
        break;
    case 0x8808:                       /* NATIVE_ALU_INSTRUCTIONS */
    case 0x8809:                       /* NATIVE_TEX_INSTRUCTIONS */
    case 0x880a:                       /* NATIVE_TEX_INDIRECTIONS */
        if (target != QGPU_PT_FRAGMENT) return 0;
        break;
    default:
        return 0;
    }
    *out = 0;
    /* L'id appartient au contexte créateur, y compris si GLEngine interroge
       une poignée partagée depuis un autre contexte. */
    p = find_ctx(r->ctx);
    if (!p || G.state <= 0 || p->broken || p->qctx < 0 || !prog_ensure(p, r))
        return 1;
    flush();                           /* isoler le statut de la requête */
    if (!arena_alloc(4, &off))
        return 1;
    c = reserve(p, QGPU_LEN_PROG_GETINFO);
    c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_GETINFO, QGPU_LEN_PROG_GETINFO);
    c[1] = (unsigned long)r->id;
    c[2] = pname;
    c[3] = G.q.base + off;
    st = submit_probe();                /* attend l'hôte avant de lire BAR0 */
    if (st == QGPU_ST_OK)
        *out = *(const unsigned long *)(G.q.win + off);
    gl_note("PROG info %ld cible %04lx pname %04lx : %lu statut %ld\n",
            r->id, target, pname, *out, st);
    return 1;
}

/* n × 4 flottants d'une table de GLEngine → arène, assainis (put_f) ; 0 si
   l'arène est pleine pour de bon. */
static int prog_params_arena(const unsigned char *src, unsigned long first, unsigned long n,
                             unsigned long *off)
{
    unsigned long i, *dst;
    if (!arena_alloc(n * 16, off))
        return 0;
    dst = (unsigned long *)(G.q.win + *off);
    for (i = 0; i < n; i++)
        put_f(dst + i * 4, (const float *)(src + (first + i) * 16), 4);
    return 1;
}

/* program.env de la cible t : ce qui a changé depuis le miroir, par plages
   (trous de 4 entrées au plus fusionnés). */
static void prog_send_env(PCtx *p, unsigned char *gc, int t, PProg *r)
{
    const unsigned char *tab = (const unsigned char *)GLD_U32(gc, GC_PROG_ENV(t));
    unsigned long n = r->env_n, i = 0;
    if (!tab || !n)
        return;
    if (n > PP_PARAMS(t))
        n = PP_PARAMS(t);
    while (i < n) {
        unsigned long j, off, *c, gap;
        if (i < p->c_env_n[t] && !memcmp(tab + i * 16, p->c_env[t][i], 16)) {
            i++;
            continue;
        }
        /* plage [i, j) : on l'étend tant qu'un changement suit à moins de 5.
           `gap` = dernier indice CHANGÉ : la plage finit juste après lui —
           l'ancien « j -= gap » retombait sur i quand cinq entrées égales
           suivaient, et la boucle ne progressait plus (Colin McRae figé au
           chargement, 23/09/2026, pile CrashReporter dans prog_sync). */
        gap = i;
        j = i + 1;
        while (j < n && j - gap <= 4) {
            if (!(j < p->c_env_n[t] && !memcmp(tab + j * 16, p->c_env[t][j], 16)))
                gap = j;
            j++;
        }
        j = gap + 1;
        if (!prog_params_arena(tab, i, j - i, &off))
            return;
        memcpy(p->c_env[t][i], tab + i * 16, (j - i) * 16);
        c = reserve(p, QGPU_LEN_PROG_PARAMS);
        c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_ENV, QGPU_LEN_PROG_PARAMS);
        c[1] = t ? QGPU_PT_FRAGMENT : QGPU_PT_VERTEX;
        c[2] = i;
        c[3] = j - i;
        c[4] = G.q.base + off;
        i = j;
    }
    if (n > p->c_env_n[t])
        p->c_env_n[t] = n;
}

static void prog_send_local(PCtx *p, PProg *r)
{
    const unsigned char *tab = (const unsigned char *)GLD_U32(r->obj, PP_LOCAL);
    unsigned long n = r->local_n, off, *c;
    r->local_dirty = 0;
    if (!tab || !n)
        return;
    if (!prog_params_arena(tab, 0, n, &off))
        return;
    c = reserve(p, QGPU_LEN_PROG_PARAMS);
    c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_LOCAL, QGPU_LEN_PROG_PARAMS);
    c[1] = (unsigned long)r->id;
    c[2] = 0;
    c[3] = n;
    c[4] = G.q.base + off;
}


/* ─────────── v21 : programmes GLSL (docs/re/glsl-glengine.md) ───────────
 *
 * GLEngine compile et lie LUI-MÊME (compilateur 3Dlabs de
 * libGLProgrammability : ShCompile, ShLink) ; c'est lui qui répond à
 * l'application (COMPILE_STATUS, LINK_STATUS, glGetUniformLocation…). Le
 * pilote ne reçoit que deux « pipeline programs » par objet programme (un par
 * étage, créés à glCreateProgramObjectARB, descripteur PS+0x504) et des
 * gldModifyPipelineProgram(masque 2 / 6) à chaque glUniform. Le plugin relit
 * donc dans l'objet programme de GLEngine, au dessin :
 *   - les TEXTES des shaders attachés (objet shader +0x2c, longueur +0x28) ;
 *   - les uniforms actifs et leurs emplacements, les attributs et leurs
 *     emplacements, par l'API de libGLProgrammability elle-même
 *     (ShGetActiveUniform, ShGetUniformLocation, ShGetActiveAttrib,
 *     ShGetAttribLocation sur la poignée de l'éditeur de liens, P+0x40) —
 *     exactement ce que rendent glGetActiveUniformARB & co ;
 *   - les VALEURS des uniforms : la table de GLEngine (P+0x4c), 16 octets par
 *     emplacement, l'emplacement étant celui que glGetUniformLocationARB a
 *     rendu à l'application (glUniform*_Exec y écrit directement) ;
 *   - les unités d'image échantillonnées : 4 bits par unité dans l'étage
 *     fragments (PS+0x50c, 64 bits ; _evaluateImageUnits), index de cible
 *     0 cube, 1 3D, 2 rectangle, 3 2D, 4 1D (le bit 1 << index est celui de
 *     TU_ENABLE), 0xF = unité libre ;
 *   - l'activité : gctx+0x5430 (objet courant), +0x5434 / +0x5438 (étages
 *     sommets / fragments actifs, posés par _updateShaderState).
 * L'hôte recompile le même texte (protocole v21, GLSL_*). */
#define GC_GLSL_VS_ON    0x5434         /* u32 : étage sommets GLSL actif */
#define GC_GLSL_FS_ON    0x5438         /* u32 : étage fragments GLSL actif */
#define GO_TYPE          0x10           /* u32 : 0x8B40 programme, 0x8B48 shader */
#define GO_PS_V          0x20           /* programme : étage sommets (bloc de 0x520 o) */
#define GO_PS_F          0x24           /*   étage fragments */
#define GO_NUNIF         0x28           /*   uniforms actifs (ShGetNumActiveUniforms) */
#define GO_NSLOTS        0x30           /*   emplacements de la table (ShGetActiveUserUniformsSize) */
#define GO_NATTR         0x34           /*   attributs actifs */
#define GO_LINKED        0x3c           /*   u8 : ShLink a réussi */
#define GO_LINKER        0x40           /*   poignée ShConstructLinker */
#define GO_ATTACHED      0x44           /*   tableau des objets shader attachés */
#define GO_NATTACHED     0x48
#define GO_STORE         0x4c           /*   table des valeurs, 16 o par emplacement */
#define SO_STAGE         0x20           /* shader : 0x8B30 fragments / 0x8B31 sommets */
#define SO_COMPILED      0x25           /*   u8 */
#define SO_LEN           0x28
#define SO_SRC           0x2c
#define SO_COMPILER      0x30
#define PS_STREAM        0x508          /* étage : flux compilé (réalloué à chaque liaison) */
#define PS_UNITS_HI      0x50c          /*   unités d'image 8..15 (4 bits chacune) */
#define PS_UNITS_LO      0x510          /*   unités 0..7 */
#define PS_OBJ           0x3c           /* étage − PProg.obj (descripteur = étage + 0x504) */

typedef int (*sh_active_fn)(void *, int, int, int *, int *, unsigned int *, char *);
typedef int (*sh_loc_fn)(void *, const char *);
static struct {
    int           tried, ok;
    sh_active_fn  active_unif, active_attr;
    sh_loc_fn     unif_loc, attr_loc;
} SH;

/* L'API de libGLProgrammability, déjà chargée par GLEngine. */
static int sh_resolve(void)
{
    void *h;
    if (SH.tried)
        return SH.ok;
    SH.tried = 1;
    h = dlopen("/System/Library/Frameworks/OpenGL.framework/Versions/A/Libraries/"
               "libGLProgrammability.dylib", RTLD_LAZY);
    SH.active_unif = (sh_active_fn)(h ? dlsym(h, "ShGetActiveUniform") : 0);
    SH.active_attr = (sh_active_fn)(h ? dlsym(h, "ShGetActiveAttrib") : 0);
    SH.unif_loc = (sh_loc_fn)(h ? dlsym(h, "ShGetUniformLocation") : 0);
    SH.attr_loc = (sh_loc_fn)(h ? dlsym(h, "ShGetAttribLocation") : 0);
    if (!SH.active_unif)
        SH.active_unif = (sh_active_fn)dlsym(RTLD_DEFAULT, "ShGetActiveUniform");
    if (!SH.active_attr)
        SH.active_attr = (sh_active_fn)dlsym(RTLD_DEFAULT, "ShGetActiveAttrib");
    if (!SH.unif_loc)
        SH.unif_loc = (sh_loc_fn)dlsym(RTLD_DEFAULT, "ShGetUniformLocation");
    if (!SH.attr_loc)
        SH.attr_loc = (sh_loc_fn)dlsym(RTLD_DEFAULT, "ShGetAttribLocation");
    SH.ok = SH.active_unif && SH.active_attr && SH.unif_loc && SH.attr_loc;
    gl_note("GLSL : API de libGLProgrammability %s\n", SH.ok ? "résolue" : "INTROUVABLE");
    return SH.ok;
}


static unsigned long glsl_sig(const unsigned char *P)
{
    unsigned long h = 5381, n, i;
    const unsigned char *psv = (const unsigned char *)GLD_U32(P, GO_PS_V);
    const unsigned char *psf = (const unsigned char *)GLD_U32(P, GO_PS_F);
    const unsigned char *att = (const unsigned char *)GLD_U32(P, GO_ATTACHED);
#define GS_MIX(v) (h = h * 33 + (unsigned long)(v))
    GS_MIX(psv); GS_MIX(psf);
    GS_MIX(GLD_U32(P, GO_STORE)); GS_MIX(GLD_U32(P, GO_NSLOTS));
    GS_MIX(GLD_U32(P, GO_NUNIF)); GS_MIX(GLD_U32(P, GO_NATTR));
    GS_MIX(GLD_U8(P, GO_LINKED));
    if (psv) GS_MIX(GLD_U32(psv, PS_STREAM));
    if (psf) GS_MIX(GLD_U32(psf, PS_STREAM));
    n = GLD_U32(P, GO_NATTACHED);
    GS_MIX(n);
    for (i = 0; att && i < n && i < 16; i++) {
        const unsigned char *S = (const unsigned char *)GLD_U32(att, i * 4);
        GS_MIX(S);
        if (S) {
            GS_MIX(GLD_U32(S, SO_SRC));
            GS_MIX(GLD_U32(S, SO_LEN));
            GS_MIX(GLD_U32(S, SO_COMPILER));
        }
    }
#undef GS_MIX
    return h;
}

/* Entrées de sommet que lit un texte de shader de sommets (VPN_*). */
static unsigned long glsl_vs_inputs(const char *s, unsigned long n)
{
    unsigned long i, need = 0;
    for (i = 0; i + 3 < n; i++) {
        unsigned long j;
        if (s[i] != 'g' || s[i + 1] != 'l' || s[i + 2] != '_')
            continue;
        if (i > 0 && ((s[i - 1] >= 'a' && s[i - 1] <= 'z') || (s[i - 1] >= 'A' && s[i - 1] <= 'Z') ||
                      (s[i - 1] >= '0' && s[i - 1] <= '9') || s[i - 1] == '_'))
            continue;
        j = i + 3;
        if (n - j >= 6 && !memcmp(s + j, "Normal", 6)) need |= VPN_NORMAL;
        else if (n - j >= 14 && !memcmp(s + j, "SecondaryColor", 14)) need |= VPN_SEC;
        else if (n - j >= 5 && !memcmp(s + j, "Color", 5)) need |= VPN_COLOR;
        else if (n - j >= 8 && !memcmp(s + j, "FogCoord", 8)) need |= VPN_FOG;
        else if (n - j >= 13 && !memcmp(s + j, "MultiTexCoord", 13) && j + 13 < n &&
                 s[j + 13] >= '0' && s[j + 13] <= '7')
            need |= VPN_TEX(s[j + 13] - '0');
    }
    return need;
}

/* Octets qu'un texte GLSL peut porter sur le fil (qgpu : ASCII imprimable,
   blancs) ; le reste — commentaires en Latin-1 par exemple — devient une
   espace. */
static void glsl_copy_text(unsigned char *dst, const unsigned char *src, unsigned long n)
{
    unsigned long i;
    for (i = 0; i < n; i++) {
        unsigned char ch = src[i];
        dst[i] = ((ch >= 0x20 && ch <= 0x7e) || ch == '\t' || ch == '\n' || ch == '\r' ||
                  ch == '\f' || ch == '\v') ? ch : ' ';
    }
}

static unsigned long glsl_text_len(const char *s)
{
    unsigned long n = 0;
    while (n < QGPU_MAX_GLSL_LEN && s[n])
        n++;
    return n;
}

static GProg *gprog_find(PCtx *p, const unsigned char *P)
{
    int i, free_i = -1;
    for (i = 0; i < GPROG_MAX; i++) {
        if (gprog[i].ctx == p->ctx && gprog[i].obj == P)
            return &gprog[i];
        if (!gprog[i].ctx && free_i < 0)
            free_i = i;
    }
    if (free_i < 0)
        return 0;
    memset(&gprog[free_i], 0, sizeof(gprog[free_i]));
    gprog[free_i].ctx = p->ctx;
    gprog[free_i].obj = (unsigned char *)P;
    gprog[free_i].id = -1;
    gprog[free_i].vrec.id = gprog[free_i].frec.id = -1;
    gprog[free_i].vrec.target = QGPU_PT_VERTEX;
    gprog[free_i].frec.target = QGPU_PT_FRAGMENT;
    return &gprog[free_i];
}

/* L'objet hôte meurt (programme détruit, étage détruit) ; sous G.mu. */
static void gprog_release(GProg *g)
{
    PCtx *p = find_ctx(g->ctx);
    if (p) {
        if (p->glsl_rec == g) p->glsl_rec = 0;
        if (p->glsl_cur == g) p->glsl_cur = 0;
        if (p->vp_rec == &g->vrec) p->vp_rec = 0;
        if (p->fp_rec == &g->frec) p->fp_rec = 0;
        if (g->id >= 0 && g->id < QGPU_MAX_PROG) {
            p->prog_used[g->id] = 0;
            if (G.state > 0 && p->qctx >= 0 && !p->broken) {
                unsigned long *c = reserve(p, QGPU_LEN_PROG);
                c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_DESTROY, QGPU_LEN_PROG);
                c[1] = (unsigned long)g->id;
            }
        }
    }
    free(g->mirror);
    free(g->kind);
    memset(g, 0, sizeof(*g));
}

/* Un étage de pipeline program disparaît : le programme GLSL dont il était un
   étage aussi (GLEngine ne détruit les étages qu'avec leur programme). */
static void gprog_stage_gone(PProg *r)
{
    int i;
    for (i = 0; i < GPROG_MAX; i++)
        if (gprog[i].ctx && (gprog[i].rec_v == r || gprog[i].rec_f == r))
            gprog_release(&gprog[i]);
}

/* Cibles échantillonnées par unité d'image (étage fragments). */
static void glsl_units(GProg *g, const unsigned char *psf)
{
    unsigned long hi = psf ? GLD_U32(psf, PS_UNITS_HI) : 0xFFFFFFFFUL;
    unsigned long lo = psf ? GLD_U32(psf, PS_UNITS_LO) : 0xFFFFFFFFUL;
    int u;
    if (g->units_lo == lo && g->units_hi == hi && g->units_valid)
        return;
    g->units_lo = lo;
    g->units_hi = hi;
    g->units_valid = 1;
    g->frec.fp_units_bad = 0;
    for (u = 0; u < IMG_UNITS; u++) {
        unsigned long k = u < 8 ? (lo >> (4 * u)) & 0xf : (hi >> (4 * (u - 8))) & 0xf;
        g->frec.fp_unit[u] = k <= 4 ? (unsigned char)(1u << k) : 0;
        if (k <= 4 && u >= G.img_units)
            g->frec.fp_units_bad = 1;
    }
}

/* Entrées de sommet du programme (VPN_*) : attributs intégrés que lisent ses
   textes de sommets, et génériques de ses attributs nommés. Refait quand
   l'empreinte change — dès le DISPATCH, parce que le format de sommet en
   dépend avant que le lot ne définisse le programme sur l'hôte. */
static unsigned long glsl_need(const unsigned char *P)
{
    void *linker = (void *)GLD_U32(P, GO_LINKER);
    const unsigned char *att = (const unsigned char *)GLD_U32(P, GO_ATTACHED);
    unsigned long natt = GLD_U32(P, GO_NATTACHED), need = VPN_VALID, i;
    char name[QGPU_MAX_GLSL_NAME + 8];
    for (i = 0; att && i < natt && i < QGPU_MAX_GLSL_SRC; i++) {
        const unsigned char *S = (const unsigned char *)GLD_U32(att, i * 4);
        const char *src = S ? (const char *)GLD_U32(S, SO_SRC) : 0;
        if (src && GLD_U32(S, SO_STAGE) == QGPU_GLSL_VERTEX)
            need |= glsl_vs_inputs(src, glsl_text_len(src));
    }
    if (!linker || !sh_resolve())
        return need | 0x0FFFFFFF;       /* inconnu : tout garder */
    for (i = 0; i < GLD_U32(P, GO_NATTR) && i < 64; i++) {
        int len = 0, size = 0, loc, k, nloc;
        unsigned int type = 0;
        memset(name, 0, sizeof(name));
        if (!SH.active_attr(linker, (int)i, QGPU_MAX_GLSL_NAME, &len, &size, &type, name) ||
            len <= 0 || !strncmp(name, "gl_", 3))
            continue;
        loc = SH.attr_loc(linker, name);
        if (loc < 0 || loc >= QGPU_MAX_GLSL_ATTRIBS)
            continue;
        nloc = type == 0x8B5C ? 4 : type == 0x8B5B ? 3 : type == 0x8B5A ? 2 : 1;
        for (k = 0; k < nloc && loc + k < QGPU_VF_GEN_MAX; k++)
            need |= VPN_GEN(loc + k);
    }
    return need;
}

/* Ce que GLEngine dit du programme GLSL courant (sans rien envoyer). Rend 1
   si un objet programme GLSL est courant (le mode GLSL décide alors seul des
   étages : les programmes ARB ne comptent pas). */
static int glsl_state(PCtx *p, unsigned char *gc)
{
    unsigned char *P = (unsigned char *)GLD_U32(gc, GC_GLSL_ACTIVE);
    GProg *g;
    p->glsl_on = 0;
    p->glsl_rec = 0;
    if (!P)
        return 0;
    if (!G.glsl) {
        p->glsl_on = 1;
        return 1;                       /* prog_domain_ok refuse */
    }
    /* Objet courant sans aucun étage actif (unités incohérentes : deux types
       de sampler sur une unité, sampler dans les sommets) : GLEngine a
       coupé les deux étages (_updateShaderState) et dessine au pipeline
       fixe — les programmes ARB aussi sont coupés. */
    if (!GLD_U32(gc, GC_GLSL_VS_ON) && !GLD_U32(gc, GC_GLSL_FS_ON))
        return 1;
    p->glsl_on = 1;
    if (p->glsl_last_obj == P && p->glsl_last && p->glsl_last->obj == P &&
        p->glsl_last->ctx == p->ctx)
        g = p->glsl_last;
    else {
        g = gprog_find(p, P);
        p->glsl_last = g;
        p->glsl_last_obj = P;
    }
    p->glsl_rec = g;
    if (!g)
        return 1;
    if (GLD_U32(gc, GC_GLSL_VS_ON)) {
        unsigned long sig = glsl_sig(P);
        p->vp_on = 1;
        p->vp_rec = &g->vrec;
        if (!(g->vrec.vp_need & VPN_VALID) || g->need_sig != sig) {
            g->vrec.vp_need = glsl_need(P);
            g->need_sig = sig;
        }
    }
    if (GLD_U32(gc, GC_GLSL_FS_ON)) {
        p->fp_on = 1;
        p->fp_rec = &g->frec;
        glsl_units(g, (const unsigned char *)GLD_U32(P, GO_PS_F));
    }
    return 1;
}

/* Définit le programme sur l'hôte (textes, attributs, uniforms, liaison),
   dans une soumission sonde : le verdict de l'hôte est connu tout de suite.
   1 = accepté. */
/* Finding 7 : mêmes règles que le cœur. Sans QGPU_CAP_GLSL_PATHS :
   glsl_name_ok, identificateur seul. Avec : glsl_uniform_name_ok, nom
   composé du linker GL 2.0 (« s.m », « l[2].pos ») — identifiant
   ( '.' identifiant | '[' n ']' )*, n décimal sans zéro de tête, 5 chiffres
   au plus, aucun segment en « gl_ ». */
static int glsl_is_id0(char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_';
}
static int glsl_ident_ok(const char *s)
{
    const char *q;
    if (!glsl_is_id0(s[0]))
        return 0;
    for (q = s; *q; q++)
        if (!(glsl_is_id0(*q) || (*q >= '0' && *q <= '9')))
            return 0;
    return 1;
}
static int glsl_path_ok(const char *s)
{
    const char *q = s;
    for (;;) {
        const char *b = q, *d;
        if (!glsl_is_id0(*q))
            return 0;
        while (glsl_is_id0(*q) || (*q >= '0' && *q <= '9'))
            q++;
        if (q - b >= 3 && b[0] == 'g' && b[1] == 'l' && b[2] == '_')
            return 0;
        while (*q == '[') {
            d = ++q;
            while (*q >= '0' && *q <= '9')
                q++;
            if (q == d || q - d > 5 || (*d == '0' && q - d > 1) || *q != ']')
                return 0;
            q++;
        }
        if (!*q)
            return 1;
        if (*q != '.')
            return 0;
        q++;
    }
}

static int glsl_define(PCtx *p, GProg *g, unsigned long sig)
{
    unsigned char *P = g->obj;
    void *linker = (void *)GLD_U32(P, GO_LINKER);
    const unsigned char *att = (const unsigned char *)GLD_U32(P, GO_ATTACHED);
    unsigned long natt = GLD_U32(P, GO_NATTACHED), nslots = GLD_U32(P, GO_NSLOTS);
    unsigned long i, off, *c, nsrc = 0, nunif = 0, nattr = 0, nbad = 0;
    char name[QGPU_MAX_GLSL_NAME + 8];
    long st;
    int created;

    g->sent = 1;
    g->sig = sig;
    g->mirror_valid = 0;
    g->refused = 1;                     /* jusqu'à preuve du contraire */
    g->vrec.refused = g->frec.refused = 1;
    if (!sh_resolve() || !linker || !att || !natt || natt > QGPU_MAX_GLSL_SRC ||
        !GLD_U8(P, GO_LINKED) || nslots > QGPU_MAX_GLSL_SLOTS)
        return 0;
    flush();                            /* ce qui précède part d'abord */
    created = 0;
    if (g->id < 0) {
        int k;
        for (k = 0; k < QGPU_MAX_PROG && p->prog_used[k]; k++)
            ;
        if (k == QGPU_MAX_PROG) {
            gl_note("GLSL : plus d'identifiant de programme libre (%d)\n", QGPU_MAX_PROG);
            return 0;
        }
        p->prog_used[k] = 1;
        g->id = k;
        created = 1;
        c = reserve(p, QGPU_LEN_PROG_CREATE);
        c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_CREATE, QGPU_LEN_PROG_CREATE);
        c[1] = (unsigned long)k;
        c[2] = QGPU_PT_GLSL;
    }
    /* les textes des shaders attachés */
    for (i = 0; i < natt; i++) {
        const unsigned char *S = (const unsigned char *)GLD_U32(att, i * 4);
        const char *src = S ? (const char *)GLD_U32(S, SO_SRC) : 0;
        unsigned long stage = S ? GLD_U32(S, SO_STAGE) : 0, len;
        if (!src || (stage != QGPU_GLSL_VERTEX && stage != QGPU_GLSL_FRAGMENT))
            continue;
        len = glsl_text_len(src);
        if (!len || len >= QGPU_MAX_GLSL_LEN || !arena_alloc(len, &off))
            return 0;
        glsl_copy_text(G.q.win + off, (const unsigned char *)src, len);
        c = reserve(p, QGPU_LEN_GLSL_SOURCE);
        c[0] = QGPU_CMD_HDR(QGPU_OP_GLSL_SOURCE, QGPU_LEN_GLSL_SOURCE);
        c[1] = (unsigned long)g->id;
        c[2] = stage;
        c[3] = len;
        c[4] = G.q.base + off;
        nsrc++;
    }
    if (!nsrc)
        return 0;
    /* attributs : l'emplacement que GLEngine a donné (glBindAttribLocation
       compris) est celui des génériques du format */
    for (i = 0; i < GLD_U32(P, GO_NATTR) && i < 64; i++) {
        int len = 0, size = 0, loc;
        unsigned int type = 0;
        memset(name, 0, sizeof(name));
        if (!SH.active_attr(linker, (int)i, QGPU_MAX_GLSL_NAME, &len, &size, &type, name) ||
            len <= 0 || !strncmp(name, "gl_", 3))
            continue;
        loc = SH.attr_loc(linker, name);
        if (loc < 0 || loc >= QGPU_MAX_GLSL_ATTRIBS)
            continue;
        len = (int)strlen(name);
        if (!arena_alloc((unsigned long)len, &off))
            return 0;
        memcpy(G.q.win + off, name, (size_t)len);
        c = reserve(p, QGPU_LEN_GLSL_ATTRIB);
        c[0] = QGPU_CMD_HDR(QGPU_OP_GLSL_ATTRIB, QGPU_LEN_GLSL_ATTRIB);
        c[1] = (unsigned long)g->id;
        c[2] = (unsigned long)loc;
        c[3] = (unsigned long)len;
        c[4] = G.q.base + off;
        nattr++;
    }
    /* uniforms : nom, type, taille, emplacement de base dans la table */
    free(g->kind);
    free(g->mirror);
    g->kind = calloc(nslots ? nslots : 1, 1);
    g->mirror = calloc(nslots ? nslots : 1, 16);
    g->nslots = nslots;
    if (!g->kind || !g->mirror)
        return 0;
    for (i = 0; i < GLD_U32(P, GO_NUNIF) && i < QGPU_MAX_GLSL_UNIFORMS; i++) {
        int len = 0, size = 0, loc;
        unsigned int type = 0;
        unsigned long slots, k;
        char *br;
        memset(name, 0, sizeof(name));
        if (!SH.active_unif(linker, (int)i, QGPU_MAX_GLSL_NAME, &len, &size, &type, name) ||
            len <= 0 || !strncmp(name, "gl_", 3) || size <= 0)
            continue;
        /* « nom[0] » → « nom » : seul le [0] FINAL d'un tableau. Un [i]
           intérieur (« l[1].pos », tableau de struct) fait partie du nom —
           le couper à la première '[' donnait « l », qui passait pour un
           identifiant et désignait le mauvais uniform. */
        br = name + strlen(name);
        if (br - name > 3 && !strcmp(br - 3, "[0]"))
            br[-3] = 0;
        /* Finding 7 (relecture du 29/09) : un membre de struct (« s.m », règle
           GL 2.0 du linker 3Dlabs) n'est pas un identifiant. Le cœur ne le
           sait nommer qu'avec QGPU_CAP_GLSL_PATHS ; sans lui, on ne l'émet
           pas — voir nbad plus bas. */
        if (!((G.q.caps & QGPU_CAP_GLSL_PATHS) ? glsl_path_ok(name) : glsl_ident_ok(name))) {
            nbad++;
            continue;
        }
        loc = SH.unif_loc(linker, name);
        slots = (unsigned long)size * (unsigned long)QGPU_GT_SLOTS(type);
        if (loc < 0 || (unsigned long)loc + slots > nslots)
            continue;
        for (k = 0; k < slots; k++)
            g->kind[loc + k] = QGPU_GT_IS_SAMPLER(type) ? 3 :
                               (type == QGPU_GT_INT || (type >= QGPU_GT_INT_VEC2 &&
                                                        type <= QGPU_GT_BOOL_VEC4)) ? 2 : 1;
        len = (int)strlen(name);
        if (!arena_alloc((unsigned long)len, &off))
            return 0;
        memcpy(G.q.win + off, name, (size_t)len);
        c = reserve(p, QGPU_LEN_GLSL_UNIFORM);
        c[0] = QGPU_CMD_HDR(QGPU_OP_GLSL_UNIFORM, QGPU_LEN_GLSL_UNIFORM);
        c[1] = (unsigned long)g->id;
        c[2] = (unsigned long)loc;
        c[3] = type;
        c[4] = (unsigned long)size;
        c[5] = (unsigned long)len;
        c[6] = G.q.base + off;
        nunif++;
    }
    if (nbad) {
        /* Finding 7 : le device ne sait pas nommer ces uniforms (sans
           QGPU_CAP_GLSL_PATHS : identifiant seul ; avec : nom hors grammaire). Lier quand même donnerait un programme dont ils
           restent à 0 sur l'hôte — image fausse sans le dire. Refusé ICI,
           sans GLSL_LINK : le programme reste au rendu d'Apple, et aucune
           commande refusée ne part vers l'hôte. */
        gl_note("GLSL %ld (objet %p) : %lu uniform(s) sans nom d'identifiant "
                "(membre de struct) — laissé au rendu d'Apple\n", g->id, (void *)P, nbad);
        return 0;
    }
    c = reserve(p, QGPU_LEN_GLSL_LINK);
    c[0] = QGPU_CMD_HDR(QGPU_OP_GLSL_LINK, QGPU_LEN_GLSL_LINK);
    c[1] = (unsigned long)g->id;
    st = submit_probe();
    if (st == QGPU_ST_NO_MEM) {
        /* 3e passe : refus de MÉMOIRE (textes, tables), temporaire — pas un
           verdict du compilateur. g->sent retombe : glsl_state redéfinit le
           programme après l'échéance ; d'ici là, rendu d'Apple. */
        if (created && G.probe_op == QGPU_OP_PROG_CREATE) {
            p->prog_used[g->id] = 0;
            g->id = -1;
        }
        g->sent = 0;
        G.nomem_until = G.n_frames + NOMEM_BACKOFF;
        gl_note("GLSL (objet %p) : refusé par le plafond mémoire hôte, nouvel essai "
                "à l'image %lu\n", (void *)P, G.nomem_until);
        return 0;
    }
    g->refused = st != QGPU_ST_OK;
    g->vrec.refused = g->frec.refused = g->refused;
    g->vrec.vp_need = glsl_need(P);
    g->need_sig = sig;
    g->vrec.id = g->frec.id = g->id;
    if (p->glsl_cur == g)
        p->glsl_cur = 0;                /* à relier (l'objet hôte a changé) */
    gl_note("GLSL %ld (objet %p) : %lu texte(s), %lu attribut(s), %lu uniform(s), "
            "%lu emplacement(s) — %s\n", g->id, (void *)P, nsrc, nattr, nunif, nslots,
            g->refused ? "REFUSÉ par l'hôte" : "lié par l'hôte");
    if (g->refused && arena_alloc(4096, &off)) {
        /* le journal de l'hôte, pour savoir pourquoi */
        c = reserve(p, QGPU_LEN_GLSL_INFO_LOG);
        c[0] = QGPU_CMD_HDR(QGPU_OP_GLSL_INFO_LOG, QGPU_LEN_GLSL_INFO_LOG);
        c[1] = (unsigned long)g->id;
        c[2] = 4096;
        c[3] = G.q.base + off;
        if (submit_probe() == QGPU_ST_OK) {
            char *log = (char *)G.q.win + off;
            log[4095] = 0;
            gl_note("GLSL %ld : journal de l'hôte :\n%s\n", g->id, log);
        }
    }
    return !g->refused;
}

/* Valeurs des uniforms : ce qui a changé depuis le miroir, par plages. */
static void glsl_send_uniforms(PCtx *p, GProg *g)
{
    const unsigned char *store = (const unsigned char *)GLD_U32(g->obj, GO_STORE);
    unsigned long n = g->nslots, i = 0;
    if (!store || !n || !g->mirror)
        return;
    if (g->mirror_valid && g->rec_v && g->rec_f &&
        g->rec_v->ugen == g->ugen_v && g->rec_f->ugen == g->ugen_f)
        return;                         /* aucun glUniform depuis le dernier envoi */
    if (g->rec_v) g->ugen_v = g->rec_v->ugen;
    if (g->rec_f) g->ugen_f = g->rec_f->ugen;
    while (i < n) {
        unsigned long j, gap, off, k, *c, *dst;
        if (!g->kind[i] || (g->mirror_valid && !memcmp(store + i * 16, g->mirror + i * 4, 16))) {
            i++;
            continue;
        }
        gap = i;
        j = i + 1;
        while (j < n && j - gap <= 4) {
            if (g->kind[j] && !(g->mirror_valid && !memcmp(store + j * 16, g->mirror + j * 4, 16)))
                gap = j;
            j++;
        }
        j = gap + 1;
        if (!arena_alloc((j - i) * 16, &off))
            return;
        dst = (unsigned long *)(G.q.win + off);
        for (k = i; k < j; k++) {
            const unsigned long *w = (const unsigned long *)(store + k * 16);
            if (g->kind[k] == 1) {
                put_f(dst + (k - i) * 4, (const float *)w, 4);
            } else if (g->kind[k] == 3) {
                dst[(k - i) * 4] = w[0] < (unsigned long)G.img_units ? w[0] : 0;
                dst[(k - i) * 4 + 1] = dst[(k - i) * 4 + 2] = dst[(k - i) * 4 + 3] = 0;
            } else {
                memcpy(dst + (k - i) * 4, w, 16);
            }
        }
        memcpy(g->mirror + i * 4, store + i * 16, (j - i) * 16);
        c = reserve(p, QGPU_LEN_GLSL_UNIFORMS);
        c[0] = QGPU_CMD_HDR(QGPU_OP_GLSL_UNIFORMS, QGPU_LEN_GLSL_UNIFORMS);
        c[1] = (unsigned long)g->id;
        c[2] = i;
        c[3] = j - i;
        c[4] = G.q.base + off;
        i = j;
    }
    if (!g->mirror_valid) {
        /* le miroir couvre maintenant tout (les non déclarés comptent pour égaux) */
        memcpy(g->mirror, store, n * 16);
        g->mirror_valid = 1;
    }
}

/* Avant un lot brut sous GLSL : programme défini, lié, valeurs à jour. 0 = ce
   lot ne peut pas partir (programme refusé, table pleine). */
static int glsl_sync(PCtx *p)
{
    GProg *g = p->glsl_rec;
    unsigned long sig, *c;
    if (!g)
        return 0;
    if (!g->rec_v || !g->rec_f) {       /* étages : pour les générations de glUniform */
        const unsigned char *psv = (const unsigned char *)GLD_U32(g->obj, GO_PS_V);
        const unsigned char *psf = (const unsigned char *)GLD_U32(g->obj, GO_PS_F);
        int k;
        for (k = 0; k < PPROG_MAX; k++) {
            if (!pprog[k].ctx)
                continue;
            if (psv && pprog[k].obj == psv + PS_OBJ) g->rec_v = &pprog[k];
            if (psf && pprog[k].obj == psf + PS_OBJ) g->rec_f = &pprog[k];
        }
    }
    sig = glsl_sig(g->obj);
    if (!g->sent || sig != g->sig) {
        /* 3e passe : pas de (re)définition pendant une pression mémoire de
           l'hôte — rendu d'Apple d'ici l'échéance */
        if (G.nomem_until > G.n_frames)
            return no(NO_G_PROG_HOST, (unsigned long)g->id, 2);
        glsl_define(p, g, sig);
    }
    if (g->refused)
        return no(NO_G_PROG_HOST, (unsigned long)g->id, 2);
    if (p->glsl_cur != g) {
        c = reserve(p, QGPU_LEN_PROG_BIND);
        c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_BIND, QGPU_LEN_PROG_BIND);
        c[1] = QGPU_PT_GLSL;
        c[2] = (unsigned long)g->id;
        p->glsl_cur = g;
    }
    glsl_send_uniforms(p, g);
    return 1;
}


/* ─────────── v21 : le préprocesseur GLSL de GLEngine 10.4.6 ───────────
 *
 * GLEngine compte mal les conditions imbriquées dans un groupe sauté (tout le
 * texte de DarkPlaces : chaque permutation refusée, « #else after a #else »).
 * Le plugin interpose glShaderSourceARB dans la table de dispatch du contexte
 * (entrée +0x94c, gliDispatch.h ; tables gctx+0x4680 / +0x4684) et fait
 * lui-même les conditions avant que GLEngine ne range le texte
 * (pomppc_glslpp.h, épreuve tests/glsl_pp_test.c). POMPPC_GL_GLSLPP=0
 * l'éteint. */
#include "pomppc_glslpp.h"
#define DISP_SHADER_SOURCE  (0x94c / 4)
typedef void (*shsrc_fn)(void *, unsigned long, long, const char **, const long *);
static shsrc_fn shsrc_real;
static unsigned long n_shsrc, n_shsrc_fixed;

static void glsl_source_hook(void *gc, unsigned long obj, long count, const char **str,
                             const long *len)
{
    unsigned long total = 0, o = 0, nfix = 0;
    long i;
    char *buf, *fixed;
    const char *one;
    n_shsrc++;
    if (count <= 0 || !str) {
        shsrc_real(gc, obj, count, str, len);
        return;
    }
    for (i = 0; i < count; i++)
        total += str[i] ? (len && len[i] >= 0 ? (unsigned long)len[i] : strlen(str[i])) : 0;
    buf = malloc(total + 1);
    if (!buf) {
        shsrc_real(gc, obj, count, str, len);
        return;
    }
    for (i = 0; i < count; i++) {
        unsigned long l;
        if (!str[i])
            continue;
        l = len && len[i] >= 0 ? (unsigned long)len[i] : strlen(str[i]);
        memcpy(buf + o, str[i], l);
        o += l;
    }
    buf[o] = 0;
    fixed = glsl_pp_fix(buf, o, &nfix);
    if (fixed) {
        n_shsrc_fixed++;
        one = fixed;
    } else {
        one = buf;
    }
    if (n_shsrc <= 4 || (fixed && n_shsrc_fixed <= 4))
        gl_note("GLSL : glShaderSourceARB n°%lu, %lu octets, %lu condition(s) faites%s\n",
                n_shsrc, o, nfix, fixed ? "" : " (texte tel quel)");
    shsrc_real(gc, obj, 1, &one, 0);
    free(fixed);
    free(buf);
}

/* Pose l'interposition dans les tables du contexte, une fois (les tables
   sont remplies par _gliInitDispatchTable après gldCreateContext, et
   glShaderSourceARB n'y est plus réécrit). Sous G.mu. */
static void glsl_hook_ctx(PCtx *p)
{
    static int off = -1;
    unsigned char *gc;
    int t;
    if (off < 0) {
        const char *e = getenv("POMPPC_GL_GLSLPP");
        off = e && e[0] == '0';
    }
    if (off || !p || p->glsl_hooked || G.state <= 0 || !G.glsl)
        return;
    gc = gctx_of(p);
    for (t = 0; gc && t < 2; t++) {
        void **tab = (void **)GLD_U32(gc, 0x4680 + 4 * t);
        void *e;
        if (!tab)
            continue;
        e = tab[DISP_SHADER_SOURCE];
        if (!e || e == (void *)glsl_source_hook)
            continue;
        if (!shsrc_real) {
            shsrc_real = (shsrc_fn)e;
            gl_note("GLSL : glShaderSourceARB interposé (table %d, %p)\n", t, e);
        }
        if (e == (void *)shsrc_real) {
            tab[DISP_SHADER_SOURCE] = (void *)glsl_source_hook;
            p->glsl_hooked = 1;
        }
    }
}

/* gldGetString : l'application interroge les extensions avant de compiler. */
void pomppc_glsl_hook(void *ctx)
{
    if (G.state <= 0 || !G.glsl || !ctx)
        return;
    pthread_mutex_lock(&G.mu);
    glsl_hook_ctx(find_ctx(ctx));
    pthread_mutex_unlock(&G.mu);
}

/* Hors GLSL : le programme GLSL lié sur l'hôte primerait sur tout le reste. */
static void glsl_unbind(PCtx *p)
{
    unsigned long *c;
    if (!p->glsl_cur)
        return;
    c = reserve(p, QGPU_LEN_PROG_BIND);
    c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_BIND, QGPU_LEN_PROG_BIND);
    c[1] = QGPU_PT_GLSL;
    c[2] = QGPU_PROG_NONE;
    p->glsl_cur = 0;
}

/* Avant un lot brut : programmes compilés, liés, paramètres à jour. 0 = ce
   lot doit aller à Apple (texte refusé, table pleine). */
static int prog_sync(PCtx *p)
{
    unsigned char *gc = gctx_of(p);
    int t;
    if (!G.prog || !gc)
        return 1;
    prog_state(p);
    if (p->glsl_on)                     /* v21 */
        return G.glsl && glsl_sync(p);
    glsl_unbind(p);
    for (t = 0; t < 2; t++) {
        PProg *r = t ? p->fp_rec : p->vp_rec;
        PProg **cur = t ? &p->cur_fp : &p->cur_vp;
        unsigned long *c;
        if (!(t ? p->fp_on : p->vp_on))
            continue;
        if (!r || !prog_ensure(p, r))
            return 0;
        if (t && r->fp_units_bad)
            return no(NO_G_PROG_UNITS, (unsigned long)r->id, 0);
        if (*cur != r) {
            c = reserve(p, QGPU_LEN_PROG_BIND);
            c[0] = QGPU_CMD_HDR(QGPU_OP_PROG_BIND, QGPU_LEN_PROG_BIND);
            c[1] = r->target;
            c[2] = (unsigned long)r->id;
            *cur = r;
        }
        prog_send_env(p, gc, t, r);
        if (r->local_dirty)
            prog_send_local(p, r);
    }
    return 1;
}

/* ─────────────────────────── domaine du chemin brut ─────────────────────────── */

/* L'unité u portera-t-elle une texture sur l'hôte ? (Même verdict que
 * texture_unit_ok, sans téléversement : il faut pouvoir répondre au dispatch.) */
static int unit_textured(PCtx *p, int u)
{
    unsigned long mask;
    void *dt;
    PTex *t;
    unsigned char *lv;

    UScan *sc = us_get(p);
    if (sc) {                           /* mémoire des unités : plus de N² */
        if (!sc->on)
            return 0;
        t = us_tex(sc, u);
        return t ? tex_cp(t) != 0 : 0;
    }
    if (!texturing_on(p))
        return 0;
    dt = unit_drvtex(p, u, &mask);
    t = dt ? intern_tex(dt) : 0;
    if (!t)
        return 0;
    (void)lv;
    return tex_cp(t) != 0;
}

/* Le texturage courant tiendra-t-il sur l'hôte ? Prédicat pur (aucune commande,
 * aucune conversion) : c'est la moitié chère du domaine, appelée à chaque
 * changement d'état, d'où le raccourci « déjà téléversée et propre ». */
static int geom_texture_unit_ok(PCtx *p, UScan *sc, int u);

static int geom_texture_ok(PCtx *p)
{
    int u, i;
    UScan *sc;

    if (!texturing_on(p))
        return 1;
    sc = us_get(p);
    for (i = UNIT_LIM(p); i < SCAN_N(p); i++)
        if (sc ? sc->mask[i] : unit_mask(p, i))
            return no(NO_TEX_UNITS, i, 0);
    for (u = 0; u < SCAN_N(p); u++)
        if (!geom_texture_unit_ok(p, sc, u))
            return 0;
    return 1;
}

/* L'unité u de geom_texture_ok (03/10 : extraite telle quelle pour le
   verdict par unité, POMPPC_GL_UNITVD). 1 = rien qui refuse. */
static int geom_texture_unit_ok(PCtx *p, UScan *sc, int u)
{
    unsigned char *g = gls(p);
    {
        unsigned char *us = g + GS_TEXUNIT0 + u * GS_TEXUNIT_SIZE;
        unsigned long mask, env = u < QGPU_MAX_UNITS ? U16(us, TU_ENV_MODE) : 0x2100;
        TexUnit tu;
        void *dt;
        if (sc) {
            mask = sc->mask[u];
            dt = sc->dt[u];
        } else {
            dt = unit_drvtex(p, u, &mask);
        }
        PTex *t;
        unsigned char *lv;
        if (!mask)
            return 1;
        if (unit_slot(mask) < 0)
            return no(NO_TEX_TARGET, mask, GLD_U32(p->ctx, CTX_TEXUNITS));
        /* Texture 3D ou carte de cube : GLEngine jetait la géométrie brute
           dès qu'une coordonnée r était donnée entre glBegin et glEnd — la
           cible n'y était pour rien (scène tcprobe, docs/re/opengl-1.4.md §3).
           C'est cfg+0x7a qui le règle (pomppc_geom_context) ; sans lui, ces
           cibles restent au chemin hérité, exact. */
        if ((unit_slot(mask) == 0 || unit_slot(mask) == 1) &&
            !(p->cfg && GLD_U8(p->cfg, 0x7a)))
            return no(NO_G_TEX3D, u, mask);
        if (env != 0x2100 && env != 0x2101 && env != 0x0BE2 && env != 0x1E01 &&
            env != 0x0104 && env != 0x8570)
            return no(NO_TEX_ENV, env, u);
        if (env == 0x8570 && !combine_ok(us, u, &tu))
            return 0;
        t = sc ? us_tex(sc, u) : (dt ? intern_tex(dt) : 0);
        if (!t)
            return no(NO_TEX_UNKNOWN, (unsigned long)dt, mask);
        (void)lv;
        if (!tex_cp(t))
            return 1;                   /* jamais définie : l'unité est coupée, comme en GL */
        if (!texture_uploadable(t))
            return 0;
    }
    return 1;
}

/* La partie « rastérisation » de geom_ok : accel_ok_for (pochoir,
 * profondeur, mélange, test alpha, opération logique, modes, lissage et
 * pointillé de polygone) et les lignes et points. Lot 3 : le dispatch la
 * rejoue seule quand le bloc ne porte, en plus des bits neutres, que des bits
 * de cet état-là (WL_R0). */
static int geom_raster_ok(PCtx *p)
{
    unsigned char *g;
    const float *att;

    if (!accel_ok_for(p, 1))
        return 0;
    g = gls(p);
    /* Rastérisation que le protocole ne porte pas. Au dispatch on ne sait pas
       encore quelle primitive viendra : le lissage et la taille de point
       atténuée sortent du domaine quoi qu'il arrive. Le pointillé de LIGNE, lui,
       est entré dans le domaine avec la v8 — et c'est bien ici qu'il faut le
       laisser passer, puisque l'hôte tient le compteur primitive par primitive
       (remise à zéro par segment pour GL_LINES, continu le long d'un ruban). */
    if ((!G.v8 && GLD_U8(g, GS_LINE_STIPPLE)) || GLD_U8(g, GS_LINE_SMOOTH) ||
        GLD_U8(g, GS_POINT_SMOOTH))
        return no(NO_G_RASTER, (GLD_U8(g, GS_LINE_STIPPLE) << 8) | GLD_U8(g, GS_LINE_SMOOTH),
                  GLD_U8(g, GS_POINT_SMOOTH));
    att = (const float *)(g + GS_POINT_ATT);
    /* 1.4 : l'hôte v10 dérive la taille lui-même (QGPU_SK_POINT_*) */
    if ((att[0] != 1.0f || att[1] != 0.0f || att[2] != 0.0f) &&
        !(G.tex14 && point_params_ok(g)))
        return no(NO_G_POINT, fbits(att[1]), fbits(att[2]));
    return 1;
}

/* L'état courant peut-il partir en géométrie brute ? */
static int geom_ok(PCtx *p)
{
    if (!G.v7 || G.state <= 0 || p->broken || p->geom_lost || p->qctx < 0 || !p->cfg)
        return 0;
    if (!geom_raster_ok(p))
        return 0;
    /* Le mot gctx+0x4e1c dit quel étage de sommets GLEngine emploie : c'est la
       condition que _gleBuildVertexFuncNO (0x1d318) teste lui-même avant de
       lire notre descripteur. Autre chose que 0x1c00 (pipeline fixe) — un
       programme ARB de sommets, par exemple — et GLEngine nous enverrait son
       sommet INTERNE, déjà transformé : à fuir. (GS+0x50c0 ne convient pas
       comme sonde : il pointe toujours sur un objet, même sans programme lié.) */
    {
        unsigned char *gc = gctx_of(p);
        if (!gc || GLD_U32(gc, 0x4e1c) != 0x1c00)
            return no(NO_G_PROGRAM, gc ? GLD_U32(gc, 0x4e1c) : 0, 0);
    }
    /* v16 : programmes ARB. Sous G.prog, un programme de sommets ou de
       fragments actif reste dans le domaine si l'hôte l'a compilé (ou peut le
       compiler : prog_sync s'en charge au lot) ; un objet GLSL (gctx+0x5430)
       ou un texte refusé par l'hôte renvoient à Apple. */
    prog_state(p);
    if (!prog_domain_ok(p))
        return 0;
    /* Colin McRae en course (23/09/2026, sonde) : seuls les attributs
       GÉNÉRIQUES 0, 1, 2 (glVertexAttribPointerARB, emplacements 16-18 du
       descripteur, bits du mot haut V+0x330) sont actifs — l'attribut 0 tient
       lieu de position (docs/re/descripteur-de-sommet.md). Notre format ne
       portait que les attributs conventionnels : GLEngine déroulait alors les
       tableaux dans notre tampon avec les VALEURS COURANTES (position 0,0,0,1,
       couleur blanche) — maillages effondrés, « géométrie éclatée ». Depuis la
       v16, le format porte QGPU_VF_GEN(1..7) (geom_format) ; sans elle, on
       laisse GLEngine transformer lui-même (image juste, comme
       POMPPC_GL_GEOM=0). */
    {
        unsigned char *g = gls(p);
        unsigned char *V = g ? (unsigned char *)GLD_U32(g, GS_VAO) : 0;
        if (V && G.prog && (GLD_U32(V, VA_EN_HI) & ~0xffffUL) != 0)
            return no(NO_G_GENERIC, GLD_U32(V, VA_EN_HI), 16);  /* génériques > 15 */
        if (V && !G.prog && GLD_U32(V, VA_EN_HI) != 0) {
            /* Pour de bon sur ce contexte : dessin par dessin, le va-et-vient
               T&L matériel / logiciel faisait sortir le jeu sur une assertion
               (COpenGLFragmentProgram : erreur GL) ; tout logiciel comme
               POMPPC_GL_GEOM=0, il joue. */
            static int probed;
            if (!probed) {
                probed = 1;
                va_probe(p, V, 0, "attributs génériques (refus)", -1);
            }
            p->geom_lost = 1;
            return no(NO_G_GENERIC, GLD_U32(V, VA_EN_HI), GLD_U32(V, VA_EN_LO));
        }
    }
    if (!geom_texture_ok(p))
        return 0;
    return 1;
}

/* ─────────────────── format de sommet et descripteur GLEngine ─────────────────── */

/* La normale sert-elle à autre chose qu'à l'éclairage ? Oui : GL_SPHERE_MAP,
 * GL_NORMAL_MAP et GL_REFLECTION_MAP en partent. Sans ce test, le texgen d'une
 * scène sans éclairage recevait la normale COURANTE, donc constante — et
 * l'image entière de la case SPHERE_MAP était fausse (vu en vrai, scène
 * « texgen » : écart 166/255 sur toute la case). */
static int texgen_needs_normal(PCtx *p, int u)
{
    const unsigned char *tg = gls(p) + GS_TEXGEN(u);
    int c;
    for (c = 0; c < 4; c++) {
        unsigned long m = U16(tg + TG_COORD(c), TG_MODE);
        if (GLD_U8(tg, TG_ENABLE + c) &&
            (m == 0x2402 || m == 0x8511 || m == 0x8512))
            return 1;
    }
    return 0;
}

static unsigned long geom_format(PCtx *p)
{
    unsigned char *g = gls(p);
    unsigned long fmt = QGPU_VF_POS(4);
    int u, lighting = GLD_U8(g, GS_LIGHTING) != 0, normal = lighting;

    /* Toujours la couleur : les glyphes WC3 sont des quads colorés. Sans ça,
       éclairage allumé et COLOR_MATERIAL éteint → l'hôte n'éclairerait que le
       matériau (souvent alpha 0 : gazon invisible). compute_geom_state pose
       alors COLOR_MATERIAL sur l'hôte pour que cette couleur serve. */
    fmt |= QGPU_VF_COLOR;
    /* La coordonnée de brouillard n'est portée QUE si c'est bien elle la source :
       la présence du bit dit à l'hôte de poser GL_FOG_COORDINATE. */
    if (GLD_U8(g, GS_FOG) && U16(g, GS_FOG_COORD_SRC) == 0x8451)
        fmt |= QGPU_VF_FOG;
    /* Couleur secondaire (1.4) : seulement si la somme est allumée hors
       éclairage — éclairée, c'est l'éclairage de l'hôte qui la fournit. */
    if (G.tex14 && GLD_U8(g, GS_COLOR_SUM) && !lighting)
        fmt |= QGPU_VF_SEC_COLOR;
    {
        /* 21/10 (DISPFAST) : le relevé pris une fois — unit_textured le
           reprend à chaque unité (us_get, qui n'en refait aucun ici : rien ne
           change entre deux unités) */
        UScan *sc = G.dispfast && !G.vcheck ? us_get(p) : 0;
        for (u = 0; u < QGPU_MAX_UNITS; u++) {
            int tx;
            if (sc) {
                PTex *t = sc->on ? us_tex(sc, u) : 0;
                tx = t ? tex_cp(t) != 0 : 0;
            } else
                tx = unit_textured(p, u);
            if (tx) {
                fmt |= QGPU_VF_TEX(u);
                if (texgen_needs_normal(p, u))
                    normal = 1;
            }
        }
    }
    /* [A] Core Image Tiger blur, 05/12 : les samplers 8/9 lisent les
       coordonnées 0..5. Sans VP, le pipeline fixe doit produire ces
       coordonnées indépendamment de l'unité d'image qui les échantillonne.
       Avec VP, ses entrées/sorties restent régies par son propre texte. */
    if (G.arb16 && p->fp_on && p->fp_rec && !p->vp_on)
        for (u = 0; u < (int)p->fp_rec->fp_coord_n; u++) {
            fmt |= QGPU_VF_TEX(u);
            if (texgen_needs_normal(p, u))
                normal = 1;
        }
    if (normal)
        fmt |= QGPU_VF_NORMAL;
    /* v16 : attributs génériques 1..7 actifs (mot haut du masque du VAO, bit k
       = emplacement 16 + k). Le générique 0 est la position : GLEngine l'y
       écrit lui-même (code 0 inactif → alias 16), inutile de le porter deux
       fois. Sans programme de sommets actif, l'hôte les lit et les ignore —
       on ne les porte alors pas. */
    if (G.prog && p->vp_on) {
        unsigned char *V = g ? (unsigned char *)GLD_U32(g, GS_VAO) : 0;
        unsigned long hi = V ? GLD_U32(V, VA_EN_HI) : 0;
        unsigned long lo = V ? GLD_U32(V, VA_EN_LO) : 0;
        int k;
        static long vpneed = -1;        /* R1 (relecture du 24/09) : lu une fois */
        if (vpneed < 0) {
            const char *e = getenv("POMPPC_GL_VPNEED");
            vpneed = (e && e[0] == '0') ? 0 : 1;
        }
        for (k = 1; k < QGPU_VF_GEN_MAX; k++)
            if (hi & (1UL << k))
                fmt |= QGPU_VF_GEN(k);
        /* v21 : un shader de sommets GLSL lit gl_MultiTexCoord<u> que l'unité
           u ait une texture ou non (DarkPlaces : tangentes en 1..3, coordonnées
           de carte de lumière en 4) — la coordonnée suit le texte, pas
           l'unité. 07/10 : de même sous programme ARB (gltest vpimm (b) :
           vertex.texcoord[1], unité 1 sans texture — la coordonnée n'était
           jamais portée). Les filtres ci-dessous (tableau actif, texte)
           s'appliquent. */
        if (p->vp_rec && (p->vp_rec->vp_need & VPN_VALID))
            for (u = 0; u < QGPU_MAX_UNITS; u++)
                if (p->vp_rec->vp_need & VPN_TEX(u))
                    fmt |= QGPU_VF_TEX(u);
        /* Colin McRae en course (sonde VA_PTRS, nuit du 23/09) : les pointeurs
           RÉSOLUS de GLEngine des tableaux conventionnels DÉSACTIVÉS restent
           ceux du dernier usage (le HUD), et l'on a cru que le déroulage T&L
           les lisait plutôt que de prendre la valeur courante. Sous
           programme, un attribut conventionnel n'était donc demandé que si son
           tableau était ACTIF (bit 16 + code du mot bas) ; absent, l'hôte
           prend la valeur courante (geom_send_current).

           07/10 (TODO « coordonnées de texture en mode immédiat sous
           programme de sommets », scène gltest vpimm) : ce filtre perdait TOUT
           attribut donné entre glBegin et glEnd — en mode immédiat aucun
           tableau n'est actif (lo = 0), GLEngine remplit pourtant le sommet
           de NOTRE descripteur avec les valeurs de chaque glTexCoord/glColor,
           mais le descripteur ne les demandait pas : le quad entier sortait
           avec la valeur courante à glBegin (texel (0,0) partout, couleur du
           dernier glColor d'avant). Et la crainte de 23/09 ne tient pas sur
           le chemin des tableaux : vpimm (c) et (e) laissent un pointeur
           résolu PÉRIMÉ (texcoord 0, couleur : non nuls, tableaux
           désactivés après un dessin) et GLEngine écrit bien la valeur
           courante dans le sommet — il teste le bit d'activation
           (_gleSetFunctionIDFromArray, docs/re/descripteur-de-sommet.md §4).
           (La géométrie éclatée de Colin McRae venait de tableaux vides, pas
           de ces pointeurs : docs/re/programmes-arb.md §3 ter.)
           Donc : quand le texte du programme dit précisément ce qu'il lit, ce
           texte décide seul (filtre suivant) ; le filtre par tableau actif ne
           sert plus que si le texte est inconnu (tout gardé, 0x0FFFFFFF) ou
           sous POMPPC_GL_VPNEED=0. POMPPC_GL_VPIMM=0 le remet partout (A/B). */
        {
            static int vpimm = -1;
            unsigned long nd = p->vp_rec ? p->vp_rec->vp_need : 0;
            int precise;
            if (vpimm < 0) {
                const char *e = getenv("POMPPC_GL_VPIMM");
                vpimm = (e && e[0] == '0') ? 0 : 1;
            }
            precise = vpimm && vpneed && (nd & VPN_VALID) &&
                      (nd & 0x0FFFFFFFUL) != 0x0FFFFFFFUL;
            if (V && !precise) {
                if (!(lo & (1UL << 18))) fmt &= ~(unsigned long)QGPU_VF_COLOR;
                if (!(lo & (1UL << 17))) fmt &= ~(unsigned long)QGPU_VF_NORMAL;
                if (!(lo & (1UL << 20))) fmt &= ~(unsigned long)QGPU_VF_SEC_COLOR;
                if (!(lo & (1UL << 19))) fmt &= ~(unsigned long)QGPU_VF_FOG;
                for (u = 0; u < QGPU_MAX_UNITS; u++)
                    if (!(lo & (1UL << (24 + u))))
                        fmt &= ~(unsigned long)QGPU_VF_TEX(u);
            }
            /* 07/10, suites (gltest vpimm (f)-(m)) : la base ci-dessus ne
               demande la normale que pour l'éclairage ou le texgen, la
               couleur secondaire que pour COLOR_SUM, la coordonnée de
               brouillard que pour GL_FOG_COORDINATE, un générique que si son
               tableau est actif. Sous programme ces raisons ne valent plus :
               glNormal / glSecondaryColor / glFogCoord / glVertexAttrib entre
               glBegin et glEnd sortaient avec la valeur courante de glBegin
               (normale (0,0,1), secondaire et générique noirs, brouillard
               du premier sommet). Texte précis : ce qu'il lit est porté —
               GLEngine écrit la valeur de chaque sommet, ou la courante
               quand le tableau est désactivé (vpimm (g), (i), (k), (m)).
               Les génériques : seulement vertex.attrib[k] en toutes lettres
               (vp_attr), pas les alias que text_vp_inputs garde pour
               vertex.normal / color / texcoord[u]. */
            if (precise) {
                if (nd & VPN_NORMAL) fmt |= QGPU_VF_NORMAL;
                if ((nd & VPN_SEC) && G.tex14) fmt |= QGPU_VF_SEC_COLOR;
                if (nd & VPN_FOG) fmt |= QGPU_VF_FOG;
                for (k = 1; k < QGPU_VF_GEN_MAX; k++)
                    if (p->vp_rec->vp_attr & (1UL << k))
                        fmt |= QGPU_VF_GEN(k);
            }
        }
        /* 24/09 : et seulement ce que le TEXTE du programme lit (DOOM 3 :
           tableau de texcoord 0 actif mais périmé pendant les interactions) */
        if (p->vp_rec && (p->vp_rec->vp_need & VPN_VALID) && vpneed) {
            unsigned long need = p->vp_rec->vp_need;
            if (!(need & VPN_COLOR))  fmt &= ~(unsigned long)QGPU_VF_COLOR;
            if (!(need & VPN_NORMAL)) fmt &= ~(unsigned long)QGPU_VF_NORMAL;
            if (!(need & VPN_SEC))    fmt &= ~(unsigned long)QGPU_VF_SEC_COLOR;
            if (!(need & VPN_FOG))    fmt &= ~(unsigned long)QGPU_VF_FOG;
            for (u = 0; u < QGPU_MAX_UNITS; u++)
                if (!(need & VPN_TEX(u)))
                    fmt &= ~(unsigned long)QGPU_VF_TEX(u);
            for (k = 1; k < QGPU_VF_GEN_MAX; k++)
                if (!(need & VPN_GEN(k)))
                    fmt &= ~(unsigned long)QGPU_VF_GEN(k);
        }
    }
    if (geom_switch() >= 2) {           /* format fixe et large : mesure */
        fmt |= QGPU_VF_NORMAL | QGPU_VF_COLOR |
               QGPU_VF_TEX(0) | QGPU_VF_TEX(1) | QGPU_VF_TEX(2) | QGPU_VF_TEX(3);
    }
    return fmt;
}

/* Une entrée du descripteur : (code << 10) | ((composantes − 1) << 8) | mot.
 * Les codes sont les indices d'attribut d'entrée de GLEngine
 * (docs/re/descripteur-de-sommet.md §4) ; le code 6 plante, on ne le demande
 * jamais. Les décalages sont choisis pour reproduire EXACTEMENT l'ordre fixe
 * de DRAW_RAW : c'est ce qui rend la recopie inutile. */
#define DESC_ENT(code, off, nc) \
    ((unsigned short)(((code) << 10) | (((nc) - 1) << 8) | ((off) & 0xff)))

/* (Re)construit le descripteur pour l'état courant ; 1 s'il a changé. */
static int geom_publish(PCtx *p, unsigned long fmt)
{
    /* lot 2 : fmt = geom_format(p), calculé une fois par le dispatch */
    /* P6 : NEUF entrées sont possibles (position, normale, couleur,
       secondaire, brouillard, tex0–3) et le tableau en tenait huit — deux
       octets de pile écrasés, juste sur `off`, `n` et `u`, qui servent après.
       Atteignable avec COLOR_SUM + coordonnée de brouillard + texgen sans
       éclairage + 4 unités, ou POMPPC_GL_GEOM=2. */
    /* Finding 9 (relecture du 29/09) : position + normale, couleur,
       secondaire, brouillard + QGPU_MAX_UNITS (8 depuis la v17) coordonnées
       + 15 génériques = 28 entrées ; le tableau en tenait 26 (4 octets de
       pile écrasés). p->desc (64 octets) en tient 30. Un tel sommet dépasse
       GLD_VERTEX_SIZE : pomppc_geom_dispatch le refuse avant d'arriver ici. */
    unsigned short ent[5 + QGPU_MAX_UNITS + QGPU_VF_GEN_MAX - 1];
    unsigned long off = 0;
    int n = 0, u;

    /* v16 : sous programme, la position vient du GÉNÉRIQUE 0 (code 16)
       quand c'est lui qui est actif — le code 0 lirait le pointeur résolu
       périmé du tableau conventionnel désactivé (Colin McRae en course,
       géométrie éclatée ; cf. geom_format). */
    int pos_code = 0;
    if (G.prog && p->vp_on) {
        unsigned char *g = gls(p);
        unsigned char *V = g ? (unsigned char *)GLD_U32(g, GS_VAO) : 0;
        if (V && !(GLD_U32(V, VA_EN_LO) & (1UL << 16)) && (GLD_U32(V, VA_EN_HI) & 1UL))
            pos_code = 16;
    }
    /* Republier n'a de sens que si le format ou le code de position change,
       OU si GLEngine n'a pas encore notre descripteur (cfg+0x11c remis à zéro
       à la création). */
    if (fmt == p->geom_fmt && pos_code == p->desc_pos_code &&
        GLD_U32(p->cfg, 0x11c) == (unsigned long)p->desc)
        return 0;
    ent[n++] = DESC_ENT(pos_code, off, 4); off += 4;          /* position */
    p->desc_pos_code = pos_code;
    if (fmt & QGPU_VF_NORMAL) { ent[n++] = DESC_ENT(1, off, 3); off += 3; }
    if (fmt & QGPU_VF_COLOR)  { ent[n++] = DESC_ENT(2, off, 4); off += 4; }
    if (fmt & QGPU_VF_SEC_COLOR) { ent[n++] = DESC_ENT(4, off, 3); off += 3; }
    if (fmt & QGPU_VF_FOG)    { ent[n++] = DESC_ENT(3, off, 1); off += 1; }
    for (u = 0; u < QGPU_MAX_UNITS; u++)
        if (fmt & QGPU_VF_TEX(u)) { ent[n++] = DESC_ENT(8 + u, off, 4); off += 4; }
    /* v16 : attributs génériques, codes 16 + k, 4 composantes, après les
       coordonnées de texture — l'ordre fixe de DRAW_RAW */
    for (u = 1; u < QGPU_VF_GEN_MAX; u++)
        if (fmt & QGPU_VF_GEN(u)) { ent[n++] = DESC_ENT(16 + u, off, 4); off += 4; }
    memset(p->desc, 0, sizeof(p->desc));
    ((unsigned char *)p->desc)[0] = (unsigned char)n;
    ((unsigned char *)p->desc)[2] = (unsigned char)off;       /* pas, en mots */
    for (u = 0; u < n; u++)
        ((unsigned short *)p->desc)[2 + u] = ent[u];
    p->geom_fmt = fmt;
    p->geom_words = off;
    GLD_U32(p->cfg, 0x11c) = (unsigned long)p->desc;
    return 1;
}

/* ─────────────────── l'état géométrique, et seulement ce qui change ─────────────────── */

/* Un flottant que le cœur acceptera : il refuse NaN, infini et |v| >= 1e9, et
 * une seule clé fautive ferait rejeter toute la soumission. */
static unsigned long safe_f(float v, float def)
{
    return fbits((v > -1e9f && v < 1e9f) ? v : def);
}

static void compute_geom_state(PCtx *p, unsigned long *v)
{
    unsigned char *g = gls(p);
    unsigned long cf = U16(g, GS_COLORMAT_FACE), cm = U16(g, GS_COLORMAT_MODE);
    unsigned long cull = U16(g, GS_CULL_MODE), fog = U16(g, GS_FOG_MODE);
    float dens = GLD_F32(g, GS_FOG_DENSITY);

    v[QGPU_SK_LIGHTING] = GLD_U8(g, GS_LIGHTING) != 0;
    v[QGPU_SK_NORMALIZE] = GLD_U8(g, GS_NORMALIZE) != 0;
    v[QGPU_SK_RESCALE_NORMAL] = GLD_U8(g, GS_RESCALE_NORMAL) != 0;
    v[QGPU_SK_SHADE_MODEL] = GLD_U32(g, GS_SHADE_MODEL) == GL_FLAT ? 0x1D00 : 0x1D01;
    v[QGPU_SK_CULL_FACE] = GLD_U8(g, GS_CULL_FACE) != 0;
    v[QGPU_SK_CULL_MODE] = (cull == 0x0404 || cull == 0x0405 || cull == 0x0408) ? cull : 0x0405;
    v[QGPU_SK_FRONT_FACE] = U16(g, GS_FRONT_FACE) == 0x0900 ? 0x0900 : 0x0901;
    /* v16 : programmes ARB — la clé ne vaut 1 que si l'hôte a le programme
       (prog_state au dispatch, prog_sync au lot : un texte refusé sort du
       domaine avant d'arriver ici). */
    state_progs(p, v);
    /* P17 — ces trois sondes étaient relues par getenv à CHAQUE LOT DE DESSIN.
       Le getenv de Darwin 8 balaie `environ` avec strncmp : ≈ 250 000 strncmp
       par image sur le G4 émulé, pour trois sondes éteintes. Toutes les autres
       sondes du fichier sont derrière un static ; celles-ci le sont désormais
       aussi. (C'est aussi la moitié de F3 : plus de getenv par lot, donc plus
       de lecture d'`environ` pendant qu'un autre fil le réalloue.) */
    {
        static int probes = -1;         /* bit 0 NOCULL, bit 1 FLIPFACE */
        static int glyph;               /* 0 aucun, 1 armé, 2 stencil seul */
        if (probes < 0) {
            const char *gt = getenv("POMPPC_GL_GLYPHTEST");
            glyph = gt ? ((*gt == '2') ? 2 : 1) : 0;
            probes = (getenv("POMPPC_GL_NOCULL") ? 1 : 0) |
                     (getenv("POMPPC_GL_FLIPFACE") ? 2 : 0);
        }
        /* Sondes : POMPPC_GL_NOCULL coupe l'élimination, POMPPC_GL_FLIPFACE
           retourne le sens des faces. */
        if (probes & 1)
            v[QGPU_SK_CULL_FACE] = 0;
        if (probes & 2)
            v[QGPU_SK_FRONT_FACE] = v[QGPU_SK_FRONT_FACE] == 0x0900 ? 0x0901 : 0x0900;
    /* POMPPC_GL_GLYPHTEST : rendre inratables les lots faits comme le texte des
       menus (mélange + test alpha + éclairage). S'ils atteignent l'écran, on
       verra des rectangles opaques à la place des lettres. La valeur 2 ne coupe
       que le test de stencil, dont le tampon hôte peut ne pas valoir le nôtre. */
        if (glyph == 2) {
            v[QGPU_SK_STENCIL_TEST] = 0;
            v[QGPU_SK_STENCIL_FUNC] = 0x0207;
            v[QGPU_SK_STENCIL_VALUE_MASK] = 0xFF;
        } else if (glyph == 1 && GLD_U8(g, GS_ALPHA_TEST) && GLD_U8(g, GS_BLEND) &&
                   GLD_U8(g, GS_LIGHTING)) {
            v[QGPU_SK_ALPHA_TEST] = 0;
            v[QGPU_SK_ALPHA_FUNC] = 0x0207;
            v[QGPU_SK_ALPHA_REF] = 0;
            v[QGPU_SK_BLEND] = 0;
            v[QGPU_SK_LIGHTING] = 0;
        }
    }
    v[QGPU_SK_COLOR_MATERIAL] = GLD_U8(g, GS_COLOR_MATERIAL) != 0;
    v[QGPU_SK_COLOR_MAT_FACE] = (cf == 0x0404 || cf == 0x0405 || cf == 0x0408) ? cf : 0x0408;
    v[QGPU_SK_COLOR_MAT_MODE] =
        (cm == 0x1600 || cm == 0x1200 || cm == 0x1201 || cm == 0x1202 || cm == 0x1602)
        ? cm : 0x1602;
    v[QGPU_SK_LOCAL_VIEWER] = GLD_U8(g, GS_LOCAL_VIEWER) != 0;
    v[QGPU_SK_TWO_SIDE] = GLD_U8(g, GS_TWO_SIDE) != 0;
    v[QGPU_SK_COLOR_CONTROL] = U16(g, GS_COLOR_CONTROL) == 0x81FA ? 0x81FA : 0x81F9;
    /* Brouillard : l'hôte le calcule pour DRAW_RAW, par fragment. Les opcodes de
       dessin v1–v6 ignorent ce mode et gardent le facteur par sommet que
       GLEngine leur donne — les deux chemins peuvent donc cohabiter dans la
       même image sans que l'un dérègle l'autre. */
    v[QGPU_SK_FOG_MODE] = (fog == 0x0800 || fog == 0x0801 || fog == 0x2601)
                          ? fog : QGPU_FOG_VERTEX;
    v[QGPU_SK_FOG_DENSITY] = fbits(dens >= 0.0f && dens < 1e9f ? dens : 1.0f);
    v[QGPU_SK_FOG_START] = safe_f(GLD_F32(g, GS_FOG_START), 0.0f);
    v[QGPU_SK_FOG_END] = safe_f(GLD_F32(g, GS_FOG_END), 1.0f);
}

/* Le seuil de spot est rangé par GLEngine en COSINUS (< 0 = pas un spot) ;
 * le protocole veut l'ANGLE en degrés, 0..90 ou exactement 180. */
static float spot_cutoff_deg(float c)
{
    double a;
    if (!(c >= 0.0f))
        return 180.0f;
    if (c > 1.0f)
        c = 1.0f;
    a = acos((double)c) * (180.0 / 3.14159265358979323846);
    if (a < 0.0)
        a = 0.0;
    if (a > 90.0)
        a = 90.0;
    return (float)a;
}

/* 21/10 (POMPPC_GL_MTXDIRTY, docs/d3-plugin-x86.md §10) : faut-il comparer
 * le bloc que garde `bit` ? Sans le levier, ou avant le premier envoi (ou
 * après une remise à zéro des miroirs) : toujours. Sinon, seulement si un
 * dispatch a signalé ce changement depuis la dernière comparaison — GLEngine
 * pose le bit du mot +0x08 à chaque glLoadMatrix, glMultMatrix, glPopMatrix,
 * glViewport… avant le dessin qui le suit. Une comparaison faite laisse le
 * cache égal à l'état courant : tant qu'aucun bit n'arrive, elle redirait
 * « inchangé ». Sous MTXDIRTY=2 la comparaison a lieu quand même, et un
 * changement non signalé est compté (n_md_chk_diff) puis envoyé. */
HOT int md_want(PCtx *p, unsigned long dirty)
{
    if (!G.mtxdirty || !p->g_sent || dirty) {
        G.n_md_cmp += G.mtxdirty != 0;
        return 1;
    }
    G.n_md_skip++;
    return 0;
}

static int md_changed(PCtx *p, int want, const void *src, void *cache, unsigned long n)
{
    int c;
    if (want)
        return changed(p, src, cache, n);
    if (G.mtxdirty < 2)
        return 0;
    c = changed(p, src, cache, n);      /* contrôle */
    if (c)
        G.n_md_chk_diff++;
    return c;
}

static void geom_send_matrices(PCtx *p, unsigned long fmt)
{
    unsigned char *g = gls(p);
    unsigned long a[QGPU_LEN_SET_MATRIX - 1];
    int u, w;

    /* Comparer les 64 octets de la matrice coûte moins que d'exploiter le
       masque « matrice modifiée » (GS+0x4d48), qui ne dit rien des matrices de
       texture d'une unité qui vient de s'allumer. (21/10 : MTXDIRTY suit, lui,
       les bits du bloc de changements, par unité pour les textures.) */
    w = md_want(p, p->md_bits & MD_MODELVIEW);
    if (md_changed(p, w, g + GS_MAT_MODELVIEW, p->c_mtx[QGPU_MTX_MODELVIEW], 64)) {
        a[0] = QGPU_MTX_MODELVIEW;
        put_f(a + 1, (const float *)(g + GS_MAT_MODELVIEW), 16);
        send_cmd(p, QGPU_OP_SET_MATRIX, QGPU_LEN_SET_MATRIX, a);
    }
    w = md_want(p, p->md_bits & MD_PROJ);
    if (md_changed(p, w, g + GS_MAT_PROJ, p->c_mtx[QGPU_MTX_PROJECTION], 64)) {
        a[0] = QGPU_MTX_PROJECTION;
        put_f(a + 1, (const float *)(g + GS_MAT_PROJ), 16);
        send_cmd(p, QGPU_OP_SET_MATRIX, QGPU_LEN_SET_MATRIX, a);
    }
    for (u = 0; u < QGPU_MAX_UNITS; u++) {
        /* v21 : un shader de sommets GLSL lit gl_TextureMatrix[u] sans texture */
        if (!(fmt & QGPU_VF_TEX(u)) && !(p->glsl_on && p->vp_on))
            continue;
        w = md_want(p, p->md_tex & (1UL << u));
        p->md_tex &= ~(1UL << u);
        if (!md_changed(p, w, g + GS_MAT_TEXTURE(u), p->c_mtx[QGPU_MTX_TEXTURE0 + u], 64))
            continue;
        a[0] = QGPU_MTX_TEXTURE0 + u;
        put_f(a + 1, (const float *)(g + GS_MAT_TEXTURE(u)), 16);
        send_cmd(p, QGPU_OP_SET_MATRIX, QGPU_LEN_SET_MATRIX, a);
    }
}

static int bd_in(void);

static void geom_send_lights(PCtx *p)
{
    unsigned char *g = gls(p);
    unsigned long mask = GLD_U32(g, GS_LIGHT_MASK);
    unsigned long a[QGPU_LEN_SET_LIGHT - 1];
    unsigned long m[QGPU_LEN_SET_MATERIAL - 1];
    int i, f, remask = !p->g_sent || mask != p->c_lmask;
    /* 22/10 (POMPPC_GL_LIGHTDIRTY, docs/plugin-allegement.md §3) : les 0x60
       octets d'une lumière ne changent que par glLight (ou une restauration :
       glPopAttrib, qui pose tout le bloc), que GLEngine signale au dispatch
       qui précède le dessin — bit 2 + 2i (paramètres) ou 3 + 2i (allumage)
       de +0x0c pour la lumière i, LD_LIGHTS ; la position et la direction y
       sont déjà en coordonnées œil (fixées au glLight, pas recalculées quand
       la modèle-vue bouge). Sans bit depuis sa dernière comparaison, le
       cache c_light[i] est égal à l'état : la comparaison redirait
       « inchangé ». Tout à comparer après invalidate_mirrors_from (g_sent,
       md_light) et avant le premier envoi. Les matériaux (que
       GL_COLOR_MATERIAL réécrit au glColor, sans dispatch), le masque des
       lumières allumées et le modèle d'éclairage restent comparés à chaque
       fois. LIGHTDIRTY=2 : comparées toujours, un changement non signalé est
       compté puis envoyé. */
    unsigned long lw = 0xffUL;          /* lumières à comparer (bit i) */
    float v;

    if (G.lightdirty) {
        if (p->g_sent)
            lw = p->md_light;
        p->md_light = 0;
    }
    p->c_lmask = mask;
    /* [i, actif, ambiante4, diffuse4, spéculaire4, position4, spot3, exposant,
       coupure, atténuations3] — 26 mots, la plus longue commande du protocole. */
    for (i = 0; i < QGPU_MAX_LIGHTS; i++) {
        const unsigned char *l = g + GS_LIGHT(i);
        int on = (mask >> i) & 1;
        int want = (lw >> i) & 1;
        int moved;
        if (G.lightdirty) {
            if (want)
                G.n_ld_cmp++;
            else
                G.n_ld_skip++;
        }
        moved = (want || G.lightdirty >= 2) ? changed(p, l, p->c_light[i], 0x60) : 0;
        if (moved && !want) {
            G.n_ld_chk_diff++;          /* contrôle : glLight non signalé */
            if (G.bd_on && bd_in()) {   /* relevé R4 : entrelacé avec les blocs */
                fprintf(stderr, "LIGHTDIRTY lumière %d changée sans bit\n", i);
                fflush(stderr);
            }
        }
        if (!moved && !remask)
            continue;
        if (!on && !remask && !p->glsl_on)
            continue;                   /* éteinte et déjà éteinte sur le device (v21 : un
                                           programme GLSL lit gl_LightSource même éteinte) */
        a[0] = (unsigned long)i;
        a[1] = (unsigned long)on;
        put_f(a + 2, (const float *)(l + LT_AMBIENT), 4);
        put_f(a + 6, (const float *)(l + LT_DIFFUSE), 4);
        put_f(a + 10, (const float *)(l + LT_SPECULAR), 4);
        /* Position et direction de spot sont DÉJÀ en coordonnées œil (GLEngine
           les y met au moment de glLight) et le protocole les attend ainsi :
           on recopie, on ne retransforme pas. */
        put_f(a + 14, (const float *)(l + LT_POSITION), 4);
        put_f(a + 18, (const float *)(l + LT_SPOT_DIR), 3);
        v = GLD_F32(l, LT_SPOT_EXP);
        if (!(v >= 0.0f)) v = 0.0f;
        if (v > 128.0f) v = 128.0f;
        a[21] = fbits(v);
        a[22] = fbits(spot_cutoff_deg(GLD_F32(l, LT_SPOT_COS)));
        v = GLD_F32(l, LT_ATT_CONST);  a[23] = fbits(v >= 0.0f && v < 1e9f ? v : 1.0f);
        v = GLD_F32(l, LT_ATT_LINEAR); a[24] = fbits(v >= 0.0f && v < 1e9f ? v : 0.0f);
        v = GLD_F32(l, LT_ATT_QUAD);   a[25] = fbits(v >= 0.0f && v < 1e9f ? v : 0.0f);
        send_cmd(p, QGPU_OP_SET_LIGHT, QGPU_LEN_SET_LIGHT, a);
    }
    /* GL_COLOR_MATERIAL : GLEngine a DÉJÀ écrasé les composantes suivies avec la
       couleur courante dans l'objet matériau (docs/re/etat-tcl.md §2.1). On lit
       donc l'objet tel quel, et la clé QGPU_SK_COLOR_MATERIAL dit à l'hôte de
       refaire le suivi par sommet. */
    for (f = 0; f < 2; f++) {
        const unsigned char *mt = g + (f ? GS_MATERIAL_BACK : GS_MATERIAL_FRONT);
        if (!changed(p, mt, p->c_mat[f], 0x44))
            continue;
        m[0] = f ? 0x0405UL : 0x0404UL; /* GL_BACK / GL_FRONT */
        put_f(m + 1, (const float *)(mt + MT_AMBIENT), 4);
        put_f(m + 5, (const float *)(mt + MT_DIFFUSE), 4);
        put_f(m + 9, (const float *)(mt + MT_SPECULAR), 4);
        put_f(m + 13, (const float *)(mt + MT_EMISSION), 4);
        v = GLD_F32(mt, MT_SHININESS);
        if (!(v >= 0.0f)) v = 0.0f;
        if (v > 128.0f) v = 128.0f;
        m[17] = fbits(v);
        send_cmd(p, QGPU_OP_SET_MATERIAL, QGPU_LEN_SET_MATERIAL, m);
    }
    if (changed(p, g + GS_SCENE_AMBIENT, p->c_lm, 16)) {
        unsigned long lm[QGPU_LEN_SET_LIGHT_MODEL - 1];
        put_f(lm, (const float *)(g + GS_SCENE_AMBIENT), 4);
        send_cmd(p, QGPU_OP_SET_LIGHT_MODEL, QGPU_LEN_SET_LIGHT_MODEL, lm);
    }
}

static void geom_send_texgen(PCtx *p, unsigned long fmt)
{
    unsigned char *g = gls(p);
    unsigned long a[QGPU_LEN_SET_TEXGEN - 1];
    int u, c;

    for (u = 0; u < QGPU_MAX_UNITS; u++) {
        const unsigned char *tg = g + GS_TEXGEN(u);
        int on;
        if (!(fmt & QGPU_VF_TEX(u)))
            continue;
        /* Le cas de loin le plus courant est « aucune coordonnée engendrée, et
           rien à défaire sur le device » : quatre octets lus au lieu de cent
           quarante-huit comparés, et cela mille fois par image. */
        on = GLD_U8(tg, TG_ENABLE) | GLD_U8(tg, TG_ENABLE + 1) |
             GLD_U8(tg, TG_ENABLE + 2) | GLD_U8(tg, TG_ENABLE + 3);
        if (!on && !p->c_tg_on[u])
            continue;
        /* Le bloc d'une unité (0x94 octets) porte les modes, les deux plans et
           les quatre activations : un seul memcmp couvre les quatre coordonnées. */
        if (!changed(p, tg, p->c_tg[u], 0x94))
            continue;
        p->c_tg_on[u] = on != 0;
        for (c = 0; c < 4; c++) {
            const unsigned char *co = tg + TG_COORD(c);
            unsigned long mode = U16(co, TG_MODE);
            int on = GLD_U8(tg, TG_ENABLE + c) != 0;
            /* Le cœur refuse SPHERE_MAP hors de S,T et NORMAL/REFLECTION_MAP sur
               Q : un état impossible en GL, mais une soumission refusée ferait
               perdre toute l'image. On retombe sur EYE_LINEAR. */
            if (mode != 0x2400 && mode != 0x2401 && mode != 0x2402 &&
                mode != 0x8511 && mode != 0x8512)
                mode = 0x2400;
            if ((mode == 0x2402 && c > 1) || ((mode == 0x8511 || mode == 0x8512) && c > 2))
                mode = 0x2400;
            a[0] = u; a[1] = c; a[2] = on; a[3] = mode;
            put_f(a + 4, (const float *)(co + TG_OBJ_PLANE), 4);
            /* le plan œil est déjà transformé par GLEngine : recopie */
            put_f(a + 8, (const float *)(co + TG_EYE_PLANE), 4);
            send_cmd(p, QGPU_OP_SET_TEXGEN, QGPU_LEN_SET_TEXGEN, a);
        }
    }
}

static void geom_send_clip(PCtx *p)
{
    unsigned char *g = gls(p);
    unsigned long mask;
    unsigned long a[QGPU_LEN_SET_CLIP_PLANE - 1];
    int i;

    /* Rien de découpé, rien à défaire : quatre octets lus, pas cent comparés.
       C'est le cas de presque toutes les images, et on passe ici mille fois. */
    if (p->g_sent && !GLD_U32(g, GS_CLIP_MASK) && !p->c_clip[0])
        return;
    /* masque et six plans sont contigus (0x3e28 puis 0x3e2c) : un seul memcmp */
    if (!changed(p, g + GS_CLIP_MASK, p->c_clip, 4 + QGPU_MAX_CLIP_PLANES * 16))
        return;
    mask = GLD_U32(g, GS_CLIP_MASK);
    for (i = 0; i < QGPU_MAX_CLIP_PLANES; i++) {
        a[0] = i;
        a[1] = (mask >> i) & 1;
        put_f(a + 2, (const float *)(g + GS_CLIP_PLANE(i)), 4);
        send_cmd(p, QGPU_OP_SET_CLIP_PLANE, QGPU_LEN_SET_CLIP_PLANE, a);
    }
}

/* Les attributs que le format de sommet n'emporte pas : l'hôte prend la valeur
 * courante, exactement comme glColor / glNormal hors glBegin. Elles vivent
 * AVANT le bloc d'état (gctx + x), docs/re/etat-tcl.md §2.2. */
static void geom_send_current(PCtx *p, unsigned long fmt)
{
    unsigned char *g = gls(p);
    unsigned long a[QGPU_LEN_SET_CURRENT - 1];

    memset(a, 0, sizeof(a));
    if (!(fmt & QGPU_VF_COLOR) && changed(p, g + GS_CUR_COLOR, p->c_cur[0], 16)) {
        a[0] = QGPU_CUR_COLOR;
        p->nat_cur_ok &= ~(1UL << QGPU_CUR_COLOR);      /* v18 */
        put_f(a + 1, (const float *)(g + GS_CUR_COLOR), 4);
        send_cmd(p, QGPU_OP_SET_CURRENT, QGPU_LEN_SET_CURRENT, a);
    }
    if (!(fmt & QGPU_VF_NORMAL) && changed(p, g + GS_CUR_NORMAL, p->c_cur[1], 12)) {
        a[0] = QGPU_CUR_NORMAL;
        p->nat_cur_ok &= ~(1UL << QGPU_CUR_NORMAL);
        put_f(a + 1, (const float *)(g + GS_CUR_NORMAL), 3);
        a[4] = 0;
        send_cmd(p, QGPU_OP_SET_CURRENT, QGPU_LEN_SET_CURRENT, a);
    }
    /* La couleur secondaire n'est jamais portée par le sommet : la mettre dans
       le format ferait allumer GL_COLOR_SUM sur l'hôte, ce que l'état GL ne dit
       pas. Elle passe donc toujours en valeur courante. (Sous programme de
       sommets qui lit vertex.color.secondary, elle est portée depuis le
       07/10 — geom_format ; la clé QGPU_SK_COLOR_SUM suit l'état GL, pas le
       format — et la valeur courante envoyée ici ne sert pas.) */
    if (changed(p, g + GS_CUR_SECCOLOR, p->c_cur[2], 12)) {
        a[0] = QGPU_CUR_SEC_COLOR;
        p->nat_cur_ok &= ~(1UL << QGPU_CUR_SEC_COLOR);
        put_f(a + 1, (const float *)(g + GS_CUR_SECCOLOR), 3);
        a[4] = 0;
        send_cmd(p, QGPU_OP_SET_CURRENT, QGPU_LEN_SET_CURRENT, a);
    }
    if (!(fmt & QGPU_VF_FOG) && changed(p, g + GS_CUR_FOGCOORD, p->c_cur[3], 4)) {
        a[0] = QGPU_CUR_FOG;
        p->nat_cur_ok &= ~(1UL << QGPU_CUR_FOG);
        put_f(a + 1, (const float *)(g + GS_CUR_FOGCOORD), 1);
        a[2] = a[3] = a[4] = 0;
        send_cmd(p, QGPU_OP_SET_CURRENT, QGPU_LEN_SET_CURRENT, a);
    }
    /* Les coordonnées de texture, elles, sont TOUJOURS dans le format dès que
       l'unité porte une texture : l'hôte n'a jamais à prendre leur valeur
       courante. (Une unité sans texture est coupée, il ne s'y passe rien.)
       v21 : sauf sous un shader de sommets GLSL, qui lit gl_MultiTexCoord<u>
       sans tableau — la valeur courante. 07/10 : sous programme ARB aussi
       (vertex.texcoord[u] sans tableau, filtre par tableau actif quand le
       texte est inconnu ; gltest vpimm (c) avant correction : texel (0,0)). */
    if (p->vp_on && p->vp_rec) {
        int u;
        for (u = 0; u < QGPU_MAX_UNITS; u++) {
            if (!(p->vp_rec->vp_need & VPN_TEX(u)) || (fmt & QGPU_VF_TEX(u)))
                continue;
            if (!changed(p, g + GS_CUR_TEXCOORD(u), p->c_curtex[u], 16))
                continue;
            a[0] = QGPU_CUR_TEXCOORD0 + u;
            p->nat_cur_ok &= ~(1UL << (QGPU_CUR_TEXCOORD0 + u));
            put_f(a + 1, (const float *)(g + GS_CUR_TEXCOORD(u)), 4);
            send_cmd(p, QGPU_OP_SET_CURRENT, QGPU_LEN_SET_CURRENT, a);
        }
    }
}

static void geom_send_viewport(PCtx *p)
{
    unsigned char *g = gls(p);
    unsigned long a[QGPU_LEN_VIEWPORT - 1];
    unsigned long d[QGPU_LEN_DEPTH_RANGE - 1];
    int w = md_want(p, p->md_bits & MD_VIEWPORT);   /* 21/10 : MTXDIRTY */

    /* GS+0x1840 est le viewport GL tel quel : origine en BAS à gauche, ce que
       DRAW_RAW attend (la couture avec le repère de surface est faite par
       l'hôte, protocole v7 §1). */
    if (md_changed(p, w, g + GS_VIEWPORT, p->c_vp, 16)) {
        a[0] = (unsigned long)(I32(g, GS_VIEWPORT) + (p->ws_rgn ? p->ws_ox : 0));
        a[1] = (unsigned long)(I32(g, GS_VIEWPORT + 4) + (p->ws_rgn ? p->ws_oy : 0));
        a[2] = (unsigned long)I32(g, GS_VIEWPORT + 8);
        a[3] = (unsigned long)I32(g, GS_VIEWPORT + 12);
        if ((long)a[2] < 0) a[2] = 0;
        if ((long)a[3] < 0) a[3] = 0;
        send_cmd(p, QGPU_OP_VIEWPORT, QGPU_LEN_VIEWPORT, a);
    }
    if (md_changed(p, w, g + GS_DEPTH_NEAR_F, p->c_dr, 8)) {
        d[0] = fbits(clamp01(GLD_F32(g, GS_DEPTH_NEAR_F)));
        d[1] = fbits(clamp01(GLD_F32(g, GS_DEPTH_NEAR_F + 4)));
        send_cmd(p, QGPU_OP_DEPTH_RANGE, QGPU_LEN_DEPTH_RANGE, d);
    }
}

/* Tout l'état géométrique, en n'envoyant que ce qui a changé. */
static void geom_send_all(PCtx *p, unsigned long fmt)
{
    geom_send_viewport(p);
    geom_send_matrices(p, fmt);
    if (GLD_U8(gls(p), GS_LIGHTING) || p->glsl_on)     /* v21 : gl_LightSource */
        geom_send_lights(p);
    geom_send_texgen(p, fmt);
    geom_send_clip(p);
    geom_send_current(p, fmt);
    p->g_sent = 1;
    p->md_bits = 0;                     /* 21/10 : fenêtre, projection, modèle-vue comparées */
}

/* ─────────────────────── les deux procédures de GLEngine ─────────────────────── */

/* Combien de sommets peut-on offrir pour un pas de `words` mots ?
 * Plus on en offre, plus GLEngine groupe : la scène « lit » passe de lots de
 * 192 (son ancien plafond, imposé par le tampon du pilote Rage 128) à un lot
 * par glBegin. POMPPC_GL_GEOM_SLOTS force un petit plafond : c'est ce qui a
 * servi à établir comment GLEngine coupe une bande de 1000 sommets. */
static unsigned long geom_slots(unsigned long words)
{
    static long cap = -1;
    unsigned long avail = VTX_LIMIT - (VTX_OFF + G.vtx);
    unsigned long n = avail / (words * 4);
    unsigned long ni;
    if (cap < 0) {
        const char *e = getenv("POMPPC_GL_GEOM_SLOTS");
        cap = (e && *e) ? atol(e) : GEOM_MAX_SLOTS;
        if (cap < 4 || cap > GEOM_MAX_SLOTS)
            cap = GEOM_MAX_SLOTS;
    }
    /* La fusion peut écrire jusqu'à 3 indices par sommet (ruban, éventail,
       polygone) : on n'offre jamais plus de sommets que la zone d'indices ne
       peut en suivre, sinon un lot arriverait sans pouvoir être fusionné —
       et le vidage se déciderait APRÈS que GLEngine a commencé à écrire. */
    ni = (IDX_SIZE - G.idx) / 6;
    if (n > ni)
        n = ni;
    return n > (unsigned long)cap ? (unsigned long)cap : n;
}

/* +0x50 BeginPrimitiveBuffer(ctx, mode, &n) -> tampon où écrire les sommets.
 * Rendre 0 est INTERDIT (GLEngine écrirait à l'adresse nulle) : quand on doit
 * refuser, on rend un tampon de secours et on jette la primitive. */
/* Lot 11 (23/09/2026) — sonde « arme noire » d'UT2004 : aux trois premiers
   dessins dont l'unité 0 porte une carte de cube avec au moins trois unités
   actives, vider dans note.txt les blocs d'unité BRUTS de GLEngine (0x7c
   octets chacun), la table des textures liées du contexte (cible et niveau 0
   de chaque objet, identifiant hôte), le bloc texgen de chaque unité, et ce
   que le plugin en a résolu. C'est ce qui départage « sources du combineur
   mal lues » et « textures échangées entre unités » (docs/re/ut2004-arme-
   noire.md §3). POMPPC_GL_CUBEPROBE=0 coupe la sonde. */
static void note_hex(const char *tag, const unsigned char *b, unsigned long n)
{
    unsigned long i;
    char line[3 * 16 + 1];
    for (i = 0; i < n; i += 16) {
        unsigned long j, m = n - i < 16 ? n - i : 16;
        for (j = 0; j < m; j++)
            sprintf(line + 3 * j, "%02x ", b[i + j]);
        line[3 * m] = 0;
        gl_note("   %s+%03lx: %s\n", tag, i, line);
    }
}
static void cube_probe(PCtx *p, const TexInfo *ti, const char *where)
{
    static int shots = 0, on = -1;
    unsigned char *g = gls(p);
    unsigned long units;
    int u, k, n = 0;
    if (on < 0) {
        const char *e = getenv("POMPPC_GL_CUBEPROBE");
        on = !(e && *e == '0');
    }
    if (!on || shots >= 3 || !g || !p->ctx)
        return;
    {   /* armée par le même fichier que le vidage déclenché : la scène voulue
           (arme en main) est à l'écran quand il apparaît */
        if (dump_trigger() == 0)
            return;
    }
    {
        int cube = 0;
        for (u = 0; u < GL_MAX_TEXUNITS; u++) {
            unsigned long m = GLD_U32(g, GS_TEXUNIT0 + u * GS_TEXUNIT_SIZE + TU_ENABLE) & 0x1f;
            if (m)
                n++;
            if (m & 1)
                cube = 1;
        }
        if (!cube || n < 2)
            return;
    }
    shots++;
    units = GLD_U32(p->ctx, CTX_TEXUNITS);
    gl_note("SONDE-CUBE (%s) image %lu : %d unites actives, table %08lx, cube %d xbar %d\n",
            where, G.n_frames, n, units, G.cube, G.xbar);
    for (u = 0; u < 4; u++) {
        unsigned char *us = g + GS_TEXUNIT0 + u * GS_TEXUNIT_SIZE;
        char tag[16];
        gl_note(" unite %d : enable %02lx env %04lx comb rgb %04lx a %04lx | src rgb %04lx %04lx %04lx"
                " a %04lx %04lx %04lx | op rgb %04lx %04lx %04lx a %04lx %04lx %04lx | scale %g %g\n",
                u, GLD_U32(us, TU_ENABLE), (unsigned long)U16(us, TU_ENV_MODE),
                (unsigned long)U16(us, TU_COMBINE_RGB), (unsigned long)U16(us, TU_COMBINE_A),
                (unsigned long)U16(us, TU_SRC0_RGB), (unsigned long)U16(us, TU_SRC0_RGB + 2),
                (unsigned long)U16(us, TU_SRC0_RGB + 4),
                (unsigned long)U16(us, TU_SRC0_A), (unsigned long)U16(us, TU_SRC0_A + 2),
                (unsigned long)U16(us, TU_SRC0_A + 4),
                (unsigned long)U16(us, TU_OP0_RGB), (unsigned long)U16(us, TU_OP0_RGB + 2),
                (unsigned long)U16(us, TU_OP0_RGB + 4),
                (unsigned long)U16(us, TU_OP0_A), (unsigned long)U16(us, TU_OP0_A + 2),
                (unsigned long)U16(us, TU_OP0_A + 4),
                (double)GLD_F32(us, TU_RGB_SCALE), (double)GLD_F32(us, TU_ALPHA_SCALE));
        sprintf(tag, "u%d", u);
        note_hex(tag, us, GS_TEXUNIT_SIZE);
        for (k = 0; k < 5 && units; k++) {
            unsigned char *dt = (unsigned char *)GLD_U32(units, u * 0x14 + k * 4);
            unsigned char *prm, *lv;
            PTex *t;
            if (!dt)
                continue;
            prm = (unsigned char *)GLD_U32(dt, DT_PARAMS);
            lv = dt + DT_LEVEL0;
            t = find_tex(dt);
            gl_note("   empl %d : dt %08lx cible %d niv0 %dx%d fmt %04lx type %04lx base %04lx qtex %ld\n",
                    k, (unsigned long)dt, prm ? GLD_U8(prm, TP_TARGET) : -1,
                    (int)(short)U16(lv, LV_W), (int)(short)U16(lv, LV_H),
                    (unsigned long)U16(lv, LV_FORMAT), (unsigned long)U16(lv, LV_TYPE),
                    GLD_U32(dt, DT_BASE_FORMAT), t ? t->qtex : -2L);
        }
        sprintf(tag, "tg%d", u);
        note_hex(tag, g + GS_TEXGEN(u), 0x94);
        if (ti)
            gl_note("   resolu : qtex %ld env %04lx combine %08lx src %08lx\n",
                    ti->u[u].t ? ti->u[u].t->qtex : -1L, ti->u[u].env_mode,
                    ti->u[u].combine, ti->u[u].combine_src);
    }
}

/* 30/10 (QE) : draw_probe dans le WindowServer tant que /var/tmp/ws-probe
   existe (relu une fois par image) ; journal POMPPC_GL_NOTE, posé par
   /var/tmp/pomppc-env. */
static int ws_probe_on(void)
{
    static unsigned long seen = ~0UL;
    static int on;
    if (!pomppc_ws_process())
        return 0;
    if (seen != G.n_frames) {
        seen = G.n_frames;
        on = access("/var/tmp/ws-probe", F_OK) == 0;
    }
    return on;
}

/* Lot 11 : après le déclencheur du vidage (ou /var/tmp/ws-probe dans le
   WindowServer), une ligne par décision de texturage (≤ 600) — unités, textures hôte et tailles, environnement,
   combineur, mélange, éclairage — pour retrouver les dessins de l'arme. */
static void draw_probe(PCtx *p, const TexInfo *ti)
{
    static int lines;
    unsigned char *g = gls(p);
    char buf[600];
    int at = 0, u;
    if (dump_trigger() != 1 && !ws_probe_on())
        return;
    if (lines >= 600 || !g)
        return;
    lines++;
    at += snprintf(buf + at, sizeof(buf) - at, "DESSIN image %lu light %d blend %d %04x/%04x alpha %d %04x %g zone %d %ld,%ld :",
                   G.n_frames, GLD_U8(g, GS_LIGHTING) != 0, GLD_U8(g, GS_BLEND) != 0,
                   (unsigned)U16(g, GS_BLEND_SRC_RGB), (unsigned)U16(g, GS_BLEND_DST_RGB),
                   GLD_U8(g, GS_ALPHA_TEST) != 0, (unsigned)U16(g, GS_ALPHA_FUNC),
                   (double)*(const float *)(g + GS_ALPHA_REF), p->ws_rgn, p->ws_ox, p->ws_oy);
    for (u = 0; u < QGPU_MAX_UNITS && at < (int)sizeof(buf) - 80; u++) {
        unsigned char *us = g + GS_TEXUNIT0 + u * GS_TEXUNIT_SIZE;
        unsigned long m = GLD_U32(us, TU_ENABLE) & 0x1f;
        const PTex *t = ti->u[u].t;
        if (!m)
            continue;
        at += snprintf(buf + at, sizeof(buf) - at, " u%d[m%02lx tex %ld%s %dx%d env %04lx/%08lx cb %08lx src %08lx]",
                       u, m, t ? (t->remote ? t->remote_qtex : t->qtex) : -1L,
                       t && t->remote ? "(export)" : "",
                       t ? (int)(short)U16((unsigned char *)t->drvtex + DT_LEVEL0, LV_W) : 0,
                       t ? (int)(short)U16((unsigned char *)t->drvtex + DT_LEVEL0, LV_H) : 0,
                       ti->u[u].env_mode, ti->u[u].env_color, ti->u[u].combine, ti->u[u].combine_src);
    }
    gl_note("%s\n", buf);
}

/* ─────────── 22/10 : verdict du Begin repris (POMPPC_GL_BEGINVD) ───────────
 * docs/plugin-allegement.md §3. Marble Blast (mode immédiat) : geom_begin
 * faisait 21,9 % du fil du jeu, dont le verdict refait à CHAQUE glBegin —
 * geom_ok (rastérisation, étage de sommets, programmes, génériques, toutes
 * les unités), texture_ok (toutes les unités, hors de la mémoire des unités :
 * texturing_on, unit_drvtex, find_tex et upload_texture par unité) et
 * geom_format —, alors que le gldUpdateDispatch qui précède presque chaque
 * glBegin vient de le calculer (ou de le reprendre : liste blanche, verdict
 * par unité) et de le ranger dans le PCtx avec sa clé (vd_store, lot 2).
 *
 * Pourquoi c'est exact : le verdict ne lit que (a) l'état GL que GLEngine
 * signale par un gldUpdateDispatch avant tout dessin qui le suit — et ce
 * dispatch refait ou reprend le verdict rangé selon ce que son bloc a
 * changé (df_classify : neutre → gardé, unités seules → uv_take, sinon
 * complet) ; et (b) ce qui bouge SANS dispatch, que porte la clé
 * (vd_key_of) : l'image (mémoires « une fois par image » de
 * texture_uploadable et upload_texture), l'époque des textures (vd_epoch :
 * texture créée, détruite, modifiée, salie — un glTexImage ou un
 * glTexSubImage entre deux glBegin, l'atlas de police WC3 de P11 —,
 * téléversée, évincée, état hôte perdu), l'état du plugin et du contexte
 * (geom_lost, posé par un refus du Begin, en fait partie), le VAO et ses
 * masques, la table des unités, le drawable, l'étage de sommets et les
 * programmes. Clé identique, verdict ok : geom_ok et texture_ok rendraient
 * 1, avec les mêmes unités (le téléversement que texture_ok ferait est déjà
 * fait : une texture à retéléverser a fait avancer l'époque), et
 * geom_format le même format. C'est la reprise que geom_draw_client fait
 * depuis le lot 2 (contrôlée par VERDICTCHECK), appliquée au Begin. Une clé
 * changée, ou un verdict rangé « non », refont la voie complète, refus et
 * geom_lost compris. Ce qui suit le verdict (prog_sync, état, matrices,
 * courant) est inchangé, à deux allègements près, exacts eux aussi :
 *   — les unités coupées du verdict repris sont remises à zéro (bv_norm),
 *     une fois par verdict rangé : une unité au t nul n'a pas d'autre champ
 *     défini (texture_ok ne pose que t, uv_take garde ceux de l'unité
 *     d'avant) ; seuls tu_same / memcmp de send_state_blk les lisent (« même
 *     série que la dernière ? »), et les clés d'une unité coupée ne dépendent
 *     que de t (state_units, state_unit_one) — ces restes faisaient refaire
 *     pour rien des séries d'unités dont les clés sont déjà dans p->st
 *     (mbimm : 82 séries de 372 unités → 55 de 73) ;
 *   — sync_to_host n'est appelé que si la couleur ou la profondeur sont plus
 *     récentes chez l'invité : sinon il ne fait que lire l'heure deux fois
 *     (sous POMPPC_GL_STATS, 3 % de geom_begin dans Marble Blast).
 *
 * BEGINVD=2 : contrôle — la voie complète est toujours faite et c'est elle
 * qui sert ; quand la reprise aurait eu lieu, son résultat est comparé
 * (ok, format, unités : PTex, environnement, combinaison ; et le recalcul
 * ne doit avoir touché aucune texture). Ligne BEG de la note. */
static void vd_key_of(PCtx *p, unsigned long *k);

static int bv_same(PCtx *p)
{
    unsigned long vk[VKEY_WORDS];
    int i;
    if (!G.verdict || !p->vd_valid || !p->vd_ok)
        return 0;
    vd_key_of(p, vk);                   /* appelle prog_state, comme geom_ok */
    for (i = 0; i < VKEY_WORDS; i++)    /* = memcmp, sans l'appel par talon */
        if (vk[i] != p->vd_key[i])
            return 0;
    return 1;
}

static void bv_norm(PCtx *p)
{
    int u;
    if (p->vd_norm)
        return;
    for (u = 0; u < IMG_UNITS; u++)
        if (!p->vd_ti.u[u].t) {
            p->vd_ti.u[u].env_mode = p->vd_ti.u[u].env_color = 0;
            p->vd_ti.u[u].combine = p->vd_ti.u[u].combine_src = 0;
        }
    p->vd_norm = 1;
}

#define BV_TOLD 16
static void bv_check(PCtx *p, int ok, const TexInfo *ti, unsigned long fmt, int bumped)
{
    unsigned long du = 0;
    int u;
    static unsigned long told;
    G.n_bv_chk++;
    if (ok)
        for (u = 0; u < IMG_UNITS; u++) {
            const TexUnit *a = &ti->u[u], *b = &p->vd_ti.u[u];
            if (a->t != b->t || (a->t && (a->env_mode != b->env_mode ||
                                          a->env_color != b->env_color ||
                                          a->combine != b->combine ||
                                          a->combine_src != b->combine_src)))
                du |= 1UL << u;
        }
    if (ok && fmt == p->vd_fmt && !du && !bumped)
        return;
    G.n_bv_diff++;
    if (told++ < BV_TOLD)
        gl_note("BEG écart, image %lu : ok 1 -> %d, format %08lx -> %08lx, unités "
                "différentes 0x%04lx%s\n", G.n_frames, ok, p->vd_fmt, ok ? fmt : 0UL, du,
                bumped ? ", le recalcul a touché une texture" : "");
}

static void *geom_begin(void *ctx, short mode, unsigned long *n)
{
    PCtx *p;
    TexInfo ti;
    unsigned char *gc;
    unsigned long words, slots, ep0;
    int bv;

    if (pomppc_tracing())
        pomppc_log("  géométrie : Begin(mode %d, n %lu)\n", mode, n ? *n : 0);
    pthread_mutex_lock(&G.mu);
    stream_ready();                     /* F9 : G.vtx, G.hb, G.win relus après */
    p = find_ctx(ctx);
    if (G.count)                        /* lot 0 : un dessin Begin/End */
        cnt_draw(p, 1);
    /* F2 : on ne referme que NOTRE `pend`. Le poser à 0 globalement écrasait
       celui d'un autre contexte (autre fil), dont la place réservée n'était
       alors jamais rendue et dont le geom_end ne reconnaissait plus rien. */
    pend_close(p, 1);
    /* 22/10 (POMPPC_GL_BEGINVD, docs/plugin-allegement.md §3) : le verdict
       rangé (dispatch, ou dessin de tableaux qui l'a refait) vaut-il encore ?
       Même clé que la reprise du lot 2 au dessin de tableaux. */
    bv = p && G.beginvd ? bv_same(p) : 0;
    ep0 = vd_epoch;
    if (bv && G.beginvd == 1) {
        /* repris : ni geom_ok, ni texture_ok, ni geom_format (plus bas) */
        G.n_bv_take++;
        if (!ensure_surface(p)) {
            no(NO_G_LATE, (unsigned long)(unsigned short)mode, p->geom_on);
            p->geom_lost = 1;           /* exact à partir du prochain dispatch */
            G.n_geomdrop++;
            goto refuse;
        }
        bv_norm(p);
        ti = p->vd_ti;
    } else {
        int vok = p && geom_ok(p);
        if (p && G.beginvd && !bv)
            G.n_bv_full++;
        if (!vok || !ensure_surface(p)) {
            if (bv && !vok)             /* contrôle : la reprise aurait dit oui */
                bv_check(p, 0, 0, 0, vd_epoch != ep0);
            if (p) {
                no(NO_G_LATE, (unsigned long)(unsigned short)mode, p->geom_on);
                p->geom_lost = 1;       /* exact à partir du prochain dispatch */
                G.n_geomdrop++;
            }
            goto refuse;
        }
        /* Texture pas encore téléversable (atlas de police WC3 : TexImage après
           le dispatch, ou premier lot avant intern). Un flush libère l'arène ;
           si ça échoue encore, on jette CE lot sans tuer le T&L — le suivant
           (menu animé, HUD) reprendra le chemin brut avec la texture prête. */
        if (!texture_ok(p, &ti)) {
            flush();
            if (!texture_ok(p, &ti)) {
                if (bv)
                    bv_check(p, 0, 0, 0, vd_epoch != ep0);
                no(NO_G_LATE, (unsigned long)(unsigned short)mode, p->geom_on);
                G.n_geomdrop++;
                goto refuse;
            }
        }
    }
    /* Ce que GLEngine a VRAIMENT retenu : si le pas ou le descripteur ne sont
       pas les nôtres, c'est son sommet interne (déjà transformé) qui arrive —
       le lire comme de la géométrie brute donnerait n'importe quoi. */
    gc = gctx_of(p);
    words = p->geom_words;
    if (!gc || !words || GLD_U16(gc, GC_VTX_STRIDE) != words * 4 ||
        GLD_U32(gc, GC_VTX_DESC) != (unsigned long)p->desc) {
        /* Canal GeForce3 strict (ARRAY=2) : cfg+0x11c est nul, le sommet
           interne n'est pas le nôtre. Un glBegin ici pose array_mix : le
           prochain dispatch republie le descripteur. ARRAY=1 garde 0x11c,
           donc glBegin continue. */
        if (p->cfg && GLD_U32(p->cfg, 0x11c) == 0) {
            p->array_mix = 1;
            p->desc_dirty = 1;
            goto refuse;
        }
        no(NO_G_STRIDE, gc ? GLD_U16(gc, GC_VTX_STRIDE) : 0, words * 4);
        p->geom_lost = 1;
        G.n_geomdrop++;
        goto refuse;
    }
    /* P11 — le FORMAT de sommet a été publié au DISPATCH ; les UNITÉS de
       texture, elles, viennent d'être décidées ici (texture_ok). Une texture
       qui n'est devenue complète qu'APRÈS le dispatch (atlas de polices WC3 :
       glTexImage entre deux glBegin) allume l'unité alors que le descripteur
       que GLEngine vient d'employer ne porte PAS ses coordonnées : l'hôte
       échantillonnait le texel (0,0) sur toute la primitive, et
       geom_send_current n'envoie jamais CUR_TEXCOORD. On arrive ici en
       sachant que GLEngine s'est bien servi de NOTRE descripteur (test
       ci-dessus) : si le format a bougé depuis, on refuse CE lot — le rendu
       d'Apple est exact — et on demande la republication au prochain
       dispatch. Cause probable du texte disparu par le chemin brut. */
    {
        unsigned long now_fmt;
        if (bv && G.beginvd == 1) {
            now_fmt = p->vd_fmt;        /* BEGINVD : format du verdict repris */
        } else {
            now_fmt = geom_format(p);
            if (bv)                     /* BEGINVD=2 : la reprise aurait-elle dit pareil ? */
                bv_check(p, 1, &ti, now_fmt, vd_epoch != ep0);
        }
        if (now_fmt != p->geom_fmt) {
            no(NO_G_LATE, now_fmt, p->geom_fmt);
            p->desc_dirty = 1;
            G.n_geomdrop++;
            goto refuse;
        }
    }
    /* v16 : programmes ARB — compilés, liés et paramétrés sur l'hôte AVANT
       l'état (prog_sync peut vider le flux : c'est avant pend_open). Un
       texte refusé par l'hôte renvoie ce lot à Apple. */
    if (!prog_sync(p)) {
        no(NO_G_LATE, (unsigned long)(unsigned short)mode, p->geom_on);
        G.n_geomdrop++;
        goto refuse;
    }
    /* v16 : les trois premiers lots à attributs génériques, tableaux de
       GLEngine sondés (Colin McRae : sommets reçus aux valeurs courantes) */
    if (p->geom_fmt & QGPU_VF_GEN_MASK) {
        static int gen_probed, gen3_probed;
        unsigned char *V = (unsigned char *)GLD_U32(gls(p), GS_VAO);
        /* la mémoire des tableaux génériques 0/1 AU DÉBUT du déroulage (lots
           de course : générique 3 présent), sommet 0 et sommet 8 */
        /* POMPPC_GL_CMRPROBE=n (26/09, polygones éclatés) : n lots sondés au
           lieu de 8, avec pour les génériques 0..3 le pointeur brut, le VBO,
           le pointeur RÉSOLU de GLEngine (gctx+0x48f8+4·code) et ce qu'il y lit */
        static long cmr_n;
        long cmrprobe = cmr_probe();
        if (V && cmrprobe && cmr_n++ < cmrprobe) {
            int q;
            gl_note("CMR lot n %lu desc %08lx pas %u :", n ? *n : 0UL, GLD_U32(gc, GC_VTX_DESC), GLD_U16(gc, GC_VTX_STRIDE));
            for (q = 16; q < 20; q++) {
                const unsigned long *r = (const unsigned long *)GLD_U32(gc, GC_VA_PTRS + 4 * q);
                gl_note(" [%d] brut %08lx pas %lu vbo %08lx résolu %p=%08lx", q, GLD_U32(VA_SLOT(V, q), 0),
                        GLD_U32(VA_SLOT(V, q), 4), GLD_U32(V, VA_VBO(V, q)), (const void *)r,
                        (r && (unsigned long)r > 0x10000) ? r[0] : 0UL);
            }
            gl_note("\n");
        }
        if (V && (p->geom_fmt & QGPU_VF_GEN(3)) && gen3_probed < (cmrprobe ? cmrprobe : 8)) {
            const unsigned long *g0 = (const unsigned long *)GLD_U32(VA_SLOT(V, 16), 0);
            const unsigned long *g1 = (const unsigned long *)GLD_U32(VA_SLOT(V, 17), 0);
            unsigned long st0 = GLD_U32(VA_SLOT(V, 16), 4) / 4;
            static const unsigned long *prev_g0;
            gen3_probed++;
            /* le tampon du lot PRÉCÉDENT, relu maintenant : rempli après coup ? */
            if (prev_g0)
                gl_note("  précédent @%p relu : %08lx %08lx %08lx / s8 %08lx\n", (const void *)prev_g0,
                        prev_g0[0], prev_g0[1], prev_g0[2], prev_g0[8 * st0]);
            prev_g0 = g0;
            if (g0 && g1)
                gl_note("BEGIN gen0 @%p : %08lx %08lx %08lx / s8 %08lx %08lx %08lx  gen1 @%p : %08lx %08lx %08lx (n %lu)\n",
                        (const void *)g0, g0[0], g0[1], g0[2], g0[8 * st0], g0[8 * st0 + 1], g0[8 * st0 + 2],
                        (const void *)g1, g1[0], g1[1], g1[2], n ? *n : 0UL);
        }
        if (gen_probed < 3 && V) {
            gen_probed++;
            gl_note("GEN lot fmt %lx vp %d (id %ld) fp %d desc %08lx/%08lx pas %u\n",
                    p->geom_fmt, p->vp_on, p->vp_rec ? p->vp_rec->id : -1L, p->fp_on,
                    GLD_U32(gc, GC_VTX_DESC), (unsigned long)p->desc, GLD_U16(gc, GC_VTX_STRIDE));
            va_probe(p, V, 0, "génériques (v16)", -1);
        }
    }
    check_draw_buffer(p);
    /* 22/10 (BEGINVD) : sync_to_host ne fait rien d'autre, quand ni la couleur
       ni la profondeur ne sont plus récentes chez l'invité, que prendre l'heure
       deux fois sous POMPPC_GL_STATS (gettimeofday : 3 % de geom_begin dans le
       sample de Marble Blast) */
    if (!G.beginvd || p->color == SW_NEWER || p->depth == SW_NEWER)
        sync_to_host(p, 1, GLD_U8(gls(p), GS_DEPTH_TEST) || stencil_active(p));
    send_state(p, &ti, 1);
    /* génériques de GLEngine : 4 flottants chacun (descripteur, DESC_ENT) */
    if (gs_stale(p, p->geom_fmt, 0))
        gs_put(reserve(p, QGPU_LEN_SET_STATE), p, 0);
    geom_send_all(p, p->geom_fmt);
    /* Plus aucun vidage entre ici et EndPrimitiveBuffer : GLEngine écrit dans
       la fenêtre partagée pendant ce temps. On fait donc la place maintenant. */
    if (G.ncmd + QGPU_LEN_DRAW_RAW_SANE + 4 > CMD_WORDS || geom_slots(words) < GEOM_MIN_SLOTS)
        flush();
    slots = geom_slots(words);
    /* TAMPON = NOMBRE ENTIER DE PRIMITIVES. GLEngine remplit le tampon offert
       jusqu'au bout et, pour GL_TRIANGLES/QUADS/LINES, coupe une primitive à
       cheval sur deux tampons : le suivant commence par la fin du triangle
       précédent. Avec 8 192 places (≢ 0 mod 3), chaque gros maillage arrivait
       ainsi en lots dont les triangles se chevauchent d'un ou deux sommets, et
       tout ce qui suivait la coupure reliait des sommets de triangles voisins
       (échardes dans le texte du logo d'UT2004 — prouvé par rejeu natif le
       22/09/2026, phase 1 dès le premier sommet du second tampon). Les rubans
       et éventails, eux, sont recoupés par GLEngine avec répétition des
       sommets (POMPPC_GL_GEOM_SLOTS l'a établi) : pas d'arrondi nécessaire. */
    {
        unsigned long pm = (unsigned long)(unsigned short)mode;
        unsigned long unit = (pm == QGPU_PRIM_MODE_TRIANGLES) ? 3 :
                             (pm == QGPU_PRIM_MODE_QUADS) ? 4 :
                             (pm == QGPU_PRIM_MODE_LINES) ? 2 : 1;
        slots -= slots % unit;
    }
    if (slots < 4)
        goto refuse;                    /* ne devrait pas arriver : 4 Mio de sommets */
    p->pend_open = 1;
    G.npend++;
    p->pend_half = G.hb;                /* la moitié ne doit plus changer d'ici End */
    p->pend_off = G.vtx;
    p->pend_words = words;
    p->pend_fmt = p->geom_fmt;
    p->pend_slots = slots;
    p->pend_drop = 0;
    /* L'ombrage décide de l'ordre des indices d'un quadrilatère ; il ne peut
       plus changer entre ici et EndPrimitiveBuffer. */
    p->pend_flat = GLD_U32(gls(p), GS_SHADE_MODEL) == GL_FLAT;
    /* Fil de fer ou points : la fusion recollerait les quadrilatères et les
       polygones en TRIANGLES indexés, et l'hôte tracerait alors les diagonales
       de la décomposition — c'est exactement l'information de contour que la v8
       tient pour DRAW_RAW. On garde donc les primitives telles quelles.
       Vu en vrai (scène « polymode ») : sans ceci, la diagonale du
       quadrilatère en fil de fer est tracée, et 3 % de l'image diffère. */
    p->pend_wire = U16(gls(p), GS_POLY_MODE) != GL_FILL ||
                   U16(gls(p), GS_POLY_MODE + 2) != GL_FILL;
    /* la zone est prise tout de suite : un autre fil ne doit pas la réutiliser */
    G.vtx += slots * words * 4;
    if (n)
        *n = slots;
    pthread_mutex_unlock(&G.mu);
    return G.win + VTX_OFF + p->pend_off;

refuse:
    /* P3 — on rend le tampon de SECOURS, et on est précisément dans le cas où
       le pas de GLEngine n'est PAS le nôtre (gctx+0x4880 = 0x100 sur le canal
       GeForce3) : dimensionner le compte de sommets avec NOTRE pas lui faisait
       écrire 1024 × 256 = 256 Kio dans un tampon de 64 Kio — Bus error.
       geom_scratch se compte donc au pas MAXIMUM, celui de GLEngine
       (GLD_VERTEX_SIZE), sans condition. */
    if (n)
        *n = sizeof(geom_scratch) / GLD_VERTEX_SIZE;
    pthread_mutex_unlock(&G.mu);
    return geom_scratch;
}

/* ───────────────────── fusion des dessins consécutifs ─────────────────────
 *
 * Marble Blast envoie ~8 200 sommets par image en ~1 065 DRAW_RAW : 7,7 sommets
 * par dessin, des rubans et des éventails COURTS. Chaque DRAW_RAW coûte à
 * l'hôte un gl_target complet (liaison du FBO, remise à plat de tout l'état
 * géométrique) plus un appel de dessin. Bout à bout, seules les primitives
 * INDÉPENDANTES se recollent (TRIANGLES, QUADS, LINES, POINTS) ; un ruban ou un
 * éventail, non.
 *
 * La fusion les convertit donc en GL_TRIANGLES INDEXÉS : les sommets restent
 * EXACTEMENT où GLEngine les a écrits (toujours zéro recopie de sommet), et on
 * n'écrit que des indices u16 — 2 octets par sommet de triangle contre 44 pour
 * un sommet recopié. Un seul DRAW_RAW sort alors par lot d'état.
 *
 * Ce qui se fusionne : des lots CONSÉCUTIFS (jamais de réordonnancement : le
 * mélange et l'égalité de profondeur dépendent de l'ordre), du même contexte,
 * du même format de sommet, aux sommets CONTIGUS dans la zone partagée. Tout
 * changement d'état coupe la série de lui-même : il passe par send_cmd →
 * reserve → close_raw.
 *
 * LE SOMMET PROVOQUANT. En ombrage plat, la couleur du triangle vient d'un
 * sommet précis, et ce n'est pas le même selon le mode (qgpu-soft.c, assemble) :
 *   TRIANGLES, STRIP, FAN : le DERNIER sommet du triangle ;
 *   QUADS                 : le 4ᵉ sommet du quadrilatère, pour ses DEUX triangles ;
 *   QUAD_STRIP            : le sommet i+3 du quadrilatère (i, i+1, i+3, i+2) ;
 *   POLYGON               : le PREMIER sommet du polygone, pour tous ses triangles.
 * Comme GL_TRIANGLES prend le dernier, on ordonne chaque triangle pour que son
 * dernier indice SOIT le sommet provoquant. Une rotation circulaire suffit
 * partout (même triangle, même orientation, donc même élimination de face)
 * SAUF pour GL_QUADS, dont la diagonale de référence (0–2) laisse le premier
 * triangle sans le sommet 3 : en ombrage PLAT on coupe alors sur la diagonale
 * 1–3, ce qui est exact puisque la couleur du quadrilatère y est uniforme. En
 * ombrage lisse on garde la diagonale 0–2, celle du backend de référence.
 *
 * L'ALTERNANCE DES RUBANS. Un triangle sur deux d'un GL_TRIANGLE_STRIP est
 * retourné pour garder l'orientation ; les indices la reproduisent, sans quoi
 * GL_CULL_FACE éliminerait un triangle sur deux (vu en vrai avant correction).
 */

/* POMPPC_GL_MERGE : 0 coupe la fusion (repli et comparaison), 1 par défaut. */
static int merge_switch(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("POMPPC_GL_MERGE");
        v = (e && *e) ? atoi(e) : 1;
        if (v < 0)
            v = 0;
    }
    return v;
}

/* Un mode dont deux lots consécutifs se recollent bout à bout sans changer le
 * dessin : les primitives indépendantes. Une bande, un éventail, un polygone ou
 * une boucle ne se fusionnent pas ainsi — elles passent par les indices. */
static int mode_mergeable(unsigned long m)
{
    return m == QGPU_PRIM_MODE_POINTS || m == QGPU_PRIM_MODE_LINES ||
           m == QGPU_PRIM_MODE_TRIANGLES || m == QGPU_PRIM_MODE_QUADS;
}

/* Les modes qui donnent des triangles, donc convertibles en TRIANGLES indexés.
 * Les lignes et les points n'en sont pas ; les bandes et boucles de lignes non
 * plus (elles se convertiraient en LINES, mais le pointillé court le long de la
 * bande : on ne touche pas). */
static int mode_tris(unsigned long m)
{
    return m == QGPU_PRIM_MODE_TRIANGLES || m == QGPU_PRIM_MODE_TRIANGLE_STRIP ||
           m == QGPU_PRIM_MODE_TRIANGLE_FAN || m == QGPU_PRIM_MODE_QUADS ||
           m == QGPU_PRIM_MODE_QUAD_STRIP || m == QGPU_PRIM_MODE_POLYGON;
}

/* Combien d'indices la conversion d'un lot de n sommets produira-t-elle ? */
static unsigned long tris_nidx(unsigned long m, unsigned long n)
{
    switch (m) {
    case QGPU_PRIM_MODE_TRIANGLES:      return (n / 3) * 3;
    case QGPU_PRIM_MODE_TRIANGLE_STRIP:
    case QGPU_PRIM_MODE_TRIANGLE_FAN:
    case QGPU_PRIM_MODE_POLYGON:        return n >= 3 ? (n - 2) * 3 : 0;
    case QGPU_PRIM_MODE_QUADS:          return (n / 4) * 6;
    case QGPU_PRIM_MODE_QUAD_STRIP:     return n >= 4 ? (n / 2 - 1) * 6 : 0;
    default:                            return 0;
    }
}

/* Écrit les indices du lot [base, base+n) et rend leur nombre. Les u16 sont
 * écrits tels quels : le PowerPC est gros-boutiste, comme le protocole. */
static unsigned long tris_emit(unsigned short *o, unsigned long m,
                               unsigned long base, unsigned long n, int flat)
{
    unsigned long i, k = 0;
#define IX(v) (o[k++] = (unsigned short)(base + (v)))
    switch (m) {
    case QGPU_PRIM_MODE_TRIANGLES:
        for (i = 0; i + 2 < n; i += 3) {
            IX(i); IX(i + 1); IX(i + 2);
        }
        break;
    case QGPU_PRIM_MODE_TRIANGLE_STRIP:
        for (i = 0; i + 2 < n; i++) {
            if (i & 1) {                /* un triangle sur deux est retourné */
                IX(i + 1); IX(i); IX(i + 2);
            } else {
                IX(i); IX(i + 1); IX(i + 2);
            }
        }
        break;
    case QGPU_PRIM_MODE_TRIANGLE_FAN:
        for (i = 1; i + 1 < n; i++) {
            IX(0); IX(i); IX(i + 1);
        }
        break;
    case QGPU_PRIM_MODE_POLYGON:
        /* provoquant = sommet 0 : on tourne (0, i, i+1) en (i, i+1, 0) */
        for (i = 1; i + 1 < n; i++) {
            IX(i); IX(i + 1); IX(0);
        }
        break;
    case QGPU_PRIM_MODE_QUADS:
        for (i = 0; i + 3 < n; i += 4) {
            if (flat) {                 /* diagonale 1–3 : les deux finissent par 3 */
                IX(i); IX(i + 1); IX(i + 3);
                IX(i + 1); IX(i + 2); IX(i + 3);
            } else {                    /* diagonale 0–2, celle de qgpu-soft.c */
                IX(i); IX(i + 1); IX(i + 2);
                IX(i); IX(i + 2); IX(i + 3);
            }
        }
        break;
    case QGPU_PRIM_MODE_QUAD_STRIP:
        for (i = 0; i + 3 < n; i += 2) {
            /* quadrilatère (i, i+1, i+3, i+2), provoquant i+3 : la diagonale de
               référence i–(i+3) le contient déjà, une rotation suffit. */
            IX(i); IX(i + 1); IX(i + 3);
            IX(i + 2); IX(i); IX(i + 3);
        }
        break;
    default:
        break;
    }
#undef IX
    return k;
}

/* Place pour k indices de plus dans la série courante ? */
static unsigned short *idx_room(unsigned long k)
{
    if (G.idx + k * 2 > IDX_SIZE)
        return 0;
    return (unsigned short *)(G.win + IDX_OFF + G.idx);
}

/* Convertit la série NON indexée déjà ouverte en TRIANGLES indexés. 0 si la
 * place manque — l'appelant ferme alors la série et en ouvre une neuve. */
static int raw_promote(int flat)
{
    unsigned long n = (G.raw_vend - G.raw_start) / (G.raw_words * 4);
    unsigned long need = tris_nidx(G.raw_mode, n);
    unsigned short *o;
    /* L'alignement se fait ICI et NULLE PART AILLEURS. Le cœur refuse un `ioff`
       qui n'est pas multiple de 4 (in_shmem), mais tous les indices d'une série
       sont lus d'affilée depuis ce seul offset : aligner au milieu glisserait
       deux octets de bourrage dans le tableau, et les triangles pointeraient
       sur les sommets du lot voisin (vu en vrai : un polygone sur trois faux). */
    G.idx = (G.idx + 3) & ~3UL;
    o = idx_room(need);
    if (!o)
        return 0;
    G.raw_idx = IDX_OFF + G.idx;
    G.raw_nidx = tris_emit(o, G.raw_mode, 0, n, flat);
    G.idx += G.raw_nidx * 2;
    G.raw_mode = QGPU_PRIM_MODE_TRIANGLES;
    G.raw_count = G.raw_nidx;
    return 1;
}

/* Ajoute le lot qui vient d'être écrit (mode m, n sommets à l'offset `off` de
 * la zone des sommets) à la série ouverte, en TRIANGLES indexés. 0 =
 * impossible : l'appelant ferme la série et en ouvre une neuve, ce qui est
 * toujours exact. `off` et `flat` viennent du `pend` du CONTEXTE (F2). */
static int merge_batch(unsigned long m, unsigned long n, unsigned long words,
                       unsigned long off, int flat)
{
    unsigned long base = (off - G.raw_start) / (words * 4);
    unsigned long need = tris_nidx(m, n);
    unsigned short *o;

    if (base + n > 65536)               /* les indices sont des u16 */
        return 0;
    if (!G.raw_idx && !raw_promote(flat))
        return 0;
    /* `n` de DRAW_RAW, c'est le nombre d'INDICES quand la série est indexée :
       il est borné par QGPU_MAX_VERTS dans le cœur. */
    if (G.raw_nidx + need > QGPU_MAX_VERTS)
        return 0;
    o = idx_room(need);
    if (!o)
        return 0;
    G.idx += tris_emit(o, m, base, n, flat) * 2;
    G.raw_nidx += need;
    G.raw_count = G.raw_nidx;
    G.raw_lots++;
    return 1;
}

/* ─────────── sonde POMPPC_GL_GEOMDUMP=<fichier> : un lot de géométrie brute ───────────
 *
 * Le texte des menus et les brins d'herbe de Warcraft III sortent justes par le
 * chemin rastérisé et disparaissent par le chemin brut. La sonde ne retient que
 * les lots susceptibles d'être eux — une unité porte une texture GL_ALPHA (les
 * polices) ou le test alpha est armé (les brins) — et écrit l'état qui décide de
 * leur aspect, puis les premiers sommets tels que GLEngine les a rangés. */
static FILE *geom_dump_file(void)
{
    static FILE *f;
    static int init;
    if (!init) {
        const char *path = getenv("POMPPC_GL_GEOMDUMP");
        init = 1;
        if (path && path[0] == '/' && (f = fopen(path, "w")) != 0)
            setvbuf(f, (char *)0, _IOLBF, 0);
    }
    return f;
}

static void geom_probe(PCtx *p, const char *via, unsigned long m, unsigned long n,
                       unsigned long fmt, unsigned long words, const float *v)
{
    static unsigned long left = 400;
    static long from = -1;
    FILE *f = geom_dump_file();
    unsigned char *g;
    const float *mt;
    int u, i, alpha_tex = 0, nv;

    if (!f || !left || !p || !v)
        return;
    if (from < 0) {                     /* image à partir de laquelle on retient */
        const char *e = getenv("POMPPC_GL_GEOMDUMP_AT");
        from = (e && *e) ? atol(e) : 0;
    }
    if ((long)G.n_frames < from)
        return;
    g = gls(p);
    if (!g)
        return;
    for (u = 0; u < QGPU_MAX_UNITS; u++) {
        unsigned long mask;
        void *dt = unit_drvtex(p, u, &mask);
        if (dt && GLD_U32(dt, DT_BASE_FORMAT) == 0x1906)
            alpha_tex = 1;
    }
    /* Les glyphes : mélange sans éclairage. Les brins : test alpha. */
    if (!alpha_tex && !GLD_U8(g, GS_ALPHA_TEST) &&
        !(GLD_U8(g, GS_BLEND) && !GLD_U8(g, GS_LIGHTING)))
        return;
    left--;
    fprintf(f, "%s mode %lu n %lu fmt %08lx words %lu | alphatex %d test %d func %x ref %g"
            " | blend %d %x/%x | lighting %d\n",
            via, m, n, fmt, words, alpha_tex, GLD_U8(g, GS_ALPHA_TEST),
            U16(g, GS_ALPHA_FUNC), GLD_F32(g, GS_ALPHA_REF),
            GLD_U8(g, GS_BLEND), U16(g, GS_BLEND_SRC_RGB), U16(g, GS_BLEND_DST_RGB),
            GLD_U8(g, GS_LIGHTING));
    {   /* ce qui décide où le lot atterrit et s'il survit aux tests */
        const long *vp = (const long *)(g + GS_VIEWPORT);
        const float *mv = (const float *)(g + GS_MAT_MODELVIEW);
        const float *pr = (const float *)(g + GS_MAT_PROJ);
        fprintf(f, "   depth %d func %x mask %d | cull %d %x | colormat %d mode %x"
                " | vp %ld %ld %ld %ld | envoye %d\n",
                GLD_U8(g, GS_DEPTH_TEST), U16(g, GS_DEPTH_FUNC), GLD_U8(g, GS_DEPTH_MASK),
                GLD_U8(g, GS_CULL_FACE), U16(g, GS_CULL_MODE),
                GLD_U8(g, GS_COLOR_MATERIAL), U16(g, GS_COLORMAT_MODE),
                vp[0], vp[1], vp[2], vp[3], p->g_sent);
        fprintf(f, "   mv %g %g %g %g / %g %g %g %g / %g %g %g %g / %g %g %g %g\n",
                mv[0], mv[1], mv[2], mv[3], mv[4], mv[5], mv[6], mv[7],
                mv[8], mv[9], mv[10], mv[11], mv[12], mv[13], mv[14], mv[15]);
        fprintf(f, "   pr %g %g %g %g / %g %g %g %g / %g %g %g %g / %g %g %g %g\n",
                pr[0], pr[1], pr[2], pr[3], pr[4], pr[5], pr[6], pr[7],
                pr[8], pr[9], pr[10], pr[11], pr[12], pr[13], pr[14], pr[15]);
    }
    {   /* éclairage allumé + COLOR_MATERIAL éteint : couleur ET alpha du
           fragment viennent du matériau, pas du sommet. */
        const unsigned char *mt = g + GS_MATERIAL_FRONT;
        const float *am = (const float *)(mt + MT_AMBIENT);
        const float *di = (const float *)(mt + MT_DIFFUSE);
        const float *em = (const float *)(mt + MT_EMISSION);
        fprintf(f, "   mat amb %g %g %g %g dif %g %g %g %g emi %g %g %g %g"
                " | lumieres %08lx ambiance %g %g %g %g\n",
                am[0], am[1], am[2], am[3], di[0], di[1], di[2], di[3],
                em[0], em[1], em[2], em[3], GLD_U32(g, GS_LIGHT_MASK),
                GLD_F32(g, GS_SCENE_AMBIENT), GLD_F32(g, GS_SCENE_AMBIENT + 4),
                GLD_F32(g, GS_SCENE_AMBIENT + 8), GLD_F32(g, GS_SCENE_AMBIENT + 12));
    }
    for (u = 0; u < QGPU_MAX_UNITS; u++) {
        unsigned long mask;
        void *dt = unit_drvtex(p, u, &mask);
        unsigned char *lv;
        if (!dt)
            continue;
        lv = (unsigned char *)dt + DT_LEVEL0;
        mt = (const float *)(g + GS_MAT_TEXTURE(u));
        fprintf(f, "   unite %d mask %lx base %lx niv0 %dx%d fmt %x/%x env %x"
                " | texmtx %g %g %g %g / %g %g %g %g\n",
                u, mask, GLD_U32(dt, DT_BASE_FORMAT), (int)S16(lv, LV_W), (int)S16(lv, LV_H),
                U16(lv, LV_FORMAT), U16(lv, LV_TYPE),
                U16(g + GS_TEXUNIT0 + u * GS_TEXUNIT_SIZE, TU_ENV_MODE),
                mt[0], mt[5], mt[10], mt[15], mt[12], mt[13], mt[14], mt[3]);
    }
    {
        const float *cur = (const float *)(g + GS_CUR_COLOR);
        unsigned char *V = (unsigned char *)GLD_U32(g, GS_VAO);
        fprintf(f, "   cur %g %g %g %g", cur[0], cur[1], cur[2], cur[3]);
        if (V) {
            const unsigned char *ent = VA_SLOT(V, 2);
            fprintf(f, " | coul tableau %d type %x n %u pas %lu src %08lx",
                    va_enabled(V, 2), U16(ent, 8), U16(ent, 0xa),
                    GLD_U32(ent, 4), GLD_U32(ent, 0));
        }
        fprintf(f, "\n");
    }
    nv = n < 4 ? (int)n : 4;
    for (i = 0; i < nv; i++) {
        const float *s = v + (unsigned long)i * words;
        unsigned long j;
        fprintf(f, "   s%d", i);
        for (j = 0; j < words && j < 16; j++)
            fprintf(f, " %g", s[j]);
        fprintf(f, " |");
        for (j = 0; j < words && j < 16; j++)
            fprintf(f, " %08lx", ((const unsigned long *)s)[j]);
        fprintf(f, "\n");
    }
}

/* +0x54 EndPrimitiveBuffer(ctx, drapeau, mode, n) : GLEngine a écrit n sommets
 * dans le tampon rendu par +0x50. Il n'y a plus rien qui puisse échouer ici. */

/* POMPPC_GL_GEOMCHECK=1 — sonde des sommets aberrants du chemin brut (traînées
   d'UT2004, 22/09/2026) : positions non finies ou > 1e5 (UT2004 ne dépasse pas
   32 768 unités). Appelée à la fin du lot (ce que GLEngine vient d'écrire) et
   au moment de l'envoi de la série (ce que l'hôte va lire) : si l'anomalie
   n'apparaît qu'au second point, quelque chose a écrasé les sommets entre les
   deux. Journal par gl_note (POMPPC_GL_NOTE), 120 lignes au plus. */
static void geom_check(const char *where, PCtx *p, unsigned long mode, unsigned long n,
                       unsigned long words, unsigned long off, unsigned long extra)
{
    static int on = -1;
    static unsigned long left = 120;
    const unsigned char *gc;
    unsigned long i, bad = 0, first = 0;
    float fx = 0, fy = 0, fz = 0;
    if (on < 0) {
        const char *e = getenv("POMPPC_GL_GEOMCHECK");
        on = (e && *e && *e != '0') ? 1 : 0;
    }
    if (!on || !left || !words || !n)
        return;
    for (i = 0; i < n; i++) {
        const float *v = (const float *)(G.win + VTX_OFF + off + i * words * 4);
        float x = v[0], y = v[1], z = v[2];
        float w = (QGPU_VF_POS_COUNT(extra & 0xffff) == 4) ? v[3] : 1.0f;
        if (!(x == x && y == y && z == z) || x > 1e5f || x < -1e5f ||
            y > 1e5f || y < -1e5f || z > 1e5f || z < -1e5f ||
            !(w > 0.9f && w < 1.1f)) {
            if (!bad) { first = i; fx = x; fy = y; fz = w; }   /* fz porte w */
            bad++;
        }
    }
    if (!bad)
        return;
    left--;
    gc = p ? gctx_of(p) : 0;
    gl_note("GEOMCHECK %s : %lu/%lu sommets aberrants (x y w), 1er #%lu = %g %g %g | mode %lu words %lu "
            "off %lx pas GLEngine %u extra %lx image %lu\n", where, bad, n, first, fx, fy, fz,
            mode, words, off, gc ? (unsigned)U16(gc, 0x4880) : 0u, extra, G.n_frames);
}
static void geom_end(void *ctx, long flag, short mode, long n)
{
    PCtx *p;
    unsigned long m = (unsigned long)(unsigned short)mode;
    unsigned long words, full;
    int same;

    (void)flag;
    pthread_mutex_lock(&G.mu);
    stream_ready();                     /* F9 : G.hb, G.vtx, G.idx relus après */
    p = find_ctx(ctx);
    if (pomppc_tracing() && p && p->pend_open) {
        unsigned char *gc = gctx_of(p);
        pomppc_log("  géométrie : End(mode %d, n %ld) ouvert %08lx", mode, n,
                   (unsigned long)(G.win + VTX_OFF + p->pend_off));
        if (gc) {
            const float *f = (const float *)(G.win + VTX_OFF + p->pend_off);
            pomppc_log(" gctx 4854=%08lx 4858=%08lx 485c=%08lx 487c=%04x 4880=%04x 4882=%04x"
                       " | s0 %g %g %g %g %g %g %g %g", GLD_U32(gc, 0x4854),
                       GLD_U32(gc, 0x4858), GLD_U32(gc, 0x485c), U16(gc, 0x487c),
                       U16(gc, 0x4880), U16(gc, 0x4882), f[0], f[1], f[2], f[3], f[4],
                       f[5], f[6], f[7]);
        }
        pomppc_log("\n");
    }
    /* F2 : on ne reconnaît que NOTRE tampon. Poser G.pend = 0 ici écrasait
       celui d'un AUTRE contexte, dont la place restait perdue jusqu'au vidage
       suivant et dont le geom_end était ensuite jeté. */
    if (!p || !p->pend_open || p->pend_drop) {
        {   /* GEOMCHECK : End sans pend ouvert = lot PERDU (refermé avant) */
            static int gc_on = -1; static unsigned long seen;
            if (gc_on < 0) { const char *e = getenv("POMPPC_GL_GEOMCHECK"); gc_on = (e && *e && *e != '0') ? 1 : 0; }
            if (gc_on && p && n > 0 && seen++ < 60)
                gl_note("GEOMCHECK End orphelin : mode %lu n %ld (pend_open %d drop %d) image %lu\n",
                        m, n, p->pend_open, p->pend_drop, G.n_frames);
        }
        pend_close(p, 1);
        pthread_mutex_unlock(&G.mu);
        return;
    }
    /* La moitié a changé sous les pieds de GLEngine : impossible par
       construction (flush() n'alterne pas tant qu'un `pend` est ouvert, et
       submit_cur soumet alors en synchrone), mais si cela arrivait, les sommets
       écrits ne sont plus ceux que DRAW_RAW désignerait. On jette. */
    if (G.hb != p->pend_half) {
        no(NO_G_LATE, p->pend_half, G.hb);
        G.n_geomdrop++;
        p->geom_lost = 1;
        pend_close(p, 0);
        pthread_mutex_unlock(&G.mu);
        return;
    }
    if (n <= 0 || (unsigned long)n > p->pend_slots || m > QGPU_PRIM_MODE_POLYGON) {
        if (n > 0) {                    /* GLEngine a écrit hors de ce qu'on offrait */
            no(NO_G_LATE, m, (unsigned long)n);
            G.n_geomdrop++;
            p->geom_lost = 1;
        }
        pend_close(p, 1);               /* la place réservée est rendue */
        pthread_mutex_unlock(&G.mu);
        return;
    }
    words = p->pend_words;
    geom_check("End", p, m, (unsigned long)n, words, p->pend_off, p->pend_fmt);
    {   /* GEOMCHECK : le pas de GLEngine a-t-il changé entre Begin et End ?
           (un attribut apparu en cours de lot réarrangerait le sommet) */
        static int gc_on = -1; static unsigned long seen;
        unsigned char *gc = gctx_of(p);
        if (gc_on < 0) { const char *e = getenv("POMPPC_GL_GEOMCHECK"); gc_on = (e && *e && *e != '0') ? 1 : 0; }
        if (gc_on && gc && seen < 60 &&
            (U16(gc, 0x4880) != words * 4 || U16(gc, 0x487c) != U16(gc, 0x4880) ||
             (unsigned long)n > p->pend_slots)) {
            seen++;
            gl_note("GEOMCHECK pas : End mode %lu n %ld/%lu slots, words %lu (=%lu o), GLEngine 487c=%u 4880=%u 4882=%u, fmt %lx, image %lu\n",
                    m, n, p->pend_slots, words, words * 4, (unsigned)U16(gc, 0x487c),
                    (unsigned)U16(gc, 0x4880), (unsigned)U16(gc, 0x4882), p->pend_fmt, G.n_frames);
        }
    }
    /* On ne rend la queue inutilisée QUE si personne n'a alloué par-dessus
       (autre contexte, autre fil) : sinon on écraserait ses sommets. */
    if (G.vtx == p->pend_off + p->pend_slots * words * 4)
        G.vtx = p->pend_off + (unsigned long)n * words * 4;
    geom_probe(p, "End", m, (unsigned long)n, p->pend_fmt, words,
               (const float *)(G.win + VTX_OFF + p->pend_off));
    /* Les trois conditions de TOUTE fusion : même contexte, même format de
       sommet, sommets CONTIGUS dans la zone partagée. Il n'y a rien à vérifier
       de l'état : tout changement d'état passe par send_cmd → reserve →
       close_raw, donc la série est déjà fermée quand on arrive ici. Et on ne
       fusionne que des lots CONSÉCUTIFS : jamais de réordonnancement, sans quoi
       le mélange et l'égalité de profondeur changeraient l'image. */
    /* PRIMITIVES COMPLÈTES SEULEMENT. GLEngine livre parfois un lot
       GL_TRIANGLES dont n n'est pas multiple de 3 (triangle incomplet en fin
       de lot, lot d'un seul sommet) : mis bout à bout tel quel, le reste
       décalait d'un ou deux sommets TOUS les triangles des lots suivants —
       chaque triangle reliait alors les sommets de ses voisins, en échardes
       à travers le texte du logo d'UT2004. Prouvé le 22/09/2026 par rejeu
       natif d'un vidage (DRAW_RAW de 14 509 sommets, phase 1 dès le sommet 0,
       tests/qgpu_replay.c). Le recollage indexé (tris_emit) ignorait déjà le
       reste ; ici on ne compte que les primitives entières, et la série
       s'arrête après un lot incomplet (G.raw_vend ≠ pend_off suivant). */
    {
        unsigned long unit = (m == QGPU_PRIM_MODE_TRIANGLES) ? 3 :
                             (m == QGPU_PRIM_MODE_QUADS) ? 4 :
                             (m == QGPU_PRIM_MODE_LINES) ? 2 : 1;
        full = (unsigned long)n - (unsigned long)n % unit;
    }
    same = (G.raw_ctx == p && G.raw_fmt == p->pend_fmt && G.raw_words == words &&
            G.raw_vend == p->pend_off &&
            (G.raw_vend - G.raw_start) / (words * 4) + full
                <= GEOM_MAX_MERGE);
    if (same && !G.raw_idx && G.raw_mode == m && mode_mergeable(m)) {
        G.raw_count += full;            /* bout à bout, sans un seul indice */
        G.raw_lots++;
    } else if (same && merge_switch() && !p->pend_wire && mode_tris(m) &&
               (G.raw_idx || mode_tris(G.raw_mode)) &&
               merge_batch(m, (unsigned long)n, words, p->pend_off, p->pend_flat)) {
        /* recollé en TRIANGLES indexés : les sommets n'ont pas bougé */
    } else {
        close_raw();
        G.raw_ctx = p;
        G.raw_start = p->pend_off;
        G.raw_count = full;
        G.raw_fmt = p->pend_fmt;
        G.raw_words = words;
        G.raw_mode = m;
        G.raw_lots = 1;
    }
    /* Fin EXACTE de NOS sommets (primitives entières), pas G.vtx : un autre
       contexte a pu allouer par-dessus, et close_raw() en déduit le `nverts`
       que le cœur relit. */
    G.raw_vend = p->pend_off + full * words * 4;
    G.n_rawverts += full;
    switch (m) {                        /* triangles équivalents, pour le bilan */
    case QGPU_PRIM_MODE_TRIANGLES:      G.n_tris += n / 3; break;
    case QGPU_PRIM_MODE_TRIANGLE_STRIP:
    case QGPU_PRIM_MODE_TRIANGLE_FAN:
    case QGPU_PRIM_MODE_POLYGON:        G.n_tris += n > 2 ? n - 2 : 0; break;
    case QGPU_PRIM_MODE_QUADS:          G.n_tris += (n / 4) * 2; break;
    case QGPU_PRIM_MODE_QUAD_STRIP:     G.n_tris += n > 3 ? (n / 2 - 1) * 2 : 0; break;
    case QGPU_PRIM_MODE_LINES:          G.n_lines += n / 2; break;
    case QGPU_PRIM_MODE_LINE_STRIP:     G.n_lines += n - 1; break;
    case QGPU_PRIM_MODE_LINE_LOOP:      G.n_lines += n; break;
    default:                            G.n_points += n; break;
    }
    p->color = HOST_NEWER;
    if (writes_depth(p))
        p->depth = HOST_NEWER;
    pend_close(p, 0);                   /* la place est PRISE : ne rien rendre */
    pthread_mutex_unlock(&G.mu);
}

/* ─────────────────── tableaux de sommets (canal GeForce3) ───────────────────
 *
 * ARRAY=1 pose cfg+0x78 : DrawArrays/DrawElements quittent le déroulement
 * Begin/End et appellent ici, descripteur toujours publié pour glBegin.
 * ARRAY=2 retire cfg+0x11c (GeForce3 strict). On lit GS_VAO, on packe au
 * format DRAW_RAW, et on envoie les indices tels quels.
 * Docs : tableaux-de-sommets.md §2 et §6.
 */

#define VA_GL_BYTE     0x1400
#define VA_GL_UBYTE    0x1401
#define VA_GL_SHORT    0x1402
#define VA_GL_USHORT   0x1403
#define VA_GL_INT      0x1404
#define VA_GL_UINT     0x1405
#define VA_GL_FLOAT    0x1406
#define VA_GL_DOUBLE   0x140A
#define VA_ITYPE_NONE  0x14FF
#define VA_ALLOC_CAP   2048

static unsigned char vb_scratch[VA_ALLOC_CAP * 0x34];

HOT int va_bpc(unsigned type, int stored)
{
    if (stored > 0)
        return stored;
    switch (type) {
    case VA_GL_BYTE: case VA_GL_UBYTE:     return 1;
    case VA_GL_SHORT: case VA_GL_USHORT:   return 2;
    case VA_GL_INT: case VA_GL_UINT:
    case VA_GL_FLOAT:                      return 4;
    case VA_GL_DOUBLE:                     return 8;
    default:                               return 4;
    }
}

static float va_comp(const unsigned char *p, unsigned type, int norm)
{
    switch (type) {
    case VA_GL_FLOAT:
        return *(const float *)p;
    case VA_GL_DOUBLE: {
        double d = *(const double *)p;
        return (float)d;
    }
    case VA_GL_BYTE: {
        int v = *(const signed char *)p;
        return norm ? (v <= -128 ? -1.0f : v / 127.0f) : (float)v;
    }
    case VA_GL_UBYTE: {
        unsigned v = *p;
        return norm ? v / 255.0f : (float)v;
    }
    case VA_GL_SHORT: {
        int v = *(const short *)p;
        return norm ? (v == -32768 ? -1.0f : v / 32767.0f) : (float)v;
    }
    case VA_GL_USHORT: {
        unsigned v = *(const unsigned short *)p;
        return norm ? v / 65535.0f : (float)v;
    }
    case VA_GL_INT: {
        long v = *(const long *)p;
        return norm ? (v == (long)0x80000000 ? -1.0f : v / 2147483647.0f)
                    : (float)v;
    }
    case VA_GL_UINT: {
        unsigned long v = *(const unsigned long *)p;
        return norm ? v / 4294967295.0f : (float)v;
    }
    default:
        return 0.0f;
    }
}

static const unsigned char *va_src(PCtx *p, const unsigned char *V, int a)
{
    unsigned char *gc = gctx_of(p);
    unsigned long cached, raw, vbo, base;
    raw = GLD_U32(VA_SLOT(V, a), 0);
    vbo = GLD_U32(V, VA_VBO(V, a));
    /* Tableau adossé à un VBO : base de la copie cliente + décalage, TOUJOURS.
       Le cache des pointeurs résolus de GLEngine (H1, gctx+0x48f8) est
       périmé aussi pour un tableau ACTIF : DOOM 3 (24/09/2026, crochet de
       plantage) — position, couleur et génériques 8..11 lus en
       0x190ec000+…, mais texcoord 0 en 0x1b01400c, une autre région, non
       mappée au 10e sommet → SIGSEGV. Les génériques (16..) l'ignoraient déjà. */
    if (vbo) {
        base = GLD_U32((void *)vbo, 0x30);
        /* P5 : copie cliente nulle (Colin McRae, va_probe) → source nulle,
           pas « 0 + décalage » qui passerait va_sources_ok */
        return base ? (const unsigned char *)(base + raw) : 0;
    }
    if (gc && a < 16) {
        cached = GLD_U32(gc, GC_VA_PTRS + 4 * a);
        if (cached)
            return (const unsigned char *)cached;
    }
    return (const unsigned char *)raw;
}

/* 27/09 (Colin McRae) : dessin arrivé par RenderVertexArray, c'est-à-dire
 * par GL_APPLE_vertex_array_range (seul usage de la procédure tant que
 * POMPPC_GL_ARRAY vaut 0, le défaut). La « couleur morte » (0,0,0,0 → couleur
 * courante) y est une VRAIE couleur : le voile de fondu d'IndirectX est un
 * quad 0x00000000 (noir transparent), et sa substitution par le blanc courant
 * recouvrait tout le menu d'un aplat blanc. La rustine reste pour WC3, dont
 * les tableaux sont clients hors VAR. */
static int var_draw;

/* Couleur hors tableau. Un sommet sans couleur (0,0,0,0) ne doit pas hériter
 * du matériau : en jeu c'est le vert du terrain, et le panneau du tutoriel
 * — une image du décor — sortait alors vert fluo sur blanc. (1,1,1,1) laisse
 * passer les texels (l'or des menus comme la carte du tutoriel). Une vraie
 * glColor, elle, est conservée. */
static int color_dead(const float *c, int n)
{
    int k;
    for (k = 0; k < n; k++)
        if (c[k] != 0.0f)
            return 0;
    return 1;
}

static void fill_current_color(PCtx *p, float *dst)
{
    const float *cur = (const float *)(gls(p) + GS_CUR_COLOR);
    int k;

    for (k = 0; k < 4; k++)
        dst[k] = cur[k];
    if (color_dead(dst, 4)) {
        dst[0] = dst[1] = dst[2] = dst[3] = 1.0f;
    } else if (dst[3] == 0.0f) {
        dst[3] = 1.0f;
    }
}

static const float *va_current(unsigned char *g, int slot)
{
    switch (slot) {
    case 1:  return (const float *)(g + GS_CUR_NORMAL);
    case 2:  return (const float *)(g + GS_CUR_COLOR);
    case 3:  return (const float *)(g + GS_CUR_FOGCOORD);
    case 4:  return (const float *)(g + GS_CUR_SECCOLOR);
    default:
        if (slot >= 8 && slot < 12)
            return (const float *)(g + GS_CUR_TEXCOORD(slot - 8));
        return 0;
    }
}

/* Écrit dst_n flottants pour l'attribut `slot` du sommet i. last_def est la
 * valeur de bourrage de la dernière composante (1 pour position et texcoord). */
static void va_fetch(float *dst, PCtx *p, const unsigned char *V, int slot,
                     unsigned long i, int dst_n, float last_def)
{
    unsigned char *g = gls(p);
    const unsigned char *ent, *src;
    const float *cur;
    unsigned type;
    int k, src_n, bpc, stride, norm;

    if (slot == 2 && (!V || !va_enabled(V, slot))) {
        fill_current_color(p, dst);
        return;
    }
    if (!V || !va_enabled(V, slot)) {
        cur = va_current(g, slot);
        for (k = 0; k < dst_n; k++)
            dst[k] = cur && k < 4 ? cur[k] : (k == dst_n - 1 ? last_def : 0.0f);
        return;
    }
    ent = VA_SLOT(V, slot);
    type = U16(ent, 8);
    src_n = U16(ent, 0xa);
    norm = ent[0xd] || (type & 0x8000);     /* v16 : bit 0x8000 = normalisé (générique 4ub) */
    type &= 0x7fff;
    bpc = va_bpc(type, ent[0xc]);
    stride = (int)GLD_U32(ent, 4);
    /* Finding 6 (relecture du 29/09) : la couleur secondaire (emplacement 4)
       entière est normalisée comme la primaire — glSecondaryColorPointer(3,
       GL_UNSIGNED_BYTE) arrivait en 0..255, secondaire blanche. */
    if ((slot == 1 || slot == 2 || slot == 4) && type != VA_GL_FLOAT && type != VA_GL_DOUBLE)
        norm = 1;
    src = va_src(p, V, slot);
    if (!src || stride <= 0 || bpc <= 0) {
        if (slot == 2) {
            fill_current_color(p, dst);
            return;
        }
        cur = va_current(g, slot);
        for (k = 0; k < dst_n; k++)
            dst[k] = cur && k < 4 ? cur[k] : (k == dst_n - 1 ? last_def : 0.0f);
        return;
    }
    src += i * (unsigned)stride;
    for (k = 0; k < dst_n; k++) {
        float v;
        if (k < src_n) {
            v = va_comp(src + k * bpc, type, norm);
            if (!(v > -1e9f && v < 1e9f))
                v = (v > 0.0f) ? 1e9f : (v < 0.0f) ? -1e9f : 0.0f;
        } else {
            v = (k == dst_n - 1) ? last_def : 0.0f;
        }
        dst[k] = v;
    }
    /* Tableau de couleurs tout à zéro : WC3 en laisse parfois un, inerte, et
       pose la vraie teinte par glColor / ColorMat. Sans ça, MODULATE × alpha 0
       efface les glyphes. */
    if (slot == 2 && dst_n >= 4 && !var_draw &&
        dst[0] == 0.0f && dst[1] == 0.0f && dst[2] == 0.0f && dst[3] == 0.0f)
        fill_current_color(p, dst);
}

/* Colin McRae (23/09/2026, vidage rejoué) : des maillages ENTIERS arrivaient
 * à l'hôte avec tous leurs sommets égaux aux valeurs courantes — position
 * (0,0,0,1), couleur blanche, texcoord (0,0,0,1) —, parce que va_fetch
 * substitue la valeur courante quand la source d'un tableau ACTIF est nulle
 * ou son pas invalide (VBO dont la copie cliente à +0x30 est nulle, tableau
 * paginé par le memory plugin…). Un maillage effondré en un point n'est jamais
 * ce que l'application demande : on REFUSE le dessin, GLEngine le transforme
 * lui-même (image juste, comme POMPPC_GL_GEOM=0), et on consigne UNE FOIS le
 * descripteur complet pour retrouver d'où la source aurait dû venir. */
/* Finding 10 (relecture du 29/09) : les unités 4..7 (v17, 8 unités) étaient
   absentes — une source nulle sur texcoord 4..7 passait sans refus ni sonde. */
#define VA_FMT_N 13
static const unsigned long va_fmt_bit[VA_FMT_N] = {
    0, QGPU_VF_NORMAL, QGPU_VF_COLOR, QGPU_VF_SEC_COLOR, QGPU_VF_FOG,
    QGPU_VF_TEX(0), QGPU_VF_TEX(1), QGPU_VF_TEX(2), QGPU_VF_TEX(3),
    QGPU_VF_TEX(4), QGPU_VF_TEX(5), QGPU_VF_TEX(6), QGPU_VF_TEX(7)
};
static const int va_fmt_slot[VA_FMT_N] = { 0, 1, 2, 4, 3, 8, 9, 10, 11, 12, 13, 14, 15 };

static void va_probe(PCtx *p, const unsigned char *V, unsigned long fmt,
                     const char *tag, int bad)
{
    unsigned char *gc = gctx_of(p);
    int i, k;
    gl_note("SONDE tableaux (%s) : V %p en_hi %08lx en_lo %08lx fmt %lx fautif %d image %lu\n",
            tag, (void *)V, GLD_U32(V, VA_EN_HI), GLD_U32(V, VA_EN_LO), fmt, bad, G.n_frames);
    for (i = 0; i < VA_FMT_N; i++) {
        int s = va_fmt_slot[i];
        const unsigned char *ent = VA_SLOT(V, s);
        unsigned long vbo = GLD_U32(V, VA_VBO(V, s));
        PBuf *b = buf_from_vbo(vbo);
        gl_note("  slot %2d en %d ptr %08lx pas %ld type %04x n %u bpc %u norm %u vbo %08lx base %08lx cache %08lx pbuf qid %ld dirty %d\n",
                s, va_enabled(V, s), GLD_U32(ent, 0), (long)GLD_U32(ent, 4),
                U16(ent, 8), U16(ent, 0xa), ent[0xc], ent[0xd], vbo,
                vbo ? GLD_U32((void *)vbo, 0x30) : 0UL,
                gc ? GLD_U32(gc, GC_VA_PTRS + 4 * s) : 0UL,
                b ? b->qid : -2L, b ? b->dirty : -1);
        if (vbo && (s == 0 || s == bad)) {
            char hb[200]; int a = 0;
            for (k = 0; k < 20 && a < (int)sizeof(hb) - 12; k++)
                a += snprintf(hb + a, sizeof(hb) - a, " %lx", GLD_U32((void *)vbo, 4 * k));
            gl_note("  vbo %08lx :%s\n", vbo, hb);
        }
    }
    /* attributs génériques 0..7 (emplacements 16..23) : Colin McRae en course */
    for (i = 16; i < 24; i++) {
        const unsigned char *ent = VA_SLOT(V, i);
        if (!va_enabled(V, i) && !GLD_U32(ent, 0))
            continue;
        gl_note("  générique %d (slot %d) en %d ptr %08lx pas %ld type %04x n %u bpc %u norm %u sig %08lx vbo %08lx\n",
                i - 16, i, va_enabled(V, i), GLD_U32(ent, 0), (long)GLD_U32(ent, 4),
                U16(ent, 8), U16(ent, 0xa), ent[0xc], ent[0xd], GLD_U32(ent, 0x14),
                GLD_U32(V, VA_VBO(V, i)));
    }
}

static int va_sources_ok(PCtx *p, const unsigned char *V, unsigned long fmt)
{
    static int probed_first, probed_bad;
    int i, bad = -1;
    for (i = 0; i < VA_FMT_N; i++) {
        int s = va_fmt_slot[i];
        const unsigned char *ent;
        if ((i && !(fmt & va_fmt_bit[i])) || !va_enabled(V, s))
            continue;
        ent = VA_SLOT(V, s);
        if (!va_src(p, V, s) || (int)GLD_U32(ent, 4) <= 0 ||
            va_bpc(U16(ent, 8), ent[0xc]) <= 0) {
            bad = s;
            break;
        }
    }
    /* v16 : sources des génériques portés par le format, et du générique 0
       quand c'est lui la position */
    if (bad < 0 && G.prog && p->vp_on) {
        for (i = 0; i < QGPU_VF_GEN_MAX; i++) {
            const unsigned char *ent;
            if (i ? !(fmt & QGPU_VF_GEN(i)) : (va_enabled(V, 0) || !va_enabled(V, 16)))
                continue;
            if (!va_enabled(V, 16 + i))
                continue;
            ent = VA_SLOT(V, 16 + i);
            if (!va_src(p, V, 16 + i) || (int)GLD_U32(ent, 4) <= 0 ||
                va_bpc(U16(ent, 8) & 0x7fff, ent[0xc]) <= 0) {
                bad = 16 + i;
                break;
            }
        }
    }
    if (!probed_first) {
        probed_first = 1;
        va_probe(p, V, fmt, "premier dessin", bad);
    }
    if (bad < 0)
        return 1;
    if (!probed_bad) {
        probed_bad = 1;
        va_probe(p, V, fmt, "source nulle", bad);
    }
    return 0;
}

/* 24/09/2026 — empaqueteur PLANIFIÉ. Profil `sample` de DOOM 3 en jeu :
 * va_fetch = 23 % du fil principal (relecture du descripteur, de la source
 * VBO et des valeurs courantes à CHAQUE sommet et CHAQUE attribut). Le plan
 * prend ces décisions une fois par dessin (mêmes règles que va_fetch, y
 * compris la couleur morte de WC3), la boucle par sommet ne fait plus que
 * copier et convertir, avec un chemin direct pour les flottants. */
typedef struct VaAttr {
    const unsigned char *src;   /* base du tableau (sommet 0) ; 0 = constante */
    long           stride;
    int            bpc, src_n, dst_n, norm;
    unsigned       type;
    int            is_color;    /* emplacement 2 : couleur morte → courante */
    float          cur[4];      /* valeur constante (dst_n flottants) */
    float          last_def;
    int            slot;        /* I5 : emplacement lu (clé, propreté des VBO) ;
                                   en DERNIER : le crochet lit les champs 0..6 */
} VaAttr;
typedef struct VaPlan {
    VaAttr a[QGPU_VF_GEN_MAX + QGPU_MAX_UNITS + 5];
    int    n;
} VaPlan;

static void va_plan_attr(VaAttr *at, PCtx *p, const unsigned char *V, int slot,
                         int dst_n, float last_def)
{
    unsigned char *g = gls(p);
    const unsigned char *ent, *src;
    const float *cur;
    int k;

    memset(at, 0, sizeof(*at));
    at->slot = slot;
    at->dst_n = dst_n;
    at->last_def = last_def;
    at->is_color = (slot == 2);
    if (!V || !va_enabled(V, slot))
        goto constant;
    ent = VA_SLOT(V, slot);
    at->type = U16(ent, 8);
    at->src_n = U16(ent, 0xa);
    at->norm = ent[0xd] || (at->type & 0x8000);
    at->type &= 0x7fff;
    at->bpc = va_bpc(at->type, ent[0xc]);
    at->stride = (long)GLD_U32(ent, 4);
    /* finding 6 (29/09) : secondaire (4) comme primaire ; le natif en tire
       QGPU_NATTR_NORMALIZED, que le contrat laisse à l'invité */
    if ((slot == 1 || slot == 2 || slot == 4) && at->type != VA_GL_FLOAT && at->type != VA_GL_DOUBLE)
        at->norm = 1;
    src = va_src(p, V, slot);
    if (!src || at->stride <= 0 || at->bpc <= 0)
        goto constant;
    at->src = src;
    if (at->src_n > dst_n)
        at->src_n = dst_n;
    if (at->is_color)
        fill_current_color(p, at->cur);             /* pour la couleur morte */
    return;
constant:
    at->src = 0;
    if (slot == 2) {
        fill_current_color(p, at->cur);
        return;
    }
    cur = va_current(g, slot);
    for (k = 0; k < dst_n; k++)
        at->cur[k] = cur && k < 4 ? cur[k] : (k == dst_n - 1 ? last_def : 0.0f);
}

/* Génériques à taille déclarée : pour chaque générique k >= 1 du format dont
 * le tableau est actif et lisible, sa taille quand elle vaut 1..3 (4 est le
 * code 0). Mêmes conditions que va_plan_attr : un tableau que le plan
 * remplacerait par la valeur courante reste à 4 composantes. 0 sans
 * G.gensizes (tout à 4, le fil d'avant). */
static unsigned long va_gen_sizes(PCtx *p, const unsigned char *V, unsigned long fmt)
{
    unsigned long gs = 0, n;
    const unsigned char *ent;
    int k;

    if (!G.gensizes || !V || !(fmt & QGPU_VF_GEN_MASK))
        return 0;
    for (k = 1; k < QGPU_VF_GEN_MAX; k++) {
        if (!(fmt & QGPU_VF_GEN(k)) || !va_enabled(V, 16 + k))
            continue;
        ent = VA_SLOT(V, 16 + k);
        n = U16(ent, 0xa);
        if (n < 1 || n > 3 || (long)GLD_U32(ent, 4) <= 0 ||
            va_bpc(U16(ent, 8) & 0x7fff, ent[0xc]) <= 0 || !va_src(p, V, 16 + k))
            continue;
        gs |= QGPU_GS(k, n);
    }
    return gs;
}

static void va_plan_build(VaPlan *pl, PCtx *p, const unsigned char *V, unsigned long fmt,
                          unsigned long gs)
{
    int n = QGPU_VF_POS_COUNT(fmt), u;
    pl->n = 0;
    if (G.prog && p->vp_on && !va_enabled(V, 0) && va_enabled(V, 16))
        va_plan_attr(&pl->a[pl->n++], p, V, 16, n, 1.0f);
    else
        va_plan_attr(&pl->a[pl->n++], p, V, 0, n, 1.0f);
    if (fmt & QGPU_VF_NORMAL)    va_plan_attr(&pl->a[pl->n++], p, V, 1, 3, 0.0f);
    if (fmt & QGPU_VF_COLOR)     va_plan_attr(&pl->a[pl->n++], p, V, 2, 4, 1.0f);
    if (fmt & QGPU_VF_SEC_COLOR) va_plan_attr(&pl->a[pl->n++], p, V, 4, 3, 0.0f);
    if (fmt & QGPU_VF_FOG)       va_plan_attr(&pl->a[pl->n++], p, V, 3, 1, 0.0f);
    for (u = 0; u < QGPU_MAX_UNITS; u++)
        if (fmt & QGPU_VF_TEX(u))
            va_plan_attr(&pl->a[pl->n++], p, V, 8 + u, 4, 1.0f);
    /* génériques : à la taille déclarée (gs = 0 : 4 flottants) — le device
       complète y = 0, z = 0, w = 1 comme OpenGL */
    for (u = 1; u < QGPU_VF_GEN_MAX; u++)
        if (fmt & QGPU_VF_GEN(u))
            va_plan_attr(&pl->a[pl->n++], p, V, 16 + u, QGPU_GS_COUNT(gs, u), 1.0f);
}

/* 01/11 (POMPPC_GL_PACKBITS, docs/plugin-allegement.md §8) : un octet non signé
 * (couleurs de Colin McRae, d'UT2004…) passait par va_comp, sa conversion par le
 * double magique, une fdivs par 255 et le bornage à ±1e9, par composante et par
 * sommet. Les deux tables sont remplies par la MÊME expression que va_comp : le
 * résultat est le même au bit près, et un octet n'a pas besoin du bornage. */
static float va_ub_tab[2][256];
static int va_ub_ready;

static const float *va_ub_table(int norm)
{
    if (!va_ub_ready) {
        unsigned v;
        for (v = 0; v < 256; v++) {
            unsigned char b = (unsigned char)v;
            va_ub_tab[0][v] = va_comp(&b, VA_GL_UBYTE, 0);
            va_ub_tab[1][v] = va_comp(&b, VA_GL_UBYTE, 1);
        }
        va_ub_ready = 1;
    }
    return va_ub_tab[norm != 0];
}

static void va_pack_planned(float *dst, const VaPlan *pl, unsigned long i)
{
    int j, k;
    for (j = 0; j < pl->n; j++) {
        const VaAttr *at = &pl->a[j];
        int dn = at->dst_n;
        if (!at->src) {
            for (k = 0; k < dn; k++)
                dst[k] = at->cur[k];
            dst += dn;
            continue;
        }
        {
            const unsigned char *src = at->src + (long)i * at->stride;
            if (at->type == VA_GL_FLOAT && G.packbits) {
                const ulong_alias *b = (const ulong_alias *)src;
                ulong_alias *d = (ulong_alias *)dst;
                for (k = 0; k < at->src_n; k++)
                    d[k] = clamp_bits(b[k]);
            } else if (at->type == VA_GL_FLOAT) {
                const float *f = (const float *)src;
                for (k = 0; k < at->src_n; k++) {
                    float v = f[k];
                    if (!(v > -1e9f && v < 1e9f))
                        v = (v > 0.0f) ? 1e9f : (v < 0.0f) ? -1e9f : 0.0f;
                    dst[k] = v;
                }
            } else if (at->type == VA_GL_UBYTE && G.packbits) {
                const float *t = va_ub_table(at->norm);
                for (k = 0; k < at->src_n; k++)
                    dst[k] = t[src[k * at->bpc]];
            } else {
                for (k = 0; k < at->src_n; k++) {
                    float v = va_comp(src + k * at->bpc, at->type, at->norm);
                    if (!(v > -1e9f && v < 1e9f))
                        v = (v > 0.0f) ? 1e9f : (v < 0.0f) ? -1e9f : 0.0f;
                    dst[k] = v;
                }
            }
            for (k = at->src_n; k < dn; k++)
                dst[k] = (k == dn - 1) ? at->last_def : 0.0f;
            if (at->is_color && dn >= 4 && !var_draw &&
                dst[0] == 0.0f && dst[1] == 0.0f && dst[2] == 0.0f && dst[3] == 0.0f)
                for (k = 0; k < 4; k++)
                    dst[k] = at->cur[k];
        }
        dst += dn;
    }
}

static void __attribute__((unused)) va_pack_vertex(float *dst, PCtx *p, const unsigned char *V,
                           unsigned long fmt, unsigned long i)
{
    int n, u;
    n = QGPU_VF_POS_COUNT(fmt);
    /* v16 : sous programme, le générique 0 est la position (aliasing ARB) */
    if (G.prog && p->vp_on && !va_enabled(V, 0) && va_enabled(V, 16))
        va_fetch(dst, p, V, 16, i, n, 1.0f);
    else
        va_fetch(dst, p, V, 0, i, n, 1.0f);
    dst += n;
    if (fmt & QGPU_VF_NORMAL) {
        va_fetch(dst, p, V, 1, i, 3, 0.0f);
        dst += 3;
    }
    if (fmt & QGPU_VF_COLOR) {
        va_fetch(dst, p, V, 2, i, 4, 1.0f);
        dst += 4;
    }
    if (fmt & QGPU_VF_SEC_COLOR) {
        va_fetch(dst, p, V, 4, i, 3, 0.0f);
        dst += 3;
    }
    if (fmt & QGPU_VF_FOG) {
        va_fetch(dst, p, V, 3, i, 1, 0.0f);
        dst += 1;
    }
    for (u = 0; u < QGPU_MAX_UNITS; u++)
        if (fmt & QGPU_VF_TEX(u)) {
            va_fetch(dst, p, V, 8 + u, i, 4, 1.0f);
            dst += 4;
        }
    /* v16 : attributs génériques 1..7 (emplacements 17..23), 4 flottants */
    for (u = 1; u < QGPU_VF_GEN_MAX; u++)
        if (fmt & QGPU_VF_GEN(u)) {
            va_fetch(dst, p, V, 16 + u, i, 4, 1.0f);
            dst += 4;
        }
}

static int va_scan_idx_scalar(const void *idx, unsigned long itype, long count,
                              unsigned long *minv, unsigned long *maxv);

/* Plage [min, max] des indices. 03/10 (POMPPC_GL_IDXVEC) : 16 et 32 bits par
   AltiVec (pomppc_vec.c) au-delà de 32 indices ; IDXVEC=2 compare au scalaire
   (exact par construction : min et max entiers). Même garde de faute que le
   scalaire (région pack_jmp de geom_draw_client). */
static int va_scan_idx(const void *idx, unsigned long itype, long count,
                       unsigned long *minv, unsigned long *maxv)
{
    int r;
    G.n_idx_scan++;
    G.n_idx_scan_n += count > 0 ? (unsigned long)count : 0;
    if (G.idxvec && count >= 32 && idx &&
        (itype == VA_GL_UINT || itype == VA_GL_USHORT)) {
        r = itype == VA_GL_UINT
            ? pomppc_vec_minmax_u32((const unsigned long *)idx, count, minv, maxv)
            : pomppc_vec_minmax_u16((const unsigned short *)idx, count, minv, maxv);
        G.n_idx_vec++;
        if (G.idxvec == 2) {
            unsigned long a = 0, b = 0;
            int rs = va_scan_idx_scalar(idx, itype, count, &a, &b);
            G.n_vec_chk++;
            if (rs != r || (r && (a != *minv || b != *maxv))) {
                G.n_vec_diff++;
                if (G.n_vec_diff <= 8)
                    gl_note("IDXVEC écart, image %lu : %ld indices type %lx à %p : "
                            "vectoriel %d [%lu, %lu], scalaire %d [%lu, %lu]\n",
                            G.n_frames, count, itype, idx, r, r ? *minv : 0UL,
                            r ? *maxv : 0UL, rs, a, b);
                *minv = a;              /* le scalaire fait foi */
                *maxv = b;
                return rs;
            }
        }
        return r;
    }
    return va_scan_idx_scalar(idx, itype, count, minv, maxv);
}

static int va_scan_idx_scalar(const void *idx, unsigned long itype, long count,
                              unsigned long *minv, unsigned long *maxv)
{
    unsigned long mn = ~0UL, mx = 0;
    long i;
    if (count <= 0 || !idx)
        return 0;
    if (itype == VA_GL_UBYTE) {
        const unsigned char *p = idx;
        for (i = 0; i < count; i++) {
            unsigned long v = p[i];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
    } else if (itype == VA_GL_USHORT) {
        const unsigned short *p = idx;
        for (i = 0; i < count; i++) {
            unsigned long v = p[i];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
    } else if (itype == VA_GL_UINT) {
        const unsigned long *p = idx;
        for (i = 0; i < count; i++) {
            unsigned long v = p[i];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
    } else {
        return 0;
    }
    *minv = mn;
    *maxv = mx;
    return 1;
}

static unsigned long va_idx_at(const void *idx, unsigned long itype, long i)
{
    if (itype == VA_GL_UBYTE)
        return ((const unsigned char *)idx)[i];
    if (itype == VA_GL_USHORT)
        return ((const unsigned short *)idx)[i];
    return ((const unsigned long *)idx)[i];
}

/* 24/09/2026 — DOOM 3 et Prey : un lot indexé de triangles dont la plage
 * [vmin, vmax] contient des sommets fous (cache de sommets d'idTech4 : les
 * trous entre les sommets référencés sont de la mémoire quelconque) partait
 * ENTIER chez Apple (« raw:arrays 30/48 », 5 fois par image, chaque fois une
 * relecture et un retéléversement de l'écran). Un sommet non référencé ne
 * dessine rien ; un sommet fou référencé gâche son triangle seulement : on
 * copie les indices en sautant les triangles qui touchent un sommet marqué.
 * Rend le nombre d'indices écrits. */
static long va_copy_idx_tri(void *dst, int use32, const void *idx, unsigned long itype,
                            long count, unsigned long base, const unsigned char *bad)
{
    long i, o = 0;
    for (i = 0; i + 2 < count; i += 3) {
        unsigned long a = va_idx_at(idx, itype, i) - base;
        unsigned long b = va_idx_at(idx, itype, i + 1) - base;
        unsigned long c = va_idx_at(idx, itype, i + 2) - base;
        if (bad[a] || bad[b] || bad[c])
            continue;
        if (use32) {
            ((unsigned long *)dst)[o] = a; ((unsigned long *)dst)[o + 1] = b;
            ((unsigned long *)dst)[o + 2] = c;
        } else {
            ((unsigned short *)dst)[o] = (unsigned short)a;
            ((unsigned short *)dst)[o + 1] = (unsigned short)b;
            ((unsigned short *)dst)[o + 2] = (unsigned short)c;
        }
        o += 3;
    }
    return o;
}

static void va_copy_idx16(unsigned short *dst, const void *idx,
                          unsigned long itype, long count, unsigned long base)
{
    long i;
    if (itype == VA_GL_UBYTE) {
        const unsigned char *p = idx;
        for (i = 0; i < count; i++)
            dst[i] = (unsigned short)(p[i] - base);
    } else if (itype == VA_GL_USHORT) {
        const unsigned short *p = idx;
        for (i = 0; i < count; i++)
            dst[i] = (unsigned short)(p[i] - base);
    } else {
        const unsigned long *p = idx;
        for (i = 0; i < count; i++)
            dst[i] = (unsigned short)(p[i] - base);
    }
}

static void va_copy_idx32(unsigned long *dst, const void *idx,
                          unsigned long itype, long count, unsigned long base)
{
    long i;
    if (itype == VA_GL_UBYTE) {
        const unsigned char *p = idx;
        for (i = 0; i < count; i++)
            dst[i] = p[i] - base;
    } else if (itype == VA_GL_USHORT) {
        const unsigned short *p = idx;
        for (i = 0; i < count; i++)
            dst[i] = p[i] - base;
    } else {
        const unsigned long *p = idx;
        for (i = 0; i < count; i++)
            dst[i] = p[i] - base;
    }
}

static void va_count_prims(unsigned long m, unsigned long n)
{
    switch (m) {
    case QGPU_PRIM_MODE_TRIANGLES:      G.n_tris += n / 3; break;
    case QGPU_PRIM_MODE_TRIANGLE_STRIP:
    case QGPU_PRIM_MODE_TRIANGLE_FAN:
    case QGPU_PRIM_MODE_POLYGON:        G.n_tris += n > 2 ? n - 2 : 0; break;
    case QGPU_PRIM_MODE_QUADS:          G.n_tris += (n / 4) * 2; break;
    case QGPU_PRIM_MODE_QUAD_STRIP:     G.n_tris += n > 3 ? (n / 2 - 1) * 2 : 0; break;
    case QGPU_PRIM_MODE_LINES:          G.n_lines += n / 2; break;
    case QGPU_PRIM_MODE_LINE_STRIP:     G.n_lines += n > 1 ? n - 1 : 0; break;
    case QGPU_PRIM_MODE_LINE_LOOP:      G.n_lines += n; break;
    default:                            G.n_points += n; break;
    }
}

/* P13 — CLÉ DE RÉUTILISATION D'UN TAMPON HÔTE (v14).
 *
 * Elle ne tenait compte que de (fmt, vmin, nverts). Or QGPU_VF_COLOR est
 * TOUJOURS posé, et la couleur vient de glColor quand le tableau de couleurs
 * est inactif : le même VBO redessiné après un glColor ressortait avec la
 * couleur du PREMIER passage. De même, deux maillages rangés dans le même VBO
 * à des pointeurs ou des pas différents, de même compte et de même format, se
 * mélangeaient. On récapitule donc tout ce que va_pack_vertex lit : par
 * attribut, le pointeur résolu, le pas, le type, le nombre de composantes et
 * la normalisation quand le tableau est actif ; les bits IEEE de la valeur
 * COURANTE quand il ne l'est pas.
 *
 * C'est une empreinte 32 bits, pas une égalité : une collision redessinerait
 * un maillage avec l'emballage du précédent. POMPPC_GL_VBO=0 coupe le cache.
 *
 * I5 (relecture du 24/09) : la clé se dérive du PLAN d'empaquetage
 * (va_plan_build), donc de tout ce qui est réellement empaqueté — générique 0
 * quand il tient lieu de position, texcoords 4..7, génériques 1..15 du
 * format — et non plus d'une liste fixe d'emplacements conventionnels. */
static unsigned long va_pack_key(const VaPlan *pl, unsigned long fmt)
{
    unsigned long k = (fmt ^ 0x9e3779b9UL) * 33UL + (unsigned long)var_draw;  /* couleur morte (27/09) */
    int j, c;

    for (j = 0; j < pl->n; j++) {
        const VaAttr *at = &pl->a[j];
        k = k * 33UL + (unsigned long)at->slot;
        k = k * 33UL + (unsigned long)at->dst_n;
        if (at->src) {
            k = k * 33UL + (unsigned long)at->src;
            k = k * 33UL + (unsigned long)at->stride;
            k = k * 33UL + at->type;
            k = k * 33UL + (unsigned long)at->src_n;
            k = k * 33UL + (unsigned long)at->bpc;
            k = k * 33UL + (unsigned long)at->norm;
        }
        /* valeur constante, ou courante de la couleur morte (is_color) ;
           des zéros pour un tableau ordinaire */
        for (c = 0; c < at->dst_n && c < 4; c++)
            k = k * 33UL + fbits(at->cur[c]);
    }
    return k;
}

/* 0 = pas de cache hôte (tableau client). 1 = réutilisable si le paquet match.
 * 2 = VBO, mais il faut re-emballer (FlushBuffer ou premier dessin).
 * I5 (relecture du 24/09) : position = l'emplacement que le plan a
 * réellement lu (16 si le générique 0 la remplace), puis tout attribut du
 * plan lu dans un tableau — génériques et unités 4..7 compris. */
static int va_host_ready(const unsigned char *V, const VaPlan *pl, PBuf **out)
{
    PBuf *pos, *b;
    unsigned long vbo;
    int j, dirty = 0;

    *out = 0;
    if (!G.hostbuf || !V || pl->n < 1)
        return 0;
    vbo = GLD_U32(V, VA_VBO(V, pl->a[0].slot));
    pos = buf_from_vbo(vbo);
    if (!pos)
        return 0;
    if (pos->dirty)
        dirty = 1;
    for (j = 1; j < pl->n; j++) {
        if (!pl->a[j].src)
            continue;                   /* constante : aucun tableau lu */
        vbo = GLD_U32(V, VA_VBO(V, pl->a[j].slot));
        if (!vbo)
            return 0;
        b = buf_from_vbo(vbo);
        if (!b)
            return 0;
        if (b->dirty)
            dirty = 1;
    }
    *out = pos;
    return dirty ? 2 : 1;
}

static void va_host_clean(const unsigned char *V, const VaPlan *pl, PBuf *pos)
{
    PBuf *b;
    int j;
    if (pos)
        pos->dirty = 0;
    if (!V)
        return;
    for (j = 1; j < pl->n; j++) {
        if (!pl->a[j].src)
            continue;
        b = buf_from_vbo(GLD_U32(V, VA_VBO(V, pl->a[j].slot)));
        if (b)
            b->dirty = 0;
    }
}

/* 0 = la commande n'a PAS été écrite (place manquante) : le dessin est perdu,
 * mais rien n'est corrompu. On ne peut pas vider le flux ici — `vtx_off` et
 * `ioff` désignent la moitié COURANTE, un vidage les ferait pointer ailleurs. */
static int emit_draw_client(PCtx *p, unsigned long mode, unsigned long nidx,
                            unsigned long nverts, unsigned long fmt, unsigned long gs,
                            unsigned long vtx_off, unsigned long ioff,
                            unsigned long itype_h, PBuf *hb)
{
    unsigned long *c;
    unsigned long need = (hb && hb->qid >= 0) ? QGPU_LEN_DRAW_RAW_BUF
                                              : QGPU_LEN_DRAW_RAW;
    int put_gs;
    close_raw();
    /* tailles des génériques : juste avant le dessin (close_raw a écrit la
       série Begin/End en attente, qui les lisait à 4) */
    put_gs = gs_stale(p, fmt, gs);
    if (put_gs)
        need += QGPU_LEN_SET_STATE;
    /* Mineur §2 : on écrivait sans vérifier, sur la seule marge résiduelle de
       reserve() — un mot au pire une fois close_raw() passé. */
    if (G.ncmd + need + QGPU_LEN_CTX > CMD_WORDS)
        return 0;
    if (G.bound != p) {
        c = G.cmd + G.ncmd;
        c[0] = QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX);
        c[1] = p->qctx;
        G.ncmd += QGPU_LEN_CTX;
        G.bound = p;
    }
    if (put_gs) {
        gs_put(G.cmd + G.ncmd, p, gs);
        G.ncmd += QGPU_LEN_SET_STATE;
    }
    c = G.cmd + G.ncmd;
    if (hb && hb->qid >= 0) {
        c[0] = QGPU_CMD_HDR(QGPU_OP_DRAW_RAW_BUF, QGPU_LEN_DRAW_RAW_BUF);
        c[1] = mode;
        c[2] = nidx ? nidx : nverts;
        c[3] = (unsigned long)hb->qid;
        c[4] = 0;
        c[5] = 0;
        c[6] = fmt;
        c[7] = QGPU_BUF_SHMEM;
        c[8] = nidx ? G.base + ioff : 0;
        c[9] = itype_h;
        c[10] = 0;
        c[11] = nverts;
        G.ncmd += QGPU_LEN_DRAW_RAW_BUF;
    } else {
        {   /* 23/09/2026 : voir la note jumelle dans close_raw */
            static unsigned long said;
            if (said < 3) {
                const float *v0 = (const float *)(G.win + VTX_OFF + vtx_off);
                said++;
                gl_note("DRAW_RAW tableaux #%lu image %lu : mode %lu n %lu fmt %lx v0 %g %g %g %g\n",
                        said, G.n_frames, mode, nverts, fmt, v0[0], v0[1], v0[2], v0[3]);
            }
        }
        c[0] = QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW);
        c[1] = mode;
        c[2] = nidx ? nidx : nverts;
        c[3] = G.base + VTX_OFF + vtx_off;
        c[4] = 0;
        c[5] = fmt;
        c[6] = nidx ? G.base + ioff : 0;
        c[7] = itype_h;
        c[8] = 0;
        c[9] = nverts;
        G.ncmd += QGPU_LEN_DRAW_RAW;
    }
    return 1;
}

static int quads_axis_aligned(const float *v, unsigned long n, unsigned long words)
{
    unsigned long i;
    if (!v || n < 4 || (n % 4) != 0 || words < 2)
        return 0;
    for (i = 0; i < n; i += 4) {
        const float *a = v + (i + 0) * words;
        const float *b = v + (i + 1) * words;
        const float *c = v + (i + 2) * words;
        const float *d = v + (i + 3) * words;
        float dx1 = b[0] - a[0], dy1 = b[1] - a[1];
        float dx2 = c[0] - b[0], dy2 = c[1] - b[1];
        float dy3 = d[1] - c[1];
        float dx4 = a[0] - d[0];
        if (!(dy1 > -1e-3f && dy1 < 1e-3f && dx2 > -1e-3f && dx2 < 1e-3f &&
              dy3 > -1e-3f && dy3 < 1e-3f && dx4 > -1e-3f && dx4 < 1e-3f))
            return 0;
        if ((dx1 > -1e-3f && dx1 < 1e-3f) || (dy2 > -1e-3f && dy2 < 1e-3f))
            return 0;
    }
    return 1;
}

/* ── v18 : DRAW_NATIVE — tableaux adossés à des VBO, sans empaquetage ──────
 *
 * DOOM 3 / Prey : 79 000 sommets idDrawVert (60 octets, entrelacés) par image
 * passaient par va_pack_planned (conversion en flottants qgpu, un sommet à la
 * fois, sur un G4 émulé), puis par BUF_SUBDATA. Ici, chaque VBO lu a sur
 * l'hôte un MIROIR BRUT (tranche d'une réserve, cf. raw_ensure), tenu à jour
 * par recopie memcpy des seules plages que gldFlushBuffer a salies ET que le
 * dessin lit ; le dessin ne transporte que des descripteurs (code, tampon,
 * offset, pas, type, taille|normalisé), l'hôte convertit.
 *
 * Mêmes attributs que l'empaqueteur : le PLAN (va_plan_build) — donc, sous
 * programme, seulement ce que le texte lit, et la position lue au générique 0
 * quand c'est lui qui la porte (décrite en code 0). Un attribut du plan SANS
 * tableau (valeur constante) n'est pas décrit : sa valeur, celle que
 * l'empaqueteur aurait recopiée (couleur morte → blanche…), part en
 * SET_CURRENT. Seules la normale, la couleur et les coordonnées de texture
 * s'y prêtent ; une position, un brouillard, une secondaire ou un générique
 * constants → empaquetage (l'hôte déduit de leur PRÉSENCE l'état GL :
 * GL_FOG_COORDINATE, GL_COLOR_SUM).
 *
 * Écarts assumés avec l'empaquetage, à la charge de l'hôte ou sans objet :
 *   — pas de filtre des sommets fous (raw_scan_nan / va_copy_idx_tri) : les
 *     trous du cache d'idTech4 dans [vmin, vmax] arrivent tels quels, l'hôte
 *     ASSAINIT à la conversion (NaN, infini, |v| ≥ 1e9) au lieu de refuser ;
 *   — pas de « couleur morte » par sommet (0,0,0,0 → couleur courante) : un
 *     rustine de WC3, dont les tableaux sont clients (jamais natifs) ;
 *   — pas de glyphes TRIANGLES → QUADS (WC3 encore, tableaux clients) ;
 *   — la clé QGPU_SK_GEN_SIZES n'est ni posée ni lue : la taille de chaque
 *     générique est dans son descripteur (la clé reste ce qu'elle était pour
 *     DRAW_RAW / DRAW_RAW_BUF, gs_stale la tient à jour là-bas).
 *
 * Rend -1 : pas pour ce chemin (l'appelant empaquette), 1 : dessiné. Tout ce
 * qui lit la mémoire de l'application (recopie, indices) tourne sous la garde
 * pack_jmp de geom_draw_client. */
typedef struct NatBuf {
    PBuf           *b;
    unsigned long   base, size, lo, hi; /* plage que le dessin lit */
} NatBuf;

static int nat_buf_add(NatBuf *nb, int *n, PBuf *b, unsigned long base,
                       unsigned long size, unsigned long lo, unsigned long hi)
{
    int i;
    for (i = 0; i < *n; i++)
        if (nb[i].b == b) {
            if (lo < nb[i].lo) nb[i].lo = lo;
            if (hi > nb[i].hi) nb[i].hi = hi;
            return i;
        }
    if (*n >= QGPU_NATTR_MAX + 1)
        return -1;
    nb[*n].b = b;
    nb[*n].base = base;
    nb[*n].size = size;
    nb[*n].lo = lo;
    nb[*n].hi = hi;
    return (*n)++;
}

static int nat_type_ok(unsigned type, int bpc)
{
    switch (type) {
    case VA_GL_BYTE: case VA_GL_UBYTE:     return bpc == 1;
    case VA_GL_SHORT: case VA_GL_USHORT:   return bpc == 2;
    case VA_GL_INT: case VA_GL_UINT:
    case VA_GL_FLOAT:                      return bpc == 4;
    case VA_GL_DOUBLE:                     return bpc == 8;
    default:                               return 0;
    }
}

/* Code de descripteur de l'entrée j du plan (emplacement GLEngine `slot`). */
static int nat_code(int j, int slot)
{
    if (j == 0)
        return QGPU_NATTR_POSITION;     /* emplacement 0, ou générique 0 (alias) */
    switch (slot) {
    case 1: return QGPU_NATTR_NORMAL;
    case 2: return QGPU_NATTR_COLOR;
    case 3: return QGPU_NATTR_FOG;
    case 4: return QGPU_NATTR_SEC_COLOR;
    default: break;
    }
    if (slot >= 8 && slot < 8 + QGPU_MAX_UNITS)
        return QGPU_NATTR_TEX(slot - 8);
    if (slot > 16 && slot < 16 + QGPU_VF_GEN_MAX)
        return QGPU_NATTR_GEN(slot - 16);
    return -1;
}

/* Valeur courante (QGPU_CUR_*) qui remplace un attribut constant, ou -1. */
static int nat_cur_of(int slot, int *n)
{
    if (slot == 1) {
        *n = 3;
        return QGPU_CUR_NORMAL;
    }
    if (slot == 2) {
        *n = 4;
        return QGPU_CUR_COLOR;
    }
    if (slot >= 8 && slot < 8 + QGPU_MAX_UNITS) {
        *n = 4;
        return QGPU_CUR_TEXCOORD0 + (slot - 8);
    }
    return -1;
}

/* A4, volet géométrie (POMPPC_GL_NATSHM) : un tableau CLIENT (hors VBO) lu
 * par un dessin. Ses octets [src + vmin·pas, src + vmax·pas + taille) sont
 * recopiés TELS QUELS dans la zone des sommets (memcpy, aucune conversion sur
 * le G4) et décrits en QGPU_BUF_SHMEM ; les tableaux entrelacés (plages qui se
 * chevauchent ou se touchent) partagent un bloc. Les descripteurs désignent
 * le sommet vmin : indexé, `premier` = vmin est la base des indices
 * (QGPU_CAP_GEOM_HOST) ; non indexé, premier = 0. */
typedef struct NatCli {
    const unsigned char *lo, *hi;       /* octets lus : [lo, hi) */
    int d;                              /* descripteur */
    int blk;                            /* bloc (après fusion) */
} NatCli;
#define NATSHM_GAP 64                   /* trou toléré entre deux plages d'un bloc */

/* 03/10 (POMPPC_GL_IDXLAZY, docs/d3-plugin-x86.md §2). Un dessin indexé dont
 * tous les attributs lus viennent de VBO à miroir PROPRE n'a pas besoin de sa
 * plage [vmin, vmax] : elle ne sert, dans geom_draw_native, qu'à (1) recopier
 * les plages sales qu'elle couvre — il n'y en a aucune — et (2) refuser un
 * indice qui sort du VBO (comportement indéfini en GL ; l'hôte, lui, borne la
 * lecture à son tampon et rend BAD_ARG non fatal au-delà). Sans tableau
 * client, les descripteurs désignent le sommet 0 et la commande est la même
 * octet pour octet que celle de l'ancienne voie. Propre = tranche assez
 * grande, même copie cliente qu'au dernier ajustement (sinon raw_ensure
 * salirait tout), aucune plage sale : exactement les cas où raw_ensure rend 1
 * sans rien toucher et où raw_sync ne recopie rien. */
static int nat_mirror_clean(const PBuf *b, unsigned long base, unsigned long size)
{
    return b && b->rp >= 0 && b->rp_cap >= size && b->raw_base == base && b->rd_n == 0;
}

static int nat_mirrors_clean(const unsigned char *V, const VaPlan *pl)
{
    int j;
    for (j = 0; j < pl->n; j++) {
        const VaAttr *at = &pl->a[j];
        unsigned long vbo, base, size;
        if (!at->src)
            continue;                   /* constant : SET_CURRENT ou repli, sans plage */
        vbo = GLD_U32(V, VA_VBO(V, at->slot));
        if (!vbo)
            return 0;                   /* tableau client : la recopie suit la plage */
        base = GLD_U32((unsigned char *)vbo, VBO_DATA);
        size = GLD_U32((unsigned char *)vbo, VBO_SIZE);
        if (!base || !size || size > RAWPOOL_BYTES ||
            !nat_mirror_clean(buf_from_vbo(vbo), base, size))
            return 0;
    }
    return 1;
}

/* IDXLAZY=2 : ce que l'ancienne voie aurait refusé avec la vraie plage
   (attribut hors de son VBO, plage trop large). 1 = mêmes décisions. */
static int nat_lazy_check(const unsigned char *V, const VaPlan *pl,
                          unsigned long vmin, unsigned long vmax)
{
    int j;
    if (vmax < vmin || vmax - vmin + 1 > QGPU_MAX_VERTS)
        return 0;
    for (j = 0; j < pl->n; j++) {
        const VaAttr *at = &pl->a[j];
        unsigned long vbo, base, size, off, stride;
        if (!at->src)
            continue;
        vbo = GLD_U32(V, VA_VBO(V, at->slot));
        base = GLD_U32((unsigned char *)vbo, VBO_DATA);
        size = GLD_U32((unsigned char *)vbo, VBO_SIZE);
        off = (unsigned long)at->src - base;
        stride = (unsigned long)at->stride;
        if ((unsigned long)at->src < base || off >= size || at->stride <= 0)
            continue;                   /* refusé par les deux voies */
        if (vmax && vmax > (size - off) / stride)
            return 0;
        if (off + vmax * stride + (unsigned long)(at->src_n * at->bpc) > size)
            return 0;
    }
    return 1;
}

static int geom_draw_native(PCtx *p, const unsigned char *V, const VaPlan *pl,
                            unsigned long mode, long first, long count,
                            unsigned long itype, const void *indices,
                            unsigned long vmin, unsigned long vmax, unsigned long nidx,
                            int lazy)
{
    NatBuf nb[QGPU_NATTR_MAX + 1];
    unsigned long d[QGPU_NATTR_MAX][QGPU_NATTR_WORDS];
    int dbuf[QGPU_NATTR_MAX];
    NatCli cl[QGPU_NATTR_MAX];
    const unsigned char *blo[QGPU_NATTR_MAX], *bhi[QGPU_NATTR_MAX];
    unsigned long boff[QGPU_NATTR_MAX], cbytes = 0, vbase = 0;
    int nd = 0, nn = 0, j, k, ib = -1, seen_vbo = 0, cn, w, ncl = 0, nblk = 0;
    int fwhy = 0;                       /* A4 : ligne du repli (note) */
    int ispill = 0;                     /* ZONES : indices dans l'arène */
    unsigned long isz = 0, ioff_b = 0, itype_h = QGPU_IDX_NONE, ibuf = QGPU_BUF_SHMEM;
    unsigned long ioff = 0, aoff, dbytes, ibytes, nverts, *c, *dst;
    unsigned long a[QGPU_LEN_SET_CURRENT - 1];

    if (!G.native || !V || !pl || pl->n < 1 || pl->n > QGPU_NATTR_MAX)
        return -1;
    if (lazy) {
        /* IDXLAZY : plage inutile si tous les miroirs lus sont propres ;
           sinon, le balayage d'avant (et ses refus, par l'appelant) */
        if (!nidx || !indices || !nat_mirrors_clean(V, pl)) {
            if (!nidx || !va_scan_idx(indices, itype, (long)nidx, &vmin, &vmax) ||
                vmax - vmin + 1 > QGPU_MAX_VERTS)
                { fwhy = __LINE__; goto fall; }
            lazy = 0;
        } else {
            G.n_idx_lazy++;
            G.n_idx_lazy_n += nidx;
            if (G.idxlazy == 2) {       /* contrôle : la vraie plage, jetée après */
                unsigned long a0 = 0, a1 = 0;
                G.n_idx_chk++;
                if (!va_scan_idx(indices, itype, (long)nidx, &a0, &a1) ||
                    !nat_lazy_check(V, pl, a0, a1)) {
                    G.n_idx_chk_diff++;
                    if (G.n_idx_chk_diff <= 8)
                        gl_note("IDXLAZY écart, image %lu : %lu indices, plage %lu..%lu "
                                "que l'ancienne voie aurait refusée (DRAW_NATIVE envoyé, "
                                "l'hôte borne)\n", G.n_frames, nidx, a0, a1);
                }
            }
            vmin = vmax = 0;
        }
    }
    nverts = vmax - vmin + 1;

    /* 1. Descripteurs : chaque attribut lu vient d'un VBO, dans ses bornes */
    for (j = 0; j < pl->n; j++) {
        const VaAttr *at = &pl->a[j];
        unsigned long vbo, base, size, off, stride, end;
        PBuf *b;
        int code;
        if (!at->src) {
            if (j == 0 || nat_cur_of(at->slot, &cn) < 0)
                { fwhy = __LINE__; goto fall; }
            continue;
        }
        vbo = GLD_U32(V, VA_VBO(V, at->slot));
        if (!vbo) {
            /* tableau client : recopié tel quel (A4), sinon l'empaquetage */
            unsigned long len;
            code = nat_code(j, at->slot);
            if (!G.natshm || code < 0 || !nat_type_ok(at->type, at->bpc) ||
                at->src_n < 1 || at->src_n > 4 || at->stride <= 0)
                { fwhy = __LINE__; goto fall; }
            stride = (unsigned long)at->stride;
            if (vmax - vmin > (0x7fffffffUL - 64) / stride)
                { fwhy = __LINE__; goto fall; }
            len = (vmax - vmin) * stride + (unsigned long)(at->src_n * at->bpc);
            cl[ncl].lo = at->src + vmin * stride;
            cl[ncl].hi = cl[ncl].lo + len;
            if (cl[ncl].hi < cl[ncl].lo)
                { fwhy = __LINE__; goto fall; }              /* bout de l'espace d'adressage */
            cl[ncl].d = nd;
            ncl++;
            dbuf[nd] = -1;
            d[nd][0] = (unsigned long)code;
            d[nd][1] = QGPU_BUF_SHMEM;
            d[nd][2] = 0;               /* après la recopie */
            d[nd][3] = stride;
            d[nd][4] = at->type;
            d[nd][5] = (unsigned long)at->src_n | (at->norm ? QGPU_NATTR_NORMALIZED : 0);
            nd++;
            continue;
        }
        seen_vbo = 1;
        code = nat_code(j, at->slot);
        b = buf_from_vbo(vbo);
        if (code < 0 || !b)
            { fwhy = __LINE__; goto fall; }
        base = GLD_U32((unsigned char *)vbo, VBO_DATA);
        size = GLD_U32((unsigned char *)vbo, VBO_SIZE);
        if (!base || !size || size > RAWPOOL_BYTES || (unsigned long)at->src < base)
            { fwhy = __LINE__; goto fall; }
        off = (unsigned long)at->src - base;
        stride = (unsigned long)at->stride;
        if (!nat_type_ok(at->type, at->bpc) || at->src_n < 1 || at->src_n > 4 ||
            at->stride <= 0 || off >= size)
            { fwhy = __LINE__; goto fall; }
        /* off + vmax·pas + taille ≤ taille logique, sans débordement 32 bits
           (IDXLAZY : plage inconnue, l'hôte borne ; [0, 0) ne recopie rien,
           le miroir étant propre) */
        if (!lazy && vmax && vmax > (size - off) / stride)
            { fwhy = __LINE__; goto fall; }
        end = lazy ? 0 : off + vmax * stride + (unsigned long)(at->src_n * at->bpc);
        if (end > size)
            { fwhy = __LINE__; goto fall; }
        k = nat_buf_add(nb, &nn, b, base, size, lazy ? 0 : off + vmin * stride, end);
        if (k < 0)
            { fwhy = __LINE__; goto fall; }
        dbuf[nd] = k;
        d[nd][0] = (unsigned long)code;
        d[nd][1] = 0;                   /* tampon hôte : après raw_ensure */
        d[nd][2] = off;                 /* + rp_off : après raw_ensure */
        d[nd][3] = stride;
        d[nd][4] = at->type;
        d[nd][5] = (unsigned long)at->src_n | (at->norm ? QGPU_NATTR_NORMALIZED : 0);
        nd++;
    }
    if (!seen_vbo && !ncl)
        return -1;
    if (ncl) {
        /* A4 : les descripteurs désignent le sommet vmin (base des indices) */
        vbase = vmin;
        /* fusion des plages : triées par début (≤ 24, insertion) */
        for (j = 1; j < ncl; j++) {
            NatCli t = cl[j];
            for (k = j; k > 0 && cl[k - 1].lo > t.lo; k--)
                cl[k] = cl[k - 1];
            cl[k] = t;
        }
        for (j = 0; j < ncl; j++) {
            if (nblk && cl[j].lo <= bhi[nblk - 1] + NATSHM_GAP) {
                if (cl[j].hi > bhi[nblk - 1])
                    bhi[nblk - 1] = cl[j].hi;
            } else {
                blo[nblk] = cl[j].lo;
                bhi[nblk] = cl[j].hi;
                nblk++;
            }
            cl[j].blk = nblk - 1;
        }
        for (k = 0; k < nblk; k++) {
            boff[k] = cbytes;
            cbytes += ((unsigned long)(bhi[k] - blo[k]) + 3) & ~3UL;
        }
        if (cbytes > VTX_LIMIT - VTX_OFF - 0x10000)
            { fwhy = __LINE__; goto fall; }                  /* plus grand que la zone : l'empaquetage */
    }

    /* 2. Indices : dans un VBO d'éléments lié (décrit tel quel), sinon
          recopiés dans la zone des indices (u8 → u16) */
    if (nidx) {
        unsigned long ev, base, size, p0;
        isz = itype == VA_GL_UINT ? 4 : itype == VA_GL_USHORT ? 2 :
              itype == VA_GL_UBYTE ? 1 : 0;
        if (!isz || !indices)
            { fwhy = __LINE__; goto fall; }
        ev = GLD_U32(V, VA_EBO);
        if (ev && isz > 1) {
            PBuf *e = buf_from_vbo(ev);
            base = GLD_U32((unsigned char *)ev, VBO_DATA);
            size = GLD_U32((unsigned char *)ev, VBO_SIZE);
            p0 = (unsigned long)indices;
            if (e && base && size && size <= RAWPOOL_BYTES && p0 >= base &&
                p0 - base < size && !((p0 - base) & (isz - 1)) &&
                nidx <= (size - (p0 - base)) / isz) {
                ioff_b = p0 - base;
                ib = nat_buf_add(nb, &nn, e, base, size, ioff_b, ioff_b + nidx * isz);
                if (ib < 0)
                    { fwhy = __LINE__; goto fall; }
            }
        }
        itype_h = isz == 4 ? QGPU_IDX_U32 : QGPU_IDX_U16;
    }

    /* 3. Miroirs : tranche, puis recopie de ce qui est sale ET lu. Peut vider
          le flux (arène, nouvelle réserve) : rien n'est encore écrit pour CE
          dessin. Un échec laisse des recopies justes et rend la main. */
    for (k = 0; k < nn; k++)
        if (!raw_ensure(p, nb[k].b, nb[k].size, nb[k].base) || !G.native ||
            !raw_sync(p, nb[k].b, nb[k].base, nb[k].size, nb[k].lo, nb[k].hi))
            { fwhy = __LINE__; goto fall; }
    /* IDXLAZY : la recopie des indices (VBO d'éléments) a pu vider le flux,
       et un vidage peut invalider des miroirs (rd_all) : ceux des sommets
       doivent être restés propres, sinon l'empaquetage (qui balaie). */
    if (lazy)
        for (j = 0; j < nd; j++)
            if (dbuf[j] >= 0 && !nat_mirror_clean(nb[dbuf[j]].b, nb[dbuf[j]].base,
                                                  nb[dbuf[j]].size))
                { fwhy = __LINE__; goto fall; }

    /* 4. Attributs constants du plan : leur valeur en SET_CURRENT (peut
          vider le flux, lui aussi) */
    for (j = 1; j < pl->n; j++) {
        const VaAttr *at = &pl->a[j];
        if (at->src)
            continue;
        w = nat_cur_of(at->slot, &cn);
        memset(a, 0, sizeof(a));
        a[0] = (unsigned long)w;
        put_f(a + 1, at->cur, cn);
        if ((p->nat_cur_ok & (1UL << w)) && !memcmp(p->nat_cur[w], a + 1, 4 * sizeof(a[0])))
            continue;
        send_cmd(p, QGPU_OP_SET_CURRENT, QGPU_LEN_SET_CURRENT, a);
        memcpy(p->nat_cur[w], a + 1, 4 * sizeof(a[0]));
        p->nat_cur_ok |= 1UL << w;
        /* geom_send_current croit l'hôte à la valeur GL brute : la faire
           renvoyer la prochaine fois qu'elle servira */
        if (w == QGPU_CUR_COLOR)
            memset(p->c_cur[0], 0xff, sizeof(p->c_cur[0]));
        else if (w == QGPU_CUR_NORMAL)
            memset(p->c_cur[1], 0xff, sizeof(p->c_cur[1]));
    }

    /* 5. Place : descripteurs dans la zone des sommets de la moitié courante,
          indices dans la sienne, commande — AUCUN vidage entre les trois (pas
          d'arène ici : arena_alloc peut vider, et les indices écrits avant
          partiraient dans l'autre moitié que la commande). */
    dbytes = (unsigned long)nd * QGPU_NATTR_WORDS * 4 + cbytes;
    ibytes = (nidx && ib < 0) ? nidx * (isz == 4 ? 4UL : 2UL) : 0;
    /* Finding 2 (relecture du 29/09) : sans vidage ci-dessous, rien n'avait
       attendu la fin d'une attente d'un autre fil (F9) avant d'écrire dans
       la moitié courante. Avant le test : G.ncmd, G.vtx, G.idx relus après. */
    stream_ready();
    /* ZONES (20/10) : des indices qui ne tiennent plus dans leur zone vont
       dans l'arène de la même moitié, si elle a la place — même soumission,
       aucun vidage entre eux et la commande (la place est constatée ici,
       verrou tenu, comme pour la zone des indices). DOOM 3 recopie ~1,8 Mio
       d'indices 32 bits par image : 256 Kio de zone, c'était 7 vidages. */
    ispill = ibytes && G.zones && (G.zones_force || ((G.idx + 3) & ~3UL) + ibytes > IDX_SIZE) &&
             ARENA_OFF + G.arena + ((ibytes + 3) & ~3UL) <= G.half;
    if (G.ncmd + QGPU_LEN_DRAW_NATIVE + QGPU_LEN_DRAW_RAW + 2 * QGPU_LEN_CTX + 8 > CMD_WORDS ||
        VTX_OFF + G.vtx + dbytes > VTX_LIMIT ||
        (ibytes && !ispill && ((G.idx + 3) & ~3UL) + ibytes > IDX_SIZE))
        flush();
    ispill = ibytes && G.zones && (G.zones_force || ((G.idx + 3) & ~3UL) + ibytes > IDX_SIZE) &&
             ARENA_OFF + G.arena + ((ibytes + 3) & ~3UL) <= G.half;
    if (G.ncmd + QGPU_LEN_DRAW_NATIVE + QGPU_LEN_DRAW_RAW + 2 * QGPU_LEN_CTX + 8 > CMD_WORDS ||
        VTX_OFF + G.vtx + dbytes > VTX_LIMIT ||
        (ibytes && !ispill && ((G.idx + 3) & ~3UL) + ibytes > IDX_SIZE))
        { fwhy = __LINE__; goto fall; }
    /* un vidage ci-dessus a pu rendre un refus de l'hôte (broken_all) :
       DRAW_NATIVE coupé, ou le contexte perdu */
    if (!G.native || p->broken || p->qctx < 0)
        { fwhy = __LINE__; goto fall; }
    close_raw();                        /* la série Begin/End en attente d'abord */
    if (ncl) {
        /* A4 : les octets de l'application, tels quels (lecture sous la
           garde pack_jmp de geom_draw_client : une faute jette le dessin
           avant qu'aucune commande ne soit écrite) */
        unsigned char *cb = G.win + VTX_OFF + G.vtx;
        for (k = 0; k < nblk; k++)
            memcpy(cb + boff[k], blo[k], (unsigned long)(bhi[k] - blo[k]));
        for (j = 0; j < ncl; j++)
            d[cl[j].d][2] = G.base + VTX_OFF + G.vtx + boff[cl[j].blk] +
                            (unsigned long)(cl[j].lo - blo[cl[j].blk]);
        G.vtx += cbytes;
        dbytes -= cbytes;
        G.n_natshm_draws++;
        G.n_natshm_bytes += cbytes;
    }
    dst = (unsigned long *)(G.win + VTX_OFF + G.vtx);
    for (j = 0; j < nd; j++) {
        if (dbuf[j] < 0) {              /* A4 : tableau client dans BAR0 */
            dst[0] = d[j][0];
            dst[1] = QGPU_BUF_SHMEM;
            dst[2] = d[j][2];
        } else {
            const PBuf *b = nb[dbuf[j]].b;
            dst[0] = d[j][0];
            dst[1] = (unsigned long)G.rp_qid[b->rp];
            /* A4 : désigné au sommet vbase (0 sans tableau client) */
            dst[2] = b->rp_off + d[j][2] + vbase * d[j][3];
        }
        dst[3] = d[j][3];
        dst[4] = d[j][4];
        dst[5] = d[j][5];
        dst += QGPU_NATTR_WORDS;
    }
    aoff = G.base + VTX_OFF + G.vtx;
    G.vtx += dbytes;
    if (nidx && ib >= 0) {
        ibuf = (unsigned long)G.rp_qid[nb[ib].b->rp];
        ioff = nb[ib].b->rp_off + ioff_b;
    } else if (nidx) {
        unsigned char *di;
        unsigned long irel;             /* offset dans la moitié courante */
        if (ispill) {
            irel = ARENA_OFF + G.arena;
            G.arena += (ibytes + 3) & ~3UL;
            G.n_idxspill++;
            G.idxspill_bytes += ibytes;
        } else {
            G.idx = (G.idx + 3) & ~3UL;
            irel = IDX_OFF + G.idx;
            G.idx += ibytes;
        }
        di = G.win + irel;
        if (isz == 1) {                 /* le contrat ne connaît pas u8 */
            const unsigned char *s8 = (const unsigned char *)indices;
            unsigned short *d16 = (unsigned short *)di;
            unsigned long q;
            for (q = 0; q < nidx; q++)
                d16[q] = s8[q];
        } else {
            memcpy(di, indices, ibytes);    /* grand-boutiste tel quel */
        }
        ibuf = QGPU_BUF_SHMEM;
        ioff = G.base + irel;
    }
    if (G.bound != p) {
        c = G.cmd + G.ncmd;
        c[0] = QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX);
        c[1] = p->qctx;
        G.ncmd += QGPU_LEN_CTX;
        G.bound = p;
    }
    c = G.cmd + G.ncmd;
    c[0] = QGPU_CMD_HDR(QGPU_OP_DRAW_NATIVE, QGPU_LEN_DRAW_NATIVE);
    c[1] = mode;
    c[2] = nidx ? nidx : (unsigned long)count;
    c[3] = ibuf;
    c[4] = ioff;
    c[5] = itype_h;
    /* indexé : base des indices (A4, 0 sans tableau client) ; non indexé :
       premier sommet, compté depuis le sommet que désignent les descripteurs */
    c[6] = nidx ? vbase : (unsigned long)first - vbase;
    c[7] = (unsigned long)nd;
    c[8] = aoff;
    G.ncmd += QGPU_LEN_DRAW_NATIVE;
    {
        static unsigned long said;
        if (said < 3) {
            const unsigned long *t = (const unsigned long *)(G.win + (aoff - G.base));
            said++;
            gl_note("DRAW_NATIVE #%lu image %lu : mode %lu n %lu ibuf %lx ioff %lx itype %lu "
                    "premier %lu, %d attributs, sommets %lu..%lu\n", said, G.n_frames,
                    c[1], c[2], c[3], c[4], c[5], c[6], nd, vmin, vmax);
            for (j = 0; j < nd; j++, t += QGPU_NATTR_WORDS)
                gl_note("   code %2lu tampon %lu offset %lu pas %lu type %04lx taille %lx\n",
                        t[0], t[1], t[2], t[3], t[4], t[5]);
        }
    }
    G.n_native_draws++;
    G.n_native_verts += lazy ? 0 : nverts;     /* IDXLAZY : plage inconnue */
    va_count_prims(mode, nidx ? nidx : (unsigned long)count);
    p->color = HOST_NEWER;
    if (writes_depth(p))
        p->depth = HOST_NEWER;
    return 1;

fall:
    if (seen_vbo)
        G.n_native_fall++;
    if (ncl)
        G.n_natshm_fall++;
    if (G.natshm) {                     /* A4 : pourquoi l'empaquetage (8 fois) */
        static int told;
        if (told < 8) {
            told++;
            gl_note("NATSHM repli ligne %d : %d attributs du plan, %d clients, VBO %d, "
                    "mode %lu n %ld indexé %d, sommets %lu..%lu\n", fwhy, pl->n, ncl,
                    seen_vbo, mode, count, nidx != 0, vmin, vmax);
        }
    }
    return -1;
}

/* ─────────── lot 2 du verdict unique (TODO.md §2) ───────────
 * pomppc_geom_dispatch calcule le verdict (geom_ok, texture_ok, geom_format,
 * va_gen_sizes) et le range dans le PCtx avec la clé de ce qu'il a lu ;
 * geom_draw_client_unsafe le reprend si la clé n'a pas bougé au lieu de le
 * recalculer (207 des 818 échantillons de sample-nat.txt étaient ce double
 * calcul). La clé ne recopie pas l'état GL que GLEngine signale lui-même par
 * un gldUpdateDispatch (mélange, pochoir, environnements, liaisons…) : elle
 * porte ce qui peut bouger SANS dispatch — l'image (les mémoires « une fois
 * par image » de texture_uploadable et upload_texture), l'époque des textures
 * (vd_epoch), l'état du plugin et du contexte, le VAO et ses masques, le
 * drawable, l'étage de sommets de GLEngine, les programmes (objets courants
 * et ce que le plugin en sait : refus, texte compilé, texte relu).
 * POMPPC_GL_VERDICTCHECK=1 recalcule quand même à chaque reprise et note
 * chaque écart (lignes VERDICT) ; POMPPC_GL_VERDICT=0 recalcule toujours. */
static struct {
    unsigned long reuse, recalc;        /* sur la période */
    unsigned long chk_same, chk_diff;
    /* lot 3 (dispatch), sur la période : court-circuités (sous VERDICTCHECK :
       qui l'auraient été, et ont été recalculés pour contrôle), recalculés
       (bloc non neutre, clé changée, pas de verdict ok gardé), écarts */
    unsigned long wl_skip, wl_blk, wl_key, wl_none, wl_same, wl_diff;
    unsigned long wl_skip_all, wl_diff_all;
    unsigned long wl_uonly, wl_usame;   /* sous COUNT : non neutres par les
                                           seules unités (+0x04), dont table des
                                           unités identique (piste, pas admis) */
    unsigned long wl_unif;              /* 30/09 : court-circuités qui portaient
                                           le bit glUniform (+0x0c 0x04000000) */
    unsigned long wl_uonly_unif;        /* sous COUNT, WLUNIF=0 : non neutres par
                                           ce seul bit (ce que WLUNIF=1 prendrait,
                                           clé permettant) */
    unsigned long told;                 /* écarts notés en détail (toute la vie) */
    unsigned long diff_all;             /* écarts (toute la vie) */
    unsigned long reuse_all, recalc_all, same_all;  /* toute la vie */
} VD;
#define VD_TOLD 24

static void vd_key_of(PCtx *p, unsigned long *k)
{
    unsigned char *g = gls(p), *gc = gctx_of(p), *V;
    int i = 0, t;

    memset(k, 0, sizeof(unsigned long) * VKEY_WORDS);
    k[i++] = G.n_frames;
    k[i++] = vd_epoch;
    k[i++] = (unsigned long)G.state;
    k[i++] = (p->broken ? 1UL : 0) | (p->geom_lost ? 2UL : 0);
    k[i++] = (unsigned long)p->qctx;
    k[i++] = (unsigned long)p->cfg;
    k[i++] = (unsigned long)g;
    V = g ? (unsigned char *)GLD_U32(g, GS_VAO) : 0;
    k[i++] = (unsigned long)V;
    k[i++] = V ? GLD_U32(V, VA_EN_HI) : 0;
    k[i++] = V ? GLD_U32(V, VA_EN_LO) : 0;
    if (p->ctx) {
        k[i++] = GLD_U32(p->ctx, CTX_TEXUNITS);
        k[i++] = GLD_U32(p->ctx, CTX_WIDTH) ^ (GLD_U32(p->ctx, CTX_HEIGHT) << 16);
        k[i++] = GLD_U32(p->ctx, CTX_ROWPIX);
        k[i++] = (unsigned long)sw_color(p);
    }
    k[i++] = (unsigned long)gc;
    if (gc) {
        k[i++] = GLD_U32(gc, 0x4e1c);
        k[i++] = GLD_U32(gc, GC_GLSL_ACTIVE);
        k[i++] = GLD_U32(gc, GC_PROG_CUR(0));
        k[i++] = GLD_U32(gc, GC_PROG_CUR(1));
        k[i++] = (unsigned long)GC_PROG_ON(gc, 0) | ((unsigned long)GC_PROG_ON(gc, 1) << 8);
    }
    prog_state(p);                      /* ce que geom_ok et texture_ok liraient */
    for (t = 0; t < 2; t++) {
        const PProg *r = t ? p->fp_rec : p->vp_rec;
        k[i++] = (unsigned long)r | (unsigned long)(t ? p->fp_on : p->vp_on);
        if (!r)
            continue;
        k[i++] = (unsigned long)r->refused | ((unsigned long)r->fp_units_bad << 1) |
                 ((unsigned long)r->text_dirty << 2) | ((unsigned long)(r->id & 0xffff) << 16);
        k[i++] = (unsigned long)r->text_sent ^ (r->len_sent << 20);
        k[i++] = (unsigned long)r->parsed_text ^ (r->parsed_len << 20);
    }
    /* v21 : programme GLSL (refus de l'hôte, unités échantillonnées) */
    if (p->glsl_rec) {
        k[i++] = (unsigned long)p->glsl_rec->refused | ((unsigned long)p->glsl_rec->sent << 1);
        k[i++] = p->glsl_rec->units_lo ^ (p->glsl_rec->units_hi * 31);
        /* 30/09 (glUniform neutre) : entrées de sommet du programme et
           empreinte qui les a données — une nouvelle liaison du programme
           courant (_updateShaderState, même bit que glUniform) change le
           format de sommet sans changer d'objet. */
        k[i++] = p->glsl_rec->vrec.vp_need;
        k[i++] = p->glsl_rec->need_sig;
    }
}

/* Range le verdict (dispatch, ou dessin qui a recalculé). La clé est prise
   APRÈS le calcul : texture_ok a pu téléverser (et faire avancer l'époque). */
static void vd_store_k(PCtx *p, int ok, const TexInfo *ti, unsigned long fmt, unsigned long gs,
                       const unsigned long *key);
static void vd_store(PCtx *p, int ok, const TexInfo *ti, unsigned long fmt, unsigned long gs)
{
    vd_store_k(p, ok, ti, fmt, gs, 0);
}

/* 21/10 (DISPFAST) : les mots de tête de la clé, ceux que le plugin lui-même
   peut faire bouger pendant un verdict (téléversement, vidage, perte du
   contexte) ; le reste est lu dans GLEngine et dans les programmes, que le
   verdict ne touche pas — c'est le fil de l'application qui est dans le
   plugin, verrou tenu. */
#define VKEY_HEAD 7
static void vd_key_head(PCtx *p, unsigned long *k)
{
    k[0] = G.n_frames;
    k[1] = vd_epoch;
    k[2] = (unsigned long)G.state;
    k[3] = (p->broken ? 1UL : 0) | (p->geom_lost ? 2UL : 0);
    k[4] = (unsigned long)p->qctx;
    k[5] = (unsigned long)p->cfg;
    k[6] = (unsigned long)gls(p);
}

/* key : la clé déjà calculée pour ce verdict (DISPFAST), ou 0 : la calculer. */
static void vd_store_k(PCtx *p, int ok, const TexInfo *ti, unsigned long fmt, unsigned long gs,
                       const unsigned long *key)
{
    p->vd_ok = ok ? 1 : 0;
    if (ok) {
        p->vd_ti = *ti;
        p->vd_norm = 0;                 /* 22/10 (BEGINVD) : unités coupées à remettre à zéro */
        p->vd_fmt = fmt;
        p->vd_gs = gs;
    } else {
        memset(&p->vd_ti, 0, sizeof(p->vd_ti));
        p->vd_fmt = p->vd_gs = 0;
    }
    if (key) {
        memcpy(p->vd_key, key, sizeof(p->vd_key));
        G.n_df_key++;
        if (G.dispfast >= 2) {          /* contrôle : la clé recalculée */
            unsigned long k2[VKEY_WORDS];
            vd_key_of(p, k2);
            G.n_df_key_chk++;
            if (memcmp(k2, p->vd_key, sizeof(k2)) != 0) {
                G.n_df_key_diff++;
                memcpy(p->vd_key, k2, sizeof(k2));
            }
        }
    } else {
        vd_key_of(p, p->vd_key);
    }
    p->vd_valid = 1;
    if (G.count) {                      /* lot 3 : piste des unités */
        unsigned long units = p->ctx ? GLD_U32(p->ctx, CTX_TEXUNITS) : 0;
        if (units)
            memcpy(p->vd_units, (const void *)units, sizeof(p->vd_units));
        else
            memset(p->vd_units, 0, sizeof(p->vd_units));
    }
}

/* VERDICTCHECK : le verdict recalculé (ok, ti, fmt, gs ; `bumped` : le
   recalcul a fait avancer l'époque, donc fait un travail de texture que la
   reprise aurait sauté) comparé au verdict gardé. */
static void vd_check(PCtx *p, int fresh, int ok, const TexInfo *ti, unsigned long fmt,
                     unsigned long gs, int bumped)
{
    vd_check_at(p, fresh ? "1er dessin après le dispatch" : "dessin sans dispatch", 0,
                ok, ti, fmt, gs, bumped);
}

/* Lot 3 : même comparaison, au dispatch (disp = 1) ou au dessin. */
static void vd_check_at(PCtx *p, const char *where, int disp, int ok, const TexInfo *ti,
                        unsigned long fmt, unsigned long gs, int bumped)
{
    unsigned long s0[QGPU_MAX_UNITS][5], s1[QGPU_MAX_UNITS][5], du = 0;
    int u, dok, dfmt, dgs;

    ok = ok ? 1 : 0;
    dok = ok != p->vd_ok;
    dfmt = !dok && ok && fmt != p->vd_fmt;
    dgs = !dok && ok && gs != p->vd_gs;
    if (!dok && ok) {
        cnt_ti_sig(ti, s1);
        cnt_ti_sig(&p->vd_ti, s0);
        for (u = 0; u < QGPU_MAX_UNITS; u++)
            if (memcmp(s0[u], s1[u], sizeof(s0[u])) != 0)
                du |= 1UL << u;
    }
    if (!dok && !dfmt && !dgs && !du && !bumped) {
        if (disp)
            VD.wl_same++;
        else
            VD.chk_same++;
        return;
    }
    if (disp) {
        VD.wl_diff++;
        VD.wl_diff_all++;
    } else {
        VD.chk_diff++;
    }
    VD.diff_all++;
    if (VD.told < VD_TOLD) {
        VD.told++;
        gl_note("VERDICT écart%s, image %lu (%s) : ok %d -> %d, format %08lx -> %08lx, "
                "génériques %08lx -> %08lx, unités différentes 0x%02lx%s ; époque %lu, "
                "VAO %08lx en %08lx/%08lx, vp %d fp %d\n",
                disp ? " dispatch" : "", G.n_frames, where, p->vd_ok, ok,
                p->vd_fmt, ok ? fmt : 0UL, p->vd_gs, ok ? gs : 0UL, du,
                bumped ? ", le recalcul a touché une texture" : "",
                vd_epoch, p->vd_key[7], p->vd_key[8], p->vd_key[9], p->vp_on, p->fp_on);
        for (u = 0; u < QGPU_MAX_UNITS; u++)
            if (du & (1UL << u))
                gl_note("   unité %d : gardé tex %08lx env %04lx %08lx cb %08lx %08lx, "
                        "recalculé tex %08lx env %04lx %08lx cb %08lx %08lx\n", u,
                        s0[u][0], s0[u][1], s0[u][2], s0[u][3], s0[u][4],
                        s1[u][0], s1[u][1], s1[u][2], s1[u][3], s1[u][4]);
    }
}

/* 03/10 (docs/d3-plugin-x86.md) : compteurs cumulés des trois leviers de
   l'étape 3, une ligne D3X — seulement si l'un d'eux est allumé. */
static void d3x_note(const char *why, unsigned long frame)
{
    if (!G.idxlazy && !G.idxvec && !G.dispone && !G.unitvd && !G.stpatch)
        return;
    gl_note("D3X %s %lu : indices (idxlazy %d, idxvec %d) %lu dessins balayés "
            "(%lu indices, %lu par AltiVec), %lu natifs sans balayage (%lu indices), "
            "%lu balayés après coup ; contrôle %lu, %lu écarts, AltiVec %lu contrôlés, "
            "%lu écarts | dispatch (dispone %d) %lu crochetages sautés, %lu complets | "
            "verdict par unité (unitvd %d) %lu repris (%lu unités refaites), %lu "
            "complets ; contrôle %lu identiques, %lu écarts\n",
            why, frame, G.idxlazy, G.idxvec, G.n_idx_scan, G.n_idx_scan_n, G.n_idx_vec,
            G.n_idx_lazy, G.n_idx_lazy_n, G.n_idx_late, G.n_idx_chk, G.n_idx_chk_diff,
            G.n_vec_chk, G.n_vec_diff, G.dispone, G.n_hook_skip, G.n_hook_full,
            G.unitvd, G.n_uv_take, G.n_uv_units, G.n_uv_full, G.n_uv_chk_same,
            G.n_uv_chk_diff);
    if (G.uvwide)                       /* 23/10 (docs/plugin-allegement.md §7) */
        gl_note("UVW %s %lu : uvwide %d, %lu reprises élargies (%lu unités refaites, "
                "%lu texturage éteint, %lu sans unité désignée) ; contrôle %lu "
                "identiques, %lu écarts\n", why, frame, G.uvwide, G.n_uvw_take,
                G.n_uvw_units, G.n_uvw_off, G.n_uvw_nounit, G.n_uvw_chk_same,
                G.n_uvw_chk_diff);
    if (G.dispfast || G.progmemo || G.mtxdirty || G.stunit || G.displock)
        gl_note("D3P %s %lu : dispfast %d, %lu clés reprises (contrôle %lu, %lu écarts) | "
                "progmemo %d, %lu reprises, %lu recherches | mtxdirty %d, %lu comparaisons "
                "sautées, %lu faites, %lu écarts | stunit %d, %lu séries partielles "
                "(%lu unités), contrôle %lu, %lu écarts | displock %d, %lu dispatches\n",
                why, frame, G.dispfast, G.n_df_key, G.n_df_key_chk, G.n_df_key_diff,
                G.progmemo, G.n_pm_hit, G.n_pm_miss, G.mtxdirty, G.n_md_skip, G.n_md_cmp,
                G.n_md_chk_diff, G.stunit, G.n_su_part, G.n_su_units, G.n_su_chk,
                G.n_su_chk_diff, G.displock, G.n_dl_fast);
    if (G.beginvd || G.lightdirty)      /* 22/10 (docs/plugin-allegement.md §3) */
        gl_note("BEG %s %lu : beginvd %d, %lu verdicts repris au glBegin, %lu refaits ; "
                "contrôle %lu, %lu écarts | lightdirty %d, %lu comparaisons des lumières "
                "sautées, %lu faites, %lu écarts\n", why, frame, G.beginvd, G.n_bv_take,
                G.n_bv_full, G.n_bv_chk, G.n_bv_diff, G.lightdirty, G.n_ld_skip,
                G.n_ld_cmp, G.n_ld_chk_diff);
    gl_note("ZONES %s %lu : zones %d (forcé %d, flux %lu Kio), %lu dessins aux indices "
            "dans l'arène (%lu Kio), %lu soumissions, %lu barrières attendues (%.2f ms)\n",
            why, frame, G.zones, G.zones_force, G.zl_cmd_bytes >> 10, G.n_idxspill,
            G.idxspill_bytes >> 10, G.n_submits, G.n_waits, G.t_wait * 1000);
    if (G.stpatch)
        gl_note("STPATCH %s %lu : mode %d, %lu blocs remplacés par %lu clés, "
                "%lu blocs complets, contrôle %lu candidats, %lu écarts, "
                "%lu références changées pendant reserve ; refus cache %lu, en-tête %lu, "
                "autres champs %lu, enum %lu\n", why, frame, G.stpatch,
                G.n_stp_take, G.n_stp_keys, G.n_stp_full, G.n_stp_chk,
                G.n_stp_diff, G.n_stp_race, G.n_stp_cache, G.n_stp_header,
                G.n_stp_other, G.n_stp_enum);
}

/* À chaque échange (stats_frame, verrou tenu). */
static void vd_frame(void)
{
    if (G.n_frames % CNT_PERIOD != 0)
        return;
    if (G.rawsane || G.natshm) {        /* A4, volet géométrie (cumuls) */
        gl_note("GEOMHOST image %lu : %lu DRAW_RAW_SANE, %lu dessins de tableaux clients "
                "natifs (%lu Kio recopiés), %lu retombés sur l'empaquetage\n",
                G.n_frames, G.n_rawsane, G.n_natshm_draws, G.n_natshm_bytes >> 10,
                G.n_natshm_fall);
    }
    d3x_note("image", G.n_frames);
    if (G.vcheck || G.count || G.stcheck) {
        gl_note("VERDICT image %lu : %lu repris, %lu recalculés (clé changée ou sans "
                "verdict) ; contrôle : %lu identiques, %lu écarts (%lu depuis le début)\n",
                G.n_frames, VD.reuse, VD.recalc, VD.chk_same, VD.chk_diff, VD.diff_all);
        gl_note("VERDICT image %lu dispatch (liste blanche %s) : %lu court-circuités, "
                "%lu recalculés (bloc non neutre %lu, clé changée %lu, sans verdict ok %lu) ; "
                "contrôle : %lu identiques, %lu écarts (%lu depuis le début)\n",
                G.n_frames, G.wl ? "allumée" : "éteinte", VD.wl_skip,
                VD.wl_blk + VD.wl_key + VD.wl_none, VD.wl_blk, VD.wl_key, VD.wl_none,
                VD.wl_same, VD.wl_diff, VD.wl_diff_all);
        if (G.stskip || G.stcheck)
            gl_note("STATE image %lu : %lu sautés, %lu calculés ; contrôle : %lu identiques, "
                    "%lu écarts (%lu depuis le début)\n", G.n_frames, STC.skip, STC.full,
                    STC.same, STC.diff, STC.diff_all);
        if (G.stblk)
            gl_note("STATEBLK image %lu : %lu blocs (contrôle %d), %lu clés chaudes, "
                    "%lu unités reprises ; contrôle des unités : %lu reprises vérifiées, "
                    "%lu écarts (%lu depuis le début)\n", G.n_frames, STC.blk,
                    G.stblk_check, STC.hot, STC.hot_skip, STC.hot_chk, STC.hot_diff,
                    STC.hot_diff_all);
        if (G.texmemo)
            gl_note("TEXMEMO image %lu : %lu relevés (%lu unités sans table), %lu repris, "
                    "%lu textures gardées ; contrôle : %lu identiques, %lu textures identiques, "
                    "%lu écarts (%lu depuis le début)\n", G.n_frames, USC.fill, USC.unit_hit,
                    USC.hit, USC.tex_hit, USC.same, USC.tex_same, USC.diff, USC.diff_all);
        if (G.count)
            gl_note("VERDICT image %lu dispatch : %lu non neutres par les seules unités "
                    "(+0x04), dont %lu à table des unités identique\n",
                    G.n_frames, VD.wl_uonly, VD.wl_usame);
        gl_note("VERDICT image %lu glUniform (wlunif %d) : %lu court-circuités avec le bit "
                "0x04000000 ; %lu non neutres par ce seul bit\n",
                G.n_frames, G.wlunif, VD.wl_unif, VD.wl_uonly_unif);
    }
    VD.reuse_all += VD.reuse;
    VD.recalc_all += VD.recalc;
    VD.same_all += VD.chk_same;
    VD.wl_skip_all += VD.wl_skip;
    VD.reuse = VD.recalc = VD.chk_same = VD.chk_diff = 0;
    VD.wl_skip = VD.wl_blk = VD.wl_key = VD.wl_none = VD.wl_same = VD.wl_diff = 0;
    VD.wl_uonly = VD.wl_usame = 0;
    VD.wl_unif = VD.wl_uonly_unif = 0;
    USC.fill = USC.hit = USC.same = USC.diff = 0;
    USC.tex_hit = USC.tex_same = USC.unit_hit = 0;
    STC.skip = STC.full = STC.same = STC.diff = 0;
    STC.blk_all += STC.blk;
    STC.blk = STC.hot = 0;
    STC.hot_skip = STC.hot_diff = STC.hot_chk = 0;
}

/* Bilan de toute la vie du processus (VERDICTCHECK), à la destruction d'un
   contexte : gltest ne fait pas 500 images. */
static void vd_total(const char *why)
{
    if (G.rawsane || G.natshm)          /* A4 : bilan de toute la vie (gltest) */
        gl_note("GEOMHOST total (%s, image %lu) : %lu DRAW_RAW_SANE, %lu dessins de "
                "tableaux clients natifs (%lu Kio recopiés), %lu retombés sur l'empaquetage\n",
                why, G.n_frames, G.n_rawsane, G.n_natshm_draws, G.n_natshm_bytes >> 10,
                G.n_natshm_fall);
    d3x_note(why, G.n_frames);          /* 03/10 : bilan cumulé (gltest) */
    if (G.stblk)                        /* A4 : preuve que la voie a servi */
        gl_note("STATEBLK total (%s, image %lu) : %lu blocs (contrôle %d), unités : "
                "%lu écarts\n", why, G.n_frames, STC.blk_all + STC.blk, G.stblk_check,
                STC.hot_diff_all);
    if (!G.vcheck && !G.stcheck)
        return;
    gl_note("VERDICT total (%s, image %lu) : %lu repris, %lu recalculés ; contrôle : "
            "%lu identiques, %lu écarts ; dispatch : %lu court-circuités, %lu écarts ; "
            "texmemo %d : %lu écarts ; stskip %d : %lu écarts\n",
            why, G.n_frames, VD.reuse_all + VD.reuse, VD.recalc_all + VD.recalc,
            VD.same_all + VD.chk_same, VD.diff_all, VD.wl_skip_all + VD.wl_skip,
            VD.wl_diff_all, G.texmemo, USC.diff_all, G.stskip, STC.diff_all);
}

/* Cœur du canal tableaux. Verrou déjà tenu. 1 = traité (même si n=0). */
static int geom_draw_client_unsafe(PCtx *p, long indexed, unsigned long mode,
                                   long first, long count, unsigned long itype,
                                   const void *indices);

static int geom_draw_client(PCtx *p, long indexed, unsigned long mode,
                            long first, long count, unsigned long itype,
                            const void *indices)
{
    int r;
    sigjmp_buf jb;                      /* finding 1 (29/09) : sur NOTRE pile */
    if (G.count)                        /* lot 0 : un dessin par tableaux */
        cnt_draw(p, 0);
    if (G.bd_on && bd_in()) {           /* relevé R4 */
        fprintf(stderr, "BLOC dessin %s %ld\n", indexed ? "indexé" : "tableaux", count);
        fflush(stderr);
    }
    if (sigsetjmp(jb, 0) != 0) {           /* 0 : pas de sigprocmask par dessin (5 % du fil !) ;
                                               SA_NODEFER dans le crochet rend le retour sûr */
        static unsigned long told;
        pack_jmp_on = 0;
        if (told < 5) {
            const VaPlan *pl = (const VaPlan *)dbg_plan;
            int j;
            told++;
            gl_note("ARRAYS faute de lecture en %08lx (lot %ld sommets, mode %lu, indexe %ld, "
                    "premier %ld, i %lu/%lu vmin %lu fmt %lx) : lot JETE\n",
                    pack_fault_addr, count, mode, indexed, first,
                    dbg_vtx_i, dbg_vtx_n, dbg_vmin, dbg_fmt);
            for (j = 0; pl && j < pl->n; j++)
                gl_note("   attr %d : src %08lx pas %ld bpc %d n %d/%d type %x\n", j,
                        (unsigned long)pl->a[j].src, pl->a[j].stride, pl->a[j].bpc,
                        pl->a[j].src_n, pl->a[j].dst_n, pl->a[j].type);
        }
        /* Refuser enverrait le lot au rendu d'Apple, qui meurt (Bus error) sur
           une texture DXT à mipmaps (S3TC annoncé) : le lot est JETÉ. Un lot
           qu'on ne peut pas lire est presque toujours un lot fou. */
        dbg_plan = 0;
        G.n_geomdrop++;
        G.n_dropped_fault++;            /* I9 (relecture du 24/09) */
        return 1;
    }
    crash_hook_fresh();                 /* Prey : gestionnaires avant la 1re image */
    pack_thr = self_thr();              /* P3 (relecture du 24/09) ; lot 1 */
    pack_jb = &jb;
    pack_jmp_on = 1;
    r = geom_draw_client_unsafe(p, indexed, mode, first, count, itype, indices);
    pack_jmp_on = 0;
    return r;
}

/* R1 (relecture du 24/09) : POMPPC_GL_TRIFILTER lu une fois, pas à chaque lot. */
static int trifilter_on(void)
{
    static long on = -1;
    if (on < 0) {
        const char *e = getenv("POMPPC_GL_TRIFILTER");
        on = (e && e[0] == '0') ? 0 : 1;
    }
    return (int)on;
}

static int geom_draw_client_unsafe(PCtx *p, long indexed, unsigned long mode,
                                   long first, long count, unsigned long itype,
                                   const void *indices)
{
    unsigned char *V, *g;
    TexInfo ti;
    unsigned long fmt, words, vmin, vmax, nverts, nidx, ioff, itype_h;
    unsigned long vtx_off, packed, *c, key, gs;
    unsigned long vk[VKEY_WORDS];
    float *dst;
    PBuf *hb;
    int host, reuse, filter_bad = 0, vd_same = 0, fresh, lazy = 0;
    long i;
    static VaPlan plan;                 /* verrou tenu : une seule à la fois */

    if (count <= 0)
        return 1;
    if (!p || mode > QGPU_PRIM_MODE_POLYGON)
        return 0;
    g = gls(p);
    V = g ? (unsigned char *)GLD_U32(g, GS_VAO) : 0;
    /* v16 : sous programme, le générique 0 tient lieu de position */
    if (!V || !(va_enabled(V, 0) || (G.prog && p->vp_on && va_enabled(V, 16))))
        return no(NO_G_ARRAY, 0, (unsigned long)count);
    /* Lot 2 : le verdict du dispatch vaut-il encore ? */
    fresh = p->vd_fresh;
    p->vd_fresh = 0;
    if (G.verdict && p->vd_valid) {
        vd_key_of(p, vk);
        vd_same = memcmp(vk, p->vd_key, sizeof(vk)) == 0;
    }
    if (vd_same && !G.vcheck) {
        /* repris : ni geom_ok, ni texture_ok, ni geom_format, ni va_gen_sizes */
        VD.reuse++;
        if (!p->vd_ok)
            return 0;
        if (!ensure_surface(p))
            return 0;
        ti = p->vd_ti;
        if (!prog_sync(p))              /* v16 : programme refusé par l'hôte */
            return 0;
        fmt = p->vd_fmt;
        gs = p->vd_gs;
    } else {
        /* recalculé (clé changée, pas de verdict, VERDICT=0 ou contrôle).
           Même ordre et même court-circuit qu'avant (geom_ok, ensure_surface,
           texture_ok) ; les branches ne font en plus que prévenir les
           compteurs du lot 0 (un refus de surface n'est pas un verdict : non
           compté) et le contrôle du lot 2. */
        unsigned long ep0 = vd_epoch;
        if (vd_same)
            VD.reuse++;                 /* contrôle : compté comme repris */
        else
            VD.recalc++;
        us_open();                      /* mémoire des unités, le temps du verdict */
        if (!geom_ok(p)) {
            us_close();
            if (G.count && !vd_same)
                cnt_check(p, 0, 0, 0);
            if (vd_same)
                vd_check(p, fresh, 0, 0, 0, 0, vd_epoch != ep0);
            else if (G.verdict)
                vd_store(p, 0, 0, 0, 0);
            return 0;
        }
        if (!ensure_surface(p)) {
            us_close();
            return 0;
        }
        if (!texture_ok(p, &ti)) {
            us_close();
            if (G.count && !vd_same)
                cnt_check(p, 0, 0, 0);
            if (vd_same)
                vd_check(p, fresh, 0, 0, 0, 0, vd_epoch != ep0);
            else if (G.verdict)
                vd_store(p, 0, 0, 0, 0);
            return 0;
        }
        if (!prog_sync(p)) {            /* v16 : programme refusé par l'hôte */
            us_close();
            return 0;
        }
        fmt = geom_format(p);
        us_close();
        if (G.count && !vd_same)        /* lot 0 : le verdict du dispatch tenait-il ? */
            cnt_check(p, 1, &ti, fmt);
        /* génériques à la taille de leurs tableaux (QGPU_CAP_GEN_SIZES) : DOOM 3
           st 2f, normale et tangentes 3f — 11 mots au lieu de 16 */
        gs = va_gen_sizes(p, V, fmt);
        if (vd_same)
            vd_check(p, fresh, 1, &ti, fmt, gs, vd_epoch != ep0);
        else if (G.verdict)
            vd_store(p, 1, &ti, fmt, gs);
    }
    words = QGPU_VF_WORDS_GS(fmt, gs);
    if (!words)
        return 0;
    if (!va_sources_ok(p, V, fmt))
        return no(NO_G_SRC, (unsigned long)V, (unsigned long)count);
    if (indexed && itype != VA_ITYPE_NONE && indices && G.idxlazy && G.native &&
        (itype == VA_GL_UINT || itype == VA_GL_USHORT || itype == VA_GL_UBYTE)) {
        /* 03/10 (POMPPC_GL_IDXLAZY, docs/d3-plugin-x86.md §2) : la plage
           n'est balayée que si le chemin natif en a besoin (geom_draw_native),
           ou s'il se dérobe (plus bas). nverts n'est pas connu ici : seul le
           nombre d'indices est borné, l'hôte borne la plage. */
        lazy = 1;
        vmin = vmax = 0;
        nverts = 1;
        nidx = (unsigned long)count;
    } else if (indexed && itype != VA_ITYPE_NONE && indices) {
        if (!va_scan_idx(indices, itype, count, &vmin, &vmax))
            return no(NO_G_ARRAY, itype, (unsigned long)count);
        nverts = vmax - vmin + 1;
        nidx = (unsigned long)count;
    } else {
        if (first < 0)
            first = 0;
        vmin = (unsigned long)first;
        nverts = (unsigned long)count;
        vmax = vmin + nverts - 1;
        nidx = 0;
        indices = 0;
    }
    if (nverts == 0 || nverts > QGPU_MAX_VERTS || nidx > QGPU_MAX_VERTS)
        return no(NO_G_ARRAY, nverts, nidx);
    check_draw_buffer(p);
    sync_to_host(p, 1, GLD_U8(g, GS_DEPTH_TEST) || stencil_active(p));
    send_state(p, &ti, 1);
    geom_send_all(p, fmt);
    packed = nverts * words * 4;
    /* I5 (relecture du 24/09) : le plan d'abord — la clé et la propreté des
       VBO en dérivent (générique 0 en position, génériques, unités 4..7) */
    va_plan_build(&plan, p, V, fmt, gs);
    /* v18 : tout le plan dans des VBO → DRAW_NATIVE, sans empaquetage */
    if (G.native) {
        int nr = geom_draw_native(p, V, &plan, mode, first, count,
                                  nidx ? itype : VA_ITYPE_NONE, indices,
                                  vmin, vmax, nidx, lazy);
        if (nr >= 0)
            return nr;
    }
    if (lazy) {
        /* IDXLAZY : le chemin natif s'est dérobé, l'empaquetage a besoin de
           la plage — le balayage d'avant, et ses refus */
        G.n_idx_late++;
        if (!va_scan_idx(indices, itype, count, &vmin, &vmax))
            return no(NO_G_ARRAY, itype, (unsigned long)count);
        nverts = vmax - vmin + 1;
        if (nverts == 0 || nverts > QGPU_MAX_VERTS)
            return no(NO_G_ARRAY, nverts, nidx);
        packed = nverts * words * 4;
    }
    host = va_host_ready(V, &plan, &hb);
    key = va_pack_key(&plan, fmt);      /* P13 : clé COMPLÈTE */
    reuse = host == 1 && hb && hb->qid >= 0 && hb->qsize >= packed &&
            hb->pack_fmt == fmt && hb->pack_gs == gs && hb->pack_vmin == vmin &&
            hb->pack_nverts == nverts && hb->pack_key == key;
    /* VTX_LIMIT est un offset ABSOLU dans la fenêtre (= IDX_OFF) ; G.vtx est
       RELATIF à VTX_OFF. Sans le terme VTX_OFF, ce test laissait les sommets
       déborder de 0x40000 octets dans la zone des indices et les écraser :
       les indices lus devenaient des morceaux de flottants (≥ nverts), le cœur
       refusait le DRAW_RAW (BAD_ARG) et tout le chemin brut tombait en
       rastérisation pour la session (UT2004, toute la géométrie « from arrays »
       ; Marble Blast passe par Begin/End, dont le test était juste). */
    stream_ready();                     /* finding 2 (29/09), F9 : relus après */
    if (G.ncmd + QGPU_LEN_DRAW_RAW_BUF + QGPU_LEN_BUF_SUBDATA +
            QGPU_LEN_BUF_CREATE + QGPU_LEN_SET_STATE + 8 > CMD_WORDS ||
        (!reuse && VTX_OFF + G.vtx + packed > VTX_LIMIT) ||
        (nidx && G.idx + nidx * 4 + 4 > IDX_SIZE))
        flush();
    if ((!reuse && VTX_OFF + G.vtx + packed > VTX_LIMIT) ||
        (nidx && G.idx + nidx * 4 + 4 > IDX_SIZE)) {
        static int told;                /* 24/09 : DOOM 3 et Prey, « raw:arrays 30/48 » */
        if (!told) {
            told = 1;
            gl_note("ARRAYS refus apres flush : nverts %lu nidx %lu packed %lu words %lu "
                    "vtx %lu idx %lu reuse %d host %d ncmd %lu\n",
                    nverts, nidx, packed, words, G.vtx, G.idx, reuse, host, G.ncmd);
        }
        return no(NO_G_ARRAY, nverts, nidx);
    }
    vtx_off = 0;
    if (!reuse) {
        if (host && hb && !buf_host_ensure(p, hb, packed))
            hb = 0;
        /* I3 (relecture du 24/09) : close_raw() rappelle raw_fix_nan, qui
           réécrit raw_bad[] avec le lot Begin/End en attente — il doit donc
           passer AVANT le marquage de ce lot-ci, pas entre le marquage et le
           filtre des triangles. */
        close_raw();
        vtx_off = G.vtx;
        dst = (float *)(G.win + VTX_OFF + vtx_off);
        {
            dbg_plan = &plan; dbg_vtx_n = nverts; dbg_vmin = vmin;
            dbg_words = words; dbg_fmt = fmt; dbg_vao = V;
            for (i = 0; (unsigned long)i < nverts; i++) {
                dbg_vtx_i = (unsigned long)i;
                va_pack_planned(dst + (unsigned long)i * words, &plan,
                                vmin + (unsigned long)i);
            }
            dbg_plan = 0;
        }
        /* P12 — le chemin TABLEAUX n'assainissait pas les sommets. Le cœur
           refuse NaN, Inf et |v| ≥ 1e9, et sur BAD_ARG il fait `break` : TOUT
           le reste du flux est perdu (H4), SURF_PRESENT compris. Le chemin
           Begin/End passe par raw_fix_nan depuis toujours ; celui-ci le fait
           maintenant aussi, w ≈ 0 compris (triangle géant jusqu'à l'origine,
           ciel de Colin McRae). Fait AVANT le BUF_SUBDATA : ce qui monte dans
           le tampon hôte est déjà propre. */
        if (nverts > RAW_NAN_MAX)
            return no(NO_G_ARRAY, nverts, 0);
        if (raw_scan_nan((unsigned long *)dst, nverts, words, fmt,
                         G.prog && p->vp_on)) {
            if (!nidx && mode == QGPU_PRIM_MODE_TRIANGLES) {
                unsigned long o = 0, k;
                for (k = 0; k + 2 < nverts; k += 3)
                    if (!raw_bad[k] && !raw_bad[k + 1] && !raw_bad[k + 2]) {
                        if (o != k)
                            memcpy((unsigned long *)dst + o * words,
                                   (unsigned long *)dst + k * words, words * 12);
                        o += 3;
                    }
                if (o == 0)
                    return 1;           /* rien à dessiner : lot consommé */
                nverts = o;
                packed = nverts * words * 4;
            } else if (nidx && mode == QGPU_PRIM_MODE_TRIANGLES && trifilter_on()) {
                /* maillage indexé de triangles : les triangles qui touchent
                   un sommet fou sont retirés à la copie des indices, les
                   sommets fous (mots remis à 0) restent — inertes */
                filter_bad = 1;
            } else {
                /* Ruban, éventail, quads : un sommet fou gâche des primitives
                   qu'on ne sait pas isoler ici. On jette CE lot,
                   l'accélération reste. */
                return no(NO_G_ARRAY, nverts, nidx);
            }
        }
        G.vtx += packed;
        if (hb && hb->qid >= 0 &&
            G.ncmd + QGPU_LEN_BUF_SUBDATA + QGPU_LEN_DRAW_RAW_BUF + 4 <= CMD_WORDS) {
            close_raw();
            if (G.bound != p) {
                c = G.cmd + G.ncmd;
                c[0] = QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX);
                c[1] = p->qctx;
                G.ncmd += QGPU_LEN_CTX;
                G.bound = p;
            }
            c = G.cmd + G.ncmd;
            c[0] = QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA);
            c[1] = (unsigned long)hb->qid;
            c[2] = 0;
            c[3] = G.base + VTX_OFF + vtx_off;
            c[4] = packed;
            G.ncmd += QGPU_LEN_BUF_SUBDATA;
            hb->pack_fmt = fmt;
            hb->pack_gs = gs;
            hb->pack_vmin = vmin;
            /* I4 : un lot dont des triangles seront retirés ne doit pas être
               réutilisé tel quel au prochain dessin (les indices repartiraient
               entiers) */
            hb->pack_nverts = filter_bad ? 0 : nverts;
            hb->pack_key = key;
            va_host_clean(V, &plan, hb);
            G.n_vbomiss++;
        } else {
            hb = 0;
        }
    } else {
        G.n_vbohits++;
    }
    ioff = 0;
    itype_h = QGPU_IDX_NONE;
    if (nidx) {
        unsigned long need;
        int use32 = (nverts > 65536) || (vmax - vmin > 65535);
        G.idx = (G.idx + 3) & ~3UL;
        need = nidx * (use32 ? 4UL : 2UL);
        if (G.idx + need > IDX_SIZE)
            return no(NO_G_ARRAY, nidx, G.idx);
        ioff = IDX_OFF + G.idx;
        if (filter_bad) {
            long kept = va_copy_idx_tri(G.win + ioff, use32, indices, itype,
                                        (long)nidx, vmin, raw_bad);
            static unsigned long told;
            if (told < 3) {
                unsigned long q, nb = 0;
                const unsigned long *w0 = (const unsigned long *)dst;
                told++;
                for (q = 0; q < nverts; q++)
                    nb += raw_bad[q];
                gl_note("ARRAYS triangles fous retires : %lu/%lu indices gardes (nverts %lu, "
                        "fous %lu, fmt %lx, words %lu, itype %lx, vmin %lu) v0 = %08lx %08lx %08lx %08lx "
                        "%08lx %08lx %08lx %08lx\n",
                        (unsigned long)kept, nidx, nverts, nb, fmt, words, itype, vmin,
                        w0[0], w0[1], w0[2], w0[3], w0[4], w0[5], w0[6], w0[7]);
            }
            G.n_geomdrop += (nidx - (unsigned long)kept) / 3;
            nidx = (unsigned long)kept;
            if (!nidx)
                return 1;               /* rien à dessiner : lot consommé */
            need = nidx * (use32 ? 4UL : 2UL);
        } else if (use32) {
            va_copy_idx32((unsigned long *)(G.win + ioff), indices, itype,
                          (long)nidx, vmin);
        } else {
            va_copy_idx16((unsigned short *)(G.win + ioff), indices, itype,
                          (long)nidx, vmin);
        }
        itype_h = use32 ? QGPU_IDX_U32 : QGPU_IDX_U16;
        G.idx += need;
    }
    /* Glyphes du menu : quelques rectangles courts, annoncés en TRIANGLES.
       Le 4e sommet recoud la lettre suivante et balaie l'atlas. On ne convertit
       pas un maillage entier : le plan du tutoriel est lui aussi en rectangles,
       et le passer en quads en faisait une nappe verte. */
    if (!nidx && mode == QGPU_PRIM_MODE_TRIANGLES && !reuse &&
        nverts <= 96 && !GLD_U8(g, GS_LIGHTING) &&
        quads_axis_aligned((const float *)(G.win + VTX_OFF + vtx_off), nverts, words))
        mode = QGPU_PRIM_MODE_QUADS;
    if (!reuse)
        geom_probe(p, "Array", mode, nverts, fmt, words,
                   (const float *)(G.win + VTX_OFF + vtx_off));
    if (!emit_draw_client(p, mode, nidx, nverts, fmt, gs, vtx_off, ioff, itype_h, hb))
        return no(NO_G_ARRAY, G.ncmd, nverts);
    G.n_rawdraws++;
    G.n_rawverts += nverts;
    G.n_arraydraws++;
    G.n_arrayverts += nverts;
    va_count_prims(mode, nidx ? nidx : nverts);
    p->color = HOST_NEWER;
    if (writes_depth(p))
        p->depth = HOST_NEWER;
    return 1;
}

/* +0x70 RenderVertexArray : VAR et, sans descripteur, glDrawArrays/Elements.
 * 0 = non pris en charge (GLEngine reprend le logiciel — seulement hors T&L). */
static long geom_render_array(void *ctx, long indexed, unsigned long mode,
                              long first, long count, unsigned long itype,
                              const void *indices, void *vtxbuf, void *curr)
{
    PCtx *p;
    long r;
    (void)vtxbuf;
    (void)curr;
    if (pomppc_tracing())
        pomppc_log("  géométrie : Array(idx %ld mode %lu first %ld n %ld type %lx)\n",
                   indexed, mode, first, count, itype);
    pthread_mutex_lock(&G.mu);
    stream_ready();                     /* F9 */
    p = find_ctx(ctx);
    /* F1/F2 : une rastérisation (ou un dessin par tableaux) qui arrive alors
       qu'un BeginPrimitiveBuffer est ouvert veut dire que GLEngine a basculé
       en logiciel (_gleForceToSoftwareTCL) : l'EndPrimitiveBuffer ne viendra
       jamais. On referme NOTRE `pend` et on rend sa place. */
    pend_close(p, 1);
    var_draw = 1;
    r = geom_draw_client(p, indexed, mode, first, count,
                         indexed ? itype : VA_ITYPE_NONE,
                         indexed ? indices : 0) ? 1 : 0;
    var_draw = 0;
    if (!r && p) {
        G.n_geomdrop++;
        /* Un dessin trop grand ou un tableau incomplet : on jette CE lot.
           Quitter le domaine pour de bon (geom_lost) seulement si l'état a
           bougé hors du prédicat — sinon le premier maillage sparse tuerait
           tout le T&L, y compris le mode immédiat. */
        if (!geom_ok(p)) {
            no(NO_G_LATE, mode, (unsigned long)count);
            p->geom_lost = 1;
        }
    }
    pthread_mutex_unlock(&G.mu);
    return r;
}

/* +0x4c RenderVertexBuffer : GLEngine a recopié les sommets dans `buf` selon
 * un format matériel. On ignore ce tampon et on relit les tableaux clients —
 * le format GeForce3 n'est pas le nôtre, et relire évite de le deviner.
 * `bias` sert au tampon packé ; les indices reçus sont ceux de l'application. */
static void geom_render_vb(void *ctx, void *buf, unsigned long mode, long bias,
                           long count, unsigned long itype, const void *indices)
{
    PCtx *p;
    (void)buf;
    (void)bias;
    if (pomppc_tracing())
        pomppc_log("  géométrie : VBuf(mode %lu n %ld type %lx bias %ld)\n",
                   mode, count, itype, bias);
    pthread_mutex_lock(&G.mu);
    stream_ready();                     /* F9 */
    p = find_ctx(ctx);
    pend_close(p, 1);                   /* F1/F2 : voir geom_render_array */
    if (!geom_draw_client(p, itype != VA_ITYPE_NONE && indices != 0, mode,
                          0, count, itype, indices) && p) {
        G.n_geomdrop++;
        if (!geom_ok(p)) {
            no(NO_G_LATE, mode, (unsigned long)count);
            p->geom_lost = 1;
        }
    }
    pthread_mutex_unlock(&G.mu);
}

static void *geom_alloc_vb(void *ctx, unsigned long id, unsigned long *n)
{
    (void)ctx;
    (void)id;
    if (n) {
        if (*n == 0)
            return 0;
        if (*n > VA_ALLOC_CAP)
            *n = VA_ALLOC_CAP;
    }
    return vb_scratch;
}

static void geom_complete_vb(void *ctx, void *buf, unsigned long used)
{
    (void)ctx;
    (void)buf;
    (void)used;
}

static void geom_free_vb(void *ctx, void *buf)
{
    (void)ctx;
    (void)buf;
}

/* Procédure à installer dans la table de GLEngine, ou 0. */
void *pomppc_geom_proc(int slot)
{
    if (!G.v7)
        return 0;
    switch (slot) {
    case PROC_BeginPrimitiveBuffer: return (void *)geom_begin;
    case PROC_EndPrimitiveBuffer:   return (void *)geom_end;
    case PROC_RenderVertexArray:    return (void *)geom_render_array;
    case PROC_RenderVertexBuffer:   return (void *)geom_render_vb;
    default:                        return 0;
    }
}

/* ─────────── lot 3 du verdict unique : liste blanche du bloc ───────────
 * Le bloc de changements (gctx+0x310, 19 mots) dit ce qui a bougé depuis le
 * dernier dispatch. Relevé R4 (docs/re/bloc-changements-r4.md, scène gltest
 * « r4 ») : quel bit pose chaque appel GL. wl_mask[k] tient, pour le mot k,
 * les bits PROUVÉS NEUTRES pour le verdict (ok, TexInfo, format, tailles des
 * génériques) : l'état qu'ils signalent n'est lu ni par geom_ok, ni par
 * texture_ok, ni par geom_format, ni par va_gen_sizes. Un bit qui touche les
 * textures liées ou allumées, l'environnement de texture, les programmes
 * liés ou allumés, l'éclairage, le brouillard, les tableaux ou l'état que
 * geom_ok / accel_ok_for lisent (pochoir, profondeur, opération logique,
 * modes de polygone, lissage) n'y est pas. WL_GS : bits admis à condition de
 * refaire va_gen_sizes (pointeurs de tableaux : la taille d'un générique et
 * sa source lisible en dépendent ; le format, lui, ne lit que VA_EN). Dans le
 * doute, un bit n'est pas neutre : le dispatch recalcule, comme avant. */
/* +0x00 — neutres : couleur d'effacement 0x8, masque de couleur 0x40000, de
   profondeur 0x80000, de pochoir 0x100000, découpe 0x4000000 (glScissor et
   son allumage), modèle d'ombrage 0x8000000. */
#define WL_N0 0x0c1c0008UL
/* +0x00 — rastérisation (WL_R0), admis si geom_raster_ok tient encore : test
   alpha 0x1, mélange (allumage, facteurs, équation) 0x2, profondeur 0x200,
   indications 0x2000, largeur et lissage de ligne 0x4000, pointillé de ligne
   0x8000 | 0x10000, opération logique 0x20000, taille, lissage et atténuation
   des points 0x400000, faces, décalage, modes et lissage de polygone (aussi
   posé par l'allumage des programmes et glLightModel, avec des bits non
   neutres) 0x800000, pointillé de polygone 0x1000000 | 0x2000000, pochoir
   0x10000000 (allumage, fonction, opérations, deux faces). */
#define WL_R0 0x13c3e203UL
static const unsigned long wl_mask[CNT_BLOCK] = {
    WL_N0 | WL_R0,
    0,              /* +0x04 : unités (liaison, paramètres, images), texgen */
    0x00000019UL,   /* +0x08 : 0x1 fenêtre, découpe, plage de profondeur,
                       bornes ; 0x8 projection ; 0x10 modèle-vue */
    0x02900000UL,   /* +0x0c : env de sommets 0x800000, de fragments
                       0x2000000 ; tableaux 0x100000 (WL_GS) */
    0,              /* +0x10 : environnement de texture par unité */
    /* +0x14..+0x48 : ce qui est sale parmi les VALEURS de paramètres —
       program.env et program.local (un bit par indice : DOOM 3 pose 7fff en
       +0x14 et 24 en +0x38 avec ses env de sommets et de fragments),
       matrices suivies par les programmes, lumières, matériaux, brouillard,
       points, couleur d'environnement, plage de profondeur ; +0x48 bit 0 :
       « des paramètres ont changé ». Le verdict ne lit aucune de ces
       valeurs, et au relevé R4 aucun appel ne pose ces mots SEULS : chacun
       arrive avec un bit des mots +0x00..+0x10, qui décide (liaison et
       allumage des programmes : +0x0c 0x400000 / 0x1000000, non neutres). */
    0xffffffffUL, 0xffffffffUL, 0xffffffffUL, 0xffffffffUL, 0xffffffffUL,
    0xffffffffUL, 0xffffffffUL, 0xffffffffUL, 0xffffffffUL, 0xffffffffUL,
    0xffffffffUL, 0xffffffffUL, 0xffffffffUL, 0xffffffffUL
};
/* +0x0c 0x10000000 : « verrou T&L perdu », posé par _gleForceToSoftwareTCL
   (GLEngine 0x103c00) avant d'appeler le dispatch — 07/10, matbegin. */
#define GLE_CHG_TCL_LOST_WORD 3
#define GLE_CHG_TCL_LOST      0x10000000UL
#define WL_GS_WORD 3
#define WL_GS      0x00100000UL
/* 30/09 — +0x0c 0x04000000 : tout glUniform* (_glUniform*_Exec) et
 * _updateShaderState (glUseProgramObjectARB, liaison du programme courant),
 * docs/re/glsl-glengine.md §3. Le verdict n'en lit que ce que la clé
 * (vd_key_of) couvre déjà : objet GLSL courant (gctx+0x5430), étages actifs
 * (0x5434/0x5438, par vp_rec/fp_rec), unités échantillonnées (+0x50c de
 * l'étage de fragments, units_lo/hi), entrées de sommet (vp_need, need_sig).
 * Un glUniform1i sur un sampler déplace l'unité : units_lo/hi changent, la
 * clé aussi, et le dispatch recalcule (_setImageUnit pose en plus +0x04
 * 1 << u, non neutre). Les VALEURS d'uniforms ne sont lues ni par le verdict
 * ni par compute_state : prog_sync les envoie au dessin, sur le
 * gldModifyPipelineProgram de GLEngine. Admis seulement sous G.wlunif
 * (POMPPC_GL_WLUNIF, défaut 1), pour la liste blanche ET pour st_neutral. */
#define WL_UNIF_WORD 3
#define WL_UNIF      0x04000000UL

/* Lot 4 : bits du bloc dont compute_state ne lit PAS l'état (relevés R4 et R5,
 * docs/re/bloc-changements-r4.md, docs/re/verdict-lots-4-5.md §3). Tout bit absent d'ici fait
 * recalculer ; un bit inconnu aussi. */
static const unsigned long st_mask[CNT_BLOCK] = {
    0x00202018UL,   /* +0x00 : glClearColor 0x8, glClearDepth 0x10, glHint 0x2000,
                       glPixelStorei 0x200000 */
    0x000100ffUL,   /* +0x04 : liaisons et paramètres de texture par unité, texgen
                       (les unités sont refaites depuis le verdict à chaque dessin) */
    0x01ff0019UL,   /* +0x08 : fenêtre et plages 0x1 (glScissor pose aussi
                       +00 04000000), projection 0x8, modèle-vue 0x10, matrices et
                       cibles de texture 0x00ff0000, plan de coupe 0x01000000 */
    0x03d0000cUL,   /* +0x0c : lumières 0x4 et 0x8, tableaux 0x100000, liaison et
                       allumage des programmes 0x400000 / 0x1000000 (clés refaites
                       à chaque dessin), env 0x800000 / 0x2000000 */
    0x010001ffUL,   /* +0x10 : mode et couleur d'environnement, combinaison
                       (unités, depuis le verdict) ; PAS 0x10000 (biais de LOD) */
    0xffffffffUL, 0xffffffffUL, 0xffffffffUL, 0xffffffffUL, 0xffffffffUL,
    0xffffffffUL, 0xffffffffUL, 0xffffffffUL, 0xffffffffUL, 0xffffffffUL,
    0xffffffffUL, 0xffffffffUL, 0xffffffffUL, 0xffffffffUL
};

/* Bits admis en plus sous G.wlunif (30/09), pour le mot k. */
HOT unsigned long wl_extra(int k)
{
    return k == WL_UNIF_WORD && G.wlunif ? WL_UNIF : 0;
}

static int st_neutral(const unsigned long *c)
{
    int k;
    for (k = 0; k < CNT_BLOCK; k++)
        if (c[k] & ~(st_mask[k] | wl_extra(k)))
            return 0;
    return 1;
}

static int wl_neutral(const unsigned long *c)
{
    int k;
    for (k = 0; k < CNT_BLOCK; k++)
        if (c[k] & ~(wl_mask[k] | wl_extra(k)))
            return 0;
    return 1;
}

/* 23/10/2026 — UVWIDE, verdict par unité élargi (docs/plugin-allegement.md
 * §7, relevé de la scène gltest « uvwide » sous POMPPC_GL_BLOCKDUMP). Ce que
 * uv_take admet EN PLUS de wl_mask, mot par mot (+0x00..+0x10 ; les mots
 * suivants sont déjà entiers dans wl_mask). Deux sortes de bits :
 *
 * Bits d'UNITÉ — l'unité u est refaite (geom_texture_unit_ok et
 * texture_unit_ok relisent sa cible allumée, sa texture, son mode, sa couleur
 * d'environnement TU_ENV_COLOR et son combinateur : tout ce que TexUnit garde) :
 *   +0x04 bit u            liaison, paramètres, image de la texture liée
 *   +0x08 0x00010000 << u  allumage d'une cible de l'unité, matrice de texture
 *   +0x10 bit u            glTexEnv(GL_TEXTURE_ENV_MODE)
 *   +0x10 0x00000100 << u  glTexEnv(GL_TEXTURE_ENV_COLOR)
 *   +0x10 0x01000000 << u  paramètres du combinateur (GL_COMBINE_*, sources,
 *                          opérandes, échelles)
 *
 * Bits de FORMAT seul — l'état qu'ils signalent n'est lu, dans le verdict, que
 * par geom_format (refait à chaque reprise, va_gen_sizes avec lui si le format
 * bouge) ; ni geom_ok, ni texture_ok, ni va_gen_sizes, ni vd_key_of ne le
 * lisent, et accel_ok_for n'est appelé par le verdict qu'au chemin brut
 * (geom_raster_ok, raw = 1 : le test du brouillard GL_NICEST y est sauté) :
 *   +0x00 0x00000800       glFog* (paramètres, mode, source de la coordonnée),
 *                          glEnable(GL_COLOR_SUM) — GS_FOG_COORD_SRC et
 *                          GS_COLOR_SUM dans geom_format
 *   +0x00 0x00001000       glEnable/Disable(GL_FOG) — GS_FOG dans geom_format
 *   +0x04 0x00010000 << u  texgen de l'unité u (allumage, mode, plans) —
 *                          texgen_needs_normal dans geom_format
 *   +0x0c 0x0007ffff       matériau et modèle d'éclairage 0x1, éclairage 0x2
 *                          (GS_LIGHTING dans geom_format), lumières 0..7
 *                          (4 << 2i, 8 << 2i), GL_COLOR_MATERIAL 0x40000
 *   +0x10 0x00010000 << u  biais de LOD de l'unité (TU_LOD_BIAS : compute_state
 *                          seul)
 *
 * Aucun de ces bits de format n'est dans st_mask (sauf +0x04 0x10000, texgen
 * de l'unité 0, et +0x0c 0xc, que compute_state ne lit pas) : st_dirty est posé
 * par geom_dispatch_locked comme avant, indépendamment du verdict. Les autres
 * bits de +0x08 (0x01000000 plan de coupe, 0x40000000 normalisation…) et de
 * +0x0c (0x00080000 et au-delà : programmes, « T&L perdu ») restent non
 * neutres. */
#define UVW_WORDS 5
static const unsigned long uvw_mask[UVW_WORDS] = {
    0x00001800UL,   /* +0x00 : brouillard, COLOR_SUM (format) */
    0x00ff00ffUL,   /* +0x04 : unités 0x00ff ; texgen 0x00ff0000 (format) */
    0x00ff0000UL,   /* +0x08 : allumage et matrice de texture (unités) */
    0x0007ffffUL,   /* +0x0c : éclairage, lumières, matériau (format) */
    0xffffffffUL    /* +0x10 : mode, couleur, combinateur (unités) ; LOD (état) */
};

/* Unités désignées par le bloc (UVWIDE) : celles à refaire. */
HOT unsigned long uvw_units(const unsigned long *c)
{
    return (c[1] | (c[2] >> 16) | c[4] | (c[4] >> 8) | (c[4] >> 24)) & 0xffUL;
}

/* Condition de bloc d'UVWIDE, mot par mot (df_classify la refait en une passe). */
static int uvw_block_ok(const unsigned long *c)
{
    int k;
    for (k = 0; k < CNT_BLOCK; k++)
        if (c[k] & ~(wl_mask[k] | wl_extra(k) | (k < UVW_WORDS ? uvw_mask[k] : 0)))
            return 0;
    return 1;
}

/* 21/10 (POMPPC_GL_DISPFAST, docs/d3-plugin-x86.md §10) : le bloc classé en
   UNE passe — st_neutral, wl_neutral, et la condition de bloc d'uv_take
   (hors bits neutres, seulement des bits d'unité : +0x04 bits 0..7, et rien
   d'autre dans ce mot). Mêmes réponses, mot par mot ; un mot nul est neutre
   pour les trois. 23/10 : DF_UVW, la condition élargie (uvw_block_ok), sous
   UVWIDE seulement. */
#define DF_ST 1
#define DF_WL 2
#define DF_UV 4
#define DF_UVW 8
static int df_classify(const unsigned long *c)
{
    unsigned long ex = G.wlunif ? WL_UNIF : 0;
    int k, st = 1, wl = 1, uv = 1, uw = G.uvwide != 0;
    for (k = 0; k < CNT_BLOCK; k++) {
        unsigned long v = c[k], e;
        if (!v)
            continue;
        e = k == WL_UNIF_WORD ? ex : 0;
        if (v & ~(st_mask[k] | e))
            st = 0;
        if (v & ~(wl_mask[k] | e)) {
            wl = 0;
            if (k != 1)
                uv = 0;
            if (uw && (k >= UVW_WORDS || (v & ~(wl_mask[k] | e | uvw_mask[k]))))
                uw = 0;
        }
    }
    if (!(c[1] & 0xffUL) || (c[1] & ~0xffUL))
        uv = 0;
    return (st ? DF_ST : 0) | (wl ? DF_WL : 0) | (uv ? DF_UV : 0) | (uw ? DF_UVW : 0);
}

/* R4 : POMPPC_GL_BLOCKDUMP, sur stderr (gltest l'entrelace avec ses propres
   lignes, dans l'ordre des appels). */
static int bd_in(void)
{
    return G.bd_on && G.n_frames >= G.bd_a && G.n_frames - G.bd_a < G.bd_n;
}

static void bd_dispatch(const unsigned long *c, const char *what)
{
    char line[400];
    int n = 0, k;
    static unsigned long seq;
    if (!c) {
        fprintf(stderr, "BLOC dispatch %lu image %lu : sans bloc (%s)\n", ++seq, G.n_frames, what);
        return;
    }
    for (k = 0; k < CNT_BLOCK; k++)
        if (c[k])
            n += sprintf(line + n, " +%02x=%08lx", k * 4, c[k]);
    fprintf(stderr, "BLOC dispatch %lu image %lu :%s (%s)\n", ++seq, G.n_frames,
            n ? line : " vide", what);
    fflush(stderr);
}

/* Publication du verdict (fmt) vers GLEngine : cfg+0x78, descripteur,
   bits du retour. Verrou tenu. */
static long geom_dispatch_publish(PCtx *p, unsigned long fmt)
{
    long bits;
    int arrays = geom_va_on(p), force;
    /* Mixte : 0x78 détourne DrawArrays/DrawElements vers RenderVertexArray
       sans retirer le descripteur (glBegin reste le chemin T&L). ARRAY=2
       retire 0x11c, sauf si un glBegin a déjà forcé le repli mixte. */
    force = arrays && array_switch() >= 2 && !p->array_mix;
    if (p->cfg) {
        unsigned char want78 = (arrays && !p->array_mix) ? 1 : 0;
        if (GLD_U8(p->cfg, 0x78) != want78) {
            GLD_U8(p->cfg, 0x78) = want78;
            p->desc_dirty = 1;
        }
    }
    if (force) {
        if (p->cfg && GLD_U32(p->cfg, 0x11c) != 0) {
            GLD_U32(p->cfg, 0x11c) = 0;
            p->desc_dirty = 1;
        }
        p->geom_fmt = fmt;
        p->geom_words = QGPU_VF_WORDS(p->geom_fmt);
    } else {
        if (geom_publish(p, fmt))
            p->desc_dirty = 1;
    }
    bits = p->desc_dirty ? 3 : 1;
    p->desc_dirty = 0;
    p->geom_on = 1;
    return bits;
}

/* Lot 3 : le verdict gardé vaut-il pour ce dispatch ? 1 = oui (bloc neutre,
   verdict ok gardé, clé identique). Compte la raison du refus. */
static int wl_take(PCtx *p, const unsigned long *chg, int cls)
{
    unsigned long vk[VKEY_WORDS];
    if (!G.wl || !chg)
        return 0;
    if (!p->vd_valid || !p->vd_ok) {
        VD.wl_none++;
        return 0;
    }
    if (cls >= 0 ? !(cls & DF_WL) : !wl_neutral(chg)) {
        VD.wl_blk++;
        if (G.count && !G.wlunif && (chg[WL_UNIF_WORD] & WL_UNIF)) {
            /* 30/09 : ce que WLUNIF=1 admettrait (bloc seulement) */
            int k, only = 1;
            for (k = 0; k < CNT_BLOCK && only; k++)
                if (chg[k] & ~(wl_mask[k] | (k == WL_UNIF_WORD ? WL_UNIF : 0)))
                    only = 0;
            if (only)
                VD.wl_uonly_unif++;
        }
        if (G.count) {                  /* piste : les unités seules ? */
            int k, only = (chg[1] & ~wl_mask[1]) != 0 && !(chg[1] & ~0xffUL);
            for (k = 0; k < CNT_BLOCK && only; k++)
                if (k != 1 && (chg[k] & ~wl_mask[k]))
                    only = 0;
            if (only) {
                unsigned long units = p->ctx ? GLD_U32(p->ctx, CTX_TEXUNITS) : 0;
                VD.wl_uonly++;
                if (units && !memcmp(p->vd_units, (const void *)units, sizeof(p->vd_units)))
                    VD.wl_usame++;
            }
        }
        return 0;
    }
    vd_key_of(p, vk);
    if (memcmp(vk, p->vd_key, sizeof(vk)) != 0) {
        VD.wl_key++;
        return 0;
    }
    if ((chg[0] & WL_R0) && !geom_raster_ok(p)) {
        VD.wl_blk++;                    /* rastérisation hors domaine : recalcul */
        return 0;
    }
    if (chg[WL_UNIF_WORD] & WL_UNIF)
        VD.wl_unif++;
    return 1;
}

/* ─────────── 03/10 : verdict refait par unité (POMPPC_GL_UNITVD) ───────────
 * docs/d3-plugin-x86.md §3. DOOM 3 : ~46 % des dispatches ne sont pas
 * neutres pour la liste blanche, presque tous pour la même raison — une
 * interaction relie ses textures de bosselage, de diffuse et de spéculaire
 * (bloc `0 00000032 … 02900000`, unités 1, 4, 5). Le verdict complet refaisait
 * alors geom_ok (rastérisation, programmes, tableaux, toutes les unités),
 * texture_ok (toutes les unités), geom_format et va_gen_sizes. Ici, quand le
 * bloc ne porte, hors des bits neutres de la liste blanche, que des bits
 * d'unité (+0x04, bits 0..7, un par unité), que la clé du verdict gardé n'a
 * pas bougé et que ce verdict était bon :
 *   — les unités désignées sont refaites comme geom_texture_ok et texture_ok
 *     les feraient (geom_texture_unit_ok, texture_unit_ok : mêmes refus, même
 *     téléversement) ;
 *   — les autres reprennent leur TexUnit gardé, après avoir vérifié que le
 *     relevé (us_get) y voit encore le même objet de GLEngine ;
 *   — geom_format est refait (bon marché sous TEXMEMO), va_gen_sizes si le
 *     format ou les tableaux ont bougé.
 * Tout autre cas (texturage qui s'allume ou s'éteint, unité au-delà du
 * device, unités d'image GLSL au-delà de 8, refus d'une unité) : verdict
 * complet, comme avant. Sous VERDICTCHECK, le verdict complet est calculé
 * aussi et comparé (lignes UNITVD de la note). */
static struct {
    int            pending;             /* contrôle : un résultat attend la comparaison */
    int            wide;                /* 23/10 : reprise que seul UVWIDE permet */
    int            ok;
    TexInfo        ti;
    unsigned long  fmt, gs;
    unsigned long  told;
} UVC;

/* 23/10 (UVWIDE) : la dernière reprise d'uv_take ne tient que par
   l'élargissement (bloc hors de l'ancienne condition, aucune unité texturée au
   verdict gardé, ou texturage éteint). */
static int uvw_last;

static int uv_take(PCtx *p, const unsigned long *chg, TexInfo *ti,
                   unsigned long *fmt, unsigned long *gs, int cls, unsigned long *vk)
{
    unsigned long umask;
    unsigned char *g, *V;
    UScan *sc;
    int u, k, n = SCAN_N(p), any = 0, narrow, off = 0;

    uvw_last = 0;
    if (!p->vd_valid || !p->vd_ok || n > QGPU_MAX_UNITS || !chg)
        return 0;
    if (cls >= 0) {                     /* DISPFAST : classé une fois */
        narrow = (cls & DF_UV) != 0;
        if (!narrow && !(G.uvwide && (cls & DF_UVW)))
            return 0;
    } else {
        narrow = (chg[1] & 0xffUL) && !(chg[1] & ~0xffUL);
        for (k = 0; narrow && k < CNT_BLOCK; k++)
            if (k != 1 && (chg[k] & ~(wl_mask[k] | wl_extra(k))))
                narrow = 0;
        if (!narrow && !(G.uvwide && uvw_block_ok(chg)))
            return 0;
    }
    /* sous l'ancienne condition, uvw_units(chg) == chg[1] & 0xff (+0x08 et
       +0x10 n'y portent aucun bit d'unité) */
    umask = G.uvwide ? uvw_units(chg) : chg[1] & 0xffUL;
    vd_key_of(p, vk);                   /* appelle prog_state, comme texture_ok */
    if (memcmp(vk, p->vd_key, sizeof(vk)) != 0)
        return 0;
    if ((chg[0] & WL_R0) && !geom_raster_ok(p))
        return 0;
    for (u = 0; u < n; u++)
        if (p->vd_ti.u[u].t)
            any = 1;
    if (!any && !G.uvwide)
        return 0;                       /* texturage éteint (ou unités vides) avant */
    us_open();
    sc = us_get(p);
    if (!sc || (!sc->on && !G.uvwide)) {
        us_close();
        return 0;
    }
    if (!sc->on) {
        /* 23/10 (UVWIDE) : texturage éteint MAINTENANT. Le complet rendrait
           ok sans aucune unité : geom_texture_ok et texture_ok s'arrêtent à
           texturing_on (même relevé), le reste de geom_ok tient par la clé et
           le bloc, comme pour toute reprise. */
        memset(ti, 0, sizeof(*ti));
        off = 1;
    } else {
        for (u = UNIT_LIM(p); u < n; u++)
            if (sc->mask[u]) {
                us_close();
                return 0;               /* le complet refusera (NO_TEX_UNITS) */
            }
        /* (UVWIDE, aucune unité texturée au verdict gardé : les unités non
           désignées doivent être coupées — même test qu'en dessous ; les
           désignées sont refaites comme le complet les ferait) */
        *ti = p->vd_ti;
        for (u = 0; u < n; u++) {
            const PTex *t0 = p->vd_ti.u[u].t;
            if (!(umask & (1UL << u))) {
                /* gardée : même objet de GLEngine qu'au verdict gardé */
                if (t0 ? (!sc->mask[u] || sc->dt[u] != t0->drvtex) : sc->mask[u] != 0) {
                    us_close();
                    return 0;
                }
                continue;
            }
            if (!geom_texture_unit_ok(p, sc, u) || !texture_unit_ok(p, u, &ti->u[u])) {
                us_close();
                return 0;
            }
        }
    }
    *fmt = geom_format(p);              /* sous le relevé, comme le complet */
    us_close();
    if (QGPU_VF_WORDS(*fmt) * 4 > GLD_VERTEX_SIZE)
        return 0;
    if ((chg[WL_GS_WORD] & WL_GS) || *fmt != p->vd_fmt) {
        g = gls(p);
        V = g ? (unsigned char *)GLD_U32(g, GS_VAO) : 0;
        *gs = va_gen_sizes(p, V, *fmt);
    } else {
        *gs = p->vd_gs;
    }
    uvw_last = !narrow || !any || off;
    for (k = 0; k < QGPU_MAX_UNITS; k++)
        if (!off && (umask & (1UL << k))) {
            G.n_uv_units++;
            if (uvw_last)
                G.n_uvw_units++;
        }
    if (uvw_last) {
        if (off)
            G.n_uvw_off++;
        if (!umask)
            G.n_uvw_nounit++;
    }
    return 1;
}

/* VERDICTCHECK : le verdict complet qu'on vient de calculer, comparé à celui
   par unité (UVC). Appelé avant chaque vd_store du dispatch. */
static void uv_check(PCtx *p, int ok, const TexInfo *ti, unsigned long fmt, unsigned long gs)
{
    unsigned long s0[QGPU_MAX_UNITS][5], s1[QGPU_MAX_UNITS][5], du = 0;
    int u;
    if (!UVC.pending)
        return;
    UVC.pending = 0;
    ok = ok ? 1 : 0;
    if (ok) {
        cnt_ti_sig(ti, s1);
        cnt_ti_sig(&UVC.ti, s0);
        for (u = 0; u < QGPU_MAX_UNITS; u++)
            if (memcmp(s0[u], s1[u], sizeof(s0[u])) != 0)
                du |= 1UL << u;
    }
    if (ok == UVC.ok && (!ok || (fmt == UVC.fmt && gs == UVC.gs && !du))) {
        if (UVC.wide)
            G.n_uvw_chk_same++;
        else
            G.n_uv_chk_same++;
        return;
    }
    if (UVC.wide)
        G.n_uvw_chk_diff++;
    else
        G.n_uv_chk_diff++;
    if (UVC.told < VD_TOLD) {
        UVC.told++;
        gl_note("%s écart, image %lu : ok %d -> %d, format %08lx -> %08lx, "
                "génériques %08lx -> %08lx, unités différentes 0x%02lx\n",
                UVC.wide ? "UVWIDE" : "UNITVD",
                G.n_frames, UVC.ok, ok, UVC.fmt, ok ? fmt : 0UL, UVC.gs,
                ok ? gs : 0UL, du);
    }
    (void)p;
}

/* Bits à ajouter au retour de gldInitDispatch / gldUpdateDispatch :
 *   bit 0 : « le pilote fait la transformation et l'éclairage » ;
 *   bit 1 : « refais le chemin » — sans lui, GLEngine compare (retour & 3) à
 *           gctx+0x7580, trouve égal et saute tout le bloc, dont la relecture
 *           de cfg+0x11c. Il n'est donc nécessaire que si le descripteur a
 *           changé SANS que le verrou change. */
/* 07/10 : « T&L perdu » honoré seulement au pipeline fixe — aucun programme
   ARB allumé ni objet GLSL courant (lus sur gctx, sans prog_state). */
static int tcllost_ok(PCtx *p)
{
    unsigned char *gc = gctx_of(p);
    if (!gc)
        return 0;
    return !GC_PROG_ON(gc, 0) && !GC_PROG_ON(gc, 1) && !GLD_U32(gc, GC_GLSL_ACTIVE);
}

/* Verrou tenu, p = find_ctx(ctx) (peut être nul). Peut relâcher G.mu le temps
   d'un flush (texture_ok), comme avant. */
static long geom_dispatch_locked(PCtx *p, const unsigned long *chg)
{
    long bits = 0;
    int wl = 0;
    int cls = (G.dispfast && chg) ? df_classify(chg) : -1;   /* 21/10 */

    if (p && G.mtxdirty) {              /* 21/10 : matrices signalées depuis l'envoi */
        unsigned long w2 = chg ? chg[2] : ~0UL;
        p->md_bits |= w2 & (MD_VIEWPORT | MD_PROJ | MD_MODELVIEW);
        if (w2 & MD_TEXMAT)
            p->md_tex = 0xffUL;
    }
    if (p && G.lightdirty) {            /* 22/10 : glLight signalé (LIGHTDIRTY) */
        unsigned long w3 = chg ? chg[3] & LD_LIGHTS : LD_LIGHTS;
        int i;
        for (i = 0; w3; i++, w3 >>= 2)
            if (w3 & (3UL << 2))
                p->md_light |= 1UL << i;
    }
    if (p && !p->glsl_hooked)
        glsl_hook_ctx(p);               /* v21 : une fois par contexte */
    if (p && (!chg || !(cls >= 0 ? (cls & DF_ST) : st_neutral(chg))))
        p->st_dirty = 1;                /* lot 4 : un bit que compute_state lit */
    if (p && chg && (chg[GLE_CHG_TCL_LOST_WORD] & GLE_CHG_TCL_LOST) && G.tcllost &&
        tcllost_ok(p)) {
        /* 07/10 — GLEngine demande le T&L logiciel pour la primitive en cours
           (_gleForceToSoftwareTCL : glMaterial entre glBegin et glEnd, scène
           matbegin, docs/re/opengl-1.4.md §3.3). Il a déjà recopié les sommets
           écrits dans SON tampon (0x100 octets par sommet) et refermé le nôtre
           (EndPrimitiveBuffer, compte hors tampon : jeté), puis il appelle ce
           dispatch et compare le retour à gctx+0x7580. Rendre le bit 0 posé
           (« le pilote garde le T&L ») lui faisait relancer NOTRE Begin tout en
           remettant son curseur gctx+0x4858 dans son tampon : la primitive
           était perdue, et le glMaterial suivait sans être vu. Sans le bit 0,
           il passe au T&L logiciel (_gleUpdateDispatchCodeChange) : la
           primitive est éclairée sommet par sommet par GLEngine et rastérisée
           par nos procédures héritées — le chemin POMPPC_GL_GEOM=0, exact. Le
           verdict n'est pas gardé (vd_ok 0) : le dispatch suivant le refait et
           rend le T&L. Pas sous programme (tcllost_ok) : le T&L logiciel d'un
           programme mène à _gleBuildInterpolateFunc → exit(1)
           (docs/re/glengine-exit-interpolateur.md) ; la primitive y reste
           perdue, comme avant. */
        p->geom_on = 0;
        if (G.verdict) {
            vd_store(p, 0, 0, 0, 0);
            p->vd_fresh = 1;
        }
        if (G.n_tcllost++ < 8)
            gl_note("TCLLOST dispatch n° %lu, image %lu : T&L rendu à GLEngine pour "
                    "cette primitive\n", G.n_tcllost, G.n_frames);
        return 0;
    }
    if (G.count)                        /* lot 0 : compter seulement */
        cnt_dispatch(p, chg);
    if (p)
        wl = wl_take(p, chg, cls);
    if (G.bd_on && bd_in())
        bd_dispatch(chg, wl ? "neutre, verdict gardé" : "recalculé");
    if (wl && (chg[WL_GS_WORD] & WL_GS)) {
        /* tableaux salis : seules les tailles des génériques sont à refaire
           (sous VERDICTCHECK aussi : c'est ce que le court-circuit rendrait) */
        unsigned char *g = gls(p);
        unsigned char *V = g ? (unsigned char *)GLD_U32(g, GS_VAO) : 0;
        p->vd_gs = va_gen_sizes(p, V, p->vd_fmt);
    }
    if (wl && !G.vcheck) {
        /* Lot 3 : verdict gardé, sans geom_ok, texture_ok ni geom_format. */
        unsigned long fmt = p->vd_fmt;
        VD.wl_skip++;
        if (G.count)
            cnt_keep(p, 1, &p->vd_ti, fmt);
        p->vd_fresh = 1;
        bits = geom_dispatch_publish(p, fmt);
        return bits;
    }
    if (!wl && p && G.unitvd && chg) {
        /* 03/10 : verdict refait pour les seules unités désignées */
        TexInfo ti;
        unsigned long fmt, gs, vk[VKEY_WORDS];
        if (uv_take(p, chg, &ti, &fmt, &gs, cls, vk)) {
            /* 23/10 : UVWIDE=2, une reprise élargie est contrôlée (le
               complet suit, comparé) au lieu d'être prise */
            if (!G.vcheck && !(uvw_last && G.uvwide >= 2)) {
                G.n_uv_take++;
                if (uvw_last)
                    G.n_uvw_take++;
                if (G.count)
                    cnt_keep(p, 1, &ti, fmt);
                if (cls >= 0) {
                    /* DISPFAST : la clé d'uv_take vaut encore si sa tête n'a
                       pas bougé (rien d'autre n'a pu changer depuis) */
                    unsigned long h[VKEY_HEAD];
                    vd_key_head(p, h);
                    vd_store_k(p, 1, &ti, fmt, gs,
                               memcmp(h, vk, sizeof(h)) == 0 ? vk : 0);
                } else
                    vd_store(p, 1, &ti, fmt, gs);
                p->vd_fresh = 1;
                return geom_dispatch_publish(p, fmt);
            }
            UVC.pending = 1;            /* contrôle : le complet suit, comparé */
            UVC.wide = uvw_last;
            UVC.ok = 1;
            UVC.ti = ti;
            UVC.fmt = fmt;
            UVC.gs = gs;
        } else {
            G.n_uv_full++;
        }
    }
    us_open();                          /* mémoire des unités, le temps du verdict */
    if (p && geom_ok(p)) {
        TexInfo ti;
        unsigned long fmt, gs, ep0 = vd_epoch;
        /* Téléverser maintenant : si une police n'est pas encore prête, on
           laisse GLEngine transformer (bit 0 = 0) plutôt que de jeter le
           premier lot de glyphes sous T&L. Le dispatch suivant réessaiera. */
        if (!texture_ok(p, &ti)) {
            flush();                    /* peut relâcher G.mu : relevé à refaire */
            us_close();
            us_open();
            if (!texture_ok(p, &ti)) {
                us_close();
                p->geom_on = 0;
                if (G.count)
                    cnt_keep(p, 0, 0, 0);
                if (wl) {               /* lot 3, contrôle */
                    VD.wl_skip++;
                    vd_check_at(p, "dispatch", 1, 0, 0, 0, 0, vd_epoch != ep0);
                }
                uv_check(p, 0, 0, 0, 0);
                if (G.verdict) {        /* lot 2 */
                    vd_store(p, 0, 0, 0, 0);
                    p->vd_fresh = 1;
                }
                return 0;
            }
        }
        /* lot 0 : le verdict tel que le dessin le recalculera. geom_format
           est sans effet de bord ; sous ARRAY=2 il sert aussi plus bas
           (p->geom_fmt) : calculé une fois. Lot 2 : le verdict est rangé
           pour le dessin (vd_store), tailles des génériques comprises. */
        fmt = geom_format(p);
        if (QGPU_VF_WORDS(fmt) * 4 > GLD_VERTEX_SIZE) {
            /* Finding 9 (relecture du 29/09) : un sommet plus large que celui
               de GLEngine (0x100 octets) ne tient ni dans son tampon interne
               ni dans geom_scratch, compté à ce pas (P3). Atteignable avec
               8 unités + génériques (glsl_need rend tout sans linker). Même
               refus que texture_ok : GLEngine transforme lui-même. */
            no(NO_G_STRIDE, QGPU_VF_WORDS(fmt) * 4, GLD_VERTEX_SIZE);
            us_close();
            p->geom_on = 0;
            if (G.count)
                cnt_keep(p, 0, 0, 0);
            if (wl) {                   /* lot 3, contrôle */
                VD.wl_skip++;
                vd_check_at(p, "dispatch", 1, 0, 0, 0, 0, vd_epoch != ep0);
            }
            uv_check(p, 0, 0, 0, 0);
            if (G.verdict) {            /* lot 2 */
                vd_store(p, 0, 0, 0, 0);
                p->vd_fresh = 1;
            }
            return 0;
        }
        us_close();
        if (G.count)
            cnt_keep(p, 1, &ti, fmt);
        if (G.verdict) {
            unsigned char *g = gls(p);
            unsigned char *V = g ? (unsigned char *)GLD_U32(g, GS_VAO) : 0;
            gs = va_gen_sizes(p, V, fmt);
            if (wl) {                   /* lot 3, contrôle */
                VD.wl_skip++;
                vd_check_at(p, "dispatch", 1, 1, &ti, fmt, gs, vd_epoch != ep0);
            }
            uv_check(p, 1, &ti, fmt, gs);
            vd_store(p, 1, &ti, fmt, gs);
            p->vd_fresh = 1;
        }
        bits = geom_dispatch_publish(p, fmt);
    } else if (p) {
        us_close();
        p->geom_on = 0;
        if (G.count)
            cnt_keep(p, 0, 0, 0);
        if (wl) {                       /* lot 3, contrôle */
            VD.wl_skip++;
            vd_check_at(p, "dispatch", 1, 0, 0, 0, 0, 0);
        }
        uv_check(p, 0, 0, 0, 0);
        if (G.verdict) {                /* lot 2 */
            vd_store(p, 0, 0, 0, 0);
            p->vd_fresh = 1;
        }
    }
    us_close();                         /* (p nul) */
    return bits;
}

long pomppc_geom_dispatch(void *ctx, const unsigned long *chg)
{
    long bits;
    if (!G.v7)
        return 0;
    pthread_mutex_lock(&G.mu);
    bits = geom_dispatch_locked(find_ctx(ctx), chg);
    UVC.pending = 0;                    /* jamais d'un dispatch à l'autre */
    pthread_mutex_unlock(&G.mu);
    return bits;
}

/* Appelé par gldCreateContext, une fois le bloc de configuration rempli par le
 * GLDriver d'Apple. cfg+0x79 = 1 donne au verrou sa valeur INITIALE ; comme
 * gctx+0x48d0 est encore nul à ce moment-là, le premier dispatch doit porter le
 * bit 1 pour que GLEngine aille lire le descripteur (d'où desc_dirty). */
void pomppc_geom_context(void *ctx, void *cfg)
{
    PCtx *p;
    if (!G.v7 || !cfg)
        return;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p) {
        p->cfg = (unsigned char *)cfg;
        p->desc_dirty = 1;
        GLD_U8(p->cfg, 0x79) = 1;
        /* +0x78 : seulement si le canal tableaux est demandé. Posé trop tôt,
           _gleDrawArraysOrElements_Exec quitte Begin/End alors que le
           descripteur est encore là — ou que les jeux n'utilisent que glBegin
           avec GL_VERTEX_ARRAY allumé. */
        /* Identifiants de format de sommet (pas imposés par GLEngine :
           0x10, 0x18, 0x20, 0x14, 0x20|0x24, 0x2c|0x34). Valeurs du GeForce3. */
        {
            static const unsigned short ids[6] = { 3, 2, 1, 6, 5, 4 };
            int i;
            for (i = 0; i < 6; i++)
                *(unsigned short *)(p->cfg + 0x7c + i * 2) = ids[i];
        }
        /* Second verrou (docs/re/capacites-glengine.md §5.3). À 0, une
           coordonnée de texture r ou q donnée ENTRE glBegin et glEnd
           (glTexCoord3f/4f, glMultiTexCoord3f… : gctx+0x486c bit 0) fait
           basculer la primitive vers le logiciel à glEnd
           (_gleForceToSoftwareTCL) — et ce repli-là perd la géométrie avec
           notre pilote : EndPrimitiveBuffer arrive avec un compte calculé
           entre deux tampons différents. À 1, comme le pilote GeForce3,
           GLEngine reste sur nous et le descripteur (4 composantes par unité)
           porte s, t, r, q. Relevé : docs/re/opengl-1.4.md §3. */
        if (!(getenv("POMPPC_GL_RDIRTY") && getenv("POMPPC_GL_RDIRTY")[0] == '0'))
            GLD_U8(p->cfg, 0x7a) = 1;
        /* GeForce3 : +0x7b lu seulement par _glDrawPixels_Exec. Sémantique
           ÉTABLIE en VM le 22/09/2026 (bissect f3c4280, scènes drawpack, mixte,
           v15) : à 1, GLEngine émule glDrawPixels par un quad à TEXTURE
           RECTANGLE envoyé à RenderQuads — jamais par la procédure DrawPixels
           du pilote, même installée — ; ce plugin refuse les cibles rectangle,
           le repli vers le RenderQuads logiciel d'Apple ne dessine RIEN, et
           tout glDrawPixels disparaît (v15 « glWindowPos + glDrawPixels » NON
           TENU, mixte 230/255 d'écart, drawpack 0 pixel). À 0, GLEngine fait le
           DrawPixels lui-même en logiciel, synchronisé par le repli : exact
           (v15 17/17). Le 1 avait été posé pour « polices bitmap muettes sous
           T&L » (jamais prouvé) : POMPPC_GL_DP7B=1 le remet pour l'essayer.
           Le jour où les textures rectangle seront portées sur l'hôte, 1
           deviendra le bon réglage (DrawPixels sur le GPU). */
        GLD_U8(p->cfg, 0x7b) = (getenv("POMPPC_GL_DP7B") &&
                                getenv("POMPPC_GL_DP7B")[0] == '1') ? 1 : 0;
        GLD_U32(p->cfg, 0x11c) = 0;     /* publié au premier dispatch dans le domaine */
    }
    pthread_mutex_unlock(&G.mu);
}

/* ───────────────────────────── triangles ───────────────────────────── */

typedef struct Batch {
    PCtx  *p;
    float  h, zinv;
    int    flat;
    int    fog;                         /* le mot 3 porte le facteur de brouillard */
    int    kind;                        /* RK_* */
    int    ptatt;                       /* 1.4 : points atténués, taille par point */
} Batch;

/* Prépare un lot de triangles ; 0 = passer par le logiciel. Verrou tenu. */
static void begin_common(PCtx *p, Batch *b, const TexInfo *ti)
{
    /* F1 — TOUTE rastérisation qui arrive referme le BeginPrimitiveBuffer
       resté ouvert de ce contexte : GLEngine a basculé en logiciel
       (_gleForceToSoftwareTCL) et EndPrimitiveBuffer ne viendra plus. Sans
       cela, G.npend restait posé pour toujours — flush() ne rendait plus
       jamais la zone des sommets, submit_cur restait synchrone, et prim()
       finissait par écrire hors de la tranche. */
    {   /* POMPPC_GL_PENDCLOSE=0 : A/B des traînées d'UT2004 (22/09) — ne pas
           refermer, comportement d'avant F1 (prim() refuse alors si la place
           manque). POMPPC_GL_GEOMCHECK=1 compte ces fermetures. */
        static int pendclose = -1, gc_on = -1;
        static unsigned long seen;
        if (pendclose < 0) {
            const char *e = getenv("POMPPC_GL_PENDCLOSE");
            pendclose = (e && *e == '0') ? 0 : 1;
            e = getenv("POMPPC_GL_GEOMCHECK");
            gc_on = (e && *e && *e != '0') ? 1 : 0;
        }
        if (p && p->pend_open) {
            if (gc_on && seen++ < 60)
                gl_note("GEOMCHECK pend %s par rastérisation : %lu slots à %lx, image %lu\n",
                        pendclose ? "FERMÉ" : "laissé ouvert", p->pend_slots, p->pend_off,
                        G.n_frames);
            if (pendclose)
                pend_close(p, 1);
        }
    }
    check_draw_buffer(p);
    sync_to_host(p, 1, GLD_U8(gls(p), GS_DEPTH_TEST) || stencil_active(p));
    send_state(p, ti, 0);
    b->p = p;
    b->h = (float)p->sh;
    b->zinv = 1.0f / GLD_F32(p->ctx, CTX_DEPTH_SCALE);
    b->flat = GLD_U32(gls(p), GS_SHADE_MODEL) == GL_FLAT;
    b->fog = GLD_U8(gls(p), GS_FOG) != 0;
}

/* Lignes et points : ni texture, ni stipple, ni lissage, ni décalage.
 *
 * Le pointillé de LIGNE reste hors de ce chemin même avec la v8 : l'hôte remet
 * son compteur à zéro à chaque segment d'un `DRAW_LINES`, ce qui est la règle
 * d'OpenGL pour `GL_LINES` mais pas pour un ruban — et le plugin découpe ici
 * les rubans en segments indépendants. Le chemin brut, lui, transmet le mode de
 * primitive et l'hôte tient le compteur correctement : c'est là que le
 * pointillé de ligne est accéléré.
 *
 * Les paramètres de point (GL 1.4) : `QGPU_SK_POINT_SIZE` est une seule valeur
 * par dessin, et GLEngine ne met pas la taille dérivée dans le sommet. Avec
 * G.tex14, pt_size la calcule point par point depuis les coordonnées œil du
 * sommet ; sans, l'atténuation est refusée (elle sortait à la taille de base,
 * en silence). */
static int begin_lp(PCtx *p, Batch *b, int lines)
{
    unsigned char *g;
    const float *att;
    if (!accel_ok(p) || texturing_on(p) || !ensure_surface(p))
        return 0;
    g = gls(p);
    if (lines ? (GLD_U8(g, GS_LINE_STIPPLE) || GLD_U8(g, GS_LINE_SMOOTH) || GLD_U8(g, GS_POLY_OFS_LINE))
              : (GLD_U8(g, GS_POINT_SMOOTH) || GLD_U8(g, GS_POLY_OFS_PT)))
        return 0;
    att = (const float *)(g + GS_POINT_ATT);
    if (!lines && (att[0] != 1.0f || att[1] != 0.0f || att[2] != 0.0f) &&
        !(G.tex14 && point_params_ok(g)))
        return no(NO_G_POINT, fbits(att[1]), fbits(att[2]));
    begin_common(p, b, 0);
    b->kind = lines ? RK_LINES : RK_POINTS;
    b->ptatt = !lines && !point_att_default(g);
    return 1;
}

static int begin_tris(PCtx *p, Batch *b)
{
    TexInfo ti;
    if (!accel_ok(p))
        return 0;
    if (!ensure_surface(p))
        return no(NO_SURFACE, GLD_U32(p->ctx, CTX_WIDTH), GLD_U32(p->ctx, CTX_HEIGHT));
    if (!texture_ok(p, &ti))
        return 0;
    begin_common(p, b, &ti);
    /* le sommet porte les coordonnées de toutes les unités jusqu'à la
       dernière active (une unité coupée laisse passer la couleur) */
    b->kind = RK_TRI;
    if (ti.u[3].t)      b->kind = RK_TRI_TEX4;
    else if (ti.u[2].t) b->kind = RK_TRI_TEX3;
    else if (ti.u[1].t) b->kind = RK_TRI_TEX2;
    else if (ti.u[0].t) b->kind = RK_TRI_TEX;
    /* v11 : sous la spéculaire séparée, GLEngine laisse la spéculaire HORS de
       la couleur primaire (en V_SEC) ; l'hôte l'ajoute après la texture. Avant
       la v11 elle était perdue — comme sous le rendu d'Apple, qui l'ignore. */
    if (G.q.version >= 11 &&
        (GLD_U8(gls(p), GS_LIGHTING) ? U16(gls(p), GS_COLOR_CONTROL) == 0x81FA
                                     : G.tex14 && GLD_U8(gls(p), GS_COLOR_SUM)))
        b->kind = RK_TRI_SEC0 + rk_units[b->kind];
    return 1;
}

static void put_vertex(const Batch *b, float *o, const unsigned char *v, const unsigned char *col)
{
    const float *c = (const float *)(col + V_COLOR);
    int u, k, nu = rk_units[b->kind];
    for (u = 0; u < nu; u++) {
        const float *t = (const float *)(v + V_TEX(u));
        for (k = 0; k < 4; k++)
            o[8 + 4 * u + k] = sane_f(t[k]);
    }
    o[0] = sane_f(GLD_F32(v, V_X));
    o[1] = sane_f(b->h - GLD_F32(v, V_Y));
    o[2] = clamp01(GLD_F32(v, V_Z) * b->zinv);
    o[3] = b->fog ? clamp01(GLD_F32(v, V_FOG)) : 1.0f;
    o[4] = clamp01(c[0]);
    o[5] = clamp01(c[1]);
    o[6] = clamp01(c[2]);
    o[7] = clamp01(c[3]);
    if (RK_IS_SEC(b->kind)) {
        /* après les coordonnées de texture ; en ombrage plat, celle du sommet
           provoquant, comme la couleur primaire (`col`) */
        const float *sc = (const float *)(col + V_SEC);
        o[8 + 4 * nu] = clamp01(sc[0]);
        o[9 + 4 * nu] = clamp01(sc[1]);
        o[10 + 4 * nu] = clamp01(sc[2]);
    }
}

/* Ajoute une primitive de n sommets (3, 2 ou 1) à la série du lot ;
   `prov` = sommet porteur de la couleur en ombrage plat. */
static void prim(Batch *b, int n, const unsigned char **v, const unsigned char *prov)
{
    float *o;
    unsigned long vw = rk_words[b->kind];
    int i;
    stream_ready();                     /* F9 : G.vtx / G.win relus après */
    /* UT2004 laisse des NaN (positions, texcoords) : un seul ferait rejeter
       tout le DRAW_TRIANGLES_TEX. On saute la primitive, le reste part.
       Colin McRae (menu 3D, ciel) envoie aussi des sommets fenêtre hors de
       tout écran — Apple n'a pas découpé w=0. Un seul hors bande de garde
       (4× le drawable) peint un triangle géant sur le HUD. */
    {
        float xmax = (float)((int)GLD_U32(b->p->ctx, CTX_WIDTH)  * 4);
        float ymax = (float)((int)GLD_U32(b->p->ctx, CTX_HEIGHT) * 4);
        if (!(xmax > 0.0f)) xmax = 4096.0f;
        if (!(ymax > 0.0f)) ymax = 4096.0f;
        for (i = 0; i < n; i++) {
            float x = GLD_F32(v[i], V_X), y = GLD_F32(v[i], V_Y);
            if (!(x > -xmax && x < xmax && y > -ymax && y < ymax))
                return;
        }
    }
    /* VTX_LIMIT, pas VTX_END : le haut de la zone porte les indices de la
       fusion, et les deux chemins cohabitent dans la même image (scène mixte). */
    if (VTX_OFF + G.vtx + (unsigned long)n * vw * 4 > VTX_LIMIT) {
        flush();                        /* l'état GL reste sur le device, par contexte */
        /* F1 — flush() NE REND la zone des sommets que si aucun
           BeginPrimitiveBuffer n'est ouvert (G.npend). Le cas arrive vraiment :
           GLEngine ouvre un tampon puis bascule en logiciel
           (_gleForceToSoftwareTCL) et rastérise sans jamais appeler
           EndPrimitiveBuffer. On écrivait alors au-delà de VTX_LIMIT, puis
           dans les indices, puis dans l'arène, puis hors de la tranche —
           Bus error. On jette le lot : le rendu reste exact à la primitive
           près, et la suivante repartira après le prochain vidage. */
        if (VTX_OFF + G.vtx + (unsigned long)n * vw * 4 > VTX_LIMIT) {
            no(NO_BUFFER, G.vtx, (unsigned long)n * vw * 4);
            G.n_geomdrop++;
            return;
        }
    }
    if (G.run_ctx != b->p || G.bound != b->p || G.run_kind != b->kind) {
        reserve(b->p, 0);               /* ferme la série précédente, lie le contexte */
        G.run_ctx = b->p;
        G.run_start = G.vtx;
        G.run_count = 0;
        G.run_kind = b->kind;
    }
    o = (float *)(G.win + VTX_OFF + G.vtx);
    for (i = 0; i < n; i++)
        put_vertex(b, o + i * vw, v[i], b->flat ? prov : v[i]);
    G.vtx += n * vw * 4;
    G.run_count += n;
}

static void tri(Batch *b, const unsigned char *v0, const unsigned char *v1,
                const unsigned char *v2, const unsigned char *prov)
{
    const unsigned char *v[3];
    v[0] = v0; v[1] = v1; v[2] = v2;
    prim(b, 3, v, prov);
    G.n_tris++;
    if (rk_units[b->kind])
        G.n_textris++;
}

static void seg(Batch *b, const unsigned char *v0, const unsigned char *v1,
                const unsigned char *prov)
{
    const unsigned char *v[2];
    v[0] = v0; v[1] = v1;
    prim(b, 2, v, prov);
    G.n_lines++;
}

/* Points atténués au chemin hérité : DRAW_POINTS n'a qu'une taille par dessin
 * (QGPU_SK_POINT_SIZE). GLEngine laisse dans le sommet les coordonnées ŒIL
 * (V_EYE, relevé : sonde ptprobe) ; la taille dérivée se calcule donc ici,
 * point par point, avec la règle de l'hôte (qgpu_point_size), et la clé ne
 * change que si la taille arrondie change. */
static void pt_size(Batch *b, const unsigned char *v0)
{
    const unsigned char *g = gls(b->p);
    const float *e = (const float *)(v0 + V_EYE), *att = (const float *)(g + GS_POINT_ATT);
    float d = sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
    float den = att[0] + att[1] * d + att[2] * d * d, mx = point_max(g);
    float sz = GLD_F32(g, GS_POINT_SIZE), mn = GLD_F32(g, GS_POINT_SIZE_MIN);
    unsigned long *c, bits;
    sz = den > 0.0f ? sz * sqrtf(1.0f / den) : mx;
    if (sz > mx) sz = mx;
    if (sz < mn) sz = mn;
    if (!(sz >= 1.0f)) sz = 1.0f;
    if (sz > 64.0f) sz = 64.0f;
    sz = (float)(int)(sz + 0.5f);
    bits = fbits(sz);
    if (b->p->st_valid && !b->p->st_host && b->p->st[QGPU_SK_POINT_SIZE] == bits)
        return;
    c = reserve(b->p, QGPU_LEN_SET_STATE);     /* ferme la série en cours */
    c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
    c[1] = QGPU_SK_POINT_SIZE;
    c[2] = bits;
    b->p->st[QGPU_SK_POINT_SIZE] = bits;
    b->p->st_dirty = 1;                 /* lot 4 : p->st n'est plus le calcul */
    b->p->stp_valid = 0;
    b->p->stp_gen++;
}

static void pt(Batch *b, const unsigned char *v0)
{
    if (b->ptatt)
        pt_size(b, v0);
    prim(b, 1, &v0, v0);
    G.n_points++;
}

static void end_tris(Batch *b)
{
    b->p->color = HOST_NEWER;
    if (writes_depth(b->p))
        b->p->depth = HOST_NEWER;
}

static void lazy_sync(PCtx *p);

/* Repli : synchronise l'invité et marque ce que le logiciel va écrire.
 * `touches_depth` : la procédure lit ou écrit la profondeur. */
static void *fallback(PCtx *p, int slot, int writes_color, int touches_depth)
{
    /* Le rendu d'Apple va travailler : il doit d'abord connaître tous les
       changements d'état que la transmission paresseuse lui a tus. AVANT la
       relecture, parce que c'est ce dispatch qui alloue au besoin son tampon
       de profondeur. Les échanges n'en ont pas besoin (gldSwapBuffers ne lit
       que le tampon de dessin, tenu à jour par le bit 0x80). */
    if (slot != PROC_Swap58 && slot != PROC_Swap5c && slot != PROC_Swap60)
        lazy_sync(p);
    if (G.state > 0 && p->surf >= 0) {
        sync_to_sw_locked(p, touches_depth);
        check_draw_buffer(p);
        if (writes_color)
            p->color = SW_NEWER;
        /* Seulement si la profondeur de l'hôte a pu être relue : sinon elle
           reste la référence (voir sync_to_sw_locked). */
        if (touches_depth && writes_depth(p) && p->depth == SYNCED)
            p->depth = SW_NEWER;
        /* Requête d'occlusion ouverte : l'hôte ne verra pas ces fragments. On
           majore (voir la section « requêtes d'occlusion ») plutôt que de
           rendre un compte trop petit, qui ferait sauter un objet visible. */
        if (p->q_open >= 0 && (writes_color || touches_depth)) {
            p->q_extra = sat_add(p->q_extra, p->sw * p->sh);
            no(NO_Q_FALLBACK, (unsigned long)slot, p->q_extra);
        }
        G.n_fallback++;
        fb_count[slot]++;
        if (fb_count[slot] <= 3 || fb_count[slot] == 100 || fb_count[slot] == 1000)
            gl_note("REPLI %s n° %lu, image %lu\n", pomppc_proc_name(slot), fb_count[slot],
                    G.n_frames);
    }
    return p->real[slot];
}

typedef long (*proc4)(void *, void *, long, long);
typedef long (*proc5)(void *, void *, void *, long, long);
typedef long (*proc8)(void *, long, long, long, long, long, long, long);

#define VTX(base, i) ((const unsigned char *)(base) + (i) * GLD_VERTEX_SIZE)

/* ───────── repli Apple : jamais de sommet fenêtre NaN ou démesuré ─────────
 * Le rastériseur logiciel d'Apple, à qui les a_* rendent ce que l'hôte ne
 * prend pas, boucle SANS FIN sur un sommet fenêtre NaN ou démesuré : Colin
 * McRae, 23/09/2026 (VM figée et lue par le moniteur), ligne de balayage de
 * y = -1,5e9 à 600 sur un polygone dont trois sommets valaient NaN et le
 * quatrième w = 5e-11 — le clipper de GLEngine ne découpe pas w ≈ 0. Le
 * chemin hôte jette ces sommets (prim(), bande de garde) ; on fait pareil
 * avant de donner quoi que ce soit à Apple : les primitives sont recomposées
 * en triangles, segments ou points indépendants, seules les saines partent. */
static int apple_vtx_ok(PCtx *p, const unsigned char *v)
{
    float x = GLD_F32(v, V_X), y = GLD_F32(v, V_Y), z = GLD_F32(v, V_Z);
    float xmax = (float)((int)GLD_U32(p->ctx, CTX_WIDTH)  * 4);
    float ymax = (float)((int)GLD_U32(p->ctx, CTX_HEIGHT) * 4);
    if (!(xmax > 0.0f)) xmax = 4096.0f;
    if (!(ymax > 0.0f)) ymax = 4096.0f;
    /* un NaN échoue à toute comparaison : il est retenu ici */
    return x > -xmax && x < xmax && y > -ymax && y < ymax && z > -1e9f && z < 1e9f;
}

#define APPLE_V(base, ptrs, i) ((ptrs) ? (ptrs)[i] : VTX(base, i))

static int apple_batch_ok(PCtx *p, const void *base, const unsigned char **ptrs, long n)
{
    long i;
    for (i = 0; i < n; i++)
        if (!apple_vtx_ok(p, APPLE_V(base, ptrs, i)))
            return 0;
    return 1;
}

enum { AK_TRIS, AK_STRIP, AK_FAN, AK_QUADS, AK_QUADSTRIP, AK_POLY,
       AK_LINES, AK_LINESTRIP, AK_LINELOOP, AK_POINTS };

/* Recompose le lot en primitives indépendantes de `per` sommets, retire
 * celles qui portent un sommet malsain, et rend le reste à Apple par la
 * procédure indépendante (Triangles, Lines, Points). Verrou tenu à l'appel ;
 * lâché ici, avant le rendu d'Apple. Rend ce que rendent les a_*. */
static long apple_guard(PCtx *p, void *ctx, long flags, int kind,
                        const void *base, const unsigned char **ptrs,
                        const unsigned char *hub, long n)
{
    const unsigned char **v = 0;
    unsigned char *buf = 0;
    long i, np = 0, good = 0, cap;
    int per = (kind >= AK_LINES && kind <= AK_LINELOOP) ? 2 : kind == AK_POINTS ? 1 : 3;
    int slot = per == 3 ? PROC_RenderTriangles : per == 2 ? PROC_RenderLines : PROC_RenderPoints;
    proc4 real;

    cap = (n > 0 ? n * 2 + 2 : 0) * per;
    v = cap ? (const unsigned char **)malloc((size_t)cap * sizeof(*v)) : 0;
    if (v) {
#define ADD3(a, b, c) do { v[np * 3] = (a); v[np * 3 + 1] = (b); v[np * 3 + 2] = (c); np++; } while (0)
#define ADD2(a, b)    do { v[np * 2] = (a); v[np * 2 + 1] = (b); np++; } while (0)
#define VV(i)         APPLE_V(base, ptrs, i)
        switch (kind) {
        case AK_TRIS:
            for (i = 0; i + 2 < n; i += 3) ADD3(VV(i), VV(i + 1), VV(i + 2));
            break;
        case AK_STRIP:
            for (i = 0; i + 2 < n; i++)
                if (i & 1) ADD3(VV(i + 1), VV(i), VV(i + 2));
                else       ADD3(VV(i), VV(i + 1), VV(i + 2));
            break;
        case AK_FAN:
            for (i = 0; i + 1 < n; i++) ADD3(hub, VV(i), VV(i + 1));
            break;
        case AK_QUADS:
            for (i = 0; i + 3 < n; i += 4) {
                ADD3(VV(i), VV(i + 1), VV(i + 2));
                ADD3(VV(i), VV(i + 2), VV(i + 3));
            }
            break;
        case AK_QUADSTRIP:
            for (i = 0; i + 3 < n; i += 2) {
                ADD3(VV(i), VV(i + 1), VV(i + 3));
                ADD3(VV(i), VV(i + 3), VV(i + 2));
            }
            break;
        case AK_POLY:
            for (i = 1; i + 1 < n; i++) ADD3(VV(0), VV(i), VV(i + 1));
            break;
        case AK_LINES:
            for (i = 0; i + 1 < n; i += 2) ADD2(VV(i), VV(i + 1));
            break;
        case AK_LINESTRIP:
        case AK_LINELOOP:
            for (i = 0; i + 1 < n; i++) ADD2(VV(i), VV(i + 1));
            if (kind == AK_LINELOOP && n > 1) ADD2(VV(n - 1), VV(0));
            break;
        case AK_POINTS:
            for (i = 0; i < n; i++) { v[np] = VV(i); np++; }
            break;
        }
#undef ADD3
#undef ADD2
#undef VV
        for (i = 0; i < np; i++) {
            int k, ok = 1;
            for (k = 0; k < per; k++)
                if (!apple_vtx_ok(p, v[i * per + k]))
                    ok = 0;
            if (ok) {
                if (i != good)
                    memcpy(&v[good * per], &v[i * per], (size_t)per * sizeof(*v));
                good++;
            }
        }
    }
    no(NO_APPLE_NAN, (unsigned long)(np - good), (unsigned long)kind);
    G.n_geomdrop += np - good;
    real = (proc4)fallback(p, slot, 1, 1);
    if (good && real)
        buf = (unsigned char *)malloc((size_t)good * per * GLD_VERTEX_SIZE);
    if (buf)
        for (i = 0; i < good * per; i++)
            memcpy(buf + i * GLD_VERTEX_SIZE, v[i], GLD_VERTEX_SIZE);
    pthread_mutex_unlock(&G.mu);
    if (buf)
        real(ctx, buf, good * per, flags);
    free(buf);
    free(v);
    return 0;
}

static long a_triangles(void *ctx, void *verts, long n, long flags)
{
    PCtx *p;
    Batch b;
    long i;
    proc4 real;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && begin_tris(p, &b)) {
        for (i = 0; i + 2 < n; i += 3)
            tri(&b, VTX(verts, i), VTX(verts, i + 1), VTX(verts, i + 2), VTX(verts, i + 2));
        end_tris(&b);
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    if (p && !apple_batch_ok(p, verts, 0, n))
        return apple_guard(p, ctx, flags, AK_TRIS, verts, 0, 0, n);
    real = p ? (proc4)fallback(p, PROC_RenderTriangles, 1, 1) : 0;
    pthread_mutex_unlock(&G.mu);
    return real ? real(ctx, verts, n, flags) : 0;
}

static long a_strip(void *ctx, void *verts, long n, long flags)
{
    PCtx *p;
    Batch b;
    long i;
    proc4 real;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && begin_tris(p, &b)) {
        for (i = 0; i + 2 < n; i++)
            tri(&b, VTX(verts, i), VTX(verts, i + 1), VTX(verts, i + 2), VTX(verts, i + 2));
        end_tris(&b);
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    if (p && cmr_probe()) {
        static long k;
        if (k++ < cmr_probe())
            gl_note("REPLI a_strip ctx %p n %ld : état %d cassé %d qctx %ld %lux%lu bits %lu\n", ctx, n,
                    (int)G.state, (int)p->broken, (long)p->qctx, GLD_U32(p->ctx, CTX_WIDTH),
                    GLD_U32(p->ctx, CTX_HEIGHT), GLD_U32(p->ctx, CTX_COLOR_BITS));
    }
    if (p && !apple_batch_ok(p, verts, 0, n))
        return apple_guard(p, ctx, flags, AK_STRIP, verts, 0, 0, n);
    real = p ? (proc4)fallback(p, PROC_RenderTriangleStrip, 1, 1) : 0;
    pthread_mutex_unlock(&G.mu);
    return real ? real(ctx, verts, n, flags) : 0;
}

/* Éventail : (ctx, pivot, sommets suivants, n, drapeaux) */
static long a_fan(void *ctx, void *hub, void *verts, long n, long flags)
{
    PCtx *p;
    Batch b;
    long i;
    proc5 real;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && begin_tris(p, &b)) {
        for (i = 0; i + 1 < n; i++)
            tri(&b, (const unsigned char *)hub, VTX(verts, i), VTX(verts, i + 1), VTX(verts, i + 1));
        end_tris(&b);
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    if (p && (!apple_vtx_ok(p, (const unsigned char *)hub) || !apple_batch_ok(p, verts, 0, n)))
        return apple_guard(p, ctx, flags, AK_FAN, verts, 0, (const unsigned char *)hub, n);
    real = p ? (proc5)fallback(p, PROC_RenderTriangleFan, 1, 1) : 0;
    pthread_mutex_unlock(&G.mu);
    return real ? real(ctx, hub, verts, n, flags) : 0;
}

static long a_quads(void *ctx, void *verts, long n, long flags)
{
    PCtx *p;
    Batch b;
    long i;
    proc4 real;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && begin_tris(p, &b)) {
        for (i = 0; i + 3 < n; i += 4) {
            tri(&b, VTX(verts, i), VTX(verts, i + 1), VTX(verts, i + 2), VTX(verts, i + 3));
            tri(&b, VTX(verts, i), VTX(verts, i + 2), VTX(verts, i + 3), VTX(verts, i + 3));
        }
        end_tris(&b);
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    if (p && !apple_batch_ok(p, verts, 0, n))
        return apple_guard(p, ctx, flags, AK_QUADS, verts, 0, 0, n);
    real = p ? (proc4)fallback(p, PROC_RenderQuads, 1, 1) : 0;
    pthread_mutex_unlock(&G.mu);
    return real ? real(ctx, verts, n, flags) : 0;
}

static long a_quadstrip(void *ctx, void *verts, long n, long flags)
{
    PCtx *p;
    Batch b;
    long i;
    proc4 real;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && begin_tris(p, &b)) {
        for (i = 0; i + 3 < n; i += 2) {
            tri(&b, VTX(verts, i), VTX(verts, i + 1), VTX(verts, i + 3), VTX(verts, i + 3));
            tri(&b, VTX(verts, i), VTX(verts, i + 3), VTX(verts, i + 2), VTX(verts, i + 3));
        }
        end_tris(&b);
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    if (p && !apple_batch_ok(p, verts, 0, n))
        return apple_guard(p, ctx, flags, AK_QUADSTRIP, verts, 0, 0, n);
    real = p ? (proc4)fallback(p, PROC_RenderQuadStrip, 1, 1) : 0;
    pthread_mutex_unlock(&G.mu);
    return real ? real(ctx, verts, n, flags) : 0;
}

/* Polygone convexe : éventail depuis le premier sommet, qui porte la couleur. */
static long a_polygon(void *ctx, void *verts, long n, long flags)
{
    PCtx *p;
    Batch b;
    long i;
    proc4 real;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && begin_tris(p, &b)) {
        for (i = 1; i + 1 < n; i++)
            tri(&b, VTX(verts, 0), VTX(verts, i), VTX(verts, i + 1), VTX(verts, 0));
        end_tris(&b);
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    if (p && !apple_batch_ok(p, verts, 0, n))
        return apple_guard(p, ctx, flags, AK_POLY, verts, 0, 0, n);
    real = p ? (proc4)fallback(p, PROC_RenderPolygon, 1, 1) : 0;
    pthread_mutex_unlock(&G.mu);
    return real ? real(ctx, verts, n, flags) : 0;
}

/* Garde de faute des procédures à tableau de pointeurs (voir proc_jmp).
 * P2 (relecture du 24/09) : armée VERROU TENU (sigsetjmp après le lock), et
 * seulement autour des lectures de la mémoire de l'application (calcul des
 * primitives, apple_batch_ok, apple_ptrs_touch) ; jamais autour de
 * begin_*, fallback(), apple_guard() (malloc/free) ni du rendu d'Apple
 * real(...) — une faute là reste la leur. Désarmée avant tout unlock de
 * l'appelant ; les unlocks du vidage (flush → wait_half_ex, stream_ready)
 * la mettent de côté eux-mêmes (finding 1, relecture du 29/09 : guards_park).
 * `jb` : tampon de saut LOCAL de l'appelant, sur sa pile.
 * P3 : le fil qui arme est noté (proc_thr). crash_hook_fresh : voir sa
 * définition (gestionnaires relus avant la première image). */
#define PROC_GUARD_ARM()    do { crash_hook_fresh(); proc_thr = self_thr(); \
                                 proc_jb = &jb; proc_jmp_on = 1; } while (0)
#define PROC_GUARD_DISARM() do { proc_jmp_on = 0; } while (0)

/* Lit chaque pointeur et les deux bouts de chaque sommet, sous garde, avant
 * apple_guard : apple_batch_ok s'arrête au premier sommet malsain, et
 * apple_guard (hors garde) relit tout le lot. */
static void apple_ptrs_touch(const unsigned char **ptrs, long n)
{
    volatile unsigned char sink = 0;
    long i;
    for (i = 0; i < n; i++) {
        const unsigned char *v = ptrs[i];
        sink = v[0];
        sink = v[GLD_VERTEX_SIZE - 1];
    }
    (void)sink;
}

/* Retour de faute d'une procédure à pointeurs : verrou tenu, garde déjà
 * désarmée par le crochet. Primitive jetée, verrou rendu. I8 (relecture du
 * 24/09) : si le lot hôte était ouvert (`opened`), des primitives ont pu
 * partir avant la faute — l'hôte devient la référence, comme dans end_tris. */
static long proc_fault(PCtx *p, int opened, const char *name, long n)
{
    static unsigned long told;
    proc_jmp_on = 0;
    if (p && opened) {
        p->color = HOST_NEWER;
        if (writes_depth(p))
            p->depth = HOST_NEWER;
    }
    if (told < 5) {
        told++;
        gl_note("PROC %s : faute de lecture (n %ld) : primitive jetee\n", name, n);
    }
    G.n_geomdrop++;
    G.n_dropped_fault++;
    pthread_mutex_unlock(&G.mu);
    return 0;
}

static long a_polygon_ptr(void *ctx, void *vptrs, long n, long flags)
{
    PCtx *p;
    Batch b;
    long i;
    int ok;
    proc4 real;
    const unsigned char **pp = (const unsigned char **)vptrs;
    volatile int opened = 0;
    sigjmp_buf jb;                      /* finding 1 (29/09) : sur NOTRE pile */
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (sigsetjmp(jb, 0) != 0)
        return proc_fault(p, opened, "a_polygon_ptr", n);
    if (p && begin_tris(p, &b)) {
        opened = 1;
        PROC_GUARD_ARM();
        for (i = 1; i + 1 < n; i++)
            tri(&b, pp[0], pp[i], pp[i + 1], pp[0]);
        PROC_GUARD_DISARM();
        end_tris(&b);
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    if (p) {
        PROC_GUARD_ARM();
        ok = apple_batch_ok(p, 0, pp, n);
        if (!ok)
            apple_ptrs_touch(pp, n);
        PROC_GUARD_DISARM();
        if (!ok)
            return apple_guard(p, ctx, flags, AK_POLY, 0, pp, 0, n);
    }
    real = p ? (proc4)fallback(p, PROC_RenderPolygonPtr, 1, 1) : 0;
    pthread_mutex_unlock(&G.mu);
    return real ? real(ctx, vptrs, n, flags) : 0;
}

/* ───────────────────────────── lignes et points ───────────────────────────── */

typedef long (*lp_fn)(void *, void *, long, long);

/* Enveloppe commune : `body` émet les primitives si le lot a pu s'ouvrir.
   `ptrs` (constante) : tableau de pointeurs, lectures sous la garde proc_jmp
   (P2, relecture du 24/09 : armée verrou tenu, hors fallback/apple_guard/real). */
#define LP_PROC(name, slot, lines, kind, ptrs, body)                            \
static long name(void *ctx, void *verts, long n, long flags)                     \
{                                                                               \
    PCtx *p;                                                                    \
    Batch b;                                                                    \
    long i;                                                                     \
    int ok;                                                                     \
    lp_fn real;                                                                 \
    volatile int opened = 0;                                                    \
    sigjmp_buf jb;                      /* finding 1 (29/09) : sur NOTRE pile */ \
    pthread_mutex_lock(&G.mu);                                                  \
    p = find_ctx(ctx);                                                          \
    if (ptrs) {                                                                 \
        if (sigsetjmp(jb, 0) != 0)                                              \
            return proc_fault(p, opened, #name, n);                             \
    }                                                                           \
    if (p && begin_lp(p, &b, lines)) {                                          \
        opened = 1;                                                             \
        if (ptrs)                                                               \
            PROC_GUARD_ARM();                                                   \
        body                                                                    \
        if (ptrs)                                                               \
            PROC_GUARD_DISARM();                                                \
        p->color = HOST_NEWER;                                                  \
        if (writes_depth(p))                                                    \
            p->depth = HOST_NEWER;                                              \
        pthread_mutex_unlock(&G.mu);                                            \
        return 0;                                                               \
    }                                                                           \
    if (p) {                                                                    \
        if (ptrs)                                                               \
            PROC_GUARD_ARM();                                                   \
        ok = apple_batch_ok(p, (ptrs) ? 0 : verts,                              \
                            (ptrs) ? (const unsigned char **)verts : 0, n);     \
        if (ptrs) {                                                             \
            if (!ok)                                                            \
                apple_ptrs_touch((const unsigned char **)verts, n);             \
            PROC_GUARD_DISARM();                                                \
        }                                                                       \
        if (!ok)                                                                \
            return apple_guard(p, ctx, flags, kind, (ptrs) ? 0 : verts,         \
                               (ptrs) ? (const unsigned char **)verts : 0, 0, n); \
    }                                                                           \
    real = p ? (lp_fn)fallback(p, slot, 1, 1) : 0;                              \
    pthread_mutex_unlock(&G.mu);                                                \
    return real ? real(ctx, verts, n, flags) : 0;                               \
}

#define PP(i) (((const unsigned char **)verts)[i])

/* segments indépendants : la couleur plate est celle du second sommet */
LP_PROC(a_lines, PROC_RenderLines, 1, AK_LINES, 0,
    for (i = 0; i + 1 < n; i += 2)
        seg(&b, VTX(verts, i), VTX(verts, i + 1), VTX(verts, i + 1));)
LP_PROC(a_linestrip, PROC_RenderLineStrip, 1, AK_LINESTRIP, 0,
    for (i = 0; i + 1 < n; i++)
        seg(&b, VTX(verts, i), VTX(verts, i + 1), VTX(verts, i + 1));)
/* boucle : le segment de fermeture prend la couleur du premier sommet */
LP_PROC(a_lineloop, PROC_RenderLineLoop, 1, AK_LINELOOP, 0,
    for (i = 0; i + 1 < n; i++)
        seg(&b, VTX(verts, i), VTX(verts, i + 1), VTX(verts, i + 1));
    if (n > 1)
        seg(&b, VTX(verts, n - 1), VTX(verts, 0), VTX(verts, 0));)
/* (ctx, pointeurs, n, mode) : paires de pointeurs */
LP_PROC(a_lines_ptr, PROC_RenderLinesPtr, 1, AK_LINES, 1,
    for (i = 0; i + 1 < n; i += 2)
        seg(&b, PP(i), PP(i + 1), PP(i + 1));)
LP_PROC(a_points, PROC_RenderPoints, 0, AK_POINTS, 0,
    for (i = 0; i < n; i++)
        pt(&b, VTX(verts, i));)
LP_PROC(a_points_ptr, PROC_RenderPointsPtr, 0, AK_POINTS, 1,
    for (i = 0; i < n; i++)
        pt(&b, PP(i));)

/* ───────────────────────────── effacement ───────────────────────────── */

static long a_clear(void *ctx, long mask, long c, long d, long e, long f, long g8, long h)
{
    PCtx *p;
    unsigned char *g;
    unsigned long v[QGPU_SK_COUNT], *cmd;
    long host = mask & (GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    long rest;
    proc8 real = 0;

    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (!p) {
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    real = (proc8)p->real[PROC_Clear];
    /* le stencil s'efface sur l'hôte quand le contexte en a un que l'on sait suivre */
    if ((mask & GL_STENCIL_BUFFER_BIT) && GLD_U32(p->ctx, CTX_STENCIL_BITS) == 8 &&
        GLD_U32(p->ctx, CTX_DEPTH_BITS) == 32) {
        host |= GL_STENCIL_BUFFER_BIT;
        p->sten_used = 1;
    }
    rest = mask & ~host;
    if (host && accel_ok(p) && ensure_surface(p)) {
        const float *cc;
        int full, color_full, depth_full, ds_written;
        g = gls(p);
        check_draw_buffer(p);
        compute_state(p, 0, v, 0);
        full = !v[QGPU_SK_SCISSOR] ||
               (v[QGPU_SK_SCISSOR_X] == 0 && v[QGPU_SK_SCISSOR_Y] == 0 &&
                v[QGPU_SK_SCISSOR_W] == p->sw && v[QGPU_SK_SCISSOR_H] == p->sh);
        color_full = full && v[QGPU_SK_COLOR_MASK] == 0xF;
        depth_full = full && v[QGPU_SK_DEPTH_WRITE];
        /* Un effacement complet rend l'ancienne copie inutile : pas de téléversement. */
        if ((host & GL_COLOR_BUFFER_BIT) && color_full && p->color == SW_NEWER)
            p->color = SYNCED;
        /* profondeur et stencil partagent leur fraîcheur : l'ancienne copie n'est
           inutile que si TOUT le mot est réécrit */
        if (p->stencil)
            depth_full = depth_full && (host & GL_STENCIL_BUFFER_BIT) &&
                         v[QGPU_SK_STENCIL_WRITE_MASK] == 0xFF;
        if ((host & GL_DEPTH_BUFFER_BIT) && depth_full && p->depth == SW_NEWER)
            p->depth = SYNCED;
        sync_to_host(p, (host & GL_COLOR_BUFFER_BIT) != 0,
                     (host & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) != 0);
        send_state(p, 0, 0);
        cc = (const float *)(g + GS_CLEAR_COLOR);
        cmd = reserve(p, QGPU_LEN_CLEAR);
        cmd[0] = QGPU_CMD_HDR(QGPU_OP_CLEAR, QGPU_LEN_CLEAR);
        cmd[1] = ((host & GL_COLOR_BUFFER_BIT) ? QGPU_CLEAR_COLOR : 0) |
                 ((host & GL_DEPTH_BUFFER_BIT) ? QGPU_CLEAR_DEPTH : 0) |
                 (((host & GL_STENCIL_BUFFER_BIT) && p->stencil) ? QGPU_CLEAR_STENCIL : 0);
        cmd[2] = (to_u8(cc[3]) << 24) | (to_u8(cc[0]) << 16) | (to_u8(cc[1]) << 8) | to_u8(cc[2]);
        *(float *)&cmd[3] = clamp01((float)F64(g, GS_CLEAR_DEPTH));
        if (host & GL_COLOR_BUFFER_BIT)
            p->color = HOST_NEWER;
        ds_written = ((host & GL_DEPTH_BUFFER_BIT) && v[QGPU_SK_DEPTH_WRITE]) ||
                     ((host & GL_STENCIL_BUFFER_BIT) && p->stencil &&
                      v[QGPU_SK_STENCIL_WRITE_MASK]);
        if (ds_written)
            p->depth = HOST_NEWER;
        G.n_clears++;
        if (rest)
            lazy_sync(p);               /* le Clear d'Apple va servir */
        pthread_mutex_unlock(&G.mu);
        /* accumulation (et stencil d'un format non suivi) : par le logiciel */
        return rest ? real(ctx, rest, c, d, e, f, g8, h) : 0;
    }
    fallback(p, PROC_Clear, (mask & GL_COLOR_BUFFER_BIT) != 0,
             (mask & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) != 0);
    if ((((mask & GL_DEPTH_BUFFER_BIT) && GLD_U8(gls(p), GS_DEPTH_MASK)) ||
         (mask & GL_STENCIL_BUFFER_BIT)) && p->surf >= 0)
        p->depth = SW_NEWER;
    pthread_mutex_unlock(&G.mu);
    return real(ctx, mask, c, d, e, f, g8, h);
}

/* ─────────────────────────── présentation directe ───────────────────────────
 *
 * Une application plein écran (menus cachés, fenêtre de la taille de l'écran,
 * au premier plan) n'a pas besoin du WindowServer : l'image relue sur l'hôte
 * est écrite droit dans la mémoire vidéo (CGDisplayBaseAddress), et l'échange
 * d'Apple (gldSwapBuffers → glsSwapBuffers : copie dans la mémoire de la
 * fenêtre puis attente du WindowServer) est remplacé par une procédure vide,
 * comme le gldSwapNoop d'Apple pour un contexte à simple tampon.
 *
 * Vu en vrai (Zenerchi, 800x600) : l'échange attendait le WindowServer 41 %
 * du temps, et le WindowServer passait un tiers d'un cœur à recopier.
 *
 * En FENÊTRE (Marble Blast : un tiers de chaque image dans cette attente), la
 * même écriture directe vise le rectangle de la surface à l'écran, tant que
 * rien ne la recouvre et que le curseur n'y bouge pas (cursor_moving : un
 * curseur immobile n'empêche rien) ; la mémoire de la fenêtre est rafraîchie
 * par un échange normal toutes les DIRECT_REFRESH images. Sous Quartz Extreme
 * (29/10, D.qe), plein écran seulement : en fenêtre, l'image passe par
 * l'échange (voie QE). Dans le WindowServer, l'écran est celui du client 2D du
 * nub (ws_open) et POMPPC_GL_DIRECT n'est pas lue.
 *
 * Les symboles sont cherchés dans le processus (dlsym) : sans HIToolbox ou
 * CoreGraphics chargés, pas de présentation directe. POMPPC_GL_DIRECT=0 la
 * coupe, =f la limite au plein écran, =c l'admet sous un curseur qui bouge.
 * Les conditions sont réévaluées toutes
 * les DIRECT_RECHECK images. */
typedef struct { unsigned long hi, lo; } Psn;
typedef struct { float x, y, w, h; } CgRect;     /* CGRect de Tiger (32 bits) */
typedef struct { float x, y; } CgPoint;
/* Objet « drawable » de libGLSystem (ctx+4), relevé dans les vidages de trace : */
#define GD_CID   0x80             /* connexion CGS */
#define GD_WID   0x84             /* fenêtre */
#define GD_SID   0x90             /* surface de la fenêtre */
#define GD_TSID  0x88             /* 27/09 : identifiant de surface que CGLGetSurface rend,
                                     et qu'aglSurfaceTexture range dans la texture
                                     (TP_SURF_SID) — relevé scène rtt, ≠ GD_SID */
#define DIRECT_RECHECK   10       /* images entre deux réévaluations */
#define DIRECT_REFRESH   90       /* en fenêtre : un échange normal de temps en temps */
/* F7 : `ok`, le rectangle (x, y) et la date de la dernière vérification sont
   passés dans la PCtx ; ne restent ici que les propriétés de l'ÉCRAN, qui sont
   bien partagées — et relues à chaque image (Q6). */
static struct {
    int            init, enabled, windowed, over_cursor;
    int            qe;                  /* 29/10 : écran composé par Quartz Extreme */
    char           why[96];             /* pourquoi la voie directe est coupée */
    unsigned char *base;
    unsigned long  rowbytes, w, h, bpp;
    float          cur_x, cur_y;        /* curseur à la dernière vérification */
    unsigned long (*main_display)(void);
    void         *(*base_address)(unsigned long);
    unsigned long (*bytes_per_row)(unsigned long);
    unsigned long (*bits_per_pixel)(unsigned long);
    unsigned long (*pixels_wide)(unsigned long);
    unsigned long (*pixels_high)(unsigned long);
    unsigned char (*menubar_visible)(void);
    short         (*front_process)(Psn *);
    short         (*current_process)(Psn *);
    short         (*same_process)(const Psn *, const Psn *, unsigned char *);
    /* en fenêtre (SPI CoreGraphics de Tiger ; absentes : plein écran seulement) */
    long          (*window_bounds)(long cid, long wid, CgRect *);
    long          (*surface_bounds)(long cid, long wid, long sid, CgRect *);
    long          (*onscreen_list)(long cid, long owner, long max, long *list, long *count);
    long          (*cursor_location)(long cid, CgPoint *);
    long          (*cursor_visible)(void);
    long          (*surface_list)(long cid, long wid, long max, long *list, long *count);
    long          (*window_alpha)(long cid, long wid, float *alpha);
    void         *(*best_mode)(unsigned long, unsigned long, unsigned long, unsigned long, int *);
    int           (*switch_mode)(unsigned long, void *);
    /* 22/10, DISPSEED : graines de la mémoire partagée du WindowServer */
    unsigned long (*disp_seed)(void);
    unsigned long (*map_seed)(void);
    /* 22/10, WINSEED */
    unsigned long (*geo_seed)(void);
    long          (*vis_seed)(long cid, long wid, unsigned long *seed);
} D;


/* ─────────────── v20 : rendu vers texture (Colin McRae, 27/09/2026) ───────────────
 *
 * IndirectX (RenderTargetMethod 1, docs/re/cmr-rendu-vers-texture.md) rend ses
 * cibles de rendu Direct3D dans des FENÊTRES jamais montrées (CreateNewWindow
 * sans ShowWindow), une par contexte AGL, et les échantillonne dans le
 * contexte plein écran par aglSurfaceTexture : l'image de la texture est le
 * tampon avant du drawable source, mis à jour à chaque aglSwapBuffers.
 *
 *   - La source est retrouvée par l'identifiant de surface CGS que GLEngine
 *     range dans la texture (TP_SURF_SID) : celui du drawable du contexte
 *     (GD_SID).
 *   - À l'échange de la source, chaque texture qui la vise reçoit un SURF_TEX
 *     (copie sur l'hôte de la surface vers la texture) ; à la première
 *     utilisation, la texture est créée et remplie de même.
 *   - L'échange d'un drawable CACHÉ (fenêtre absente de l'écran) ne présente
 *     rien et ne rend pas la main à Apple : son image n'existe que sur l'hôte,
 *     où les textures de surface la prennent. */

static void direct_init_once(void);
/* Contexte dont le drawable est la surface CGS `sid`, ou 0. Verrou tenu. */
static PCtx *surf_source(unsigned long sid)
{
    PCtx *q;
    if (!sid)
        return 0;
    for (q = G.list; q; q = q->next) {
        unsigned char *gd = (unsigned char *)GLD_U32(q->ctx, 4);
        /* 29/10 (QE) : une fenêtre liée en surface accélérée est attachée à un
           tampon privé, son drawable n'a plus de surface CGS — c'est qe_sid
           qui la nomme (cibles de rendu cachées d'IndirectX, Colin McRae :
           sans ceci, repli chez Apple et plantage dans glrPolyRGB000) */
        if (q->pb_sid == sid || (gd && GLD_U32(gd, GD_TSID) == sid) || (q->qe_sid && q->qe_sid == sid))
            return q;
    }
    {
        static int told;
        if (told < 4) {
            told++;
            gl_note("SURFTEX : aucune source pour la surface %lx ; drawables :", sid);
            for (q = G.list; q; q = q->next) {
                unsigned char *gd = (unsigned char *)GLD_U32(q->ctx, 4);
                gl_note(" [%p qctx %ld wid %lx sid %lx]", q->ctx, (long)q->qctx,
                        gd ? GLD_U32(gd, GD_WID) : 0, gd ? GLD_U32(gd, GD_TSID) : 0);
            }
            gl_note("\n");
        }
    }
    return 0;
}

/* SURF_TEX : la surface hôte de `src` devient le niveau 0 de t. Verrou tenu. */
static void surftex_copy(PCtx *p, PTex *t, PCtx *src)
{
    unsigned long *c;
    if (t->qtex < 0 || src->surf < 0)
        return;
    /* 3e passe : un SURF_TEX refusé par le plafond mémoire (nomem_seen)
       repartait à chaque échange, refusé à chaque fois — texture vide sur
       l'hôte ; texture_uploadable_full la rend à Apple jusqu'à l'échéance. */
    if (t->nomem_until > G.n_frames)
        return;
    /* 3e passe : le cœur refuse SURF_TEX au-delà de QGPU_MAX_TEX_DIM (BAD_ARG,
       FATAL : la suite du lot perdue) alors qu'une surface peut aller à
       QGPU_MAX_SURF_DIM. texture_uploadable_full refuse ces textures. */
    if (src->sw > QGPU_MAX_TEX_DIM || src->sh > QGPU_MAX_TEX_DIM)
        return;
    if (src->color == SW_NEWER) {
        /* l'image la plus récente est dans l'invité (repli d'Apple) : la
           copie hôte serait périmée — compté, pas copié */
        G.n_surftex_sw++;
        return;
    }
    c = reserve(p, QGPU_LEN_SURF_TEX);
    c[0] = QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX);
    c[1] = t->qtex;
    c[2] = tex_is_rect(t) ? QGPU_TT_RECTANGLE : QGPU_TT_2D;
    c[3] = 0;
    c[4] = src->surf;
    t->surf_gen = src->swap_gen;
    t->surf_src = src;                  /* 3e passe : la fraîcheur dépend de LA source */
    t->surf_copied = 1;
    t->up_seq = G.sub_seq;              /* 3e passe : perte ciblée */
    G.n_surftex++;
}

/* 29/10 (Quartz Extreme, P2) : dans le WindowServer, la texture de surface
   d'une fenêtre GL (cglsSetInteger 997, _CGXGLCreateSurfaceTextureReference)
   vise une surface d'un autre processus. Le jeu publie au kext la texture hôte
   où il copie chaque image (ws_lookup) ; l'unité la lie directement — les
   identifiants hôte sont communs aux tranches. Sans export (pas encore, ou jeu
   parti), la texture propre, vide, reste liée : jamais le rendu d'Apple, qui
   lirait le pointeur 0xdeadbeef du compositeur. */
static int ws_lookup(unsigned long sid, unsigned long *tex, unsigned long *w,
                     unsigned long *h, unsigned long *seq);

static int upload_remote_surftex(PCtx *p, PTex *t, unsigned long sid)
{
    unsigned long tex, w, h, seq, *c;
    int rect = tex_is_rect(t);
    if (t->qtex < 0) {
        int r = tex_id_reserve(p, t, QGPU_LEN_TEX_CREATE3, &c);
        if (!r)
            return no(NO_TEX_ID, 0, 0);
        if (r == 1) {
            c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_CREATE3, QGPU_LEN_TEX_CREATE3);
            c[1] = t->qtex;
            c[2] = rect ? QGPU_TT_RECTANGLE : QGPU_TT_2D;
            VD_BUMP();
        }
        t->prm_valid = 0;
    }
    t->host_only = 1;
    t->dirty = 0;
    t->last_use = ++G.tex_clock;
    if (ws_lookup(sid, &tex, &w, &h, &seq)) {
        if (!t->remote || t->remote_qtex != (long)tex) {
            static int told;
            if (told < 16) {
                told++;
                pomppc_log("POMPPC: SURFTEX distante : tex %p sid %lx -> texture du jeu %lu "
                           "(%lux%lu), qtex propre %ld\n", t->drvtex, sid, tex, w, h,
                           (long)t->qtex);
            }
        }
        t->remote = 1;
        t->remote_qtex = (long)tex;
    } else {
        static int told;
        if (told < 8) {
            told++;
            pomppc_log("POMPPC: SURFTEX distante : sid %lx sans export (texture vide)\n", sid);
        }
    }
    return 1;
}

/* upload_texture d'une texture de surface : objet hôte, paramètres, image. */
static int upload_surftex(PCtx *p, PTex *t, unsigned long sid)
{
    unsigned char *gp = (unsigned char *)GLD_U32(t->drvtex, DT_PARAMS);
    static const unsigned long keys[4] = {
        QGPU_TP_MIN_FILTER, QGPU_TP_MAG_FILTER, QGPU_TP_WRAP_S, QGPU_TP_WRAP_T };
    unsigned long prm[4], *c;
    int rect = tex_is_rect(t), k;
    PCtx *src = surf_source(sid);

    io_connect_t pb = (!src || src->pb_sid == sid) ? pb_lookup(sid) : IO_OBJECT_NULL;
    if (pb)
        return upload_pbtex(p, t, pb, src);
    t->remote = 0;
    if (!src && pomppc_ws_process())
        return upload_remote_surftex(p, t, sid);
    if (!src || src->qctx < 0) {
        /* 3e passe : source disparue (contexte cible détruit, drawable
           détaché) alors que la texture est encore échantillonnée — l'hôte
           en tient la dernière image : on la garde plutôt que d'envoyer
           chaque dessin chez Apple (texture blanche, contexte plein écran
           passé en SW_NEWER). */
        if (t->qtex >= 0 && t->surf_copied)
            return 1;
        return no(NO_TEX_SURF, sid, src ? 1 : 0);
    }
    if (src->sw > QGPU_MAX_TEX_DIM || src->sh > QGPU_MAX_TEX_DIM)
        return no(NO_TEX_SIZE, src->sw, src->sh);
    {   /* 3e passe (Colin McRae ≥ 1024×768) : la taille que GLEngine donne à la
           texture de surface (aglSurfaceTexture, paramètre 999) diffère-t-elle
           de la surface source ? Le cœur prend la taille de la SURFACE : un
           rectangle échantillonné avec les coordonnées d'une autre taille
           sortirait décalé ou étiré. Dit une fois par texture et par taille. */
        const unsigned char *lv0 = t->drvtex + DT_LEVEL0;
        unsigned long gw = (unsigned short)S16(lv0, LV_W), gh = (unsigned short)S16(lv0, LV_H);
        static unsigned long told;
        if ((gw || gh) && (gw != src->sw || gh != src->sh) && told < 16 &&
            t->surf_note != ((gw << 16) ^ gh ^ (src->sw << 8) ^ (src->sh << 24))) {
            told++;
            t->surf_note = (gw << 16) ^ gh ^ (src->sw << 8) ^ (src->sh << 24);
            gl_note("SURFTEX taille : tex %p (%s) GLEngine %lux%lu, surface source %lux%lu "
                    "(qctx %ld), image %lu\n", t->drvtex, rect ? "rectangle" : "2D",
                    gw, gh, src->sw, src->sh, (long)src->qctx, G.n_frames);
        }
    }
    if (G.texpage && G.tex_budget && (t->qtex < 0 || !t->surf_copied)) {
        /* R5 : la copie de la surface prend sw × sh × 4 sur l'hôte */
        void *drvtex = t->drvtex;
        unsigned long epoch = tex_del_epoch;
        tex_make_room(p, t, src->sw * src->sh * 4, 0);
        if (tex_del_epoch != epoch && find_tex(drvtex) != t)
            return no(NO_TEX_ID, 1, 0);
    }
    t->host_bytes = src->sw * src->sh * 4;
    if (t->qtex < 0) {
        int r = tex_id_reserve(p, t, QGPU_LEN_TEX_CREATE3, &c);   /* finding 4 */
        if (!r)
            return no(NO_TEX_ID, 0, 0);
        if (r == 2)
            goto created;
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_CREATE3, QGPU_LEN_TEX_CREATE3);
        c[1] = t->qtex;
        c[2] = rect ? QGPU_TT_RECTANGLE : QGPU_TT_2D;
        t->prm_valid = 0;
        t->surf_copied = 0;
        VD_BUMP();
        {
            static int told;
            if (told < 8) {
                told++;
                gl_note("SURFTEX tex %p (%s) sid %lx -> source %p qctx %ld surf %ld %lux%lu, qtex %ld\n",
                        t->drvtex, rect ? "rectangle" : "2D", sid, src->ctx, (long)src->qctx,
                        (long)src->surf, src->sw, src->sh, (long)t->qtex);
            }
        }
    }
created:
    /* son contenu n'existe que sur l'hôte : jamais évincée (P15) */
    t->host_only = 1;
    t->dirty = 0;
    t->last_use = ++G.tex_clock;
    prm[0] = gp ? U16(gp, TP_MIN) : 0x2601;
    prm[1] = gp ? U16(gp, TP_MAG) : 0x2601;
    prm[2] = gp ? U16(gp, TP_WRAP_S) : 0x812F;
    prm[3] = gp ? U16(gp, TP_WRAP_T) : 0x812F;
    /* un seul niveau : pas de filtre à mipmaps ; rectangle : répétitions bornées */
    if (prm[0] != 0x2600 && prm[0] != 0x2601)
        prm[0] = (prm[0] == 0x2700 || prm[0] == 0x2702) ? 0x2600 : 0x2601;
    for (k = 2; k < 4 && rect; k++)
        if (prm[k] == 0x2901 || prm[k] == 0x8370)
            prm[k] = 0x812F;
    for (k = 0; k < 4; k++) {
        if (t->prm_valid && t->prm[k] == prm[k])
            continue;
        c = reserve(p, QGPU_LEN_TEX_PARAM);
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_PARAM, QGPU_LEN_TEX_PARAM);
        c[1] = t->qtex; c[2] = keys[k]; c[3] = prm[k];
        t->prm[k] = prm[k];
    }
    for (k = 4; k < 14; k++)
        t->prm[k] = ~0UL;               /* jamais envoyés : à renvoyer si la
                                           texture redevient ordinaire */
    t->prm_valid = 1;
    /* 3e passe : une texture repointée vers une AUTRE source (nouvel
       aglSurfaceTexture) dont le compteur d'échanges vaut celui de l'ancienne
       gardait l'image de l'ancienne */
    if (!t->surf_copied || t->surf_gen != src->swap_gen || t->surf_src != src)
        surftex_copy(p, t, src);
    return 1;
}

/* Échange de p : son tampon avant change, les textures qui le visent aussi. */
static void surftex_swapped(PCtx *p)
{
    unsigned char *gd = (unsigned char *)GLD_U32(p->ctx, 4);
    unsigned long sid = p->qe_sid ? p->qe_sid : gd ? GLD_U32(gd, GD_TSID) : 0;
    PTex *t;
    p->swap_gen++;
    if (!G.surftex || !sid)
        return;
    /* SWAPLITE : aucune texture de surface n'a jamais existé (any_surftex est
       posé là où t->surf l'est) — la boucle sur toutes les textures ne
       trouverait rien. =2 la fait quand même et compte ce qu'elle trouve. */
    if (SW.lite && !SW.any_surftex) {
        SW.n_surf_skip++;
        if (SW.lite == 1)
            return;
    }
    for (t = G.textures; t; t = t->next)
        if (t->surf && t->surf_sid == sid && t->qtex >= 0) {
            if (SW.lite == 2 && !SW.any_surftex)
                SW.n_fast_diff++;
            surftex_copy(p, t, p);
        }
}


/* Vidage autonome (POMPPC_GL_DUMP_TRIGGER) : les textures dont l'image
 * n'existe que sur l'hôte sont relues (TEX_READBACK, synchrone) et renvoyées
 * en TEX_IMAGE3 dans le flux — donc dans le vidage : le rejeu natif les a,
 * et l'image qu'il produit est celle de la VM (carrosserie de Colin McRae,
 * reflet rendu vers texture pendant le chargement). Outil seulement : jamais
 * sans déclencheur. Verrou tenu. */
/* 28/10 : lignes de `ligne` octets qui tiennent dans l'arène de transfert
 * (la moitié moins le flux et les sommets), `entete` octets réservés en tête ;
 * au plus h. Une cible de 1920×1080 (7,9 Mio) n'y tient pas d'un bloc : sans
 * bandes, sa relecture était sautée sans un mot et le rejeu de Colin McRae
 * perdait le reflet de la carrosserie. */
static unsigned long dump_band_rows(unsigned long ligne, unsigned long h, unsigned long entete)
{
    unsigned long room, r;
    if (!ligne || G.half < ARENA_OFF + 64 + entete)
        return 0;
    room = G.half - ARENA_OFF - 64 - entete;
    r = room / ligne;
    return r < h ? r : h;
}

/* Le niveau 0 relu (w×h mots ARGB) renvoyé dans le flux : d'un bloc s'il
 * tient dans l'arène (comme avant le 28/10), sinon défini sans données puis
 * rempli par bandes de TEX_SUBIMAGE. Verrou tenu. */
static int dump_upload_level(PCtx *p, PTex *t, unsigned long tgt, unsigned long w,
                             unsigned long h, unsigned long base, const unsigned char *img)
{
    unsigned long rows = dump_band_rows(w * 4, h, 0), y, nb, off, *c;
    if (!rows)
        return 0;
    if (rows >= h) {
        if (!arena_alloc(w * h * 4, &off))
            return 0;
        memcpy(G.q.win + off, img, w * h * 4);
    }
    c = reserve(p, QGPU_LEN_TEX_IMAGE3);
    c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE3, QGPU_LEN_TEX_IMAGE3);
    c[1] = t->qtex; c[2] = tgt; c[3] = 0;
    c[4] = w; c[5] = h; c[6] = 1; c[7] = base; c[8] = 0x80E1; c[9] = 0x8367;
    c[10] = rows >= h ? G.q.base + off : QGPU_TEX_NO_DATA; c[11] = w * 4; c[12] = 0;
    if (rows >= h)
        return 1;
    for (y = 0; y < h; y += nb) {
        nb = h - y < rows ? h - y : rows;
        if (!arena_alloc(w * nb * 4, &off))
            return 0;
        memcpy(G.q.win + off, img + y * w * 4, w * nb * 4);
        c = reserve(p, QGPU_LEN_TEX_SUBIMAGE);
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_SUBIMAGE, QGPU_LEN_TEX_SUBIMAGE);
        c[1] = t->qtex; c[2] = tgt; c[3] = 0;
        c[4] = 0; c[5] = y; c[6] = 0;
        c[7] = w; c[8] = nb; c[9] = 1;
        c[10] = 0x80E1; c[11] = 0x8367;
        c[12] = G.q.base + off; c[13] = w * 4; c[14] = 0;
    }
    return 1;
}

/* Le SID du kext reste la référence après détachement ou réutilisation du
 * contexte source. La copie transitoire ne survit pas à cet appel. */
static int upload_pbtex(PCtx *p, PTex *t, io_connect_t port, PCtx *src)
{
    IOAccelSurfaceInformation info;
    unsigned char *pixels = NULL, *gp = (unsigned char *)GLD_U32(t->drvtex, DT_PARAMS);
    unsigned long *c, y, w, h, prm[4];
    static const unsigned long keys[4] = {
        QGPU_TP_MIN_FILTER, QGPU_TP_MAG_FILTER, QGPU_TP_WRAP_S, QGPU_TP_WRAP_T };
    int k, ok = 0, locked = 0, rect = tex_is_rect(t);
    if (src && src->pb_owner)
        sync_to_sw_locked(src, 0);
    memset(&info, 0, sizeof(info));
    if (PB.read(port, &info, sizeof(info)) != KERN_SUCCESS)
        goto done;
    locked = 1;
    w = info.width; h = info.height;
    if (!info.address[0] || info.pixelFormat != 4 || !w || !h ||
        w > QGPU_MAX_TEX_DIM || h > QGPU_MAX_TEX_DIM || info.rowBytes < w * 4)
        goto done;
    pixels = malloc(w * h * 4);
    if (!pixels)
        goto done;
    /* [A] Tiger 10.4.11, bench/coreimage-proginfo-0512/validation-service :
     * pbuffertest valide les quatre quadrants après A→B→A et détachement.
     * Drawable53 top-down, texture pbuffer bottom-up : retournement comme
     * COPY_TEX (SURF_TEX CGS garde au contraire le haut). */
    for (y = 0; y < h; y++)
        memcpy(pixels + y * w * 4, (const unsigned char *)info.address[0] +
               (h - 1 - y) * info.rowBytes, w * 4);
    if (G.texpage && G.tex_budget) {
        void *drvtex = t->drvtex;
        unsigned long epoch = tex_del_epoch;
        tex_make_room(p, t, w * h * 4, 0);
        if (tex_del_epoch != epoch && find_tex(drvtex) != t)
            goto done;
    }
    if (t->qtex < 0) {
        int r = tex_id_reserve(p, t, QGPU_LEN_TEX_CREATE3, &c);
        if (!r)
            goto done;
        if (r != 2) {
            c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_CREATE3, QGPU_LEN_TEX_CREATE3);
            c[1] = t->qtex; c[2] = rect ? QGPU_TT_RECTANGLE : QGPU_TT_2D;
            t->prm_valid = 0;
            VD_BUMP();
        }
    }
    if (!dump_upload_level(p, t, rect ? QGPU_TT_RECTANGLE : QGPU_TT_2D,
                            w, h, 0x1908, pixels))
        goto done;
    prm[0] = gp ? U16(gp, TP_MIN) : 0x2601;
    prm[1] = gp ? U16(gp, TP_MAG) : 0x2601;
    prm[2] = gp ? U16(gp, TP_WRAP_S) : 0x812F;
    prm[3] = gp ? U16(gp, TP_WRAP_T) : 0x812F;
    if (prm[0] != 0x2600 && prm[0] != 0x2601)
        prm[0] = (prm[0] == 0x2700 || prm[0] == 0x2702) ? 0x2600 : 0x2601;
    for (k = 0; k < 4; k++) {
        if (k >= 2 && rect && (prm[k] == 0x2901 || prm[k] == 0x8370))
            prm[k] = 0x812F;
        c = reserve(p, QGPU_LEN_TEX_PARAM);
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_PARAM, QGPU_LEN_TEX_PARAM);
        c[1] = t->qtex; c[2] = keys[k]; c[3] = prm[k];
        t->prm[k] = prm[k];
    }
    for (k = 4; k < 14; k++) t->prm[k] = ~0UL;
    /* Le pbuffer change l'origine des pixels, pas les paramètres de l'objet
     * texture : CLAMP_TO_BORDER doit recevoir la couleur demandée, comme
     * upload_texture_levels. Laisser le zéro du backend écrête les filtres
     * qui encodent un biais dans leurs images intermédiaires. */
    t->prm[9] = gp ? tex_border(gp) : 0;
    c = reserve(p, QGPU_LEN_TEX_PARAM);
    c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_PARAM, QGPU_LEN_TEX_PARAM);
    c[1] = t->qtex; c[2] = QGPU_TP_BORDER_COLOR; c[3] = t->prm[9];
    t->prm_valid = 1; t->dirty = 0; t->remote = 0; t->host_only = 1;
    t->surf_copied = 1; t->surf_src = NULL;
    t->host_bytes = w * h * 4; t->last_use = ++G.tex_clock;
    t->up_seq = G.sub_seq;
    ok = 1;
done:
    free(pixels);
    if (locked) PB.read_end(port);
    PB.destroy(port);
    return ok;
}

/* Relit le niveau 0 de t (TEX_READBACK, synchrone) dans un tampon malloc
 * de w×h mots ARGB ; 0 si refusé. Par bandes de lignes si le device le sait
 * (QGPU_CAP_TEX_READBACK_ROWS), sinon d'un bloc borné par l'arène. */
static unsigned char *dump_read_level(PCtx *p, PTex *t, unsigned long tgt, unsigned long *pw,
                                      unsigned long *ph, unsigned long *pbase)
{
    unsigned long off, *c, w, h, d, base, max, rows, y, nb;
    unsigned char *img;

    if (!(G.q.caps & QGPU_CAP_TEX_READBACK_ROWS)) {
        max = 16 + (unsigned long)QGPU_MAX_TEX_DIM * 1024UL * 4UL;     /* 2048 × 1024 au plus */
        if (!arena_fits(max))
            max = G.half - ARENA_OFF - 64;
        flush();
        if (!arena_alloc(max, &off))
            return 0;
        memset(G.q.win + off, 0, 16);
        c = reserve(p, QGPU_LEN_TEX_READBACK);
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_READBACK, QGPU_LEN_TEX_READBACK);
        c[1] = t->qtex; c[2] = tgt; c[3] = 0; c[4] = G.q.base + off; c[5] = max;
        flush();
        drain_all();
        w = GLD_U32(G.q.win + off, 0);
        h = GLD_U32(G.q.win + off, 4);
        d = GLD_U32(G.q.win + off, 8);
        base = GLD_U32(G.q.win + off, 12);
        if (!w || !h || d != 1 || 16 + w * h * 4 > max)
            return 0;
        img = malloc(w * h * 4);
        if (!img)
            return 0;
        memcpy(img, G.q.win + off + 16, w * h * 4);
        *pw = w; *ph = h; *pbase = base;
        return img;
    }
    /* en-tête seul (lignes = 0) : la taille du niveau ; 0xFF… = refusé (un
       niveau non défini rend, lui, un en-tête nul) */
    flush();
    if (!arena_alloc(16, &off))
        return 0;
    memset(G.q.win + off, 0xFF, 16);
    c = reserve(p, QGPU_LEN_TEX_READBACK_ROWS);
    c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_READBACK, QGPU_LEN_TEX_READBACK_ROWS);
    c[1] = t->qtex; c[2] = tgt; c[3] = 0; c[4] = G.q.base + off; c[5] = 16;
    c[6] = 0; c[7] = 0;
    flush();
    drain_all();
    w = GLD_U32(G.q.win + off, 0);
    h = GLD_U32(G.q.win + off, 4);
    d = GLD_U32(G.q.win + off, 8);
    base = GLD_U32(G.q.win + off, 12);
    *pw = w;                            /* 0 : niveau non défini sur l'hôte, rien à relire */
    rows = w == 0xFFFFFFFFUL ? 0 : dump_band_rows(w * 4, h, 16);
    if (!w || !h || d != 1 || !rows)
        return 0;
    img = malloc(w * h * 4);
    if (!img)
        return 0;
    for (y = 0; y < h; y += nb) {
        nb = h - y < rows ? h - y : rows;
        flush();
        if (!arena_alloc(16 + w * nb * 4, &off))
            break;
        memset(G.q.win + off, 0, 16);
        c = reserve(p, QGPU_LEN_TEX_READBACK_ROWS);
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_READBACK, QGPU_LEN_TEX_READBACK_ROWS);
        c[1] = t->qtex; c[2] = tgt; c[3] = 0; c[4] = G.q.base + off; c[5] = 16 + w * nb * 4;
        c[6] = y; c[7] = nb;
        flush();
        drain_all();
        if (GLD_U32(G.q.win + off, 0) != w || GLD_U32(G.q.win + off, 4) != h)
            break;                      /* refusé : en-tête resté nul */
        memcpy(img + y * w * 4, G.q.win + off + 16, w * nb * 4);
    }
    if (y < h) {
        free(img);
        return 0;
    }
    *pw = w; *ph = h; *pbase = base;
    return img;
}

static void dump_readback_textures(PCtx *p)
{
    PTex *t;
    int n = 0, nt = 0, nv = 0;
    G.dump_rb_pending = 0;
    for (t = G.textures; t; t = t->next) {
        unsigned long w, h, base, tgt;
        unsigned char *img;
        if (!t->dump_rb)
            continue;
        t->dump_rb = 0;
        if (t->qtex < 0 || tex_is_cube(t) || tex_is_3d(t))
            continue;
        nt++;
        tgt = tex_is_rect(t) ? QGPU_TT_RECTANGLE : QGPU_TT_2D;
        w = 1;
        img = dump_read_level(p, t, tgt, &w, &h, &base);
        if (!img) {
            if (!w)
                nv++;                   /* sans image sur l'hôte : pas un échec */
            continue;
        }
        if (dump_upload_level(p, t, tgt, w, h, base, img))
            n++;
        free(img);
    }
    /* La COULEUR des surfaces aussi : une cible de rendu d'IndirectX n'efface
       que sa profondeur à chaque image (CLEAR 2), ce qui n'est pas redessiné
       garde l'image d'avant — le rejeu, parti d'une surface noire, ne l'a pas
       (reflet de la carrosserie, lu dans la cible 800×600). Relue ici
       (SURF_READBACK) et réécrite (SURF_UPLOAD) dans le vidage : sans effet
       sur la VM, l'état exact pour le rejeu. 28/10 : par bandes de lignes
       (une cible de 1920×1080 ne tient pas dans l'arène). */
    {
        PCtx *q;
        int ns = 0, nq = 0;
        for (q = G.list; q; q = q->next) {
            unsigned long off, off2, *c, w = q->sw, h = q->sh, rows, y, nb, sz;
            unsigned char *copy;
            if (q->qctx < 0 || q->surf < 0 || q->color == SW_NEWER || !w || !h)
                continue;
            nq++;
            rows = dump_band_rows(w * 4, h, 0);
            if (!rows || !(copy = malloc(w * rows * 4)))
                continue;
            for (y = 0; y < h; y += nb) {
                nb = h - y < rows ? h - y : rows;
                sz = w * nb * 4;
                flush();
                if (!arena_alloc(sz, &off))
                    break;
                c = reserve(q, QGPU_LEN_SURF_XFER);
                c[0] = QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER);
                c[1] = q->surf; c[2] = G.q.base + off; c[3] = w * 4;
                c[4] = 0; c[5] = y; c[6] = w; c[7] = nb;
                flush();
                drain_all();
                memcpy(copy, G.q.win + off, sz);
                if (!arena_alloc(sz, &off2))
                    break;
                memcpy(G.q.win + off2, copy, sz);
                c = reserve(q, QGPU_LEN_SURF_XFER);
                c[0] = QGPU_CMD_HDR(QGPU_OP_SURF_UPLOAD, QGPU_LEN_SURF_XFER);
                c[1] = q->surf; c[2] = G.q.base + off2; c[3] = w * 4;
                c[4] = 0; c[5] = y; c[6] = w; c[7] = nb;
            }
            free(copy);
            if (y >= h)
                ns++;
        }
        flush();
        gl_note("vidage : %d/%d texture(s) hôte (%d sans image) et %d/%d surface(s) relue(s) "
                "et renvoyée(s), image %lu%s\n", n, nt - nv, nv, ns, nq, G.n_frames,
                (G.q.caps & QGPU_CAP_TEX_READBACK_ROWS) ? " (par bandes)" : "");
    }
}

/* Le drawable de p est-il une fenêtre absente de l'écran (jamais montrée,
 * comme les cibles de rendu d'IndirectX) ? Réévalué toutes les
 * DIRECT_RECHECK images, ou quand la fenêtre change. Verrou tenu. */
static int drawable_hidden_full(PCtx *p, long cid, long wid);
static int drawable_hidden(PCtx *p)
{
    unsigned char *gd;
    long cid, wid;
    if (!G.hidden || p->fullscreen_buf)
        return 0;
    gd = (unsigned char *)GLD_U32(p->ctx, 4);
    if (!gd)
        return 0;
    cid = GLD_U32(gd, GD_CID);
    wid = GLD_U32(gd, GD_WID);
    if (!wid)
        return 0;
    if (p->hid_checked_at && (unsigned long)wid == p->hid_wid &&
        G.n_frames - p->hid_checked_at < DIRECT_RECHECK)
        return p->hid;
    direct_init_once();
    {   /* 22/10, WINSEED (voir winseed_ok) : la présence de notre fenêtre dans
           la liste ne change pas sans que sa région visible ou la géométrie
           des fenêtres ne bougent */
        unsigned long g = 0, v = 0;
        int vok = 0, prev = p->hid, hcmp = 0;
        if (SW.wseed && D.geo_seed && D.vis_seed) {
            g = D.geo_seed();
            vok = D.vis_seed(cid, wid, &v) == 0;
            if (p->hs_valid && p->hid_checked_at && (unsigned long)wid == p->hid_wid &&
                g == p->hs_geo && (p->hs_vok ? vok && v == p->hs_vis : !vok)) {
                if (SW.wseed == 1) {
                    SW.n_hs_skip++;
                    p->hid_checked_at = G.n_frames ? G.n_frames : 1;
                    return p->hid;
                }
                hcmp = 1;
            }
        }
        if (SW.wseed) {
            int r = drawable_hidden_full(p, cid, wid);
            p->hs_valid = r >= 0;
            p->hs_geo = g;
            p->hs_vis = v;
            p->hs_vok = vok;
            if (hcmp) {
                SW.n_hs_chk++;
                if (p->hid != prev)
                    SW.n_hs_diff++;
            }
            return p->hid;
        }
    }
    drawable_hidden_full(p, cid, wid);
    return p->hid;
}

/* Corps de drawable_hidden jusqu'au 22/10 (la liste, puis le relevé). Rend
   -1 si la liste n'a pas pu être lue (verdict « visible » par défaut). */
static int drawable_hidden_full(PCtx *p, long cid, long wid)
{
    long list[96], n = 0, i;
    int got = 0;
    p->hid = 0;
    if (D.onscreen_list && D.onscreen_list(cid, 0, 96, list, &n) == 0 && n > 0 && n <= 96) {
        for (i = 0; i < n && list[i] != wid; i++)
            ;
        p->hid = i == n;
        got = 1;
    }
    if (p->hid != 0 && !p->hid_checked_at)
        gl_note("drawable caché : %p fenêtre %lx %lux%lu (%ld fenêtres à l'écran)\n",
                p->ctx, (unsigned long)wid, GLD_U32(p->ctx, CTX_WIDTH),
                GLD_U32(p->ctx, CTX_HEIGHT), n);
    p->hid_wid = (unsigned long)wid;
    p->hid_checked_at = G.n_frames ? G.n_frames : 1;
    return got ? p->hid : -1;
}

/* P5 — LE JOURNAL D'APPOINT, DERRIÈRE UNE VARIABLE D'ENVIRONNEMENT.
 *
 * gl_note écrivait /tmp/pomppc-gl.log SANS interrupteur, depuis le
 * WindowServer et loginwindow — donc en root, et dans un répertoire 1777 :
 * n'importe quel utilisateur y plaçait un lien symbolique et nous lui
 * écrivions le fichier de son choix. Et chaque appel refaisait
 * fopen/fclose, à chaque gldAttachDrawable.
 *
 * Maintenant : rien n'est écrit sans POMPPC_GL_NOTE=<chemin>, le fichier est
 * ouvert UNE fois (pthread_once), et il est CRÉÉ par nous — O_EXCL refuse un
 * fichier existant, O_NOFOLLOW refuse un lien symbolique. Un chemin déjà pris
 * est donc un refus, pas une écriture ailleurs.
 */
static FILE *note_fp;
static pthread_once_t note_once = PTHREAD_ONCE_INIT;

static void note_open(void)
{
    const char *path = getenv("POMPPC_GL_NOTE");
    int fd;
    if (!path || !*path)
        return;
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0)
        return;
    note_fp = fdopen(fd, "w");
    if (!note_fp) {
        close(fd);
        return;
    }
    setvbuf(note_fp, 0, _IOLBF, 0);
}

/* 24/09/2026 — crochet de plantage. DOOM 3 attrape SIGBUS/SIGSEGV lui-même,
 * appelle Quit() → notre gldDeleteTexture → verrou déjà tenu par le fil
 * fautif : le processus se fige, sans rapport CrashReporter. Ce crochet
 * écrit d'abord dans le journal (POMPPC_GL_NOTE) le signal, l'adresse
 * fautive, le PC, LR, la base du plugin et une pile brute (chaîne r1 / LR
 * sauvegardé à +8), puis remet le gestionnaire précédent : le jeu reprend
 * la main comme avant. Fonctions sûres en signal seulement (write). */
static struct sigaction crash_prev[2];
static void crash_hex(char *d, unsigned long v)
{
    static const char h[] = "0123456789abcdef";
    int i;
    for (i = 7; i >= 0; i--) { d[i] = h[v & 15]; v >>= 4; }
    d[8] = 0;
}
/* P4 (relecture du 24/09) : base du plugin et chemin du .crash calculés à
   l'installation (ni dyld ni getenv dans le gestionnaire) ; in_crash coupe
   la récursion (SA_NODEFER : une faute DANS le gestionnaire le relance). */
static volatile int in_crash;
static unsigned long crash_base;
static char crash_path[480];
static void crash_handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    char line[480], hx[9];
    unsigned long pc = 0, lr = 0, sp = 0, dar = 0, base = crash_base, i, nsp;
    int fd;
    /* P3 (relecture du 24/09) : ne revenir dans une garde que sur le fil qui
       l'a armée ; la faute d'un autre fil suit l'enregistrement normal. */
    if (post_jmp_on && pthread_equal(pthread_self(), post_thr)) {
        post_jmp_on = 0;
        post_fault_addr = (unsigned long)(si ? si->si_addr : 0);
        post_fault_n++;
        siglongjmp(*post_jb, 1);
    }
    if (sig_jmp_on && pthread_equal(pthread_self(), sig_thr)) {
        sig_jmp_on = 0;
        sig_fault_n++;
        siglongjmp(sig_jmp, 1);
    }
    if (proc_jmp_on && pthread_equal(pthread_self(), proc_thr)) {
        proc_jmp_on = 0;
        proc_fault_n++;
        siglongjmp(*proc_jb, 1);
    }
    if (pack_jmp_on && pthread_equal(pthread_self(), pack_thr)) {
        pack_jmp_on = 0;
        pack_fault_addr = (unsigned long)(si ? si->si_addr : 0);
        pack_fault_n++;
        siglongjmp(*pack_jb, 1);
    }
    /* P4 : réentrance — rendre la main au gestionnaire précédent D'ABORD ;
       la faute se reproduit au retour et c'est lui qui la prend. */
    if (in_crash) {
        sigaction(sig, &crash_prev[sig == SIGBUS ? 0 : 1], 0);
        return;
    }
    in_crash = 1;
    sigaction(sig, &crash_prev[sig == SIGBUS ? 0 : 1], 0);   /* le jeu reprendra */
    if (uc && uc->uc_mcontext) {
        pc  = uc->uc_mcontext->ss.srr0;
        lr  = uc->uc_mcontext->ss.lr;
        sp  = uc->uc_mcontext->ss.r1;
        dar = uc->uc_mcontext->es.dar;
    }
    /* Fichier À PART (<note>.crash) : gl_note tient le journal par un FILE*
       en écriture simple, et son tampon, vidé à la sortie du jeu, ÉCRASAIT
       le début de l'enregistrement écrit ici (Prey, 24/09 : « CRASH signal »
       et la pile disparus sous les lignes « attach » de l'arrêt). */
    fd = -1;
    if (crash_path[0])
        fd = open(crash_path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        strcpy(line, "CRASH signal ");
        line[13] = '0' + (sig % 10); line[14] = ' '; line[15] = 0;
        strcat(line, "pc "); crash_hex(hx, pc); strcat(line, hx);
        strcat(line, " lr "); crash_hex(hx, lr); strcat(line, hx);
        strcat(line, " dar "); crash_hex(hx, dar); strcat(line, hx);
        strcat(line, " addr "); crash_hex(hx, (unsigned long)(si ? si->si_addr : 0)); strcat(line, hx);
        strcat(line, " base "); crash_hex(hx, base); strcat(line, hx);
        strcat(line, " off "); crash_hex(hx, pc - base); strcat(line, hx);
        strcat(line, "\n");
        write(fd, line, strlen(line));
        /* pile brute : 16 retours. P4 : r1 aligné à 16 et strictement
           croissant, sinon arrêt (une pile corrompue ne fait plus fauter). */
        strcpy(line, "CRASH pile :");
        for (i = 0; i < 16 && sp > 0x1000 && sp < 0xc0000000UL && (sp & 15) == 0; i++) {
            unsigned long ret = *(unsigned long *)(sp + 8);
            strcat(line, " "); crash_hex(hx, ret); strcat(line, hx);
            if (ret >= base && base && ret < base + 0x100000) {
                strcat(line, "(+"); crash_hex(hx, ret - base); strcat(line, hx); strcat(line, ")");
            }
            nsp = *(unsigned long *)sp;
            if (nsp <= sp)
                break;
            sp = nsp;
            if (strlen(line) > 440) break;
        }
        strcat(line, "\n");
        write(fd, line, strlen(line));
        /* dernier empaquetage de tableaux : où en était-on ? */
        strcpy(line, "CRASH pack i "); crash_hex(hx, dbg_vtx_i); strcat(line, hx);
        strcat(line, " n "); crash_hex(hx, dbg_vtx_n); strcat(line, hx);
        strcat(line, " vmin "); crash_hex(hx, dbg_vmin); strcat(line, hx);
        strcat(line, " words "); crash_hex(hx, dbg_words); strcat(line, hx);
        strcat(line, " fmt "); crash_hex(hx, dbg_fmt); strcat(line, hx);
        strcat(line, " vao "); crash_hex(hx, (unsigned long)dbg_vao); strcat(line, hx);
        strcat(line, "\n"); write(fd, line, strlen(line));
        if (dbg_plan) {
            const unsigned long *pl = (const unsigned long *)dbg_plan;   /* VaAttr[] brut */
            unsigned long na = pl[(sizeof(VaAttr) / 4) * (QGPU_VF_GEN_MAX + QGPU_MAX_UNITS + 5)];
            for (i = 0; i < na && i < 32; i++) {
                const unsigned long *at = pl + i * (sizeof(VaAttr) / 4);
                strcpy(line, "CRASH attr src "); crash_hex(hx, at[0]); strcat(line, hx);
                strcat(line, " stride "); crash_hex(hx, at[1]); strcat(line, hx);
                strcat(line, " bpc "); crash_hex(hx, at[2]); strcat(line, hx);
                strcat(line, " src_n "); crash_hex(hx, at[3]); strcat(line, hx);
                strcat(line, " dst_n "); crash_hex(hx, at[4]); strcat(line, hx);
                strcat(line, " type "); crash_hex(hx, at[6]); strcat(line, hx);
                strcat(line, "\n"); write(fd, line, strlen(line));
            }
        }
        close(fd);
    }
    in_crash = 0;           /* gestionnaire précédent déjà remis pour `sig` */
}
static void crash_hook_install(void)
{
    struct sigaction sa;
    const char *path = getenv("POMPPC_GL_NOTE");
    unsigned long i, n;
    /* P4 (relecture du 24/09) : tout ce qui touche dyld ou l'environnement se
       fait ici, pas dans le gestionnaire. */
    n = _dyld_image_count();
    for (i = 0; i < n; i++) {
        const char *nm = _dyld_get_image_name(i);
        if (nm && strstr(nm, "GLDriver-POMPPC")) {
            crash_base = (unsigned long)_dyld_get_image_header(i);
            break;
        }
    }
    if (crash_retired)
        return;
    crash_path[0] = 0;
    if (path && strlen(path) < sizeof(crash_path) - 8) {
        strcpy(crash_path, path);
        strcat(crash_path, ".crash");
    }
    /* P1 (relecture du 24/09) : les gardes de faute valent même sans journal ;
       seul l'enregistrement dépend de POMPPC_GL_NOTE. */
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGBUS, &sa, &crash_prev[0]);
    sigaction(SIGSEGV, &sa, &crash_prev[1]);
}

/* Prey (24/09, 16h34) : le jeu pose SES gestionnaires APRÈS l'ouverture du
   device et remplace les nôtres ; une faute sous garde allait alors chez lui
   (Quit → double faute → rapport CrashReporter). Relu à chaque image : si un
   autre gestionnaire est en place, il devient le « précédent » et le nôtre
   revient devant. Deux appels système par image, négligeable. */
/* Reste du 29/09 — DÉCHARGEMENT. gldTerminateLibrary précède NSUnLinkModule :
   crash_handler vit dans NOTRE image, qui va être démappée. Laissé en place,
   la faute suivante du processus (même sans rapport avec OpenGL) sauterait
   dans une page absente — double faute, mort sans rapport. On remet donc le
   gestionnaire précédent là où le nôtre est encore devant ; si quelqu'un
   s'est posé devant nous depuis, on ne touche à rien (le démonter casserait
   sa chaîne), et crash_retired interdit tout réarmement ultérieur. */
static void crash_hook_remove(void)
{
    struct sigaction cur;
    int k;
    if (crash_retired)
        return;
    crash_retired = 1;
    for (k = 0; k < 2; k++) {
        int sig = k == 0 ? SIGBUS : SIGSEGV;
        if (sigaction(sig, 0, &cur) == 0 && cur.sa_sigaction == crash_handler)
            sigaction(sig, &crash_prev[k], 0);
    }
}

/* Filet si le module est démonté sans gldTerminateLibrary (terminaisons de
   module appelées par dyld au NSUnLinkModule, ou à la sortie). Idempotent. */
static void pomppc_accel_unload(void) __attribute__((destructor));
static void pomppc_accel_unload(void)
{
    crash_hook_remove();
    if (PB.service) {
        IOObjectRelease(PB.service);
        PB.service = IO_OBJECT_NULL;
    }
}

static void crash_hook_check(void)
{
    struct sigaction cur, sa;
    int k;
    if (crash_retired)
        return;
    for (k = 0; k < 2; k++) {
        int sig = k == 0 ? SIGBUS : SIGSEGV;
        if (sigaction(sig, 0, &cur) != 0 || cur.sa_sigaction == crash_handler)
            continue;
        crash_prev[k] = cur;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = crash_handler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigaction(sig, &sa, 0);
    }
}

static void gl_note(const char *fmt, ...)
{
    va_list ap;
    pthread_once(&note_once, note_open);
    if (!note_fp)
        return;
    va_start(ap, fmt);
    vfprintf(note_fp, fmt, ap);
    va_end(ap);
    /* Les notes sont rares et précieuses : un jeu tué (kill, bus error) sans
       vidage perdait tout ce qui suivait le dernier bloc (23/09/2026). */
    fflush(note_fp);
}

static void direct_noop(void)
{
}

/* P7 : cible de secours d'un trampoline dont le contexte a disparu. Rend 0,
 * la seule valeur sûre pour les procédures qui rendent quelque chose. */
static long proc_dead(void)
{
    return 0;
}

static const char *direct_why(void)
{
    return D.why;
}

/* F5 — direct_init posait D.init = 1 AVANT ses dix-huit dlsym, hors verrou :
 * un autre fil voyait D « initialisé » et appelait D.main_display() encore
 * nul. Elle ne tourne plus qu'une fois (pthread_once, qui garantit aussi que
 * tout est visible au retour), et D.init n'est posé qu'EN DERNIER. */
static pthread_once_t direct_once = PTHREAD_ONCE_INIT;
static void direct_init(void);
static void direct_invalidate(void);    /* verrou tenu */

static void direct_init_once(void)
{
    pthread_once(&direct_once, direct_init);
}

/* ─── 28/10, Quartz Extreme : le plugin dans le WindowServer ───────────────
 * Le compositeur du WindowServer attache la surface de l'écran (type 80) à son
 * contexte. Les fonctions CoreGraphics « client » (CGMainDisplayID,
 * CGDisplayBaseAddress…, et glsAssignDrawable d'Apple → CGSGetSurfaceBounds)
 * y ouvrent une connexion au serveur, c'est-à-dire à lui-même, qui attend
 * déjà : interblocage (relevé par `sample`, docs/quartz-extreme.md). Ici,
 * l'écran est lu dans le client 2D du nub (le même que le plugin GA :
 * géométrie et VRAM mappée), et la surface est attachée comme un plein
 * écran (tampon arrière logiciel, présentation par l'hôte). */
#define WS_GA_CLIENT_TYPE 0x504F4741UL  /* POMPPC_GA_CLIENT_TYPE, kext/POMPPCGPU/POMPPCGPU.h */
static struct {
    int            known, is_ws, open;
    io_connect_t   conn;
    unsigned char *vram;
    unsigned long  w, h, rb, bpp, size;
} WS;

int pomppc_ws_process(void)
{
    if (!WS.known) {
        char **av = *_NSGetArgv();
        const char *nm = (av && av[0]) ? av[0] : "", *sl = strrchr(nm, '/');
        WS.is_ws = !strcmp(sl ? sl + 1 : nm, "WindowServer");
        WS.known = 1;
    }
    return WS.is_ws;
}

/* 29/10 (Quartz Extreme) : le WindowServer n'a pas d'environnement à nous.
   Dans ce processus seulement, /var/tmp/pomppc-env (lignes NOM=valeur) pose
   les variables POMPPC_* au chargement du plugin : vidage (POMPPC_GL_DUMP,
   _FRAMES, _TRIGGER), bilan, etc. */
static void __attribute__((constructor)) ws_env(void)
{
    char l[512], *eq;
    FILE *f;
    if (!pomppc_ws_process() || !(f = fopen("/var/tmp/pomppc-env", "r")))
        return;
    while (fgets(l, sizeof(l), f)) {
        l[strcspn(l, "\r\n")] = 0;
        if (strncmp(l, "POMPPC_", 7) || !(eq = strchr(l, '=')))
            continue;
        *eq = 0;
        setenv(l, eq + 1, 1);
    }
    fclose(f);
}

static int ws_open(void)
{
    io_service_t accel;
    vm_address_t addr = 0;
    vm_size_t size = 0;
    UInt32 w = 0, h = 0, rb = 0, bpp = 0;
    if (WS.open)
        return WS.open > 0;
    WS.open = -1;
    accel = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("POMPPCAccelerator"));
    if (!accel)
        return 0;
    if (IOServiceOpen(accel, mach_task_self(), WS_GA_CLIENT_TYPE, &WS.conn) != KERN_SUCCESS) {
        IOObjectRelease(accel);
        return 0;
    }
    IOObjectRelease(accel);
    if (IOConnectMapMemory(WS.conn, 0, mach_task_self(), &addr, &size, kIOMapAnywhere) != KERN_SUCCESS ||
        IOConnectMethodScalarIScalarO(WS.conn, 0, 0, 4, &w, &h, &rb, &bpp) != KERN_SUCCESS)
        return 0;
    WS.vram = (unsigned char *)addr;
    WS.size = size;
    WS.w = w; WS.h = h; WS.rb = rb; WS.bpp = bpp;
    WS.open = 1;
    pomppc_log("POMPPC: WindowServer, écran par le nub : %lux%lu, %lu octets/ligne, %lu bpp, "
               "VRAM %p\n", WS.w, WS.h, WS.rb, WS.bpp, WS.vram);
    return 1;
}

/* 29/10 : le mode change après le démarrage du WindowServer (la session
   remet sa profondeur : milliers de couleurs) — relu à chaque vérification de
   l'écran. Avec 32 bpp gardés, l'image partait en XRGB8888 dans un écran 16
   bits : colonnes jaunes et violettes, image doublée. */
static unsigned long ws_main_display(void)
{
    UInt32 w = 0, h = 0, rb = 0, bpp = 0;
    if (IOConnectMethodScalarIScalarO(WS.conn, 0, 0, 4, &w, &h, &rb, &bpp) == KERN_SUCCESS &&
        (unsigned long)rb * h <= WS.size &&
        (w != WS.w || h != WS.h || rb != WS.rb || bpp != WS.bpp)) {
        pomppc_log("POMPPC: WindowServer, l'écran change : %lux%lu, %lu octets/ligne, %lu bpp\n",
                   (unsigned long)w, (unsigned long)h, (unsigned long)rb, (unsigned long)bpp);
        WS.w = w; WS.h = h; WS.rb = rb; WS.bpp = bpp;
    }
    return 1;
}
static void *ws_base_address(unsigned long d) { return WS.vram; }
static unsigned long ws_bytes_per_row(unsigned long d) { return WS.rb; }
static unsigned long ws_bits_per_pixel(unsigned long d) { return WS.bpp; }
static unsigned long ws_pixels_wide(unsigned long d) { return WS.w; }
static unsigned long ws_pixels_high(unsigned long d) { return WS.h; }
static unsigned char ws_menubar_visible(void) { return 0; }
static short ws_process_psn(Psn *p) { p->hi = 0; p->lo = 1; return 0; }
static short ws_same_process(const Psn *a, const Psn *b, unsigned char *same)
{
    *same = 1;
    return 0;
}

static int ws_lookup(unsigned long sid, unsigned long *tex, unsigned long *w,
                     unsigned long *h, unsigned long *seq)
{
    UInt32 a = 0, b = 0, c = 0, d = 0;
    if (WS.open <= 0 ||
        IOConnectMethodScalarIScalarO(WS.conn, 3, 1, 4, (UInt32)sid, &a, &b, &c, &d) != KERN_SUCCESS)
        return 0;
    *tex = a; *w = b; *h = c; *seq = d;
    return 1;
}

/* ── 29/10, Quartz Extreme P2 : fenêtres GL des applications ────────────────
 * docs/quartz-extreme.md §1 ter. GLEngine passe au GLDriver les services
 * d'OpenGL.framework : glcBindSurface (lier une surface en type 2,
 * « accélérée » : le WindowServer en crée l'IOAccelSurface et la compose par
 * une texture de surface, cglsSetInteger 997) et glcDoNonSimpleFlush (prévenir
 * le WindowServer qu'elle a changé). Notre plugin les emploie comme un
 * GLDriver de carte : la fenêtre est rendue dans un tampon privé (descripteur
 * 53) et sur sa surface hôte ; à l'échange, une copie GPU vers la texture
 * d'export, que le WindowServer lie directement. */
static struct {
    long (*bind)(unsigned long cid, unsigned long wid, unsigned long sid,
                 unsigned long mode, unsigned long service);
    long (*notify)(unsigned long cid, unsigned long wid, unsigned long sid,
                  const long *rect, long h);
    const unsigned long *services;      /* liste d'OpenGL.framework (_glc_io_data + 4) */
    unsigned long display_mask;         /* écrans associés à CE plugin par GLEngine */
    unsigned long service;              /* celui que glcBindSurface a reconnu */
    io_connect_t  conn;
    int           open;                 /* 0 inconnu, 1 ouvert, -1 refusé */
} QA;

void pomppc_set_glc(unsigned long services, unsigned long display_mask, unsigned long flush,
                    unsigned long bind)
{
    QA.notify = (void *)flush;
    QA.bind = (void *)bind;
    QA.services = (const unsigned long *)services;
    /* [C] GLEngine 10.4.6, _glepValidatePlugin 0x1bbc : r5 = plugin+0x110,
       masque réuni par _glepLoadRenderers pour les framebuffers du plugin.
       Ce n'est pas un index dans services ; zéro reste zéro sans écran. */
    QA.display_mask = display_mask;
}

static int qa_open(void)
{
    io_service_t accel;
    if (QA.open)
        return QA.open > 0;
    QA.open = -1;
    accel = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("POMPPCAccelerator"));
    if (!accel)
        return 0;
    if (IOServiceOpen(accel, mach_task_self(), WS_GA_CLIENT_TYPE, &QA.conn) == KERN_SUCCESS)
        QA.open = 1;
    IOObjectRelease(accel);
    return QA.open > 0;
}

/* Publication au kext : texture d'export (compositeur), surface hôte et zone
   de commandes (présentation au Flush). tex 0xffffffff : retrait. */
static void qa_export(unsigned long sid, unsigned long tex, unsigned long w, unsigned long h,
                      unsigned long surf)
{
    UInt32 none;
    if (qa_open())
        IOConnectMethodScalarIScalarO(QA.conn, 2, 6, 0, (UInt32)sid, (UInt32)tex, (UInt32)w,
                                      (UInt32)h, (UInt32)surf, (UInt32)G.qe_cmdoff, &none);
}

typedef struct { float x, y, w, h; } QaRect;
static long attach_buffer(void *ctx, unsigned long w, unsigned long h);

/* gldAttachDrawable d'une fenêtre (type 80) dans une application sous QE :
   -1 si ce n'est pas pour nous (Apple attache comme avant). */
long pomppc_qe_attach(void *ctx, const unsigned long *desc)
{
    long (*bounds)(unsigned long, unsigned long, unsigned long, QaRect *);
    unsigned long cid, wid, sid, w, h;
    QaRect r;
    long result;
    PCtx *p;
    if (pomppc_ws_process() || !QA.bind || !QA.notify || !desc || G.state <= 0)
        return -1;
    direct_init_once();
    if (!D.qe)
        return -1;
    cid = desc[0]; wid = desc[1]; sid = desc[2];
    bounds = dlsym(RTLD_DEFAULT, "CGSGetSurfaceBounds");
    if (!cid || !wid || !sid || !bounds || bounds(cid, wid, sid, &r) != 0)
        return -1;
    w = (unsigned long)r.w;
    h = (unsigned long)r.h;
    if (!w || !h || w > 4096 || h > 4096)
        return -1;
    /* glcBindSurface cherche le service parmi ceux d'OpenGL.framework (sinon
       0xe00002bc) : on essaie la liste, puis on garde celui qui marche */
    result = QA.service ? QA.bind(cid, wid, sid, 0x24, QA.service) : -1;   /* fenêtré | 8888 */
    if (result != 0 && QA.services) {
        int i;
        for (i = 0; i < 8 && QA.services[i]; i++) {
            result = QA.bind(cid, wid, sid, 0x24, QA.services[i]);
            if (result == 0) {
                QA.service = QA.services[i];
                break;
            }
        }
    }
    pomppc_log("POMPPC: QE, fenêtre %lx surface %lx %lux%lu liée en surface accélérée -> %ld\n",
               wid, sid, w, h, result);
    if (result != 0)
        return -1;
    result = attach_buffer(ctx, w, h);
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && result >= 0 && result <= 3) {
        if (p->qe_pub && p->qe_sid != sid)
            qa_export(p->qe_sid, 0xffffffffUL, 0, 0, 0);
        p->qe_cid = cid; p->qe_wid = wid; p->qe_sid = sid;
        p->qe_pub = 0;
    }
    pthread_mutex_unlock(&G.mu);
    return result;
}

/* 30/10 (PC) : le pendant QE du raccourci v20 de pomppc_drawable_attached.
   IndirectX (Colin McRae) rattache à chaque image la même fenêtre cachée à
   ses contextes de rendu vers texture. Hors QE, le GLDriver d'Apple rend 0
   et l'image reste sur l'hôte ; sous QE, chaque rattachement relisait
   l'image (pomppc_before_buffers_change, synchrone), allouait un tampon neuf
   et repassait par glsAssignDrawable : cmr-pe +30 % sur le PC, où une
   relecture attend le GPU (+3 % sur le M4). Même contexte, même fenêtre
   (cid, wid, sid) jugée cachée, tampon privé à la taille du contexte : 1,
   l'attachement est sans objet. */
int pomppc_qe_same(void *ctx, const unsigned long *desc)
{
    PCtx *p;
    int same = 0;
    if (pomppc_ws_process() || !desc || !ctx || G.state <= 0)
        return 0;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && p->qe_sid && p->fullscreen_buf && p->surf >= 0 &&
        p->qe_cid == desc[0] && p->qe_wid == desc[1] && p->qe_sid == desc[2] &&
        p->hid && p->hid_wid == p->qe_wid &&
        GLD_U32(ctx, CTX_WIDTH) == p->fullscreen_w && GLD_U32(ctx, CTX_HEIGHT) == p->fullscreen_h)
        same = 1;
    pthread_mutex_unlock(&G.mu);
    return same;
}

/* 29/10 (P3) : avis au WindowServer depuis un fil à part. Le kext présente
   alors l'INSTANTANÉ de l'échange (texture d'export, TEX_PRESENT), pas la
   surface que le jeu redessine déjà : le jeu n'attend plus l'aller-retour
   jeu → WindowServer → noyau (qui attend l'hôte). Un avis en retard est
   remplacé par le suivant : une image peut sauter, aucune ne se déchire. */
static struct {
    pthread_mutex_t m;
    pthread_cond_t  cv;
    pid_t           pid;                /* fil vivant dans CE processus (fork) */
    int             pending;
    unsigned long   cid, wid, sid, n_post, n_merged;
    long            rect[4], h;
    double          min_gap;            /* 01/11 : écart minimal demandé par l'avis en attente */
} QN = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER };

static void *qn_main(void *arg)
{
    /* Cadence : au plus un avis par 1/60 s (POMPPC_GL_QE_HZ, 0 = sans
       limite). Un écran n'en montre pas plus, et chaque avis coûte au
       WindowServer, sur le G4 émulé, un message et un Flush noyau : Zenerchi
       à 300 img/s le payait 300 fois. Les avis arrivés entre-temps fusionnent. */
    const char *e = getenv("POMPPC_GL_QE_HZ");
    double gap = 1.0 / 60.0, last = 0.0;
    (void)arg;
    if (e && *e)
        gap = atoi(e) > 0 ? 1.0 / atoi(e) : 0.0;
    for (;;) {
        unsigned long cid, wid, sid;
        long rect[4], h;
        double t, g;
        /* attendre un avis, puis l'écart (le plus long des deux) depuis le
           précédent ; c'est l'avis en attente au réveil, le plus récent,
           qui part */
        pthread_mutex_lock(&QN.m);
        while (!QN.pending)
            pthread_cond_wait(&QN.cv, &QN.m);
        g = QN.min_gap > gap ? QN.min_gap : gap;
        pthread_mutex_unlock(&QN.m);
        t = now_s();
        if (g > 0.0 && t - last < g)
            usleep((useconds_t)((g - (t - last)) * 1e6));
        last = now_s();
        pthread_mutex_lock(&QN.m);
        cid = QN.cid; wid = QN.wid; sid = QN.sid; h = QN.h;
        memcpy(rect, QN.rect, sizeof(rect));
        QN.pending = 0;
        pthread_mutex_unlock(&QN.m);
        QA.notify(cid, wid, sid, rect, h);
    }
    return 0;
}

/* 1 si l'avis est confié au fil (sinon : avis synchrone, comme avant). */
static int qn_post(unsigned long cid, unsigned long wid, unsigned long sid,
                   unsigned long w, unsigned long h, double min_gap)
{
    static int off = -1;
    if (off < 0) {
        const char *e = getenv("POMPPC_GL_QE_ASYNC");
        off = e && e[0] == '0';
    }
    if (off || !(G.q.caps & QGPU_CAP_TEX_PRESENT) || dump_first_frame != ~0UL)
        return 0;
    pthread_mutex_lock(&QN.m);
    if (QN.pid != getpid()) {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, qn_main, 0) != 0) {
            pthread_attr_destroy(&at);
            pthread_mutex_unlock(&QN.m);
            return 0;
        }
        pthread_attr_destroy(&at);
        QN.pid = getpid();
        QN.pending = 0;
    }
    QN.n_merged += QN.pending;
    QN.n_post++;
    QN.cid = cid; QN.wid = wid; QN.sid = sid; QN.h = (long)h;
    QN.min_gap = min_gap;
    QN.rect[0] = 0; QN.rect[1] = 0; QN.rect[2] = (long)w; QN.rect[3] = (long)h;
    QN.pending = 1;
    pthread_cond_signal(&QN.cv);
    pthread_mutex_unlock(&QN.m);
    return 1;
}

/* 29/10 (P3) : présentation par le noyau sans le WindowServer (méthode 5
   du kext, région visible du dernier SetShape) — un appel au lieu de jeu →
   WindowServer → noyau à chaque image (curseur sur la fenêtre : le kext le
   retire et le remet). 1 si fait ; 0 : avis comme avant (région inconnue,
   vidage de preuve, kext ancien, POMPPC_GL_QE_DIRECT=0). Appelé hors de
   G.mu. */
/* 01/11 : 2 si la surface est « non simple » (méthode 6 du kext) — sa
   région visible ne la couvre pas toute : une ombre ou une fenêtre est posée
   dessus. Le WindowServer compose lui-même ces zones depuis la texture
   d'export, mais seulement quand on l'avise (glcDoNonSimpleFlush, comme le
   GLDriver d'une carte) ; sans avis, la bande sous l'ombre du Terminal
   gardait une image ancienne de DOOM 3 (01/11, 9 h 13).
   POMPPC_GL_QE_NONSIMPLE=0 : jamais d'avis (comportement du 29/10). */
static int qa_present(unsigned long sid)
{
    static int off = -1, m6 = -1;
    kern_return_t kr;
    UInt32 ns = 0;
    if (off < 0) {
        const char *e = getenv("POMPPC_GL_QE_DIRECT");
        off = e && e[0] == '0';
        e = getenv("POMPPC_GL_QE_NONSIMPLE");
        m6 = !(e && e[0] == '0');
    }
    if (off || dump_first_frame != ~0UL || !qa_open())
        return 0;
    if (m6) {
        kr = IOConnectMethodScalarIScalarO(QA.conn, 6, 1, 1, (UInt32)sid, &ns);
        if (kr == KERN_SUCCESS)
            return ns ? 2 : 1;
        if (kr == kIOReturnBusy)
            return 0;
        m6 = 0;                         /* kext sans méthode 6 : la 5 */
    }
    kr = IOConnectMethodScalarIScalarO(QA.conn, 5, 1, 0, (UInt32)sid);
    if (kr == KERN_SUCCESS)
        return 1;
    if (kr != kIOReturnBusy)
        off = 1;                        /* kext sans méthode 5 : plus d'essai */
    return 0;
}

/* 01/11 : cadence des avis d'une surface non simple (POMPPC_GL_QE_NONSIMPLE_HZ,
   défaut 20 ; 0 = celle de POMPPC_GL_QE_HZ). La zone que le WindowServer
   compose (bande d'ombre) suit l'image à 50 ms près : à chaque échange
   (60 Hz), Marble Blast en fenêtre sous le Terminal de la matrice prenait
   +12,5 % (bench/tcg/ab/ombre-mb). Le fil des avis garde le DERNIER avis
   en attente : la dernière image d'une rafale est toujours composée. */
static double qa_nonsimple_gap(void)
{
    static double gap = -1.0;
    if (gap < 0.0) {
        const char *e = getenv("POMPPC_GL_QE_NONSIMPLE_HZ");
        int hz = e && *e ? atoi(e) : 20;
        gap = hz > 0 ? 1.0 / hz : 0.0;
    }
    return gap;
}

/* Fenêtre QE absente de la liste des fenêtres à l'écran (revue toutes les
   DIRECT_RECHECK images, comme drawable_hidden). */
static int drawable_hidden_full(PCtx *p, long cid, long wid);
static int qe_hidden(PCtx *p)
{
    if (p->hid_checked_at && p->hid_wid == p->qe_wid &&
        G.n_frames - p->hid_checked_at < DIRECT_RECHECK)
        return p->hid;
    direct_init_once();
    return drawable_hidden_full(p, (long)p->qe_cid, (long)p->qe_wid) == 1;
}

/* Échange d'une fenêtre QE (verrou tenu) : 1 si l'image est partie. */
static int present_qe(PCtx *p)
{
    unsigned long *c;
    static unsigned long nq;
    if (pomppc_tracing() && (p->color != HOST_NEWER || ++nq % 500 == 1))
        pomppc_log("POMPPC: QE échange %lu : couleur %d surf %ld %lux%lu tex %ld\n", nq,
                   (int)p->color, (long)p->surf, p->sw, p->sh, p->qe_tex_ok ? p->qe_tex : -1L);
    if (G.state <= 0 || p->broken || !ensure_surface(p))
        return 0;
    if (p->color == SW_NEWER)
        sync_to_host(p, 1, 0);          /* un repli d'Apple a dessiné dans l'invité */
    if (!p->qe_tex_ok) {
        static const unsigned long keys[4] = {
            QGPU_TP_MIN_FILTER, QGPU_TP_MAG_FILTER, QGPU_TP_WRAP_S, QGPU_TP_WRAP_T };
        static const unsigned long vals[4] = { 0x2600, 0x2600, 0x812F, 0x812F };
        int k;
        p->qe_tex = alloc_tex_id(p);
        if (p->qe_tex < 0)
            return 0;
        c = reserve(p, QGPU_LEN_TEX_CREATE3);
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_CREATE3, QGPU_LEN_TEX_CREATE3);
        c[1] = p->qe_tex;
        c[2] = QGPU_TT_RECTANGLE;
        for (k = 0; k < 4; k++) {
            c = reserve(p, QGPU_LEN_TEX_PARAM);
            c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_PARAM, QGPU_LEN_TEX_PARAM);
            c[1] = p->qe_tex; c[2] = keys[k]; c[3] = vals[k];
        }
        p->qe_tex_ok = 1;
    }
    c = reserve(p, QGPU_LEN_SURF_TEX);
    c[0] = QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX);
    c[1] = p->qe_tex;
    c[2] = QGPU_TT_RECTANGLE;
    c[3] = 0;
    c[4] = p->surf;
    /* Preuve (matrice), pendant un vidage seulement : la présentation que le
       kext fera au Flush, écrite aussi dans NOTRE flux (mêmes pixels, même
       place) — le rejeu natif en tire l'image à comparer à la capture. */
    if (dump_first_frame != ~0UL && G.scanout && qa_open()) {
        UInt32 x = 0, y = 0;
        if (IOConnectMethodScalarIScalarO(QA.conn, 4, 1, 2, (UInt32)p->qe_sid, &x, &y) == KERN_SUCCESS) {
            unsigned long did = D.main_display ? D.main_display() : 0;
            unsigned long rb = did ? D.bytes_per_row(did) : 0, bpp = did ? D.bits_per_pixel(did) : 0;
            unsigned long sw = did ? D.pixels_wide(did) : 0, sh = did ? D.pixels_high(did) : 0;
            if ((bpp == 16 || bpp == 32) && (long)x >= 0 && (long)y >= 0 &&
                x + p->sw <= sw && y + p->sh <= sh) {
                c = reserve(p, QGPU_LEN_SURF_PRESENT);
                c[0] = QGPU_CMD_HDR(QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT);
                c[1] = p->surf;
                c[2] = y * rb + x * (bpp / 8);
                c[3] = rb;
                c[4] = 0; c[5] = 0;
                c[6] = p->sw; c[7] = p->sh;
                c[8] = bpp == 16 ? QGPU_PF_RGB1555 : QGPU_PF_XRGB8888;
            }
        }
    }
    flush();                            /* soumise AVANT que le WindowServer compose */
    if (!p->qe_pub || p->qe_pw != p->sw || p->qe_ph != p->sh ||
        p->qe_psurf != (unsigned long)p->surf) {
        qa_export(p->qe_sid, p->qe_tex, p->sw, p->sh, p->surf);
        p->qe_pub = 1;
        p->qe_pw = p->sw;
        p->qe_ph = p->sh;
        p->qe_psurf = p->surf;
    }
    G.n_direct++;
    return 1;
}

/* Zone de la surface d'écran attachée (desc = {0, 0, id de surface},
   _CGXGLAccelAccess de CoreGraphics), relue au nub. Hors zone connue : tout
   l'écran, comme avant. */
void pomppc_ws_region(void *ctx, const unsigned long *desc)
{
    UInt32 x = 0, y = 0, w = 0, h = 0;
    int ok;
    PCtx *p;
    ok = desc && WS.open > 0 && desc[2] < 16 &&
         IOConnectMethodScalarIScalarO(WS.conn, 1, 1, 4, desc[2], &x, &y, &w, &h) == KERN_SUCCESS;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && p->fullscreen_buf) {
        long bx = (SInt32)x, by = (SInt32)y, bw = (SInt32)w, bh = (SInt32)h;
        long sw = (long)p->fullscreen_w, sh = (long)p->fullscreen_h;
        if (bx < 0) { bw += bx; bx = 0; }
        if (by < 0) { bh += by; by = 0; }
        if (bw > sw - bx) bw = sw - bx;
        if (bh > sh - by) bh = sh - by;
        ok = ok && bw > 0 && bh > 0 && !(bx == 0 && by == 0 && bw == sw && bh == sh);
        if (!ok) {
            bx = by = 0; bw = sw; bh = sh;
        }
        if (ok != p->ws_rgn || (unsigned long)bx != p->ws_bx || (unsigned long)by != p->ws_by ||
            (unsigned long)bw != p->ws_bw || (unsigned long)bh != p->ws_bh ||
            p->ws_ox != bx || p->ws_oy != sh - (by + bh)) {
            p->ws_rgn = ok;
            p->ws_bx = bx; p->ws_by = by; p->ws_bw = bw; p->ws_bh = bh;
            p->ws_ox = bx;
            p->ws_oy = sh - (by + bh);
            /* GS peut etre identique : la region change les cles froides.
               Garder st_valid pour les valeurs canoniques conservees. */
            p->st_dirty = 1;
            p->stp_valid = 0;
            p->stp_gen++;
            p->md_bits |= MD_VIEWPORT;          /* viewport à renvoyer, décalé */
            memset(p->c_vp, 0xFF, sizeof(p->c_vp));
        }
    }
    pthread_mutex_unlock(&G.mu);
}

static void direct_init(void)
{
    const char *e = getenv("POMPPC_GL_DIRECT");
    if (pomppc_ws_process()) {
        /* WindowServer : écran par le nub, rien de CoreGraphics (voir WS) */
        D.enabled = ws_open();
        D.windowed = 0;
        D.over_cursor = 1;
        D.main_display    = ws_main_display;
        D.base_address    = ws_base_address;
        D.bytes_per_row   = ws_bytes_per_row;
        D.bits_per_pixel  = ws_bits_per_pixel;
        D.pixels_wide     = ws_pixels_wide;
        D.pixels_high     = ws_pixels_high;
        D.menubar_visible = ws_menubar_visible;
        D.front_process   = ws_process_psn;
        D.current_process = ws_process_psn;
        D.same_process    = ws_same_process;
        if (!D.enabled)
            pomppc_log("POMPPC: WindowServer sans client 2D du nub : présentation directe coupée\n");
        D.init = 1;
        return;
    }
    D.enabled = !(e && e[0] == '0');
    D.windowed = !(e && e[0] == 'f');   /* POMPPC_GL_DIRECT=f : plein écran seulement */
    D.over_cursor = e && e[0] == 'c';   /* =c : même avec un curseur en mouvement */
    {   /* 29/10 : sous Quartz Extreme, l'écran appartient au compositeur — il
           redessine la zone de la fenêtre avec sa propre copie, et une image
           écrite directement en VRAM clignotait (bas de Marble Blast, vu en
           vrai). En fenêtre, l'image passe donc par l'échange d'Apple. */
        unsigned long (*uses_gl)(unsigned long) = dlsym(RTLD_DEFAULT, "CGDisplayUsesOpenGLAcceleration");
        unsigned long (*main_id)(void) = dlsym(RTLD_DEFAULT, "CGMainDisplayID");
        if (uses_gl && main_id && (uses_gl(main_id()) & 0xff))
            D.qe = 1;
        if (D.windowed && D.qe) {
            D.windowed = 0;
            pomppc_log("POMPPC: Quartz Extreme actif : présentation directe en plein écran seulement\n");
        }
    }
    D.main_display    = dlsym(RTLD_DEFAULT, "CGMainDisplayID");
    D.base_address    = dlsym(RTLD_DEFAULT, "CGDisplayBaseAddress");
    D.bytes_per_row   = dlsym(RTLD_DEFAULT, "CGDisplayBytesPerRow");
    D.bits_per_pixel  = dlsym(RTLD_DEFAULT, "CGDisplayBitsPerPixel");
    D.pixels_wide     = dlsym(RTLD_DEFAULT, "CGDisplayPixelsWide");
    D.pixels_high     = dlsym(RTLD_DEFAULT, "CGDisplayPixelsHigh");
    D.menubar_visible = dlsym(RTLD_DEFAULT, "IsMenuBarVisible");
    D.front_process   = dlsym(RTLD_DEFAULT, "GetFrontProcess");
    D.current_process = dlsym(RTLD_DEFAULT, "GetCurrentProcess");
    D.same_process    = dlsym(RTLD_DEFAULT, "SameProcess");
    D.window_bounds   = dlsym(RTLD_DEFAULT, "CGSGetWindowBounds");
    D.surface_bounds  = dlsym(RTLD_DEFAULT, "CGSGetSurfaceBounds");
    D.onscreen_list   = dlsym(RTLD_DEFAULT, "CGSGetOnScreenWindowList");
    D.cursor_location = dlsym(RTLD_DEFAULT, "CGSGetCurrentCursorLocation");
    D.cursor_visible  = dlsym(RTLD_DEFAULT, "CGCursorIsVisible");
    D.surface_list    = dlsym(RTLD_DEFAULT, "CGSGetSurfaceList");
    D.window_alpha    = dlsym(RTLD_DEFAULT, "CGSGetWindowAlpha");
    D.best_mode       = dlsym(RTLD_DEFAULT, "CGDisplayBestModeForParameters");
    D.switch_mode     = dlsym(RTLD_DEFAULT, "CGDisplaySwitchToMode");
    D.disp_seed       = dlsym(RTLD_DEFAULT, "CGSDisplayChangedSeed");
    D.map_seed        = dlsym(RTLD_DEFAULT, "CGSDisplayMappingChangedSeed");
    D.geo_seed        = dlsym(RTLD_DEFAULT, "CGSGeometrySeed");
    D.vis_seed        = dlsym(RTLD_DEFAULT, "CGSWindowVisibleRegionSeed");
    if (!D.main_display || !D.base_address || !D.bytes_per_row || !D.bits_per_pixel ||
        !D.pixels_wide || !D.pixels_high || !D.menubar_visible || !D.front_process ||
        !D.current_process || !D.same_process) {
        if (D.enabled)
            pomppc_log("POMPPC: présentation directe indisponible (symboles absents)\n");
        D.enabled = 0;
    }
    if (!D.window_bounds || !D.surface_bounds || !D.onscreen_list || !D.cursor_location ||
        !D.cursor_visible)
        D.windowed = 0;
    D.init = 1;                         /* F5 : EN DERNIER, et rien après */
}

/* aglSetFullScreen commute QFB en 1555. On préfère rester en 32 bits : la
 * présentation directe et le tampon hôte sont nativement xRGB. */
static int display_switch_32(unsigned long did)
{
    int exact = 0;
    void *mode;
    unsigned long w, h;
    if (!D.bits_per_pixel || D.bits_per_pixel(did) == 32)
        return 1;
    if (!D.best_mode || !D.switch_mode || !D.pixels_wide || !D.pixels_high)
        return 0;
    w = D.pixels_wide(did);
    h = D.pixels_high(did);
    mode = D.best_mode(did, 32, w, h, &exact);
    if (!mode)
        return 0;
    D.switch_mode(did, mode);
    return D.bits_per_pixel(did) == 32;
}

/* Tiger's glsAssignDrawable rejects kind 54 unconditionally. Its kind 53
 * takes {width, height, rowbytes, address} and retains the address, not the
 * descriptor. Use an owned back buffer so software fallbacks never draw into
 * scanout. Apple still owns depth/stencil and all its drawable bookkeeping.
 * ctx+e1 is the double-buffer flag: temporarily clear its offscreen veto;
 * the public pixel format and context keep their double-buffer semantics. */
static long attach_buffer(void *ctx, unsigned long w, unsigned long h);

long pomppc_attach_fullscreen(void *ctx)
{
    unsigned long did, w, h, bits;
    direct_init_once();                 /* F5 : hors G.mu, mais une seule fois */
    if (!D.main_display || !D.pixels_wide || !D.pixels_high ||
        !D.bits_per_pixel || !D.base_address || !D.bytes_per_row)
        return 10005;
    did = D.main_display();
    display_switch_32(did);
    w = D.pixels_wide(did); h = D.pixels_high(did);
    /* aglSetFullScreen choisit la profondeur d'écran d'après le pixel format.
       Si le 32 bits a été refusé, on attache quand même en 16 (1555). */
    bits = GLD_U32(ctx, CTX_COLOR_BITS);
    {
        unsigned long dbpp = D.bits_per_pixel(did);
        if (!w || !h || w > 16384 || h > 16384 ||
            (dbpp != 32 && dbpp != 16) || !D.base_address(did) ||
            bits < 16 || bits > 32)
            return 10005;
        gl_note("fullscreen attach %lux%lu display %lu ctx-bits %lu\n",
                w, h, dbpp, bits);
    }
    return attach_buffer(ctx, w, h);
}

/* Tampon logiciel privé w × h attaché au contexte (descripteur 53 d'Apple :
   hors écran, sans CGS) : plein écran, surface d'écran du WindowServer et
   (29/10, P2) fenêtre liée en surface accélérée sous Quartz Extreme. */
static long attach_buffer(void *ctx, unsigned long w, unsigned long h)
{
    PCtx *p;
    unsigned long desc[4];
    unsigned char *buf, double_buffer;
    long result;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    /* 28/10 (Quartz Extreme) : le WindowServer rattache la surface de l'écran
       avant CHAQUE passe de composition ; à taille égale on garde le tampon
       (et son contenu : le compositeur ne redessine que les zones changées). */
    if (p && p->fullscreen_buf && p->fullscreen_w == w && p->fullscreen_h == h &&
        pomppc_ws_process()) {
        buf = p->fullscreen_buf;
        p->fullscreen_buf = NULL;       /* repris plus bas, sans free */
        p->ws_kept = 1;
    } else {
        buf = p ? calloc(h, w * 4) : NULL;
    }
    if (!buf) {
        pthread_mutex_unlock(&G.mu);
        return 10016; /* kCGLBadAlloc */
    }
    drain_all();
    desc[0] = w; desc[1] = h; desc[2] = w * 4; desc[3] = (unsigned long)buf;
    double_buffer = GLD_U8(ctx, 0xe1);
    GLD_U8(ctx, 0xe1) = 0;
    /* F4 — SEUL appel au code d'Apple qui se faisait verrou tenu. glsAssignDrawable
       fait des allers-retours Mach avec le WindowServer (des dizaines de
       millisecondes, parfois bien plus) : tous les fils GL du processus y
       restaient bloqués, et une réentrance par gldUpdateDispatch donnait un
       blocage franc (G.mu n'est pas récursif). On relâche donc autour.
       Ce qui est protégé pendant la fenêtre : `p` ne peut pas disparaître
       (détruire un contexte pendant qu'on lui attache un drawable est déjà
       interdit par CGL), mais tout ce qu'on a lu de G est RELU après, et on
       revalide `p` par find_ctx. */
    pthread_mutex_unlock(&G.mu);
    result = pomppc_call_real(GLD_AttachDrawable, (long)ctx, 53, (long)desc, 0, 0, 0, 0, 0);
    pthread_mutex_lock(&G.mu);
    GLD_U8(ctx, 0xe1) = double_buffer;
    p = find_ctx(ctx);                  /* revalidation après le relâchement */
    if (!p) {
        free(buf);
        pthread_mutex_unlock(&G.mu);
        return result;
    }
    /* glsAssignDrawable releases the previous drawable even on failure. */
    free(p->fullscreen_buf);
    p->fullscreen_buf = NULL;
    direct_invalidate();
    if (result >= 0 && result <= 3) {
        p->fullscreen_buf = buf;
        p->fullscreen_w = w; p->fullscreen_h = h;
        /* Le descripteur type 53 est 32 bits ; Apple peut laisser 16 d'après
           le pixel format. Aligner le contexte sur le tampon réel. */
        if (GLD_U32(ctx, CTX_COLOR_BITS) == 16)
            GLD_U32(ctx, CTX_COLOR_BITS) = 32;
        /* 29/10 : et le pas — Apple l'a tiré des w × 4 octets du descripteur
           selon un format 16 bits (2 w pixels : Marble Blast en fenêtre sous
           QE, bureau en milliers de couleurs, lu au double du tampon) */
        if (GLD_U32(ctx, CTX_ROWPIX) != w)
            GLD_U32(ctx, CTX_ROWPIX) = w;
        pomppc_log("POMPPC: fullscreen drawable %lux%lu, software back buffer (contexte %lux%lu, "
                   "%lu px/ligne)\n", w, h, GLD_U32(ctx, CTX_WIDTH), GLD_U32(ctx, CTX_HEIGHT),
                   GLD_U32(ctx, CTX_ROWPIX));
        gl_note("fullscreen attach ok %lux%lu ctx-bits now %lu\n",
                w, h, GLD_U32(ctx, CTX_COLOR_BITS));
    } else {
        free(buf);
        gl_note("fullscreen attach FAIL %ld\n", result);
    }
    pthread_mutex_unlock(&G.mu);
    return result;
}

/* [C] GLEngine Tiger gldAttach90 transmet CGLPBuffer entier : SID+8,
 * dimensions+18/+1c, IOAccelConnect+2c. GLDriver logiciel refuse90 ; son
 * descripteur53 reçoit le mapping du propriétaire CGL, jamais un malloc. */
long pomppc_attach_pbuffer(void *ctx, const void *pb)
{
    IOAccelSurfaceInformation info;
    io_connect_t owner;
    io_service_t service = IO_OBJECT_NULL;
    unsigned long desc[4], sid, w, h;
    unsigned char db;
    PCtx *p;
    long result;
    kern_return_t kr;
    UInt32 made = 0;
    if (!pb || !pb_available()) {
        gl_note("pbuffer refuse: pb %p available %d\n", pb, pb_available());
        return 10000;                   /* kCGLBadAttribute */
    }
    owner = GLD_U32(pb, 0x2c);
    sid = GLD_U32(pb, 8);
    w = GLD_U32(pb, 0x18); h = GLD_U32(pb, 0x1c);
    gl_note("pbuffer input: ctx %p pb %p sid %lx owner %x %lux%lu mode %lx "
            "target %lx format %lx maxlevel %lu service %lx\n", ctx, pb, sid, owner,
            w, h, GLD_U32(pb, 0x24), GLD_U32(pb, 0xc), GLD_U32(pb, 0x10),
            GLD_U32(pb, 0x14), GLD_U32(pb, 0x28));
    if (!owner || !sid || !w || !h || w > QGPU_MAX_SURF_DIM || h > QGPU_MAX_SURF_DIM ||
        (GLD_U32(pb, 0x24) & 15) != 4) {
        gl_note("pbuffer refuse: champs CGL invalides\n");
        return 10005;                   /* kCGLBadDrawable */
    }
    kr = IOConnectGetService(owner, &service);
    if (kr != KERN_SUCCESS) {
        gl_note("pbuffer refuse: IOConnectGetService owner %x kr %x\n", owner, kr);
        return 10005;
    }
    result = IOObjectIsEqualTo(service, PB.service);
    gl_note("pbuffer service: owner-service %x attendu %x equal %ld\n",
            service, PB.service, result);
    IOObjectRelease(service);
    if (!result)
        return 10005;
    kr = IOConnectMethodScalarIScalarO(owner, 16, 2, 1,
                (UInt32)POMPPC_SURFACE_MAKE_RGBA8, (UInt32)0, &made);
    gl_note("pbuffer MAKE: kr %x result %lu\n", kr, (unsigned long)made);
    if (kr != KERN_SUCCESS || made != 1)
        return 10005;
    pthread_mutex_lock(&G.mu);
    PB.made = 1;                       /* MAKE réussi : alias possible, même détaché */
    pthread_mutex_unlock(&G.mu);
    memset(&info, 0, sizeof(info));
    kr = PB.write(owner, &info, sizeof(info));
    gl_note("pbuffer WriteLock: kr %x addr %lx stride %lu %lux%lu format %lx flags %lx\n",
            kr, (unsigned long)info.address[0], (unsigned long)info.rowBytes,
            (unsigned long)info.width, (unsigned long)info.height,
            (unsigned long)info.pixelFormat, (unsigned long)info.flags);
    if (kr != KERN_SUCCESS)
        return 10005;
    if (!info.address[0] || info.width != w || info.height != h ||
        info.pixelFormat != 4 || info.rowBytes < w * 4 || (info.rowBytes & 3)) {
        gl_note("pbuffer refuse: informations WriteLock incompatibles\n");
        PB.write_end(owner);
        return 10005;
    }
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (!p) {
        gl_note("pbuffer refuse: contexte absent\n");
        pthread_mutex_unlock(&G.mu);
        PB.write_end(owner);
        return 10004;
    }
    drain_all();
    desc[0] = w; desc[1] = h; desc[2] = info.rowBytes; desc[3] = info.address[0];
    db = GLD_U8(ctx, 0xe1);
    GLD_U8(ctx, 0xe1) = 0;
    pthread_mutex_unlock(&G.mu);
    result = pomppc_call_real(GLD_AttachDrawable, (long)ctx, 53, (long)desc, 0, 0, 0, 0, 0);
    pthread_mutex_lock(&G.mu);
    GLD_U8(ctx, 0xe1) = db;
    p = find_ctx(ctx);
    if (p && result >= 0 && result <= 3) {
        p->pb_owner = owner;
        p->pb_sid = sid;
        p->hid = 0;                    /* le backing doit recevoir les relectures */
        GLD_U32(ctx, CTX_COLOR_BITS) = 32;
        GLD_U32(ctx, CTX_ROWPIX) = info.rowBytes / 4;
    } else
        PB.write_end(owner);
    pthread_mutex_unlock(&G.mu);
    gl_note("pbuffer attach sid %lx owner %x %lux%lu -> %ld\n", sid, owner, w, h, result);
    return result;
}

static float window_alpha(long cid, long wid)
{
    float a = 1.0f;
    if (D.window_alpha && D.window_alpha(cid, wid, &a) != 0)
        a = 1.0f;
    return a;
}

/* Fenêtre à l'écran mais entièrement transparente (vu en vrai : 128x128 en 0,0). */
static int window_invisible(long cid, long wid)
{
    return window_alpha(cid, wid) < 0.004f;
}

static int rects_touch(long ax, long ay, long aw, long ah, const CgRect *r)
{
    return (float)ax < r->x + r->w && r->x < (float)(ax + aw) &&
           (float)ay < r->y + r->h && r->y < (float)(ay + ah);
}

/* En fenêtre : la surface GL est-elle entièrement visible à l'écran, sans
 * rien au-dessus d'elle (autre fenêtre, Dock, barre des menus) ni curseur
 * dessiné dedans ? (Le curseur de la VGA de QEMU est composé en logiciel par
 * le WindowServer dans la mémoire vidéo : écrire par-dessus l'effacerait.)
 * Remplit p->d_x / p->d_y (F7). */
/* 22/10 (WINSEED) : ce que win_eval a vu, pour reprendre son verdict sans
   le refaire. inv : les fenêtres au-dessus de nous qui TOUCHENT notre
   rectangle mais qu'on a laissées passer parce qu'invisibles (alpha < 0,004)
   — les seules dont un changement sans géométrie (alpha) changerait le
   verdict ; ninv = -1 au-delà de WS_INV. cursor : le refus vient du curseur. */
typedef struct {
    long ninv, inv[WS_INV];
    int  cursor;
} WinSeen;
static int win_eval(const WinReq *q, long *d_x, long *d_y, char *why, size_t whyn,
                    long *list, long *nlist);
static int win_eval_seen(const WinReq *q, long *d_x, long *d_y, char *why, size_t whyn,
                         long *list, long *nlist, WinSeen *seen);
static int cursor_moving(long cid, long x, long y, unsigned long w, unsigned long h,
                         char *why, size_t whyn);
static int winseed_ok(PCtx *p, const WinReq *q, long *list, long *n);

static int direct_window_ok(PCtx *p)
{
    unsigned char *gd = (unsigned char *)GLD_U32(p->ctx, 4);
    WinReq q;
    long list[96], n = 0;
    int ok;

    if (!D.windowed || !gd) {
        snprintf(D.why, sizeof(D.why), "window: SPI missing or no drawable");
        return 0;
    }
    q.cid = GLD_U32(gd, GD_CID); q.wid = GLD_U32(gd, GD_WID); q.sid = GLD_U32(gd, GD_SID);
    q.sw = p->sw; q.sh = p->sh; q.dw = D.w; q.dh = D.h;
    if (SW.wseed && D.geo_seed && D.vis_seed)
        ok = winseed_ok(p, &q, list, &n);
    else
        ok = win_eval(&q, &p->d_x, &p->d_y, D.why, sizeof(D.why), list, &n);
    return ok;
}

/* ── 22/10/2026, WINSEED : reprendre le verdict de fenêtre tant que rien n'a
 * bougé, d'après les graines du WindowServer ─────────────────────────────
 *
 * Une vérification complète (win_eval) coûte, dans la VM de dev, ~1,6 million
 * d'instructions invitées (hotblocks : ~30 allers-retours Mach, la moitié
 * côté WindowServer) — 15 % d'une image de swapbench, à DIRECT_RECHECK près.
 * Deux graines lues sans message disent si ce qu'elle a vu peut avoir changé :
 *   — CGSWindowVisibleRegionSeed(cid, wid) : la région visible de NOTRE
 *     fenêtre (déplacement, taille, fenêtre opaque posée ou retirée dessus,
 *     mise à l'écran ou retrait) ; c'est par elle que les surfaces de
 *     CoreGraphics savent qu'il faut recalculer leur découpe ;
 *   — CGSGeometrySeed() : la géométrie de toutes les fenêtres (mot de la
 *     mémoire partagée du WindowServer).
 * (La première n'existe que si la fenêtre a sa mémoire partagée dans le
 * processus : refusée — 1010 — pour une fenêtre GLUT de la VM de dev, la
 * seconde vaut alors seule. Mise à l'épreuve par swapbench move, cover et
 * pop — déplacement, recouvrement, mise devant/derrière, retrait — sous =2.)
 * Graines inchangées depuis une vérification complète RÉUSSIE (même
 * drawable, même écran — DISPSEED/Q6 relisent l'écran à part) : la liste des
 * fenêtres et leurs rectangles sont ceux d'alors. Ne restent à revoir que ce
 * qui change sans géométrie : l'alpha des fenêtres invisibles qui touchaient
 * (WinSeen.inv, d'ordinaire aucune) et le curseur (cursor_moving, comme
 * avant). Le processus au premier plan reste demandé par direct_target. Un
 * refus n'est jamais repris : la vérification suivante est complète.
 * =2 : contrôle — la vérification complète est faite quand même et comparée
 * (ligne ECHANGE, « winseed »). drawable_hidden suit la même règle. */
static int winseed_ok(PCtx *p, const WinReq *q, long *list, long *n)
{
    unsigned long g = D.geo_seed(), v = 0;
    int vok = D.vis_seed(q->cid, q->wid, &v) == 0, ok, k, gated;
    WinSeen seen;
    long x = p->d_x, y = p->d_y;

    /* la graine de région n'existe que si la fenêtre a sa mémoire partagée
       dans ce processus (1010, kCGErrorInvalidOperation, pour une fenêtre GLUT
       de la VM de dev) : sans elle, la géométrie seule */
    gated = p->ws_valid && p->ws_chk == p->d_checked_at && p->d_checked_at &&
            g == p->ws_geo && (p->ws_vok ? vok && v == p->ws_vis : !vok) && p->ws_ninv >= 0 &&
            q->cid == p->ws_q.cid && q->wid == p->ws_q.wid && q->sid == p->ws_q.sid &&
            q->sw == p->ws_q.sw && q->sh == p->ws_q.sh && q->dw == p->ws_q.dw &&
            q->dh == p->ws_q.dh;
    {
        static int told, told_v;
        if (!vok && told_v < 1) {
            long (*defconn)(void) = dlsym(RTLD_DEFAULT, "_CGSDefaultConnection");
            told_v++;
            gl_note("WINSEED : graine de région refusée (%ld) pour cid %lx wid %lx "
                    "(connexion par défaut %lx)\n", D.vis_seed(q->cid, q->wid, &v),
                    q->cid, q->wid, defconn ? defconn() : -1L);
        }
        if (!gated && p->ws_valid && told < 6) {
            told++;
            gl_note("WINSEED : complète, image %lu (graine de région %d %lx/%lx, géométrie "
                    "%lx/%lx, vérification %lu/%lu, invisibles %ld)\n", G.n_frames, vok, v,
                    p->ws_vis, g, p->ws_geo, p->ws_chk, p->d_checked_at, p->ws_ninv);
        }
    }
    if (gated && SW.wseed == 1) {
        /* la géométrie n'a pas bougé : alpha des invisibles, puis curseur */
        int alpha_ok = 1;
        for (k = 0; k < p->ws_ninv && alpha_ok; k++)
            if (!window_invisible(q->cid, p->ws_inv[k])) {
                snprintf(D.why, sizeof(D.why), "covered by window %lx (alpha %g)",
                         p->ws_inv[k], window_alpha(q->cid, p->ws_inv[k]));
                alpha_ok = 0;
            }
        ok = alpha_ok &&
             !cursor_moving(q->cid, p->d_x, p->d_y, q->sw, q->sh, D.why, sizeof(D.why));
        if (ok)
            D.why[0] = 0;
        SW.n_ws_skip++;
        /* un refus par l'alpha : complète la prochaine fois ; par le curseur
           seul, la géométrie tient toujours */
        p->ws_valid = alpha_ok;
        p->ws_chk_next = 1;
        return ok;
    }
    ok = win_eval_seen(q, &p->d_x, &p->d_y, D.why, sizeof(D.why), list, n, &seen);
    if (gated) {
        /* =2 : la reprise aurait-elle dit pareil ? (curseur compris : même
           code, même état — c'est la vérification complète qui l'a lu) */
        int g_ok = 1;
        for (k = 0; k < p->ws_ninv && g_ok; k++)
            if (!window_invisible(q->cid, p->ws_inv[k]))
                g_ok = 0;
        if (g_ok && seen.cursor)
            g_ok = 0;
        SW.n_ws_chk++;
        if (g_ok != ok || (ok && (x != p->d_x || y != p->d_y))) {
            SW.n_ws_diff++;
            if (SW.n_ws_diff <= 8)
                gl_note("WINSEED contrôle : écart image %lu (graines %lx %lx) : complète %d en "
                        "%ld,%ld (%s), reprise %d en %ld,%ld\n", G.n_frames, g, v, ok,
                        p->d_x, p->d_y, D.why, g_ok, x, y);
        }
    }
    SW.n_ws_full++;
    p->ws_valid = ok || seen.cursor;
    p->ws_geo = g;
    p->ws_vis = v;
    p->ws_vok = vok;
    p->ws_q = *q;
    p->ws_ninv = seen.ninv;
    for (k = 0; k < seen.ninv && k < WS_INV; k++)
        p->ws_inv[k] = seen.inv[k];
    p->ws_chk_next = 1;
    return ok;
}

/* La vérification elle-même (corps de direct_window_ok jusqu'au 22/10, à
   l'identique : seules les sources changent — WinReq au lieu de p et D, et
   `why`). Rend aussi la liste des fenêtres à l'écran quand elle a été lue
   (*nlist > 0). */
static int win_eval(const WinReq *q, long *d_x, long *d_y, char *why, size_t whyn,
                    long *list, long *nlist)
{
    return win_eval_seen(q, d_x, d_y, why, whyn, list, nlist, 0);
}

static int win_eval_seen(const WinReq *q, long *d_x, long *d_y, char *why, size_t whyn,
                         long *list, long *nlist, WinSeen *seen)
{
    long cid = q->cid, wid = q->wid, sid = q->sid, n = 0, i;
    CgRect wr, sr, o;

    *nlist = 0;
    if (seen) {
        seen->ninv = 0;
        seen->cursor = 0;
    }
#define WHY(...) (snprintf(why, whyn, __VA_ARGS__), 0)
    {
        long e1 = D.window_bounds(cid, wid, &wr), e2 = D.surface_bounds(cid, wid, sid, &sr);
        if (!e1 && e2 && D.surface_list) {
            /* l'identifiant du drawable n'est pas (toujours) celui de la surface :
               on cherche, parmi les surfaces de la fenêtre, celle qui a notre taille */
            long sl[16], sn = 0, k;
            if (D.surface_list(cid, wid, 16, sl, &sn) == 0 && sn > 0 && sn <= 16)
                for (k = 0; k < sn && e2; k++)
                    if (D.surface_bounds(cid, wid, sl[k], &sr) == 0 &&
                        (unsigned long)sr.w == q->sw && (unsigned long)sr.h == q->sh)
                        e2 = 0;
            if (e2)
                return WHY("surface not found: %ld surfaces, first %lx (wid %lx sid %lx)",
                           sn, sn > 0 ? sl[0] : 0, wid, sid);
        }
        if (e1 || e2)
            return WHY("bounds refused: window %ld, surface %ld (cid %lx wid %lx sid %lx)",
                       e1, e2, cid, wid, sid);
    }
    if ((unsigned long)sr.w != q->sw || (unsigned long)sr.h != q->sh)
        return WHY("surface %gx%g at %g,%g != drawable %lux%lu", sr.w, sr.h, sr.x, sr.y,
                   q->sw, q->sh);
    *d_x = (long)(wr.x + sr.x);       /* F7 : le rectangle est CELUI DE p */
    *d_y = (long)(wr.y + sr.y);
    if (*d_x < 0 || *d_y < 0 || *d_x + q->sw > q->dw || *d_y + q->sh > q->dh)
        return WHY("off-screen (%ld,%ld)", *d_x, *d_y);
    /* fenêtres à l'écran, de l'avant vers l'arrière : rien au-dessus ne doit toucher */
    if (D.onscreen_list(cid, 0, 96, list, &n) != 0 || n <= 0 || n > 96)
        return WHY("window list refused (n %ld)", n);
    *nlist = n;
    for (i = 0; i < n && list[i] != wid; i++)
        if (D.window_bounds(cid, list[i], &o) == 0 &&
            /* Une fenêtre qui couvre tout l'écran devant une application au
               premier plan est un voile transparent du système (vu en vrai :
               rang 0, 1024x768) : une vraie fenêtre plein écran d'une autre
               application nous aurait ôté le premier plan. */
            !(o.x <= 0 && o.y <= 0 && o.w >= (float)q->dw && o.h >= (float)q->dh) &&
            /* Le Dock gare ses tuiles de travail (128x128 au plus, vides) dans
               le coin 0,0 de l'écran, au niveau du Dock (vu en vrai : 13 fenêtres). */
            !(o.x == 0 && o.y == 0 && o.w <= 128 && o.h <= 128) &&
            rects_touch(*d_x, *d_y, q->sw, q->sh, &o)) {
            if (!window_invisible(cid, list[i]))
                return WHY("covered by window %lx (%g,%g %gx%g), rank %ld/%ld, alpha %g",
                           list[i], o.x, o.y, o.w, o.h, i, n, window_alpha(cid, list[i]));
            if (seen) {                 /* WINSEED : alpha à revoir à chaque reprise */
                if (seen->ninv >= 0 && seen->ninv < WS_INV)
                    seen->inv[seen->ninv++] = list[i];
                else
                    seen->ninv = -1;
            }
        }
    if (i == n)
        return WHY("window %lx missing from list (%ld windows)", wid, n);
    if (cursor_moving(cid, *d_x, *d_y, q->sw, q->sh, why, whyn)) {
        if (seen)
            seen->cursor = 1;
        return 0;
    }
    why[0] = 0;
    return 1;
#undef WHY
}

/* Curseur visible dans la surface : écrire par-dessus l'efface jusqu'à son
   prochain mouvement. Tant qu'il BOUGE (menus, interface), chemin normal ;
   immobile d'une vérification à l'autre (jeu qui le ramène au centre à
   chaque image, comme Marble Blast, ou souris au repos), voie directe.
   (Fin de win_eval jusqu'au 22/10, sortie telle quelle pour WINSEED.) */
static int cursor_moving(long cid, long x, long y, unsigned long w, unsigned long h,
                         char *why, size_t whyn)
{
    CgPoint cur;
    CgRect o;
    if (!D.over_cursor && D.cursor_visible() && D.cursor_location(cid, &cur) == 0) {
        int still = cur.x == D.cur_x && cur.y == D.cur_y;
        D.cur_x = cur.x; D.cur_y = cur.y;
        o.x = cur.x - 32; o.y = cur.y - 32; o.w = 64; o.h = 64;
        if (!still && rects_touch(x, y, w, h, &o)) {
            snprintf(why, whyn, "cursor moving in surface (%g,%g)", cur.x, cur.y);
            return 1;
        }
    }
    return 0;
}

/* Les variables du levier B, lues une fois (verrou tenu : premier
   échange ou première destruction de texture). Ligne ECHANGE en tête. */
static void sw_init(void)
{
    const char *e;
    if (SW.init)
        return;
    SW.init = 1;
    e = getenv("POMPPC_GL_TEXDEFER");
    SW.texdefer = e && e[0] ? e[0] != '0' : TEXDEFER_DEFAULT;
    e = getenv("POMPPC_GL_SWAPLITE");
    SW.lite = e && e[0] ? (int)(e[0] - '0') : SWAPLITE_DEFAULT;
    if (SW.lite < 0 || SW.lite > 2)
        SW.lite = 0;
    e = getenv("POMPPC_GL_DISPSEED");
    SW.dseed = e && e[0] ? (int)(e[0] - '0') : DISPSEED_DEFAULT;
    if (SW.dseed < 0 || SW.dseed > 2)
        SW.dseed = 0;
    e = getenv("POMPPC_GL_PRESENTQ");
    SW.presentq = e && e[0] ? e[0] != '0' : PRESENTQ_DEFAULT;
    e = getenv("POMPPC_GL_WINSEED");
    SW.wseed = e && e[0] ? (int)(e[0] - '0') : WINSEED_DEFAULT;
    if (SW.wseed < 0 || SW.wseed > 2)
        SW.wseed = 0;
    gl_note("ECHANGE : texdefer=%d swaplite=%d dispseed=%d presentq=%d winseed=%d "
            "(recheck %d)\n", SW.texdefer, SW.lite, SW.dseed, SW.presentq, SW.wseed,
            DIRECT_RECHECK);
}

/* Ligne ECHANGE de la note, toutes les CNT_PERIOD images (stats_frame) et
   à la destruction d'un contexte (`total`), seulement si un des leviers est
   allumé. Compteurs cumulés. */
static void sw_line(int total)
{
    if (!SW.init || !(SW.texdefer || SW.lite || SW.dseed || SW.presentq || SW.wseed))
        return;
    gl_note("ECHANGE %s %lu : texdefer %lu vidages évités ; swaplite %lu lignes, %lu écarts, "
            "%lu boucles de surfaces sautées ; dispseed %lu lectures d'écran sautées, contrôle "
            "%lu, %lu écarts ; presentq %lu ; winseed %lu reprises, %lu complètes, contrôle %lu, "
            "%lu écarts, cachés %lu repris, contrôle %lu, %lu écarts\n",
            total ? "contexte détruit, image" : "image", G.n_frames, SW.n_defer,
            SW.n_fast, SW.n_fast_diff, SW.n_surf_skip, SW.n_ds_skip, SW.n_ds_chk,
            SW.n_ds_diff, SW.n_pq, SW.n_ws_skip, SW.n_ws_full, SW.n_ws_chk, SW.n_ws_diff,
            SW.n_hs_skip, SW.n_hs_chk, SW.n_hs_diff);
}

static void sw_frame(void)
{
    if (G.n_frames % CNT_PERIOD == 0)
        sw_line(0);
}

/* Mémoire vidéo où présenter p, ou 0 (échange normal). Verrou tenu. */
/* Le mode d'écran (ou l'attachement) a changé : plus aucune décision de
   présentation directe n'est valable, pour aucun contexte. Verrou tenu. */
static void direct_invalidate(void)
{
    PCtx *q;
    for (q = G.list; q; q = q->next) {
        q->d_ok = 0;
        q->d_checked_at = 0;
    }
    SW.ds_valid = 0;                    /* DISPSEED : écran à relire */
}

static unsigned char *direct_target(PCtx *p, unsigned long *rowbytes)
{
    unsigned long did, rb, bpp, dw, dh;
    unsigned char *base;

    direct_init_once();                 /* F5 */
    if (!D.enabled)
        return 0;
    if (!D.main_display || !D.base_address || !D.bytes_per_row ||
        !D.bits_per_pixel || !D.pixels_wide || !D.pixels_high)
        return 0;
    /* Q6 — BASE, PAS ET PROFONDEUR SONT RELUS À CHAQUE IMAGE. Les garder
       DIRECT_RECHECK images faisait écrire dans l'ANCIENNE mémoire vidéo
       après un changement de mode (aglSetFullScreen, changement de
       résolution, Exposé) : jusqu'à neuf images d'écriture sauvage, hors de
       toute VRAM valide. Les six appels CoreGraphics sont des lectures d'une
       structure déjà en mémoire ; ce sont les vérifications COÛTEUSES (liste
       des fenêtres, processus au premier plan) qui restent à la cadence de
       DIRECT_RECHECK. */
    /* 22/10, DISPSEED : ces six appels ne sont pas gratuits — chacun refait
       updateAllDisplayInfoAsNeeded, dont bindDisplayMapping alloue et compare
       une région par écran à chaque appel (1,7 % du fil de Zen). CoreGraphics
       ne rafraîchit lui-même ses données d'écran que lorsque
       CGSDisplayChangedSeed ou CGSDisplayMappingChangedSeed (deux mots de la
       mémoire partagée du WindowServer, lus sans message) ont bougé. Graines
       inchangées depuis la dernière lecture : on reprend les valeurs de D.
       Seulement quand l'HÔTE écrit l'image (G.scanout : il borne SURF_PRESENT
       sur la fenêtre visible et refuse un autre pas, Q3) — jamais pour la voie
       où le G4 recopie lui-même en mémoire vidéo ; relu de toute façon toutes
       les DIRECT_RECHECK images ; et une lecture n'est retenue que si les
       graines n'ont pas bougé PENDANT (relues après). =2 : relit quand même
       et compare (ligne ECHANGE). */
    {
        unsigned long s1 = 0, s2 = 0;
        int cmp = 0;
        if (SW.dseed && G.scanout && D.disp_seed && D.map_seed) {
            s1 = D.disp_seed();
            s2 = D.map_seed();
            if (SW.ds_valid && s1 == SW.ds1 && s2 == SW.ds2 &&
                G.n_frames - SW.ds_at < DIRECT_RECHECK) {
                if (SW.dseed == 1) {
                    SW.n_ds_skip++;
                    goto display_known;
                }
                cmp = 1;
            }
        }
        did = D.main_display();
        base = D.base_address(did);
        rb   = D.bytes_per_row(did);
        bpp  = D.bits_per_pixel(did);
        dw   = D.pixels_wide(did);
        dh   = D.pixels_high(did);
        if (cmp) {
            SW.n_ds_chk++;
            if (base != D.base || rb != D.rowbytes || bpp != D.bpp || dw != D.w || dh != D.h) {
                SW.n_ds_diff++;
                gl_note("DISPSEED contrôle : écart image %lu (graines %lx %lx) : %p %lu %lu "
                        "%lux%lu au lieu de %p %lu %lu %lux%lu\n", G.n_frames, s1, s2,
                        base, rb, bpp, dw, dh, D.base, D.rowbytes, D.bpp, D.w, D.h);
            }
        }
        if (!base || !dw || !dh || (bpp != 32 && bpp != 16) ||
            rb < dw * (bpp == 16 ? 2 : 4)) {
            snprintf(D.why, sizeof(D.why), "display %lu-bit, %lux%lu pitch %lu", bpp, dw, dh, rb);
            direct_invalidate();
            return 0;
        }
        if (base != D.base || rb != D.rowbytes || bpp != D.bpp ||
            dw != D.w || dh != D.h) {
            D.base = base; D.rowbytes = rb; D.bpp = bpp; D.w = dw; D.h = dh;
            direct_invalidate();        /* le mode a changé : tout revérifier */
        }
        if (SW.dseed && G.scanout && D.disp_seed && D.map_seed && !cmp) {
            SW.ds_valid = D.disp_seed() == s1 && D.map_seed() == s2;
            SW.ds1 = s1;
            SW.ds2 = s2;
            SW.ds_at = G.n_frames;
        }
    }
display_known:
    /* F7 : le verdict et le rectangle sont PAR CONTEXTE — partagés, l'image de
       B partait dans le rectangle de A. */
    if (!p->d_checked_at || G.n_frames - p->d_checked_at >= DIRECT_RECHECK) {
        Psn front, me;
        unsigned char same = 0;
        int ok, full;
        ok = D.front_process(&front) == 0 && D.current_process(&me) == 0 &&
             D.same_process(&front, &me, &same) == 0 && same;
        if (!ok)
            snprintf(D.why, sizeof(D.why), "not frontmost");
        full = ok && p->sw == D.w && p->sh == D.h &&
               (!D.menubar_visible || !D.menubar_visible() || p->fullscreen_buf);
        if (full) {
            p->d_x = p->d_y = 0;
            ok = 1;
        } else {
            ok = ok && direct_window_ok(p);
            if (ok)
                ok = 2;                 /* en fenêtre */
        }
        if (ok != p->d_ok)
            pomppc_log("POMPPC: présentation directe %s (%lux%lu en %ld,%ld ; écran %lux%lu)\n",
                       ok == 1 ? "plein écran" : ok ? "en fenêtre" : "coupée",
                       p->sw, p->sh, p->d_x, p->d_y, D.w, D.h);
        p->d_ok = ok;
        p->d_checked_at = G.n_frames ? G.n_frames : 1;
        if (p->ws_chk_next) {           /* WINSEED : la vérification qui vaut */
            p->ws_chk = p->d_checked_at;
            p->ws_chk_next = 0;
        }
    }
    if (!p->d_ok)
        return 0;
    /* Le rectangle a été validé contre l'écran COURANT (juste au-dessus si le
       mode a bougé) : on le revérifie tout de même, c'est une multiplication. */
    if (p->d_x < 0 || p->d_y < 0 ||
        (unsigned long)p->d_x + p->sw > D.w || (unsigned long)p->d_y + p->sh > D.h) {
        p->d_ok = 0;
        return 0;
    }
    /* En fenêtre, la mémoire de la fenêtre côté WindowServer n'est plus à jour :
       un échange normal de temps en temps la rafraîchit (déplacement, Exposé,
       capture d'écran). */
    if (p->d_ok == 2 && G.n_frames % DIRECT_REFRESH == 0)
        return 0;
    *rowbytes = D.rowbytes;
    return D.base + p->d_y * D.rowbytes + p->d_x * (D.bpp == 16 ? 2 : 4);
}

/* xRGB8888 (mot PowerPC 00RRGGBB) → xRGB1555 big-endian, format QFB
 * « milliers de couleurs ». */
static void pack_xrgb32_to_555(unsigned char *dst, unsigned long dpitch,
                               const unsigned char *src, unsigned long spitch,
                               unsigned long w, unsigned long h)
{
    unsigned long y, x;
    for (y = 0; y < h; y++) {
        const unsigned long *s = (const unsigned long *)(src + y * spitch);
        unsigned short *d = (unsigned short *)(dst + y * dpitch);
        for (x = 0; x < w; x++) {
            unsigned long p = s[x];
            d[x] = (unsigned short)(((p >> 9) & 0x7c00u) |
                                    ((p >> 6) & 0x03e0u) |
                                    ((p >> 3) & 0x001fu));
        }
    }
}

/* Tampon arrière 32 bits → scanout (32 bits ou 1555). Verrou tenu. */
static void present_sw_fullscreen(PCtx *p)
{
    unsigned long did, y, pitch, bpp, w, h, spitch, dw, dh, cw, ch;
    unsigned char *dst, *src;
    if (!p->fullscreen_buf || !D.main_display || !D.base_address ||
        !D.bytes_per_row || !D.bits_per_pixel || !D.pixels_wide || !D.pixels_high)
        return;
    did = D.main_display();
    w = p->fullscreen_w;
    h = p->fullscreen_h;
    dst = D.base_address(did);
    pitch = D.bytes_per_row(did);
    bpp = D.bits_per_pixel(did);
    dw = D.pixels_wide(did);
    dh = D.pixels_high(did);
    sync_to_sw_locked(p, 0);
    drain_all();
    src = sw_color(p);
    if (!src)
        src = p->fullscreen_buf;
    spitch = sw_rowbytes(p);
    cw = w < dw ? w : dw;
    ch = h < dh ? h : dh;
    if (!dst || !src || !cw || !ch)
        return;
    if (bpp == 32 && pitch >= cw * 4 && spitch >= cw * 4) {
        for (y = 0; y < ch; ++y)
            memcpy(dst + y * pitch, src + y * spitch, cw * 4);
    } else if (bpp == 16 && pitch >= cw * 2 && spitch >= cw * 4) {
        pack_xrgb32_to_555(dst, pitch, src, spitch, cw, ch);
    }
}

static unsigned char *present_stage;
static unsigned long  present_stage_w, present_stage_h;
static int            present_stage_ready;

static unsigned char *ensure_present_stage(unsigned long w, unsigned long h)
{
    if (present_stage && present_stage_w == w && present_stage_h == h)
        return present_stage;
    free(present_stage);
    present_stage = calloc(h, w * 4);
    present_stage_w = w;
    present_stage_h = h;
    present_stage_ready = 0;
    return present_stage;
}

/* Capture de preuve uniquement : après une présentation vidée ET terminée,
 * publier son numéro puis attendre l'acquittement de l'hôte, au plus 30 s.
 * G.mu reste tenu : aucun autre contexte de ce processus ne peut dessiner.
 * Le chemin normal ne fait ni attente ni accès fichier supplémentaire. */
static void capture_presented(void)
{
    static int init, done;
    static const char *path;
    static unsigned long delay = 2;
    char tmp[512], resume[512], expired[512];
    FILE *f;
    double until;
    if (!init) {
        const char *d = getenv("POMPPC_GL_CAPTURE_DELAY");
        path = getenv("POMPPC_GL_CAPTURE");
        if (d) {
            unsigned long n = strtoul(d, 0, 10);
            if (n >= 2 && n <= 1024) delay = n;
        }
        init = 1;
    }
    if (done || !path || path[0] != '/' || strlen(path) > 480 ||
        !G.scanout || dump_first_frame == ~0UL ||
        G.n_frames - dump_first_frame < delay || dump_last_frame != G.n_frames)
        return;
    done = 1;
    wait_half_ex(0, 0);
    wait_half_ex(1, 0);
    if (G.wait_miss || G.dead) return;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    snprintf(resume, sizeof(resume), "%s.resume", path);
    snprintf(expired, sizeof(expired), "%s.expired", path);
    f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%lu\n", G.n_frames);
    if (fclose(f) != 0 || rename(tmp, path) != 0) return;
    until = now_s() + 30.0;
    while (access(resume, F_OK) != 0 && now_s() < until)
        usleep(10000);
    if (access(resume, F_OK) != 0) {
        f = fopen(expired, "w");
        if (f) fclose(f);
    }
}

/* Échange (procédure 0x60) : présente directement si possible. Verrou tenu.
 * Seulement si l'hôte a l'image la plus récente (sinon, chemin normal).
 *
 * v9 — UNE IMAGE DE DÉCALAGE, ET C'EST VOULU. En asynchrone, la relecture de
 * l'image n part avec sa soumission mais n'est recopiée en mémoire vidéo
 * qu'une fois sa barrière atteinte. Attendre ici serait attendre l'hôte à
 * chaque échange, c'est-à-dire ne rien gagner. On place donc l'attente le plus
 * tard possible : AU DÉBUT DE L'ÉCHANGE SUIVANT. L'écran montre alors l'image
 * n−1 pendant qu'on prépare la n+1 — une image de latence, jamais plus, et
 * l'hôte a eu toute la construction d'une image pour finir la précédente : la
 * barrière est en général déjà atteinte quand on arrive ici.
 *
 * v13 — SURF_PRESENT : l'hôte écrit lui-même dans la VRAM QFB. L'attente
 * de l'image n−1 reste (barrière de la soumission précédente), mais le G4
 * ne recopie plus un pixel. Sans device v13, l'ancien chemin (relecture +
 * memcpy, pack 1555 ici) est inchangé.
 */
static int present_direct(PCtx *p)
{
    unsigned char *vram;
    unsigned long rowbytes, w, h;
    if (G.state <= 0 || p->broken || p->surf < 0 || p->color == SW_NEWER)
        return 0;
    /* L'image PRÉCÉDENTE part maintenant en mémoire vidéo. 22/10, PRESENTQ :
       quand l'hôte écrit lui-même l'image (SURF_PRESENT), rien ici n'a besoin
       que la n−1 soit finie — l'attendre avant de soumettre la n laissait
       l'hôte sans travail pendant direct_target et la soumission. La même
       barrière est attendue par switch_half, juste après la soumission (et
       toute voie qui relit le tampon attend ce qu'il lui faut). */
    if (SW.presentq && G.scanout)
        SW.n_pq++;
    else
        wait_half(G.cur ^ 1);
    vram = direct_target(p, &rowbytes);
    if (!vram)
        return 0;
    w = p->sw;
    h = p->sh;
    if (G.scanout && D.bpp == 16) {
        queue_present(p, (unsigned long)(vram - D.base), rowbytes, QGPU_PF_RGB1555);
        flush();
        G.n_direct++;
        p->direct_at = G.n_frames;
        return 1;
    }
    if (G.scanout && (D.bpp == 32 || D.bpp == 24)) {
        queue_present(p, (unsigned long)(vram - D.base), rowbytes, QGPU_PF_XRGB8888);
        flush();
        G.n_direct++;
        p->direct_at = G.n_frames;
        return 1;
    }
    if (D.bpp == 16) {
        unsigned char *st = ensure_present_stage(w, h);
        if (!st)
            return 0;
        if (present_stage_ready)
            pack_xrgb32_to_555(vram, rowbytes, st, w * 4, w, h);
        /* P16 : si la relecture n'a pas pu être mise en file (arène pleine),
           on n'a rien présenté — il faut rendre 0 pour qu'Apple échange. */
        if (!queue_readback_to(p, 0, st, w * 4))
            return 0;
        present_stage_ready = 1;
    } else {
        if (!queue_readback_to(p, 0, vram, rowbytes))
            return 0;
    }
    flush();
    G.n_direct++;
    p->direct_at = G.n_frames;
    /* le tampon arrière est indéfini après un échange : la copie hôte reste
       la référence (p->color inchangé) */
    return 1;
}

/* ───────────────────────────── table de procédures ───────────────────────────── */

#define PROC_TRAMP(k) extern void pomppc_proc_##k(void);
PROC_TRAMP(0) PROC_TRAMP(1) PROC_TRAMP(2) PROC_TRAMP(3) PROC_TRAMP(4) PROC_TRAMP(5)
PROC_TRAMP(6) PROC_TRAMP(7) PROC_TRAMP(8) PROC_TRAMP(9) PROC_TRAMP(10) PROC_TRAMP(11)
PROC_TRAMP(12) PROC_TRAMP(13) PROC_TRAMP(14) PROC_TRAMP(15) PROC_TRAMP(16) PROC_TRAMP(17)
PROC_TRAMP(18) PROC_TRAMP(19) PROC_TRAMP(20) PROC_TRAMP(21) PROC_TRAMP(22) PROC_TRAMP(23)
PROC_TRAMP(24) PROC_TRAMP(25) PROC_TRAMP(26) PROC_TRAMP(27) PROC_TRAMP(28) PROC_TRAMP(29)
PROC_TRAMP(30) PROC_TRAMP(31) PROC_TRAMP(32) PROC_TRAMP(33) PROC_TRAMP(34) PROC_TRAMP(35)

static void *const proc_tramps[PROC_COUNT] = {
    pomppc_proc_0, pomppc_proc_1, pomppc_proc_2, pomppc_proc_3, pomppc_proc_4,
    pomppc_proc_5, pomppc_proc_6, pomppc_proc_7, pomppc_proc_8, pomppc_proc_9,
    pomppc_proc_10, pomppc_proc_11, pomppc_proc_12, pomppc_proc_13, pomppc_proc_14,
    pomppc_proc_15, pomppc_proc_16, pomppc_proc_17, pomppc_proc_18, pomppc_proc_19,
    pomppc_proc_20, pomppc_proc_21, pomppc_proc_22, pomppc_proc_23, pomppc_proc_24,
    pomppc_proc_25, pomppc_proc_26, pomppc_proc_27, pomppc_proc_28, pomppc_proc_29,
    pomppc_proc_30, pomppc_proc_31, pomppc_proc_32, pomppc_proc_33, pomppc_proc_34,
    pomppc_proc_35,
};

/* Ce que fait chaque procédure logicielle aux tampons (pour le repli). */
enum { K_NONE = 0, K_READ = 1, K_WRITE = 2, K_DEPTH = 4, K_ACCEL = 8 };

static int proc_kind(int slot)
{
    switch (slot) {
    case PROC_Clear:
    case PROC_RenderTriangles: case PROC_RenderTriangleStrip: case PROC_RenderTriangleFan:
    case PROC_RenderQuads: case PROC_RenderQuadStrip: case PROC_RenderPolygon:
    case PROC_RenderPolygonPtr:
    case PROC_RenderPoints: case PROC_RenderLines: case PROC_RenderLineStrip:
    case PROC_RenderLineLoop: case PROC_RenderPointsPtr: case PROC_RenderLinesPtr:
        return K_ACCEL;
    case PROC_CopyTexSubImage:
    case PROC_Swap58: case PROC_Swap5c: case PROC_Swap60:
        return K_READ;
    case PROC_ReadPixels:                     /* peut lire GL_DEPTH_COMPONENT */
        return K_READ | K_DEPTH;
    case PROC_Accum:
        return K_READ | K_WRITE;
    case PROC_DrawPixels: case PROC_CopyPixels: case PROC_RenderBitmap:
    case PROC_RenderVertexArray:
    case PROC_Proc84: case PROC_Proc88: case PROC_Proc8c:
        return K_READ | K_WRITE | K_DEPTH;
    case PROC_Proc68: case PROC_Proc6c:
        /* glBeginQuery / glEndQuery (relevé v8) : ils ne lisent ni n'écrivent
           aucun tampon, et le GLDriver d'Apple ne les installe même pas. */
        return K_NONE;
    case PROC_ModifyTexSubImage: case PROC_GenerateTexMipmaps:
        return K_NONE | 0x100;            /* suivi de texture seulement (voir plus bas) */
    default:  /* Noop, Begin/EndPrimitiveBuffer, RenderVertexBuffer (vides chez Apple),
                 BufferSubData : n'accèdent pas au tampon de dessin */
        return K_NONE;
    }
}

static void *accel_proc(int slot)
{
    switch (slot) {
    case PROC_Clear:               return a_clear;
    case PROC_RenderTriangles:     return a_triangles;
    case PROC_RenderTriangleStrip: return a_strip;
    case PROC_RenderTriangleFan:   return a_fan;
    case PROC_RenderQuads:         return a_quads;
    case PROC_RenderQuadStrip:     return a_quadstrip;
    case PROC_RenderPolygon:       return a_polygon;
    case PROC_RenderPolygonPtr:    return a_polygon_ptr;
    case PROC_RenderLines:         return a_lines;
    case PROC_RenderLineStrip:     return a_linestrip;
    case PROC_RenderLineLoop:      return a_lineloop;
    case PROC_RenderLinesPtr:      return a_lines_ptr;
    case PROC_RenderPoints:        return a_points;
    case PROC_RenderPointsPtr:     return a_points_ptr;
    case PROC_Proc68:              return G.v8 ? (void *)q_begin : 0;
    case PROC_Proc6c:              return G.v8 ? (void *)q_end : 0;
    default:                       return 0;
    }
}

/* Emplacements que le plugin remplit même si le GLDriver d'Apple n'y a RIEN
 * posé : ce sont ceux où l'on n'a pas besoin de lui pour être exact. Les deux
 * procédures de requête sont dans ce cas (sa table les laisse nulles). */
static int proc_standalone(int slot)
{
    return slot == PROC_Proc68 || slot == PROC_Proc6c ||
           slot == PROC_RenderVertexArray || slot == PROC_RenderVertexBuffer;
}

/* CopyTexSubImage2D (ctx, tex, target, level, xoff, yoff, x, y, w, h) :
 * w,h viennent de la pile (9e et 10e, a[8] a[9] via le trampoline).
 * Origine GL en bas à gauche → origine hôte en haut à gauche. */
static int try_copy_tex(PCtx *p, unsigned long *a)
{
    void *drvtex = (void *)a[1];
    unsigned long target = a[2], level = a[3];
    unsigned long xoff = a[4], yoff = a[5];
    long sx = (long)a[6], sy = (long)a[7];
    unsigned long w = a[8], h = a[9];
    unsigned long hy, *c;
    PTex *t;
    int own = 0;                        /* cible = celle de la texture (a[2] = 0) */

    /* 24/09/2026, DOOM 3 (_currentRender, 5 copies par image, chacune un
       repli avec relecture) : GLEngine appelle ici avec a[2] = 0 et une
       disposition d'un mot plus longue — (ctx, tex, 0, niveau, xoff, yoff,
       zoff, x, y, w, h) : relevé sur les copies de bord (xoff 640, x 639,
       w 1, h 480). Avec a[2] = GL_TEXTURE_2D c'est la disposition d'origine
       (UT2004, 20/09). 27/09 (Colin McRae) : la même disposition sert aux
       textures RECTANGLE — la cible est alors celle de la texture. */
    if (target == 0) {
        target = 0x0DE1;
        own = 1;
        sx = (long)a[7]; sy = (long)a[8]; w = a[9]; h = a[10];
        if (a[6] != 0)
            return 0;                   /* zoff : face de cube ou 3D, à Apple */
        {
            PTex *t0 = find_tex(drvtex);
            if (t0 && tex_is_rect(t0) && G.rect)
                target = 0x84F5;
            else if (t0 && (tex_is_cube(t0) || tex_is_3d(t0)))
                return 0;               /* face de cube, 3D : à Apple (COPY_TEX 2D serait refusé) */
        }
    }
    (void)own;

    static unsigned long told, told_args;
    if (told_args < 4) {
        told_args++;
        gl_note("COPY_TEX args : %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n",
                a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
    }
#define COPYTEX_NO(why) do { if (told < 6) { told++; gl_note("COPY_TEX refuse (%s) : tex %p cible %lx niv %lu " \
        "dst %lu,%lu src %ld,%ld %lux%lu surf %lux%lu couleur %d\n", why, drvtex, target, level, xoff, yoff, \
        sx, sy, w, h, p->sw, p->sh, p->color); } return 0; } while (0)
    if (!G.pixops || (target != 0x0DE1 && !(target == 0x84F5 && G.rect)))
        COPYTEX_NO("pixops/cible");
    if (w == 0 || h == 0)
        return 1;
    if (p->color == SW_NEWER)
        COPYTEX_NO("couleur logicielle plus recente");
    if (!accel_ok(p) || !ensure_surface(p) || p->surf < 0)
        COPYTEX_NO("pas de surface hote");
    if (sx < 0 || sy < 0 ||
        (unsigned long)sx + w > p->sw || (unsigned long)sy + h > p->sh)
        COPYTEX_NO("hors surface");
    t = intern_tex(drvtex);
    if (!t)
        COPYTEX_NO("texture inconnue");
    if (tex_is_rect(t) != (target == 0x84F5) || (target == 0x84F5 && level != 0))
        COPYTEX_NO("cible de la texture");
    /* Destination d'une copie d'écran (_currentRender de DOOM 3, reflets
       d'UT2004) : ses niveaux invité ne sont jamais à jour, et souvent pas
       même lisibles (glTexImage2D(NULL)) — on crée des niveaux noirs sur
       l'hôte, la copie les écrase. */
    if (t->qtex < 0 || t->dirty) {
        upload_blank = 1;
        if (!texture_uploadable(t) || !upload_texture(p, t) || t->qtex < 0) {
            upload_blank = 0;
            COPYTEX_NO("texture non televersable");
        }
        upload_blank = 0;
    }
    /* I1 (relecture du 24/09) : l'empreinte calculée sous upload_blank ne
       porte pas les texels ; au dessin suivant elle différait et le niveau
       invité (noir) repartait par-dessus la copie hôte — les vitres de
       DOOM 3 (_currentRender) montraient du noir.
       P15 : le niveau de l'INVITÉ n'est pas mis à jour — le contenu à jour
       n'existe que sur l'hôte. Sans ce drapeau, l'éviction LRU (128
       emplacements) détruisait la texture, et le rechargement la remplissait
       avec l'ANCIEN contenu de l'invité : reflets et ombres périmés.
       Posé AVANT l'empreinte (Prey, 24/09) : tex_lv0_sig ne lit pas les
       texels d'une texture hôte seulement — ce niveau peut n'être même pas
       alloué jusqu'au bout — et le dessin suivant, qui voit le même
       drapeau, calcule donc la même empreinte. Si le reserve ci-dessous vide
       le flux et que la soumission est perdue, le vidage remet host_only à 0 :
       l'empreinte diffère au dessin suivant et la texture repart de
       l'invité, ce qui est juste (la texture hôte est perdue). */
    t->host_only = 1;
    t->copy_dst = 1;                    /* R5 */
    t->cp_frame = 0;                    /* tex_cp : le niveau existe sur l'hôte (27/09) */
    VD_BUMP();                          /* lot 2 */
    t->lv0_sig = tex_lv0_sig(t);
    hy = p->sh - (unsigned long)sy - h;
    c = reserve(p, QGPU_LEN_COPY_TEX);
    c[0] = QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX);
    c[1] = t->qtex;
    c[2] = target == 0x84F5 ? QGPU_TT_RECTANGLE : QGPU_TT_2D;
    c[3] = level;
    c[4] = xoff;
    c[5] = yoff;
    c[6] = 0;
    c[7] = (unsigned long)sx;
    c[8] = hy;
    c[9] = w;
    c[10] = h;
    t->dirty = 0;
    t->up_seq = G.sub_seq;              /* 3e passe : perte ciblée */
    G.n_copytex++;
    return 1;
}

/* État de glPixelStorei, lu dans le contexte de GLEngine (GC_PACK_* /
 * GC_UNPACK_*). Jusqu'au 07/10 ces mots étaient lus sur le contexte du
 * GLDriver (mauvaise base, voir les définitions) : d'où l'alignement « 4 quand
 * l'application a posé 1 » du 22/09, les zéros du 07/10 et le plantage de
 * try_draw_pixels dans la session bureau (pixels + 0x5d410000). Avec la bonne
 * base, ce sont les valeurs que l'application a posées (relevé gltest
 * pixsonde, docs/re/pixelstore.md) ; GLEngine refuse lui-même par
 * GL_INVALID_VALUE une longueur ou un décalage négatif et un alignement autre
 * que 1, 2, 4, 8.
 *
 * pixstore_read() n'est plus une garde mais une VÉRIFICATION DE COHÉRENCE :
 * hors de ce que GLEngine accepte (alignement hors {1,2,4,8}, longueur ou
 * décalage ≥ 2^24, négatif vu non signé), le dessin part en logiciel, le
 * compteur G.n_pixstore_bad (POMPPC_GL_STATS) monte et une note le dit (8 au
 * plus). Cela ne devrait plus jamais arriver : si cela arrive, la table
 * d'offsets est fausse pour ce GLEngine. */
typedef struct {
    unsigned long row_len, skip_rows, skip_px, align;
    unsigned char swap, lsb;
} PixStore;

static int pixstore_read(PCtx *p, int pack, PixStore *s, const char *who)
{
    static int said;
    const unsigned char *g = gctx_of(p);
    if (!g)
        return 0;
    if (pack) {
        s->row_len = GLD_U32(g, GC_PACK_ROW_LENGTH);
        s->skip_rows = GLD_U32(g, GC_PACK_SKIP_ROWS);
        s->skip_px = GLD_U32(g, GC_PACK_SKIP_PIXELS);
        s->align = GLD_U32(g, GC_PACK_ALIGNMENT);
        s->swap = GLD_U8(g, GC_PACK_SWAP_BYTES);
        s->lsb = GLD_U8(g, GC_PACK_LSB_FIRST);
    } else {
        s->row_len = GLD_U32(g, GC_UNPACK_ROW_LENGTH);
        s->skip_rows = GLD_U32(g, GC_UNPACK_SKIP_ROWS);
        s->skip_px = GLD_U32(g, GC_UNPACK_SKIP_PIXELS);
        s->align = GLD_U32(g, GC_UNPACK_ALIGNMENT);
        s->swap = GLD_U8(g, GC_UNPACK_SWAP_BYTES);
        s->lsb = GLD_U8(g, GC_UNPACK_LSB_FIRST);
    }
    if ((s->align == 1 || s->align == 2 || s->align == 4 || s->align == 8) &&
        s->row_len < 0x1000000UL && s->skip_rows < 0x1000000UL &&
        s->skip_px < 0x1000000UL && s->swap <= 1 && s->lsb <= 1)
        return 1;
    G.n_pixstore_bad++;
    if (said < 8) {
        said++;
        gl_note("glPixelStorei incohérent (%s, %s) : ROW_LENGTH %lx SKIP_ROWS %lx "
                "SKIP_PIXELS %lx ALIGNMENT %lx SWAP %x LSB %x : logiciel "
                "(table GC_%sPACK_* fausse pour ce GLEngine ?)\n",
                who, pack ? "PACK" : "UNPACK", s->row_len, s->skip_rows, s->skip_px,
                s->align, s->swap, s->lsb, pack ? "" : "UN");
    }
    return 0;
}

/* Pas d'une ligne de l'application, en octets, pour `px` éléments de `bpp`
 * octets (bpp 0 : bitmap, un bit par élément) : ROW_LENGTH s'il est posé,
 * arrondi à l'alignement. */
static unsigned long pixstore_stride(const PixStore *s, unsigned long w, unsigned long bpp)
{
    unsigned long px = s->row_len ? s->row_len : w;
    unsigned long b = bpp ? px * bpp : (px + 7UL) / 8UL;
    return (b + s->align - 1UL) & ~(s->align - 1UL);
}

/* ReadPixels (ctx, x, y, w, h, format, type, pixels) : 8 arguments, tous
 * dans r3–r10. Rectangle : RGBA/RGB octet, profondeur FLOAT, stencil octet.
 *
 * P1 — LE PAS DE DESTINATION EST CELUI DE L'APPLICATION : GL_PACK_ALIGNMENT,
 * GL_PACK_ROW_LENGTH et GL_PACK_SKIP_ROWS/PIXELS (pixstore_read, relevés le
 * 07/10). Avant, faute d'offsets, on écrivait serré et seulement quand le pas
 * serré était multiple de 4 (GL_RGB align 1 de SDL débordait de 3·(h−1)
 * octets du tampon de l'application, et le stencil était décalé) ; ces
 * restrictions sont levées. Restent au logiciel : ROW_LENGTH < w (lignes qui
 * se recouvrent) et PACK_SWAP_BYTES sur des flottants.
 */
static int try_read_pixels(PCtx *p, unsigned long *a)
{
    long x = (long)a[1], y = (long)a[2], w = (long)a[3], h = (long)a[4];
    unsigned long fmt = a[5], type = a[6];
    unsigned char *pixels = (unsigned char *)a[7];
    unsigned long hy, off, *c, row, col, bpp, rowb, pix;
    const unsigned long *src;
    PixStore ps;

    if (!G.pixops || !pixels)
        return 0;
    if (!accel_ok(p) || p->surf < 0)
        return 0;
    if (w <= 0 || h <= 0)
        return 1;
    if (x < 0 || y < 0 ||
        (unsigned long)x + (unsigned long)w > p->sw ||
        (unsigned long)y + (unsigned long)h > p->sh)
        return 0;
    if (!pixstore_read(p, 1, &ps, "ReadPixels"))
        return 0;
    if (ps.row_len && ps.row_len < (unsigned long)w)
        return 0;
    hy = p->sh - (unsigned long)y - (unsigned long)h;
    if (type == 0x1406 && fmt == 0x1902) {       /* GL_DEPTH_COMPONENT / FLOAT */
        const float *s;
        if (p->depth == SW_NEWER || ps.swap)
            return 0;
        rowb = pixstore_stride(&ps, (unsigned long)w, 4);
        pixels += ps.skip_rows * rowb + ps.skip_px * 4;
        if (!arena_alloc((unsigned long)w * (unsigned long)h * 4, &off))
            return 0;
        c = reserve(p, QGPU_LEN_SURF_XFER);
        c[0] = QGPU_CMD_HDR(QGPU_OP_DEPTH_READBACK, QGPU_LEN_SURF_XFER);
        c[1] = p->surf; c[2] = G.q.base + off; c[3] = (unsigned long)w * 4;
        c[4] = (unsigned long)x; c[5] = hy;
        c[6] = (unsigned long)w; c[7] = (unsigned long)h;
        G.n_readbacks++;
        G.n_pixread++;
        flush();
        drain_all();
        for (row = 0; row < (unsigned long)h; row++) {
            s = (const float *)(G.q.win + off +
                                ((unsigned long)h - 1 - row) * (unsigned long)w * 4);
            memcpy(pixels + row * rowb, s, (unsigned long)w * 4);
        }
        return 1;
    }
    if (type == 0x1401 && fmt == 0x1901) {       /* GL_STENCIL_INDEX / UBYTE */
        const unsigned long *s;
        unsigned char *d;
        if (!p->stencil || p->depth == SW_NEWER)
            return 0;
        rowb = pixstore_stride(&ps, (unsigned long)w, 1);
        pixels += ps.skip_rows * rowb + ps.skip_px;
        if (!arena_alloc((unsigned long)w * (unsigned long)h * 4, &off))
            return 0;
        c = reserve(p, QGPU_LEN_SURF_XFER);
        c[0] = QGPU_CMD_HDR(QGPU_OP_STENCIL_READBACK, QGPU_LEN_SURF_XFER);
        c[1] = p->surf; c[2] = G.q.base + off; c[3] = (unsigned long)w * 4;
        c[4] = (unsigned long)x; c[5] = hy;
        c[6] = (unsigned long)w; c[7] = (unsigned long)h;
        G.n_readbacks++;
        G.n_pixread++;
        flush();
        drain_all();
        for (row = 0; row < (unsigned long)h; row++) {
            s = (const unsigned long *)(G.q.win + off +
                                        ((unsigned long)h - 1 - row) * (unsigned long)w * 4);
            d = pixels + row * rowb;
            for (col = 0; col < (unsigned long)w; col++)
                d[col] = (unsigned char)s[col];
        }
        return 1;
    }
    if (p->color == SW_NEWER)
        return 0;
    if (type != 0x1401 || (fmt != 0x1908 && fmt != 0x1907))
        return 0;
    bpp = (fmt == 0x1907) ? 3UL : 4UL;
    rowb = pixstore_stride(&ps, (unsigned long)w, bpp);
    pixels += ps.skip_rows * rowb + ps.skip_px * bpp;
    if (!arena_alloc((unsigned long)w * (unsigned long)h * 4, &off))
        return 0;
    c = reserve(p, QGPU_LEN_SURF_XFER);
    c[0] = QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER);
    c[1] = p->surf;
    c[2] = G.q.base + off;
    c[3] = (unsigned long)w * 4;
    c[4] = (unsigned long)x;
    c[5] = hy;
    c[6] = (unsigned long)w;
    c[7] = (unsigned long)h;
    G.n_readbacks++;
    G.n_pixread++;
    flush();
    drain_all();
    src = (const unsigned long *)(G.q.win + off);
    for (row = 0; row < (unsigned long)h; row++) {
        const unsigned long *s = src + ((unsigned long)h - 1 - row) * (unsigned long)w;
        unsigned char *d = pixels + row * rowb;
        for (col = 0; col < (unsigned long)w; col++) {
            pix = s[col];
            d[0] = (unsigned char)(pix >> 16);
            d[1] = (unsigned char)(pix >> 8);
            d[2] = (unsigned char)pix;
            if (bpp == 4)
                d[3] = (unsigned char)(pix >> 24);
            d += bpp;
        }
    }
    return 1;
}

/* Texture 2D jetable (NEAREST, CLAMP_TO_EDGE) pour coller un rectangle
 * de pixels sur l'hôte. Identifiant hors de la table intern_tex : alloc_tex_id
 * n'évince que les PTex, le bit tex_used nous protège. */
static int pix_scratch(PCtx *p, unsigned long w, unsigned long h)
{
    unsigned long *c;
    if (w == 0 || h == 0 || w > QGPU_MAX_TEX_DIM || h > QGPU_MAX_TEX_DIM)
        return 0;
    if (G.pixtex < 0) {
        /* Finding 4 (relecture du 29/09) : alloc_tex_id et reserve() peuvent
           relâcher G.mu. G.pixtex n'est posé qu'une fois la place de sa
           création tenue ; si un autre fil l'a créée entre-temps, on rend
           l'identifiant et les mots réservés (rien n'a été écrit depuis). */
        const unsigned long words = QGPU_LEN_TEX_CREATE3 + 4 * QGPU_LEN_TEX_PARAM;
        long id = alloc_tex_id(p);
        if (id < 0)
            return 0;
        c = reserve(p, words);
        if (G.pixtex >= 0) {
            G.ncmd -= words;
            free_tex_id(id);
            return 1;
        }
        G.pixtex = id;
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_CREATE3, QGPU_LEN_TEX_CREATE3);
        c[1] = G.pixtex;
        c[2] = QGPU_TT_2D;
        c += QGPU_LEN_TEX_CREATE3;
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_PARAM, QGPU_LEN_TEX_PARAM);
        c[1] = G.pixtex; c[2] = QGPU_TP_MIN_FILTER; c[3] = 0x2600; /* GL_NEAREST */
        c += QGPU_LEN_TEX_PARAM;
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_PARAM, QGPU_LEN_TEX_PARAM);
        c[1] = G.pixtex; c[2] = QGPU_TP_MAG_FILTER; c[3] = 0x2600;
        c += QGPU_LEN_TEX_PARAM;
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_PARAM, QGPU_LEN_TEX_PARAM);
        c[1] = G.pixtex; c[2] = QGPU_TP_WRAP_S; c[3] = 0x812F; /* CLAMP_TO_EDGE */
        c += QGPU_LEN_TEX_PARAM;
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_PARAM, QGPU_LEN_TEX_PARAM);
        c[1] = G.pixtex; c[2] = QGPU_TP_WRAP_T; c[3] = 0x812F;
        G.pixtex_w = G.pixtex_h = 0;
    }
    return 1;
}

/* Doubles f1..f6 saved by the trampoline at a[12] (FBASE). Bitmap
 * receives xorig/yorig there; integer args stay in r3–r10. */
static float tramp_f(const unsigned long *a, int n)
{
    union { unsigned long w[2]; double d; } u;
    u.w[0] = a[12 + 2 * n];
    u.w[1] = a[13 + 2 * n];
    return (float)u.d;
}

/* Unset bitmap bits must not write. Force GL_GREATER 0 for this draw;
 * the next send_state restores the application's alpha test. */
static void pix_punch_zero(PCtx *p)
{
    unsigned long *c = reserve(p, 3 * QGPU_LEN_SET_STATE);
    c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
    c[1] = QGPU_SK_ALPHA_TEST;
    c[2] = 1;
    p->st[QGPU_SK_ALPHA_TEST] = 1;
    p->st_dirty = 1;                    /* lot 4 : le prochain send_state recalcule */
    p->stp_valid = 0;
    p->stp_gen++;
    c += QGPU_LEN_SET_STATE;
    c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
    c[1] = QGPU_SK_ALPHA_FUNC;
    c[2] = 0x0204;                      /* GL_GREATER */
    p->st[QGPU_SK_ALPHA_FUNC] = 0x0204;
    c += QGPU_LEN_SET_STATE;
    c[0] = QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE);
    c[1] = QGPU_SK_ALPHA_REF;
    c[2] = 0;
    p->st[QGPU_SK_ALPHA_REF] = 0;
}

/* Facteurs de glPixelZoom (GS_PIXEL_ZOOM_X/Y). Rend 0 si l'un n'est pas un
 * flottant raisonnable (NaN, infini, |z| ≥ 2^16) : l'appel part alors chez
 * Apple, qui sait ce qu'il en fait. */
static int pix_zoom(PCtx *p, float *zx, float *zy)
{
    const unsigned char *g = gls(p);
    float x, y;
    if (!g)
        return 0;
    x = GLD_F32(g, GS_PIXEL_ZOOM_X);
    y = GLD_F32(g, GS_PIXEL_ZOOM_Y);
    if (!(x > -65536.0f && x < 65536.0f && y > -65536.0f && y < 65536.0f))
        return 0;
    *zx = x;
    *zy = y;
    {
        /* Trace (POMPPC_GL_NOTE) des quatre premiers zooms autres que 1 vus
           par le processus : de quoi relire, dans l'invité, le zoom d'une
           application (iTunes Artwork, docs/re/pixelzoom.md). */
        static int said;
        if ((x != 1.0f || y != 1.0f) && said < 4) {
            said++;
            gl_note("glPixelZoom(%g, %g) honoré par le quad de pixels\n", (double)x, (double)y);
        }
    }
    return 1;
}

/* Quad fenêtre : a[1] est le sommet interne déjà transformé (V_X/V_Y pixels,
 * origine en bas). GLEngine le remplit dans _glDrawPixels_Exec (gctx+0x2e0
 * × viewport → r26). REPLACE, pas le texenv de l'appli.
 * punch : test alpha GREATER 0 (bits à 0 de glBitmap).
 *
 * zx, zy : glPixelZoom (1, 1 pour glBitmap, qui ne se zoome pas).
 * [B] OpenGL 1.4 § 3.6.4, p. 106 (Conversion to Fragments) : le groupe (n, m)
 * de l'image (m = rang de ligne depuis la PREMIÈRE ligne transmise) couvre le
 * rectangle de coins (xrp + zx·n, yrp + zy·m) et (xrp + zx·(n+1), yrp + zy·(m+1))
 * (« either zx or zy may be negative ») ; « any fragments whose centers lie
 * inside of this rectangle (or on its bottom or left boundaries) are
 * produced ». § 4.3.3, p. 186 : CopyPixels écrit « just as if DrawPixels had
 * been given width and height », zoom compris. Un zoom négatif
 * ne retourne donc pas l'image sur place : il la pose de l'autre côté de la
 * position raster (zy = −1 : de yr − h à yr, première ligne en haut). Le quad
 * va de (xr, yr) à (xr + zx·w, yr + zy·h), la texture (NEAREST) l'épouse : la
 * première ligne GL reste au bord yr, la première colonne au bord xr.
 * [C] Le rendu d'Apple donne la même image, à l'octet, pour les zooms
 * entiers des deux signes (gltest pixzoom, 05/12, docs/re/pixelzoom.md). Un
 * zoom fractionnaire peut poser un centre de pixel EXACTEMENT sur un bord de
 * groupe (position raster entière, zoom multiple de 0,5). La spécification
 * range ce centre dans le groupe dont c'est le bord bas ou gauche ; ni Apple
 * ni le quad ne le font : Apple prend le coin du pixel (zoom positif), le quad
 * suit la règle de remplissage et l'arrondi NEAREST du GPU de l'hôte. Le quad
 * diffère d'Apple sur 9 pixels sur 24 pour (1,5 ; 0,5) et 1 sur 3 pour
 * (0,5 ; −0,5) (bench/zoom-0512/specmodel.py). Pas d'application connue
 * concernée. [F] Ce que ferait la carte d'un vrai G4 n'est pas mesuré ;
 * tranché par : gltest pixzoom sur une machine réelle.
 * Le quad est émis dans le sens trigonométrique de la fenêtre quel que soit le
 * signe des facteurs (un seul facteur négatif retournerait son sens).
 *
 * copied : la texture vient de COPY_TEX (glCopyPixels). Contrat du projet
 * (qgpu_proto.h, COPY_TEX, « comme glCopyTexSubImage ») : la PREMIÈRE ligne GL
 * de la source (le bas) est la ligne 0 de la texture, t = 0 ; un envoi de l'invité
 * (DrawPixels, Bitmap) pose au contraire la DERNIÈRE ligne en tête, t = 1
 * pour la première. Jusqu'au 05/12 la copie prenait l'orientation de l'envoi :
 * glCopyPixels sortait retourné de haut en bas, avec ou sans zoom (gltest
 * pixzoom, cas « copie »). */
static int pix_quad(PCtx *p, const unsigned char *vtx, unsigned long w, unsigned long h,
                    int punch, float zx, float zy, int copied)
{
    TexInfo ti;
    PTex fake;
    Batch b;
    unsigned char v[4][GLD_VERTEX_SIZE];
    const unsigned char *pv[3];
    float x, y, z;
    int i;

    if (!vtx || !accel_ok(p) || !ensure_surface(p) || G.pixtex < 0)
        return 0;
    x = GLD_F32(vtx, V_X);
    y = GLD_F32(vtx, V_Y);
    z = GLD_F32(vtx, V_Z);
    if (!(x > -1e6f && x < 1e6f && y > -1e6f && y < 1e6f))
        return 0;
    memset(&ti, 0, sizeof(ti));
    memset(&fake, 0, sizeof(fake));
    fake.qtex = G.pixtex;
    ti.u[0].t = &fake;
    ti.u[0].env_mode = 0x1E01;          /* GL_REPLACE */
    ti.u[0].combine = QGPU_COMBINE_DEFAULT;
    ti.u[0].combine_src = QGPU_COMBINE_SRC_DEFAULT;
    begin_common(p, &b, &ti);
    if (punch)
        pix_punch_zero(p);
    b.kind = RK_TRI_TEX;
    b.ptatt = 0;
    memset(v, 0, sizeof(v));
    for (i = 0; i < 4; i++) {
        float s = (i == 1 || i == 2) ? 1.0f : 0.0f;
        float t = ((i == 0 || i == 1) != !!copied) ? 1.0f : 0.0f; /* bord yr = 1re ligne GL */
        GLD_F32(v[i], V_X) = x + (s ? zx * (float)w : 0.0f);
        GLD_F32(v[i], V_Y) = y + ((i >= 2) ? zy * (float)h : 0.0f);
        GLD_F32(v[i], V_Z) = z;
        GLD_F32(v[i], V_COLOR) = 1.0f;
        GLD_F32(v[i], V_COLOR + 4) = 1.0f;
        GLD_F32(v[i], V_COLOR + 8) = 1.0f;
        GLD_F32(v[i], V_COLOR + 12) = 1.0f;
        GLD_F32(v[i], V_FOG) = 1.0f;
        GLD_F32(v[i], V_TEX0) = s;
        GLD_F32(v[i], V_TEX0 + 4) = t;
        GLD_F32(v[i], V_TEX0 + 12) = 1.0f;
    }
    if ((zx < 0.0f) != (zy < 0.0f)) {   /* un seul facteur négatif : sens rétabli */
        pv[0] = v[0]; pv[1] = v[2]; pv[2] = v[1];
        prim(&b, 3, pv, v[0]);
        pv[0] = v[0]; pv[1] = v[3]; pv[2] = v[2];
        prim(&b, 3, pv, v[0]);
    } else {
        pv[0] = v[0]; pv[1] = v[1]; pv[2] = v[2];
        prim(&b, 3, pv, v[0]);
        pv[0] = v[0]; pv[1] = v[2]; pv[2] = v[3];
        prim(&b, 3, pv, v[0]);
    }
    close_run();
    p->color = HOST_NEWER;
    if (writes_depth(p))
        p->depth = HOST_NEWER;
    return 1;
}

/* Raster pos → pixel rectangle fully on the surface (and inside the scissor). */
static int pix_dest(PCtx *p, const unsigned char *vtx, unsigned long w, unsigned long h,
                    unsigned long *dx, unsigned long *dy)
{
    float fx, fy;
    long x, y;
    unsigned char *g;

    if (!vtx)
        return 0;
    fx = GLD_F32(vtx, V_X);
    fy = GLD_F32(vtx, V_Y);
    if (!(fx > -1e6f && fx < 1e6f && fy > -1e6f && fy < 1e6f))
        return 0;
    x = (long)fx;
    y = (long)fy;
    if (x < 0 || y < 0)
        return 0;
    if ((unsigned long)x + w > p->sw || (unsigned long)y + h > p->sh)
        return 0;
    g = gls(p);
    if (GLD_U8(g, GS_SCISSOR)) {
        long sx = I32(g, GS_SCISSOR_RECT), sy = I32(g, GS_SCISSOR_RECT + 4);
        long sw = I32(g, GS_SCISSOR_RECT + 8), sh = I32(g, GS_SCISSOR_RECT + 12);
        if (x < sx || y < sy || x + (long)w > sx + sw || y + (long)h > sy + sh)
            return 0;
    }
    *dx = (unsigned long)x;
    *dy = (unsigned long)y;
    return 1;
}

/* Host blit of depth or stencil. Readback then upload in one stream so
 * overlapping source/dest stay correct. Protocol y is top-left. */
static int copy_ds_rect(PCtx *p, unsigned long sx, unsigned long sy,
                        unsigned long dx, unsigned long dy,
                        unsigned long w, unsigned long h, int sten)
{
    unsigned long off, *c;
    unsigned long shy = p->sh - sy - h, dhy = p->sh - dy - h;

    if (!arena_alloc(w * h * 4, &off))
        return 0;
    c = reserve(p, QGPU_LEN_SURF_XFER);
    c[0] = QGPU_CMD_HDR(sten ? QGPU_OP_STENCIL_READBACK : QGPU_OP_DEPTH_READBACK,
                        QGPU_LEN_SURF_XFER);
    c[1] = p->surf; c[2] = G.q.base + off; c[3] = w * 4;
    c[4] = sx; c[5] = shy; c[6] = w; c[7] = h;
    c = reserve(p, QGPU_LEN_SURF_XFER);
    c[0] = QGPU_CMD_HDR(sten ? QGPU_OP_STENCIL_UPLOAD : QGPU_OP_DEPTH_UPLOAD,
                        QGPU_LEN_SURF_XFER);
    c[1] = p->surf; c[2] = G.q.base + off; c[3] = w * 4;
    c[4] = dx; c[5] = dhy; c[6] = w; c[7] = h;
    G.n_readbacks++;
    G.n_uploads++;
    return 1;
}

/* DrawPixels DEPTH_COMPONENT FLOAT or STENCIL_INDEX UNSIGNED_BYTE.
 * DEPTH_UPLOAD writes with GL_ALWAYS: only when the app's depth test is
 * off or ALWAYS, otherwise Apple. Same idea for stencil. */
static int try_draw_ds(PCtx *p, unsigned long *a)
{
    const unsigned char *vtx = (const unsigned char *)a[1];
    unsigned long w = a[2], h = a[3], fmt = a[4], type = a[5];
    const unsigned char *pixels = (const unsigned char *)a[6];
    unsigned long dx, dy, dhy, off, *c, x, y, row_px, skip_rows, skip_px, rowb;
    unsigned char *g;
    PixStore ps;

    if (fmt != 0x1902 && fmt != 0x1901)
        return 0;
    if (fmt == 0x1902 && type != 0x1406)
        return 0;
    if (fmt == 0x1901 && type != 0x1401)
        return 0;
    if (!G.pixops || !G.v10)
        return 0;
    if (w == 0 || h == 0)
        return 1;
    if (!pixels || !vtx)
        return 0;
    if (!pixstore_read(p, 0, &ps, "DrawPixels profondeur/stencil"))
        return 0;
    /* glPixelZoom : DEPTH_UPLOAD / STENCIL_UPLOAD écrivent un rectangle entier,
       sans mise à l'échelle ; un zoom autre que (1, 1) part chez Apple (jamais
       vu dans un jeu ; il faudrait au protocole un envoi zoomé). */
    {
        float zx, zy;
        if (!pix_zoom(p, &zx, &zy) || zx != 1.0f || zy != 1.0f)
            return 0;
    }
    if (fmt == 0x1902 && ps.swap)       /* flottants à retourner : rare, logiciel */
        return 0;
    if (!accel_ok(p) || !ensure_surface(p) || p->surf < 0)
        return 0;
    g = gls(p);
    if (fmt == 0x1902) {
        if (!GLD_U8(g, GS_DEPTH_MASK))
            return 1;
        if (GLD_U8(g, GS_DEPTH_TEST) && U16(g, GS_DEPTH_FUNC) != 0x0207)
            return 0;
        if (p->depth == SW_NEWER)
            sync_to_host(p, 0, 1);
    } else {
        unsigned long wmask;
        if (!p->stencil)
            return 0;
        wmask = GLD_U32(g, GS_STENCIL_WMASK) & 0xFF;
        if (wmask == 0)
            return 1;
        if (wmask != 0xFF)
            return 0;
        if (stencil_active(p) && U16(g, GS_STENCIL_FUNC) != 0x0207)
            return 0;
        if (p->depth == SW_NEWER)
            sync_to_host(p, 0, 1);
    }
    /* Finding 8 (29/09) et P2 : le pas de la source est celui de
       l'application (ALIGNMENT, ROW_LENGTH, SKIP_*), lu depuis le 07/10 à la
       bonne base (pixstore_read) ; la restriction aux lignes serrées
       multiples de 4, qui couvrait la mauvaise base, est levée. */
    if (!pix_dest(p, vtx, w, h, &dx, &dy))
        return 0;
    row_px = ps.row_len ? ps.row_len : w;
    if (row_px < w)                     /* l'appli décrit moins large que le rectangle */
        return 0;
    skip_rows = ps.skip_rows;
    skip_px = ps.skip_px;
    rowb = pixstore_stride(&ps, w, fmt == 0x1902 ? 4UL : 1UL);
    if (rowb == 0)
        return 0;
    if (!arena_alloc(w * h * 4, &off))
        return 0;
    dhy = p->sh - dy - h;
    if (fmt == 0x1902) {
        for (y = 0; y < h; y++) {
            const unsigned char *s = pixels + (skip_rows + (h - 1 - y)) * rowb + skip_px * 4;
            memcpy(G.q.win + off + y * w * 4, s, w * 4);
        }
        c = reserve(p, QGPU_LEN_SURF_XFER);
        c[0] = QGPU_CMD_HDR(QGPU_OP_DEPTH_UPLOAD, QGPU_LEN_SURF_XFER);
        c[1] = p->surf; c[2] = G.q.base + off; c[3] = w * 4;
        c[4] = dx; c[5] = dhy; c[6] = w; c[7] = h;
        G.n_uploads++;
        p->depth = HOST_NEWER;
    } else {
        for (y = 0; y < h; y++) {
            const unsigned char *s = pixels + (skip_rows + (h - 1 - y)) * rowb + skip_px;
            unsigned long *d = (unsigned long *)(G.q.win + off + y * w * 4);
            for (x = 0; x < w; x++)
                d[x] = s[x];
        }
        c = reserve(p, QGPU_LEN_SURF_XFER);
        c[0] = QGPU_CMD_HDR(QGPU_OP_STENCIL_UPLOAD, QGPU_LEN_SURF_XFER);
        c[1] = p->surf; c[2] = G.q.base + off; c[3] = w * 4;
        c[4] = dx; c[5] = dhy; c[6] = w; c[7] = h;
        G.n_uploads++;
        p->sten_used = 1;
        p->depth = HOST_NEWER;
    }
    G.n_pixdraw++;
    return 1;
}

/* DrawPixels (ctx, sommet-fenêtre, w, h, format, type, pixels, 0).
 * Le sommet est r4 : _glDrawPixels_Exec y écrit x/y/z fenêtre avant l'appel. */
static int try_draw_pixels(PCtx *p, unsigned long *a)
{
    const unsigned char *vtx = (const unsigned char *)a[1];
    unsigned long w = a[2], h = a[3], fmt = a[4], type = a[5];
    const unsigned char *pixels = (const unsigned char *)a[6];
    unsigned long bpp, rowb, srcrow, row_px, skip_rows, skip_px, off, *c, y;
    unsigned char *dst;
    float zx, zy;
    PixStore ps;

    if (try_draw_ds(p, a))
        return 1;
    if (!G.pixops || !G.v10)
        return 0;
    if (w == 0 || h == 0)
        return 1;
    if (!pixels || !vtx)
        return 0;
    if (type != 0x1401 || (fmt != 0x1908 && fmt != 0x1907))
        return 0;
    if (!pixstore_read(p, 0, &ps, "DrawPixels couleur"))
        return 0;
    /* 05/12 : glPixelZoom était ignoré — le message d'iTunes Artwork,
       glPixelZoom(1, −1) [C] (désassemblage du module, docs/re/pixelzoom.md),
       sortait à l'envers. */
    if (!pix_zoom(p, &zx, &zy))
        return 0;
    if (zx == 0.0f || zy == 0.0f)       /* rectangle vide ; [C] Apple ne dessine rien (pixzoom M) */
        return 1;
    if (p->color == SW_NEWER || !accel_ok(p) || !ensure_surface(p))
        return 0;
    if (!pix_scratch(p, w, h))
        return 0;
    bpp = (fmt == 0x1907) ? 3UL : 4UL;
    /* P2 — LA SOURCE A LE PAS DE L'APPLICATION, PAS LE NÔTRE :
       GL_UNPACK_ALIGNMENT / ROW_LENGTH / SKIP_* le fixent (pixstore_read).
       Le 22/09 (scène drawpack) l'alignement lu valait 4 quand l'application
       avait posé 1 : la base était fausse (contexte du GLDriver au lieu de
       celui de GLEngine), corrigé le 07/10 ; la restriction aux lignes
       serrées multiples de 4 qui couvrait ce défaut est levée. Le pas de
       DESTINATION, lui, est à nous : c'est l'arène. */
    row_px = ps.row_len ? ps.row_len : w;
    if (row_px < w)
        return 0;
    skip_rows = ps.skip_rows;
    skip_px = ps.skip_px;
    srcrow = pixstore_stride(&ps, w, bpp);
    if (srcrow == 0)
        return 0;
    rowb = (w * bpp + 3UL) & ~3UL;      /* destination : l'arène */
    if (!arena_alloc(h * rowb, &off))
        return 0;
    dst = G.q.win + off;
    /* Première ligne GL = bas de l'image → haut de la texture hôte. */
    for (y = 0; y < h; y++) {
        const unsigned char *s = pixels + (skip_rows + (h - 1 - y)) * srcrow
                                 + skip_px * bpp;
        memcpy(dst + y * rowb, s, w * bpp);
    }
    c = reserve(p, QGPU_LEN_TEX_IMAGE3);
    c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE3, QGPU_LEN_TEX_IMAGE3);
    c[1] = G.pixtex; c[2] = QGPU_TT_2D; c[3] = 0;
    c[4] = w; c[5] = h; c[6] = 1;
    c[7] = fmt; c[8] = fmt; c[9] = type;
    c[10] = G.q.base + off; c[11] = rowb; c[12] = 0;
    G.n_texuploads++;
    /* Finding 10 (relecture du 29/09) : try_copy_pixels réutilise la base
       sur la seule taille, sans la respécifier — une base GL_RGB y donnait
       un alpha à 1 après COPY_TEX. Seule une base RGBA est réutilisable. */
    G.pixtex_w = fmt == 0x1908 ? w : 0;
    G.pixtex_h = fmt == 0x1908 ? h : 0;
    if (!pix_quad(p, vtx, w, h, 0, zx, zy, 0))
        return 0;
    G.n_pixdraw++;
    return 1;
}

/* CopyPixels (ctx, sommet-fenêtre, x, y, w, h, type). COLOR, DEPTH, STENCIL. */
static int try_copy_pixels(PCtx *p, unsigned long *a)
{
    const unsigned char *vtx = (const unsigned char *)a[1];
    long sx = (long)a[2], sy = (long)a[3];
    unsigned long w = a[4], h = a[5], kind = a[6];
    unsigned long hy, off, *c, dx, dy;
    unsigned char *g;
    float zx, zy;

    if (!G.pixops || !G.v10)
        return 0;
    if (w == 0 || h == 0)
        return 1;
    if (!vtx)
        return 0;
    /* glPixelZoom s'applique aussi à glCopyPixels ([B] OpenGL 1.4 § 4.3.3, p. 186) */
    if (!pix_zoom(p, &zx, &zy))
        return 0;
    if (kind == 0x1801 || kind == 0x1802) {     /* GL_DEPTH / GL_STENCIL */
        int sten = (kind == 0x1802);
        if (zx != 1.0f || zy != 1.0f)   /* copie entière seulement : Apple */
            return 0;
        if (!accel_ok(p) || !ensure_surface(p) || p->surf < 0)
            return 0;
        if (sx < 0 || sy < 0 ||
            (unsigned long)sx + w > p->sw || (unsigned long)sy + h > p->sh)
            return 0;
        if (p->depth == SW_NEWER)
            return 0;
        g = gls(p);
        if (sten) {
            unsigned long wmask;
            if (!p->stencil)
                return 0;
            wmask = GLD_U32(g, GS_STENCIL_WMASK) & 0xFF;
            if (wmask == 0)
                return 1;
            if (wmask != 0xFF)
                return 0;
            if (stencil_active(p) && U16(g, GS_STENCIL_FUNC) != 0x0207)
                return 0;
        } else {
            if (!GLD_U8(g, GS_DEPTH_MASK))
                return 1;
            if (GLD_U8(g, GS_DEPTH_TEST) && U16(g, GS_DEPTH_FUNC) != 0x0207)
                return 0;
        }
        if (!pix_dest(p, vtx, w, h, &dx, &dy))
            return 0;
        if (!copy_ds_rect(p, (unsigned long)sx, (unsigned long)sy, dx, dy, w, h, sten))
            return 0;
        p->depth = HOST_NEWER;
        if (sten)
            p->sten_used = 1;
        G.n_pixdraw++;
        return 1;
    }
    if (kind != 0x1800)                 /* GL_COLOR */
        return 0;
    if (zx == 0.0f || zy == 0.0f)       /* rectangle vide ; [C] Apple ne dessine rien (pixzoom M) */
        return 1;
    if (p->color == SW_NEWER || !accel_ok(p) || !ensure_surface(p) || p->surf < 0)
        return 0;
    if (sx < 0 || sy < 0 ||
        (unsigned long)sx + w > p->sw || (unsigned long)sy + h > p->sh)
        return 0;
    if (!pix_scratch(p, w, h))
        return 0;
    /* Niveau existant : une image noire suffit, COPY_TEX l'écrase. */
    if (G.pixtex_w != w || G.pixtex_h != h) {
        if (!arena_alloc(w * h * 4, &off))
            return 0;
        memset(G.q.win + off, 0, w * h * 4);
        c = reserve(p, QGPU_LEN_TEX_IMAGE3);
        c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE3, QGPU_LEN_TEX_IMAGE3);
        c[1] = G.pixtex; c[2] = QGPU_TT_2D; c[3] = 0;
        c[4] = w; c[5] = h; c[6] = 1;
        c[7] = 0x1908; c[8] = 0x1908; c[9] = 0x1401;
        c[10] = G.q.base + off; c[11] = w * 4; c[12] = 0;
        G.n_texuploads++;
        G.pixtex_w = w;
        G.pixtex_h = h;
    }
    hy = p->sh - (unsigned long)sy - h;
    c = reserve(p, QGPU_LEN_COPY_TEX);
    c[0] = QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX);
    c[1] = G.pixtex;
    c[2] = QGPU_TT_2D;
    c[3] = 0;
    c[4] = 0;
    c[5] = 0;
    c[6] = 0;
    c[7] = (unsigned long)sx;
    c[8] = hy;
    c[9] = w;
    c[10] = h;
    G.n_copytex++;
    if (!pix_quad(p, vtx, w, h, 0, zx, zy, 1))
        return 0;
    G.n_pixdraw++;
    return 1;
}

/* RenderBitmap (ctx, sommet-fenêtre, w, h, bits) + f1/f2 = xorig/yorig.
 * _glBitmap_Exec remplit le sommet comme DrawPixels, passe xorig/yorig
 * en flottants, et ajoute xmove/ymove à gctx+0x2e0 APRÈS le retour :
 * consommer l'appel n'empêche pas l'avance de la position raster.
 * Bits à 1 → fragment de la couleur raster ; bits à 0 → rien. */
static int try_bitmap(PCtx *p, unsigned long *a)
{
    const unsigned char *vtx = (const unsigned char *)a[1];
    unsigned long w = a[2], h = a[3];
    const unsigned char *bits = (const unsigned char *)a[6];
    unsigned char vtx2[GLD_VERTEX_SIZE];
    unsigned long row_px, skip_rows, skip_px, rowb, off, x, y, *c;
    unsigned char *dst, lsb, cr, cg, cb, ca;
    const unsigned char *gc;
    float xorig, yorig;
    PixStore ps;

    if (!G.pixops || !G.v10)
        return 0;
    if (w == 0 || h == 0)
        return 1;
    if (!vtx)
        return 0;
    if (!bits)
        return 1;
    /* Finding 8 (29/09) : l'alignement lu valait 4 quand l'appli avait posé
       1 (police GLUT : glyphes de 8 px, un octet par ligne) — mauvaise base,
       corrigée le 07/10 (pixstore_read) ; la restriction aux lignes de 4
       octets est levée. */
    if (!pixstore_read(p, 0, &ps, "Bitmap"))
        return 0;
    gc = gctx_of(p);
    if (p->color == SW_NEWER || !accel_ok(p) || !ensure_surface(p))
        return 0;
    if (!pix_scratch(p, w, h))
        return 0;

    row_px = ps.row_len ? ps.row_len : w;
    skip_rows = ps.skip_rows;
    skip_px = ps.skip_px;
    lsb = ps.lsb;
    rowb = pixstore_stride(&ps, w, 0);
    if (rowb == 0)
        return 0;

    xorig = tramp_f(a, 0);
    yorig = tramp_f(a, 1);
    memcpy(vtx2, vtx, GLD_VERTEX_SIZE);
    GLD_F32(vtx2, V_X) = GLD_F32(vtx, V_X) - xorig;
    GLD_F32(vtx2, V_Y) = GLD_F32(vtx, V_Y) - yorig;
    /* Color is captured at RasterPos into the vertex at gctx+0x4858−0x200,
     * not into the Bitmap scratch at 0x4854. Current glColor is gctx+0x2a0. */
    {
        unsigned long rp = GLD_U32(gc, 0x4858);
        const float *rgba = (rp >= 0x200)
            ? (const float *)((const unsigned char *)(rp - 0x200) + V_COLOR)
            : (const float *)(gc + 0x2a0);
        cr = (unsigned char)to_u8(rgba[0]);
        cg = (unsigned char)to_u8(rgba[1]);
        cb = (unsigned char)to_u8(rgba[2]);
        ca = (unsigned char)to_u8(rgba[3]);
    }

    if (!arena_alloc(w * h * 4, &off))
        return 0;
    dst = G.q.win + off;
    /* First GL row = bottom of bitmap → top of host texture. */
    for (y = 0; y < h; y++) {
        const unsigned char *src = bits + (skip_rows + (h - 1 - y)) * rowb;
        unsigned char *row = dst + y * w * 4;
        for (x = 0; x < w; x++) {
            unsigned long bi = skip_px + x;
            unsigned char byte = src[bi / 8];
            unsigned long bp = lsb ? (bi & 7) : (7 - (bi & 7));
            int on = (byte >> bp) & 1;
            row[x * 4 + 0] = cr;
            row[x * 4 + 1] = cg;
            row[x * 4 + 2] = cb;
            row[x * 4 + 3] = on ? ca : 0;
        }
    }
    c = reserve(p, QGPU_LEN_TEX_IMAGE3);
    c[0] = QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE3, QGPU_LEN_TEX_IMAGE3);
    c[1] = G.pixtex; c[2] = QGPU_TT_2D; c[3] = 0;
    c[4] = w; c[5] = h; c[6] = 1;
    c[7] = 0x1908; c[8] = 0x1908; c[9] = 0x1401;
    c[10] = G.q.base + off; c[11] = w * 4; c[12] = 0;
    G.n_texuploads++;
    G.pixtex_w = w;
    G.pixtex_h = h;
    if (!pix_quad(p, vtx2, w, h, 1, 1.0f, 1.0f, 0))   /* glBitmap : pas de zoom */
        return 0;
    G.n_pixdraw++;
    return 1;
}

/* Appelé par les trampolines de procédures : synchronise puis rend la cible. */
void *pomppc_proc_pre(int slot, unsigned long *a)
{
    PCtx *p;
    void *target;
    int kind = proc_kind(slot);
    int present;                        /* 05/12 : cet appel montre l'image */

    pthread_mutex_lock(&G.mu);
    p = find_ctx((void *)a[0]);
    if (!p) {
        /* P7 — il y avait ici un abort(). Un pilote graphique ne tue JAMAIS le
           processus de son application : le cas se produisait vraiment, parce
           que pomppc_context_destroyed libérait la PCtx sans désinstaller les
           trampolines (c'est corrigé plus bas, mais le filet reste). On rend
           une cible inerte : le trampoline y saute, elle rend 0 — ce qui
           convient aux deux formes de procédure, celles qui ne rendent rien et
           celles où 0 veut dire « non pris en charge ». */
        static unsigned n_lost;
        pthread_mutex_unlock(&G.mu);
        if (n_lost++ < 4)
            fprintf(stderr, "POMPPC GL: proc %s for an unknown context %08lx, "
                    "call dropped\n", pomppc_proc_name(slot), a[0]);
        pomppc_log("POMPPC: procédure %s pour un contexte inconnu %08lx : appel jeté\n",
                   pomppc_proc_name(slot), a[0]);
        return (void *)proc_dead;
    }
    target = p->real[slot];
    /* Vidage autonome (outil, POMPPC_GL_DUMP_TRIGGER) : relecture des textures
       et surfaces hôte dès la PREMIÈRE procédure après le déclenchement, pas
       à l'échange suivant — DOOM 3 (27/09) copie dans sa texture 491 (COPY_TEX,
       n'existe que sur l'hôte) avant l'échange : le rejeu ne l'avait pas
       encore créée (BAD_ARG). */
    if (G.dump_rb_pending && G.state > 0 && !p->broken && p->qctx >= 0)
        dump_readback_textures(p);
    /* Apple's RenderVertexArray can be only `li r3,0; blr`: a refusal,
       not a software draw. Synchronizing color/depth for that probe makes
       every indexed draw read back the surface, then upload it again in
       geom_begin. Check the actual PPC instructions rather than assume all
       OS revisions have the same implementation. Keep an A/B override. */
    if (slot == PROC_RenderVertexArray && target) {
        const unsigned long *code = (const unsigned long *)target;
        static int force_sync = -1;
        if (force_sync < 0)
            force_sync = getenv("POMPPC_GL_ARRAY_STUB_SYNC") != NULL;
        if (!force_sync && code[0] == 0x38600000UL && code[1] == 0x4e800020UL)
            kind = K_NONE;
    }
    /* Une image = un échange (0x60). Les vidages 0x58/0x5c (glFlush, glFinish)
       n'en sont pas : Marble Blast en fait un par image, et les compter doublait
       le débit affiché (vu en vrai). */
    /* 05/12 : économiseur d'écran blanc (Flurry, iTunes Artwork).
       Un contexte à tampon UNIQUE n'échange jamais : l'image se montre au
       glFlush / glFinish (0x58 / 0x5c). Sous Quartz Extreme, sa fenêtre est
       liée en surface accélérée (pomppc_qe_attach) et sa texture d'export
       n'était mise à jour qu'à l'échange 0x60 : le WindowServer composait le
       fond de la surface, blanc, à chaque passe. Ici, le vidage d'un tel
       contexte présente comme un échange — un double tampon garde sa règle
       (Marble Blast fait un glFinish par image : il n'en présenterait pas
       deux). Pas de surftex_swapped : le tampon unique ne change pas, son
       contenu persiste (Flurry ne l'efface jamais, ses traînées en vivent).
       [C] Relevé dans Tiger 10.4.11 sous POMPPC (ctx-attached, 05/12) :
       drvctx+0xe1 = 1 avec kCGLPFADoubleBuffer (5) dans le pixel format,
       0 sans (Flurry « 8 32 4 », hors écran « 53 … ») ; Flurry et iTunes
       Artwork font des 0x5c et aucun 0x60, Beach (« 5 4 ») des 0x60.
       [C] docs/re/capacites-glengine.md : GLEngine recopie drvctx+0xe0/0xe1
       dans ses drapeaux de tampon (double, stéréo). */
    present = slot == PROC_Swap60 ||
              ((slot == PROC_Swap58 || slot == PROC_Swap5c) && p->qe_sid &&
               !GLD_U8(p->ctx, 0xe1));
    if (present) {
        sw_init();                      /* 22/10 : levier B */
        stats_frame(p->ctx);
    }
    /* v20 : l'échange change le tampon avant — textures de surface ; un
       drawable caché s'arrête là (son image n'existe que sur l'hôte). */
    if (slot == PROC_Swap60 && G.state > 0 && !p->broken)
        surftex_swapped(p);
    if (slot == PROC_Swap60 && G.state > 0 && !p->broken && p->surf >= 0 &&
        p->color != SW_NEWER && drawable_hidden(p)) {
        if (G.ncmd)
            flush();
        G.n_hidden_swaps++;
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    /* QE : fenêtre hors de l'écran (cible cachée d'IndirectX) — personne ne
       la compose ; son image reste sur l'hôte pour ses textures de surface */
    if (present && p->qe_sid && G.state > 0 && !p->broken &&
        p->color != SW_NEWER && qe_hidden(p)) {
        if (G.ncmd)
            flush();
        G.n_hidden_swaps++;
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    if (present && p->qe_sid && present_qe(p)) {
        unsigned long cid = p->qe_cid, wid = p->qe_wid, sid = p->qe_sid;
        unsigned long sw = p->sw, sh = p->sh;
        pthread_mutex_unlock(&G.mu);
        /* Sans avis au WindowServer : pour une fenêtre qui n'est pas au
           premier plan, CGSFlushSurface lui fait peindre le fond de la
           fenêtre (blanc) au lieu du Flush noyau — DOOM 3 clignotait au
           chargement derrière le Terminal avec un avis par seconde, et
           restait blanc avec l'ancien chemin (relevé du 29/10).
           01/11 : ce blanc était la texture vide liée par le compositeur
           (corrigé le 30/10, tex_bind_id) ; l'avis ne part plus que pour une
           surface non simple, voir ci-dessous. */
        {
            int qp = qa_present(sid);
            /* 01/11 : surface non simple (ombre, fenêtre posée dessus) — le
               noyau a présenté la région visible ; l'avis fait recomposer au
               WindowServer le reste (zone d'ombre) depuis la texture d'export.
               Par le fil des avis seulement (cadencé, jamais d'attente ici). */
            if (qp == 2)
                qn_post(cid, wid, sid, sw, sh, qa_nonsimple_gap());
            if (qp)
                return direct_noop;
        }
        if (qn_post(cid, wid, sid, sw, sh, 0.0))
            return direct_noop;
        /* toute la surface, en repère GL : glcDoNonSimpleFlush en fait une
           région (sans rectangle, le serveur ne recompose pas une surface
           accélérée : vu au vidage, texture liée une seule fois) */
        long rect[4];
        long hh = (long)sh;
        rect[0] = 0; rect[1] = 0; rect[2] = (long)sw; rect[3] = hh;
        {
            long e = QA.notify(cid, wid, sid, rect, hh);   /* CGSFlushSurface : le WindowServer recompose */
            static unsigned long nerr, nall;
            nall++;
            if (e && pomppc_tracing() && nerr++ < 20)
                pomppc_log("POMPPC: QE CGSFlushSurface -> %ld (échange %lu)\n", e, nall);
        }
        /* preuve : l'image est à l'écran (Flush du noyau fait) */
        pthread_mutex_lock(&G.mu);
        capture_presented();
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    if (slot == PROC_Swap60 && present_direct(p)) {
        capture_presented();
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    if (slot == PROC_Swap60 && p->fullscreen_buf) {
        present_sw_fullscreen(p);
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    /* 28/10 (Quartz Extreme) : le contexte du compositeur est à tampon
       unique — le WindowServer dessine puis appelle glFinish (5c) ou glFlush
       (58), jamais d'échange : c'est là que l'image doit partir à l'écran. */
    if ((slot == PROC_Swap58 || slot == PROC_Swap5c) && p->fullscreen_buf &&
        pomppc_ws_process()) {
        stats_frame(p->ctx);            /* une passe du compositeur = une image */
        if (!present_direct(p))
            present_sw_fullscreen(p);
        /* 29/10 : glFinish du compositeur = image À L'ÉCRAN. Le WindowServer
           retire son curseur logiciel (VGA de QEMU sans curseur matériel)
           autour de la passe, puis le remet : une présentation encore en vol
           l'écrasait ensuite (curseur qui clignote, carrés de pixels périmés
           laissés au fond quand il bouge). */
        drain_all();
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    /* glFlush / glFinish d'un contexte qui présente directement : l'application
       attend la fin du dessin, pas une copie dans le tampon invité (l'image
       part en mémoire vidéo à l'échange). Marble Blast fait un glFinish par
       image : sans ceci, chaque image était relue deux fois (vu en vrai).
       Plein écran 16 bits : present_direct est coupée, même règle. */
    if ((slot == PROC_Swap58 || slot == PROC_Swap5c) && p->color == HOST_NEWER &&
        (p->fullscreen_buf || (p->direct_at && G.n_frames - p->direct_at <= 1) ||
         (p->surf >= 0 && drawable_hidden(p)))) {
        if (G.ncmd)
            flush();
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    if (slot == PROC_CopyTexSubImage && try_copy_tex(p, a)) {
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    if (slot == PROC_ReadPixels && try_read_pixels(p, a)) {
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    if (slot == PROC_DrawPixels && try_draw_pixels(p, a)) {
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    if (slot == PROC_CopyPixels && try_copy_pixels(p, a)) {
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    if (slot == PROC_RenderBitmap && try_bitmap(p, a)) {
        pthread_mutex_unlock(&G.mu);
        return direct_noop;
    }
    kind &= 0xff;
    if (kind != K_NONE)
        fallback(p, slot, (kind & K_WRITE) != 0, (kind & K_DEPTH) != 0);
    /* (ctx, texture, …) : le contenu d'une texture change */
    if (slot == PROC_ModifyTexSubImage || slot == PROC_CopyTexSubImage ||
        slot == PROC_GenerateTexMipmaps) {
        PTex *t = find_tex((void *)a[1]);
        VD_BUMP();                      /* lot 2 */
        if (t) {
            t->dirty = 1;
            t->cp_frame = 0;            /* lot 1 */
            t->hook_gen++;
        } else {
            intern_tex((void *)a[1]);
            for (t = G.textures; t; t = t->next) {
                t->dirty = 1;
                t->cp_frame = 0;
                t->hook_gen++;
            }
        }
    }
    pthread_mutex_unlock(&G.mu);
    return target;
}

/* Ce que le plugin installe dans chaque case (constant pour un processus). */
static void *install_for(int k)
{
    static void *tab[PROC_COUNT];
    static int init;
    if (!init) {
        int i;
        for (i = 0; i < PROC_COUNT; i++) {
            tab[i] = 0;
            /* Chemin brut : Begin/EndPrimitiveBuffer sont prioritaires, et
               doivent être réinstallées à chaque gldUpdateDispatch comme toutes
               les autres (le GLDriver d'Apple réécrit la table entière). */
            if (pomppc_geom_proc(i))
                tab[i] = pomppc_geom_proc(i);
            else if (G.state > 0 && accel_proc(i))
                tab[i] = accel_proc(i);
            else if (pomppc_tracing() || (G.state > 0 && proc_kind(i) != K_NONE))
                tab[i] = proc_tramps[i];
        }
        init = G.state != 0;            /* état du device connu : table définitive */
    }
    return tab[k];
}

/* gldUpdateDispatch appelle ces deux fonctions autour de chaque mise à jour
 * de la table, c'est-à-dire à chaque changement d'état GL : elles doivent
 * rester en temps constant par case (vu en vrai : 15 % du temps de Zenerchi
 * avec une recherche linéaire par case). */
static void hook_locked(PCtx *p, void **procs)
{
    int k;
    p->procs = procs;
    for (k = 0; k < PROC_COUNT; k++) {
        void *mine = install_for(k);
        if (!mine || procs[k] == mine)
            continue;
        if (!procs[k] && !proc_standalone(k))
            continue;                   /* rien à quoi se replier : on s'abstient */
        p->real[k] = procs[k];
        p->mine[k] = mine;
        procs[k] = mine;
    }
}

static void unhook_locked(PCtx *p, void **procs)
{
    int k;
    for (k = 0; k < PROC_COUNT; k++)
        if (p->mine[k] && procs[k] == p->mine[k])
            procs[k] = p->real[k];
}

void pomppc_hook_procs(void *ctx, void **procs)
{
    PCtx *p;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p)
        hook_locked(p, procs);
    pthread_mutex_unlock(&G.mu);
}

void pomppc_unhook_procs(void *ctx, void **procs)
{
    PCtx *p;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p)
        unhook_locked(p, procs);
    pthread_mutex_unlock(&G.mu);
}

/* 03/10 (POMPPC_GL_DISPONE, docs/d3-plugin-x86.md §4). gldUpdateDispatch
 * finissait par trois sections sous G.mu (transmission paresseuse,
 * crochetage, verdict), soit ~1 300 fois par image dans DOOM 3, et le
 * crochetage relisait les 36 cases (install_for, comparaison) même quand
 * Apple n'avait pas été appelé — la table n'avait alors pas bougé. Ici :
 * un seul verrou pour le crochetage et le verdict, et le crochetage est
 * sauté si la table est, case pour case, celle que le dernier crochetage
 * complet a laissée : hook_locked n'y changerait rien (après lui, chaque case
 * vaut la nôtre, ou est nulle et sans repli, et install_for est figée dès
 * que l'état du device est connu). Apple appelé (bit 0x80, ou transmission
 * paresseuse éteinte) : crochetage complet, comme avant. */
static long geom_dispatch_locked(PCtx *p, const unsigned long *chg);

static int install_final;               /* install_for figée (G.state connu) */

static long hook_and_dispatch_locked(PCtx *p, void **procs, const unsigned long *chg,
                                     int apple_called);

long pomppc_hook_and_dispatch(void *ctx, void **procs, const unsigned long *chg,
                              int apple_called)
{
    long bits;

    if (!G.dispone) {
        pomppc_hook_procs(ctx, procs);
        return pomppc_geom_dispatch(ctx, chg);
    }
    pthread_mutex_lock(&G.mu);
    bits = hook_and_dispatch_locked(find_ctx(ctx), procs, chg, apple_called);
    pthread_mutex_unlock(&G.mu);
    return bits;
}

/* Verrou tenu, p = find_ctx(ctx) (peut être nul). */
static long hook_and_dispatch_locked(PCtx *p, void **procs, const unsigned long *chg,
                                     int apple_called)
{
    long bits = 0;
    int k;

    if (p) {
        int same = !apple_called && install_final && procs && p->hook_snap_procs == procs;
        for (k = 0; same && k < PROC_COUNT; k++)
            if (procs[k] != p->hook_snap[k])
                same = 0;
        if (same) {
            p->procs = procs;
            G.n_hook_skip++;
        } else {
            hook_locked(p, procs);
            G.n_hook_full++;
            if (procs) {
                for (k = 0; k < PROC_COUNT; k++)
                    p->hook_snap[k] = procs[k];
                p->hook_snap_procs = procs;
            }
            install_final = G.state != 0;   /* install_for figée par ce crochetage */
        }
    }
    if (G.v7) {
        bits = geom_dispatch_locked(p, chg);
        UVC.pending = 0;
    }
    return bits;
}

/* ─────────── transmission paresseuse des dispatches au GLDriver d'Apple ───────────
 *
 * docs/re/dispatch-paresseux.md. gldUpdateDispatch (Apple, 10.4.6) ne fait
 * QUE préparer son propre rendu logiciel : recharger et convertir les
 * textures liées (gldLoadCurrentTexture → glgProcessPixels, S3TC décompressé),
 * recalculer ses données de rastérisation (ctx+0x22c..0x2a8, 0x6b4..0x6fc,
 * glrSetFunctions du module GLRaster) et, sous le bit 0x80, les pointeurs du
 * tampon de dessin et les trois procédures d'échange. Il ne lit que les mots
 * +0x00, +0x04 et +0x10 du bloc de changements, n'y écrit rien, et rend 4
 * (0x2720 si une allocation de tampon échoue). Rien de ce qu'il calcule n'est
 * lu hors de ses procédures de rastérisation — ni par GLEngine, ni par ses
 * autres points d'entrée gld*, ni par le plugin.
 *
 * Tant que le plugin dessine tout sur l'hôte, ce travail est perdu. On cumule
 * donc les masques (OU bit à bit, mot par mot) et on ne transmet que :
 *   — tout de suite, si le bit 0x80 (tampon de dessin) est là : le plugin lit
 *     ctx+0x94 aussitôt après (pomppc_after_draw_buffer_change), et check_
 *     draw_buffer à chaque dessin hôte ;
 *   — juste avant qu'une procédure d'Apple ne travaille : fallback(), le
 *     Clear partiel de a_clear. Tous les chemins vers une procédure d'Apple
 *     qui lit l'état passent par là (les emplacements que le plugin ne
 *     crochète pas ne portent chez Apple que des bouchons : Noop,
 *     BufferSubData, Begin/EndPrimitiveBuffer, RenderVertexBuffer/Array,
 *     ModifyTexSubImage, GenerateTexMipmaps, CopyTexSubImage) ;
 *   — avant gldInitDispatch et gldAttachDrawable (pomppc_lazy_flush).
 * Le verrou de géométrie (bit 0 du retour) ne dépend pas d'Apple :
 * pomppc_geom_dispatch tourne à chaque dispatch, transmis ou non.
 *
 * Tout se fait sous G.mu, dans le fil qui appelle pour CE contexte : jamais
 * de transmission pour le compte d'un autre contexte (GLEngine ne sérialise
 * qu'au sein d'un contexte). */
static long lazy_call(PCtx *p, const unsigned long *m)
{
    long r;
    void **procs = p->procs;
    /* Sous 0x80, Apple réécrit les cases d'échange 0x58/0x5c/0x60 : on lui
       rend sa table, puis on recrochète, comme gldUpdateDispatch. */
    if (procs)
        unhook_locked(p, procs);
    r = pomppc_call_real(GLD_UpdateDispatch, (long)p->ctx, (long)procs, (long)m, 0, 0, 0, 0, 0);
    if (procs)
        hook_locked(p, procs);
    if (r == 4) {
        p->lazy_ret = r;
    } else {
        static int told;
        if (told < 4) {
            told++;
            gl_note("LAZYAPPLE: gldUpdateDispatch d'Apple rend 0x%lx (masque %08lx)\n",
                    (unsigned long)r, m[0]);
        }
    }
    return r;
}

/* G.mu tenu. Rattrape Apple : un seul dispatch, masques cumulés. */
static void lazy_sync(PCtx *p)
{
    unsigned long m[LAZY_WORDS];
    if (!p->lazy_pending)
        return;
    memcpy(m, p->lazy_m, sizeof(m));
    memset(p->lazy_m, 0, sizeof(p->lazy_m));
    p->lazy_pending = 0;
    G.n_lazy_sync++;
    lazy_call(p, m);
}

/* gldUpdateDispatch. Rend 0 si la transmission paresseuse n'est pas en jeu
 * (l'appelant fait comme avant), 1 sinon, avec dans *ret ce qu'Apple a rendu
 * — ou ce qu'il rendrait : 4, constant hors échec d'allocation. L'appelant
 * garde pomppc_after_draw_buffer_change, le crochetage et le verdict. */
int pomppc_lazy_update(void *ctx, void **procs, unsigned long *chg, long *ret)
{
    PCtx *p;
    int k;
    if (!G.lazy || G.state <= 0 || !chg || !procs)
        return 0;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (!p || !p->procs) {
        /* pas encore de gldInitDispatch vu pour ce contexte : comme avant */
        pthread_mutex_unlock(&G.mu);
        return 0;
    }
    for (k = 0; k < LAZY_WORDS; k++)
        p->lazy_m[k] |= chg[k];
    p->lazy_pending = 1;
    p->procs = procs;
    if (chg[0] & 0x80) {
        unsigned long m[LAZY_WORDS];
        memcpy(m, p->lazy_m, sizeof(m));
        memset(p->lazy_m, 0, sizeof(p->lazy_m));
        p->lazy_pending = 0;
        G.n_lazy_eager++;
        *ret = lazy_call(p, m);
    } else {
        G.n_lazy_defer++;
        *ret = p->lazy_ret;
    }
    pthread_mutex_unlock(&G.mu);
    return 1;
}

/* 21/10 (POMPPC_GL_DISPLOCK) : pomppc_lazy_update (branche différée : pas de
 * 0x80) puis pomppc_hook_and_dispatch (Apple non appelé), sans relâcher G.mu
 * entre les deux — un couple verrou/déverrou et un find_ctx de moins par
 * dispatch (~1 300 par image dans DOOM 3, où pthread_mutex_* et __spin_*
 * pèsent ~3 ms/image sur le PC). Hors de ce cas, 0 et rien de fait. */
int pomppc_update_dispatch_fast(void *ctx, void **procs, unsigned long *chg,
                                long *ret, long *bits)
{
    PCtx *p;
    int k;
    if (!G.displock || !G.dispone || !G.lazy || G.state <= 0 || !chg || !procs ||
        (chg[0] & 0x80))
        return 0;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (!p || !p->procs) {
        pthread_mutex_unlock(&G.mu);
        return 0;                       /* pomppc_lazy_update rendrait 0 : comme avant */
    }
    for (k = 0; k < LAZY_WORDS; k++)
        p->lazy_m[k] |= chg[k];
    p->lazy_pending = 1;
    p->procs = procs;
    G.n_lazy_defer++;
    *ret = p->lazy_ret;
    G.n_dl_fast++;
    *bits = hook_and_dispatch_locked(p, procs, chg, 0);
    pthread_mutex_unlock(&G.mu);
    return 1;
}

/* Avant gldInitDispatch, gldAttachDrawable : Apple rattrape ce qu'on lui a tu. */
void pomppc_lazy_flush(void *ctx)
{
    PCtx *p;
    if (!G.lazy || G.state <= 0)
        return;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && p->procs)
        lazy_sync(p);
    pthread_mutex_unlock(&G.mu);
}

/* ───────────────────────────── cycle de vie ───────────────────────────── */

void pomppc_context_created(void *ctx)
{
    PCtx *p = calloc(1, sizeof(*p));
    unsigned long *c;
    if (!p)
        return;
    p->ctx = ctx;
    p->qctx = -1;
    p->surf = -1;
    p->q_open = -1;
    p->color = p->depth = SW_NEWER;
    p->lazy_ret = 4;                    /* ce que rend le gldInitDispatch d'Apple */
    pthread_mutex_lock(&G.mu);
    /* Reste du 29/09 — P8 AVANT le premier contexte : pthread_atfork n'est
       posé qu'au premier contexte (pomppc_gld.c), la tranche est pourtant
       ouverte dès gldInitializeLibrary. Un enfant de fork() sans exec
       arrivant ici hérite de la tranche MAPPÉE du père : il oublie tout,
       comme le ferait le rappel enfant. */
    if (G.state > 0 && owner_pid && getpid() != owner_pid)
        backend_forget_locked();
    if (G.state > 0) {
        p->qctx = alloc_id(&G.ctx_used, G.q.ctx_base, QGPU_CLIENT_CTX_IDS);
        if (p->qctx >= 0) {
            /* Finding 2 (relecture du 29/09) : écrire dans la moitié courante
               sans stream_ready(), c'était écrire pendant qu'un autre fil
               attend une barrière verrou relâché (F9) — dans une moitié
               peut-être encore en vol, ou par-dessus le CTX_BIND de tête de
               ce fil. Pas de reserve() : il lierait le contexte AVANT sa
               création. La marge est celle de reserve() (close_run/close_raw
               et leurs CTX_BIND). */
            stream_ready();
            close_run();
            close_raw();
            if (G.ncmd + QGPU_LEN_CTX + 4 + QGPU_LEN_DRAW_N + QGPU_LEN_DRAW_RAW_BUF > CMD_WORDS)
                flush();
            c = G.cmd + G.ncmd;
            c[0] = QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX);
            c[1] = p->qctx;
            G.ncmd += QGPU_LEN_CTX;
        } else {
            pomppc_log("POMPPC: plus d'identifiant de contexte qgpu : contexte logiciel\n");
        }
    }
    {
        PCtx *q;
        int live = 0;
        for (q = G.list; q; q = q->next)
            live += q->qctx >= 0;
        if (p->qctx < 0 || cmr_probe())
            gl_note("contexte créé %p : qctx %ld (%d contexte(s) hôte déjà vivants, %d par client)\n",
                    ctx, (long)p->qctx, live, (int)QGPU_CLIENT_CTX_IDS);
    }
    p->next = G.list;
    G.list = p;
    pthread_mutex_unlock(&G.mu);
    if (pomppc_tracing())
        pomppc_dump("ctx-created", ctx, 0x704);
}

void pomppc_context_destroyed(void *ctx)
{
    PCtx **pp, *p;
    unsigned long *c;
    pomppc_before_buffers_change(ctx);
    pthread_mutex_lock(&G.mu);
    /* Finding 2 (relecture du 29/09) : close_run/close_raw ci-dessous écrivent
       dans le flux — pas pendant l'attente d'un autre fil (F9). En tête, avant
       de décrocher la PCtx : stream_ready() peut relâcher le verrou. */
    stream_ready();
    vd_total("contexte détruit");       /* lot 2 */
    sw_line(1);                         /* 22/10 : levier B */
    for (pp = &G.list; *pp; pp = &(*pp)->next) {
        if ((*pp)->ctx != ctx)
            continue;
        p = *pp;
        *pp = p->next;
        if (p->qe_pub)                  /* QE P2 : la fenêtre n'est plus servie */
            qa_export(p->qe_sid, 0xffffffffUL, 0, 0, 0);
        /* P7 — LES TRAMPOLINES D'ABORD. gldDestroyContext nous appelle AVANT le
           destructeur d'Apple, et seul gldUpdateDispatch désinstallait nos
           procédures : la table de GLEngine pointait encore sur elles alors
           que la PCtx venait d'être libérée. Tout rappel de rastérisation
           tombait sur pomppc_proc_pre, find_ctx échouait, abort(). */
        if (p->procs) {
            int k;
            for (k = 0; k < PROC_COUNT; k++)
                if (p->mine[k] && p->procs[k] == p->mine[k])
                    p->procs[k] = p->real[k];
            p->procs = 0;
        }
        if (p->cfg)
            GLD_U32(p->cfg, 0x11c) = 0;     /* le descripteur meurt avec le contexte */
        /* v16 : les programmes de ce contexte meurent avec lui côté hôte
           (CTX_DESTROY) ; nos entrées ne doivent plus le désigner. Mais la
           POIGNÉE peut survivre dans un groupe de partage : l'entrée devient
           orpheline (ctx = 0, invisible de tous les parcours) et garde la
           poignée d'Apple jusqu'au gldDestroyPipelineProgram. */
        {
            int k;
            pprog_gen++;                /* 21/10 : PROGMEMO */
            for (k = 0; k < PPROG_MAX; k++)
                if (pprog[k].ctx == ctx) {
                    unsigned long apple = pprog[k].apple;
                    memset(&pprog[k], 0, sizeof(pprog[k]));
                    pprog[k].apple  = apple;
                    pprog[k].orphan = 1;
                    pprog[k].id     = -1;
                }
            for (k = 0; k < GPROG_MAX; k++)     /* v21 */
                if (gprog[k].ctx == ctx) {
                    free(gprog[k].mirror);
                    free(gprog[k].kind);
                    memset(&gprog[k], 0, sizeof(gprog[k]));
                } else if (gprog[k].ctx) {
                    /* étages d'un contexte partagé qui disparaît */
                    if (gprog[k].rec_v && gprog[k].rec_v->ctx == 0) gprog[k].rec_v = 0;
                    if (gprog[k].rec_f && gprog[k].rec_f->ctx == 0) gprog[k].rec_f = 0;
                }
        }
        pend_close(p, 1);                   /* F2 */
        /* Mineur §8.1 : la série DRAW_RAW ouverte appartient peut-être à CE
           contexte. L'abandonner (raw_ctx = 0) perdait sa dernière primitive ;
           la FERMER l'émet tant que le contexte hôte existe encore. */
        if (G.raw_ctx == p || G.run_ctx == p) {
            close_run();
            close_raw();
        }
        if (G.state > 0 && p->qctx >= 0) {
            destroy_surface(p);
            /* Le cœur referme la requête laissée ouverte par un contexte
               détruit, mais l'identifiant, lui, est à nous : on le rend. */
            p->q_open = -1;
            c = reserve(p, QGPU_LEN_CTX);
            c[0] = QGPU_CMD_HDR(QGPU_OP_CTX_DESTROY, QGPU_LEN_CTX);
            c[1] = p->qctx;
            flush();
            /* Rien ne doit rester en vol : les copies différées visent des
               tampons (et une mémoire vidéo) que ce contexte laisse derrière
               lui, et la dernière image présentée directement est là-dedans. */
            drain_all();
            G.ctx_used &= ~(1UL << (p->qctx - G.q.ctx_base));
        }
        /* P7 : plus une seule référence à la PCtx qu'on libère. */
        if (G.run_ctx == p)
            G.run_ctx = 0;
        if (G.raw_ctx == p) {
            G.raw_ctx = 0;
            G.raw_count = 0;
        }
        if (G.bound == p)
            G.bound = 0;
        free(p->fullscreen_buf);
        free(p);
        break;
    }
    pthread_mutex_unlock(&G.mu);
}

/* Avant que le drawable change : ce que l'hôte a dessiné va dans l'ancien tampon. */
void pomppc_before_buffers_change(void *ctx)
{
    PCtx *p;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && p->pb_owner) {
        sync_to_sw_locked(p, 1);
        PB.write_end(p->pb_owner);
        p->pb_owner = 0;
        p->pb_sid = 0;
        pthread_mutex_unlock(&G.mu);
        return;
    }
    pthread_mutex_unlock(&G.mu);
    sync_to_sw(ctx, 1);
}

/* Après une mise à jour de la table marquée « tampon de dessin changé »
 * (glDrawBuffer, échange avant/arrière, et aussi chaque CGLFlushDrawable
 * sans changement réel). Synchronisation paresseuse : si l'adresse n'a pas
 * bougé, rien à faire ; sinon ce que l'hôte a dessiné va dans l'ancien tampon,
 * toujours alloué. La profondeur, elle, n'est pas concernée.
 * (Vu en vrai : relire la couleur avant chaque mise à jour coûtait deux
 * relectures de 800x600 par image dans Zenerchi.) */
void pomppc_after_draw_buffer_change(void *ctx)
{
    PCtx *p;
    unsigned char *cur;
    if (G.state <= 0)
        return;
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    if (p && p->surf >= 0) {
        cur = sw_color(p);
        if (cur != p->draw_seen) {
            int any = p->color == HOST_NEWER && p->draw_seen;
            if (any)
                any = queue_readback(p, 0, p->draw_seen);   /* P16 */
            if (any || G.ncmd) {
                /* L'ancien tampon repart au rendu d'Apple : il doit contenir ce
                   que l'hôte a dessiné AVANT qu'on rende la main (v9). */
                int i = G.cur;
                flush();
                if (any)
                    wait_half(i);
            }
            p->draw_seen = cur;
            p->color = SW_NEWER;
        }
    }
    pthread_mutex_unlock(&G.mu);
}

void pomppc_drawable_attached(void *ctx, long kind, long result)
{
    PCtx *p;
    /* 28/10 (Quartz Extreme) : la surface d'écran du WindowServer (80) est
       attachée en plein écran (pomppc_attach_fullscreen) : même règle que 54,
       sinon on libérait ici le tampon arrière que GLEngine vient de recevoir
       (faute de lecture dans sync_to_host, relevée dans le WindowServer). */
    if (kind == 80 && pomppc_ws_process())
        kind = 54;
    gl_note("attach kind %ld -> %ld ctx %lux%lu bits %lu\n", kind, result,
            ctx ? GLD_U32(ctx, CTX_WIDTH) : 0, ctx ? GLD_U32(ctx, CTX_HEIGHT) : 0,
            ctx ? GLD_U32(ctx, CTX_COLOR_BITS) : 0);
    pthread_mutex_lock(&G.mu);
    p = find_ctx(ctx);
    /* v20 : IndirectX rattache CHAQUE image la même fenêtre cachée à ses
       contextes de rendu vers texture (aglSetDrawable). Même fenêtre, même
       taille, drawable caché : l'image est sur l'hôte et y reste — pas de
       vidange, pas de SW_NEWER (qui renvoyait le tampon invité, périmé, sur
       l'hôte au dessin suivant : 400×300 couleur et profondeur par image). */
    if (p && kind != 54 && result >= 0 && result <= 3 && p->surf >= 0 && p->hid &&
        !p->fullscreen_buf && ctx && GLD_U32(ctx, CTX_WIDTH) == p->sw &&
        GLD_U32(ctx, CTX_HEIGHT) == p->sh) {
        unsigned char *gd = (unsigned char *)GLD_U32(ctx, 4);
        if (gd && GLD_U32(gd, GD_WID) == p->hid_wid && p->hid_wid) {
            p->draw_seen = sw_color(p);
            if (p->color == SYNCED)
                p->color = HOST_NEWER;
            if (p->depth == SYNCED)
                p->depth = HOST_NEWER;
            pthread_mutex_unlock(&G.mu);
            return;
        }
    }
    if (p && kind != 54 && result >= 0 && result <= 3) {
        drain_all();
        free(p->fullscreen_buf);
        p->fullscreen_buf = NULL;
        direct_invalidate();            /* F7/Q6 : plus aucun verdict n'est valable */
    }
    /* Quartz Extreme : même tampon rattaché pour la passe suivante — l'image
       est sur l'hôte et y reste. Sans ceci, chaque passe relisait puis
       renvoyait tout l'écran (2 × 3 Mio). */
    if (p && p->ws_kept) {
        p->ws_kept = 0;
        if (p->surf >= 0 && GLD_U32(ctx, CTX_WIDTH) == p->sw && GLD_U32(ctx, CTX_HEIGHT) == p->sh) {
            pthread_mutex_unlock(&G.mu);
            return;
        }
    }
    if (p && p->surf >= 0) {
        check_draw_buffer(p);
        p->color = SW_NEWER;
        p->depth = SW_NEWER;
        if (GLD_U32(ctx, CTX_WIDTH) != p->sw || GLD_U32(ctx, CTX_HEIGHT) != p->sh)
            destroy_surface(p);         /* recréée à la bonne taille au prochain dessin */
    }
    pthread_mutex_unlock(&G.mu);
    if (pomppc_tracing()) {
        pomppc_dump("ctx-attached", ctx, 0x704);
        pomppc_dump("gls-drawable", (void *)GLD_U32(ctx, 4), 0x100);
    }
    (void)kind; (void)result;
}

/* ─────────────── identité du renderer (RendererInfo, pixel formats) ───────────────
 *
 * GLEngine rattache un pixel format à son plugin par l'octet 0xff00 de
 * l'identifiant de rendu, qui doit valoir l'identifiant rendu par gldGetVersion
 * (vu en vrai : sans réécriture, CGLCreateContext rend kCGLBadPixelFormat).
 * Le GLDriver d'Apple, lui, attend ses propres identifiants 0x02xx : on
 * réécrit à la sortie, on restaure avant de lui rendre la main.
 *
 *   RendererInfo : +0x04 identifiant, +0x08 drapeaux
 *   pixel format : +0x00 suivant, +0x04 identifiant, +0x08 drapeaux (même codage)
 *
 * Drapeaux +0x08 (relevé GLDriver 0x65D / Rage128 0x2513 / GeForce3 0xA513,
 * docs/re/capacites-glengine.md §6) :
 *   0x0002 plein écran   — présent sur les vrais GPU, absent du logiciel
 *   0x0004 hors écran    — le logiciel l'a, on le garde
 *   0x0100 accéléré
 *   0x2000 fenêtre       — présent sur les vrais GPU, absent du logiciel
 *
 * Le GLDriver d'Apple, logiciel, refuse kCGLPFAAccelerated (73),
 * kCGLPFAFullScreen (54) et kCGLPFANoRecovery (72). On les retire de la
 * copie qu'il reçoit, et on pose les drapeaux correspondants sur nos
 * formats. Sans le bit plein écran, CGL n'appelle même pas
 * gldChoosePixelFormat pour une demande NSOpenGLPFAFullScreen : c'est le
 * « Failed creating OpenGL pixel format » d'UT2004 (SDL 1.2 Quartz).
 *
 * kCGLPFADoubleBuffer (5) est un booléen. Le traiter comme une valeur
 * mangeait l'attribut suivant — ScreenMask (84) dans la liste de SDL.
 */
#define RI_ID          0x04
#define RI_FLAGS       0x08
#define RI_VRAM        0x30     /* kCGLRPVideoMemory, octets */
#define RI_TEXMEM      0x34     /* kCGLRPTextureMemory */
#define RI_FULLSCREEN  0x2
#define RI_ACCELERATED 0x100
/* [C] OpenGL Tiger attr90 0x936f3c98 OR0x2000 ; Describe90/91
 * 0x936f6668 extrait le bit13. Ce n'est PAS Window (attr80, bit0).
 * Le kext ancien ne peut pas conserver de backing pbuffer : ne pas annoncer. */
#define RI_PBUFFER     0x2000
#define RI_OURS        (RI_ACCELERATED | RI_FULLSCREEN | (pb_available() ? RI_PBUFFER : 0))
#define RI_VRAM_BYTES  (64UL * 1024UL * 1024UL)
#define PF_NEXT        0x00
#define PF_ID          0x04
#define PF_FLAGS       0x08
#define CGL_FULLSCREEN_ATTR  54
#define CGL_NORECOVERY_ATTR  72
#define CGL_RENDERER_ID_ATTR 70
#define CGL_ACCELERATED_ATTR 73
/* Attributs CGL/AGL suivis d'une valeur (CGLTypes.h et agl.h de 10.4).
 * AGL_PIXEL_SIZE (50), AGL_GREEN/BLUE_SIZE (9/10) et AGL_BUFFER_SIZE (2)
 * manquaient : une liste Warcraft III se décalait, ChoosePixelFormat
 * recevait n'importe quoi et rendait « unable to initialize OpenGL ». */
static int attr_has_value(long a)
{
    switch (a) {
    case 2:  /* AGL_BUFFER_SIZE */
    case 3:  /* AGL_LEVEL */
    case 7:  /* kCGLPFAAuxBuffers */
    case 8:  /* kCGLPFAColorSize / AGL_RED_SIZE */
    case 9:  /* AGL_GREEN_SIZE */
    case 10: /* AGL_BLUE_SIZE */
    case 11: /* kCGLPFAAlphaSize */
    case 12: /* kCGLPFADepthSize */
    case 13: /* kCGLPFAStencilSize */
    case 14: /* kCGLPFAAccumSize / AGL_ACCUM_RED_SIZE */
    case 15: /* AGL_ACCUM_GREEN_SIZE */
    case 16: /* AGL_ACCUM_BLUE_SIZE */
    case 17: /* AGL_ACCUM_ALPHA_SIZE */
    /* 28/10 (Quartz Extreme) : le WindowServer passe à GLEngine la liste
       _attribs.0 de CoreGraphics, { 80, 20 8, 21 8, 22 8, 12 0, 13 0 } :
       20..22 sont les tailles rouge, vert, bleu du GLI, avec une valeur (le
       GLDriver d'Apple les lit ainsi). Lues sans valeur, la liste traduite
       arrivait décalée. */
    case 20:
    case 21:
    case 22:
    case 50: /* AGL_PIXEL_SIZE */
    case 55: /* kCGLPFASampleBuffers */
    case 56: /* kCGLPFASamples */
    case 70: /* kCGLPFARendererID */
    case 82: /* AGL_VIRTUAL_SCREEN */
    case 84: /* kCGLPFADisplayMask / NSOpenGLPFAScreenMask */
        return 1;
    default:
        return 0;
    }
}

/* L'hôte et le framebuffer QEMU sont 32 bits xRGB. Un contexte 16 bits
 * (Warcraft III « milliers de couleurs ») passait ChoosePixelFormat puis
 * dessinait dans un tampon 32 bits : hors domaine, écran noir, son OK.
 * On élève la demande : 16 ≥ 16 est toujours vrai pour l'application. */
static long promote_pf_value(long attr, long v)
{
    if (v <= 0)
        return v;
    if ((attr == 50 || attr == 2) && v < 32)    /* AGL_PIXEL_SIZE, BUFFER_SIZE */
        return 32;
    if (attr == 8 && v == 16)                   /* kCGLPFAColorSize 16, pas RED 5/8 */
        return 32;
    if ((attr == 8 || attr == 9 || attr == 10) && v < 8)  /* 555 → 888 */
        return 8;
    if (attr == 12 && v < 24)                   /* DEPTH_SIZE 16 → 32 */
        return 32;
    return v;
}

static unsigned long to_ours(unsigned long id)
{
    return ((id & 0xff00) == APPLE_GENERIC_ID) ? ((id & ~0xff00UL) | POMPPC_PLUGIN_ID) : id;
}

static unsigned long to_apple(unsigned long id)
{
    return ((id & 0xff00) == POMPPC_PLUGIN_ID) ? ((id & ~0xff00UL) | APPLE_GENERIC_ID) : id;
}

void pomppc_patch_renderer_info(unsigned char *info)
{
    GLD_U32(info, RI_ID) = to_ours(GLD_U32(info, RI_ID));
    if (pomppc_accel_enabled()) {
        GLD_U32(info, RI_FLAGS) |= RI_OURS;
        /* Le GLDriver logiciel laisse 0 : CGLDescribeRenderer rend alors
           kCGLRPVideoMemory = 0, et Warcraft III (comme d'autres jeux 2002)
           refuse d'initialiser OpenGL. GeForce3 y copie la VRAM IOAccelerator. */
        /* 3e passe (Colin McRae ≥ 1024×768) : POMPPC_GL_VRAM_MB=<n> (16 à
           2047) annonce une autre VRAM — IndirectX choisit ses cibles de
           rendu d'après ce budget ; l'essai dit si c'est lui qui change en
           haute résolution. Défaut inchangé : 64 Mio. 4e passe : 2047 au
           plus — 2048 << 20 = 0x80000000, lu comme GLint négatif. */
        unsigned long vram = RI_VRAM_BYTES;
        const char *ve = getenv("POMPPC_GL_VRAM_MB");
        if (ve && *ve) {
            unsigned long mb = strtoul(ve, 0, 10);
            if (mb >= 16 && mb <= 2047)
                vram = mb << 20;
        }
        if (GLD_U32(info, RI_VRAM) == 0)
            GLD_U32(info, RI_VRAM) = vram;
        if (GLD_U32(info, RI_TEXMEM) == 0)
            GLD_U32(info, RI_TEXMEM) = vram;
    }
}

/* Copie traduite pour le GLDriver d'Apple ; 0 si la liste est trop longue. */
int pomppc_translate_attribs(const long *a, long *out, int max)
{
    int i, n = 0, rgba = 0, kind = 0, ws = 0, aux = 0, pbuffer = 0;
    for (i = 0; a[i]; i++) {
        if (n + 5 > max)
            return 0;
        if (a[i] == 4)
            rgba = 1;
        if (a[i] == 53)
            kind = 1;
        if (a[i] == 80)
            ws = 1;
        if (a[i] == 7)
            aux = 1;
        if (a[i] == 90 && pomppc_accel_enabled() && pb_available()) {
            pbuffer = 1;
            continue;                  /* Apple reçoit un drawable mémoire53 */
        }
        if (a[i] == CGL_ACCELERATED_ATTR ||
            a[i] == CGL_FULLSCREEN_ATTR ||
            a[i] == CGL_NORECOVERY_ATTR)
            continue;
        if (a[i] == CGL_RENDERER_ID_ATTR) {
            out[n++] = a[i++];
            out[n++] = to_apple(a[i]);
            continue;
        }
        out[n++] = a[i];
        if (attr_has_value(a[i])) {
            long attr = a[i];
            out[n++] = promote_pf_value(attr, a[i + 1]);
            i++;
        }
    }
    /* 28/10 (Quartz Extreme) : la liste du WindowServer (_attribs.0 de
       CoreGraphics, attributs GLI { 80, 20 8, 21 8, 22 8, 12 0, 13 0 }) est
       faite pour un pilote de carte. Le GLDriver logiciel d'Apple ne rend
       AUCUN format sans 4 (mode RGBA, r14 de son gldChoosePixelFormat) ni
       sans 53 ou un masque d'écrans (r15 / 84) ; les applications passent
       toujours 4 et 53, CGL les ajoute. Et le compositeur n'accepte qu'un
       format sans tampon auxiliaire (+0x22 == 0), que le GLDriver logiciel
       met à 4 par défaut (gldInitPixelFormat) : 7 0. On les ajoute ici, au
       WindowServer seulement. */
    if (ws || pbuffer) {
        if (!rgba)
            out[n++] = 4;
        if (!kind)
            out[n++] = 53;
        if (!aux) {
            out[n++] = 7;
            out[n++] = 0;
        }
    }
    out[n] = 0;
    return 1;
}

void pomppc_patch_pixel_format(void *pf)
{
    if (pf) {
        GLD_U32(pf, PF_ID) = to_ours(GLD_U32(pf, PF_ID));
        if (pomppc_accel_enabled())
            GLD_U32(pf, PF_FLAGS) |= RI_OURS;
    }
}

void pomppc_unpatch_pixel_format(void *pf)
{
    if (pf) {
        GLD_U32(pf, PF_ID) = to_apple(GLD_U32(pf, PF_ID));
        GLD_U32(pf, PF_FLAGS) &= ~RI_OURS;
    }
}

void pomppc_patch_pixel_list(void *pf, const long *attrs)
{
    int n = 0;
    unsigned long mask = QA.display_mask;
    /* [C] GLDriver Tiger, gldChoosePixelFormat 0x4664..0x4674 : l'attribut
       84 restreint le masque. Employer le masque réel fourni à notre plugin,
       pas glsAllDisplayMask du moteur logiciel privé (nul dans la sonde CI).
       Aucun appel CoreGraphics : ce code tourne aussi dans le WindowServer. */
    if (attrs) {
        int i;
        for (i = 0; i < 256 && attrs[i]; i++) {
            long attr = attrs[i];
            if (attr_has_value(attr)) {
                if (++i >= 256) { mask = 0; break; }
                if (attr == 84)
                    mask &= (unsigned long)attrs[i];
            }
        }
    }
    for (; pf && n < 256; pf = (void *)GLD_U32(pf, PF_NEXT), n++) {
        pomppc_patch_pixel_format(pf);
        if (pomppc_accel_enabled() &&
            (GLD_U32(pf, PF_ID) & 0xff00) == POMPPC_PLUGIN_ID)
            GLD_U32(pf, POMPPC_PF_DISPLAY_MASK) = mask;
    }
}

void pomppc_unpatch_pixel_list(void *pf)
{
    int n = 0;
    for (; pf && n < 256; pf = (void *)GLD_U32(pf, PF_NEXT), n++)
        pomppc_unpatch_pixel_format(pf);
}

/* ─── Sonde : forcer une limite du bloc de configuration (relevé seulement) ───
 * POMPPC_GL_TRY3D=n déclare une taille maximale de texture 3D, que le GLDriver
 * d'Apple laisse à 0. Cela sert à répondre par l'expérience à « le repli
 * logiciel sait-il faire les textures 3D d'OpenGL 1.2 ? » — question dont
 * dépend la version que l'on peut annoncer. Jamais actif par défaut. */
static void caps_probe(unsigned char *cfg)
{
    const char *e;
    /* POMPPC_GL_ALLEXT=1 : allume les 79 bits d'extensions. C'est l'expérience
       V3 de docs/re/capacites-glengine.md §9 — GLEngine émet les noms DANS
       L'ORDRE DES BITS, donc la liste lue donne la table bit → nom sans la
       moindre déduction. Sonde seulement, jamais livrée active. */
    e = getenv("POMPPC_GL_ALLEXT");
    if (e && e[0] == '1') {
        GLD_U32(cfg, 0x124) = 0xFFFFFFFFUL;
        GLD_U32(cfg, 0x128) = 0xFFFFFFFFUL;
        GLD_U32(cfg, 0x12c) = 0x00007FFFUL;   /* bits 64..78 */
    }
    /* POMPPC_GL_TRYCUBE=n : même sonde pour les cartes de cube (cfg+0xc2) */
    e = getenv("POMPPC_GL_TRYCUBE");
    if (e && *e) {
        unsigned long n = (unsigned long)atoi(e);
        if (n < 1 || n > 4096)
            n = 256;
        GLD_U16(cfg, 0xc2) = (unsigned short)n;     /* GL_MAX_CUBE_MAP_TEXTURE_SIZE */
    }
    e = getenv("POMPPC_GL_TRY3D");
    if (e && *e) {
        unsigned long n = (unsigned long)atoi(e);
        if (n < 1 || n > 4096)
            n = 256;
        GLD_U16(cfg, 0xbe) = (unsigned short)n;     /* GL_MAX_3D_TEXTURE_SIZE */
        GLD_U16(cfg, 0xc0) = (unsigned short)n;
    }
}

/* ─── Tâche 4.1 : n'annoncer QUE ce que la chaîne tient ───────────────────────
 *
 * `GL_EXTENSIONS` n'est pas une chaîne du pilote : GLEngine la fabrique à
 * partir de 25 noms fixes (les extensions qu'il réalise lui-même) et d'un
 * TABLEAU DE 79 BITS que le pilote pose en cfg+0x124..0x12c
 * (docs/re/capacites-glengine.md §3). Les pilotes font un `|=` : on ajoute des
 * bits, on n'en retire jamais.
 *
 * Ce que l'on ajoute, et pourquoi (relevé complet et preuves dans
 * docs/re/version-extensions.md, scène « v15 ») :
 *
 *   bit 17 GL_ARB_occlusion_query        tenu par NOUS (v8) : GLEngine appelle
 *                                        gldCreateQuery / +0x68 / +0x6c /
 *                                        gldGetQueryInfo, que le rendu d'Apple
 *                                        laisse en bouchon. Annoncé seulement
 *                                        si le device est un v8.
 *   bit 20 GL_ARB_vertex_buffer_object   tenu par GLEngine lui-même (mesuré :
 *                                        glGenBuffers/glBufferData/glDrawArrays
 *                                        dessinent juste, avec et sans nous).
 *   bit 39 GL_EXT_blend_func_separate    mesuré tenu, et accéléré : les quatre
 *                                        facteurs partent depuis la v2.
 *
 * Les NUMÉROS DE BIT viennent de l'expérience, pas de la table lue : les 79
 * bits allumés d'un coup (POMPPC_GL_ALLEXT=1) donnent la liste dans l'ordre des
 * bits, et elle corrige la table de docs/re/capacites-glengine.md §3.2 à partir
 * du bit 24 (table corrigée : docs/re/version-extensions.md §4). La première
 * version de ce code annonçait ainsi GL_EXT_texture_rectangle et
 * GL_EXT_secondary_color — deux extensions que la chaîne NE TIENT PAS — en
 * croyant poser GL_EXT_texture_env_add et GL_EXT_blend_func_separate.
 *
 * Depuis le 19/09/2026 (device v11) : GL_EXT_separate_specular_color et
 * GL_SGIS_texture_lod, et les textures 3D (cfg+0xbe, qui n'est pas un bit).
 * Puis, pour OpenGL 1.3 (scènes cube et tex13, docs/re/bordure-et-compression.md) :
 *   bit 6  GL_ARB_texture_cube_map       G.cube (et cfg+0xc2) ; sans repli ;
 *   bit 3  GL_ARB_texture_border_clamp   G.tex13 : répétition et couleur
 *   bit 11 GL_ARB_texture_mirrored_repeat  relayées (le rendu d'Apple les ignore) ;
 *   bit 10 GL_ARB_texture_compression    G.tex13 : AUCUN format listé
 *                                        (GL_NUM_COMPRESSED_TEXTURE_FORMATS = 0),
 *                                        les formats génériques sont compressés
 *                                        en DXT1 par GLEngine et relayés ; le
 *                                        rendu d'Apple les tient aussi (repli sûr).
 *
 * GL_EXT_texture_compression_s3tc (bit 43) : longtemps NON annoncée, parce que
 * le rendu d'Apple PLANTE (Bus error) en dessinant une texture à mipmaps
 * chargée par glCompressedTexImage2D (le moindre repli ferait tomber
 * l'application). Annoncée depuis la nuit du 23/09/2026 : sans elle, Prey
 * n'ouvre pas ses .dds précompressés et rend tout le niveau avec ses images
 * par défaut 16×16 RGB565 (normales fausses, écran noir) ; l'hôte tient
 * DXT1/3/5 depuis la v10, et sous programme ARB tout repli tue déjà le jeu.
 * POMPPC_GL_S3TC=0 revient à l'ancienne annonce.
 * Ce que l'on N'AJOUTE PAS : le multiéchantillonnage. Tout cela est mesuré,
 * pas supposé.
 * (La couleur secondaire, les textures de profondeur et l'ombre, longtemps
 * dans cette liste, sont tenues depuis le 19/09/2026 : voir plus haut.)
 *
 * Les LIMITES d'Apple sont laissées telles quelles : 8 unités de texture et
 * 4096 de côté. Le chemin accéléré n'en tient que 4 et 2048 — au-delà, le
 * plugin refuse proprement et le rendu d'Apple reprend la main, ce qui est
 * exact (vérifié : « multitexture 8 unites » et « texture 4096 » de la scène
 * « v15 » rendent la bonne image avec le plugin). Annoncer moins serait mentir
 * dans l'autre sens.
 */
static void caps_extensions(unsigned char *cfg)
{
    unsigned long w0 = 0, w1 = 0;
    /* [C] GLEngine, table d'extensions, docs/re/version-extensions.md §4.
     * L'ancien kext ne publie pas la propriété : aucune annonce pbuffer. */
    if (pb_available())
        w1 |= 1UL << (50 - 32);         /* GL_APPLE_pixel_buffer */
    /* 02/11 : GL_MAX_VIEWPORT_DIMS (cfg+0x0c, +0x10 ; 2048 chez Apple). GLEngine y
       borne glViewport : sous Quartz Extreme, le bureau en 2560x1080 sortait
       comprimé dans 2048 pixels de large (docs/quartz-extreme.md, journal du
       02/11). Les surfaces de l'hôte tiennent QGPU_MAX_SURF_DIM.
       [A] Mesuré sous Tiger 10.4.11 : glGetIntegerv rend ces valeurs, la
       compression disparaît avec elles. */
    GLD_U32(cfg, 0x0c) = QGPU_MAX_SURF_DIM;
    GLD_U32(cfg, 0x10) = QGPU_MAX_SURF_DIM;
    /* Textures 3D (OpenGL 1.2, protocole v10) : sans repli possible, donc
       seulement si l'hôte les tient (G.tex3d). cfg+0xc0, voisine et encore
       non identifiée, n'est PAS touchée. */
    if (G.tex3d)
        GLD_U16(cfg, 0xbe) = QGPU_MAX_TEX_3D_DIM;
    if (G.cube)
        GLD_U16(cfg, 0xc2) = QGPU_MAX_TEX_DIM;     /* GL_MAX_CUBE_MAP_TEXTURE_SIZE */
    if (G.v8)
        w0 |= 1UL << 17;                /* GL_ARB_occlusion_query */
    w0 |= 1UL << 20;                    /* GL_ARB_vertex_buffer_object */
    w1 |= 1UL << (39 - 32);             /* GL_EXT_blend_func_separate */
    /* 19/09/2026 (scènes texlod et sepspec, docs/re/textures-3d.md) : */
    if (G.q.version >= 11)
        w1 |= 1UL << (37 - 32);         /* GL_EXT_separate_specular_color : les
                                           deux chemins la tiennent (v11) */
    if (G.v10 && (G.q.caps & QGPU_CAP_GL14))
        GLD_U32(cfg, 0x12c) |= 1UL << (77 - 64);   /* GL_SGIS_texture_lod */
    if (G.cube)
        w0 |= 1UL << 6;                 /* GL_ARB_texture_cube_map */
    if (G.tex13)
        w0 |= (1UL << 3) | (1UL << 10) | (1UL << 11);   /* border_clamp,
                                           texture_compression, mirrored_repeat */
    if (G.tex13 && !(getenv("POMPPC_GL_S3TC") && getenv("POMPPC_GL_S3TC")[0] == '0'))
        w1 |= 1UL << (43 - 32);         /* GL_EXT_texture_compression_s3tc (Prey) */
    /* OpenGL 1.4 (scène tex14, docs/re/opengl-1.4.md) */
    w1 |= 1UL << (33 - 32);             /* GL_EXT_stencil_wrap : tenu au pixel par
                                           les deux chemins ET par le rendu d'Apple */
    if (G.tex14) {
        GLD_F32(cfg, 0xb0) = QGPU_MAX_LOD_BIAS;   /* GL_MAX_TEXTURE_LOD_BIAS (Apple : 0) */
        w0 |= (1UL << 12) | (1UL << 13);          /* GL_ARB_shadow, GL_ARB_depth_texture */
        w1 |= 1UL << (40 - 32);         /* GL_EXT_shadow_funcs : les huit fonctions
                                           (scène gl15), par l'hôte */
        w0 |= 1UL << 1;                 /* GL_ARB_point_parameters : l'hôte dérive la
                                           taille au chemin brut (le rendu d'Apple
                                           ignore l'atténuation) */
        if (G.q.version >= 11)
            w1 |= 1UL << (38 - 32);     /* GL_EXT_secondary_color : les deux chemins */
    }
    if (G.xbar)
        w0 |= 1UL << 2;                 /* GL_ARB_texture_env_crossbar (v12) */
    if (G.combine3)
        GLD_U32(cfg, 0x12c) |= 1UL << (70 - 64); /* GL_ATI_texture_env_combine3 */
    /* 27/09 (Colin McRae) : GL_EXT_texture_rectangle + GL_ARB_texture_rectangle
       (bit 25) et la borne interne cfg+0xc0, entre la 3D et le
       cube ; 0 chez Apple. Sans le bit, GLEngine refuse la cible
       (GL_INVALID_OPERATION à glTexImage2D / glCopyTexImage2D) — IndirectX
       s'en sert pourtant pour ses réductions d'écran, et le rendu d'Apple ne
       sait pas l'échantillonner sous programme. L'hôte la tient depuis la
       v10 ; le plugin depuis le 27/09 (G.rect, scènes rect et rectfp). */
    if (G.rect) {
        w0 |= 1UL << 25;
        /* 02/11 : dans le WindowServer, ce rectangle est la texture d'export d'une
           fenêtre (sans données invitées) : il suit la surface, comme SURF_TEX.
           À 2048, une fenêtre GL plus large sortait blanche dès que le
           compositeur la dessinait lui-même (docs/quartz-extreme.md, 02/11). */
        GLD_U16(cfg, 0xc0) = pomppc_ws_process() ? QGPU_MAX_SURF_DIM : QGPU_MAX_TEX_DIM;
        /* [C] GLEngine de Tiger 10.4.11, table de configuration relevée dans
           docs/re/capacites-glengine.md §4 : la requête publique 0x84f8 lit
           le u32 +0xe8, pas le u16 +0xc0. [A] citest / gltest rect, PC
           05/12/2026 : glGetIntegerv/Floatv/Doublev rendaient tous zéro malgré
           l'extension ; Core Image en déduisait une taille de tuile nulle.
           Garder la même borne pour la validation et la requête publique. */
        GLD_U32(cfg, 0xe8) = GLD_U16(cfg, 0xc0);
    }
    /* 26/09 : GL_APPLE_vertex_array_range (bit 47) et sa limite (cfg+0x8c,
       0xFFFFF comme les pilotes matériels, 0 chez Apple). IndirectX (Colin
       McRae) garde DEUX copies de chaque tampon de sommets D3D : celle que le
       jeu verrouille (+0x38) et la copie « privée » (+0x3c) que lisent les
       dessins sous programme de sommets. Seul l'Unlock du chemin VAR recopie
       l'une dans l'autre ; sans l'extension, la copie privée reste le malloc
       jamais écrit (zéros, ou pointeurs de liste libre) : c'était la
       géométrie éclatée (docs/re/cmr-var.md). GLEngine prend alors
       _gleDrawArraysOrElements_VAR_Exec → RenderVertexArray (+0x70), que le
       plugin tient (geom_render_array) : lecture synchrone de la plage, donc
       glFlushVertexArrayRangeAPPLE / glFinishObjectAPPLE n'ont rien à
       attendre. POMPPC_GL_VAR=0 : ne pas l'annoncer (comparaison). */
    if (!(getenv("POMPPC_GL_VAR") && getenv("POMPPC_GL_VAR")[0] == '0')) {
        w1 |= 1UL << (47 - 32);
        GLD_U32(cfg, 0x8c) = 0xFFFFF;   /* GL_MAX_VERTEX_ARRAY_RANGE_ELEMENT_APPLE */
    }
    /* v16 : programmes ARB. GL_ARB_vertex_program est déjà annoncé par Apple ;
       GL_ARB_fragment_program (bit 15, docs/re/version-extensions.md §4) ne
       l'est que si l'hôte compile. Les LIMITES (cfg+0xec.., relevé
       docs/re/programmes-arb.md §3) ne gouvernent que glGetProgramivARB :
       un bloc de 16 octets par cible (sommets +0xec, fragments +0xfc :
       instructions, attributs, paramètres, temporaires), puis les compteurs
       ALU / TEX / indirections des fragments et les registres d'adresse.
       Les plafonds ARB lus dans ce bloc sont nuls dans la configuration Apple
       observée. */
    if (G.prog) {
        int t;
        for (t = 0; t < 2; t++) {
            unsigned char *b = cfg + 0xec + 16 * t;
            GLD_U16(b, 0) = 1024;       /* GL_MAX_PROGRAM_NATIVE_INSTRUCTIONS_ARB */
            GLD_U16(b, 2) = 16;         /* GL_MAX_PROGRAM_NATIVE_ATTRIBS_ARB */
            GLD_U16(b, 4) = QGPU_MAX_PROG_PARAMS;   /* GL_MAX_PROGRAM_NATIVE_PARAMETERS_ARB */
            GLD_U16(b, 6) = 32;         /* GL_MAX_PROGRAM_NATIVE_TEMPORARIES_ARB */
        }
        GLD_U16(cfg, 0x10c) = 1024;     /* fragments : ALU, TEX, indirections */
        GLD_U16(cfg, 0x10e) = 256;
        GLD_U16(cfg, 0x110) = 64;
        GLD_U16(cfg, 0x112) = 1024;     /* limites NV : 0x88f6..0x88f8 */
        GLD_U16(cfg, 0x114) = 256;
        GLD_U16(cfg, 0x116) = 64;
        GLD_U16(cfg, 0x118) = 1;        /* GL_MAX_PROGRAM_NATIVE_ADDRESS_REGISTERS_ARB */
        w0 |= 1UL << 15;                /* GL_ARB_fragment_program */
    }
    /* v21 : GLSL. GL_ARB_shader_objects, GL_ARB_vertex_shader et
       GL_ARB_shading_language_100 sont dans la liste FIXE de GLEngine (le
       rendu logiciel d'Apple les tient pour les sommets) ; il manquait
       GL_ARB_fragment_shader (bit 16, docs/re/version-extensions.md §4), que
       le rendu d'Apple ne sait pas exécuter — l'hôte, oui. Et les 16 unités
       d'IMAGE (GL_MAX_TEXTURE_IMAGE_UNITS, cfg+0xb6, abaissé à 8 par
       gldCreateContext) : DarkPlaces lie sa carte de lumière en 9. Les unités
       du pipeline fixe (cfg+0xb4) et les coordonnées (cfg+0xba) restent à 8. */
    if (G.glsl)
        w0 |= 1UL << 16;                /* GL_ARB_fragment_shader */
    /* [C] GLEngine cfg+0xb6 : unités d'image, +0xba : coordonnées.
       [A] Tiger Core Image blur, PC 05/12 : texture[8] et texture[9],
       coordonnées 0..5. La nouvelle capacité garde les anciens hôtes à 8
       samplers ARB même s'ils savent déjà GLSL à 16 unités d'image. */
    if (G.img_units > G.units)
        GLD_U16(cfg, 0xb6) = (unsigned short)G.img_units;
    GLD_U32(cfg, 0x124) |= w0;
    GLD_U32(cfg, 0x128) |= w1;
}

void pomppc_patch_caps(void *cfg)
{
    if (G.state <= 0 || !cfg)
        return;
    caps_probe((unsigned char *)cfg);
    {   /* POMPPC_GL_ANNOUNCE=0 : laisser l'annonce d'Apple intacte (comparaison) */
        const char *e = getenv("POMPPC_GL_ANNOUNCE");
        if (e && e[0] == '0')
            return;
    }
    caps_extensions((unsigned char *)cfg);
}

/* [C] Core Image Tiger _accel_load_screen_info 0x94375ad4..0x94375b24 :
 * après un ID inconnu, strncmp(GL_RENDERER, renderer_names) reconnaît ce
 * préfixe comme classe5, score200, ID interne CI0x22400. Cette classe garde
 * les formats dérivés des extensions réelles, sans le flag spécial ATI.
 * L'ID public GLI/CGL reste propre au plugin : aucun conflit de routage.
 * POMPPC_GL_CI_COMPAT=0 conserve le nom natif pour comparer la sélection. */
static int ci_compat_ready(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *e = getenv("POMPPC_GL_CI_COMPAT");
        enabled = !(e && e[0] == '0');
    }
    return enabled && G.state > 0 && G.prog && G.arb16 && G.surftex &&
           (G.q.caps & QGPU_CAP_GL) && (G.q.caps & QGPU_CAP_PROG_GETINFO) &&
           pb_available();
}

const char *pomppc_override_string(long name, const char *apple)
{
    static char renderer[64];
    if (G.state <= 0)
        return apple;
    switch (name) {
    case 0x1f00:
        return "POMPPC";
    case 0x1f01:
        if (ci_compat_ready())
            return "NVIDIA GeForce 6800 (POMPPC qgpu compatibility)";
        if (!renderer[0])
            snprintf(renderer, sizeof(renderer), "POMPPC qgpu (%s host GPU)",
                     (G.q.caps & QGPU_CAP_GL) ? "OpenGL" : "software");
        return renderer;
    case 0x1f02:
        /* GL_VERSION sort TEL QUEL de gldGetString : GLEngine ne le recoupe ni
           avec les bits d'extensions ni avec les limites (relevé
           docs/re/capacites-glengine.md §2). Autrement dit, c'est un simple
           strcpy — et donc une promesse que rien ne vérifie. On y met la plus
           haute version dont TOUTES les fonctions sont tenues. Le suffixe dit
           qui rend. Détail fonction par fonction : docs/re/version-extensions.md.
             1.5 : objets tampon (GLEngine, vérifiés jusqu'à glMapBuffer et
                   glGetBufferSubData), requêtes d'occlusion (v8, par nous),
                   les huit fonctions d'ombre (hôte v10) — scène gl15 ;
             1.4 : biais de LOD, textures de profondeur et ombre, couleur
                   secondaire, paramètres de point (G.tex14), crossbar
                   (G.xbar, device v12) — MIRRORED_REPEAT, stencil wrap,
                   mélange séparé et constant, brouillard par coordonnée,
                   glWindowPos, mipmaps automatiques l'étaient déjà
                   (docs/re/opengl-1.4.md) ;
             1.3 : cartes de cube (G.cube), CLAMP_TO_BORDER et compression
                   (G.tex13 ; aucun format listé, ce que 1.3 permet ; les
                   formats génériques relayés) — multitexture, combinaisons,
                   matrices transposées l'étaient déjà ; multiéchantillonnage
                   avec GL_SAMPLE_BUFFERS = 0, ce que 1.3 permet aussi ;
             1.2 : textures 3D (v10, G.tex3d), niveaux et bornes de LOD (v10,
                   relayés), spéculaire séparée sur les deux chemins (v11) —
                   tout le reste de 1.2 l'était déjà ;
             1.1 : sinon (device plus ancien, ou hôte sans QGPU_CAP_GL14). */
        if (getenv("POMPPC_GL_ANNOUNCE") && getenv("POMPPC_GL_ANNOUNCE")[0] == '0')
            return apple;
        if (!G.tex3d || G.q.version < 11)
            return "1.1 POMPPC-1.0";
        if (!G.cube || !G.tex13)
            return "1.2 POMPPC-1.0";
        if (!G.tex14 || !G.xbar)
            return "1.3 POMPPC-1.0";
        return G.v8 ? "1.5 POMPPC-1.0" : "1.4 POMPPC-1.0";
    default:
        return apple;
    }
}
