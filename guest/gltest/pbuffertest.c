/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 VERHILLE Arnaud */
/* Sonde Tiger : pbuffers RECT RGBA, conservation A -> B -> A et texture.
 * [B] SDK 10.4u, OpenGL.h : CGLCreate/Set/TexImagePBuffer.
 * [C] OpenGL 10.4.11, CGLSetPBuffer : drawable 90 ; CGLTexImagePBuffer :
 * parametre 997. Cette sonde utilise exclusivement les API publiques.
 * Compilation : gcc-4.0 -arch ppc -Wall -O1 -isysroot
 * /Developer/SDKs/MacOSX10.4u.sdk pbuffertest.c -framework OpenGL -o pbuffertest
 * PBTEST_REQUIRE=POMPPC exige ce renderer pour les deux contextes.
 * PBTEST_DIAG_NO_PBUFFER_ATTR=1 omet seulement kCGLPFAPBuffer pour observer
 * CGLSetPBuffer meme si le pilote refuse la selection d'un format pbuffer.
 * Ce diagnostic ne prouve pas la prise en charge du choix de format public.
 * Aucun resultat n'est declare valide apres un echec de preparation.
 */
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 32, H = 24 };
static unsigned char pixels[W * H * 4], backing[W * H * 4];
/* Les couleurs sont des valeurs GL brutes, sans premultiplication : alpha
   zero conserve volontairement un RGB non nul pour eprouver chaque canal. */
static const unsigned char colors[3][4][4] = {
    {{255, 0, 0, 0}, {0, 255, 0, 64},
     {0, 0, 255, 128}, {255, 255, 0, 255}},
    {{0, 255, 255, 255}, {255, 0, 255, 128},
     {255, 255, 255, 64}, {0, 0, 0, 0}},
    {{0, 0, 255, 64}, {255, 0, 0, 255},
     {0, 255, 0, 0}, {255, 255, 255, 128}}
};

static int cgl_ok(const char *where, CGLError error)
{
    printf("CGL %s : %d (%s)\n", where, (int)error,
           CGLErrorString(error));
    return error == kCGLNoError;
}

static int gl_ok(const char *where)
{
    GLenum error;
    int ok = 1;
    while ((error = glGetError()) != GL_NO_ERROR) {
        printf("GL %s : 0x%04lx\n", where, (unsigned long)error);
        ok = 0;
    }
    return ok;
}

static int renderer_ok(const char *where)
{
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    const char *required = getenv("PBTEST_REQUIRE");
    printf("RENDERER %s : %s\n", where, renderer ? renderer : "(NULL)");
    if (!renderer || (required && !strstr(renderer, required))) {
        fprintf(stderr, "renderer requis absent : %s\n", required ? required : "GL_RENDERER");
        return 0;
    }
    return gl_ok("renderer");
}

static int pattern(int which, int w, int h)
{
    int q;
    glDisable(GL_DITHER);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_SCISSOR_TEST);
    /* Frontiere asymetrique : ne confond pas rotation et permutation. */
    for (q = 0; q < 4; ++q) {
        const unsigned char *c = colors[which][q];
        glScissor(q & 1 ? 11 : 0, q & 2 ? 7 : 0,
                  q & 1 ? w - 11 : 11, q & 2 ? h - 7 : 7);
        glClearColor(c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, c[3] / 255.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glDisable(GL_SCISSOR_TEST);
    glFinish();
    return gl_ok("dessin motif");
}

static int check_pixels(const char *where, int which, int w, int h)
{
    int x, y, bad = 0, bad_rgb = 0, bad_alpha = 0;
    memset(pixels, 0x5a, sizeof(pixels));
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    if (!gl_ok(where)) return 0;
    for (y = 0; y < h; ++y) for (x = 0; x < w; ++x) {
        const unsigned char *want = colors[which][(x >= 11) + 2 * (y >= 7)];
        const unsigned char *got = pixels + (y * w + x) * 4;
        if (memcmp(want, got, 3)) ++bad_rgb;
        if (want[3] != got[3]) ++bad_alpha;
        if (memcmp(want, got, 4)) {
            if (!bad)
                printf("PIXEL %s (%d,%d) RGBA attendu=%u,%u,%u,%u lu=%u,%u,%u,%u\n",
                       where, x, y, want[0], want[1], want[2], want[3],
                       got[0], got[1], got[2], got[3]);
            ++bad;
        }
    }
    printf("PIXELS %s : %s (%d/%d incorrects, RGB=%d alpha=%d, origine GL en bas)\n",
           where, bad ? "ECHEC" : "OK", bad, w * h, bad_rgb, bad_alpha);
    return !bad;
}

static int attach(CGLContextObj ctx, CGLPBufferObj pb, const char *name)
{
    return cgl_ok(name, CGLSetPBuffer(ctx, pb, 0, 0, 0)) &&
           cgl_ok("contexte pbuffer courant", CGLSetCurrentContext(ctx));
}

static int texture(CGLContextObj ctx, CGLPBufferObj pb, int which,
                   const char *name, int w, int h)
{
    GLuint tex = 0;
    int ok;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_RECTANGLE_EXT, tex);
    glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_RECTANGLE_EXT, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    ok = gl_ok("texture rectangle") &&
         cgl_ok(name, CGLTexImagePBuffer(ctx, pb, GL_FRONT));
    if (ok) {
        glViewport(0, 0, w, h);
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, w, 0, h, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glDisable(GL_DITHER); glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST);
        glClearColor(0.5f, 0.5f, 0.5f, 1); glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_TEXTURE_RECTANGLE_EXT);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glBegin(GL_QUADS);
        glTexCoord2i(0, 0); glVertex2i(0, 0);
        glTexCoord2i(w, 0); glVertex2i(w, 0);
        glTexCoord2i(w, h); glVertex2i(w, h);
        glTexCoord2i(0, h); glVertex2i(0, h);
        glEnd();
        glDisable(GL_TEXTURE_RECTANGLE_EXT);
        glFinish();
        ok = gl_ok("dessin texture pbuffer") && check_pixels(name, which, w, h);
    }
    glDeleteTextures(1, &tex);
    return gl_ok("destruction texture") && ok;
}

int main(void)
{
    CGLPixelFormatObj pf = NULL, dstpf = NULL;
    CGLContextObj src = NULL, dst = NULL;
    CGLPBufferObj a = NULL, b = NULL;
    long count = 0;
    int rc = 1;
    CGLPixelFormatAttribute attrs[] = { kCGLPFAPBuffer, kCGLPFAColorSize, 32,
                                       kCGLPFAAlphaSize, 8, 0 };
    CGLPixelFormatAttribute dstattrs[] = { kCGLPFAOffScreen, kCGLPFAColorSize, 32,
                                          kCGLPFAAlphaSize, 8, 0 };
    const char *diag = getenv("PBTEST_DIAG_NO_PBUFFER_ATTR");
    int omit = diag && !strcmp(diag, "1");
    setbuf(stdout, NULL);
    printf("PROFIL %s\n", omit ? "DIAGNOSTIC sans attribut PBuffer (selection non prouvee)" :
                                      "public avec attribut PBuffer");
    printf("MOTIFS RGBA : alpha 0,64,128,255 ; verification exacte clear, conservation et texture\n");
    if (!cgl_ok("choix format pbuffer", CGLChoosePixelFormat(attrs + omit, &pf, &count)) ||
        !pf || count < 1) goto done;
    if (!cgl_ok("creation contexte pbuffer", CGLCreateContext(pf, NULL, &src)) || !src)
        goto done;
    if (!cgl_ok("creation A", CGLCreatePBuffer(W, H, GL_TEXTURE_RECTANGLE_EXT,
                                               GL_RGBA, 0, &a)) || !a) goto done;
    if (!cgl_ok("creation B", CGLCreatePBuffer(W, H, GL_TEXTURE_RECTANGLE_EXT,
                                               GL_RGBA, 0, &b)) || !b) goto done;
    if (!attach(src, a, "attachement A") || !renderer_ok("source") ||
        !pattern(0, W, H) || !check_pixels("A initial", 0, W, H)) goto done;
    if (!attach(src, b, "attachement B") || !pattern(1, W, H) ||
        !check_pixels("B initial", 1, W, H)) goto done;
    if (!attach(src, a, "retour A") || !check_pixels("A conserve", 0, W, H)) goto done;
    if (!cgl_ok("choix format destination", CGLChoosePixelFormat(dstattrs, &dstpf, &count)) ||
        !dstpf || count < 1) goto done;
    if (!cgl_ok("creation destination", CGLCreateContext(dstpf, NULL, &dst)) || !dst)
        goto done;
    if (!cgl_ok("destination hors ecran", CGLSetOffScreen(dst, W, H, W * 4, backing)) ||
        !cgl_ok("destination courante", CGLSetCurrentContext(dst)) ||
        !renderer_ok("destination")) goto done;
    if (!texture(dst, a, 0, "texture A", W, H) || !texture(dst, b, 1, "texture B", W, H)) goto done;
    /* Un pbuffer n'est pas redimensionnable : destruction puis recreation
       plus petite, avec un motif different. B doit conserver ses pixels. */
    if (!cgl_ok("detachement A avant destruction", CGLClearDrawable(src))) goto done;
    if (!cgl_ok("destruction A avant recreation", CGLDestroyPBuffer(a))) goto done;
    a = NULL;
    if (!cgl_ok("recreation A plus petit", CGLCreatePBuffer(W - 4, H - 4,
                GL_TEXTURE_RECTANGLE_EXT, GL_RGBA, 0, &a)) || !a) goto done;
    if (!attach(src, a, "attachement A recree") || !pattern(2, W - 4, H - 4) ||
        !check_pixels("A recree", 2, W - 4, H - 4)) goto done;
    if (!attach(src, b, "retour B apres recreation A") ||
        !check_pixels("B conserve apres recreation A", 1, W, H)) goto done;
    if (!cgl_ok("destination courante finale", CGLSetCurrentContext(dst)) ||
        !texture(dst, a, 2, "texture A recree detachee", W - 4, H - 4) ||
        !texture(dst, b, 1, "texture B finale", W, H)) goto done;
    rc = 0;
done:
    if (!cgl_ok("liberation contexte courant", CGLSetCurrentContext(NULL))) rc = 1;
    if (dst && !cgl_ok("destruction destination", CGLDestroyContext(dst))) rc = 1;
    if (src && !cgl_ok("destruction source", CGLDestroyContext(src))) rc = 1;
    if (a && !cgl_ok("destruction A", CGLDestroyPBuffer(a))) rc = 1;
    if (b && !cgl_ok("destruction B", CGLDestroyPBuffer(b))) rc = 1;
    if (dstpf && !cgl_ok("destruction format destination", CGLDestroyPixelFormat(dstpf))) rc = 1;
    if (pf && !cgl_ok("destruction format source", CGLDestroyPixelFormat(pf))) rc = 1;
    printf("RESULT pbuffertest rc=%d\n", rc);
    return rc;
}
