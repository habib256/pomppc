/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 VERHILLE Arnaud */
/* Sonde Core Image Tiger : citest gl|cpu|quartz identity|invert|sepia|blur|composite sortie.ppm
 * [B] Apple QTCarbonCoreImage101 (2006), CIDraw.m : contexte CGL et drawImage.
 * [B] SDK 10.4u, CIImage.h : imageWithBitmapData, pixels premultiplies.
 * Le renderer GL et les compteurs du plugin doivent etre controles separement :
 * une image juste ne prouve pas que le filtre a ete calcule par le GPU.
 */
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 128, H = 96 };
static unsigned char source[W * H * 4], pixels[W * H * 4];
static unsigned char background[W * H * 4];

static int save_ppm(const char *path, int cpu)
{
    FILE *f = fopen(path, "wb");
    int x, y, bad = 0;
    if (!f) { perror(path); return 1; }
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    /* [A] Tiger 10.4.11 : le bitmap Quartz et glReadPixels ont ici des
       ordres de lignes opposes ; sortie PPM commune, ligne du haut en premier. */
    for (y = H - 1; y >= 0; --y)
        for (x = 0; x < W; ++x)
            if (fwrite(pixels + ((cpu ? H - 1 - y : y) * W + x) * 4, 1, 3, f) != 3) bad = 1;
    if (fclose(f)) bad = 1;
    return bad;
}

int main(int argc, char **argv)
{
    NSAutoreleasePool *pool = [[NSAutoreleasePool alloc] init];
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef bitmap = NULL;
    CGLContextObj gl = NULL;
    CGLPixelFormatObj pf = NULL;
    CIContext *ci = nil;
    CIImage *input, *output;
    CIFilter *filter;
    long count;
    int x, y, cpu, quartz, rc = 1;
    void *backing = NULL;
    CGLPixelFormatAttribute attrs[8] = { kCGLPFAOffScreen,
        kCGLPFAColorSize, 32, kCGLPFAAlphaSize, 8, 0, 0, 0 };
    NSMutableDictionary *options;
    setbuf(stdout, NULL);
    if (argc != 4 || (strcmp(argv[1], "cpu") && strcmp(argv[1], "gl") && strcmp(argv[1], "quartz"))) {
        fprintf(stderr, "usage: citest gl|cpu|quartz identity|invert|sepia|blur|composite sortie.ppm\n");
        rc = 2; goto done;
    }
    cpu = !strcmp(argv[1], "cpu");
    quartz = !strcmp(argv[1], "quartz");
    /* Motif asymetrique opaque : detecte aussi inversion et permutation RGBA. */
    for (y = 0; y < H; ++y) for (x = 0; x < W; ++x) {
        unsigned char *p = source + (y * W + x) * 4;
        p[1] = x < W / 3 ? 230 : 32;
        p[2] = y < H / 2 ? 50 : 210;
        p[3] = ((x / 16 + y / 16) & 1) ? 190 : 20;
        p[0] = 255;
    }
    if (!strcmp(argv[2], "composite")) {
        /* [B] SDK 10.4u CIImage.h : kCIFormatARGB8 exige des composantes
           premultipliees. Bandes transparentes/opaques et rampe asymetrique
           eprouvent source-over, ordre des entrees et orientation. Le fond
           opaque rend les sorties PPM comparables sans perdre leur alpha.
           [F] Cette scene sollicite la composition ; seuls les compteurs
           et traces peuvent prouver l'emploi du blending GL de la classe 5. */
        for (y = 0; y < H; ++y) for (x = 0; x < W; ++x) {
            unsigned char *p = source + (y * W + x) * 4;
            unsigned char *b = background + (y * W + x) * 4;
            unsigned a = x < 17 ? 0 : x >= 103 ? 255 :
                         24 + ((x * 3 + y * 5) % 208);
            int c;
            if (y >= 19 && y < 37 && x >= 41 && x < 79) a = 128;
            p[0] = (unsigned char)a;
            for (c = 1; c < 4; ++c)
                p[c] = (unsigned char)((p[c] * a + 127) / 255);
            b[0] = 255;
            b[1] = y < 29 ? 15 : 175;
            b[2] = ((x / 13 + y / 23) & 1) ? 205 : 75;
            b[3] = x < 71 ? 235 : 45;
        }
        printf("COMPOSITE source=ARGB8-premultiplied alpha=0..255 background=opaque\n");
    }
    options = [NSMutableDictionary dictionaryWithObjectsAndKeys:
        (id)cs, kCIContextWorkingColorSpace, (id)cs, kCIContextOutputColorSpace, nil];
    /* [C] QuartzCore 10.4.11, createAccelContext / fe_context_gl_new :
       required_speed filtre les renderers inconnus (score 0). Diagnostic
       explicite seulement ; aucune modification des preferences systeme. */
    if (getenv("CITEST_REQUIRED_SPEED"))
        [options setObject:[NSNumber numberWithInt:atoi(getenv("CITEST_REQUIRED_SPEED"))]
            forKey:@"required_speed"];
    if (cpu || quartz) {
        NSMutableDictionary *soft = [NSMutableDictionary dictionaryWithDictionary:options];
        if (cpu) [soft setObject:[NSNumber numberWithBool:YES] forKey:kCIContextUseSoftwareRenderer];
        bitmap = CGBitmapContextCreate(pixels, W, H, 8, W * 4, cs, kCGImageAlphaPremultipliedLast);
        if (!bitmap) { fprintf(stderr, "CGBitmapContextCreate failed\n"); goto done; }
        ci = [CIContext contextWithCGContext:bitmap options:soft];
    } else {
        const char *renderer, *version, *required;
        unsigned long requested_mask = 0;
        long mask_before = 0;
        CGLError err;
        /* [B] SDK 10.4u, CGDirectDisplay.h : masque OpenGL de l'écran réel.
           CITEST_SCREEN_MASK=1 demande un format accéléré de cet écran,
           puis lui attache le bitmap avec CGLSetOffScreen. Le profil normal
           demande OffScreen ; CGL peut alors publier un masque nul. */
        if (getenv("CITEST_SCREEN_MASK")) {
            requested_mask = CGDisplayIDToOpenGLDisplayMask(CGMainDisplayID());
            if (!requested_mask) { fprintf(stderr, "écran principal sans masque GL\n"); goto done; }
            attrs[0] = kCGLPFAAccelerated;
            attrs[5] = kCGLPFADisplayMask;
            attrs[6] = (CGLPixelFormatAttribute)requested_mask;
        }
        err = CGLChoosePixelFormat(attrs, &pf, &count);
        if (err || !pf) { fprintf(stderr, "CGLChoosePixelFormat: %d\n", err); goto done; }
        err = CGLDescribePixelFormat(pf, 0, kCGLPFADisplayMask, &mask_before);
        if (err) { fprintf(stderr, "CGLDescribePixelFormat mask: %d\n", err); goto done; }
        err = CGLCreateContext(pf, NULL, &gl);
        if (err || !gl) { fprintf(stderr, "CGLCreateContext: %d\n", err); goto done; }
        backing = calloc(W * H, 4);
        if (!backing) goto done;
        err = CGLSetOffScreen(gl, W, H, W * 4, backing);
        if (err) { fprintf(stderr, "CGLSetOffScreen: %d\n", err); goto done; }
        err = CGLSetCurrentContext(gl);
        if (err) { fprintf(stderr, "CGLSetCurrentContext: %d\n", err); goto done; }
        {
            CGLRendererInfoObj ri = NULL;
            long mask = 0, pfid = 0, nr = 0, i, vram = 0;
            int found = 0;
            err = CGLDescribePixelFormat(pf, 0, kCGLPFADisplayMask, &mask);
            printf("DISPLAY_MASK=%lx BEFORE_CREATE=%lx REQUESTED=%lx\n", mask, mask_before, requested_mask);
            if (err || (requested_mask && (mask != mask_before || !mask ||
                ((unsigned long)mask & ~requested_mask)))) {
                fprintf(stderr, "masque du format nul, changé ou hors demande\n"); goto done;
            }
            if (!mask) {
                printf("VRAM_DIAGNOSTIC=masque nul du format hors écran, aucune requête renderer\n");
            } else {
                err = CGLDescribePixelFormat(pf, 0, kCGLPFARendererID, &pfid);
                if (!err)
                    err = CGLQueryRendererInfo((unsigned long)mask, &ri, &nr);
                if (err || !ri) {
                    printf("VRAM_DIAGNOSTIC=requête renderer indisponible erreur=%d\n", err);
                } else for (i = 0; i < nr; ++i) {
                    long rid = 0, accelerated = 0, bytes = 0;
                    if (CGLDescribeRenderer(ri, i, kCGLRPRendererID, &rid) ||
                        CGLDescribeRenderer(ri, i, kCGLRPAccelerated, &accelerated) ||
                        CGLDescribeRenderer(ri, i, kCGLRPVideoMemory, &bytes))
                        continue;
                    printf("RENDERER_INFO id=%lx accelerated=%ld vram=%ld\n", rid, accelerated, bytes);
                    /* Les huit bits bas distinguent les formats d'un renderer. */
                    if ((rid & 0x00ffff00L) == (pfid & 0x00ffff00L) && accelerated && bytes > 0) {
                        found = 1; vram = bytes;
                    }
                }
                if (ri) CGLDestroyRendererInfo(ri);
                if (!found && requested_mask) {
                    fprintf(stderr, "renderer du format sans VRAM accélérée\n"); goto done;
                }
                printf("PIXELFORMAT_RENDERER=%lx VRAM=%ld\n", pfid, vram);
            }
        }
        renderer = (const char *)glGetString(GL_RENDERER);
        version = (const char *)glGetString(GL_VERSION);
        if (!renderer || !version) { fprintf(stderr, "GL_RENDERER ou GL_VERSION indisponible\n"); goto done; }
        printf("GL_RENDERER=%s\nGL_VERSION=%s\n", renderer, version);
        required = getenv("CITEST_REQUIRE");
        if (required && !strstr(renderer, required)) {
            fprintf(stderr, "renderer requis absent\n"); goto done;
        }
        {
            GLint iv[2] = {-1, -1}; GLfloat fv[2] = {-1, -1};
            glGetIntegerv(GL_MAX_VIEWPORT_DIMS, iv); glGetFloatv(GL_MAX_VIEWPORT_DIMS, fv);
            printf("MAX_VIEWPORT int=%ld,%ld float=%g,%g error=%lx\n", (long)iv[0], (long)iv[1], fv[0], fv[1], (unsigned long)glGetError());
            glGetIntegerv(0x84f8, iv); glGetFloatv(0x84f8, fv);
            printf("MAX_RECT int=%ld float=%g error=%lx\n", (long)iv[0], fv[0], (unsigned long)glGetError());
        }
        glViewport(0, 0, W, H);
        glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, 0, H, -1, 1);
        glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        glClearColor(1, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT);
        /* [C] QuartzCore 10.4.11 : le format hors ecran a un masque nul,
           fe_cgl_total_vram echoue. NULL prend le chemin CGLS (64 Mio).
           Option de diagnostic, pas une preuve de compatibilite generale. */
        ci = [CIContext contextWithCGLContext:gl
            pixelFormat:getenv("CITEST_NULL_PIXELFORMAT") ? NULL : pf options:options];
    }
    if (!ci) { fprintf(stderr, "CIContext nil\n"); goto done; }
    input = [CIImage imageWithBitmapData:[NSData dataWithBytes:source length:sizeof(source)]
        bytesPerRow:W * 4 size:CGSizeMake(W, H) format:kCIFormatARGB8 colorSpace:cs];
    if (!input) { fprintf(stderr, "CIImage nil\n"); goto done; }
    output = input;
    if (strcmp(argv[2], "identity")) {
        NSString *name = nil;
        if (!strcmp(argv[2], "invert")) name = @"CIColorInvert";
        if (!strcmp(argv[2], "sepia")) name = @"CISepiaTone";
        if (!strcmp(argv[2], "blur")) name = @"CIGaussianBlur";
        if (!strcmp(argv[2], "composite")) name = @"CISourceOverCompositing";
        if (!name) { fprintf(stderr, "scene inconnue\n"); rc = 2; goto done; }
        filter = [CIFilter filterWithName:name];
        if (!filter) { fprintf(stderr, "filtre absent\n"); goto done; }
        [filter setDefaults];
        [filter setValue:input forKey:@"inputImage"];
        if (!strcmp(argv[2], "composite")) {
            CIImage *back = [CIImage imageWithBitmapData:
                [NSData dataWithBytes:background length:sizeof(background)]
                bytesPerRow:W * 4 size:CGSizeMake(W, H)
                format:kCIFormatARGB8 colorSpace:cs];
            if (!back) { fprintf(stderr, "CIImage background nil\n"); goto done; }
            [filter setValue:back forKey:@"inputBackgroundImage"];
        }
        if (!strcmp(argv[2], "blur")) [filter setValue:[NSNumber numberWithFloat:3] forKey:@"inputRadius"];
        output = [filter valueForKey:@"outputImage"];
        if (!output) { fprintf(stderr, "outputImage nil\n"); goto done; }
    }
    printf("DRAW mode=%s scene=%s\n", argv[1], argv[2]);
    [ci drawImage:output atPoint:CGPointZero fromRect:CGRectMake(0, 0, W, H)];
    if (cpu || quartz) CGContextFlush(bitmap);
    else {
        GLenum err;
        glFinish(); glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        err = glGetError();
        if (err) { fprintf(stderr, "GL error after CI: 0x%lx\n", (unsigned long)err); goto done; }
    }
    rc = save_ppm(argv[3], cpu || quartz);
    printf("RESULT rc=%d\n", rc);
done:
    /* Les objets CI peuvent retenir le contexte GL jusqu'au drainage. */
    [pool drain];
    if (bitmap) CGContextRelease(bitmap);
    if (gl) { CGLSetCurrentContext(NULL); CGLDestroyContext(gl); }
    if (pf) CGLDestroyPixelFormat(pf);
    if (cs) CGColorSpaceRelease(cs);
    free(backing);
    return rc;
}
