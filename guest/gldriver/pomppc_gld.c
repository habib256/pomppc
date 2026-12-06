/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 VERHILLE Arnaud */
/*
 * pomppc_gld.c — plugin OpenGL (« GLD ») de Tiger pour le GPU paravirtuel qgpu.
 *
 * GLEngine (OpenGL.framework) charge ce bundle comme un rendu « GLDriver* »
 * et l'appelle par les 63 points d'entrée gld* (docs/gpu-3d-tiger.md §5).
 * Le plugin est un MANDATAIRE du rendu logiciel d'Apple (GLDriver.bundle),
 * chargé ici en module privé : tout ce que le plugin ne sait pas accélérer
 * reste exact, parce que c'est le code d'Apple qui le fait.
 *
 * Trace (POMPPC_GLTRACE=dossier) : chaque appel gld* et chaque procédure de
 * rastérisation est journalisé, avec des vidages binaires des structures utiles
 * (contexte, sommets, état GL) pour en établir la disposition sur pièces.
 *
 * gldInitDispatch et gldUpdateDispatch portent en plus LE VERROU de la
 * géométrie : le bit 0 de leur valeur de retour décide, à chaque changement
 * d'état, si GLEngine transforme lui-même ou nous remet les sommets bruts
 * (docs/re/verification-tcl.md). Le verdict est rendu par pomppc_geom_dispatch.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <mach-o/dyld.h>
#include <crt_externs.h>
#include <sys/stat.h>

#include "pomppc_gld.h"

#define GLD_REAL_PATH \
    "/System/Library/Frameworks/OpenGL.framework/Versions/A/Resources/GLDriver.bundle/GLDriver"

const char *const pomppc_gld_names[GLD_COUNT] = {
#define X(n) #n,
    GLD_LIST
#undef X
};

void *pomppc_real[GLD_COUNT];

static pthread_once_t load_once = PTHREAD_ONCE_INIT;
static int loaded_ok;

/* ────────────────────────────── trace ────────────────────────────── */

static FILE *trace_fp;
static char trace_dir[256];
static int trace_on = -1;
static unsigned long dump_seq;
static pthread_mutex_t trace_mu = PTHREAD_MUTEX_INITIALIZER;

int pomppc_tracing(void)
{
    if (trace_on < 0) {
        const char *d = getenv("POMPPC_GLTRACE");
        char ws[256];
        trace_on = 0;
        /* 28/10 (Quartz Extreme) : le WindowServer n'a pas d'environnement à
           nous. Sans POMPPC_GLTRACE, /var/tmp/pomppc-gltrace (une ligne : un
           dossier) trace chaque processus dans <dossier>/<nom>-<pid>/. */
        if (!d || !*d) {
            FILE *f = fopen("/var/tmp/pomppc-gltrace", "r");
            if (f) {
                char base[200];
                if (fgets(base, sizeof(base), f)) {
                    char **av = *_NSGetArgv();
                    const char *nm = (av && av[0]) ? av[0] : "?";
                    const char *sl = strrchr(nm, '/');
                    base[strcspn(base, "\r\n")] = 0;
                    snprintf(ws, sizeof(ws), "%s/%s-%d", base, sl ? sl + 1 : nm, (int)getpid());
                    mkdir(base, 0777);
                    mkdir(ws, 0777);
                    d = ws;
                }
                fclose(f);
            }
        }
        if (d && *d) {
            char p[300];
            snprintf(trace_dir, sizeof(trace_dir), "%s", d);
            snprintf(p, sizeof(p), "%s/trace.txt", d);
            trace_fp = fopen(p, "a");
            if (trace_fp) {
                setvbuf(trace_fp, 0, _IOLBF, 0);
                trace_on = 1;
            }
        }
    }
    return trace_on;
}

void pomppc_log(const char *fmt, ...)
{
    va_list ap;
    if (!pomppc_tracing())
        return;
    pthread_mutex_lock(&trace_mu);
    va_start(ap, fmt);
    vfprintf(trace_fp, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&trace_mu);
}

/* Vidage binaire dans le dossier de trace ; renvoie le numéro de vidage. */
unsigned long pomppc_dump(const char *tag, const void *p, unsigned long len)
{
    char path[400];
    FILE *f;
    unsigned long n;
    if (!pomppc_tracing() || !p)
        return 0;
    pthread_mutex_lock(&trace_mu);
    n = ++dump_seq;
    pthread_mutex_unlock(&trace_mu);
    snprintf(path, sizeof(path), "%s/%04lu-%s.bin", trace_dir, n, tag);
    f = fopen(path, "wb");
    if (f) {
        fwrite(p, 1, len, f);
        fclose(f);
    }
    pomppc_log("  [vidage %04lu %s %lu octets @%p]\n", n, tag, len, p);
    return n;
}

const char *pomppc_proc_name(int slot);
#define proc_name pomppc_proc_name
const char *pomppc_proc_name(int slot)
{
    static const char *n[PROC_COUNT] = {
        "Accum", "Clear", "ReadPixels", "DrawPixels", "CopyPixels", "RenderBitmap",
        "RenderPoints", "RenderLines", "RenderLineStrip", "RenderLineLoop",
        "RenderPolygon", "RenderTriangles", "RenderTriangleFan", "RenderTriangleStrip",
        "RenderQuads", "RenderQuadStrip", "RenderPointsPtr", "RenderLinesPtr",
        "RenderPolygonPtr", "RenderVertexBuffer", "BeginPrimitiveBuffer",
        "EndPrimitiveBuffer", "Swap58", "Swap5c", "Swap60", "Noop64", "Proc68",
        "Proc6c", "RenderVertexArray", "CopyTexSubImage", "ModifyTexSubImage",
        "GenerateTexMipmaps", "BufferSubData", "Proc84", "Proc88", "Proc8c",
    };
    return (slot >= 0 && slot < PROC_COUNT) ? n[slot] : "?";
}

/* POMPPC_GL_T3DDUMP lu une fois (A5) : le getenv de Darwin 8 balaie environ à
   chaque appel, et gldCreateTextureLevel le payait à chaque niveau de texture. */
static int t3d_dump(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("POMPPC_GL_T3DDUMP") != 0;
    return on;
}

static void dump_vertices(const char *tag, const unsigned char *v, unsigned long n)
{
    unsigned long i;
    if (n > 8)
        n = 8;
    if (getenv("POMPPC_GLTRACE_VERTS"))
        pomppc_dump(tag, v, n * GLD_VERTEX_SIZE);
    for (i = 0; i < n; i++) {
        const float *f = (const float *)(v + i * GLD_VERTEX_SIZE);
        pomppc_log("    v%lu xyzw=(%g %g %g %g) +30 rgba=(%g %g %g %g) +40=(%g %g %g %g)\n",
                   i, f[0], f[1], f[2], f[3], f[12], f[13], f[14], f[15],
                   f[16], f[17], f[18], f[19]);
    }
}

static void trace_proc(int id, unsigned long *a);

/* Crochet appelé par chaque trampoline ; renvoie la fonction à appeler. */
void *pomppc_pre(int id, unsigned long *a)
{
    if (id < 1000) {
        void *ours;
        if (!pomppc_load_real())
            return 0;            /* impossible : GLEngine ne nous appelle qu'après Initialize */
        if (pomppc_tracing())
            pomppc_log("gld%s(%08lx %08lx %08lx %08lx %08lx %08lx)\n",
                       id < GLD_COUNT ? pomppc_gld_names[id] : "?",
                       a[0], a[1], a[2], a[3], a[4], a[5]);
        /* Quelques entrées sont RÉALISÉES par le plugin et non transmises : le
           rendu d'Apple n'y répond que par un bouchon (requêtes d'occlusion).
           Le trampoline saute dans ce qu'on rend ici, avec les arguments
           d'origine — pas besoin d'une fonction C exportée, donc pas besoin de
           toucher à gld_tramp.s, qui est engendré. */
        ours = pomppc_gld_override(id);
        return ours ? ours : pomppc_real[id];
    }
    id -= 1000;
    if (pomppc_tracing())
        trace_proc(id, a);
    return pomppc_proc_pre(id, a);
}

static void trace_proc(int id, unsigned long *a)
{
    pomppc_log("  proc %s(%08lx %08lx %08lx %08lx %08lx)\n", proc_name(id),
               a[0], a[1], a[2], a[3], a[4]);
    switch (id) {
    case PROC_RenderTriangles:
    case PROC_RenderTriangleStrip:
    case PROC_RenderQuads:
    case PROC_RenderPolygon:
        dump_vertices("tri", (const unsigned char *)a[1], a[2]);
        break;
    case PROC_RenderTriangleFan:
        dump_vertices("fan-hub", (const unsigned char *)a[1], 1);
        dump_vertices("fan", (const unsigned char *)a[2], a[3]);
        break;
    case PROC_RenderQuadStrip:
        dump_vertices("qstrip", (const unsigned char *)a[1], a[2]);
        break;
    case PROC_RenderLines: case PROC_RenderLineStrip: case PROC_RenderLineLoop:
    case PROC_RenderPoints:
        dump_vertices("lp", (const unsigned char *)a[1], a[2]);
        break;
    case PROC_RenderLinesPtr: case PROC_RenderPointsPtr: {
        unsigned long i, *pp = (unsigned long *)a[1];
        for (i = 0; i < a[2] && i < 8; i++)
            dump_vertices("lpptr", (const unsigned char *)pp[i], 1);
        break;
    }
    case PROC_RenderPolygonPtr: {
        unsigned long i, *pp = (unsigned long *)a[1];
        for (i = 0; i < a[2] && i < 8; i++)
            dump_vertices("polyptr", (const unsigned char *)pp[i], 1);
        break;
    }
    case PROC_Clear: {
        static int once;
        const unsigned char *ctx = (const unsigned char *)a[0];
        unsigned long gls = GLD_U32(ctx, 0x0c);
        if (!once && gls) {
            /* Contrôle du verrou T&L au moment du dessin : gctx+0x468c est le
               bloc de configuration retenu par GLEngine, gctx+0x7580/0x7581 la
               copie qu'en fait _gleInitGLIState (capacites-glengine.md §5.1). */
            const unsigned char *g = (const unsigned char *)(gls - 0x360);
            unsigned long cfg = GLD_U32(g, 0x468c);
            pomppc_log("  [verrou] gctx=%p cfg(468c)=%08lx cfg+78..7b=%02x %02x %02x %02x"
                       " gctx+7580=%u gctx+7581=%u\n", (void *)g, cfg,
                       cfg ? GLD_U8(cfg, 0x78) : 0, cfg ? GLD_U8(cfg, 0x79) : 0,
                       cfg ? GLD_U8(cfg, 0x7a) : 0, cfg ? GLD_U8(cfg, 0x7b) : 0,
                       GLD_U8(g, 0x7580), GLD_U8(g, 0x7581));
        }
        if (once++ < 1 || getenv("POMPPC_GLTRACE_STATE")) {
            unsigned long units = GLD_U32(ctx, 0x10);
            /* 0x5400 : le bloc va au moins jusqu'à GS+0x4310, et les sondes de
               docs/re/tableaux-de-sommets.md §7 lisent GS+0x4700/0x4a70/0x50c0. */
            pomppc_dump("clear-glstate", (void *)gls, 0x5400);
            pomppc_dump("clear-ctx", ctx, 0x704);
            /* les 0x360 octets qui PRÉCÈDENT le bloc pilote (gctx+0x000 …
               gctx+0x35f) : attributs courants hors glBegin — coordonnées de
               texture gctx+0x120+u·0x10, couleur gctx+0x2a0, normale gctx+0x2b0
               (tableaux-de-sommets.md §5.9). Trace seulement. */
            pomppc_dump("clear-gctxlow", (void *)(gls - 0x360), 0x360);
            /* objets désignés par des pointeurs du bloc : tableau de sommets
               courant (GS+0x4700), matériaux avant/arrière (GS+0x4a70/0x4a74),
               pipeline program courant (GS+0x50c0). */
            if (gls) {
                if (GLD_U32(gls, 0x4700))
                    pomppc_dump("clear-vao", (void *)GLD_U32(gls, 0x4700), 0x600);
                if (GLD_U32(gls, 0x4a70))
                    pomppc_dump("clear-matf", (void *)GLD_U32(gls, 0x4a70), 0x240);
                if (GLD_U32(gls, 0x4a74))
                    pomppc_dump("clear-matb", (void *)GLD_U32(gls, 0x4a74), 0x240);
                if (GLD_U32(gls, 0x50c0))
                    pomppc_dump("clear-pp", (void *)GLD_U32(gls, 0x50c0), 0x520);
            }
            /* objet texture GLEngine lié à l'unité 0, cible 2D (indice 3) */
            if (units && GLD_U32(units, 3 * 4)) {
                unsigned long t = GLD_U32(units, 3 * 4);
                pomppc_dump("clear-tex2d", (void *)t, 0x200);
                pomppc_log("  texobj unité0/2D = %08lx\n", t);
            }
        }
        break;
    }
    case PROC_Swap58: {
        const unsigned char *ctx = (const unsigned char *)a[0];
        unsigned long w = GLD_U32(ctx, 0x1c), h = GLD_U32(ctx, 0x20);
        pomppc_dump("swap-ctx", ctx, 0x704);
        pomppc_dump("swap-glsdrawable", (void *)GLD_U32(ctx, 4), 0x100);
        if (GLD_U32(ctx, 0x88))
            pomppc_dump("swap-depth", (void *)GLD_U32(ctx, 0x88), w * h * 4);
        if (GLD_U32(ctx, 0x74))
            pomppc_dump("swap-color", (void *)GLD_U32(ctx, 0x74), w * h * 4);
        if (t3d_dump()) {
            /* Sonde des cibles de texture (docs/re/textures-3d.md) : état GL
               entier, table des textures liées de l'unité 0 (5 cibles), et
               chaque objet texture lié avec ses paramètres et ses données. */
            const unsigned char *units = (const unsigned char *)GLD_U32(ctx, 0x10);
            int k, l;
            pomppc_dump("swap-glstate", (void *)GLD_U32(ctx, 0x0c), 0x5400);
            for (k = 0; units && k < 5; k++) {
                unsigned char *dt = (unsigned char *)GLD_U32(units, k * 4);
                char tag[32];
                pomppc_log("  unité 0, emplacement %d : %08lx\n", k, (unsigned long)dt);
                if (!dt)
                    continue;
                sprintf(tag, "swap-dt%d", k);
                pomppc_dump(tag, dt, 0x600);
                if (GLD_U32(dt, 0))
                    { sprintf(tag, "swap-prm%d", k); pomppc_dump(tag, (void *)GLD_U32(dt, 0), 0x1000); }
                for (l = 0; l < 2; l++) {
                    const unsigned char *lv = dt + 0x78 + l * 0x74;
                    if (GLD_U32(lv, 0x10))
                        { sprintf(tag, "swap-dt%d-niv%d", k, l);
                          pomppc_dump(tag, (void *)GLD_U32(lv, 0x10), 0x100); }
                }
            }
        }
        break;
    }
    default:
        break;
    }
}

/* ─────────────────────── chargement du rendu réel ─────────────────────── */

static void load_real(void)
{
    NSObjectFileImage img;
    NSModule mod;
    int i;

    if (NSCreateObjectFileImageFromFile(GLD_REAL_PATH, &img) != NSObjectFileImageSuccess) {
        pomppc_log("POMPPC: impossible d'ouvrir %s\n", GLD_REAL_PATH);
        return;
    }
    mod = NSLinkModule(img, GLD_REAL_PATH,
                       NSLINKMODULE_OPTION_PRIVATE | NSLINKMODULE_OPTION_RETURN_ON_ERROR);
    if (!mod) {
        pomppc_log("POMPPC: NSLinkModule a échoué\n");
        return;
    }
    for (i = 0; i < GLD_COUNT; i++) {
        char sym[64];
        NSSymbol s;
        snprintf(sym, sizeof(sym), "_gld%s", pomppc_gld_names[i]);
        s = NSLookupSymbolInModule(mod, sym);
        pomppc_real[i] = s ? NSAddressOfSymbol(s) : 0;
        if (!pomppc_real[i]) {
            pomppc_log("POMPPC: symbole réel manquant %s\n", sym);
            return;
        }
    }
    loaded_ok = 1;
    pomppc_log("POMPPC: rendu logiciel Apple chargé en privé (%d points d'entrée)\n", GLD_COUNT);
}

int pomppc_load_real(void)
{
    pthread_once(&load_once, load_real);
    return loaded_ok;
}

/* ────────────────────────────── surcharges C ────────────────────────────── */

typedef long (*gld8_fn)(long, long, long, long, long, long, long, long);

long pomppc_call_real(int idx, long a, long b, long c, long d, long e, long f, long g, long h)
{
    if (!pomppc_load_real())
        return 0x2710;                       /* kCGLBadAttribute : plugin inutilisable */
    return ((gld8_fn)pomppc_real[idx])(a, b, c, d, e, f, g, h);
}

#define FWD8(idx) pomppc_call_real(idx, a, b, c, d, e, f, g, h)

/* Un second exemplaire du plugin dans le même processus — celui d'Extensions
   est chargé par l'IOGLBundleName de l'accélérateur, et une copie a pu rester
   dans Resources (installation d'avant la tâche 4.2) : GLEngine rejette le
   second, dont l'identifiant 0x77 est déjà pris, mais seulement APRÈS avoir
   appelé son gldInitializeLibrary (_glepValidatePlugin). Il ne doit donc
   rien ouvrir. Le propriétaire se signale par son pid dans l'environnement :
   un processus fils en hérite sans avoir le même pid, et un plugin déchargé
   puis rechargé retire la marque dans gldTerminateLibrary. */
#define OWNER_ENV "POMPPC_GLD_OWNER"
static int second_copy;

/* F3 — LE MARQUEUR NE SE RÉÉCRIT PLUS À CHAQUE CHARGEMENT DE RENDERER.
 *
 * gldInitializeLibrary est appelée une fois PAR ÉCRAN, et chaque appel faisait
 * un setenv ; gldTerminateLibrary faisait un unsetenv. Or setenv/unsetenv
 * RÉALLOUENT `environ` : un autre fil en plein getenv (et, avant P17, il y en
 * avait un par lot de dessin) lisait de la mémoire libérée.
 *
 * Deux exemplaires du plugin dans le même processus sont deux IMAGES
 * distinctes : un static ne les relie pas, seul l'environnement le peut. On
 * garde donc le marqueur, mais :
 *   — `owner_once` : le setenv n'a lieu qu'UNE fois par image, à l'entrée en
 *     vie de la bibliothèque, quand GLEngine est encore mono-fil ;
 *   — `gld_live` : les chargements de renderer suivants de la MÊME image ne
 *     touchent plus à l'environnement du tout ;
 *   — plus d'unsetenv : il tombait à la fin, quand des fils GL tournent encore.
 *     Il ne servait qu'au cas « plugin déchargé puis rechargé dans le même
 *     processus » ; `gld_owner_mine` le couvre — une image qui a posé le
 *     marqueur se reconnaît elle-même et se rouvre. Un processus fils n'a pas
 *     le même pid, donc la marque héritée ne l'inhibe pas : règle d'origine.
 */
static pthread_once_t owner_once = PTHREAD_ONCE_INIT;
static pthread_once_t atfork_once = PTHREAD_ONCE_INIT;
static int gld_live;                    /* CETTE image a le backend ouvert */
static int gld_owner_mine;              /* CETTE image a posé le marqueur */

static void owner_mark(void)
{
    char pid[16];
    snprintf(pid, sizeof(pid), "%d", (int)getpid());
    gld_owner_mine = 1;
    setenv(OWNER_ENV, pid, 1);
}

/* P8 — fork() SANS exec (Safari et WebKit lancent leurs aides ainsi).
 *
 * L'enfant hérite de la tranche MAPPÉE — de la mémoire de device, partagée et
 * non copiée —, du port Mach du kext et de tout l'état du plugin : il écrirait
 * dans le MÊME flux que son père, et sa première soumission ferait exécuter
 * deux fois la trame du père.
 *
 * `prepare` prend les deux verrous dans l'ORDRE DU FICHIER (G.mu → trace_mu),
 * sans quoi l'enfant les hériterait peut-être pris par un fil qui n'existe
 * plus. Le handler enfant ne libère RIEN (ni malloc, ni IOServiceClose : le
 * user client est celui du père) : il oublie, puis rend les deux verrous. */
static void atfork_prepare(void)
{
    pomppc_backend_prepare_fork();      /* G.mu */
    pthread_mutex_lock(&trace_mu);
}

static void atfork_parent(void)
{
    pthread_mutex_unlock(&trace_mu);
    pomppc_backend_parent_fork();       /* G.mu */
}

static void atfork_child(void)
{
    /* Le fichier de trace est celui du père : ne pas s'y ajouter. */
    trace_on = 0;
    trace_fp = 0;
    pthread_mutex_unlock(&trace_mu);
    pomppc_backend_forget();            /* coupe l'accélération, rend G.mu */
}

/* On pose les handlers une seule fois, à la première entrée en vie. */
static void atfork_install(void)
{
    pthread_atfork(atfork_prepare, atfork_parent, atfork_child);
}

long gldInitializeLibrary(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r;
    char pid[16];
    const char *owner = getenv(OWNER_ENV);

    snprintf(pid, sizeof(pid), "%d", (int)getpid());
    second_copy = gld_live ||
                  (owner && strcmp(owner, pid) == 0 && !gld_owner_mine);
    pomppc_log("gldInitializeLibrary(%08lx %08lx %08lx %08lx %08lx) pid %d%s\n",
               a, b, c, d, e, (int)getpid(),
               second_copy ? " : second exemplaire du plugin, inactif" : "");
    r = FWD8(GLD_InitializeLibrary);
    /* 29/10 (Quartz Extreme, P2) : services d'OpenGL.framework passés par
       GLEngine (_glepValidatePlugin) — d = glcDoNonSimpleFlush,
       e = glcBindSurface ; c est le masque des écrans de notre accélérateur,
       a la table des services par écran (docs/re/accelerateur-iokit.md §4). */
    if (!second_copy)
        pomppc_set_glc((unsigned long)a, (unsigned long)c, (unsigned long)d, (unsigned long)e);
    if (!second_copy) {
        gld_live = 1;
        pthread_once(&owner_once, owner_mark);
        pomppc_backend_init();
    }
    return r;
}

long gldTerminateLibrary(long a, long b, long c, long d, long e, long f, long g, long h)
{
    pomppc_log("gldTerminateLibrary()%s\n", second_copy ? " (second exemplaire)" : "");
    if (!second_copy) {
        pomppc_backend_fini();
        gld_live = 0;
        /* F3 : plus d'unsetenv ici. La marque reste, et c'est sans
           conséquence : elle ne porte que notre pid. */
    }
    return FWD8(GLD_TerminateLibrary);
}

long gldGetVersion(long *maj, long *min, long *rev, long *id)
{
    long r = pomppc_call_real(GLD_GetVersion, (long)maj, (long)min, (long)rev, (long)id, 0, 0, 0, 0);
    /* L'identifiant (octet 0xff00) doit être unique parmi les plugins chargés
       (_glepValidatePlugin) : 0x200 est celui du GLDriver d'Apple. */
    *id = (*id & ~0xff00L) | POMPPC_PLUGIN_ID;
    pomppc_log("gldGetVersion -> %ld.%ld.%ld id 0x%lx\n", *maj, *min, *rev, *id);
    return r;
}

long gldGetRendererInfo(unsigned char *info, long mask, long c, long d, long e, long f, long g, long h)
{
    long a = (long)info, b = mask;
    long r = FWD8(GLD_GetRendererInfo);
    if (r == 0)
        pomppc_patch_renderer_info(info);
    pomppc_log("gldGetRendererInfo(mask %lx) -> %ld id %08lx flags %08lx\n", mask, r,
               GLD_U32(info, 4), GLD_U32(info, 8));
    return r;
}

long gldChoosePixelFormat(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r;
    const long *attrs = (const long *)b;
    /* gliChoosePixelFormat (GLEngine) ne passe que a et b : le reste est
       ce qui traînait dans les registres (relevé du 28/10) */
    pomppc_log("gldChoosePixelFormat(%08lx %08lx)\n", a, b);
    if (b) {
        const long *at = (const long *)b;
        int i;
        pomppc_log("  attributs :");
        for (i = 0; i < 40 && at[i]; i++)
            pomppc_log(" %ld", at[i]);
        pomppc_log("\n");
    }
    /* Le GLDriver d'Apple ne connaît ni nos identifiants ni les demandes
       accéléré / plein écran / no-recovery : copie traduite, jamais le tableau
       de GLEngine. */
    {
        long copy[256];
        if (b && pomppc_translate_attribs((const long *)b, copy, 256))
            b = (long)copy;
        r = FWD8(GLD_ChoosePixelFormat);
    }
    if (r == 0 && a)
        pomppc_patch_pixel_list(*(void **)a, attrs);
    pomppc_log("  -> %ld\n", r);
    /* 28/10 (Quartz Extreme) : chaque format rendu, 0x34 octets — le
       compositeur du WindowServer en lit +08, +10, +18, +1c, +22 et +30 */
    if (r == 0 && a && pomppc_tracing()) {
        const unsigned char *pf = *(const unsigned char **)a;
        int n;
        for (n = 0; pf && n < 16; pf = (const unsigned char *)GLD_U32(pf, 0), n++) {
            int k;
            pomppc_log("  pf %d @%08lx :", n, (unsigned long)pf);
            for (k = 0; k < 0x34; k += 4)
                pomppc_log(" %08lx", GLD_U32(pf, k));
            pomppc_log("\n");
        }
        if (!*(void **)a)
            pomppc_log("  aucun format\n");
    }
    return r;
}

long gldDestroyPixelFormat(long a, long b, long c, long d, long e, long f, long g, long h)
{
    pomppc_log("gldDestroyPixelFormat(%08lx)\n", a);
    /* [C] GLDriver Tiger 0x499c..0x49cc : vérifie non NULL puis free(a),
       sans lire les champs. Le masque public ne demande pas de restauration. */
    pomppc_unpatch_pixel_list((void *)a);
    return FWD8(GLD_DestroyPixelFormat);
}

long gldCreateContext(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r;
    unsigned long display_mask = b ? GLD_U32((void *)b, POMPPC_PF_DISPLAY_MASK) : 0;
    /* [C] GLDriver Tiger gldCreateContext 0x1d58..0x20b0 et son validateur
       0x49d0..0x4b20 ne lisent pas le masque +0x30. Le conserver tel quel :
       CGL copie les formats et ne garde pas l'adresse de la liste de Choose.
       Ne pas le recalculer au retour (un masque explicite peut être réduit). */
    pomppc_unpatch_pixel_format((void *)b);
    r = FWD8(GLD_CreateContext);
    pomppc_patch_pixel_format((void *)b);
    if (b)
        GLD_U32((void *)b, POMPPC_PF_DISPLAY_MASK) = display_mask;
    pomppc_log("gldCreateContext(%08lx %08lx %08lx %08lx %08lx %08lx %08lx) -> %ld ctx %08lx\n",
               a, b, c, d, e, f, g, r, a ? *(long *)a : 0);
    /* 5ᵉ argument = bloc de configuration (docs/re/capacites-glengine.md §4) :
       GLEngine l'a mis à zéro, le GLDriver d'Apple vient d'y poser les limites,
       les 79 bits d'extensions et les quatre octets de capacités +0x78..+0x7b.
       On le vide APRÈS l'appel, sinon on ne lirait que des zéros. */
    /* Limites annoncées : GL_MAX_TEXTURE_UNITS / _IMAGE_UNITS / _COORDS
       (+0xb4, +0xb6, +0xba, docs/re/capacites-glengine.md §4) sont celles du
       GLDriver d'Apple (8) ; l'hôte n'en tient que QGPU_MAX_UNITS. Les abaisser
       ICI, avant que GLEngine les lise, évite que l'application allume une
       5ᵉ unité que nous ne pouvons que rendre en logiciel (UT2004, 22/09). */
    if (r == 0 && e && pomppc_accel_enabled()) {
        unsigned char *cfg = (unsigned char *)e;
        unsigned short u = (unsigned short)pomppc_backend_units();
        unsigned short uf = (unsigned short)pomppc_backend_fixed_units();
        /* +b4 = GL_MAX_TEXTURE_UNITS, le pipeline fixe : 4 sur un hôte NVIDIA
           (QGPU_CAP_FIXED4) ; images et coordonnées gardent les 8 du device. */
        if (GLD_U16(cfg, 0xb4) > uf) GLD_U16(cfg, 0xb4) = uf;
        if (GLD_U16(cfg, 0xb6) > u) GLD_U16(cfg, 0xb6) = u;
        if (GLD_U16(cfg, 0xba) > u) GLD_U16(cfg, 0xba) = u;
    }
    if (r == 0 && e && pomppc_tracing()) {
        const unsigned char *cfg = (const unsigned char *)e;
        pomppc_dump("cfg", cfg, 0x200);
        pomppc_log("  cfg +78..7b = %02x %02x %02x %02x ; +b4 unités=%u +b6=%u +ba=%u ; "
                   "+bc taille max=%u\n",
                   GLD_U8(cfg, 0x78), GLD_U8(cfg, 0x79), GLD_U8(cfg, 0x7a), GLD_U8(cfg, 0x7b),
                   GLD_U16(cfg, 0xb4), GLD_U16(cfg, 0xb6), GLD_U16(cfg, 0xba),
                   GLD_U16(cfg, 0xbc));
        pomppc_log("  cfg ext +124=%08lx +128=%08lx +12c=%08lx ; +00=%08lx +08=%08lx "
                   "+0c=%08lx +10=%08lx\n",
                   GLD_U32(cfg, 0x124), GLD_U32(cfg, 0x128), GLD_U32(cfg, 0x12c),
                   GLD_U32(cfg, 0x00), GLD_U32(cfg, 0x08), GLD_U32(cfg, 0x0c),
                   GLD_U32(cfg, 0x10));
    }
    /* Le bloc de configuration est rempli par le GLDriver d'Apple pendant
       l'appel ci-dessus : c'est APRÈS qu'on l'ajuste à ce que la chaîne tient
       (docs/re/version-extensions.md). */
    if (r == 0 && e)
        pomppc_patch_caps((void *)e);
    if (r == 0 && a && *(long *)a) {
        /* Reste du 29/09 — pthread_atfork ne se retire pas, et ses rappels
           vivent dans NOTRE image. Posés dans gldInitializeLibrary, ils
           survivaient au plugin quand GLEngine le rejetait juste après
           (_glepValidatePlugin : version, identifiant déjà pris) et le
           démappait : le fork() suivant sautait dans le vide. Un premier
           contexte prouve que le plugin a été retenu ; un fork antérieur n'a
           rien à protéger (aucun flux n'a encore été écrit). Reste possible :
           un plugin retenu puis déchargé avant la fin du processus — GLEngine
           ne le fait pas (docs/re/accelerateur-iokit.md). */
        if (!second_copy)
            pthread_once(&atfork_once, atfork_install);
        pomppc_context_created((void *)*(long *)a);
        /* 5ᵉ argument = bloc de configuration. Le chemin brut y pose cfg+0x79
           (valeur initiale du verrou T&L) et y publiera son descripteur de
           sortie de sommet en cfg+0x11c (docs/re/verification-tcl.md §8). */
        pomppc_geom_context((void *)*(long *)a, (void *)e);
    }
    return r;
}

long gldDestroyContext(long a, long b, long c, long d, long e, long f, long g, long h)
{
    pomppc_log("gldDestroyContext(%08lx)\n", a);
    pomppc_context_destroyed((void *)a);
    return FWD8(GLD_DestroyContext);
}

long gldAttachDrawable(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r;
    int ws = b == 80 && pomppc_ws_process();
    /* 30/10 : sous QE, même fenêtre cachée rattachée (IndirectX) : rien ne
       change, ni relecture ni nouveau tampon (pomppc_qe_same) */
    if (b == 80 && !ws && pomppc_qe_same((void *)a, (const unsigned long *)c)) {
        pomppc_log("gldAttachDrawable(%08lx %08lx %08lx %08lx) -> 0 (QE, même fenêtre cachée)\n",
                   a, b, c, d);
        return 0;
    }
    pomppc_lazy_flush((void *)a);       /* avant que les tampons changent */
    /* 29/10 : la surface d'écran du WindowServer garde son tampon d'une passe
       à l'autre, l'image reste sur l'hôte : pas de relecture */
    if (!ws)
        pomppc_before_buffers_change((void *)a);
    /* 28/10 (Quartz Extreme) : dans le WindowServer, la surface de l'écran
       (type 80) ne passe jamais par le GLDriver d'Apple — son
       glsAssignDrawable appellerait CGSGetSurfaceBounds, donc le serveur,
       c'est-à-dire lui-même (interblocage). Elle est attachée en plein écran,
       à la zone de sa forme (pomppc_ws_region). */
    if (ws) {
        r = pomppc_attach_fullscreen((void *)a);
        if (r >= 0 && r <= 3)
            pomppc_ws_region((void *)a, (const unsigned long *)c);
    } else if (b == 90)
        r = pomppc_attach_pbuffer((void *)a, (const void *)c);
    else if (b == 54)
        r = pomppc_attach_fullscreen((void *)a);
    else if (b == 80 && (r = pomppc_qe_attach((void *)a, (const unsigned long *)c)) != -1)
        b = 54;                         /* QE P2 : tampon privé, comme le plein écran */
    else
        r = FWD8(GLD_AttachDrawable);
    pomppc_log("gldAttachDrawable(%08lx %08lx %08lx %08lx) -> %ld\n", a, b, c, d, r);
    pomppc_drawable_attached((void *)a, b, r);
    return r;
}

long gldInitDispatch(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r;
    pomppc_lazy_flush((void *)a);       /* Apple rattrape d'abord ce qu'on lui a tu */
    r = FWD8(GLD_InitDispatch);
    pomppc_log("gldInitDispatch(%08lx %08lx %08lx) -> %ld\n", a, b, c, r);
    pomppc_hook_procs((void *)a, (void **)b);
    /* LE VERROU de la géométrie : GLEngine relit le bit 0 de cette valeur à
       chaque changement d'état (_gleUpdateDispatchCodeChange, GLEngine 0xc8d20).
       Hors domaine, on rend le retour d'Apple tel quel et il reprend tout le
       travail — c'est le repli, vérifié exact. */
    {
        long bits = pomppc_geom_dispatch((void *)a, 0);
        if (bits)
            pomppc_log("  géométrie brute : +%ld\n", bits);
        return r | bits;
    }
}

long gldUpdateDispatch(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r;
    /* 0x80 : le tampon de dessin change (gldSetDrawBufferPtrs chez Apple) */
    int buf = c && (*(unsigned long *)c & 0x80);
    int apple = 1;                      /* le GLDriver d'Apple a-t-il récrit la table ? */
    {
        /* 21/10 (POMPPC_GL_DISPLOCK) : le cas courant sous un seul verrou ;
           mêmes effets, mêmes lignes de trace que ci-dessous */
        long bits;
        if (!buf && pomppc_update_dispatch_fast((void *)a, (void **)b, (unsigned long *)c,
                                                &r, &bits)) {
            if (trace_on)
                pomppc_log("gldUpdateDispatch(%08lx %08lx changes %08lx) -> %ld%s\n", a, b,
                           c ? *(unsigned long *)c : 0, r, " (gardé)");
            if (bits && trace_on)
                pomppc_log("  géométrie brute : +%ld\n", bits);
            return r | bits;
        }
    }
    if (pomppc_lazy_update((void *)a, (void **)b, (unsigned long *)c, &r)) {
        /* Transmission paresseuse : Apple n'est appelé que sous 0x80 ; sinon
           les changements sont cumulés et lui seront transmis juste avant
           qu'une de ses procédures travaille (docs/re/dispatch-paresseux.md). */
        apple = buf;
        if (trace_on)                   /* 03/10 : -1 (pas encore lu) ou 1 */
            pomppc_log("gldUpdateDispatch(%08lx %08lx changes %08lx) -> %ld%s\n", a, b,
                       c ? *(unsigned long *)c : 0, r, buf ? "" : " (gardé)");
    } else {
        pomppc_unhook_procs((void *)a, (void **)b);
        r = FWD8(GLD_UpdateDispatch);
        pomppc_log("gldUpdateDispatch(%08lx %08lx changes %08lx) -> %ld\n", a, b,
                   c ? *(unsigned long *)c : 0, r);
    }
    if (buf)
        pomppc_after_draw_buffer_change((void *)a);
    {
        /* POMPPC_GL_DISPONE éteint : pomppc_hook_procs puis pomppc_geom_dispatch,
           comme avant ; allumé, une passe sous un seul verrou */
        long bits = pomppc_hook_and_dispatch((void *)a, (void **)b,
                                             (const unsigned long *)c, apple);
        if (bits && trace_on)
            pomppc_log("  géométrie brute : +%ld\n", bits);
        return r | bits;
    }
}

long gldFlush(long a, long b, long c, long d, long e, long f, long g, long h)
{
    pomppc_log("gldFlush(%08lx)\n", a);
    pomppc_sync_to_sw((void *)a);
    return FWD8(GLD_Flush);
}

long gldFinish(long a, long b, long c, long d, long e, long f, long g, long h)
{
    pomppc_log("gldFinish(%08lx)\n", a);
    pomppc_sync_to_sw((void *)a);
    return FWD8(GLD_Finish);
}

/* ───── textures : le plugin suit leurs modifications pour les recopier sur l'hôte ───── */

long gldCreateTexture(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r = FWD8(GLD_CreateTexture);
    if (r == 0 && b && *(long *)b)
        pomppc_texture_created((void *)*(long *)b);
    return r;
}

long gldDeleteTexture(long a, long b, long c, long d, long e, long f, long g, long h)
{
    pomppc_texture_deleted((void *)b);
    return FWD8(GLD_DeleteTexture);
}

long gldCreateTextureLevel(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r;
    if (t3d_dump()) {
        /* Sonde (docs/re/textures-3d.md) : arguments bruts, et 0x80 octets
           derrière chacun qui ressemble à un pointeur. */
        long v[8] = { a, b, c, d, e, f, g, h };
        int k;
        char tag[32];
        pomppc_log("gldCreateTextureLevel(%08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx)\n",
                   a, b, c, d, e, f, g, h);
        for (k = 0; k < 8; k++)
            if ((unsigned long)v[k] > 0x10000UL && (unsigned long)v[k] < 0x80000000UL &&
                !((unsigned long)v[k] & 3)) {
                sprintf(tag, "ctl-arg%d", k);
                pomppc_dump(tag, (void *)v[k], 0x80);
            }
    }
    r = FWD8(GLD_CreateTextureLevel);
    pomppc_texture_changed((void *)b, 1);
    return r;
}

long gldModifyTextureLevel(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r = FWD8(GLD_ModifyTextureLevel);
    pomppc_texture_changed((void *)b, 1);
    return r;
}

long gldDeleteTextureLevel(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r = FWD8(GLD_DeleteTextureLevel);
    pomppc_texture_changed((void *)b, 1);
    return r;
}

/* (ctx, texture, quoi, valeur) : 0x80 = un paramètre (filtre, répétition),
   relu à chaque dessin ; tout le reste peut toucher aux niveaux. */
long gldModifyTexture(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r = FWD8(GLD_ModifyTexture);
    pomppc_texture_changed((void *)b, c != 0x80);
    return r;
}

long gldGetInteger(long a, long b, long c, long d, long e, long f, long g, long h)
{
    long r = FWD8(GLD_GetInteger);
    pomppc_log("gldGetInteger(%08lx %08lx %08lx) -> %ld\n", a, b, c, r);
    return r;
}

const char *gldGetString(long a, long name, long c, long d, long e, long f, long g, long h)
{
    long b = name;
    const char *s = (const char *)FWD8(GLD_GetString);
    const char *o = pomppc_override_string(name, s);
    pomppc_glsl_hook((void *)a);        /* v21 : préprocesseur GLSL de GLEngine */
    pomppc_log("gldGetString(%08lx %lx) -> %s\n", a, name, o ? o : "(nul)");
    return o;
}
