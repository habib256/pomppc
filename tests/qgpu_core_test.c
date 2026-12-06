/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 VERHILLE Arnaud */
/*
 * qgpu_core_test.c — test natif (hôte) du cœur qgpu et de ses backends.
 *
 * Exécute le même flux de commandes que tests/qgpu_smoke.py et que
 * guest/qgpu-test, mais sans QEMU ni invité : on lie directement
 * patches/qgpu/qgpu-core.c + qgpu-soft.c (+ qgpu-gl.c). Le backend logiciel
 * est la vérité terrain ; si le backend GL démarre sur cet hôte, il doit
 * produire les mêmes pixels aux points testés (intérieur des primitives et
 * fond — jamais sur une arête, où les règles de rastérisation diffèrent).
 *
 *   cc -std=gnu11 -O1 -pthread -I patches/qgpu tests/qgpu_core_test.c \
 *      patches/qgpu/qgpu-{core,soft,gl}.c \
 *      [-framework OpenGL | $(pkg-config --libs egl gl)] -lm -o qgpu_core_test && ./qgpu_core_test
 * (la ligne de tests/run-all.sh, qui passe aussi QGPU_TEST_DP : permutations
 * GLSL de DarkPlaces extraites par tests/dp_glsl_extract.py, si leurs sources,
 * non versionnées, sont là).
 *
 * Comme dans le device (v9), le backend est initialisé sur un thread et tout le
 * reste — exécution, reset, libération — se fait sur UN AUTRE : c'est ce qui a
 * révélé qu'un contexte EGL laissé courant par l'initialisation ne peut plus
 * être pris par le thread de rendu (EGL_BAD_ACCESS sur le pilote NVIDIA ; CGL,
 * lui, ne l'interdit pas).
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "qgpu-core.h"
#include "../guest/gldriver/pomppc_glslpp.h"   /* v21 : ce que fait le plugin */

#define SHMEM_SIZE   (1u << 20)
#define CMD_OFF      0x1000u
#define VTX_OFF      0x4000u
#define RB_OFF       0x10000u
#define W            64u
#define H            64u
#define STRIDE       (W * 4)

static int failures;

#define CHECK(cond, ...) do { if (cond) { printf("  ok   " __VA_ARGS__); } \
    else { printf("  FAIL " __VA_ARGS__); failures++; } putchar('\n'); } while (0)

typedef struct { uint8_t *base; uint32_t off, start; } Emit;

static void emit(Emit *e, uint32_t v)
{
    qgpu_st32(e->base + e->off, v);
    e->off += 4;
}
static void emitf(Emit *e, float f) { emit(e, qgpu_f2u(f)); }

static void vertex(Emit *e, float x, float y, float r, float g, float b)
{
    emitf(e, x); emitf(e, y); emitf(e, 0.0f); emitf(e, 1.0f);
    emitf(e, r); emitf(e, g); emitf(e, b); emitf(e, 1.0f);
}

/* RGB seulement : depuis la v2 l'octet haut est l'alpha. */
static uint32_t px(const uint8_t *shmem, uint32_t x, uint32_t y)
{
    return qgpu_ld32(shmem + RB_OFF + y * STRIDE + x * 4) & 0xFFFFFF;
}

static uint32_t pxa(const uint8_t *shmem, uint32_t x, uint32_t y)
{
    return qgpu_ld32(shmem + RB_OFF + y * STRIDE + x * 4);
}

static void vertexz(Emit *e, float x, float y, float z, float r, float g, float b, float a)
{
    emitf(e, x); emitf(e, y); emitf(e, z); emitf(e, 1.0f);
    emitf(e, r); emitf(e, g); emitf(e, b); emitf(e, a);
}

static void state(Emit *e, uint32_t key, uint32_t val)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_SET_STATE, QGPU_LEN_SET_STATE));
    emit(e, key); emit(e, val);
}

static void readback_cmd(Emit *e, uint32_t surf)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER));
    emit(e, surf); emit(e, RB_OFF); emit(e, STRIDE); emit(e, 0); emit(e, 0);
    emit(e, W); emit(e, H);
}

static void clear_cmd(Emit *e, uint32_t mask, uint32_t argb, float depth)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_CLEAR, QGPU_LEN_CLEAR));
    emit(e, mask); emit(e, argb); emitf(e, depth);
}

static void draw_cmd(Emit *e, uint32_t n)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES, QGPU_LEN_DRAW));
    emit(e, n); emit(e, VTX_OFF);
}

static void vertext(Emit *e, float x, float y, float r, float g, float b, float a,
                    float s, float t, float q)
{
    emitf(e, x); emitf(e, y); emitf(e, 0.0f); emitf(e, 1.0f);
    emitf(e, r); emitf(e, g); emitf(e, b); emitf(e, a);
    emitf(e, s * q); emitf(e, t * q); emitf(e, 0.0f); emitf(e, q);
}

/* Quad plein écran texturé (2 triangles), coordonnées 0..smax/0..tmax. */
static void tex_quad(Emit *v, float r, float g, float b, float a, float smax, float tmax)
{
    vertext(v, 0, 0, r, g, b, a, 0, 0, 1);
    vertext(v, 64, 0, r, g, b, a, smax, 0, 1);
    vertext(v, 64, 64, r, g, b, a, smax, tmax, 1);
    vertext(v, 0, 0, r, g, b, a, 0, 0, 1);
    vertext(v, 64, 64, r, g, b, a, smax, tmax, 1);
    vertext(v, 0, 64, r, g, b, a, 0, tmax, 1);
}

static void tparam(Emit *e, uint32_t tex, uint32_t key, uint32_t val)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_TEX_PARAM, QGPU_LEN_TEX_PARAM));
    emit(e, tex); emit(e, key); emit(e, val);
}

#define TEX_OFF 0x8000u

/* Tests v3 : textures, sur la surface 2. */
static void run_v3(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v, t;
    uint32_t st;
    /* 2×2 : rouge, vert / bleu, blanc semi-transparent */
    static const uint32_t texels[4] = { 0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0x80FFFFFF };

    t.base = shmem; t.off = t.start = TEX_OFF;
    emit(&t, texels[0]); emit(&t, texels[1]); emit(&t, texels[2]); emit(&t, texels[3]);
    v.base = shmem; v.off = v.start = VTX_OFF;
    tex_quad(&v, 1, 1, 1, 1, 1, 1);
    e.base = shmem; e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 5);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 5); emit(&e, 0); emit(&e, 2); emit(&e, 2); emit(&e, 0x1908); emit(&e, TEX_OFF);
    tparam(&e, 5, QGPU_TP_MIN_FILTER, 0x2600);
    tparam(&e, 5, QGPU_TP_MAG_FILTER, 0x2600);
    state(&e, QGPU_SK_TEXTURE, 1);
    state(&e, QGPU_SK_TEX_BIND, 5);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);          /* REPLACE */
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF000000, 1.0f);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW)); emit(&e, 6); emit(&e, VTX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 10) == 0xFF0000 && px(shmem, 50, 10) == 0x00FF00 &&
          px(shmem, 10, 50) == 0x0000FF && px(shmem, 50, 50) == 0xFFFFFF,
          "REPLACE plus proche : %06x %06x %06x %06x (st %u)", px(shmem, 10, 10),
          px(shmem, 50, 10), px(shmem, 10, 50), px(shmem, 50, 50), st);

    /* MODULATE par un gris 50 % */
    v.off = v.start = VTX_OFF;
    tex_quad(&v, 0.5f, 0.5f, 0.5f, 1, 1, 1);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x2100);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW)); emit(&e, 6); emit(&e, VTX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && (px(shmem, 10, 10) >> 16) > 120 && (px(shmem, 10, 10) >> 16) < 135 &&
          (px(shmem, 10, 10) & 0xFFFF) == 0,
          "MODULATE : %06x", px(shmem, 10, 10));

    /* REPEAT sur 2×2 : s de 0 à 2 → le motif se répète */
    v.off = v.start = VTX_OFF;
    tex_quad(&v, 1, 1, 1, 1, 2, 2);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW)); emit(&e, 6); emit(&e, VTX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 5, 5) == 0xFF0000 && px(shmem, 37, 5) == 0xFF0000 &&
          px(shmem, 21, 5) == 0x00FF00, "REPEAT : %06x %06x %06x", px(shmem, 5, 5),
          px(shmem, 21, 5), px(shmem, 37, 5));

    /* CLAMP_TO_EDGE : au-delà de 1, la dernière colonne */
    e.off = e.start = CMD_OFF;
    tparam(&e, 5, QGPU_TP_WRAP_S, 0x812F);
    tparam(&e, 5, QGPU_TP_WRAP_T, 0x812F);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW)); emit(&e, 6); emit(&e, VTX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 60, 5) == 0x00FF00 && px(shmem, 60, 60) == 0xFFFFFF,
          "CLAMP_TO_EDGE : %06x %06x", px(shmem, 60, 5), px(shmem, 60, 60));

    /* LINEAR : au centre, moyenne des 4 texels */
    v.off = v.start = VTX_OFF;
    tex_quad(&v, 1, 1, 1, 1, 1, 1);
    e.off = e.start = CMD_OFF;
    tparam(&e, 5, QGPU_TP_MAG_FILTER, 0x2601);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW)); emit(&e, 6); emit(&e, VTX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        uint32_t p = px(shmem, 32, 32);
        int r = p >> 16, g = (p >> 8) & 255, b = p & 255;
        CHECK(st == QGPU_ST_OK && r > 90 && r < 150 && g > 90 && g < 150 && b > 90 && b < 150,
              "LINEAR au centre : %06x", p);
    }

    /* coordonnées projectives : q = 2 partout, s/q identiques → même image */
    v.off = v.start = VTX_OFF;
    vertext(&v, 0, 0, 1, 1, 1, 1, 0, 0, 2);
    vertext(&v, 64, 0, 1, 1, 1, 1, 1, 0, 2);
    vertext(&v, 64, 64, 1, 1, 1, 1, 1, 1, 2);
    e.off = e.start = CMD_OFF;
    tparam(&e, 5, QGPU_TP_MAG_FILTER, 0x2600);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW)); emit(&e, 3); emit(&e, VTX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 50, 10) == 0x00FF00 && px(shmem, 58, 50) == 0xFFFFFF,
          "q ≠ 1 : %06x %06x", px(shmem, 50, 10), px(shmem, 58, 50));

    /* LUMINANCE : L = R, en MODULATE sur du jaune */
    t.off = t.start = TEX_OFF;
    emit(&t, 0xFF808080);
    v.off = v.start = VTX_OFF;
    tex_quad(&v, 1, 1, 0, 1, 1, 1);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 6);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 6); emit(&e, 0); emit(&e, 1); emit(&e, 1); emit(&e, 0x1909); emit(&e, TEX_OFF);
    tparam(&e, 6, QGPU_TP_MIN_FILTER, 0x2600);
    state(&e, QGPU_SK_TEX_BIND, 6);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x2100);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW)); emit(&e, 6); emit(&e, VTX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        uint32_t p = px(shmem, 32, 32);
        CHECK(st == QGPU_ST_OK && (p >> 16) > 120 && (p >> 16) < 136 && ((p >> 8) & 255) > 120 &&
              ((p >> 8) & 255) < 136 && (p & 255) == 0, "LUMINANCE × jaune : %06x", p);
    }

    /* texture incomplète (filtre mipmap par défaut, un seul niveau) : pas de texturage */
    t.off = t.start = TEX_OFF;
    emit(&t, 0xFF00FF00);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 7);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 7); emit(&e, 0); emit(&e, 2); emit(&e, 2); emit(&e, 0x1908); emit(&e, TEX_OFF);
    state(&e, QGPU_SK_TEX_BIND, 7);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW)); emit(&e, 6); emit(&e, VTX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0xFFFF00,
          "texture incomplète ignorée : %06x", px(shmem, 32, 32));

    /* mipmaps complets : réduction forte → dernier niveau (1×1 bleu) */
    t.off = t.start = TEX_OFF;
    emit(&t, 0xFF0000FF);
    v.off = v.start = VTX_OFF;
    tex_quad(&v, 1, 1, 1, 1, 64, 64);          /* 128 texels sur 64 px : λ = 1 */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 7); emit(&e, 1); emit(&e, 1); emit(&e, 1); emit(&e, 0x1908); emit(&e, TEX_OFF);
    tparam(&e, 7, QGPU_TP_MIN_FILTER, 0x2700);  /* NEAREST_MIPMAP_NEAREST */
    tparam(&e, 7, QGPU_TP_MAG_FILTER, 0x2600);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW)); emit(&e, 6); emit(&e, VTX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0x0000FF,
          "mipmap : niveau 1 en réduction : %06x", px(shmem, 32, 32));

    /* validations */
    e.off = e.start = CMD_OFF;
    tparam(&e, 7, QGPU_TP_MAG_FILTER, 0x2700);  /* un filtre mipmap en agrandissement */
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "filtre d'agrandissement mipmap refusé : st %u", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 7); emit(&e, 0); emit(&e, 2048); emit(&e, 2048); emit(&e, 0x1908); emit(&e, SHMEM_SIZE - 16);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB, "texels hors fenêtre : st %u", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 7); emit(&e, 0); emit(&e, 1); emit(&e, 1); emit(&e, 0x1234); emit(&e, TEX_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "format de base inconnu refusé : st %u", st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_TEX_BIND, QGPU_MAX_TEX);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "identifiant de texture hors bornes refusé : st %u", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_DESTROY, QGPU_LEN_TEX)); emit(&e, 5);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_DESTROY, QGPU_LEN_TEX)); emit(&e, 5);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG && c->status_pc == 2, "double destruction : st %u pc %u", st, c->status_pc);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_TEXTURE, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
}

static void vert8(Emit *e, float x, float y, float z, float f, float r, float g, float b, float a)
{
    emitf(e, x); emitf(e, y); emitf(e, z); emitf(e, f);
    emitf(e, r); emitf(e, g); emitf(e, b); emitf(e, a);
}

static void draw_op(Emit *e, uint32_t op, uint32_t n)
{
    emit(e, QGPU_CMD_HDR(op, QGPU_LEN_DRAW));
    emit(e, n); emit(e, VTX_OFF);
}

/* Tests v4 : brouillard, 2e unité, lignes, points, décalage de polygone. */
static void run_v4(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v, t;
    uint32_t st, i;

    /* brouillard : rouge, f = 0.5, brouillard bleu → violet à 50 % */
    v.base = shmem; v.off = v.start = VTX_OFF;
    vert8(&v, 0, 0, 0, 0.5f, 1, 0, 0, 1); vert8(&v, 64, 0, 0, 0.5f, 1, 0, 0, 1);
    vert8(&v, 0, 64, 0, 0.5f, 1, 0, 0, 1);
    e.base = shmem; e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_FOG, 1);
    state(&e, QGPU_SK_FOG_COLOR, 0xFF0000FF);
    draw_op(&e, QGPU_OP_DRAW_TRIANGLES, 3);
    state(&e, QGPU_SK_FOG, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        uint32_t p = px(shmem, 8, 8), r = p >> 16, b = p & 255;
        CHECK(st == QGPU_ST_OK && r > 120 && r < 135 && b > 120 && b < 135,
              "brouillard f = 0.5 : %06x (st %u)", p, st);
    }

    /* deux unités : unité 0 blanche REPLACE, unité 1 1×1 (0.5, 1, 0) MODULATE */
    t.base = shmem; t.off = t.start = TEX_OFF;
    emit(&t, 0xFFFFFFFF); emit(&t, 0xFF80FF00);
    v.off = v.start = VTX_OFF;
    for (i = 0; i < 3; i++) {
        float xy[3][2] = { {0, 0}, {64, 0}, {0, 64} };
        vert8(&v, xy[i][0], xy[i][1], 0, 1, 1, 1, 1, 1);
        emitf(&v, 0.5f); emitf(&v, 0.5f); emitf(&v, 0); emitf(&v, 1);
        emitf(&v, 0.5f); emitf(&v, 0.5f); emitf(&v, 0); emitf(&v, 1);
    }
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 10);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 10); emit(&e, 0); emit(&e, 1); emit(&e, 1); emit(&e, 0x1908); emit(&e, TEX_OFF);
    tparam(&e, 10, QGPU_TP_MIN_FILTER, 0x2600);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 11);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 11); emit(&e, 0); emit(&e, 1); emit(&e, 1); emit(&e, 0x1907); emit(&e, TEX_OFF + 4);
    tparam(&e, 11, QGPU_TP_MIN_FILTER, 0x2600);
    state(&e, QGPU_SK_TEXTURE, 1); state(&e, QGPU_SK_TEX_BIND, 10);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);
    state(&e, QGPU_SK_TEXTURE1, 1); state(&e, QGPU_SK_TEX1_BIND, 11);
    state(&e, QGPU_SK_TEX1_ENV_MODE, 0x2100);
    draw_op(&e, QGPU_OP_DRAW_TRIANGLES_TEX2, 3);
    state(&e, QGPU_SK_TEXTURE, 0); state(&e, QGPU_SK_TEXTURE1, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        uint32_t p = px(shmem, 8, 8);
        CHECK(st == QGPU_ST_OK && (p >> 16) > 120 && (p >> 16) < 136 && ((p >> 8) & 255) == 255 &&
              (p & 255) == 0, "deux unités (blanc × (0.5,1,0)) : %06x (st %u)", p, st);
    }

    /* lignes : horizontale y = 20.5, largeur 3 ; verticale x = 50.5, largeur 1 */
    v.off = v.start = VTX_OFF;
    vert8(&v, 4, 20.5f, 0, 1, 0, 1, 0, 1); vert8(&v, 40, 20.5f, 0, 1, 0, 1, 0, 1);
    vert8(&v, 50.5f, 30, 0, 1, 1, 1, 0, 1); vert8(&v, 50.5f, 60, 0, 1, 1, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_LINE_WIDTH, qgpu_f2u(3.0f));
    draw_op(&e, QGPU_OP_DRAW_LINES, 2);
    state(&e, QGPU_SK_LINE_WIDTH, qgpu_f2u(1.0f));
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_LINES, QGPU_LEN_DRAW)); emit(&e, 2); emit(&e, VTX_OFF + 16 * 4);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 20, 20) == 0x00FF00 && px(shmem, 20, 21) == 0x00FF00 &&
          px(shmem, 20, 19) == 0x00FF00 && px(shmem, 20, 23) == 0 && px(shmem, 20, 17) == 0,
          "ligne de 3 px : %06x %06x %06x | %06x %06x (st %u)", px(shmem, 20, 19), px(shmem, 20, 20),
          px(shmem, 20, 21), px(shmem, 20, 17), px(shmem, 20, 23), st);
    CHECK(px(shmem, 50, 45) == 0xFFFF00 && px(shmem, 49, 45) == 0 && px(shmem, 51, 45) == 0,
          "ligne de 1 px : %06x | %06x %06x", px(shmem, 50, 45), px(shmem, 49, 45), px(shmem, 51, 45));

    /* points de 4 px centrés sur (10, 50) */
    v.off = v.start = VTX_OFF;
    vert8(&v, 10, 50, 0, 1, 1, 0, 1, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_POINT_SIZE, qgpu_f2u(4.0f));
    draw_op(&e, QGPU_OP_DRAW_POINTS, 1);
    state(&e, QGPU_SK_POINT_SIZE, qgpu_f2u(1.0f));
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 48) == 0xFF00FF && px(shmem, 11, 51) == 0xFF00FF &&
          px(shmem, 7, 50) == 0 && px(shmem, 12, 50) == 0,
          "point de 4 px : %06x %06x | %06x %06x", px(shmem, 8, 48), px(shmem, 11, 51),
          px(shmem, 7, 50), px(shmem, 12, 50));

    /* décalage de polygone : deux triangles coplanaires, le second (vert,
       décalé vers l'avant) passe le test LESS. */
    v.off = v.start = VTX_OFF;
    vert8(&v, 0, 0, 0.5f, 1, 1, 0, 0, 1); vert8(&v, 64, 0, 0.5f, 1, 1, 0, 0, 1); vert8(&v, 0, 64, 0.5f, 1, 1, 0, 0, 1);
    vert8(&v, 0, 0, 0.5f, 1, 0, 1, 0, 1); vert8(&v, 64, 0, 0.5f, 1, 0, 1, 0, 1); vert8(&v, 0, 64, 0.5f, 1, 0, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_WRITE, 1);     /* fermé par un test v2 : l'effacement l'exige */
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_DEPTH_TEST, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES, QGPU_LEN_DRAW)); emit(&e, 3); emit(&e, VTX_OFF);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES, QGPU_LEN_DRAW)); emit(&e, 3); emit(&e, VTX_OFF + 24 * 4);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0xFF0000, "sans décalage, le second échoue : %06x", px(shmem, 8, 8));
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_POLY_OFFSET, 1);
    state(&e, QGPU_SK_POLY_FACTOR, qgpu_f2u(0.0f));
    state(&e, QGPU_SK_POLY_UNITS, qgpu_f2u(-4.0f));
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES, QGPU_LEN_DRAW)); emit(&e, 3); emit(&e, VTX_OFF + 24 * 4);
    state(&e, QGPU_SK_POLY_OFFSET, 0);
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00FF00, "avec décalage, il passe : %06x", px(shmem, 8, 8));

    /* validations */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_LINE_WIDTH, qgpu_f2u(0.0f));
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "largeur de ligne nulle refusée : st %u", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_LINES, QGPU_LEN_DRAW)); emit(&e, 3); emit(&e, VTX_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "nombre impair de sommets de ligne refusé : st %u", st);
}

/* Tests v5 : quatre unités, GL_COMBINE. */
static int near8(uint32_t a, uint32_t b)
{
    int d = (int)a - (int)b;
    return d >= -2 && d <= 2;
}

static int near_rgb(uint32_t p, uint32_t want)
{
    p &= 0xFFFFFF;
    return near8(p >> 16, want >> 16) && near8((p >> 8) & 255, (want >> 8) & 255) &&
           near8(p & 255, want & 255);
}

static void texn_op(Emit *e, uint32_t n, uint32_t units)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEXN, QGPU_LEN_DRAW_N));
    emit(e, n); emit(e, VTX_OFF); emit(e, units);
}

static void tex1x1(Emit *e, uint32_t id, uint32_t fmt, uint32_t off)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(e, id);
    emit(e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(e, id); emit(e, 0); emit(e, 1); emit(e, 1); emit(e, fmt); emit(e, off);
    tparam(e, id, QGPU_TP_MIN_FILTER, 0x2600);
    tparam(e, id, QGPU_TP_MAG_FILTER, 0x2600);
}

/* triangle plein écran, `units` unités de coordonnées (0.5, 0.5) */
static void tri_units(Emit *v, uint32_t units, float r, float g, float b, float a)
{
    static const float xy[3][2] = { {0, 0}, {64, 0}, {0, 64} };
    uint32_t i, u;
    v->off = v->start = VTX_OFF;
    for (i = 0; i < 3; i++) {
        vert8(v, xy[i][0], xy[i][1], 0, 1, r, g, b, a);
        for (u = 0; u < units; u++) {
            emitf(v, 0.5f); emitf(v, 0.5f); emitf(v, 0); emitf(v, 1);
        }
    }
}

static void run_v5(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v, t;
    uint32_t st, p;

    t.base = shmem; t.off = t.start = TEX_OFF;
    emit(&t, 0x80803FFF);      /* 20 : RGBA (0.5, 0.25, 1), alpha 0.5 */
    emit(&t, 0xFF80FF00);      /* 21 : RGB (0.5, 1, 0) */
    emit(&t, 0xFFFF8080);      /* 22 : RGB (1, 0.5, 0.5) */
    v.base = shmem;
    e.base = shmem; e.off = e.start = CMD_OFF;
    tex1x1(&e, 20, 0x1908, TEX_OFF);
    tex1x1(&e, 21, 0x1907, TEX_OFF + 4);
    tex1x1(&e, 22, 0x1907, TEX_OFF + 8);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v5 : textures 1×1 (st %u)", st);

    /* ADD_SIGNED(texture, primaire) : (0.5+1-0.5, 0.25+0.5-0.5, 1+0-0.5) */
    tri_units(&v, 1, 1, 0.5f, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_TEXTURE, 1); state(&e, QGPU_SK_TEX_BIND, 20);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x8570);
    state(&e, QGPU_SK_COMBINE0, QGPU_COMBINE(QGPU_CB_ADD_SIGNED, QGPU_CB_REPLACE, 0, 0));
    state(&e, QGPU_SK_COMBINE_SRC0,
          QGPU_COMBINE_SRC_RGB(0, QGPU_CS_TEXTURE, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_RGB(1, QGPU_CS_PRIMARY, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_A(0, QGPU_CS_PRIMARY, QGPU_CA_ALPHA));
    texn_op(&e, 3, 1);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = pxa(shmem, 8, 8);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0xFF4080) && (p >> 24) == 255,
          "COMBINE ADD_SIGNED : %08x (st %u)", p, st);

    /* INTERPOLATE(texture, constante, 1 − alpha texture) ×2 */
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_TEX_ENV_COLOR, 0xFF000000);
    state(&e, QGPU_SK_COMBINE0, QGPU_COMBINE(QGPU_CB_INTERPOLATE, QGPU_CB_MODULATE, 1, 0));
    state(&e, QGPU_SK_COMBINE_SRC0,
          QGPU_COMBINE_SRC_RGB(0, QGPU_CS_TEXTURE, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_RGB(1, QGPU_CS_CONSTANT, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_RGB(2, QGPU_CS_TEXTURE, QGPU_CO_ONE_MINUS_ALPHA) |
          QGPU_COMBINE_SRC_A(0, QGPU_CS_TEXTURE, QGPU_CA_ALPHA) |
          QGPU_COMBINE_SRC_A(1, QGPU_CS_PRIMARY, QGPU_CA_ONE_MINUS_ALPHA));
    texn_op(&e, 3, 1);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = pxa(shmem, 8, 8);
    /* a2 = 0.5 : rgb = (0.25, 0.125, 0.5) × 2 ; alpha = 0.5 × (1 − 1) = 0 */
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x8040FF) && (p >> 24) <= 2,
          "COMBINE INTERPOLATE, échelle 2 : %08x (st %u)", p, st);

    /* DOT3_RGB(texture, primaire) : 4 × (0.25 + 0 + 0) = 1 */
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_TEX_BIND, 22);
    state(&e, QGPU_SK_COMBINE0, QGPU_COMBINE(QGPU_CB_DOT3_RGB, QGPU_CB_MODULATE, 0, 0));
    state(&e, QGPU_SK_COMBINE_SRC0, QGPU_COMBINE_SRC_RGB(0, QGPU_CS_TEXTURE, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_RGB(1, QGPU_CS_PRIMARY, QGPU_CO_COLOR));
    tri_units(&v, 1, 1, 0.5f, 0.5f, 1);
    texn_op(&e, 3, 1);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 8, 8);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0xFFFFFF), "COMBINE DOT3_RGB : %06x (st %u)", p, st);

    /* unités 2 et 3 seules : MODULATE (0.5, 1, 0), puis SUBTRACT(précédent, constante) */
    tri_units(&v, 4, 1, 1, 1, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_TEXTURE, 0);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x2100);
    state(&e, QGPU_SK_COMBINE0, QGPU_COMBINE_DEFAULT);
    state(&e, QGPU_SK_COMBINE_SRC0, QGPU_COMBINE_SRC_DEFAULT);
    state(&e, QGPU_SK_TEXTURE2, 1); state(&e, QGPU_SK_TEX2_BIND, 21);
    state(&e, QGPU_SK_TEXTURE3, 1); state(&e, QGPU_SK_TEX3_BIND, 21);
    state(&e, QGPU_SK_TEX3_ENV_MODE, 0x8570);
    state(&e, QGPU_SK_TEX3_ENV_COLOR, 0xFF400000);
    state(&e, QGPU_SK_COMBINE0 + 3, QGPU_COMBINE(QGPU_CB_SUBTRACT, QGPU_CB_REPLACE, 0, 0));
    state(&e, QGPU_SK_COMBINE_SRC0 + 3,
          QGPU_COMBINE_SRC_RGB(0, QGPU_CS_PREVIOUS, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_RGB(1, QGPU_CS_CONSTANT, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_A(0, QGPU_CS_PREVIOUS, QGPU_CA_ALPHA));
    texn_op(&e, 3, 4);
    state(&e, QGPU_SK_TEXTURE2, 0); state(&e, QGPU_SK_TEXTURE3, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 8, 8);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x40FF00), "unités 2 et 3 : %06x (st %u)", p, st);

    /* validations */
    e.off = e.start = CMD_OFF;
    texn_op(&e, 3, QGPU_MAX_UNITS + 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "%d unités refusées : st %u", QGPU_MAX_UNITS + 1, st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_COMBINE0, QGPU_COMBINE(QGPU_CB_MODULATE, QGPU_CB_MODULATE, 3, 0));
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "échelle 8 refusée : st %u", st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_COMBINE0, QGPU_COMBINE(QGPU_CB_MODULATE, QGPU_CB_DOT3_RGB, 0, 0));
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "DOT3 en alpha refusé : st %u", st);
}

/* ───────────────────────────── v6 : stencil ─────────────────────────────
 *
 * Sur une NOUVELLE surface couleur + profondeur + stencil (id 3). Comme
 * ailleurs dans ce fichier, aucun point testé n'est sur une arête : les règles
 * de remplissage diffèrent entre le rasteriseur logiciel et le GPU hôte.
 * Points de référence : (8,8) dans le quart haut-gauche, (16,32) hors de ce
 * quart mais dans le triangle plein, (56,56) dans le quart bas-droit. */
static uint32_t sten(const uint8_t *shmem, uint32_t x, uint32_t y)
{
    return qgpu_ld32(shmem + RB_OFF + y * STRIDE + x * 4);
}

static void sten_xfer(Emit *e, uint32_t op, uint32_t surf)
{
    emit(e, QGPU_CMD_HDR(op, QGPU_LEN_SURF_XFER));
    emit(e, surf); emit(e, RB_OFF); emit(e, STRIDE); emit(e, 0); emit(e, 0);
    emit(e, W); emit(e, H);
}

static void sop(Emit *e, uint32_t fail, uint32_t zfail, uint32_t zpass)
{
    state(e, QGPU_SK_STENCIL_OP_FAIL, fail);
    state(e, QGPU_SK_STENCIL_OP_ZFAIL, zfail);
    state(e, QGPU_SK_STENCIL_OP_ZPASS, zpass);
}

/* Triangle rectangle de côté `side` au coin haut-gauche, puis au coin bas-droit. */
static void tri_tl(Emit *v, float side, float z, float r, float g, float b)
{
    vertexz(v, 0, 0, z, r, g, b, 1);
    vertexz(v, side, 0, z, r, g, b, 1);
    vertexz(v, 0, side, z, r, g, b, 1);
}

static void tri_br(Emit *v, float side, float z, float r, float g, float b)
{
    vertexz(v, W, H, z, r, g, b, 1);
    vertexz(v, W - side, H, z, r, g, b, 1);
    vertexz(v, W, H - side, z, r, g, b, 1);
}

/* Le second triangle du tampon de sommets : 3 sommets de 8 mots. */
#define VTX2 (VTX_OFF + 24 * 4)

static void draw_second(Emit *e)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES, QGPU_LEN_DRAW));
    emit(e, 3); emit(e, VTX2);
}

static void run_v6(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v;
    uint32_t st, i;

    e.base = shmem; e.off = e.start = CMD_OFF;
    v.base = shmem;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 3); emit(&e, W); emit(&e, H);
    emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH | QGPU_FMT_FLAG_STENCIL);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v6 : surface couleur + profondeur + stencil (st %u)", st);

    /* (a) masquage classique : un quart marque le stencil à 1 (couleur fermée),
       puis un triangle plein ne peint que là où le stencil vaut 1. */
    v.off = v.start = VTX_OFF;
    tri_tl(&v, 32, 0, 1, 1, 1);
    v.off = v.start = VTX2;
    tri_tl(&v, 64, 0, 1, 1, 1);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    state(&e, QGPU_SK_DEPTH_WRITE, 1);
    state(&e, QGPU_SK_STENCIL_CLEAR, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH | QGPU_CLEAR_STENCIL, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_STENCIL_TEST, 1);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0207);          /* ALWAYS */
    state(&e, QGPU_SK_STENCIL_REF, 1);
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_REPLACE);
    state(&e, QGPU_SK_COLOR_MASK, 0x0);
    draw_cmd(&e, 3);
    state(&e, QGPU_SK_COLOR_MASK, 0xF);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0202);          /* EQUAL */
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_KEEP);
    draw_second(&e);
    readback_cmd(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0xFFFFFF && px(shmem, 16, 32) == 0 &&
          px(shmem, 50, 50) == 0,
          "masquage EQUAL 1 : %06x (dedans) %06x (hors du masque) %06x (fond) (st %u)",
          px(shmem, 8, 8), px(shmem, 16, 32), px(shmem, 50, 50), st);

    /* (b) INCR deux fois (stencil = 2 dans le quart), puis LESS 1 et GREATER 1. */
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_STENCIL, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0207);
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_INCR);
    state(&e, QGPU_SK_COLOR_MASK, 0x0);
    draw_cmd(&e, 3);
    draw_cmd(&e, 3);
    state(&e, QGPU_SK_COLOR_MASK, 0xF);
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_KEEP);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0201);          /* LESS : 1 < 2 dedans */
    draw_second(&e);
    readback_cmd(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0xFFFFFF && px(shmem, 16, 32) == 0,
          "INCR ×2 puis LESS 1 : %06x %06x (st %u)",
          px(shmem, 8, 8), px(shmem, 16, 32), st);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0204);          /* GREATER : 1 > 0 hors du quart */
    draw_second(&e);
    readback_cmd(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0 && px(shmem, 16, 32) == 0xFFFFFF,
          "GREATER 1 : le complément : %06x %06x (st %u)",
          px(shmem, 8, 8), px(shmem, 16, 32), st);

    /* (b bis) saturation de INCR/DECR, bouclage des variantes _WRAP, INVERT.
       Le triangle plein est toujours au second emplacement de sommets. */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_STENCIL_CLEAR, 0);
    clear_cmd(&e, QGPU_CLEAR_STENCIL, 0, 1.0f);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0207);
    state(&e, QGPU_SK_COLOR_MASK, 0x0);
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_DECR);
    draw_second(&e);                                  /* 0 − 1 sature à 0 */
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_DECR_WRAP);
    draw_second(&e);                                  /* 0 − 1 boucle à 255 */
    sten_xfer(&e, QGPU_OP_STENCIL_READBACK, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && sten(shmem, 8, 8) == 255 && sten(shmem, 16, 32) == 255,
          "DECR sature puis DECR_WRAP boucle : %u %u (st %u)",
          sten(shmem, 8, 8), sten(shmem, 16, 32), st);
    e.off = e.start = CMD_OFF;
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_INCR);
    draw_second(&e);                                  /* 255 + 1 sature à 255 */
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_INCR_WRAP);
    draw_second(&e);                                  /* 255 + 1 boucle à 0 */
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_INVERT);
    draw_second(&e);                                  /* ~0 = 255 */
    state(&e, QGPU_SK_COLOR_MASK, 0xF);
    sten_xfer(&e, QGPU_OP_STENCIL_READBACK, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && sten(shmem, 8, 8) == 255 && sten(shmem, 16, 32) == 255,
          "INCR sature, INCR_WRAP boucle, INVERT : %u %u (st %u)",
          sten(shmem, 8, 8), sten(shmem, 16, 32), st);

    /* (c) zfail contre zpass, profondeur active : le quart haut-gauche est
       derrière le fond effacé (échec LESS → zfail = INCR), le quart bas-droit
       devant (zpass = REPLACE par REF = 5). */
    v.off = v.start = VTX_OFF;
    tri_tl(&v, 32, 0.8f, 1, 0, 0);
    tri_br(&v, 32, 0.2f, 0, 1, 0);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_STENCIL_CLEAR, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH | QGPU_CLEAR_STENCIL, 0xFF000000, 0.5f);
    state(&e, QGPU_SK_DEPTH_TEST, 1);
    state(&e, QGPU_SK_DEPTH_FUNC, 0x0201);            /* LESS */
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0207);
    state(&e, QGPU_SK_STENCIL_REF, 5);
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_INCR, QGPU_SOP_REPLACE);
    state(&e, QGPU_SK_COLOR_MASK, 0x0);
    draw_cmd(&e, 3);
    draw_second(&e);
    state(&e, QGPU_SK_COLOR_MASK, 0xF);
    sten_xfer(&e, QGPU_OP_STENCIL_READBACK, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && sten(shmem, 8, 8) == 1 && sten(shmem, 56, 56) == 5 &&
          sten(shmem, 16, 32) == 0,
          "zfail = INCR, zpass = REPLACE : %u %u %u (st %u)",
          sten(shmem, 8, 8), sten(shmem, 56, 56), sten(shmem, 16, 32), st);

    /* (f) STENCIL_UPLOAD : 3 partout, relu tel quel, et le test le voit. */
    for (i = 0; i < W * H; i++) {
        qgpu_st32(shmem + RB_OFF + i * 4, 3);
    }
    e.off = e.start = CMD_OFF;
    sten_xfer(&e, QGPU_OP_STENCIL_UPLOAD, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    /* deux soumissions : la zone de relecture est aussi celle de l'envoi, on la
       salit entre les deux pour ne rien relire de rémanent. */
    for (i = 0; i < W * H; i++) {
        qgpu_st32(shmem + RB_OFF + i * 4, 0xDEADBEEF);
    }
    e.off = e.start = CMD_OFF;
    sten_xfer(&e, QGPU_OP_STENCIL_READBACK, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && sten(shmem, 8, 8) == 3 && sten(shmem, 56, 56) == 3 &&
          sten(shmem, 16, 32) == 3,
          "STENCIL_UPLOAD puis relecture : %u %u %u (st %u)",
          sten(shmem, 8, 8), sten(shmem, 56, 56), sten(shmem, 16, 32), st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0202);          /* EQUAL 3 */
    state(&e, QGPU_SK_STENCIL_REF, 3);
    v.off = v.start = VTX2;
    tri_tl(&v, 64, 0, 0, 1, 1);
    draw_second(&e);
    readback_cmd(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00FFFF && px(shmem, 16, 32) == 0x00FFFF,
          "le stencil envoyé pilote le test : %06x %06x (st %u)",
          px(shmem, 8, 8), px(shmem, 16, 32), st);

    /* (d) masque d'écriture : REPLACE de 0xFF à travers 0x0F ne pose que 0x0F. */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_STENCIL_CLEAR, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_STENCIL, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_STENCIL_WRITE_MASK, 0x0F);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0207);
    state(&e, QGPU_SK_STENCIL_REF, 0xFF);
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_REPLACE);
    state(&e, QGPU_SK_COLOR_MASK, 0x0);
    draw_second(&e);
    state(&e, QGPU_SK_COLOR_MASK, 0xF);
    state(&e, QGPU_SK_STENCIL_WRITE_MASK, 0xFF);
    sten_xfer(&e, QGPU_OP_STENCIL_READBACK, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && sten(shmem, 8, 8) == 0x0F && sten(shmem, 16, 32) == 0x0F &&
          sten(shmem, 50, 50) == 0,
          "masque d'écriture 0x0F : %02x %02x %02x (st %u)",
          sten(shmem, 8, 8), sten(shmem, 16, 32), sten(shmem, 50, 50), st);

    /* (d bis) masque de valeur : EQUAL 0xFF passe à travers 0x0F, pas à travers 0xFF. */
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_KEEP);
    state(&e, QGPU_SK_STENCIL_VALUE_MASK, 0x0F);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0202);
    draw_second(&e);
    readback_cmd(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00FFFF,
          "masque de valeur 0x0F : EQUAL 0xFF passe : %06x (st %u)", px(shmem, 8, 8), st);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_STENCIL_VALUE_MASK, 0xFF);
    draw_second(&e);
    readback_cmd(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0,
          "masque de valeur 0xFF : EQUAL 0xFF échoue : %06x (st %u)", px(shmem, 8, 8), st);

    /* (e) effacement à une valeur non nulle, limité par les ciseaux. */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_STENCIL_CLEAR, 0);
    clear_cmd(&e, QGPU_CLEAR_STENCIL, 0, 1.0f);
    state(&e, QGPU_SK_STENCIL_CLEAR, 0x42);
    state(&e, QGPU_SK_SCISSOR, 1);
    state(&e, QGPU_SK_SCISSOR_X, 0); state(&e, QGPU_SK_SCISSOR_Y, 0);
    state(&e, QGPU_SK_SCISSOR_W, 8); state(&e, QGPU_SK_SCISSOR_H, 8);
    clear_cmd(&e, QGPU_CLEAR_STENCIL, 0, 1.0f);
    state(&e, QGPU_SK_SCISSOR, 0);
    sten_xfer(&e, QGPU_OP_STENCIL_READBACK, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && sten(shmem, 2, 2) == 0x42 && sten(shmem, 20, 20) == 0,
          "effacement du stencil à 0x42 sous ciseaux : %02x %02x (st %u)",
          sten(shmem, 2, 2), sten(shmem, 20, 20), st);
    /* et il respecte le masque d'écriture, comme glClear */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_STENCIL_WRITE_MASK, 0xF0);
    state(&e, QGPU_SK_STENCIL_CLEAR, 0x0F);
    clear_cmd(&e, QGPU_CLEAR_STENCIL, 0, 1.0f);
    state(&e, QGPU_SK_STENCIL_WRITE_MASK, 0xFF);
    sten_xfer(&e, QGPU_OP_STENCIL_READBACK, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && sten(shmem, 2, 2) == 0x02 && sten(shmem, 20, 20) == 0,
          "effacement à travers le masque 0xF0 : %02x %02x (st %u)",
          sten(shmem, 2, 2), sten(shmem, 20, 20), st);

    /* La profondeur doit continuer à marcher sur un tampon combiné : c'est le
       chemin que le backend GL a dû refaire (DEPTH24_STENCIL8). */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_STENCIL_TEST, 0);
    state(&e, QGPU_SK_DEPTH_WRITE, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_DEPTH_TEST, 1);
    v.off = v.start = VTX2;
    tri_tl(&v, 64, 0.25f, 1, 0, 0);
    draw_second(&e);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 3); emit(&e, RB_OFF); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0);
    emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        float d = qgpu_u2f(qgpu_ld32(shmem + RB_OFF + 8 * STRIDE + 8 * 4));
        float bg = qgpu_u2f(qgpu_ld32(shmem + RB_OFF + 50 * STRIDE + 50 * 4));
        CHECK(st == QGPU_ST_OK && d > 0.24f && d < 0.26f && bg > 0.999f,
              "profondeur sur surface avec stencil : %g (triangle) %g (fond)", d, bg);
    }
    for (i = 0; i < W * H; i++) {
        qgpu_st32(shmem + RB_OFF + i * 4, qgpu_f2u(0.1f));
    }
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_UPLOAD, QGPU_LEN_SURF_XFER));
    emit(&e, 3); emit(&e, RB_OFF); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0);
    emit(&e, W); emit(&e, H);
    v.off = v.start = VTX2;
    tri_tl(&v, 64, 0.15f, 0, 1, 0);
    draw_second(&e);
    readback_cmd(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0xFF0000,
          "DEPTH_UPLOAD sur tampon combiné respecté : %06x (st %u)", px(shmem, 8, 8), st);
    /* et il n'a pas écrasé le stencil (0x02 depuis l'effacement masqué) */
    e.off = e.start = CMD_OFF;
    sten_xfer(&e, QGPU_OP_STENCIL_READBACK, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && sten(shmem, 2, 2) == 0x02,
          "DEPTH_UPLOAD préserve le stencil : %02x (st %u)", sten(shmem, 2, 2), st);
    /* et réciproquement : STENCIL_UPLOAD ne doit pas toucher la profondeur
       (0,1 partout depuis le DEPTH_UPLOAD ci-dessus). */
    for (i = 0; i < W * H; i++) {
        qgpu_st32(shmem + RB_OFF + i * 4, 0x55);
    }
    e.off = e.start = CMD_OFF;
    sten_xfer(&e, QGPU_OP_STENCIL_UPLOAD, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 3); emit(&e, RB_OFF); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0);
    emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        float d = qgpu_u2f(qgpu_ld32(shmem + RB_OFF + 8 * STRIDE + 8 * 4));
        CHECK(st == QGPU_ST_OK && d > 0.09f && d < 0.11f,
              "STENCIL_UPLOAD préserve la profondeur : %g (st %u)", d, st);
    }

    /* (g) validations */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_STENCIL_FUNC, 0x1234);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "fonction de stencil invalide refusée : st %u", st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_STENCIL_OP_ZPASS, 0x1234);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "opération de stencil invalide refusée : st %u", st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_STENCIL_REF, 256);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "REF hors de 0..255 refusé : st %u", st);
    e.off = e.start = CMD_OFF;
    sten_xfer(&e, QGPU_OP_STENCIL_READBACK, 2);       /* surface 2 : profondeur seule */
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "relecture de stencil sans tampon refusée : st %u", st);
    e.off = e.start = CMD_OFF;
    sten_xfer(&e, QGPU_OP_STENCIL_UPLOAD, 1);         /* surface 1 : couleur seule */
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "envoi de stencil sans tampon refusé : st %u", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 4); emit(&e, W); emit(&e, H);
    emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_STENCIL);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "stencil sans profondeur refusé : st %u", st);

    /* état rendu au repos pour la suite */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    state(&e, QGPU_SK_STENCIL_TEST, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
}

/* ═══════════════════════ v7 : géométrie brute ═══════════════════════════════
 *
 * Tout passe par DRAW_RAW : c'est l'hôte qui transforme, éclaire, découpe et
 * aplatit. Deux règles de lecture :
 *   - aucun point testé n'est sur une arête (les règles de remplissage
 *     diffèrent entre le rasteriseur de référence et le GPU) ;
 *   - la projection « pixels » mat_ortho_px est glOrtho(0, W, H, 0, 0, −1) :
 *     un sommet (x, y, z) y donne le pixel (x, y) et la profondeur fenêtre z,
 *     exactement comme le chemin DRAW_TRIANGLES. C'est elle qui rend les deux
 *     chemins comparables, et c'est celle que le plugin invité utilisera.
 */
#define IDX_OFF 0xC000u

static void mat_identity(float *m)
{
    memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

/* glOrtho, en ordre colonne. */
static void mat_ortho(float *m, float l, float r, float b, float t, float n, float f)
{
    memset(m, 0, 16 * sizeof(float));
    m[0] = 2.0f / (r - l);
    m[5] = 2.0f / (t - b);
    m[10] = -2.0f / (f - n);
    m[12] = -(r + l) / (r - l);
    m[13] = -(t + b) / (t - b);
    m[14] = -(f + n) / (f - n);
    m[15] = 1.0f;
}

static void mat_ortho_px(float *m)
{
    mat_ortho(m, 0.0f, (float)W, (float)H, 0.0f, 0.0f, -1.0f);
}

/* glFrustum, en ordre colonne. */
static void mat_frustum(float *m, float l, float r, float b, float t, float n, float f)
{
    memset(m, 0, 16 * sizeof(float));
    m[0] = 2.0f * n / (r - l);
    m[5] = 2.0f * n / (t - b);
    m[8] = (r + l) / (r - l);
    m[9] = (t + b) / (t - b);
    m[10] = -(f + n) / (f - n);
    m[11] = -1.0f;
    m[14] = -2.0f * f * n / (f - n);
}

static void set_matrix(Emit *e, uint32_t which, const float *m)
{
    int i;
    emit(e, QGPU_CMD_HDR(QGPU_OP_SET_MATRIX, QGPU_LEN_SET_MATRIX));
    emit(e, which);
    for (i = 0; i < 16; i++) {
        emitf(e, m[i]);
    }
}

static void set_current(Emit *e, uint32_t what, float x, float y, float z, float w)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_SET_CURRENT, QGPU_LEN_SET_CURRENT));
    emit(e, what); emitf(e, x); emitf(e, y); emitf(e, z); emitf(e, w);
}

static void set_light(Emit *e, uint32_t i, uint32_t on, const float *amb,
                      const float *dif, const float *spec, const float *pos,
                      const float *sdir, float sexp, float scut,
                      float a0, float a1, float a2)
{
    int k;
    emit(e, QGPU_CMD_HDR(QGPU_OP_SET_LIGHT, QGPU_LEN_SET_LIGHT));
    emit(e, i); emit(e, on);
    for (k = 0; k < 4; k++) { emitf(e, amb[k]); }
    for (k = 0; k < 4; k++) { emitf(e, dif[k]); }
    for (k = 0; k < 4; k++) { emitf(e, spec[k]); }
    for (k = 0; k < 4; k++) { emitf(e, pos[k]); }
    for (k = 0; k < 3; k++) { emitf(e, sdir[k]); }
    emitf(e, sexp); emitf(e, scut);
    emitf(e, a0); emitf(e, a1); emitf(e, a2);
}

static void set_material(Emit *e, uint32_t face, const float *amb, const float *dif,
                         const float *spec, const float *emi, float shin)
{
    int k;
    emit(e, QGPU_CMD_HDR(QGPU_OP_SET_MATERIAL, QGPU_LEN_SET_MATERIAL));
    emit(e, face);
    for (k = 0; k < 4; k++) { emitf(e, amb[k]); }
    for (k = 0; k < 4; k++) { emitf(e, dif[k]); }
    for (k = 0; k < 4; k++) { emitf(e, spec[k]); }
    for (k = 0; k < 4; k++) { emitf(e, emi[k]); }
    emitf(e, shin);
}

static void set_light_model(Emit *e, float r, float g, float b, float a)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_SET_LIGHT_MODEL, QGPU_LEN_SET_LIGHT_MODEL));
    emitf(e, r); emitf(e, g); emitf(e, b); emitf(e, a);
}

static void set_texgen(Emit *e, uint32_t unit, uint32_t coord, uint32_t on,
                       uint32_t mode, const float *obj, const float *eye)
{
    int k;
    emit(e, QGPU_CMD_HDR(QGPU_OP_SET_TEXGEN, QGPU_LEN_SET_TEXGEN));
    emit(e, unit); emit(e, coord); emit(e, on); emit(e, mode);
    for (k = 0; k < 4; k++) { emitf(e, obj[k]); }
    for (k = 0; k < 4; k++) { emitf(e, eye[k]); }
}

static void set_clip_plane(Emit *e, uint32_t i, uint32_t on,
                           float a, float b, float c, float d)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_SET_CLIP_PLANE, QGPU_LEN_SET_CLIP_PLANE));
    emit(e, i); emit(e, on);
    emitf(e, a); emitf(e, b); emitf(e, c); emitf(e, d);
}

/* [mode, n, voff, pas serré, format, ioff, itype, premier, nverts] */
static void draw_raw(Emit *e, uint32_t mode, uint32_t count, uint32_t fmt,
                     uint32_t nverts, uint32_t itype, uint32_t ioff)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW));
    emit(e, mode); emit(e, count); emit(e, VTX_OFF); emit(e, 0); emit(e, fmt);
    emit(e, ioff); emit(e, itype); emit(e, 0); emit(e, nverts);
}

/* Sommets bruts, format par format. */
static void rv2(Emit *v, float x, float y) { emitf(v, x); emitf(v, y); }

static void rv2c(Emit *v, float x, float y, float r, float g, float b, float a)
{
    emitf(v, x); emitf(v, y); emitf(v, r); emitf(v, g); emitf(v, b); emitf(v, a);
}

static void rv3c(Emit *v, float x, float y, float z,
                 float r, float g, float b, float a)
{
    emitf(v, x); emitf(v, y); emitf(v, z);
    emitf(v, r); emitf(v, g); emitf(v, b); emitf(v, a);
}

/* POS4 : la seule forme où le sommet porte un w, donc la seule qui peut
   demander une division perspective par ~0 (H4). */
static void rv4c(Emit *v, float x, float y, float z, float w,
                 float r, float g, float b, float a)
{
    emitf(v, x); emitf(v, y); emitf(v, z); emitf(v, w);
    emitf(v, r); emitf(v, g); emitf(v, b); emitf(v, a);
}

/* POS3 + normale : l'ordre du format est position, normale, couleur… */
static void rv3n(Emit *v, float x, float y, float z, float nx, float ny, float nz)
{
    emitf(v, x); emitf(v, y); emitf(v, z);
    emitf(v, nx); emitf(v, ny); emitf(v, nz);
}

static uint32_t snap[W * H];

static void take_snap(const uint8_t *shmem)
{
    memcpy(snap, shmem + RB_OFF, sizeof(snap));
}

static int same_snap(const uint8_t *shmem)
{
    return memcmp(snap, shmem + RB_OFF, sizeof(snap)) == 0;
}

#define VF_P2   ((uint32_t)QGPU_VF_POS(2))
#define VF_P3   ((uint32_t)QGPU_VF_POS(3))
#define VF_P4   ((uint32_t)QGPU_VF_POS(4))
#define VF_P2C  (VF_P2 | QGPU_VF_COLOR)
#define VF_P3C  (VF_P3 | QGPU_VF_COLOR)
#define VF_P4C  (VF_P4 | QGPU_VF_COLOR)

static void run_v7(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v, t;
    float m[16], mv[16];
    uint32_t st, p, i;
    static const float zero4[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    static const float black4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    static const float white4[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    static const float red4[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    static const float green4[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
    static const float dir_z[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
    static const float nospot[3] = { 0.0f, 0.0f, -1.0f };

    e.base = shmem; v.base = shmem; t.base = shmem;
    mat_ortho_px(m);
    mat_identity(mv);

    /* Contexte neuf : état GL et état géométrique aux valeurs initiales. */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 2);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v7 : contexte neuf et projection en pixels (st %u)", st);

    /* (a) ÉQUIVALENCE DES CHEMINS ET SENS DE L'IMAGE. Le même triangle
       asymétrique par DRAW_TRIANGLES (pixels) et par DRAW_RAW (ortho
       équivalente) : mêmes pixels, donc même sens — (30,8) est dedans,
       (8,30) dehors, ce qui ne serait pas vrai si l'image était retournée. */
    v.off = v.start = VTX_OFF;
    vertex(&v, 4, 4, 1, 0, 0); vertex(&v, 60, 4, 1, 0, 0); vertex(&v, 4, 20, 1, 0, 0);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_cmd(&e, 3);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000 &&
          px(shmem, 8, 10) == 0xFF0000 && px(shmem, 8, 30) == 0x0000FF &&
          px(shmem, 50, 16) == 0x0000FF,
          "(a) chemin pixels : %06x %06x %06x %06x (st %u)", px(shmem, 30, 8),
          px(shmem, 8, 10), px(shmem, 8, 30), px(shmem, 50, 16), st);
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4, 4, 1, 0, 0, 1); rv2c(&v, 60, 4, 1, 0, 0, 1); rv2c(&v, 4, 20, 1, 0, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000 &&
          px(shmem, 8, 10) == 0xFF0000 && px(shmem, 8, 30) == 0x0000FF &&
          px(shmem, 50, 16) == 0x0000FF,
          "(a) chemin brut, MÊME image et MÊME sens : %06x %06x %06x %06x (st %u)",
          px(shmem, 30, 8), px(shmem, 8, 10), px(shmem, 8, 30), px(shmem, 50, 16), st);

    /* (b) MODÈLE-VUE ET PROJECTION. Translation. */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 0, 0, 0, 1, 0, 1); rv2c(&v, 16, 0, 0, 1, 0, 1);
    rv2c(&v, 16, 16, 0, 1, 0, 1); rv2c(&v, 0, 16, 0, 1, 0, 1);
    mat_identity(mv); mv[12] = 20.0f; mv[13] = 10.0f;
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_QUADS, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 24, 14) == 0x00FF00 &&
          px(shmem, 34, 24) == 0x00FF00 && px(shmem, 10, 10) == 0 &&
          px(shmem, 40, 30) == 0,
          "(b) translation (20,10) : %06x %06x | %06x %06x (st %u)",
          px(shmem, 24, 14), px(shmem, 34, 24), px(shmem, 10, 10),
          px(shmem, 40, 30), st);

    /* Rotation de 90° autour de z, puis translation : le +x objet part vers le
       +y écran. Le triangle (0,0)(24,0)(0,8) atterrit en (32,20)(32,44)(24,20). */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 0, 0, 0, 1, 1, 1); rv2c(&v, 24, 0, 0, 1, 1, 1); rv2c(&v, 0, 8, 0, 1, 1, 1);
    mat_identity(mv);
    mv[0] = 0.0f; mv[1] = 1.0f; mv[4] = -1.0f; mv[5] = 0.0f;
    mv[12] = 32.0f; mv[13] = 20.0f;
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 24) == 0x00FFFF &&
          px(shmem, 40, 22) == 0,
          "(b) rotation 90° : dedans %06x, hors (sans rotation il serait dedans) %06x",
          px(shmem, 30, 24), px(shmem, 40, 22));

    /* Perspective : glFrustum(±1, ±1, 1, 100). Un quad de côté 2 à z = −2 se
       projette sur la moitié centrale de l'écran (16..48 en x comme en y). */
    v.off = v.start = VTX_OFF;
    rv3c(&v, -1, -1, -2, 1, 1, 0, 1); rv3c(&v, 1, -1, -2, 1, 1, 0, 1);
    rv3c(&v, 1, 1, -2, 1, 1, 0, 1); rv3c(&v, -1, 1, -2, 1, 1, 0, 1);
    mat_frustum(m, -1, 1, -1, 1, 1, 100);
    mat_identity(mv);
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_QUADS, 4, VF_P3C, 4, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0xFFFF00 &&
          px(shmem, 20, 44) == 0xFFFF00 && px(shmem, 10, 32) == 0 &&
          px(shmem, 32, 56) == 0,
          "(b) perspective : %06x %06x | %06x %06x",
          px(shmem, 32, 32), px(shmem, 20, 44), px(shmem, 10, 32), px(shmem, 32, 56));

    /* (h bis) DÉCOUPE PAR LE PLAN PROCHE : un triangle dont un sommet est
       DERRIÈRE l'œil (z = +2). Il doit devenir le trapèze (16,48) (48,48)
       (56,56) (8,56), calculé à la main. */
    v.off = v.start = VTX_OFF;
    rv3c(&v, -1, -1, -2, 0, 1, 1, 1); rv3c(&v, 1, -1, -2, 0, 1, 1, 1);
    rv3c(&v, 0, 0, 2, 0, 1, 1, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 32, 52) == 0x00FFFF &&
          px(shmem, 32, 40) == 0 && px(shmem, 32, 60) == 0,
          "(h) découpe par le plan proche : %06x (dedans) %06x %06x (dehors) (st %u)",
          px(shmem, 32, 52), px(shmem, 32, 40), px(shmem, 32, 60), st);

    /* (c) LES DIX MODES, non indexés puis indexés en u16 et u32. */
    mat_ortho_px(m);
    mat_identity(mv);
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        /* Tableaux d'indices identité, en u16 et en u32 : l'image doit être
           la même que sans indices, au pixel près. */
        static const struct {
            uint32_t mode, n;
            const char *name;
        } modes[10] = {
            { QGPU_PRIM_MODE_POINTS,         2, "POINTS" },
            { QGPU_PRIM_MODE_LINES,          4, "LINES" },
            { QGPU_PRIM_MODE_LINE_LOOP,      4, "LINE_LOOP" },
            { QGPU_PRIM_MODE_LINE_STRIP,     4, "LINE_STRIP" },
            { QGPU_PRIM_MODE_TRIANGLES,      3, "TRIANGLES" },
            { QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, "TRIANGLE_STRIP" },
            { QGPU_PRIM_MODE_TRIANGLE_FAN,   4, "TRIANGLE_FAN" },
            { QGPU_PRIM_MODE_QUADS,          4, "QUADS" },
            { QGPU_PRIM_MODE_QUAD_STRIP,     6, "QUAD_STRIP" },
            { QGPU_PRIM_MODE_POLYGON,        5, "POLYGON" }
        };
        uint32_t k;
        int all_indexed_ok = 1;

        for (k = 0; k < 10; k++) {
            v.off = v.start = VTX_OFF;
            switch (modes[k].mode) {
            case QGPU_PRIM_MODE_POINTS:
                rv2c(&v, 10, 10, 1, 0, 1, 1); rv2c(&v, 50, 50, 1, 0, 1, 1);
                break;
            case QGPU_PRIM_MODE_LINES:
                rv2c(&v, 4, 10.5f, 0, 1, 0, 1); rv2c(&v, 60, 10.5f, 0, 1, 0, 1);
                rv2c(&v, 4, 40.5f, 0, 1, 0, 1); rv2c(&v, 60, 40.5f, 0, 1, 0, 1);
                break;
            case QGPU_PRIM_MODE_LINE_LOOP:
            case QGPU_PRIM_MODE_LINE_STRIP:
                rv2c(&v, 4.5f, 20.5f, 0, 1, 0, 1); rv2c(&v, 40.5f, 20.5f, 0, 1, 0, 1);
                rv2c(&v, 40.5f, 50.5f, 0, 1, 0, 1); rv2c(&v, 4.5f, 50.5f, 0, 1, 0, 1);
                break;
            case QGPU_PRIM_MODE_TRIANGLES:
                rv2c(&v, 4, 4, 1, 1, 0, 1); rv2c(&v, 60, 4, 1, 1, 0, 1);
                rv2c(&v, 4, 60, 1, 1, 0, 1);
                break;
            case QGPU_PRIM_MODE_TRIANGLE_STRIP:
                rv2c(&v, 8, 8, 0, 1, 1, 1); rv2c(&v, 8, 56, 0, 1, 1, 1);
                rv2c(&v, 56, 8, 0, 1, 1, 1); rv2c(&v, 56, 56, 0, 1, 1, 1);
                break;
            case QGPU_PRIM_MODE_TRIANGLE_FAN:
                rv2c(&v, 32, 32, 1, 1, 1, 1); rv2c(&v, 8, 8, 1, 1, 1, 1);
                rv2c(&v, 56, 8, 1, 1, 1, 1); rv2c(&v, 56, 56, 1, 1, 1, 1);
                break;
            case QGPU_PRIM_MODE_QUADS:
                rv2c(&v, 8, 8, 1, 0, 0, 1); rv2c(&v, 56, 8, 1, 0, 0, 1);
                rv2c(&v, 56, 56, 1, 0, 0, 1); rv2c(&v, 8, 56, 1, 0, 0, 1);
                break;
            case QGPU_PRIM_MODE_QUAD_STRIP:
                rv2c(&v, 8, 8, 0, 0, 1, 1); rv2c(&v, 8, 56, 0, 0, 1, 1);
                rv2c(&v, 32, 8, 0, 0, 1, 1); rv2c(&v, 32, 56, 0, 0, 1, 1);
                rv2c(&v, 56, 8, 0, 0, 1, 1); rv2c(&v, 56, 56, 0, 0, 1, 1);
                break;
            default:                                     /* POLYGON : pentagone */
                rv2c(&v, 32, 6, 1, 1, 1, 1); rv2c(&v, 58, 26, 1, 1, 1, 1);
                rv2c(&v, 48, 58, 1, 1, 1, 1); rv2c(&v, 16, 58, 1, 1, 1, 1);
                rv2c(&v, 6, 26, 1, 1, 1, 1);
                break;
            }
            e.off = e.start = CMD_OFF;
            clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
            state(&e, QGPU_SK_POINT_SIZE, qgpu_f2u(4.0f));
            draw_raw(&e, modes[k].mode, modes[k].n, VF_P2C, modes[k].n,
                     QGPU_IDX_NONE, 0);
            state(&e, QGPU_SK_POINT_SIZE, qgpu_f2u(1.0f));
            readback_cmd(&e, 2);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            take_snap(shmem);
            switch (modes[k].mode) {
            case QGPU_PRIM_MODE_POINTS:
                CHECK(st == QGPU_ST_OK && px(shmem, 9, 9) == 0xFF00FF &&
                      px(shmem, 51, 51) == 0xFF00FF && px(shmem, 30, 30) == 0,
                      "(c) POINTS : %06x %06x %06x", px(shmem, 9, 9),
                      px(shmem, 51, 51), px(shmem, 30, 30));
                break;
            case QGPU_PRIM_MODE_LINES:
                CHECK(st == QGPU_ST_OK && px(shmem, 30, 10) == 0x00FF00 &&
                      px(shmem, 30, 40) == 0x00FF00 && px(shmem, 30, 25) == 0,
                      "(c) LINES : %06x %06x %06x", px(shmem, 30, 10),
                      px(shmem, 30, 40), px(shmem, 30, 25));
                break;
            case QGPU_PRIM_MODE_LINE_STRIP:
                CHECK(st == QGPU_ST_OK && px(shmem, 20, 20) == 0x00FF00 &&
                      px(shmem, 40, 35) == 0x00FF00 && px(shmem, 4, 35) == 0,
                      "(c) LINE_STRIP (3 côtés) : %06x %06x | %06x",
                      px(shmem, 20, 20), px(shmem, 40, 35), px(shmem, 4, 35));
                break;
            case QGPU_PRIM_MODE_LINE_LOOP:
                CHECK(st == QGPU_ST_OK && px(shmem, 20, 20) == 0x00FF00 &&
                      px(shmem, 4, 35) == 0x00FF00,
                      "(c) LINE_LOOP (le 4e côté ferme) : %06x %06x",
                      px(shmem, 20, 20), px(shmem, 4, 35));
                break;
            case QGPU_PRIM_MODE_TRIANGLES:
                CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0xFFFF00 &&
                      px(shmem, 50, 50) == 0,
                      "(c) TRIANGLES : %06x %06x", px(shmem, 8, 8), px(shmem, 50, 50));
                break;
            case QGPU_PRIM_MODE_TRIANGLE_STRIP:
                CHECK(st == QGPU_ST_OK && px(shmem, 16, 16) == 0x00FFFF &&
                      px(shmem, 48, 48) == 0x00FFFF && px(shmem, 4, 4) == 0,
                      "(c) TRIANGLE_STRIP : %06x %06x %06x", px(shmem, 16, 16),
                      px(shmem, 48, 48), px(shmem, 4, 4));
                break;
            case QGPU_PRIM_MODE_TRIANGLE_FAN:
                CHECK(st == QGPU_ST_OK && px(shmem, 32, 20) == 0xFFFFFF &&
                      px(shmem, 48, 32) == 0xFFFFFF && px(shmem, 12, 50) == 0,
                      "(c) TRIANGLE_FAN : %06x %06x %06x", px(shmem, 32, 20),
                      px(shmem, 48, 32), px(shmem, 12, 50));
                break;
            case QGPU_PRIM_MODE_QUADS:
                CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0xFF0000 &&
                      px(shmem, 4, 4) == 0,
                      "(c) QUADS : %06x %06x", px(shmem, 32, 32), px(shmem, 4, 4));
                break;
            case QGPU_PRIM_MODE_QUAD_STRIP:
                CHECK(st == QGPU_ST_OK && px(shmem, 20, 32) == 0x0000FF &&
                      px(shmem, 44, 32) == 0x0000FF && px(shmem, 4, 4) == 0,
                      "(c) QUAD_STRIP : %06x %06x %06x", px(shmem, 20, 32),
                      px(shmem, 44, 32), px(shmem, 4, 4));
                break;
            default:
                CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0xFFFFFF &&
                      px(shmem, 2, 2) == 0,
                      "(c) POLYGON : %06x %06x", px(shmem, 32, 32), px(shmem, 2, 2));
                break;
            }
            /* mêmes sommets, indices identité : image identique */
            for (i = 0; i < modes[k].n; i++) {
                qgpu_st32(shmem + IDX_OFF + i * 2, 0);
                shmem[IDX_OFF + i * 2] = (uint8_t)(i >> 8);
                shmem[IDX_OFF + i * 2 + 1] = (uint8_t)i;
                qgpu_st32(shmem + IDX_OFF + 0x400 + i * 4, i);
            }
            e.off = e.start = CMD_OFF;
            clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
            state(&e, QGPU_SK_POINT_SIZE, qgpu_f2u(4.0f));
            draw_raw(&e, modes[k].mode, modes[k].n, VF_P2C, modes[k].n,
                     QGPU_IDX_U16, IDX_OFF);
            state(&e, QGPU_SK_POINT_SIZE, qgpu_f2u(1.0f));
            readback_cmd(&e, 2);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            if (st != QGPU_ST_OK || !same_snap(shmem)) {
                all_indexed_ok = 0;
                printf("       (u16 diffère pour %s, st %u)\n", modes[k].name, st);
            }
            e.off = e.start = CMD_OFF;
            clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
            state(&e, QGPU_SK_POINT_SIZE, qgpu_f2u(4.0f));
            draw_raw(&e, modes[k].mode, modes[k].n, VF_P2C, modes[k].n,
                     QGPU_IDX_U32, IDX_OFF + 0x400);
            state(&e, QGPU_SK_POINT_SIZE, qgpu_f2u(1.0f));
            readback_cmd(&e, 2);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            if (st != QGPU_ST_OK || !same_snap(shmem)) {
                all_indexed_ok = 0;
                printf("       (u32 diffère pour %s, st %u)\n", modes[k].name, st);
            }
        }
        CHECK(all_indexed_ok, "(c) indices u16 et u32 : image identique dans les 10 modes");
    }

    /* (d) OMBRAGE PLAT : sommet provoquant. TRIANGLES → le 3e sommet ;
       TRIANGLE_STRIP → le sommet i+2 de chaque triangle ; QUADS → le 4e. */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4, 4, 1, 0, 0, 1); rv2c(&v, 60, 4, 0, 1, 0, 1); rv2c(&v, 4, 60, 0, 0, 1, 1);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_SHADE_MODEL, 0x1D00);              /* GL_FLAT */
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x0000FF &&
          px(shmem, 40, 8) == 0x0000FF,
          "(d) TRIANGLES plat : couleur du 3e sommet : %06x %06x",
          px(shmem, 8, 8), px(shmem, 40, 8));
    v.off = v.start = VTX_OFF;
    rv2c(&v, 8, 8, 1, 0, 0, 1); rv2c(&v, 8, 56, 0, 1, 0, 1);
    rv2c(&v, 56, 8, 0, 0, 1, 1); rv2c(&v, 56, 56, 1, 1, 1, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 16, 16) == 0x0000FF &&
          px(shmem, 48, 48) == 0xFFFFFF,
          "(d) TRIANGLE_STRIP plat : sommets 2 puis 3 : %06x %06x",
          px(shmem, 16, 16), px(shmem, 48, 48));
    v.off = v.start = VTX_OFF;
    rv2c(&v, 8, 8, 1, 0, 0, 1); rv2c(&v, 56, 8, 0, 1, 0, 1);
    rv2c(&v, 56, 56, 0, 0, 1, 1); rv2c(&v, 8, 56, 1, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_QUADS, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_SHADE_MODEL, 0x1D01);              /* GL_SMOOTH */
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 20, 20) == 0xFFFF00 &&
          px(shmem, 44, 44) == 0xFFFF00,
          "(d) QUADS plat : couleur du 4e sommet : %06x %06x",
          px(shmem, 20, 20), px(shmem, 44, 44));

    /* (e) ÉLIMINATION DES FACES. En coordonnées fenêtre GL (y vers le haut),
       (4,4)(60,4)(4,60) en pixels tourne dans le sens horaire : c'est la face
       ARRIÈRE quand l'avant est GL_CCW. L'ordre inverse est l'avant. */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4, 4, 1, 0, 0, 1); rv2c(&v, 60, 4, 1, 0, 0, 1); rv2c(&v, 4, 60, 1, 0, 0, 1);
    rv2c(&v, 4, 4, 0, 1, 0, 1); rv2c(&v, 4, 60, 0, 1, 0, 1); rv2c(&v, 60, 4, 0, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_CULL_FACE, 1);
    state(&e, QGPU_SK_CULL_MODE, 0x0405);                /* GL_BACK */
    state(&e, QGPU_SK_FRONT_FACE, 0x0901);               /* GL_CCW */
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, VF_P2C, 6, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00FF00,
          "(e) CULL_BACK + CCW : seule la face avant (verte) reste : %06x",
          px(shmem, 8, 8));
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_FRONT_FACE, 0x0900);               /* GL_CW */
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, VF_P2C, 6, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0xFF0000,
          "(e) FRONT_FACE inversé : l'autre reste : %06x", px(shmem, 8, 8));
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_CULL_MODE, 0x0408);                /* GL_FRONT_AND_BACK */
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, VF_P2C, 6, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_CULL_FACE, 0);
    state(&e, QGPU_SK_CULL_MODE, 0x0405);
    state(&e, QGPU_SK_FRONT_FACE, 0x0901);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0,
          "(e) FRONT_AND_BACK : plus rien : %06x", px(shmem, 8, 8));

    /* (f) ÉCLAIRAGE. Ombrage PLAT partout : le triangle prend la couleur du
       sommet provoquant, qu'on calcule à la main — plus d'interpolation, donc
       plus d'écart de rastérisation entre les deux backends.
       Triangle (60,4) (4,60) (0,0) : le provoquant est l'origine de l'œil,
       et (20,20) est bien à l'intérieur. */
    v.off = v.start = VTX_OFF;
    rv3n(&v, 60, 4, 0, 0, 0.6f, 0.8f); rv3n(&v, 4, 60, 0, 0, 0.6f, 0.8f);
    rv3n(&v, 0, 0, 0, 0, 0.6f, 0.8f);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_SHADE_MODEL, 0x1D00);
    state(&e, QGPU_SK_LIGHTING, 1);
    set_light_model(&e, 0, 0, 0, 1);
    set_material(&e, 0x0408, black4, red4, black4, black4, 0.0f);
    set_light(&e, 0, 1, black4, white4, black4, dir_z, nospot, 0.0f, 180.0f,
              1.0f, 0.0f, 0.0f);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3 | QGPU_VF_NORMAL, 3,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 20, 20);
    /* n·VP = (0, 0.6, 0.8)·(0, 0, 1) = 0.8 ; 0.8 × 255 = 204 */
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0xCC0000),
          "(f) diffuse directionnelle sur face inclinée (204 attendu) : %06x (st %u)",
          p, st);
    /* 26/10 : une lumière SPOT dont le cône n'atteint pas le triangle n'enlève
       rien aux autres. Le GL d'Apple sur Metal retranchait aux points hors du
       cône l'éclairage des autres lumières (UT2004, docs/re/ut2004-arme-noire.md) :
       le backend gl éclaire ces dessins lui-même (qgpu-light.h). Spot en
       (0, 0, 10), tourné vers +z, cône de 45° : le triangle (z = 0) est derrière. */
    {
        static const float spot_pos[4] = { 0.0f, 0.0f, 10.0f, 1.0f };
        static const float spot_away[3] = { 0.0f, 0.0f, 1.0f };
        e.off = e.start = CMD_OFF;
        set_light(&e, 1, 1, black4, white4, black4, spot_pos, spot_away, 2.0f, 45.0f,
                  1.0f, 0.0f, 0.0f);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3 | QGPU_VF_NORMAL, 3,
                 QGPU_IDX_NONE, 0);
        set_light(&e, 1, 0, black4, white4, black4, spot_pos, spot_away, 2.0f, 45.0f,
                  1.0f, 0.0f, 0.0f);
        readback_cmd(&e, 2);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        p = px(shmem, 20, 20);
        CHECK(st == QGPU_ST_OK && near_rgb(p, 0xCC0000),
              "(f) spot hors champ : la diffuse de l'autre lumière reste (204 attendu) : "
              "%06x (st %u)", p, st);
    }

    /* Normalisation : modèle-vue diag(1,1,0.5) → l'inverse-transposée est
       diag(1,1,2), la normale devient (0, 0.6, 1.6) (n·VP = 1.6, saturé à 255)
       et, normalisée, 1.6/√2.92 = 0.9363 → 239. */
    mat_identity(mv);
    mv[10] = 0.5f;
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3 | QGPU_VF_NORMAL, 3,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 20, 20);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0xFF0000),
          "(f) sans NORMALIZE, l'échelle sature (255) : %06x", p);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_NORMALIZE, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3 | QGPU_VF_NORMAL, 3,
             QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_NORMALIZE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 20, 20);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0xEF0000),
          "(f) avec NORMALIZE (239 attendu) : %06x", p);
    mat_identity(mv);
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);

    /* Lumière ponctuelle avec atténuation : à (0,0,10), sommet en (0,0,0),
       d = 10, atténuation 1/(1 + 0.01×100) = 0.5 → 128. Normale (0,0,1). */
    v.off = v.start = VTX_OFF;
    rv3n(&v, 60, 4, 0, 0, 0, 1); rv3n(&v, 4, 60, 0, 0, 0, 1); rv3n(&v, 0, 0, 0, 0, 0, 1);
    e.off = e.start = CMD_OFF;
    set_material(&e, 0x0408, black4, white4, black4, black4, 0.0f);
    {
        float pos[4] = { 0.0f, 0.0f, 10.0f, 1.0f };
        set_light(&e, 0, 1, black4, white4, black4, pos, nospot, 0.0f, 180.0f,
                  1.0f, 0.0f, 0.01f);
    }
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3 | QGPU_VF_NORMAL, 3,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 20, 20);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x808080),
          "(f) ponctuelle, atténuation quadratique (128 attendu) : %06x (st %u)", p, st);

    /* Spot : axe à 45° du sommet, coupure 60° (donc dedans), exposant 2 :
       cos45^2 = 0.5 → 128. Puis coupure 30° : dehors → noir. */
    e.off = e.start = CMD_OFF;
    {
        float pos[4] = { 0.0f, 0.0f, 10.0f, 1.0f };
        float sd[3] = { 0.0f, -0.70710678f, -0.70710678f };
        set_light(&e, 0, 1, black4, white4, black4, pos, sd, 2.0f, 60.0f,
                  1.0f, 0.0f, 0.0f);
    }
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3 | QGPU_VF_NORMAL, 3,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 20, 20);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x808080),
          "(f) spot à 45°, exposant 2 (128 attendu) : %06x", p);
    e.off = e.start = CMD_OFF;
    {
        float pos[4] = { 0.0f, 0.0f, 10.0f, 1.0f };
        float sd[3] = { 0.0f, -0.70710678f, -0.70710678f };
        set_light(&e, 0, 1, black4, white4, black4, pos, sd, 2.0f, 30.0f,
                  1.0f, 0.0f, 0.0f);
    }
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3 | QGPU_VF_NORMAL, 3,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 20, 20) == 0,
          "(f) spot hors du cône de 30° : noir : %06x", px(shmem, 20, 20));

    /* Spéculaire, observateur à l'infini : n = (0, 0.6, 0.8), VP = h = (0,0,1),
       n·h = 0.8, brillance 4 → 0.8⁴ = 0.4096 → 104. */
    v.off = v.start = VTX_OFF;
    rv3n(&v, 60, 4, 0, 0, 0.6f, 0.8f); rv3n(&v, 4, 60, 0, 0, 0.6f, 0.8f);
    rv3n(&v, 0, 0, 0, 0, 0.6f, 0.8f);
    e.off = e.start = CMD_OFF;
    set_material(&e, 0x0408, black4, black4, white4, black4, 4.0f);
    set_light(&e, 0, 1, black4, black4, white4, dir_z, nospot, 0.0f, 180.0f,
              1.0f, 0.0f, 0.0f);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3 | QGPU_VF_NORMAL, 3,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 20, 20);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x686868),
          "(f) spéculaire, brillance 4 (104 attendu) : %06x (st %u)", p, st);

    /* Observateur LOCAL : sommet provoquant en (40,40,0), donc VPe =
       −(40,40,0) normalisé ; h normalisé = (−0.5, −0.5, 0.7071), n = (0,0,1),
       n·h = 0.7071, brillance 2 → 0.5 → 128. */
    v.off = v.start = VTX_OFF;
    rv3n(&v, 0, 0, 0, 0, 0, 1); rv3n(&v, 60, 0, 0, 0, 0, 1); rv3n(&v, 40, 40, 0, 0, 0, 1);
    e.off = e.start = CMD_OFF;
    set_material(&e, 0x0408, black4, black4, white4, black4, 2.0f);
    state(&e, QGPU_SK_LOCAL_VIEWER, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3 | QGPU_VF_NORMAL, 3,
             QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_LOCAL_VIEWER, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 30, 10);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x808080),
          "(f) observateur local, brillance 2 (128 attendu) : %06x", p);

    /* Color material : la couleur du sommet remplace la diffuse. */
    v.off = v.start = VTX_OFF;
    emitf(&v, 60); emitf(&v, 4); emitf(&v, 0); emitf(&v, 0); emitf(&v, 0); emitf(&v, 1);
    emitf(&v, 0.5f); emitf(&v, 0); emitf(&v, 0); emitf(&v, 1);
    emitf(&v, 4); emitf(&v, 60); emitf(&v, 0); emitf(&v, 0); emitf(&v, 0); emitf(&v, 1);
    emitf(&v, 0.5f); emitf(&v, 0); emitf(&v, 0); emitf(&v, 1);
    emitf(&v, 0); emitf(&v, 0); emitf(&v, 0); emitf(&v, 0); emitf(&v, 0); emitf(&v, 1);
    emitf(&v, 0.5f); emitf(&v, 0); emitf(&v, 0); emitf(&v, 1);
    e.off = e.start = CMD_OFF;
    set_material(&e, 0x0408, black4, white4, black4, black4, 0.0f);
    set_light(&e, 0, 1, black4, white4, black4, dir_z, nospot, 0.0f, 180.0f,
              1.0f, 0.0f, 0.0f);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3,
             VF_P3 | QGPU_VF_NORMAL | QGPU_VF_COLOR, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && near_rgb(px(shmem, 20, 20), 0xFFFFFF),
          "(f) sans COLOR_MATERIAL, la diffuse du matériau gagne : %06x",
          px(shmem, 20, 20));
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_COLOR_MATERIAL, 1);
    state(&e, QGPU_SK_COLOR_MAT_MODE, 0x1602);           /* AMBIENT_AND_DIFFUSE */
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3,
             VF_P3 | QGPU_VF_NORMAL | QGPU_VF_COLOR, 3, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_COLOR_MATERIAL, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && near_rgb(px(shmem, 20, 20), 0x800000),
          "(f) COLOR_MATERIAL : la couleur du sommet (128,0,0) : %06x",
          px(shmem, 20, 20));

    /* Deux faces : matériau avant rouge, arrière vert ; la normale du triangle
       arrière est retournée pour qu'il s'éclaire aussi. */
    v.off = v.start = VTX_OFF;
    rv3n(&v, 4, 4, 0, 0, 0, 1); rv3n(&v, 4, 60, 0, 0, 0, 1); rv3n(&v, 60, 4, 0, 0, 0, 1);
    rv3n(&v, 4, 4, 0, 0, 0, -1); rv3n(&v, 60, 4, 0, 0, 0, -1); rv3n(&v, 4, 60, 0, 0, 0, -1);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_TWO_SIDE, 1);
    set_material(&e, 0x0404, black4, red4, black4, black4, 0.0f);
    set_material(&e, 0x0405, black4, green4, black4, black4, 0.0f);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3 | QGPU_VF_NORMAL, 6,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && near_rgb(px(shmem, 8, 8), 0xFF0000),
          "(f) deux faces : la face avant est rouge : %06x", px(shmem, 8, 8));
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW));
    emit(&e, QGPU_PRIM_MODE_TRIANGLES); emit(&e, 3); emit(&e, VTX_OFF);
    emit(&e, 0); emit(&e, VF_P3 | QGPU_VF_NORMAL); emit(&e, 0);
    emit(&e, QGPU_IDX_NONE); emit(&e, 3); emit(&e, 6);
    state(&e, QGPU_SK_TWO_SIDE, 0);
    state(&e, QGPU_SK_LIGHTING, 0);
    state(&e, QGPU_SK_SHADE_MODEL, 0x1D01);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && near_rgb(px(shmem, 8, 8), 0x00FF00),
          "(f) deux faces : la face arrière est verte : %06x", px(shmem, 8, 8));

    /* (g) TEXGEN et matrice de texture, sur une texture 2×2 à couleurs franches. */
    t.off = t.start = TEX_OFF;
    emit(&t, 0xFFFF0000); emit(&t, 0xFF00FF00);       /* rouge, vert */
    emit(&t, 0xFF0000FF); emit(&t, 0xFFFFFFFF);       /* bleu, blanc */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 33);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 33); emit(&e, 0); emit(&e, 2); emit(&e, 2); emit(&e, 0x1908);
    emit(&e, TEX_OFF);
    tparam(&e, 33, QGPU_TP_MIN_FILTER, 0x2600);
    tparam(&e, 33, QGPU_TP_MAG_FILTER, 0x2600);
    tparam(&e, 33, QGPU_TP_WRAP_S, 0x812F);
    tparam(&e, 33, QGPU_TP_WRAP_T, 0x812F);
    state(&e, QGPU_SK_TEXTURE, 1);
    state(&e, QGPU_SK_TEX_BIND, 33);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);          /* REPLACE */
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "(g) texture 2×2 à zones franches (st %u)", st);

    v.off = v.start = VTX_OFF;
    rv2(&v, 0, 0); rv2(&v, 0, 64); rv2(&v, 64, 0); rv2(&v, 64, 64);
    e.off = e.start = CMD_OFF;
    {
        float ps[4] = { 1.0f / 64.0f, 0.0f, 0.0f, 0.0f };
        float pt[4] = { 0.0f, 1.0f / 64.0f, 0.0f, 0.0f };
        set_texgen(&e, 0, QGPU_TG_S, 1, QGPU_TG_OBJECT_LINEAR, ps, ps);
        set_texgen(&e, 0, QGPU_TG_T, 1, QGPU_TG_OBJECT_LINEAR, pt, pt);
    }
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, VF_P2, 4, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 10) == 0xFF0000 &&
          px(shmem, 50, 10) == 0x00FF00 && px(shmem, 10, 50) == 0x0000FF &&
          px(shmem, 50, 50) == 0xFFFFFF,
          "(g) OBJECT_LINEAR : %06x %06x %06x %06x (st %u)", px(shmem, 10, 10),
          px(shmem, 50, 10), px(shmem, 10, 50), px(shmem, 50, 50), st);

    /* Matrice de texture : translation de 0,5 en s → tout glisse d'une colonne. */
    mat_identity(m);
    m[12] = 0.5f;
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_TEXTURE0, m);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, VF_P2, 4, QGPU_IDX_NONE, 0);
    mat_identity(m);
    set_matrix(&e, QGPU_MTX_TEXTURE0, m);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 10) == 0x00FF00 &&
          px(shmem, 10, 50) == 0xFFFFFF,
          "(g) matrice de texture (+0,5 en s) : %06x %06x",
          px(shmem, 10, 10), px(shmem, 10, 50));

    /* EYE_LINEAR : modèle-vue qui translate de −16 en x, géométrie décalée de
       +16 pour rester à l'écran. En x = 24 à l'écran, l'œil vaut 24 → s =
       0,375, donc la colonne 0 : avec OBJECT_LINEAR on aurait eu la colonne 1. */
    v.off = v.start = VTX_OFF;
    rv2(&v, 16, 0); rv2(&v, 16, 64); rv2(&v, 80, 0); rv2(&v, 80, 64);
    mat_identity(mv);
    mv[12] = -16.0f;
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    {
        float ps[4] = { 1.0f / 64.0f, 0.0f, 0.0f, 0.0f };
        float pt[4] = { 0.0f, 1.0f / 64.0f, 0.0f, 0.0f };
        set_texgen(&e, 0, QGPU_TG_S, 1, QGPU_TG_EYE_LINEAR, ps, ps);
        set_texgen(&e, 0, QGPU_TG_T, 1, QGPU_TG_EYE_LINEAR, pt, pt);
    }
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, VF_P2, 4, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 24, 10) == 0xFF0000 &&
          px(shmem, 40, 10) == 0x00FF00,
          "(g) EYE_LINEAR : %06x (colonne 0) %06x (colonne 1) (st %u)",
          px(shmem, 24, 10), px(shmem, 40, 10), st);

    /* SPHERE_MAP : projection centrée sur l'œil (l'origine est au milieu de
       l'écran), quad de l'œil (−32,−32) à (32,32). Aux coins, u est à 45° :
       s et t valent 0,25 ou 0,75 — un quadrant par texel. */
    mat_ortho(m, -32.0f, 32.0f, 32.0f, -32.0f, 0.0f, -1.0f);
    mat_identity(mv);
    v.off = v.start = VTX_OFF;
    rv2(&v, -32, -32); rv2(&v, -32, 32); rv2(&v, 32, -32); rv2(&v, 32, 32);
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    {
        float z4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        set_texgen(&e, 0, QGPU_TG_S, 1, QGPU_TG_SPHERE_MAP, z4, z4);
        set_texgen(&e, 0, QGPU_TG_T, 1, QGPU_TG_SPHERE_MAP, z4, z4);
    }
    set_current(&e, QGPU_CUR_NORMAL, 0, 0, 1, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, VF_P2, 4, QGPU_IDX_NONE, 0);
    {
        float z4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        set_texgen(&e, 0, QGPU_TG_S, 0, QGPU_TG_EYE_LINEAR, z4, z4);
        set_texgen(&e, 0, QGPU_TG_T, 0, QGPU_TG_EYE_LINEAR, z4, z4);
    }
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 10) == 0xFF0000 &&
          px(shmem, 50, 10) == 0x00FF00 && px(shmem, 10, 50) == 0x0000FF &&
          px(shmem, 50, 50) == 0xFFFFFF,
          "(g) SPHERE_MAP : %06x %06x %06x %06x (st %u)", px(shmem, 10, 10),
          px(shmem, 50, 10), px(shmem, 10, 50), px(shmem, 50, 50), st);

    /* (k) MULTITEXTURE BRUTE sur deux unités, la seconde en GL_COMBINE :
       blanc REPLACE, puis MODULATE(texture, précédent) avec (0.5, 1, 0). */
    t.off = t.start = TEX_OFF;
    emit(&t, 0xFFFFFFFF); emit(&t, 0xFF80FF00);
    mat_ortho_px(m);
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    tex1x1(&e, 30, 0x1908, TEX_OFF);
    tex1x1(&e, 31, 0x1907, TEX_OFF + 4);
    state(&e, QGPU_SK_TEXTURE, 1); state(&e, QGPU_SK_TEX_BIND, 30);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);
    state(&e, QGPU_SK_TEXTURE1, 1); state(&e, QGPU_SK_TEX1_BIND, 31);
    state(&e, QGPU_SK_TEX1_ENV_MODE, 0x8570);          /* GL_COMBINE */
    state(&e, QGPU_SK_COMBINE0 + 1, QGPU_COMBINE(QGPU_CB_MODULATE, QGPU_CB_MODULATE, 0, 0));
    state(&e, QGPU_SK_COMBINE_SRC0 + 1,
          QGPU_COMBINE_SRC_RGB(0, QGPU_CS_TEXTURE, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_RGB(1, QGPU_CS_PREVIOUS, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_A(0, QGPU_CS_TEXTURE, QGPU_CA_ALPHA) |
          QGPU_COMBINE_SRC_A(1, QGPU_CS_PREVIOUS, QGPU_CA_ALPHA));
    v.off = v.start = VTX_OFF;
    for (i = 0; i < 3; i++) {
        static const float xy[3][2] = { { 0, 0 }, { 64, 0 }, { 0, 64 } };
        emitf(&v, xy[i][0]); emitf(&v, xy[i][1]);
        emitf(&v, 0.5f); emitf(&v, 0.5f); emitf(&v, 0.0f); emitf(&v, 1.0f);
        emitf(&v, 0.5f); emitf(&v, 0.5f); emitf(&v, 0.0f); emitf(&v, 1.0f);
    }
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3,
             VF_P2 | QGPU_VF_TEX(0) | QGPU_VF_TEX(1), 3, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_TEXTURE, 0); state(&e, QGPU_SK_TEXTURE1, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 8, 8);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x80FF00),
          "(k) deux unités brutes, GL_COMBINE : %06x (st %u)", p, st);

    /* (j) VALEURS COURANTES : un format sans couleur prend SET_CURRENT. */
    v.off = v.start = VTX_OFF;
    rv2(&v, 4, 4); rv2(&v, 60, 4); rv2(&v, 4, 60);
    e.off = e.start = CMD_OFF;
    set_current(&e, QGPU_CUR_COLOR, 0.0f, 1.0f, 1.0f, 1.0f);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00FFFF,
          "(j) couleur courante pour un format sans couleur : %06x", px(shmem, 8, 8));
    /* Coordonnée de texture courante : (0.75, 0.25) désigne le texel vert. */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_TEXTURE, 1); state(&e, QGPU_SK_TEX_BIND, 33);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);
    set_current(&e, QGPU_CUR_TEXCOORD0, 0.75f, 0.25f, 0.0f, 1.0f);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2, 3, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_TEXTURE, 0);
    set_current(&e, QGPU_CUR_TEXCOORD0, 0.0f, 0.0f, 0.0f, 1.0f);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00FF00,
          "(j) coordonnée de texture courante : %06x", px(shmem, 8, 8));

    /* (h) PLAN DE DÉCOUPE UTILISATEUR : garde x <= 32 (en coordonnées œil). */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 0, 0, 1, 1, 0, 1); rv2c(&v, 0, 64, 1, 1, 0, 1);
    rv2c(&v, 64, 0, 1, 1, 0, 1); rv2c(&v, 64, 64, 1, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    set_clip_plane(&e, 0, 1, -1.0f, 0.0f, 0.0f, 32.0f);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    set_clip_plane(&e, 0, 0, 0.0f, 0.0f, 0.0f, 0.0f);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 20, 20) == 0xFFFF00 &&
          px(shmem, 45, 20) == 0,
          "(h) plan de découpe x <= 32 : %06x (gardé) %06x (coupé) (st %u)",
          px(shmem, 20, 20), px(shmem, 45, 20), st);

    /* (i) BROUILLARD CALCULÉ PAR L'HÔTE. Projection ortho de z œil ∈ [0, −20],
       modèle-vue qui pose le quad à z œil = −10 : la distance vaut 10 partout,
       donc le facteur est constant et les deux backends peuvent s'accorder. */
    mat_ortho(m, 0.0f, (float)W, (float)H, 0.0f, 0.0f, 20.0f);
    mat_identity(mv);
    mv[14] = -10.0f;
    v.off = v.start = VTX_OFF;
    rv2c(&v, 0, 0, 1, 0, 0, 1); rv2c(&v, 0, 64, 1, 0, 0, 1);
    rv2c(&v, 64, 0, 1, 0, 0, 1); rv2c(&v, 64, 64, 1, 0, 0, 1);
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    state(&e, QGPU_SK_FOG, 1);
    state(&e, QGPU_SK_FOG_COLOR, 0xFF0000FF);
    state(&e, QGPU_SK_FOG_MODE, QGPU_FOG_LINEAR);
    state(&e, QGPU_SK_FOG_START, qgpu_f2u(0.0f));
    state(&e, QGPU_SK_FOG_END, qgpu_f2u(20.0f));
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 20, 20);
    /* f = (20 − 10)/20 = 0,5 → moitié rouge, moitié bleu */
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x800080),
          "(i) brouillard LINEAR (128,0,128 attendu) : %06x (st %u)", p, st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_FOG_MODE, QGPU_FOG_EXP);
    state(&e, QGPU_SK_FOG_DENSITY, qgpu_f2u(0.05f));
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_FOG, 0);
    state(&e, QGPU_SK_FOG_MODE, QGPU_FOG_VERTEX);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 20, 20);
    /* f = e^(−0,05 × 10) = 0,6065 → (155, 0, 100) */
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x9B0064),
          "(i) brouillard EXP (155,0,100 attendu) : %06x", p);

    /* VIEWPORT. Il est en repère OpenGL : origine EN BAS à gauche. Un viewport
       (0, 0, 32, 32) occupe donc le quart BAS-gauche de la surface — c'est la
       preuve que l'hôte rapporte bien le viewport GL au bas de l'image. */
    mat_ortho_px(m);
    mat_identity(mv);
    v.off = v.start = VTX_OFF;
    rv2c(&v, 0, 0, 1, 0, 1, 1); rv2c(&v, 0, 64, 1, 0, 1, 1);
    rv2c(&v, 64, 0, 1, 0, 1, 1); rv2c(&v, 64, 64, 1, 0, 1, 1);
    e.off = e.start = CMD_OFF;
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_VIEWPORT, QGPU_LEN_VIEWPORT));
    emit(&e, 0); emit(&e, 0); emit(&e, 32); emit(&e, 32);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_VIEWPORT, QGPU_LEN_VIEWPORT));
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 50) == 0xFF00FF &&
          px(shmem, 10, 10) == 0 && px(shmem, 50, 50) == 0 &&
          px(shmem, 50, 10) == 0,
          "viewport (0,0,32,32) = quart BAS-gauche : %06x | %06x %06x %06x (st %u)",
          px(shmem, 10, 50), px(shmem, 10, 10), px(shmem, 50, 50),
          px(shmem, 50, 10), st);

    /* DEPTH_RANGE : z objet 0 donne zd = −1, donc la borne « proche ». */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_RANGE, QGPU_LEN_DEPTH_RANGE));
    emitf(&e, 0.5f); emitf(&e, 1.0f);
    state(&e, QGPU_SK_DEPTH_WRITE, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF000000, 1.0f);
    /* le test doit être actif pour que la profondeur s'écrive, comme en GL */
    state(&e, QGPU_SK_DEPTH_TEST, 1);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLE_STRIP, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_RANGE, QGPU_LEN_DEPTH_RANGE));
    emitf(&e, 0.0f); emitf(&e, 1.0f);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 2); emit(&e, RB_OFF); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0);
    emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        float d = qgpu_u2f(qgpu_ld32(shmem + RB_OFF + 20 * STRIDE + 20 * 4));
        CHECK(st == QGPU_ST_OK && d > 0.49f && d < 0.51f,
              "DEPTH_RANGE (0,5 ; 1) : profondeur fenêtre %g (0,5 attendu)", d);
    }

    /* COULEUR SECONDAIRE : ajoutée à la primaire. 0,25 + 0,5 = 0,75 → 191. */
    v.off = v.start = VTX_OFF;
    for (i = 0; i < 3; i++) {
        static const float xy[3][2] = { { 4, 4 }, { 60, 4 }, { 4, 60 } };
        emitf(&v, xy[i][0]); emitf(&v, xy[i][1]);
        emitf(&v, 0.25f); emitf(&v, 0.0f); emitf(&v, 0.0f); emitf(&v, 1.0f);
        emitf(&v, 0.5f); emitf(&v, 0.0f); emitf(&v, 0.0f);
    }
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C | QGPU_VF_SEC_COLOR, 3,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 8, 8);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0xBF0000),
          "couleur secondaire ajoutée (191 attendu) : %06x (st %u)", p, st);

    /* (l) STENCIL ET PROFONDEUR avec DRAW_RAW, sur la surface 3. */
    mat_ortho_px(m);
    mat_identity(mv);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 3);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    v.off = v.start = VTX_OFF;
    rv3c(&v, 0, 0, 0, 1, 1, 1, 1); rv3c(&v, 32, 0, 0, 1, 1, 1, 1);
    rv3c(&v, 0, 32, 0, 1, 1, 1, 1);
    rv3c(&v, 0, 0, 0, 0, 1, 1, 1); rv3c(&v, 64, 0, 0, 0, 1, 1, 1);
    rv3c(&v, 0, 64, 0, 0, 1, 1, 1);
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    state(&e, QGPU_SK_DEPTH_WRITE, 1);
    state(&e, QGPU_SK_STENCIL_CLEAR, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH | QGPU_CLEAR_STENCIL,
              0xFF000000, 1.0f);
    state(&e, QGPU_SK_STENCIL_TEST, 1);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0207);             /* ALWAYS */
    state(&e, QGPU_SK_STENCIL_REF, 1);
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_REPLACE);
    state(&e, QGPU_SK_COLOR_MASK, 0x0);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3C, 6, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_COLOR_MASK, 0xF);
    state(&e, QGPU_SK_STENCIL_FUNC, 0x0202);             /* EQUAL */
    sop(&e, QGPU_SOP_KEEP, QGPU_SOP_KEEP, QGPU_SOP_KEEP);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW));
    emit(&e, QGPU_PRIM_MODE_TRIANGLES); emit(&e, 3); emit(&e, VTX_OFF);
    emit(&e, 0); emit(&e, VF_P3C); emit(&e, 0); emit(&e, QGPU_IDX_NONE);
    emit(&e, 3); emit(&e, 6);
    state(&e, QGPU_SK_STENCIL_TEST, 0);
    readback_cmd(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00FFFF &&
          px(shmem, 16, 32) == 0 && px(shmem, 50, 50) == 0,
          "(l) stencil avec DRAW_RAW : %06x %06x %06x (st %u)",
          px(shmem, 8, 8), px(shmem, 16, 32), px(shmem, 50, 50), st);
    v.off = v.start = VTX_OFF;
    rv3c(&v, 0, 0, 0.2f, 1, 0, 0, 1); rv3c(&v, 64, 0, 0.2f, 1, 0, 0, 1);
    rv3c(&v, 0, 64, 0.2f, 1, 0, 0, 1);
    rv3c(&v, 0, 0, 0.5f, 0, 1, 0, 1); rv3c(&v, 64, 0, 0.5f, 0, 1, 0, 1);
    rv3c(&v, 0, 64, 0.5f, 0, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_DEPTH_TEST, 1);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, VF_P3C, 6, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    readback_cmd(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 16, 16) == 0xFF0000,
          "(l) profondeur avec DRAW_RAW : le plus proche gagne : %06x",
          px(shmem, 16, 16));

    /* (m) VALIDATIONS. Toutes dans le cœur, aucune dans un backend. */
    e.off = e.start = CMD_OFF;
    qgpu_st32(shmem + IDX_OFF, 0x00000005);              /* indices u16 0 puis 5 */
    qgpu_st32(shmem + IDX_OFF + 4, 0x00000000);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_U16, IDX_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(m) indice hors bornes : st %u", st);
    e.off = e.start = CMD_OFF;
    draw_raw(&e, 10, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(m) mode inconnu : st %u", st);
    e.off = e.start = CMD_OFF;
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, QGPU_VF_ALL + 1, 3, QGPU_IDX_NONE, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(m) bit de format inconnu : st %u", st);
    e.off = e.start = CMD_OFF;
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, 3, 3, QGPU_IDX_NONE, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(m) position à 5 composantes : st %u", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW));
    emit(&e, QGPU_PRIM_MODE_TRIANGLES); emit(&e, 3); emit(&e, VTX_OFF);
    emit(&e, 3); emit(&e, VF_P2C); emit(&e, 0); emit(&e, QGPU_IDX_NONE);
    emit(&e, 0); emit(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(m) pas plus petit que le format : st %u", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW));
    emit(&e, QGPU_PRIM_MODE_TRIANGLES); emit(&e, 3); emit(&e, SHMEM_SIZE - 8);
    emit(&e, 0); emit(&e, VF_P2C); emit(&e, 0); emit(&e, QGPU_IDX_NONE);
    emit(&e, 0); emit(&e, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB, "(m) sommets hors de la fenêtre : st %u", st);
    e.off = e.start = CMD_OFF;
    mat_identity(m);
    m[5] = 0.0f / 0.0f;
    set_matrix(&e, QGPU_MTX_MODELVIEW, m);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(m) matrice avec un NaN : st %u", st);
    e.off = e.start = CMD_OFF;
    set_light(&e, QGPU_MAX_LIGHTS, 1, black4, white4, black4, dir_z, nospot,
              0.0f, 180.0f, 1.0f, 0.0f, 0.0f);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(m) lumière 8 : st %u", st);
    e.off = e.start = CMD_OFF;
    set_clip_plane(&e, QGPU_MAX_CLIP_PLANES, 1, 1.0f, 0.0f, 0.0f, 0.0f);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(m) plan de découpe 6 : st %u", st);
    e.off = e.start = CMD_OFF;
    set_texgen(&e, QGPU_MAX_UNITS, QGPU_TG_S, 1, QGPU_TG_EYE_LINEAR, zero4, zero4);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(m) unité de texgen 4 : st %u", st);
    e.off = e.start = CMD_OFF;
    set_light(&e, 0, 1, black4, white4, black4, dir_z, nospot, 0.0f, 120.0f,
              1.0f, 0.0f, 0.0f);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(m) angle de coupure 120° : st %u", st);

    /* (m bis) H4 — UN SOMMET MALSAIN NE COÛTE PLUS L'IMAGE. Le cœur refusait
       le dessin (BAD_ARG) et la boucle d'exécution abandonnait le reste de la
       soumission : l'effacement, la présentation et l'état qui suivaient
       étaient perdus. Trois cas, tous mesurés par le bug hunt. */
    mat_ortho_px(m);
    mat_identity(mv);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 2);
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    state(&e, QGPU_SK_STENCIL_TEST, 0);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "(m bis) surface 2 et projection en pixels (st %u)", st);

    /* 1. Quatre sommets déclarés, trois cités : le quatrième est un NaN de
       bout en bout (queue jamais écrite d'un tampon surdimensionné). Il n'est
       plus SCANNÉ du tout, et le triangle sort entier. */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4, 4, 1, 0, 0, 1); rv2c(&v, 60, 4, 1, 0, 0, 1); rv2c(&v, 4, 20, 1, 0, 0, 1);
    for (i = 0; i < 6; i++) {
        emit(&v, 0x7FC00000u);
    }
    for (i = 0; i < 3; i++) {
        qgpu_st16(shmem + IDX_OFF + i * 2, (uint16_t)i);
    }
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 4, QGPU_IDX_U16, IDX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000 && px(shmem, 8, 30) == 0x0000FF,
          "(m bis) sommet NaN jamais cité par les indices : %06x %06x (st %u)",
          px(shmem, 30, 8), px(shmem, 8, 30), st);

    /* 1 bis. Indices ÉPARS sur un gros tampon : trois sommets cités aux rangs
       0, 150 et 299, tout le reste rempli de NaN. Ni la conversion ni la garde
       ne doivent regarder les 297 autres. */
    for (i = 0; i < 300 * 6; i++) {
        qgpu_st32(shmem + VTX_OFF + i * 4, 0x7FC00000u);
    }
    v.off = v.start = VTX_OFF; rv2c(&v, 4, 4, 1, 0, 0, 1);
    v.off = v.start = VTX_OFF + 150 * 6 * 4; rv2c(&v, 60, 4, 1, 0, 0, 1);
    v.off = v.start = VTX_OFF + 299 * 6 * 4; rv2c(&v, 4, 20, 1, 0, 0, 1);
    qgpu_st16(shmem + IDX_OFF, 0);
    qgpu_st16(shmem + IDX_OFF + 2, 150);
    qgpu_st16(shmem + IDX_OFF + 4, 299);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 300, QGPU_IDX_U16, IDX_OFF);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000 && px(shmem, 8, 30) == 0x0000FF,
          "(m bis) indices épars dans un tampon de 300 sommets NaN : %06x %06x (st %u)",
          px(shmem, 30, 8), px(shmem, 8, 30), st);

    /* 1 ter. `premier` non nul (glDrawArrays) : deux sommets NaN avant le
       triangle, jamais lus. */
    for (i = 0; i < 5 * 6; i++) {
        qgpu_st32(shmem + VTX_OFF + i * 4, 0x7FC00000u);
    }
    v.off = v.start = VTX_OFF + 2 * 6 * 4;
    rv2c(&v, 4, 4, 1, 0, 0, 1); rv2c(&v, 60, 4, 1, 0, 0, 1); rv2c(&v, 4, 20, 1, 0, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF0000FF, 1.0f);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW));
    emit(&e, QGPU_PRIM_MODE_TRIANGLES); emit(&e, 3); emit(&e, VTX_OFF);
    emit(&e, 0); emit(&e, VF_P2C); emit(&e, 0); emit(&e, QGPU_IDX_NONE);
    emit(&e, 2); emit(&e, 5);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000 && px(shmem, 8, 30) == 0x0000FF,
          "(m bis) `premier` = 2, les sommets 0 et 1 sont NaN et ignorés : %06x %06x (st %u)",
          px(shmem, 30, 8), px(shmem, 8, 30), st);

    /* 2. Le NaN est cette fois dans un sommet CITÉ : il est assaini, et
       surtout le CLEAR puis le READBACK qui SUIVENT le dessin s'exécutent. */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4, 4, 1, 0, 0, 1); rv2c(&v, 60, 4, 1, 0, 0, 1); rv2c(&v, 4, 20, 1, 0, 0, 1);
    qgpu_st32(shmem + VTX_OFF + 4, 0x7FC00000u);         /* y du premier sommet */
    qgpu_st32(shmem + VTX_OFF + 24, 0x7F800000u);        /* x du deuxième : +inf */
    e.off = e.start = CMD_OFF;
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF204060, 1.0f);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 30) == 0x204060 && px(shmem, 2, 2) == 0x204060,
          "(m bis) NaN/infini dans un sommet cité : CLEAR et READBACK suivants exécutés :"
          " %06x %06x (st %u)", px(shmem, 30, 30), px(shmem, 2, 2), st);

    /* 3. Position à quatre composantes avec w = 0 : la division perspective en
       ferait un triangle infini (le « ciel » de Colin McRae). Le dessin est
       jeté, la soumission continue — le READBACK le prouve en remplaçant le
       fond 204060 précédent par du noir. */
    v.off = v.start = VTX_OFF;
    rv4c(&v, 4, 4, 0, 1, 1, 1, 0, 1); rv4c(&v, 60, 4, 0, 1, 1, 1, 0, 1);
    rv4c(&v, 4, 20, 0, 0.0f, 1, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P4C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0x000000 && px(shmem, 2, 2) == 0x000000,
          "(m bis) position à w ≈ 0 : primitive jetée, flux poursuivi : %06x %06x (st %u)",
          px(shmem, 30, 8), px(shmem, 2, 2), st);

    /* 4. Le même dessin avec w = 1 sort bien : la garde ne mange pas les
       formats POS4 légitimes. */
    v.off = v.start = VTX_OFF;
    rv4c(&v, 4, 4, 0, 1, 1, 1, 0, 1); rv4c(&v, 60, 4, 0, 1, 1, 1, 0, 1);
    rv4c(&v, 4, 20, 0, 1, 1, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P4C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFFFF00,
          "(m bis) POS4 avec w = 1 : dessiné : %06x (st %u)", px(shmem, 30, 8), st);

    /* état rendu au repos et contexte 0 repris pour la suite */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_DESTROY, QGPU_LEN_CTX)); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v7 : retour au contexte 0 (st %u)", st);
}

/* ═════════════════════ v8 : la fin du pipeline fixe ═════════════════════════
 *
 * Même discipline que pour les versions précédentes : aucun point testé n'est
 * sur une arête de primitive, et les valeurs qui passent par un arrondi sont
 * comparées à ±2/255. Les tests de mode de polygone tracent leurs arêtes avec
 * une largeur de ligne de 3 et sondent le MILIEU d'une arête horizontale ou
 * verticale posée sur des centres de pixels : la ligne couvre alors trois
 * rangées franches, et le point sondé est au centre de celle du milieu.
 */
#define QRES_OFF 0x18000u

static void poly_stipple(Emit *e, const uint32_t *rows)
{
    int i;
    emit(e, QGPU_CMD_HDR(QGPU_OP_SET_POLYGON_STIPPLE, QGPU_LEN_SET_POLYGON_STIPPLE));
    for (i = 0; i < 32; i++) {
        emit(e, rows[i]);
    }
}

static void query_op(Emit *e, uint32_t op, uint32_t id)
{
    emit(e, QGPU_CMD_HDR(op, QGPU_LEN_QUERY));
    emit(e, id);
}

static void query_result(Emit *e, uint32_t id, uint32_t off)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_QUERY_RESULT, QGPU_LEN_QUERY_RESULT));
    emit(e, id); emit(e, off);
}

static uint32_t qword(const uint8_t *shmem, uint32_t off, int k)
{
    return qgpu_ld32(shmem + off + 4 * k);
}

/* Triangle rectangle posé sur des centres de pixels : arête du haut en
   y = 10,5 (de x = 10,5 à 50,5), arête de gauche en x = 10,5. Dans l'ordre de
   sommets donné, son aire à l'écran est HORAIRE : c'est une face ARRIÈRE. */
static void raw_tri_bl(Emit *v, float r, float g, float b)
{
    rv2c(v, 10.5f, 10.5f, r, g, b, 1);
    rv2c(v, 50.5f, 10.5f, r, g, b, 1);
    rv2c(v, 10.5f, 50.5f, r, g, b, 1);
}

static void run_v8(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v;
    float m[16], mv[16];
    uint32_t st, p, i;
    uint32_t rows[32];

    e.base = shmem; v.base = shmem;
    mat_ortho_px(m);
    mat_identity(mv);

    /* Contexte neuf : tout l'état v8 est aux valeurs initiales d'OpenGL. */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 2);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 2);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 2);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v8 : contexte neuf sur la surface 2 (st %u)", st);

    /* ── (a) MÉLANGE À COULEUR CONSTANTE ────────────────────────────────────
       Source blanche, destination noire, facteur de destination ZERO : le
       pixel obtenu EST le facteur source, donc la constante elle-même. La
       constante vaut 0x404080C0 — alpha 0x40, pour que CONSTANT_ALPHA (0x40)
       et ONE_MINUS_CONSTANT_ALPHA (0xBF) ne se confondent pas. */
    v.off = v.start = VTX_OFF;
    tri_tl(&v, 64, 0, 1, 1, 1);
    for (i = 0; i < 4; i++) {
        static const uint32_t fac[4] = {
            QGPU_BF_CONSTANT_COLOR, QGPU_BF_ONE_MINUS_CONSTANT_COLOR,
            QGPU_BF_CONSTANT_ALPHA, QGPU_BF_ONE_MINUS_CONSTANT_ALPHA
        };
        static const uint32_t want[4] = { 0x4080C0, 0xBF7F3F, 0x404040, 0xBFBFBF };
        static const char *nom[4] = { "CONSTANT_COLOR", "ONE_MINUS_CONSTANT_COLOR",
                                      "CONSTANT_ALPHA", "ONE_MINUS_CONSTANT_ALPHA" };
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        state(&e, QGPU_SK_BLEND, 1);
        state(&e, QGPU_SK_BLEND_COLOR, 0x404080C0);
        state(&e, QGPU_SK_BLEND_SRC_RGB, fac[i]);
        state(&e, QGPU_SK_BLEND_SRC_A, fac[i]);
        state(&e, QGPU_SK_BLEND_DST_RGB, 0);          /* GL_ZERO */
        state(&e, QGPU_SK_BLEND_DST_A, 0);
        draw_cmd(&e, 3);
        readback_cmd(&e, 2);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        p = px(shmem, 8, 8);
        CHECK(st == QGPU_ST_OK && near_rgb(p, want[i]),
              "(a) facteur %s : %06x (attendu %06x, st %u)", nom[i], p, want[i], st);
    }

    /* ── (b) ÉQUATIONS MINIMUM ET MAXIMUM ───────────────────────────────────
       Les deux facteurs sont mis à ZERO : avec FUNC_ADD le pixel serait noir.
       S'il ne l'est pas, c'est bien que MIN et MAX LES IGNORENT. */
    v.off = v.start = VTX_OFF;
    tri_tl(&v, 64, 0, 48 / 255.0f, 224 / 255.0f, 80 / 255.0f);
    for (i = 0; i < 2; i++) {
        uint32_t eq = i ? QGPU_BEQ_MAX : QGPU_BEQ_MIN;
        uint32_t want = i ? 0xB0E050u : 0x301050u;
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFFB01050, 1.0f);
        state(&e, QGPU_SK_BLEND, 1);
        state(&e, QGPU_SK_BLEND_SRC_RGB, 0); state(&e, QGPU_SK_BLEND_DST_RGB, 0);
        state(&e, QGPU_SK_BLEND_SRC_A, 0);   state(&e, QGPU_SK_BLEND_DST_A, 0);
        state(&e, QGPU_SK_BLEND_EQ_RGB, eq);
        state(&e, QGPU_SK_BLEND_EQ_A, eq);
        draw_cmd(&e, 3);
        readback_cmd(&e, 2);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        p = px(shmem, 8, 8);
        CHECK(st == QGPU_ST_OK && near_rgb(p, want),
              "(b) équation %s, facteurs ignorés : %06x (attendu %06x, st %u)",
              i ? "GL_MAX" : "GL_MIN", p, want, st);
    }
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_BLEND, 0);
    state(&e, QGPU_SK_BLEND_EQ_RGB, QGPU_BEQ_ADD);
    state(&e, QGPU_SK_BLEND_EQ_A, QGPU_BEQ_ADD);
    state(&e, QGPU_SK_BLEND_SRC_RGB, 1); state(&e, QGPU_SK_BLEND_SRC_A, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);

    /* ── (c) OPÉRATIONS LOGIQUES ────────────────────────────────────────────
       Source jaune 0xFFFF00 sur destination verte 0x00FF00 : chacune des six
       opérations sondées donne une couleur distincte. */
    v.off = v.start = VTX_OFF;
    tri_tl(&v, 64, 0, 1, 1, 0);
    {
        static const struct { uint32_t op, want; const char *nom; } lops[6] = {
            { QGPU_LO_XOR,           0xFF0000, "XOR" },
            { QGPU_LO_INVERT,        0xFF00FF, "INVERT" },
            { QGPU_LO_COPY_INVERTED, 0x0000FF, "COPY_INVERTED" },
            { QGPU_LO_AND,           0x00FF00, "AND" },
            { QGPU_LO_OR_REVERSE,    0xFFFFFF, "OR_REVERSE" },
            { QGPU_LO_CLEAR,         0x000000, "CLEAR" }
        };
        for (i = 0; i < 6; i++) {
            e.off = e.start = CMD_OFF;
            clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
            state(&e, QGPU_SK_LOGIC_OP, 1);
            state(&e, QGPU_SK_LOGIC_OP_MODE, lops[i].op);
            draw_cmd(&e, 3);
            readback_cmd(&e, 2);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            p = px(shmem, 8, 8);
            CHECK(st == QGPU_ST_OK && p == lops[i].want,
                  "(c) opération logique %s : %06x (attendu %06x, st %u)",
                  lops[i].nom, p, lops[i].want, st);
        }
    }
    /* Le mélange est IGNORÉ quand l'opération logique est active : avec
       ZERO/ZERO il donnerait du noir, et GL_COPY doit rendre la source. */
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
    state(&e, QGPU_SK_BLEND, 1);
    state(&e, QGPU_SK_BLEND_SRC_RGB, 0); state(&e, QGPU_SK_BLEND_DST_RGB, 0);
    state(&e, QGPU_SK_BLEND_SRC_A, 0);   state(&e, QGPU_SK_BLEND_DST_A, 0);
    state(&e, QGPU_SK_LOGIC_OP_MODE, QGPU_LO_COPY);
    draw_cmd(&e, 3);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 8, 8);
    CHECK(st == QGPU_ST_OK && p == 0xFFFF00,
          "(c) le mélange est ignoré sous opération logique : %06x (st %u)", p, st);
    /* … et le masque de couleur, lui, est respecté : INVERT à travers le seul
       canal rouge donne ~0x00 en rouge, et le vert et le bleu du fond. */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_BLEND, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
    state(&e, QGPU_SK_LOGIC_OP_MODE, QGPU_LO_INVERT);
    state(&e, QGPU_SK_COLOR_MASK, 0x1);
    draw_cmd(&e, 3);
    state(&e, QGPU_SK_COLOR_MASK, 0xF);
    state(&e, QGPU_SK_LOGIC_OP, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 8, 8);
    CHECK(st == QGPU_ST_OK && p == 0xFFFF00,
          "(c) opération logique sous masque de couleur : %06x (st %u)", p, st);

    /* ── (d) MODES DE POLYGONE ──────────────────────────────────────────────
       Triangle rectangle de DRAW_RAW, arêtes sur des centres de pixels. */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_LINE_WIDTH, qgpu_f2u(3.0f));
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);

    v.off = v.start = VTX_OFF;
    raw_tri_bl(&v, 0, 1, 0);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_LINE);
    state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_LINE);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 10) == 0x00FF00 &&
          px(shmem, 10, 30) == 0x00FF00 && px(shmem, 25, 25) == 0 &&
          px(shmem, 30, 15) == 0,
          "(d) mode GL_LINE : arêtes %06x %06x, intérieur %06x %06x (st %u)",
          px(shmem, 30, 10), px(shmem, 10, 30), px(shmem, 25, 25),
          px(shmem, 30, 15), st);

    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_POINT_SIZE, qgpu_f2u(3.0f));
    state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_POINT);
    state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_POINT);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_POINT_SIZE, qgpu_f2u(1.0f));
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 10) == 0x00FF00 &&
          px(shmem, 30, 10) == 0 && px(shmem, 25, 25) == 0,
          "(d) mode GL_POINT : sommet %06x, arête %06x, intérieur %06x (st %u)",
          px(shmem, 10, 10), px(shmem, 30, 10), px(shmem, 25, 25), st);

    /* Faces avant et arrière avec des modes DIFFÉRENTS. Le triangle ci-dessus
       est une face ARRIÈRE (son aire à l'écran est horaire) : avec
       avant = FILL et arrière = LINE il doit rester creux, et l'inverse le
       remplit. C'est aussi ce qui vérifie que les deux backends s'accordent
       sur le sens des faces. */
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_FILL);
    state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_LINE);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 25, 25) == 0 && px(shmem, 30, 10) == 0x00FF00,
          "(d) face arrière en GL_LINE : intérieur %06x, arête %06x (st %u)",
          px(shmem, 25, 25), px(shmem, 30, 10), st);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_LINE);
    state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_FILL);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 25, 25) == 0x00FF00,
          "(d) la même face en GL_FILL quand les modes sont échangés : %06x (st %u)",
          px(shmem, 25, 25), st);

    /* CONTOUR SEUL d'un GL_QUADS : la diagonale de la décomposition en deux
       triangles ne doit PAS être tracée. Elle passerait exactement par le
       centre du pixel (30,30). */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 10.5f, 10.5f, 1, 0, 1, 1); rv2c(&v, 50.5f, 10.5f, 1, 0, 1, 1);
    rv2c(&v, 50.5f, 50.5f, 1, 0, 1, 1); rv2c(&v, 10.5f, 50.5f, 1, 0, 1, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_LINE);
    state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_LINE);
    draw_raw(&e, QGPU_PRIM_MODE_QUADS, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 10) == 0xFF00FF &&
          px(shmem, 10, 30) == 0xFF00FF && px(shmem, 30, 50) == 0xFF00FF &&
          px(shmem, 30, 30) == 0 && px(shmem, 25, 35) == 0,
          "(d) GL_QUADS en GL_LINE : contour %06x %06x %06x, diagonale %06x, "
          "intérieur %06x (st %u)", px(shmem, 30, 10), px(shmem, 10, 30),
          px(shmem, 30, 50), px(shmem, 30, 30), px(shmem, 25, 35), st);

    /* MODE DE POLYGONE SUR LES ANCIENS OPCODES. Mêmes sommets, en pixels de
       surface, par DRAW_TRIANGLES : le mode s'applique aussi, et le sens des
       faces y est le même (ce triangle reste une face arrière). */
    v.off = v.start = VTX_OFF;
    vertexz(&v, 10.5f, 10.5f, 0, 0, 1, 1, 1);
    vertexz(&v, 50.5f, 10.5f, 0, 0, 1, 1, 1);
    vertexz(&v, 10.5f, 50.5f, 0, 0, 1, 1, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_FILL);
    state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_LINE);
    draw_cmd(&e, 3);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 10) == 0x00FFFF && px(shmem, 25, 25) == 0,
          "(d) DRAW_TRIANGLES en GL_LINE (face arrière) : arête %06x, "
          "intérieur %06x (st %u)", px(shmem, 30, 10), px(shmem, 25, 25), st);

    /* DÉCALAGE DE POLYGONE POUR LES LIGNES. Le triangle plein rouge est posé à
       z = 0,5 ; le même triangle en fil vert, à la même profondeur, échoue au
       test LESS — sauf s'il est décalé vers l'avant. Sonde : (30,11), à
       l'intérieur du triangle plein ET sous l'arête large de 3. */
    v.off = v.start = VTX_OFF;
    rv3c(&v, 10.5f, 10.5f, 0.5f, 1, 0, 0, 1);
    rv3c(&v, 50.5f, 10.5f, 0.5f, 1, 0, 0, 1);
    rv3c(&v, 10.5f, 50.5f, 0.5f, 1, 0, 0, 1);
    rv3c(&v, 10.5f, 10.5f, 0.5f, 0, 1, 0, 1);
    rv3c(&v, 50.5f, 10.5f, 0.5f, 0, 1, 0, 1);
    rv3c(&v, 10.5f, 50.5f, 0.5f, 0, 1, 0, 1);
    for (i = 0; i < 2; i++) {
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_DEPTH_WRITE, 1);
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF000000, 1.0f);
        state(&e, QGPU_SK_DEPTH_TEST, 1);
        state(&e, QGPU_SK_DEPTH_FUNC, 0x0201);            /* LESS */
        state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_FILL);
        state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_FILL);
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P3C, 6, QGPU_IDX_NONE, 0);
        state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_LINE);
        state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_LINE);
        state(&e, QGPU_SK_POLY_FACTOR, qgpu_f2u(0.0f));
        state(&e, QGPU_SK_POLY_UNITS, qgpu_f2u(-64.0f));
        state(&e, QGPU_SK_POLY_OFFSET_LINE, i);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW));
        emit(&e, QGPU_PRIM_MODE_TRIANGLES); emit(&e, 3); emit(&e, VTX_OFF);
        emit(&e, 0); emit(&e, VF_P3C); emit(&e, 0); emit(&e, QGPU_IDX_NONE);
        emit(&e, 3); emit(&e, 6);
        state(&e, QGPU_SK_POLY_OFFSET_LINE, 0);
        state(&e, QGPU_SK_DEPTH_TEST, 0);
        readback_cmd(&e, 2);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        p = px(shmem, 30, 11);
        CHECK(st == QGPU_ST_OK && p == (i ? 0x00FF00u : 0xFF0000u),
              "(d) décalage de ligne %s : %06x (attendu %06x, st %u)",
              i ? "actif" : "inactif", p, i ? 0x00FF00u : 0xFF0000u, st);
    }
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_FILL);
    state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_FILL);
    state(&e, QGPU_SK_POLY_UNITS, qgpu_f2u(0.0f));
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);

    /* ── (e) POINTILLÉ DE LIGNE ─────────────────────────────────────────────
       Motif 0x00FF, facteur 2 : le compteur s'incrémente d'un pixel d'axe
       majeur, et le bit employé est (compteur / 2) & 15 — donc 16 pixels
       allumés, 16 éteints, et ainsi de suite depuis l'extrémité de départ. */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4.5f, 20.5f, 1, 1, 0, 1); rv2c(&v, 44.5f, 20.5f, 1, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_LINE_STIPPLE, 1);
    state(&e, QGPU_SK_LINE_STIPPLE_FACTOR, 2);
    state(&e, QGPU_SK_LINE_STIPPLE_PATTERN, 0x00FF);
    draw_raw(&e, QGPU_PRIM_MODE_LINES, 2, VF_P2C, 2, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 20) == 0xFFFF00 &&
          px(shmem, 20, 20) == 0 && px(shmem, 24, 20) == 0 &&
          px(shmem, 38, 20) == 0xFFFF00,
          "(e) pointillé de ligne 0x00FF ×2 : x10 %06x x20 %06x x24 %06x "
          "x38 %06x (st %u)", px(shmem, 10, 20), px(shmem, 20, 20),
          px(shmem, 24, 20), px(shmem, 38, 20), st);

    /* Continuité sur une bande : deux segments bout à bout. Si le compteur
       repartait de zéro au second, x = 24 serait allumé. */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4.5f, 30.5f, 1, 1, 0, 1); rv2c(&v, 20.5f, 30.5f, 1, 1, 0, 1);
    rv2c(&v, 44.5f, 30.5f, 1, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_LINE_STRIP, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_LINE_STIPPLE, 0);
    state(&e, QGPU_SK_LINE_WIDTH, qgpu_f2u(1.0f));
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 30) == 0xFFFF00 &&
          px(shmem, 24, 30) == 0 && px(shmem, 38, 30) == 0xFFFF00,
          "(e) le compteur court le long d'une bande : x10 %06x x24 %06x "
          "x38 %06x (st %u)", px(shmem, 10, 30), px(shmem, 24, 30),
          px(shmem, 38, 30), st);

    /* ── (f) POINTILLÉ DE POLYGONE ──────────────────────────────────────────
       Damier : lignes paires du MOTIF 0xAAAAAAAA (bit de poids fort = x 0,
       donc les x pairs), lignes impaires 0x55555555. La surface fait 64
       lignes, un multiple de 32, donc la ligne de surface ys emploie le mot
       (64 − ys) mod 32, de même parité que ys : le pixel est allumé quand
       x + ys est pair. */
    for (i = 0; i < 32; i++) {
        rows[i] = (i & 1) ? 0x55555555u : 0xAAAAAAAAu;
    }
    v.off = v.start = VTX_OFF;
    rv2c(&v, 8, 8, 0, 1, 0, 1); rv2c(&v, 49, 8, 0, 1, 0, 1);
    rv2c(&v, 49, 48, 0, 1, 0, 1); rv2c(&v, 8, 48, 0, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    poly_stipple(&e, rows);
    state(&e, QGPU_SK_POLYGON_STIPPLE, 1);
    draw_raw(&e, QGPU_PRIM_MODE_QUADS, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 10) == 0x00FF00 &&
          px(shmem, 11, 10) == 0 && px(shmem, 10, 11) == 0 &&
          px(shmem, 11, 11) == 0x00FF00,
          "(f) damier de pointillé : (10,10) %06x (11,10) %06x (10,11) %06x "
          "(11,11) %06x (st %u)", px(shmem, 10, 10), px(shmem, 11, 10),
          px(shmem, 10, 11), px(shmem, 11, 11), st);

    /* LE SENS VERTICAL. Une seule ligne du motif est pleine, la quatrième. Le
       mot 0 étant la ligne yw = 0 — le BAS de l'image —, la ligne de surface
       allumée est celle où (64 − ys) mod 32 = 4, soit ys = 28 (et 60). Si
       l'hôte indexait par ys, ce serait la ligne 4. */
    for (i = 0; i < 32; i++) {
        rows[i] = (i == 4) ? 0xFFFFFFFFu : 0u;
    }
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    poly_stipple(&e, rows);
    draw_raw(&e, QGPU_PRIM_MODE_QUADS, 4, VF_P2C, 4, QGPU_IDX_NONE, 0);
    state(&e, QGPU_SK_POLYGON_STIPPLE, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 20, 28) == 0x00FF00 &&
          px(shmem, 20, 27) == 0 && px(shmem, 20, 29) == 0 &&
          px(shmem, 20, 4) == 0,
          "(f) sens vertical du motif : ys28 %06x ys27 %06x ys29 %06x ys4 %06x "
          "(st %u)", px(shmem, 20, 28), px(shmem, 20, 27), px(shmem, 20, 29),
          px(shmem, 20, 4), st);

    /* ── (g) REQUÊTES D'OCCLUSION ───────────────────────────────────────────
       Rectangle aligné (8,8)–(25,24) : 17 × 16 = 272 centres de pixels, et sa
       diagonale de décomposition ne passe par AUCUN d'eux (17j − 16i − 7,5
       n'est jamais nul) — le compte est donc exact des deux côtés. */
    v.off = v.start = VTX_OFF;
    rv3c(&v, 8, 8, 0.5f, 1, 1, 1, 1);   rv3c(&v, 25, 8, 0.5f, 1, 1, 1, 1);
    rv3c(&v, 25, 24, 0.5f, 1, 1, 1, 1); rv3c(&v, 8, 24, 0.5f, 1, 1, 1, 1);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    query_op(&e, QGPU_OP_QUERY_BEGIN, 0);
    draw_raw(&e, QGPU_PRIM_MODE_QUADS, 4, VF_P3C, 4, QGPU_IDX_NONE, 0);
    query_op(&e, QGPU_OP_QUERY_END, 0);
    query_result(&e, 0, QRES_OFF);
    query_result(&e, 0, QRES_OFF + 8);       /* relu une seconde fois */
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && qword(shmem, QRES_OFF, 0) == 1 &&
          qword(shmem, QRES_OFF, 1) == 272 &&
          qword(shmem, QRES_OFF + 8, 0) == 1 &&
          qword(shmem, QRES_OFF + 8, 1) == 272,
          "(g) quad visible : disponible %u, %u échantillons (272 attendus) ; "
          "relecture %u/%u (st %u)", qword(shmem, QRES_OFF, 0),
          qword(shmem, QRES_OFF, 1), qword(shmem, QRES_OFF + 8, 0),
          qword(shmem, QRES_OFF + 8, 1), st);

    /* Masque de couleur fermé : le compte ne change pas — c'est tout l'usage
       d'une requête d'occlusion. */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_COLOR_MASK, 0x0);
    query_op(&e, QGPU_OP_QUERY_BEGIN, 1);
    draw_raw(&e, QGPU_PRIM_MODE_QUADS, 4, VF_P3C, 4, QGPU_IDX_NONE, 0);
    query_op(&e, QGPU_OP_QUERY_END, 1);
    state(&e, QGPU_SK_COLOR_MASK, 0xF);
    query_result(&e, 1, QRES_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && qword(shmem, QRES_OFF, 1) == 272,
          "(g) masque de couleur fermé : %u échantillons (272 attendus) (st %u)",
          qword(shmem, QRES_OFF, 1), st);

    /* Entièrement caché par la profondeur : fond effacé à 0,2, quad à 0,5,
       test LESS → aucun fragment ne passe. */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_WRITE, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF000000, 0.2f);
    state(&e, QGPU_SK_DEPTH_TEST, 1);
    state(&e, QGPU_SK_DEPTH_FUNC, 0x0201);               /* LESS */
    query_op(&e, QGPU_OP_QUERY_BEGIN, 2);
    draw_raw(&e, QGPU_PRIM_MODE_QUADS, 4, VF_P3C, 4, QGPU_IDX_NONE, 0);
    query_op(&e, QGPU_OP_QUERY_END, 2);
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    query_result(&e, 2, QRES_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && qword(shmem, QRES_OFF, 0) == 1 &&
          qword(shmem, QRES_OFF, 1) == 0,
          "(g) quad caché par la profondeur : %u échantillons (0 attendu) (st %u)",
          qword(shmem, QRES_OFF, 1), st);

    /* À moitié masqué par les ciseaux : 17 colonnes × 8 lignes = 136. */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_SCISSOR, 1);
    state(&e, QGPU_SK_SCISSOR_X, 8); state(&e, QGPU_SK_SCISSOR_Y, 8);
    state(&e, QGPU_SK_SCISSOR_W, 17); state(&e, QGPU_SK_SCISSOR_H, 8);
    query_op(&e, QGPU_OP_QUERY_BEGIN, 3);
    draw_raw(&e, QGPU_PRIM_MODE_QUADS, 4, VF_P3C, 4, QGPU_IDX_NONE, 0);
    query_op(&e, QGPU_OP_QUERY_END, 3);
    state(&e, QGPU_SK_SCISSOR, 0);
    query_result(&e, 3, QRES_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && qword(shmem, QRES_OFF, 1) == 136,
          "(g) moitié coupée par les ciseaux : %u échantillons (136 attendus) (st %u)",
          qword(shmem, QRES_OFF, 1), st);

    /* Validations. Une requête est laissée OUVERTE par l'imbrication refusée
       (le flux s'arrête sur la commande fautive) : on la referme ensuite. */
    e.off = e.start = CMD_OFF;
    query_op(&e, QGPU_OP_QUERY_BEGIN, 4);
    query_op(&e, QGPU_OP_QUERY_BEGIN, 5);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(g) imbrication de requêtes refusée : st %u", st);
    e.off = e.start = CMD_OFF;
    query_op(&e, QGPU_OP_QUERY_END, 4);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "(g) la requête restée ouverte se referme : st %u", st);
    e.off = e.start = CMD_OFF;
    query_op(&e, QGPU_OP_QUERY_BEGIN, QGPU_MAX_QUERIES);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(g) identifiant hors bornes : st %u", st);
    e.off = e.start = CMD_OFF;
    query_op(&e, QGPU_OP_QUERY_END, 6);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(g) QUERY_END sans BEGIN : st %u", st);
    e.off = e.start = CMD_OFF;
    query_result(&e, 7, QRES_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(g) résultat d'une requête jamais lancée : st %u", st);
    e.off = e.start = CMD_OFF;
    query_result(&e, 0, SHMEM_SIZE - 4);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB, "(g) offset de résultat hors de BAR0 : st %u", st);

    /* Validations des clés v8. */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_LOGIC_OP_MODE, 0x1510);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(g) opération logique inconnue : st %u", st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_POLYGON_MODE_FRONT, 0x1B03);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(g) mode de polygone inconnu : st %u", st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_LINE_STIPPLE_FACTOR, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(g) facteur de pointillé 0 : st %u", st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_LINE_STIPPLE_PATTERN, 0x10000);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(g) motif de pointillé sur plus de 16 bits : st %u", st);

    /* état rendu au repos et contexte 0 repris pour la suite */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_DESTROY, QGPU_LEN_CTX)); emit(&e, 2);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v8 : retour au contexte 0 (st %u)", st);
}

/* Tests v2 : état GL par fragment, sur une surface avec profondeur (id 2). */
static void run_v2(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v;
    uint32_t st;

    /* profondeur : rouge loin (0.8) puis vert près (0.2) sur la même zone,
       puis bleu plus loin (0.5) que le vert : seul le vert doit rester. */
    v.base = shmem; v.off = v.start = VTX_OFF;
    vertexz(&v, 0, 0, 0.8f, 1, 0, 0, 1); vertexz(&v, 64, 0, 0.8f, 1, 0, 0, 1); vertexz(&v, 0, 64, 0.8f, 1, 0, 0, 1);
    vertexz(&v, 0, 0, 0.2f, 0, 1, 0, 1); vertexz(&v, 64, 0, 0.2f, 0, 1, 0, 1); vertexz(&v, 0, 64, 0.2f, 0, 1, 0, 1);
    vertexz(&v, 0, 0, 0.5f, 0, 0, 1, 1); vertexz(&v, 64, 0, 0.5f, 0, 0, 1, 1); vertexz(&v, 0, 64, 0.5f, 0, 0, 1, 1);
    e.base = shmem; e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 2); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 2);
    state(&e, QGPU_SK_DEPTH_TEST, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF000000, 1.0f);
    draw_cmd(&e, 9);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00FF00, "profondeur LESS : le plus proche gagne : %06x (st %u)", px(shmem, 8, 8), st);
    CHECK(px(shmem, 60, 60) == 0x000000, "hors triangles : fond : %06x", px(shmem, 60, 60));

    /* relecture de la profondeur au même point : 0.2 */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 2); emit(&e, RB_OFF); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        float d = qgpu_u2f(qgpu_ld32(shmem + RB_OFF + 8 * STRIDE + 8 * 4));
        float bg = qgpu_u2f(qgpu_ld32(shmem + RB_OFF + 60 * STRIDE + 60 * 4));
        CHECK(st == QGPU_ST_OK && d > 0.19f && d < 0.21f && bg > 0.999f,
              "relecture profondeur : %g (triangle) %g (fond)", d, bg);
    }

    /* écriture de profondeur : 0.1 partout, puis un rouge à 0.15 ne passe plus */
    {
        uint32_t i;
        for (i = 0; i < W * H; i++) {
            qgpu_st32(shmem + RB_OFF + i * 4, qgpu_f2u(0.1f));
        }
    }
    v.off = v.start = VTX_OFF;
    vertexz(&v, 0, 0, 0.15f, 1, 0, 0, 1); vertexz(&v, 64, 0, 0.15f, 1, 0, 0, 1); vertexz(&v, 0, 64, 0.15f, 1, 0, 0, 1);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_UPLOAD, QGPU_LEN_SURF_XFER));
    emit(&e, 2); emit(&e, RB_OFF); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    draw_cmd(&e, 3);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00FF00, "profondeur envoyée respectée : %06x", px(shmem, 8, 8));

    /* GEQUAL + masque de profondeur fermé : le rouge passe mais n'écrit pas */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_FUNC, 0x0206);
    state(&e, QGPU_SK_DEPTH_WRITE, 0);
    draw_cmd(&e, 3);
    state(&e, QGPU_SK_DEPTH_FUNC, 0x0201);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0xFF0000, "GEQUAL : %06x", px(shmem, 8, 8));

    /* mélange SRC_ALPHA / ONE_MINUS_SRC_ALPHA : bleu à 50 % sur rouge */
    v.off = v.start = VTX_OFF;
    vertexz(&v, 0, 0, 0.0f, 0, 0, 1, 0.5f); vertexz(&v, 64, 0, 0.0f, 0, 0, 1, 0.5f); vertexz(&v, 0, 64, 0.0f, 0, 0, 1, 0.5f);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    state(&e, QGPU_SK_BLEND, 1);
    state(&e, QGPU_SK_BLEND_SRC_RGB, 0x0302); state(&e, QGPU_SK_BLEND_DST_RGB, 0x0303);
    draw_cmd(&e, 3);
    state(&e, QGPU_SK_BLEND, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        uint32_t p = px(shmem, 8, 8), r = p >> 16, b = p & 255;
        CHECK(st == QGPU_ST_OK && r > 120 && r < 135 && b > 120 && b < 135 && ((p >> 8) & 255) == 0,
              "mélange 50 %% : %06x", p);
    }

    /* test alpha GREATER 0.5 : un fragment à 0.25 est rejeté */
    v.off = v.start = VTX_OFF;
    vertexz(&v, 0, 0, 0.0f, 1, 1, 1, 0.25f); vertexz(&v, 64, 0, 0.0f, 1, 1, 1, 0.25f); vertexz(&v, 0, 64, 0.0f, 1, 1, 1, 0.25f);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_ALPHA_TEST, 1);
    state(&e, QGPU_SK_ALPHA_FUNC, 0x0204);
    state(&e, QGPU_SK_ALPHA_REF, qgpu_f2u(0.5f));
    draw_cmd(&e, 3);
    state(&e, QGPU_SK_ALPHA_REF, qgpu_f2u(0.125f));
    state(&e, QGPU_SK_COLOR_MASK, 0x2);                 /* vert seulement */
    state(&e, QGPU_SK_SCISSOR, 1);
    state(&e, QGPU_SK_SCISSOR_X, 10); state(&e, QGPU_SK_SCISSOR_Y, 0);
    state(&e, QGPU_SK_SCISSOR_W, 10); state(&e, QGPU_SK_SCISSOR_H, 64);
    draw_cmd(&e, 3);
    state(&e, QGPU_SK_SCISSOR, 0);
    state(&e, QGPU_SK_COLOR_MASK, 0xF);
    state(&e, QGPU_SK_ALPHA_TEST, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 4, 4) == 0x000000, "test alpha rejette 0.25 > 0.5 : %06x", px(shmem, 4, 4));
    CHECK(px(shmem, 12, 4) == 0x00FF00, "ciseaux + masque vert : %06x", px(shmem, 12, 4));
    CHECK(px(shmem, 30, 4) == 0x000000, "hors ciseaux : %06x", px(shmem, 30, 4));
    CHECK((pxa(shmem, 12, 4) >> 24) == 0xFF, "alpha préservé par le masque : %08x", pxa(shmem, 12, 4));

    /* effacement limité par les ciseaux */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_SCISSOR, 1);
    state(&e, QGPU_SK_SCISSOR_X, 0); state(&e, QGPU_SK_SCISSOR_Y, 0);
    state(&e, QGPU_SK_SCISSOR_W, 4); state(&e, QGPU_SK_SCISSOR_H, 4);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFFFFFFFF, 1.0f);
    state(&e, QGPU_SK_SCISSOR, 0);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 1, 1) == 0xFFFFFF && px(shmem, 5, 5) != 0xFFFFFF,
          "effacement sous ciseaux : %06x / %06x", px(shmem, 1, 1), px(shmem, 5, 5));

    /* validation des valeurs d'état */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_FUNC, 0x1234);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "fonction de profondeur invalide refusée : st %u", st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_COUNT, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "clé d'état inconnue refusée : st %u", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "relecture de profondeur sans tampon refusée : st %u", st);
    /* H4 : un sommet malsain est ASSAINI, plus refusé — et surtout la fin de
       la soumission n'est plus perdue. Avant, le BAD_ARG faisait `break` :
       le CLEAR et le READBACK ci-dessous ne s'exécutaient jamais (en VM,
       c'était le SURF_PRESENT, donc l'écran figé). */
    v.off = v.start = VTX_OFF;
    vertexz(&v, 0, 0, 0.0f, 1, 1, 1, 1);
    vertexz(&v, 64, 0, 0.0f, 1, 1, 1, 1);
    vertexz(&v, 0, 64, 0.0f, 1, 1, 1, 1);
    qgpu_st32(shmem + VTX_OFF + 4, 0x7FC00000u);         /* y du premier sommet : NaN */
    qgpu_st32(shmem + VTX_OFF + 8 * 4, 0x7F800000u);     /* x du deuxième : +inf */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    draw_cmd(&e, 3);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF204060, 1.0f);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 30) == 0x204060 && px(shmem, 2, 62) == 0x204060,
          "H4 : sommet NaN assaini, CLEAR et READBACK suivants exécutés : %06x %06x (st %u pc %u)",
          px(shmem, 30, 30), px(shmem, 2, 62), st, c->status_pc);

    /* Un BAD_ARG de dessin qui n'a rien à voir avec les valeurs (nombre impair
       de sommets de ligne) : il est RETENU — rendu à la fin, avec son pc —
       mais il ne fait plus perdre le CLEAR qui suit. */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_LINES, QGPU_LEN_DRAW)); emit(&e, 3); emit(&e, VTX_OFF);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG && c->status_pc == 0 && px(shmem, 30, 30) == 0x00FF00,
          "H4 : BAD_ARG de dessin non fatal, la suite s'exécute : st %u pc %u %06x",
          st, c->status_pc, px(shmem, 30, 30));

    /* … mais HORS dessin, une faute arrête toujours le flux : le CLEAR bleu
       ci-dessous ne doit PAS passer (le tampon de relecture garde le vert). */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_FUNC, 0x1234);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF0000FF, 1.0f);
    readback_cmd(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG && px(shmem, 30, 30) == 0x00FF00,
          "H4 : hors dessin, la faute arrête toujours la soumission : st %u %06x",
          st, px(shmem, 30, 30));
}

/* Le scénario de référence : rouge sur fond bleu, puis relecture. */
static uint32_t build_scene(uint8_t *shmem)
{
    Emit e = { shmem, CMD_OFF, CMD_OFF };
    Emit v = { shmem, VTX_OFF, VTX_OFF };

    /* triangle rouge (4,4) (60,4) (4,60) ; puis un vert, en sens inverse */
    vertex(&v, 4, 4, 1, 0, 0); vertex(&v, 60, 4, 1, 0, 0); vertex(&v, 4, 60, 1, 0, 0);
    vertex(&v, 62, 62, 0, 1, 0); vertex(&v, 62, 40, 0, 1, 0); vertex(&v, 40, 62, 0, 1, 0);

    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CLEAR, QGPU_LEN_CLEAR));
    emit(&e, QGPU_CLEAR_COLOR); emit(&e, 0x0000FF); emitf(&e, 1.0f);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES, QGPU_LEN_DRAW));
    emit(&e, 6); emit(&e, VTX_OFF);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0);
    emit(&e, W); emit(&e, H);
    return e.off - e.start;
}

/* ══════ v6/v8 : aller-retour profondeur/stencil, exigé BIT À BIT ══════
 *
 * Le bogue signalé depuis l'invité : sur une surface COMBINÉE
 * profondeur+stencil, QGPU_OP_STENCIL_UPLOAD abîme la profondeur déjà posée,
 * au point qu'une géométrie PLUS PROCHE se fait éliminer par un test LESS.
 * Les deux tests croisés de la v6 ne le voient pas : ils comparent une
 * profondeur à 0,01 près, et sur une valeur du milieu (0,1) — or le dégât est
 * soit d'un bit de poids faible d'un tampon 24 bits (6e-8), soit total mais
 * réservé à la valeur 1,0 (le fond, celui qu'un CLEAR pose partout).
 *
 * On exige donc ici : l'égalité BIT À BIT des relectures de part et d'autre
 * d'un téléversement, l'IDEMPOTENCE de l'aller-retour, et l'ÉGALITÉ des
 * valeurs relues entre une surface combinée et une surface à profondeur seule
 * (même tampon 24 bits : les deux doivent rendre exactement la même chose).
 * Puis on rejoue le flux réel de l'invité à quatre profondeurs voisines.
 * Surface 128×160 : ni carrée, ni de la taille des autres tests, pour
 * attraper au passage une erreur de pas ou de sens. */
#define ZW      128u
#define ZH      160u
#define ZSTR    (ZW * 4)
#define ZD0_OFF 0x40000u
#define ZD1_OFF 0x58000u
#define ZS0_OFF 0x70000u
#define ZS1_OFF 0x88000u
#define ZS2_OFF 0xA0000u
#define ZC_OFF  0xB8000u

static void zxfer(Emit *e, uint32_t op, uint32_t surf, uint32_t off)
{
    emit(e, QGPU_CMD_HDR(op, QGPU_LEN_SURF_XFER));
    emit(e, surf); emit(e, off); emit(e, ZSTR); emit(e, 0); emit(e, 0);
    emit(e, ZW); emit(e, ZH);
}

static uint32_t zld(const uint8_t *shmem, uint32_t off, uint32_t x, uint32_t y)
{
    return qgpu_ld32(shmem + off + y * ZSTR + x * 4);
}

/* Premier pixel où deux blocs relus diffèrent, ou -1 s'ils sont identiques. */
static long zdiff(const uint8_t *shmem, uint32_t a, uint32_t b)
{
    uint32_t x, y;
    for (y = 0; y < ZH; y++) {
        for (x = 0; x < ZW; x++) {
            if (zld(shmem, a, x, y) != zld(shmem, b, x, y)) {
                return (long)(y * ZW + x);
            }
        }
    }
    return -1;
}

static void zshow(const uint8_t *shmem, uint32_t a, uint32_t b, long k)
{
    if (k >= 0) {
        float u = qgpu_u2f(qgpu_ld32(shmem + a + (size_t)k * 4));
        float v = qgpu_u2f(qgpu_ld32(shmem + b + (size_t)k * 4));
        printf("       pixel %ld (%lu,%lu) : %.9g → %.9g (écart %g)\n",
               k, (unsigned long)(k % ZW), (unsigned long)(k / ZW),
               (double)u, (double)v, (double)(v - u));
    }
}

/* Rectangle plein (deux triangles) à la profondeur z. */
static void zrect(Emit *v, float x0, float y0, float x1, float y1,
                  float z, float r, float g, float b)
{
    vertexz(v, x0, y0, z, r, g, b, 1);
    vertexz(v, x1, y0, z, r, g, b, 1);
    vertexz(v, x1, y1, z, r, g, b, 1);
    vertexz(v, x0, y0, z, r, g, b, 1);
    vertexz(v, x1, y1, z, r, g, b, 1);
    vertexz(v, x0, y1, z, r, g, b, 1);
}

/* Points d'observation : trois dans la moitié gauche (là où la géométrie de
   base pose sa profondeur), deux dans la moitié droite (restée au fond, à
   1,0 — la valeur que le bogue de débordement détruit). Aucun sur une arête
   ni sur la diagonale qui sépare les deux triangles. */
static const uint32_t zpx[5] = { 2, 10, 40, 125, 110 };
static const uint32_t zpy[5] = { 3, 150, 120, 157, 10 };

static uint32_t zcolor_all(const uint8_t *shmem, uint32_t want)
{
    uint32_t k;
    for (k = 0; k < 5; k++) {
        uint32_t p = zld(shmem, ZC_OFF, zpx[k], zpy[k]) & 0xFFFFFFu;
        if (p != want) {
            return p;
        }
    }
    return want;
}

static void run_zs(QgpuCore *c, uint8_t *shmem)
{
    /* Profondeurs « réalistes » et voisines : au milieu, tout près de 1 et
       tout près de 0. L'écart le plus fin (1e-4) reste très au-dessus du pas
       d'un tampon 24 bits : seul un aller-retour cassé peut le rater. */
    static const float zbase[4] = { 0.5f,    0.5f,  0.99f,   0.01f  };
    static const float znear[4] = { 0.4999f, 0.49f, 0.9899f, 0.0099f };
    static const float zedge[8] = { 0.0f, 1.0f, 0.5f, 0.4999f,
                                    0.99f, 0.999999f, 1e-6f, 0.25f };
    Emit e, v;
    uint32_t st, i, x, y;
    long bad;

    e.base = shmem; v.base = shmem;
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 11); emit(&e, ZW); emit(&e, ZH);
    emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH | QGPU_FMT_FLAG_STENCIL);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 12); emit(&e, ZW); emit(&e, ZH);
    emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK,
          "z/s : surfaces 128×160, combinée et profondeur seule (st %u)", st);

    /* (1) Motif couvrant tout [0,1] plus les valeurs de bord (0, 1, 1−ε…),
       téléversé sur les deux surfaces. La relecture doit être la MÊME des
       deux côtés (même tampon 24 bits), et un second aller-retour ne doit
       plus rien changer (idempotence). */
    for (y = 0; y < ZH; y++) {
        for (x = 0; x < ZW; x++) {
            uint32_t k = y * ZW + x;
            float d = k < 8 ? zedge[k] : (float)k / (float)(ZW * ZH - 1);
            qgpu_st32(shmem + ZD0_OFF + y * ZSTR + x * 4, qgpu_f2u(d));
        }
    }
    for (i = 0; i < 2; i++) {
        uint32_t surf = i ? 12 : 11;
        uint32_t r1 = i ? ZS2_OFF : ZD1_OFF;
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, surf);
        zxfer(&e, QGPU_OP_DEPTH_UPLOAD, surf, ZD0_OFF);
        zxfer(&e, QGPU_OP_DEPTH_READBACK, surf, r1);        /* R1 */
        zxfer(&e, QGPU_OP_DEPTH_UPLOAD, surf, r1);
        zxfer(&e, QGPU_OP_DEPTH_READBACK, surf, ZS1_OFF);   /* R2 */
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        bad = zdiff(shmem, r1, ZS1_OFF);
        CHECK(st == QGPU_ST_OK && bad < 0,
              "aller-retour de profondeur idempotent (%s) : %s (st %u)",
              i ? "profondeur seule" : "combinée",
              bad < 0 ? "identique" : "DIVERGE", st);
        zshow(shmem, r1, ZS1_OFF, bad);
    }
    bad = zdiff(shmem, ZD1_OFF, ZS2_OFF);
    CHECK(bad < 0, "profondeur relue identique, surface combinée ou non : %s",
          bad < 0 ? "identique" : "DIVERGE");
    zshow(shmem, ZD1_OFF, ZS2_OFF, bad);

    /* (2) STENCIL_UPLOAD ne doit RIEN changer à la profondeur, bit à bit, sur
       tout le dégradé laissé par (1) sur la surface combinée. */
    for (y = 0; y < ZH; y++) {
        for (x = 0; x < ZW; x++) {
            qgpu_st32(shmem + ZS0_OFF + y * ZSTR + x * 4, (y * 7u + x * 3u) & 0xFFu);
        }
    }
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 11);
    zxfer(&e, QGPU_OP_DEPTH_READBACK, 11, ZD1_OFF);
    zxfer(&e, QGPU_OP_STENCIL_UPLOAD, 11, ZS0_OFF);
    zxfer(&e, QGPU_OP_DEPTH_READBACK, 11, ZS1_OFF);
    zxfer(&e, QGPU_OP_STENCIL_READBACK, 11, ZS2_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    bad = zdiff(shmem, ZD1_OFF, ZS1_OFF);
    CHECK(st == QGPU_ST_OK && bad < 0,
          "STENCIL_UPLOAD laisse la profondeur intacte bit à bit : %s (st %u)",
          bad < 0 ? "identique" : "DIVERGE", st);
    zshow(shmem, ZD1_OFF, ZS1_OFF, bad);
    bad = zdiff(shmem, ZS0_OFF, ZS2_OFF);
    CHECK(st == QGPU_ST_OK && bad < 0,
          "aller-retour de stencil exact sur 128×160 : %s (st %u)",
          bad < 0 ? "identique" : "DIVERGE", st);

    /* (3) réciproque : DEPTH_UPLOAD ne doit rien changer au stencil. */
    e.off = e.start = CMD_OFF;
    zxfer(&e, QGPU_OP_DEPTH_UPLOAD, 11, ZD1_OFF);
    zxfer(&e, QGPU_OP_STENCIL_READBACK, 11, ZS2_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    bad = zdiff(shmem, ZS0_OFF, ZS2_OFF);
    CHECK(st == QGPU_ST_OK && bad < 0,
          "DEPTH_UPLOAD laisse le stencil intact bit à bit : %s (st %u)",
          bad < 0 ? "identique" : "DIVERGE", st);

    /* (4) Le flux exact rapporté par l'invité, à quatre profondeurs. La
       profondeur est posée par un DRAW (pas par un CLEAR) sur la MOITIÉ
       GAUCHE seulement : la moitié droite reste au fond (1,0), la valeur que
       tout CLEAR pose et que le débordement de la conversion 24 bits
       transforme en 0,0 — c'est-à-dire en un mur devant toute la scène.
       Les deux tirs de contrôle n'écrivent pas la profondeur : LESS et LEQUAL
       jugent donc la même valeur relue puis réécrite. */
    for (i = 0; i < 4; i++) {
        v.off = v.start = VTX_OFF;
        zrect(&v, 0, 0, ZW / 2, ZH, zbase[i], 0, 0, 1);
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 11);
        state(&e, QGPU_SK_STENCIL_TEST, 0);
        state(&e, QGPU_SK_STENCIL_WRITE_MASK, 0xFF);
        state(&e, QGPU_SK_STENCIL_CLEAR, 0x3C);
        state(&e, QGPU_SK_DEPTH_WRITE, 1);
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH | QGPU_CLEAR_STENCIL,
                  0xFF000000, 1.0f);
        /* le test doit être ACTIF pour que la profondeur soit écrite : c'est
           la règle d'OpenGL, et le backend logiciel la suit aussi. */
        state(&e, QGPU_SK_DEPTH_TEST, 1);
        state(&e, QGPU_SK_DEPTH_FUNC, 0x0207);          /* ALWAYS */
        draw_cmd(&e, 6);
        zxfer(&e, QGPU_OP_DEPTH_READBACK, 11, ZD0_OFF);
        zxfer(&e, QGPU_OP_DEPTH_UPLOAD, 11, ZD0_OFF);
        zxfer(&e, QGPU_OP_STENCIL_READBACK, 11, ZS0_OFF);
        zxfer(&e, QGPU_OP_STENCIL_UPLOAD, 11, ZS0_OFF);
        zxfer(&e, QGPU_OP_DEPTH_READBACK, 11, ZD1_OFF);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        bad = zdiff(shmem, ZD0_OFF, ZD1_OFF);
        CHECK(st == QGPU_ST_OK && bad < 0,
              "flux invité z=%g : STENCIL_UPLOAD préserve la profondeur : %s (st %u)",
              (double)zbase[i], bad < 0 ? "identique" : "DIVERGE", st);
        zshow(shmem, ZD0_OFF, ZD1_OFF, bad);

        v.off = v.start = VTX_OFF;
        zrect(&v, 0, 0, ZW, ZH, znear[i], 1, 0, 0);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_DEPTH_WRITE, 0);
        state(&e, QGPU_SK_DEPTH_FUNC, 0x0201);          /* LESS */
        draw_cmd(&e, 6);
        zxfer(&e, QGPU_OP_SURF_READBACK, 11, ZC_OFF);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK && zcolor_all(shmem, 0xFF0000u) == 0xFF0000u,
              "flux invité z=%g : LESS accepte %g après l'aller-retour : %06x (st %u)",
              (double)zbase[i], (double)znear[i], zcolor_all(shmem, 0xFF0000u), st);

        v.off = v.start = VTX_OFF;
        zrect(&v, 0, 0, ZW, ZH, zbase[i], 0, 1, 0);
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        state(&e, QGPU_SK_DEPTH_FUNC, 0x0203);          /* LEQUAL */
        draw_cmd(&e, 6);
        zxfer(&e, QGPU_OP_SURF_READBACK, 11, ZC_OFF);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK && zcolor_all(shmem, 0x00FF00u) == 0x00FF00u,
              "flux invité z=%g : LEQUAL repasse à profondeur égale : %06x (st %u)",
              (double)zbase[i], zcolor_all(shmem, 0x00FF00u), st);
    }

    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_DEPTH_WRITE, 1);
    state(&e, QGPU_SK_DEPTH_TEST, 0);
    state(&e, QGPU_SK_DEPTH_FUNC, 0x0201);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_DESTROY, QGPU_LEN_SURF)); emit(&e, 11);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_DESTROY, QGPU_LEN_SURF)); emit(&e, 12);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "z/s : surfaces rendues (st %u)", st);
}

/* ── v9 : la file de soumissions ─────────────────────────────────────────────
 *
 * Le cœur n'a pas de file — elle est dans le device (qgpu-pci.c), avec son
 * thread de rendu, et c'est tests/qgpu_smoke.py qui l'exerce de bout en bout.
 * Ce qui SE TESTE ici, et qui casserait très silencieusement, c'est la CARTE
 * DES REGISTRES du contrat : les cinq registres ajoutés en v9 doivent être
 * distincts, alignés, sous QGPU_CTRL_TOPADDR — c'est ce même fichier que le
 * kext recopie, et une collision d'offset donnerait un invité qui lit la
 * barrière dans le compteur d'erreurs.
 *
 * Il exerce aussi l'invariant que le device tient sans thread : deux
 * soumissions à la suite s'exécutent dans l'ordre, chacune voyant l'état
 * laissée par la précédente — c'est exactement ce que la file promet. */
static void run_v9(QgpuCore *c, uint8_t *shmem)
{
    static const uint32_t regs[] = {
        QGPU_REG_MAGIC, QGPU_REG_VERSION, QGPU_REG_CAPS, QGPU_REG_SHMEM_SIZE,
        QGPU_REG_SUBMIT_OFF, QGPU_REG_SUBMIT_LEN, QGPU_REG_DOORBELL,
        QGPU_REG_FENCE, QGPU_REG_STATUS, QGPU_REG_STATUS_PC,
        QGPU_REG_IRQ_MASK, QGPU_REG_IRQ, QGPU_REG_DEBUG, QGPU_REG_BACKEND_NAME,
        QGPU_REG_QUEUE_FREE, QGPU_REG_FENCE_SUBMITTED, QGPU_REG_SUBMIT_ST,
        QGPU_REG_ERRORS, QGPU_REG_QUEUE_DEPTH,
        /* v19 */
        QGPU_REG_CLIENTS, QGPU_REG_CLIENT_RESET, QGPU_REG_LAYOUT_CLASS(0),
        QGPU_REG_LAYOUT_CLASS(QGPU_REG_LAYOUT_CLASSES - 1),
        /* 07/10/2026 : erreurs par tranche (QGPU_CAP_CLIENT_ERRORS) */
        QGPU_REG_CLIENT_ERRORS(0), QGPU_REG_CLIENT_ERRORS(1),
        QGPU_REG_CLIENT_ERRORS(2), QGPU_REG_CLIENT_ERRORS(QGPU_MAX_CLIENTS - 1),
        /* reste du 29/09 */
        QGPU_REG_NOMEM,
    };
    const unsigned n = sizeof(regs) / sizeof(regs[0]);
    unsigned i, j, bad = 0;
    Emit e; uint32_t st;

    printf("-- v9 : file de soumissions --\n");
    for (i = 0; i < n; i++) {
        if ((regs[i] & 3) || regs[i] >= QGPU_CTRL_TOPADDR) {
            bad++;
        }
        for (j = i + 1; j < n; j++) {
            if (regs[i] == regs[j]) {
                bad++;
            }
        }
    }
    CHECK(bad == 0, "carte des registres : %u offsets alignés et distincts "
          "sous 0x%x (%u fautes)", n, (unsigned)QGPU_CTRL_TOPADDR, bad);
    CHECK(QGPU_PROTO_VERSION == 22, "version du protocole %d", QGPU_PROTO_VERSION);
    CHECK(QGPU_PROTO_MIN == 12, "version minimale d'attache %d", QGPU_PROTO_MIN);
    CHECK(QGPU_QUEUE_DEPTH >= 2 && (QGPU_QUEUE_DEPTH & (QGPU_QUEUE_DEPTH - 1)) == 0,
          "profondeur de file %d (puissance de 2, >= 2)", QGPU_QUEUE_DEPTH);
    CHECK((QGPU_DOORBELL_GO & QGPU_DOORBELL_ASYNC) == 0 && QGPU_DOORBELL_GO == 1,
          "bits du doorbell : GO=%d ASYNC=%d disjoints",
          QGPU_DOORBELL_GO, QGPU_DOORBELL_ASYNC);
    CHECK(QGPU_ST_QUEUE_FULL > QGPU_ST_BACKEND,
          "QGPU_ST_QUEUE_FULL=%d ne recouvre aucun statut antérieur",
          QGPU_ST_QUEUE_FULL);
    CHECK((QGPU_CAP_ASYNC & (QGPU_CAP_SOFT | QGPU_CAP_GL | QGPU_CAP_OCCLUSION)) == 0,
          "QGPU_CAP_ASYNC=0x%x disjoint des autres capacités", QGPU_CAP_ASYNC);
    {
        /* 07/10/2026 : QGPU_CAP_CLIENT_ERRORS est un bit à lui (ni d'un
           backend, ni du transport), et le découpage de BAR0 que le device
           suppose est celui du kext : (fenêtre / n) arrondie à la page. */
        static const uint32_t others[] = {
            QGPU_CAP_SOFT, QGPU_CAP_GL, QGPU_CAP_OCCLUSION, QGPU_CAP_ASYNC,
            QGPU_CAP_GL14, QGPU_CAP_SCANOUT, QGPU_CAP_PROGRAMS,
            QGPU_CAP_GEN_SIZES, QGPU_CAP_NATIVE, QGPU_CAP_CLIENTS,
            QGPU_CAP_SURF_TEX, QGPU_CAP_TEX_READBACK, QGPU_CAP_GLSL,
            QGPU_CAP_COMBINE3, QGPU_CAP_GLSL_PATHS, QGPU_CAP_STATE_BLOCK,
            QGPU_CAP_GEOM_HOST, QGPU_CAP_FIXED4, 0x00010000 /* réservé v23 */,
            QGPU_CAP_TEX_READBACK_ROWS, QGPU_CAP_TEX_PRESENT
        };
        uint32_t all = 0;
        unsigned k;
        for (k = 0; k < sizeof(others) / sizeof(others[0]); k++)
            all |= others[k];
        CHECK((QGPU_CAP_CLIENT_ERRORS & all) == 0 &&
              (QGPU_CAP_CLIENT_ERRORS & (QGPU_CAP_CLIENT_ERRORS - 1)) == 0,
              "QGPU_CAP_CLIENT_ERRORS=0x%x : un bit, disjoint des autres",
              QGPU_CAP_CLIENT_ERRORS);
        CHECK(QGPU_REG_CLIENT_ERRORS_BASE ==
                  QGPU_REG_LAYOUT_CLASS(QGPU_REG_LAYOUT_CLASSES - 1) + 4 &&
              QGPU_REG_CLIENT_ERRORS(QGPU_MAX_CLIENTS - 1) < QGPU_CTRL_TOPADDR,
              "erreurs par tranche : 0x%x..0x%x, après la table LAYOUT, sous 0x%x",
              QGPU_REG_CLIENT_ERRORS(0), QGPU_REG_CLIENT_ERRORS(QGPU_MAX_CLIENTS - 1),
              (unsigned)QGPU_CTRL_TOPADDR);
        CHECK(QGPU_CLIENT_SLOT_BYTES(64u << 20, 4) == (16u << 20) &&
              QGPU_CLIENT_SLOT_BYTES(64u << 20, 3) == 0x1555000 &&
              QGPU_CLIENT_SLOT_BYTES(4096u * 3 + 100, 4) == 0,
              "QGPU_CLIENT_SLOT_BYTES : 64 Mio / 4 = 16 Mio, / 3 arrondi à la "
              "page, fenêtre trop petite = 0");
    }

    /* Ordre : deux soumissions successives, la seconde relit ce que la
       première a laissé sur la surface. La file garantit cet ordre-là. */
    qgpu_core_reset(c);                 /* on repart d'un device vide */
    e.base = shmem; e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CLEAR, QGPU_LEN_CLEAR));
    emit(&e, QGPU_CLEAR_COLOR); emit(&e, 0x00FF00); emit(&e, qgpu_f2u(1.0f));
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v9 : première soumission (st %u)", st);

    /* Soumission fautive entre les deux : elle ne doit rien casser pour la
       suivante — c'est l'indépendance que la file promet aussi. */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(0x7777, 1));
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_OPCODE, "v9 : soumission fautive (st %u)", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, STRIDE);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v9 : soumission suivante exécutée (st %u)", st);
    CHECK(px(shmem, 8, 8) == 0x00FF00,
          "v9 : elle voit l'état laissé par la première (0x%06x)",
          px(shmem, 8, 8));

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_DESTROY, QGPU_LEN_SURF)); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_DESTROY, QGPU_LEN_CTX)); emit(&e, 0);
    (void)qgpu_core_execute(c, CMD_OFF, e.off - e.start);
}

/* ══════ v10 : textures 1D, 3D, cube, rectangle, profondeur, formats, LOD ══════
 *
 * Chaque cas a sa valeur attendue écrite à la main, et elle doit sortir
 * IDENTIQUE des deux backends : le logiciel est la référence, le GPU hôte doit
 * suivre. Les points testés sont au centre de texels (ou de bandes à couleur
 * constante) : jamais sur une frontière où l'arrondi du matériel décide. */

#define V10_CTX   12
#define V10_SURF  20
#define V10_TEX   300

static void tcreate3(Emit *e, uint32_t tex, uint32_t target)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE3, QGPU_LEN_TEX_CREATE3));
    emit(e, tex); emit(e, target);
}

static void timage3(Emit *e, uint32_t tex, uint32_t itarget, uint32_t lvl,
                    uint32_t w, uint32_t h, uint32_t d, uint32_t bfmt,
                    uint32_t fmt, uint32_t type, uint32_t off, uint32_t row, uint32_t img)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE3, QGPU_LEN_TEX_IMAGE3));
    emit(e, tex); emit(e, itarget); emit(e, lvl); emit(e, w); emit(e, h); emit(e, d);
    emit(e, bfmt); emit(e, fmt); emit(e, type); emit(e, off); emit(e, row); emit(e, img);
}

static void tsub(Emit *e, uint32_t tex, uint32_t itarget, uint32_t lvl,
                 uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                 uint32_t fmt, uint32_t type, uint32_t off)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_TEX_SUBIMAGE, QGPU_LEN_TEX_SUBIMAGE));
    emit(e, tex); emit(e, itarget); emit(e, lvl); emit(e, x); emit(e, y); emit(e, z);
    emit(e, w); emit(e, h); emit(e, d); emit(e, fmt); emit(e, type); emit(e, off);
    emit(e, 0); emit(e, 0);
}

/* Image ARGB (mots big-endian) : GL_BGRA + GL_UNSIGNED_INT_8_8_8_8_REV. */
static void timage_argb(Emit *e, uint8_t *shmem, uint32_t tex, uint32_t itarget,
                        uint32_t lvl, uint32_t w, uint32_t h, uint32_t d,
                        const uint32_t *px, uint32_t off)
{
    uint32_t i;
    for (i = 0; i < w * h * d; i++) {
        qgpu_st32(shmem + off + i * 4, px[i]);
    }
    timage3(e, tex, itarget, lvl, w, h, d, 0x1908, 0x80E1, 0x8367, off, 0, 0);
}

static void vtx_str(Emit *v, float x, float y, uint32_t col, float s, float t, float r)
{
    emitf(v, x); emitf(v, y); emitf(v, 0.0f); emitf(v, 1.0f);
    emitf(v, ((col >> 16) & 255) / 255.0f); emitf(v, ((col >> 8) & 255) / 255.0f);
    emitf(v, (col & 255) / 255.0f); emitf(v, 1.0f);
    emitf(v, s); emitf(v, t); emitf(v, r); emitf(v, 1.0f);
}

/* Rectangle de pixels, (s, t) interpolés de (s0, t0) à (s1, t1), r constant. */
static void quad_str(Emit *v, float x0, float y0, float x1, float y1,
                     float s0, float t0, float s1, float t1, float r, uint32_t col)
{
    vtx_str(v, x0, y0, col, s0, t0, r); vtx_str(v, x1, y0, col, s1, t0, r);
    vtx_str(v, x1, y1, col, s1, t1, r); vtx_str(v, x0, y0, col, s0, t0, r);
    vtx_str(v, x1, y1, col, s1, t1, r); vtx_str(v, x0, y1, col, s0, t1, r);
}

/* Bande pleine largeur à direction constante (cartes de cube). */
static void band_dir(Emit *v, float y0, float y1, float dx, float dy, float dz)
{
    quad_str(v, 0, y0, (float)W, y1, dx, dy, dx, dy, dz, 0xFFFFFF);
}

/* Une soumission : pose la texture sur l'unité 0, efface, dessine `n`
   sommets texturés, relit la surface v10. */
static uint32_t v10_draw(QgpuCore *c, Emit *e, uint32_t tex, uint32_t n)
{
    state(e, QGPU_SK_TEX_BIND, tex);
    clear_cmd(e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    emit(e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW));
    emit(e, n); emit(e, VTX_OFF);
    readback_cmd(e, V10_SURF);
    return qgpu_core_execute(c, CMD_OFF, e->off - e->start);
}

static uint32_t v10_exec(QgpuCore *c, Emit *e)
{
    return qgpu_core_execute(c, CMD_OFF, e->off - e->start);
}

static bool near_argb(uint32_t a, uint32_t b, int tol)
{
    int k;
    for (k = 0; k < 32; k += 8) {
        int d = (int)((a >> k) & 255) - (int)((b >> k) & 255);
        if (d < -tol || d > tol) {
            return false;
        }
    }
    return true;
}

static void run_v10(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v;
    uint32_t st, i, k;
    const uint32_t T = V10_TEX;

    printf("-- v10 : textures --\n");
    e.base = v.base = shmem;
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, V10_CTX);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, V10_CTX);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, V10_SURF); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, V10_SURF);
    state(&e, QGPU_SK_TEXTURE, 1);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);            /* REPLACE */
    st = v10_exec(c, &e);
    CHECK(st == QGPU_ST_OK && (c->caps & QGPU_CAP_GL14),
          "v10 : contexte, surface, QGPU_CAP_GL14 annoncé (caps 0x%x, st %u)",
          c->caps, st);
    CHECK(QGPU_SK_TEX_LOD_BIAS0 + 3 < QGPU_SK_COUNT && QGPU_LEN_TEX_SUBIMAGE <= QGPU_MAX_CMD_ARGS + 1,
          "v10 : clés et longueurs dans leurs bornes (%d clés, SUBIMAGE %d mots)",
          QGPU_SK_COUNT, QGPU_LEN_TEX_SUBIMAGE);

    /* (a) TEXTURE 3D, au plus proche : 2×2×4, une couleur par tranche, envoyée
       en RGBA octets (conversion par l'hôte). Quatre bandes, r au centre de
       chaque tranche. */
    {
        static const uint8_t sl[4][4] = {
            { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 }, { 255, 255, 255, 255 } };
        for (k = 0; k < 4; k++) {
            for (i = 0; i < 4; i++) {
                memcpy(shmem + TEX_OFF + (k * 4 + i) * 4, sl[k], 4);
            }
        }
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T, QGPU_TT_3D);
        timage3(&e, T, QGPU_TT_3D, 0, 2, 2, 4, 0x1908, 0x1908, 0x1401, TEX_OFF, 0, 0);
        tparam(&e, T, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T, QGPU_TP_MAG_FILTER, 0x2600);
        v.off = v.start = VTX_OFF;
        for (k = 0; k < 4; k++) {
            quad_str(&v, 0, 16.0f * k, (float)W, 16.0f * k + 16, 0, 0, 1, 1,
                     (k + 0.5f) / 4.0f, 0xFFFFFF);
        }
        st = v10_draw(c, &e, T, 24);
        CHECK(st == QGPU_ST_OK && px(shmem, 32, 8) == 0xFF0000 && px(shmem, 32, 24) == 0x00FF00 &&
              px(shmem, 32, 40) == 0x0000FF && px(shmem, 32, 56) == 0xFFFFFF,
              "(a) 3D au plus proche, une tranche par bande : %06x %06x %06x %06x (st %u)",
              px(shmem, 32, 8), px(shmem, 32, 24), px(shmem, 32, 40), px(shmem, 32, 56), st);

        /* (b) filtrage LINÉAIRE en r : à mi-chemin des tranches 1 et 2 */
        e.off = e.start = CMD_OFF;
        tparam(&e, T, QGPU_TP_MIN_FILTER, 0x2601);
        tparam(&e, T, QGPU_TP_MAG_FILTER, 0x2601);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 1, 1, 0.5f, 0xFFFFFF);
        st = v10_draw(c, &e, T, 6);
        CHECK(st == QGPU_ST_OK && near_argb(px(shmem, 32, 32), 0x008080, 2),
              "(b) 3D trilinéaire, r entre deux tranches : %06x ≈ 008080 (st %u)",
              px(shmem, 32, 32), st);

        /* (c) répétition en r : REPEAT puis CLAMP_TO_EDGE */
        e.off = e.start = CMD_OFF;
        tparam(&e, T, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T, QGPU_TP_MAG_FILTER, 0x2600);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, 32, 0, 0, 1, 1, 1.125f, 0xFFFFFF);
        quad_str(&v, 0, 32, (float)W, (float)H, 0, 0, 1, 1, -0.625f, 0xFFFFFF);
        st = v10_draw(c, &e, T, 12);
        CHECK(st == QGPU_ST_OK && px(shmem, 32, 16) == 0xFF0000 && px(shmem, 32, 48) == 0x00FF00,
              "(c) WRAP_R REPEAT : r=1,125 → tranche 0, r=−0,625 → tranche 1 : %06x %06x (st %u)",
              px(shmem, 32, 16), px(shmem, 32, 48), st);
        e.off = e.start = CMD_OFF;
        tparam(&e, T, QGPU_TP_WRAP_R, 0x812F);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, 32, 0, 0, 1, 1, 1.3f, 0xFFFFFF);
        quad_str(&v, 0, 32, (float)W, (float)H, 0, 0, 1, 1, -0.2f, 0xFFFFFF);
        st = v10_draw(c, &e, T, 12);
        CHECK(st == QGPU_ST_OK && px(shmem, 32, 16) == 0xFFFFFF && px(shmem, 32, 48) == 0xFF0000,
              "(c) WRAP_R CLAMP_TO_EDGE : %06x %06x (st %u)",
              px(shmem, 32, 16), px(shmem, 32, 48), st);
    }

    /* (d) CARTE DE CUBE : six faces 1×1 de couleurs distinctes, six bandes à
       direction constante, chacune vers une face. */
    {
        static const uint32_t fc[6] = { 0xFFFF0000, 0xFF00FF00, 0xFF0000FF,
                                        0xFFFFFF00, 0xFFFF00FF, 0xFF00FFFF };
        static const float dir[6][3] = { { 1, .1f, .2f }, { -1, .2f, .1f }, { .1f, 1, .2f },
                                         { .2f, -1, .1f }, { .1f, .2f, 1 }, { .2f, .1f, -1 } };
        bool ok = true;
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 1, QGPU_TT_CUBE_MAP);
        for (k = 0; k < 6; k++) {
            timage_argb(&e, shmem, T + 1, QGPU_TT_CUBE_FACE(k), 0, 1, 1, 1, &fc[k], TEX_OFF + k * 4);
        }
        tparam(&e, T + 1, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T + 1, QGPU_TP_MAG_FILTER, 0x2600);
        v.off = v.start = VTX_OFF;
        for (k = 0; k < 6; k++) {
            band_dir(&v, 10.0f * k, 10.0f * k + 10, dir[k][0], dir[k][1], dir[k][2]);
        }
        st = v10_draw(c, &e, T + 1, 36);
        for (k = 0; k < 6; k++) {
            ok = ok && px(shmem, 32, 10 * k + 5) == (fc[k] & 0xFFFFFF);
        }
        CHECK(st == QGPU_ST_OK && ok,
              "(d) cube, une face par axe : %06x %06x %06x %06x %06x %06x (st %u)",
              px(shmem, 32, 5), px(shmem, 32, 15), px(shmem, 32, 25), px(shmem, 32, 35),
              px(shmem, 32, 45), px(shmem, 32, 55), st);
    }

    /* (e) ORIENTATION DES FACES : +X en 2×2 [rouge, vert ; bleu, blanc] ; le
       GPU hôte fait foi, la table 3.21 d'OpenGL doit la reproduire. */
    {
        static const uint32_t px_x[4] = { 0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFFFF };
        static const uint32_t blk[4] = { 0xFF000000, 0xFF000000, 0xFF000000, 0xFF000000 };
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 2, QGPU_TT_CUBE_MAP);
        timage_argb(&e, shmem, T + 2, QGPU_TT_CUBE_FACE(0), 0, 2, 2, 1, px_x, TEX_OFF);
        for (k = 1; k < 6; k++) {
            timage_argb(&e, shmem, T + 2, QGPU_TT_CUBE_FACE(k), 0, 2, 2, 1, blk, TEX_OFF + 16);
        }
        tparam(&e, T + 2, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T + 2, QGPU_TP_MAG_FILTER, 0x2600);
        v.off = v.start = VTX_OFF;
        band_dir(&v, 0, 16, 1, 0.5f, 0.5f);         /* s=t=0,25 → (0,0) rouge */
        band_dir(&v, 16, 32, 1, 0.5f, -0.5f);       /* s=0,75 t=0,25 → (1,0) vert */
        band_dir(&v, 32, 48, 1, -0.5f, 0.5f);       /* s=0,25 t=0,75 → (0,1) bleu */
        band_dir(&v, 48, 64, 1, -0.5f, -0.5f);      /* (1,1) blanc */
        st = v10_draw(c, &e, T + 2, 24);
        CHECK(st == QGPU_ST_OK && px(shmem, 32, 8) == 0xFF0000 && px(shmem, 32, 24) == 0x00FF00 &&
              px(shmem, 32, 40) == 0x0000FF && px(shmem, 32, 56) == 0xFFFFFF,
              "(e) cube, orientation de la face +X : %06x %06x %06x %06x (st %u)",
              px(shmem, 32, 8), px(shmem, 32, 24), px(shmem, 32, 40), px(shmem, 32, 56), st);

        /* (f) cube INCOMPLET (cinq faces) : texturage coupé, couleur du sommet */
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 3, QGPU_TT_CUBE_MAP);
        for (k = 0; k < 5; k++) {
            timage_argb(&e, shmem, T + 3, QGPU_TT_CUBE_FACE(k), 0, 2, 2, 1, px_x, TEX_OFF);
        }
        tparam(&e, T + 3, QGPU_TP_MIN_FILTER, 0x2600);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 1, 0.5f, 0.5f, 1, 0.5f, 0xFF3399);
        st = v10_draw(c, &e, T + 3, 6);
        CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0xFF3399,
              "(f) cube incomplet : texturage coupé, couleur du sommet %06x (st %u)",
              px(shmem, 32, 32), st);
    }

    /* (g) RECTANGLE 3×2, coordonnées en texels. */
    {
        static const uint32_t rp[6] = { 0xFFFF0000, 0xFF00FF00, 0xFF0000FF,
                                        0xFFFFFF00, 0xFFFF00FF, 0xFF00FFFF };
        static const int cx[3] = { 10, 32, 53 }, cy[2] = { 16, 48 };
        bool ok = true;
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 4, QGPU_TT_RECTANGLE);
        timage_argb(&e, shmem, T + 4, QGPU_TT_RECTANGLE, 0, 3, 2, 1, rp, TEX_OFF);
        tparam(&e, T + 4, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T + 4, QGPU_TP_MAG_FILTER, 0x2600);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 3, 2, 0, 0xFFFFFF);
        st = v10_draw(c, &e, T + 4, 6);
        for (k = 0; k < 6; k++) {
            ok = ok && px(shmem, cx[k % 3], cy[k / 3]) == (rp[k] & 0xFFFFFF);
        }
        CHECK(st == QGPU_ST_OK && ok,
              "(g) rectangle 3×2 en texels : %06x %06x %06x / %06x %06x %06x (st %u)",
              px(shmem, 10, 16), px(shmem, 32, 16), px(shmem, 53, 16),
              px(shmem, 10, 48), px(shmem, 32, 48), px(shmem, 53, 48), st);
        {
            uint32_t s1, s2, s3, s4;
            e.off = e.start = CMD_OFF; tparam(&e, T + 4, QGPU_TP_WRAP_S, 0x2901); s1 = v10_exec(c, &e);
            e.off = e.start = CMD_OFF; tparam(&e, T + 4, QGPU_TP_MIN_FILTER, 0x2703); s2 = v10_exec(c, &e);
            e.off = e.start = CMD_OFF; tparam(&e, T + 4, QGPU_TP_BASE_LEVEL, 1); s3 = v10_exec(c, &e);
            e.off = e.start = CMD_OFF;
            timage_argb(&e, shmem, T + 4, QGPU_TT_RECTANGLE, 1, 1, 1, 1, rp, TEX_OFF);
            s4 = v10_exec(c, &e);
            CHECK(s1 == QGPU_ST_BAD_ARG && s2 == QGPU_ST_BAD_ARG && s3 == QGPU_ST_BAD_ARG &&
                  s4 == QGPU_ST_BAD_ARG,
                  "(g) rectangle : REPEAT, mipmaps, niveau de base 1, niveau 1 refusés : st %u %u %u %u",
                  s1, s2, s3, s4);
        }
    }

    /* (h) 1D : t est ignoré — même en GL_CLAMP et filtre linéaire, qui
       mêleraient la bordure noire à une texture 2D d'une ligne. */
    {
        static const uint32_t one[4] = { 0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFFFF };
        static const uint32_t g1 = 0xFF00FF00;
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 5, QGPU_TT_1D);
        timage_argb(&e, shmem, T + 5, QGPU_TT_1D, 0, 4, 1, 1, one, TEX_OFF);
        tparam(&e, T + 5, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T + 5, QGPU_TP_MAG_FILTER, 0x2600);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, -5.3f, 1, 7.7f, 0, 0xFFFFFF);
        st = v10_draw(c, &e, T + 5, 6);
        CHECK(st == QGPU_ST_OK && px(shmem, 8, 5) == 0xFF0000 && px(shmem, 24, 30) == 0x00FF00 &&
              px(shmem, 40, 50) == 0x0000FF && px(shmem, 56, 60) == 0xFFFFFF,
              "(h) 1D au plus proche, t quelconque : %06x %06x %06x %06x (st %u)",
              px(shmem, 8, 5), px(shmem, 24, 30), px(shmem, 40, 50), px(shmem, 56, 60), st);
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 6, QGPU_TT_1D);
        timage_argb(&e, shmem, T + 6, QGPU_TT_1D, 0, 1, 1, 1, &g1, TEX_OFF);
        tparam(&e, T + 6, QGPU_TP_MIN_FILTER, 0x2601);
        tparam(&e, T + 6, QGPU_TP_MAG_FILTER, 0x2601);
        tparam(&e, T + 6, QGPU_TP_WRAP_T, 0x2900);         /* GL_CLAMP */
        st = v10_draw(c, &e, T + 6, 6);
        CHECK(st == QGPU_ST_OK && px(shmem, 5, 3) == 0x00FF00 && px(shmem, 60, 62) == 0x00FF00,
              "(h) 1D linéaire en GL_CLAMP : aucune bordure mêlée par t : %06x %06x (st %u)",
              px(shmem, 5, 3), px(shmem, 60, 62), st);
    }

    /* (i) GL_MIRRORED_REPEAT (1.4) : 2×1 rouge, bleu ; s de 0 à 2. */
    {
        static const uint32_t rb[2] = { 0xFFFF0000, 0xFF0000FF };
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 7, QGPU_TT_2D);
        timage_argb(&e, shmem, T + 7, QGPU_TT_2D, 0, 2, 1, 1, rb, TEX_OFF);
        tparam(&e, T + 7, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T + 7, QGPU_TP_MAG_FILTER, 0x2600);
        tparam(&e, T + 7, QGPU_TP_WRAP_S, QGPU_TW_MIRRORED_REPEAT);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 2, 1, 0, 0xFFFFFF);
        st = v10_draw(c, &e, T + 7, 6);
        CHECK(st == QGPU_ST_OK && px(shmem, 8, 32) == 0xFF0000 && px(shmem, 24, 32) == 0x0000FF &&
              px(shmem, 40, 32) == 0x0000FF && px(shmem, 56, 32) == 0xFF0000,
              "(i) MIRRORED_REPEAT : %06x %06x | %06x %06x (st %u)", px(shmem, 8, 32),
              px(shmem, 24, 32), px(shmem, 40, 32), px(shmem, 56, 32), st);
    }

    /* (j) GL_CLAMP_TO_BORDER (1.3) et couleur de bordure, alpha compris. */
    {
        static const uint32_t wh[4] = { 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF };
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 8, QGPU_TT_2D);
        timage_argb(&e, shmem, T + 8, QGPU_TT_2D, 0, 2, 2, 1, wh, TEX_OFF);
        tparam(&e, T + 8, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T + 8, QGPU_TP_MAG_FILTER, 0x2600);
        tparam(&e, T + 8, QGPU_TP_WRAP_S, QGPU_TW_CLAMP_TO_BORDER);
        tparam(&e, T + 8, QGPU_TP_WRAP_T, QGPU_TW_CLAMP_TO_BORDER);
        tparam(&e, T + 8, QGPU_TP_BORDER_COLOR, 0x80FF8000);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, -1, 0, 2, 1, 0, 0xFFFFFF);
        st = v10_draw(c, &e, T + 8, 6);
        CHECK(st == QGPU_ST_OK && pxa(shmem, 10, 32) == 0x80FF8000 &&
              pxa(shmem, 32, 32) == 0xFFFFFFFF && pxa(shmem, 54, 32) == 0x80FF8000,
              "(j) CLAMP_TO_BORDER, bordure 80FF8000 : %08x %08x %08x (st %u)",
              pxa(shmem, 10, 32), pxa(shmem, 32, 32), pxa(shmem, 54, 32), st);
    }

    /* (k) PROFONDEUR (1.4) : 2×2 [0,2 0,4 ; 0,6 0,8] en GL_FLOAT, r = 0,5. */
    {
        static const float dv[4] = { 0.2f, 0.4f, 0.6f, 0.8f };
        uint32_t tl, tr, bl, br;
        for (i = 0; i < 4; i++) {
            qgpu_st32(shmem + TEX_OFF + i * 4, qgpu_f2u(dv[i]));
        }
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 9, QGPU_TT_2D);
        timage3(&e, T + 9, QGPU_TT_2D, 0, 2, 2, 1, 0x1902, 0x1902, 0x1406, TEX_OFF, 0, 0);
        tparam(&e, T + 9, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T + 9, QGPU_TP_MAG_FILTER, 0x2600);
        tparam(&e, T + 9, QGPU_TP_COMPARE_MODE, QGPU_TC_COMPARE_R);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 1, 1, 0.5f, 0xFFFFFF);
        st = v10_draw(c, &e, T + 9, 6);
        tl = px(shmem, 16, 16); tr = px(shmem, 48, 16); bl = px(shmem, 16, 48); br = px(shmem, 48, 48);
        CHECK(st == QGPU_ST_OK && tl == 0 && tr == 0 && bl == 0xFFFFFF && br == 0xFFFFFF,
              "(k) comparaison LEQUAL, r=0,5 : %06x %06x / %06x %06x (st %u)", tl, tr, bl, br, st);
        e.off = e.start = CMD_OFF;
        tparam(&e, T + 9, QGPU_TP_COMPARE_FUNC, 0x0206);          /* GEQUAL */
        tparam(&e, T + 9, QGPU_TP_DEPTH_MODE, 0x1906);            /* ALPHA */
        st = v10_draw(c, &e, T + 9, 6);
        tl = pxa(shmem, 16, 16); bl = pxa(shmem, 16, 48);
        CHECK(st == QGPU_ST_OK && tl == 0xFFFFFFFF && bl == 0x00FFFFFF,
              "(k) GEQUAL, résultat en alpha : %08x / %08x (st %u)", tl, bl, st);
        e.off = e.start = CMD_OFF;
        tparam(&e, T + 9, QGPU_TP_COMPARE_MODE, QGPU_TC_NONE);
        tparam(&e, T + 9, QGPU_TP_DEPTH_MODE, 0x1909);            /* LUMINANCE */
        st = v10_draw(c, &e, T + 9, 6);
        tl = px(shmem, 16, 16); br = px(shmem, 48, 48);
        CHECK(st == QGPU_ST_OK && near_argb(tl, 0x333333, 1) && near_argb(br, 0xCCCCCC, 1),
              "(k) sans comparaison, D en luminance : %06x ≈ 333333, %06x ≈ cccccc (st %u)",
              tl, br, st);
        /* UNSIGNED_SHORT : 0xCCCC = 0,8 ≥ 0,5 */
        shmem[TEX_OFF] = 0xCC; shmem[TEX_OFF + 1] = 0xCC;
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 10, QGPU_TT_2D);
        timage3(&e, T + 10, QGPU_TT_2D, 0, 1, 1, 1, 0x1902, 0x1902, 0x1403, TEX_OFF, 0, 0);
        tparam(&e, T + 10, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T + 10, QGPU_TP_COMPARE_MODE, QGPU_TC_COMPARE_R);
        st = v10_draw(c, &e, T + 10, 6);
        CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0xFFFFFF,
              "(k) profondeur en UNSIGNED_SHORT, 0,5 ≤ 0,8 : %06x (st %u)", px(shmem, 32, 32), st);
    }

    /* (l) LOD (1.2, 1.4) : 4×4 rouge, 2×2 vert, 1×1 bleu, NEAREST_MIPMAP_NEAREST.
       Quad de 64 px : s de 0 à 16 → λ = 0, à 32 → λ = 1, à 64 → λ = 2. */
    {
        static const uint32_t red16[16] = {
            0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000,
            0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000,
            0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000 };
        static const uint32_t green4[4] = { 0xFF00FF00, 0xFF00FF00, 0xFF00FF00, 0xFF00FF00 };
        static const uint32_t blue1 = 0xFF0000FF;
        static const struct { uint32_t key, val; float smax; uint32_t want; const char *what; } lc[] = {
            { 0, 0, 16, 0xFF0000, "λ=0 → niveau 0" },
            { 0, 0, 32, 0x00FF00, "λ=1 → niveau 1" },
            { 0, 0, 64, 0x0000FF, "λ=2 → niveau 2" },
            { QGPU_TP_BASE_LEVEL, 1, 16, 0x00FF00, "BASE_LEVEL 1" },
            { QGPU_TP_MAX_LEVEL, 1, 64, 0x00FF00, "MAX_LEVEL 1 à λ=2" },
            { QGPU_TP_MIN_LOD, 0x40000000, 16, 0x0000FF, "MIN_LOD 2 à λ=0" },
            { QGPU_TP_MAX_LOD, 0x3ECCCCCD, 64, 0xFF0000, "MAX_LOD 0,4 à λ=2" },
            { QGPU_TP_LOD_BIAS, 0x3F800000, 16, 0x00FF00, "biais de texture +1 à λ=0" },
        };
        static const uint32_t reset[] = { 0, 0, 0, 0, 1000, 0xC47A0000, 0x447A0000, 0 };
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 11, QGPU_TT_2D);
        timage_argb(&e, shmem, T + 11, QGPU_TT_2D, 0, 4, 4, 1, red16, TEX_OFF);
        timage_argb(&e, shmem, T + 11, QGPU_TT_2D, 1, 2, 2, 1, green4, TEX_OFF + 64);
        timage_argb(&e, shmem, T + 11, QGPU_TT_2D, 2, 1, 1, 1, &blue1, TEX_OFF + 80);
        tparam(&e, T + 11, QGPU_TP_MIN_FILTER, 0x2700);           /* NEAREST_MIPMAP_NEAREST */
        tparam(&e, T + 11, QGPU_TP_MAG_FILTER, 0x2600);
        st = v10_exec(c, &e);
        for (i = 0; i < sizeof(lc) / sizeof(lc[0]); i++) {
            e.off = e.start = CMD_OFF;
            if (lc[i].key) {
                tparam(&e, T + 11, lc[i].key, lc[i].val);
            }
            v.off = v.start = VTX_OFF;
            quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, lc[i].smax, lc[i].smax, 0, 0xFFFFFF);
            st = v10_draw(c, &e, T + 11, 6);
            CHECK(st == QGPU_ST_OK && px(shmem, 20, 20) == lc[i].want &&
                  px(shmem, 45, 50) == lc[i].want,
                  "(l) %s : %06x (attendu %06x, st %u)", lc[i].what, px(shmem, 20, 20),
                  lc[i].want, st);
            if (lc[i].key) {
                e.off = e.start = CMD_OFF;
                tparam(&e, T + 11, lc[i].key, reset[i]);
                v10_exec(c, &e);
            }
        }
        /* biais d'UNITÉ (glTexEnv, 1.4), qui s'ajoute à celui de la texture */
        e.off = e.start = CMD_OFF;
        tparam(&e, T + 11, QGPU_TP_LOD_BIAS, 0x3F800000);
        state(&e, QGPU_SK_TEX_LOD_BIAS0, 0x3F800000);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 16, 16, 0, 0xFFFFFF);
        st = v10_draw(c, &e, T + 11, 6);
        CHECK(st == QGPU_ST_OK && px(shmem, 20, 20) == 0x0000FF,
              "(l) biais de texture +1 et d'unité +1 à λ=0 → niveau 2 : %06x (st %u)",
              px(shmem, 20, 20), st);
        e.off = e.start = CMD_OFF;
        tparam(&e, T + 11, QGPU_TP_LOD_BIAS, 0);
        state(&e, QGPU_SK_TEX_LOD_BIAS0, 0);
        v10_exec(c, &e);
    }

    /* (m) MIPMAPS AUTOMATIQUES (1.4), calculés par le cœur : base 4×4 en quatre
       blocs 2×2 [rouge, bleu ; bleu, rouge]. */
    {
        uint32_t base[16], y, x;
        for (y = 0; y < 4; y++) {
            for (x = 0; x < 4; x++) {
                base[y * 4 + x] = ((x < 2) == (y < 2)) ? 0xFFFF0000 : 0xFF0000FF;
            }
        }
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 12, QGPU_TT_2D);
        tparam(&e, T + 12, QGPU_TP_GENERATE_MIPMAP, 1);
        timage_argb(&e, shmem, T + 12, QGPU_TT_2D, 0, 4, 4, 1, base, TEX_OFF);
        tparam(&e, T + 12, QGPU_TP_MIN_FILTER, 0x2700);
        tparam(&e, T + 12, QGPU_TP_MAG_FILTER, 0x2600);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 64, 64, 0, 0xFFFFFF);
        st = v10_draw(c, &e, T + 12, 6);
        CHECK(st == QGPU_ST_OK && px(shmem, 20, 20) == 0x800080,
              "(m) mipmap généré, niveau 2 = moyenne : %06x (attendu 800080, st %u)",
              px(shmem, 20, 20), st);
        e.off = e.start = CMD_OFF;
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 32, 32, 0, 0xFFFFFF);
        st = v10_draw(c, &e, T + 12, 6);
        CHECK(st == QGPU_ST_OK && px(shmem, 10, 10) == 0xFF0000 && px(shmem, 11, 10) == 0x0000FF &&
              px(shmem, 10, 11) == 0x0000FF && px(shmem, 11, 11) == 0xFF0000,
              "(m) niveau 1 généré : %06x %06x / %06x %06x (st %u)", px(shmem, 10, 10),
              px(shmem, 11, 10), px(shmem, 10, 11), px(shmem, 11, 11), st);
        /* une SOUS-IMAGE du niveau de base régénère la chaîne */
        for (i = 0; i < 16; i++) {
            qgpu_st32(shmem + TEX_OFF + i * 4, 0xFF00FF00);
        }
        e.off = e.start = CMD_OFF;
        tsub(&e, T + 12, QGPU_TT_2D, 0, 0, 0, 0, 4, 4, 1, 0x80E1, 0x8367, TEX_OFF);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 64, 64, 0, 0xFFFFFF);
        st = v10_draw(c, &e, T + 12, 6);
        CHECK(st == QGPU_ST_OK && px(shmem, 20, 20) == 0x00FF00,
              "(m) sous-image du niveau de base → niveau 2 régénéré : %06x (st %u)",
              px(shmem, 20, 20), st);
    }

    /* (n) FORMATS DE L'APPLICATION, convertis par l'hôte : deux texels chacun,
       RGBA de base, REPLACE — le mot relu est le texel. */
    {
        static const struct {
            uint32_t fmt, type; uint8_t b[8]; uint32_t want[2]; const char *name;
        } fc[] = {
            { 0x1908, 0x1401, { 10, 20, 30, 40, 50, 60, 70, 80 }, { 0x280A141E, 0x50323C46 }, "RGBA octets" },
            { 0x1907, 0x1401, { 10, 20, 30, 50, 60, 70 }, { 0xFF0A141E, 0xFF323C46 }, "RGB octets" },
            { 0x80E1, 0x1401, { 30, 20, 10, 40, 70, 60, 50, 80 }, { 0x280A141E, 0x50323C46 }, "BGRA octets" },
            { 0x80E0, 0x1401, { 30, 20, 10, 70, 60, 50 }, { 0xFF0A141E, 0xFF323C46 }, "BGR octets" },
            { 0x1909, 0x1401, { 10, 200 }, { 0xFF0A0A0A, 0xFFC8C8C8 }, "LUMINANCE" },
            { 0x190A, 0x1401, { 10, 40, 200, 80 }, { 0x280A0A0A, 0x50C8C8C8 }, "LUMINANCE_ALPHA" },
            { 0x1906, 0x1401, { 40, 80 }, { 0x28000000, 0x50000000 }, "ALPHA" },
            { 0x1903, 0x1401, { 10, 200 }, { 0xFF0A0000, 0xFFC80000 }, "RED" },
            { 0x1908, 0x8035, { 10, 20, 30, 40, 50, 60, 70, 80 }, { 0x280A141E, 0x50323C46 }, "RGBA 8888" },
            { 0x80E1, 0x8035, { 30, 20, 10, 40, 70, 60, 50, 80 }, { 0x280A141E, 0x50323C46 }, "BGRA 8888" },
            { 0x1908, 0x8367, { 40, 30, 20, 10, 80, 70, 60, 50 }, { 0x280A141E, 0x50323C46 }, "RGBA 8888_REV" },
            { 0x80E1, 0x8367, { 40, 10, 20, 30, 80, 50, 60, 70 }, { 0x280A141E, 0x50323C46 }, "BGRA 8888_REV" },
            { 0x1907, 0x8363, { 0x84, 0x08, 0xF8, 0x00 }, { 0xFF848242, 0xFFFF0000 }, "RGB 565" },
            { 0x1907, 0x8364, { 0x44, 0x10, 0x00, 0x1F }, { 0xFF848242, 0xFFFF0000 }, "RGB 565_REV" },
            { 0x1908, 0x8033, { 0x12, 0x34, 0xF0, 0x0F }, { 0x44112233, 0xFFFF0000 }, "RGBA 4444" },
            { 0x80E1, 0x8365, { 0x41, 0x23, 0xFF, 0x00 }, { 0x44112233, 0xFFFF0000 }, "BGRA 4444_REV" },
            { 0x1908, 0x8034, { 0xFC, 0x03, 0xF8, 0x00 }, { 0xFFFF8408, 0x00FF0000 }, "RGBA 5551" },
            { 0x80E1, 0x8366, { 0xFE, 0x01, 0x7C, 0x00 }, { 0xFFFF8408, 0x00FF0000 }, "BGRA 1555_REV" },
            /* H2 : les quatre couples CROISÉS, acceptés par tex_src depuis la
               v14 et émis par le plugin, que les `case` 16 bits décodaient
               sans regarder le format — R et B échangés. Chacun est le MIROIR
               exact de la ligne droite ci-dessus : mêmes texels attendus, mots
               réordonnés. Le second texel est un rouge pur, qui sortait bleu. */
            { 0x80E1, 0x8033, { 0x32, 0x14, 0x00, 0xFF }, { 0x44112233, 0xFFFF0000 }, "BGRA 4444" },
            { 0x1908, 0x8365, { 0x43, 0x21, 0xF0, 0x0F }, { 0x44112233, 0xFFFF0000 }, "RGBA 4444_REV" },
            { 0x80E1, 0x8034, { 0x0C, 0x3F, 0x00, 0x3E }, { 0xFFFF8408, 0x00FF0000 }, "BGRA 5551" },
            { 0x1908, 0x8366, { 0x86, 0x1F, 0x00, 0x1F }, { 0xFFFF8408, 0x00FF0000 }, "RGBA 1555_REV" },
        };
        for (i = 0; i < sizeof(fc) / sizeof(fc[0]); i++) {
            memcpy(shmem + TEX_OFF, fc[i].b, 8);
            e.off = e.start = CMD_OFF;
            tcreate3(&e, T + 20 + i, QGPU_TT_2D);
            timage3(&e, T + 20 + i, QGPU_TT_2D, 0, 2, 1, 1, 0x1908, fc[i].fmt, fc[i].type,
                    TEX_OFF, 0, 0);
            tparam(&e, T + 20 + i, QGPU_TP_MIN_FILTER, 0x2600);
            tparam(&e, T + 20 + i, QGPU_TP_MAG_FILTER, 0x2600);
            v.off = v.start = VTX_OFF;
            quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 1, 1, 0, 0xFFFFFF);
            st = v10_draw(c, &e, T + 20 + i, 6);
            CHECK(st == QGPU_ST_OK && pxa(shmem, 16, 32) == fc[i].want[0] &&
                  pxa(shmem, 48, 32) == fc[i].want[1],
                  "(n) %-15s : %08x %08x (attendu %08x %08x, st %u)", fc[i].name,
                  pxa(shmem, 16, 32), pxa(shmem, 48, 32), fc[i].want[0], fc[i].want[1], st);
        }
        /* H1 : GL_ALPHA en FORMAT DE BASE. Le cœur le promouvait en RGBA, si
           bien que le texel blanchi passait en couleur : REPLACE rendait du
           blanc au lieu de la couleur primaire (polices et HUD blancs). La
           table 3.22 dit Cv = Cf et Av = At : la couleur du sommet survit,
           seul l'alpha vient de la texture. */
        {
            uint32_t want = 0x80FF8000u;
            shmem[TEX_OFF] = 0x80;
            e.off = e.start = CMD_OFF;
            tcreate3(&e, T + 45, QGPU_TT_2D);
            timage3(&e, T + 45, QGPU_TT_2D, 0, 1, 1, 1, 0x1906, 0x1906, 0x1401,
                    TEX_OFF, 0, 0);
            tparam(&e, T + 45, QGPU_TP_MIN_FILTER, 0x2600);
            tparam(&e, T + 45, QGPU_TP_MAG_FILTER, 0x2600);
            v.off = v.start = VTX_OFF;
            quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 1, 1, 0, 0xFF8000);
            st = v10_draw(c, &e, T + 45, 6);
            CHECK(st == QGPU_ST_OK && pxa(shmem, 32, 32) == want,
                  "(n) ALPHA en format de base, REPLACE : %08x (attendu %08x, st %u)",
                  pxa(shmem, 32, 32), want, st);
        }

        /* pas de ligne (alignement) et pas de tranche (3D) */
        {
            static const uint8_t rows[16] = { 10, 20, 30, 50, 60, 70, 0xEE, 0xEE,
                                              90, 100, 110, 130, 140, 150, 0xEE, 0xEE };
            memcpy(shmem + TEX_OFF, rows, 16);
            e.off = e.start = CMD_OFF;
            tcreate3(&e, T + 43, QGPU_TT_2D);
            timage3(&e, T + 43, QGPU_TT_2D, 0, 2, 2, 1, 0x1907, 0x1907, 0x1401, TEX_OFF, 8, 0);
            tparam(&e, T + 43, QGPU_TP_MIN_FILTER, 0x2600);
            tparam(&e, T + 43, QGPU_TP_MAG_FILTER, 0x2600);
            v.off = v.start = VTX_OFF;
            quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 1, 1, 0, 0xFFFFFF);
            st = v10_draw(c, &e, T + 43, 6);
            CHECK(st == QGPU_ST_OK && px(shmem, 16, 16) == 0x0A141E && px(shmem, 48, 16) == 0x323C46 &&
                  px(shmem, 16, 48) == 0x5A646E && px(shmem, 48, 48) == 0x828C96,
                  "(n) RGB avec 8 octets par ligne : %06x %06x / %06x %06x (st %u)",
                  px(shmem, 16, 16), px(shmem, 48, 16), px(shmem, 16, 48), px(shmem, 48, 48), st);
            qgpu_st32(shmem + TEX_OFF, 0xFFFF0000);
            qgpu_st32(shmem + TEX_OFF + 4, 0xEEEEEEEE);
            qgpu_st32(shmem + TEX_OFF + 8, 0xFF00FF00);
            e.off = e.start = CMD_OFF;
            tcreate3(&e, T + 44, QGPU_TT_3D);
            timage3(&e, T + 44, QGPU_TT_3D, 0, 1, 1, 2, 0x1908, 0x80E1, 0x8367, TEX_OFF, 0, 8);
            tparam(&e, T + 44, QGPU_TP_MIN_FILTER, 0x2600);
            tparam(&e, T + 44, QGPU_TP_MAG_FILTER, 0x2600);
            v.off = v.start = VTX_OFF;
            quad_str(&v, 0, 0, (float)W, 32, 0, 0, 1, 1, 0.25f, 0xFFFFFF);
            quad_str(&v, 0, 32, (float)W, (float)H, 0, 0, 1, 1, 0.75f, 0xFFFFFF);
            st = v10_draw(c, &e, T + 44, 12);
            CHECK(st == QGPU_ST_OK && px(shmem, 32, 16) == 0xFF0000 && px(shmem, 32, 48) == 0x00FF00,
                  "(n) 3D avec 8 octets par tranche : %06x %06x (st %u)",
                  px(shmem, 32, 16), px(shmem, 32, 48), st);
        }
    }

    /* (o) S3TC, décompressé par le cœur. Un bloc 4×4, index 0,1,2,3 sur chaque
       ligne : les quatre couleurs du bloc, colonne par colonne. */
    {
        static const struct { uint32_t fmt, bfmt; uint8_t b[16]; uint32_t want[4]; const char *name; } dc[] = {
            { QGPU_TF_DXT1_RGB, 0x1907,
              { 0x00, 0xF8, 0x1F, 0x00, 0xE4, 0xE4, 0xE4, 0xE4 },
              { 0xFFFF0000, 0xFF0000FF, 0xFFAA0055, 0xFF5500AA }, "DXT1 RGB, 4 couleurs" },
            { QGPU_TF_DXT1_RGBA, 0x1908,
              { 0x1F, 0x00, 0x00, 0xF8, 0xE4, 0xE4, 0xE4, 0xE4 },
              { 0xFF0000FF, 0xFFFF0000, 0xFF800080, 0x00000000 }, "DXT1 RGBA, 3 couleurs" },
            { QGPU_TF_DXT3, 0x1908,
              { 0x8F, 0x04, 0x8F, 0x04, 0x8F, 0x04, 0x8F, 0x04,
                0x00, 0xF8, 0x1F, 0x00, 0xE4, 0xE4, 0xE4, 0xE4 },
              { 0xFFFF0000, 0x880000FF, 0x44AA0055, 0x005500AA }, "DXT3" },
            { QGPU_TF_DXT5, 0x1908,
              { 0xFF, 0x00, 0x88, 0x8E, 0xE8, 0x88, 0x8E, 0xE8,
                0x00, 0xF8, 0x1F, 0x00, 0xE4, 0xE4, 0xE4, 0xE4 },
              { 0xFFFF0000, 0x000000FF, 0xDBAA0055, 0x245500AA }, "DXT5" },
        };
        for (i = 0; i < sizeof(dc) / sizeof(dc[0]); i++) {
            bool ok;
            memcpy(shmem + TEX_OFF, dc[i].b, 16);
            e.off = e.start = CMD_OFF;
            tcreate3(&e, T + 50 + i, QGPU_TT_2D);
            timage3(&e, T + 50 + i, QGPU_TT_2D, 0, 4, 4, 1, dc[i].bfmt, dc[i].fmt, 0,
                    TEX_OFF, 0, 0);
            tparam(&e, T + 50 + i, QGPU_TP_MIN_FILTER, 0x2600);
            tparam(&e, T + 50 + i, QGPU_TP_MAG_FILTER, 0x2600);
            v.off = v.start = VTX_OFF;
            quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 1, 1, 0, 0xFFFFFF);
            st = v10_draw(c, &e, T + 50 + i, 6);
            ok = true;
            for (k = 0; k < 4; k++) {
                ok = ok && pxa(shmem, 8 + 16 * k, 40) == dc[i].want[k];
            }
            CHECK(st == QGPU_ST_OK && ok, "(o) %s : %08x %08x %08x %08x (st %u)", dc[i].name,
                  pxa(shmem, 8, 40), pxa(shmem, 24, 40), pxa(shmem, 40, 40), pxa(shmem, 56, 40), st);
        }
    }

    /* (p) NIVEAU SANS DONNÉES puis SOUS-IMAGE : noir transparent, puis la
       moitié droite en vert. */
    {
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 60, QGPU_TT_2D);
        timage3(&e, T + 60, QGPU_TT_2D, 0, 4, 4, 1, 0x1908, 0x80E1, 0x8367,
                (uint32_t)QGPU_TEX_NO_DATA, 0, 0);
        tparam(&e, T + 60, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T + 60, QGPU_TP_MAG_FILTER, 0x2600);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 1, 1, 0, 0xFFFFFF);
        st = v10_draw(c, &e, T + 60, 6);
        CHECK(st == QGPU_ST_OK && pxa(shmem, 16, 16) == 0 && pxa(shmem, 48, 48) == 0,
              "(p) niveau défini sans données : %08x %08x (st %u)",
              pxa(shmem, 16, 16), pxa(shmem, 48, 48), st);
        for (i = 0; i < 8; i++) {
            qgpu_st32(shmem + TEX_OFF + i * 4, 0xFF00FF00);
        }
        e.off = e.start = CMD_OFF;
        tsub(&e, T + 60, QGPU_TT_2D, 0, 2, 0, 0, 2, 4, 1, 0x80E1, 0x8367, TEX_OFF);
        st = v10_draw(c, &e, T + 60, 6);
        CHECK(st == QGPU_ST_OK && pxa(shmem, 16, 16) == 0 && pxa(shmem, 48, 16) == 0xFF00FF00 &&
              pxa(shmem, 48, 56) == 0xFF00FF00,
              "(p) sous-image 2×4 en (2,0) : %08x | %08x %08x (st %u)",
              pxa(shmem, 16, 16), pxa(shmem, 48, 16), pxa(shmem, 48, 56), st);
    }

    /* (q) CHEMIN BRUT (v7) : la même texture 3D et la même carte de cube,
       sommets bruts ; le cube par GL_NORMAL_MAP, la normale (−1, 0, 0) → face −X. */
    {
        float m[16], mv[16];
        static const float z4[4] = { 0, 0, 0, 0 };
        e.off = e.start = CMD_OFF;
        mat_ortho_px(m);
        mat_identity(mv);
        set_matrix(&e, QGPU_MTX_PROJECTION, m);
        set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
        state(&e, QGPU_SK_TEX_BIND, T);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        v.off = v.start = VTX_OFF;
        {
            static const float q[6][2] = { { 0, 0 }, { 64, 0 }, { 64, 64 }, { 0, 0 }, { 64, 64 }, { 0, 64 } };
            for (i = 0; i < 6; i++) {
                emitf(&v, q[i][0]); emitf(&v, q[i][1]);
                emitf(&v, 0.5f); emitf(&v, 0.5f); emitf(&v, 0.625f); emitf(&v, 1.0f);
            }
        }
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, VF_P2 | QGPU_VF_TEX(0), 6, QGPU_IDX_NONE, 0);
        readback_cmd(&e, V10_SURF);
        st = v10_exec(c, &e);
        CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0x0000FF,
              "(q) chemin brut, 3D, r = 0,625 → tranche 2 : %06x (st %u)", px(shmem, 32, 32), st);
        e.off = e.start = CMD_OFF;
        for (k = 0; k < 3; k++) {
            set_texgen(&e, 0, k, 1, QGPU_TG_NORMAL_MAP, z4, z4);
        }
        state(&e, QGPU_SK_TEX_BIND, T + 1);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        v.off = v.start = VTX_OFF;
        {
            static const float q[6][2] = { { 0, 0 }, { 64, 0 }, { 64, 64 }, { 0, 0 }, { 64, 64 }, { 0, 64 } };
            for (i = 0; i < 6; i++) {
                emitf(&v, q[i][0]); emitf(&v, q[i][1]); emitf(&v, 0.0f);
                emitf(&v, -1.0f); emitf(&v, 0.0f); emitf(&v, 0.0f);
            }
        }
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, VF_P3 | QGPU_VF_NORMAL, 6, QGPU_IDX_NONE, 0);
        readback_cmd(&e, V10_SURF);
        st = v10_exec(c, &e);
        CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0x00FF00,
              "(q) chemin brut, cube par GL_NORMAL_MAP, normale −X : %06x (st %u)",
              px(shmem, 32, 32), st);
        e.off = e.start = CMD_OFF;
        for (k = 0; k < 3; k++) {
            set_texgen(&e, 0, k, 0, QGPU_TG_EYE_LINEAR, z4, z4);
        }
        v10_exec(c, &e);
    }

    /* (u) CHEMIN BRUT et PROFONDEUR (1.4) : la texture de (k) — 2×2
       [0,2 0,4 ; 0,6 0,8] — dessinée par DRAW_RAW, r = 0,5 dans le sommet. */
    {
        static const struct { float s, t; uint32_t cmp; uint32_t want; const char *what; } dc[] = {
            { 0.25f, 0.25f, QGPU_TC_NONE,      0x333333, "D = 0,2 en luminance" },
            { 0.75f, 0.75f, QGPU_TC_NONE,      0xCCCCCC, "D = 0,8 en luminance" },
            { 0.25f, 0.25f, QGPU_TC_COMPARE_R, 0x000000, "LEQUAL 0,5 ≤ 0,2 → 0" },
            { 0.25f, 0.75f, QGPU_TC_COMPARE_R, 0xFFFFFF, "LEQUAL 0,5 ≤ 0,6 → 1" },
        };
        static const float q[6][2] = { { 0, 0 }, { 64, 0 }, { 64, 64 }, { 0, 0 }, { 64, 64 }, { 0, 64 } };
        for (k = 0; k < (int)(sizeof(dc) / sizeof(dc[0])); k++) {
            uint32_t got;
            e.off = e.start = CMD_OFF;
            tparam(&e, T + 9, QGPU_TP_COMPARE_MODE, dc[k].cmp);
            tparam(&e, T + 9, QGPU_TP_COMPARE_FUNC, 0x0203);
            tparam(&e, T + 9, QGPU_TP_DEPTH_MODE, 0x1909);
            state(&e, QGPU_SK_TEX_BIND, T + 9);
            state(&e, QGPU_SK_UNIT(0) + QGPU_SK_U_ENV_MODE, 0x1E01);   /* REPLACE */
            clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
            v.off = v.start = VTX_OFF;
            for (i = 0; i < 6; i++) {
                emitf(&v, q[i][0]); emitf(&v, q[i][1]);
                emitf(&v, dc[k].s); emitf(&v, dc[k].t); emitf(&v, 0.5f); emitf(&v, 1.0f);
            }
            draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, VF_P2 | QGPU_VF_TEX(0), 6, QGPU_IDX_NONE, 0);
            readback_cmd(&e, V10_SURF);
            st = v10_exec(c, &e);
            got = px(shmem, 32, 32);
            CHECK(st == QGPU_ST_OK && near_argb(got, dc[k].want, 1),
                  "(u) chemin brut, profondeur, %s : %06x (st %u)", dc[k].what, got, st);
        }
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_UNIT(0) + QGPU_SK_U_ENV_MODE, 0x2100);       /* MODULATE */
        tparam(&e, T + 9, QGPU_TP_COMPARE_MODE, QGPU_TC_NONE);
        v10_exec(c, &e);
    }

    /* (s) COULEUR SECONDAIRE (1.4), chemin brut : primaire (0, 0,4, 0),
       secondaire (0,4, 0, 0). QGPU_CSUM_FORMAT (initial) garde la règle v7–v9. */
    {
        static const float q[6][2] = { { 0, 0 }, { 64, 0 }, { 64, 64 }, { 0, 0 }, { 64, 64 }, { 0, 64 } };
        static const struct { uint32_t cs; bool sec_in_fmt; uint32_t want; const char *what; } sc[] = {
            { QGPU_CSUM_FORMAT, true,  0x666600, "initiale, secondaire dans le format → ajoutée (v7–v9)" },
            { QGPU_CSUM_OFF,    true,  0x006600, "coupée, secondaire dans le format → ignorée" },
            { QGPU_CSUM_ON,     false, 0x666600, "allumée, valeur courante → ajoutée" },
            { QGPU_CSUM_FORMAT, false, 0x006600, "initiale, hors du format → ignorée (v7–v9)" },
        };
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_TEXTURE, 0);
        set_current(&e, QGPU_CUR_SEC_COLOR, 0.4f, 0.0f, 0.0f, 0.0f);
        v10_exec(c, &e);
        for (i = 0; i < sizeof(sc) / sizeof(sc[0]); i++) {
            uint32_t fmt = VF_P2 | QGPU_VF_COLOR | (sc[i].sec_in_fmt ? QGPU_VF_SEC_COLOR : 0);
            v.off = v.start = VTX_OFF;
            for (k = 0; k < 6; k++) {
                emitf(&v, q[k][0]); emitf(&v, q[k][1]);
                emitf(&v, 0.0f); emitf(&v, 0.4f); emitf(&v, 0.0f); emitf(&v, 1.0f);
                if (sc[i].sec_in_fmt) {
                    emitf(&v, 0.4f); emitf(&v, 0.0f); emitf(&v, 0.0f);
                }
            }
            e.off = e.start = CMD_OFF;
            state(&e, QGPU_SK_COLOR_SUM, sc[i].cs);
            clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
            draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, fmt, 6, QGPU_IDX_NONE, 0);
            readback_cmd(&e, V10_SURF);
            st = v10_exec(c, &e);
            CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == sc[i].want,
                  "(s) GL_COLOR_SUM %s : %06x (attendu %06x, st %u)", sc[i].what,
                  px(shmem, 32, 32), sc[i].want, st);
        }
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_COLOR_SUM, QGPU_CSUM_FORMAT);
        set_current(&e, QGPU_CUR_SEC_COLOR, 0.0f, 0.0f, 0.0f, 0.0f);
        v10_exec(c, &e);
    }

    /* (t) PARAMÈTRES DE POINT (1.4), chemin brut. Trois points à 20, 40 et 60
       de l'œil (modèle-vue identité : d = |(x, y)|), taille 8, c = 1/400 :
       tailles dérivées 8, 4 et 2,67. Chaque pixel testé est à plus d'un
       demi-pixel du bord de son carré : aucune règle de couverture ne décide. */
    {
        static const float pt[3][2] = { { 12, 16 }, { 24, 32 }, { 36, 48 } };
        uint32_t in1, out1, in2, out2, mx1, mn3;
        v.off = v.start = VTX_OFF;
        for (k = 0; k < 3; k++) {
            emitf(&v, pt[k][0]); emitf(&v, pt[k][1]);
        }
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_POINT_SIZE, 0x41000000);            /* 8 */
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_POINTS, 3, VF_P2, 3, QGPU_IDX_NONE, 0);
        readback_cmd(&e, V10_SURF);
        st = v10_exec(c, &e);
        CHECK(st == QGPU_ST_OK && px(shmem, 27, 32) == 0xFFFFFF && px(shmem, 38, 48) == 0xFFFFFF,
              "(t) sans atténuation : taille 8 partout : %06x %06x (st %u)",
              px(shmem, 27, 32), px(shmem, 38, 48), st);

        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_POINT_ATT_CONST, 0);
        state(&e, QGPU_SK_POINT_ATT_QUAD, qgpu_f2u(1.0f / 400.0f));
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_POINTS, 3, VF_P2, 3, QGPU_IDX_NONE, 0);
        readback_cmd(&e, V10_SURF);
        st = v10_exec(c, &e);
        in1 = px(shmem, 14, 18); out1 = px(shmem, 17, 16);
        in2 = px(shmem, 25, 33); out2 = px(shmem, 27, 32);
        CHECK(st == QGPU_ST_OK && in1 == 0xFFFFFF && out1 == 0 && in2 == 0xFFFFFF && out2 == 0,
              "(t) atténuation c·d² : d=20 → 8 (%06x dedans, %06x dehors), d=40 → 4 "
              "(%06x dedans, %06x dehors) (st %u)", in1, out1, in2, out2, st);

        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_POINT_SIZE_MAX, 0x40C00000);        /* 6 */
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_POINTS, 3, VF_P2, 3, QGPU_IDX_NONE, 0);
        readback_cmd(&e, V10_SURF);
        st = v10_exec(c, &e);
        mx1 = px(shmem, 15, 16);
        CHECK(st == QGPU_ST_OK && mx1 == 0 && px(shmem, 14, 16) == 0xFFFFFF,
              "(t) POINT_SIZE_MAX 6 : d=20 borné à 6 : %06x dehors, %06x dedans (st %u)",
              mx1, px(shmem, 14, 16), st);

        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_POINT_SIZE_MAX, 0x42800000);
        state(&e, QGPU_SK_POINT_SIZE_MIN, 0x40C00000);        /* 6 */
        state(&e, QGPU_SK_POINT_FADE, 0x42000000);            /* 32 : sans effet */
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_POINTS, 3, VF_P2, 3, QGPU_IDX_NONE, 0);
        readback_cmd(&e, V10_SURF);
        st = v10_exec(c, &e);
        mn3 = px(shmem, 38, 48);
        CHECK(st == QGPU_ST_OK && mn3 == 0xFFFFFF && pxa(shmem, 25, 33) == 0xFFFFFFFF,
              "(t) POINT_SIZE_MIN 6 : d=60 porté à 6 (%06x) ; seuil de fondu sans effet "
              "(%08x) (st %u)", mn3, pxa(shmem, 25, 33), st);

        /* mode de polygone GL_POINT : mêmes tailles dérivées, sommet par sommet */
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_POINT_SIZE_MIN, 0);
        state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_POINT);
        state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_POINT);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2, 3, QGPU_IDX_NONE, 0);
        readback_cmd(&e, V10_SURF);
        st = v10_exec(c, &e);
        CHECK(st == QGPU_ST_OK && px(shmem, 25, 33) == 0xFFFFFF && px(shmem, 27, 32) == 0 &&
              px(shmem, 14, 18) == 0xFFFFFF,
              "(t) polygone en GL_POINT : d=40 → 4 (%06x dedans, %06x dehors) (st %u)",
              px(shmem, 25, 33), px(shmem, 27, 32), st);

        /* les anciens opcodes n'en voient rien : DRAW_POINTS reste à 8 */
        v.off = v.start = VTX_OFF;
        vertex(&v, 24, 32, 1, 1, 1);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_POLYGON_MODE_FRONT, QGPU_POLY_FILL);
        state(&e, QGPU_SK_POLYGON_MODE_BACK, QGPU_POLY_FILL);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_POINTS, QGPU_LEN_DRAW)); emit(&e, 1); emit(&e, VTX_OFF);
        readback_cmd(&e, V10_SURF);
        st = v10_exec(c, &e);
        CHECK(st == QGPU_ST_OK && px(shmem, 27, 32) == 0xFFFFFF,
              "(t) DRAW_POINTS (v4) ignore l'atténuation : taille 8 : %06x (st %u)",
              px(shmem, 27, 32), st);

        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_POINT_ATT_CONST, 0x3F800000);
        state(&e, QGPU_SK_POINT_ATT_QUAD, 0);
        state(&e, QGPU_SK_POINT_FADE, 0x3F800000);
        state(&e, QGPU_SK_POINT_SIZE, 0x3F800000);
        state(&e, QGPU_SK_TEXTURE, 1);
        v10_exec(c, &e);
    }

    /* (r) REFUS : chacun doit rendre le bon statut sans rien casser. */
    {
        static const struct { uint32_t want; const char *what; } er[] = {
            { QGPU_ST_BAD_ARG, "TEX_CREATE3, cible inconnue" },
            { QGPU_ST_BAD_ARG, "image 3D sur une texture 2D" },
            { QGPU_ST_BAD_ARG, "face de cube non carrée" },
            { QGPU_ST_BAD_ARG, "3D au-delà de QGPU_MAX_TEX_3D_DIM" },
            { QGPU_ST_BAD_ARG, "couple (format, type) inconnu" },
            { QGPU_ST_BAD_ARG, "données de profondeur, base RGBA" },
            { QGPU_ST_BAD_ARG, "S3TC sur une texture 3D" },
            { QGPU_ST_BAD_ARG, "pas de ligne plus court qu'une ligne" },
            { QGPU_ST_OOB,     "données hors de la fenêtre" },
            { QGPU_ST_BAD_ARG, "sous-image hors du niveau" },
            { QGPU_ST_BAD_ARG, "sous-image d'un niveau non défini" },
            { QGPU_ST_BAD_ARG, "sous-image S3TC non alignée" },
            { QGPU_ST_BAD_ARG, "TEX_IMAGE (v3) sur une texture 3D" },
            { QGPU_ST_BAD_ARG, "WRAP_S inconnu" },
            { QGPU_ST_BAD_ARG, "biais de LOD de 17" },
            { QGPU_ST_BAD_ARG, "mode de comparaison inconnu" },
            { QGPU_ST_BAD_ARG, "biais d'unité NaN (SET_STATE)" },
            { QGPU_ST_BAD_ARG, "profondeur sur une texture 3D" },
            { QGPU_ST_BAD_ARG, "COLOR_SUM = 3" },
            { QGPU_ST_BAD_ARG, "POINT_SIZE_MAX = 0" },
        };
        uint32_t n = sizeof(er) / sizeof(er[0]), got[20];
        bool ok = true;
        for (i = 0; i < n; i++) {
            e.off = e.start = CMD_OFF;
            switch (i) {
            case 0: tcreate3(&e, T + 70, 0x1234); break;
            case 1: timage3(&e, T + 7, QGPU_TT_3D, 0, 2, 1, 1, 0x1908, 0x80E1, 0x8367, TEX_OFF, 0, 0); break;
            case 2: timage3(&e, T + 1, QGPU_TT_CUBE_FACE(0), 0, 2, 1, 1, 0x1908, 0x80E1, 0x8367, TEX_OFF, 0, 0); break;
            case 3: timage3(&e, T, QGPU_TT_3D, 0, 512, 1, 1, 0x1908, 0x80E1, 0x8367, (uint32_t)QGPU_TEX_NO_DATA, 0, 0); break;
            case 4: timage3(&e, T + 7, QGPU_TT_2D, 0, 2, 1, 1, 0x1908, 0x1908, 0x8363, TEX_OFF, 0, 0); break;
            case 5: timage3(&e, T + 7, QGPU_TT_2D, 0, 2, 1, 1, 0x1908, 0x1902, 0x1406, TEX_OFF, 0, 0); break;
            case 6: timage3(&e, T, QGPU_TT_3D, 0, 4, 4, 1, 0x1908, QGPU_TF_DXT5, 0, TEX_OFF, 0, 0); break;
            case 7: timage3(&e, T + 7, QGPU_TT_2D, 0, 2, 1, 1, 0x1908, 0x1908, 0x1401, TEX_OFF, 4, 0); break;
            case 8: timage3(&e, T + 7, QGPU_TT_2D, 0, 2, 1, 1, 0x1908, 0x1908, 0x1401, SHMEM_SIZE - 4, 0, 0); break;
            case 9: tsub(&e, T + 60, QGPU_TT_2D, 0, 3, 0, 0, 2, 1, 1, 0x80E1, 0x8367, TEX_OFF); break;
            case 10: tsub(&e, T + 60, QGPU_TT_2D, 1, 0, 0, 0, 1, 1, 1, 0x80E1, 0x8367, TEX_OFF); break;
            case 11: tsub(&e, T + 50, QGPU_TT_2D, 0, 1, 0, 0, 1, 1, 1, QGPU_TF_DXT1_RGB, 0, TEX_OFF); break;
            case 12:
                emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
                emit(&e, T); emit(&e, 0); emit(&e, 1); emit(&e, 1); emit(&e, 0x1908); emit(&e, TEX_OFF);
                break;
            case 13: tparam(&e, T + 7, QGPU_TP_WRAP_S, 0x1234); break;
            case 14: tparam(&e, T + 7, QGPU_TP_LOD_BIAS, 0x41880000); break;
            case 15: tparam(&e, T + 9, QGPU_TP_COMPARE_MODE, 0x884D); break;
            case 16: state(&e, QGPU_SK_TEX_LOD_BIAS0 + 1, 0x7FC00000); break;
            case 17: timage3(&e, T, QGPU_TT_3D, 0, 1, 1, 1, 0x1902, 0x1902, 0x1406, TEX_OFF, 0, 0); break;
            case 18: state(&e, QGPU_SK_COLOR_SUM, 3); break;
            default: state(&e, QGPU_SK_POINT_SIZE_MAX, 0); break;
            }
            got[i] = v10_exec(c, &e);
            if (got[i] != er[i].want) {
                ok = false;
                printf("       refus « %s » : st %u, attendu %u\n", er[i].what, got[i], er[i].want);
            }
        }
        CHECK(ok, "(r) %u refus v10, chacun avec son statut", n);
        /* et le cœur est toujours là : la texture 3D rend encore sa tranche */
        v.off = v.start = VTX_OFF;
        e.off = e.start = CMD_OFF;
        quad_str(&v, 0, 0, (float)W, (float)H, 0, 0, 1, 1, 0.375f, 0xFFFFFF);
        st = v10_draw(c, &e, T, 6);
        CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0x00FF00,
              "(r) après les refus, la texture 3D rend toujours : %06x (st %u)",
              px(shmem, 32, 32), st);
    }

    /* (o) glDrawPixels tel que le plugin l'émet : RGB octets, largeur IMPAIRE
       (13), lignes de 40 octets (39 utiles, arrondi à 4), quad de 13×5 pixels
       au pixel près, NEAREST. Vu en VM (scène drawpack, 22/09) : lignes
       brouillées (38/0/0/24/1 pixels par couleur au lieu de 13 chacune). Chaque
       ligne de l'image doit ressortir avec SA couleur, sur les deux backends. */
    {
        static const uint8_t rowc[5][3] = {
            { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 0 }, { 0, 255, 255 } };
        uint32_t x, y, bad = 0, first = 0;
        memset(shmem + TEX_OFF, 0xA5, 40 * 5);
        for (y = 0; y < 5; y++)
            for (x = 0; x < 13; x++)
                memcpy(shmem + TEX_OFF + y * 40 + x * 3, rowc[y], 3);
        e.off = e.start = CMD_OFF;
        tcreate3(&e, T + 91, QGPU_TT_2D);
        timage3(&e, T + 91, QGPU_TT_2D, 0, 13, 5, 1, 0x1907, 0x1907, 0x1401, TEX_OFF, 40, 0);
        tparam(&e, T + 91, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, T + 91, QGPU_TP_MAG_FILTER, 0x2600);
        tparam(&e, T + 91, QGPU_TP_WRAP_S, 0x812F);
        tparam(&e, T + 91, QGPU_TP_WRAP_T, 0x812F);
        v.off = v.start = VTX_OFF;
        quad_str(&v, 10, 20, 23, 25, 0, 0, 1, 1, 0, 0xFFFFFF);
        st = v10_draw(c, &e, T + 91, 6);
        for (y = 0; y < 5; y++)
            for (x = 0; x < 13; x++) {
                uint32_t want = ((uint32_t)rowc[y][0] << 16) | ((uint32_t)rowc[y][1] << 8) | rowc[y][2];
                uint32_t got = px(shmem, 10 + x, 20 + y);
                if (got != want) { if (!bad) first = (y << 16) | (x << 8) | 0; bad++; if (!((bad - 1) & 0xFFFF)) first = got | (y << 24); }
            }
        CHECK(st == QGPU_ST_OK && bad == 0,
              "(o) DrawPixels RGB 13×5, 40 octets/ligne : %u pixel(s) faux (premier %08x, st %u pc %u)",
              bad, first, st, c->status_pc);
    }

    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_TEXTURE, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_DESTROY, QGPU_LEN_TEX)); emit(&e, T + 91);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_DESTROY, QGPU_LEN_CTX)); emit(&e, V10_CTX);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_DESTROY, QGPU_LEN_SURF)); emit(&e, V10_SURF);
    st = v10_exec(c, &e);
    CHECK(st == QGPU_ST_OK, "v10 : surface et contexte rendus (st %u)", st);

}

/* ══════ v11 : couleur secondaire sur le chemin hérité ══════ */

static void vtx_sec(Emit *v, float x, float y, float f, float pr, float sr, float sg,
                    float sb, int nunits)
{
    emitf(v, x); emitf(v, y); emitf(v, 0.0f); emitf(v, f);
    emitf(v, pr); emitf(v, pr); emitf(v, pr); emitf(v, 1.0f);
    if (nunits) {
        emitf(v, 0.5f); emitf(v, 0.5f); emitf(v, 0.0f); emitf(v, 1.0f);
    }
    emitf(v, sr); emitf(v, sg); emitf(v, sb);
}

static void quad_sec(Emit *v, float f, float pr, float sr, float sg, float sb, int nunits)
{
    vtx_sec(v, 0, 0, f, pr, sr, sg, sb, nunits); vtx_sec(v, 64, 0, f, pr, sr, sg, sb, nunits);
    vtx_sec(v, 64, 64, f, pr, sr, sg, sb, nunits); vtx_sec(v, 0, 0, f, pr, sr, sg, sb, nunits);
    vtx_sec(v, 64, 64, f, pr, sr, sg, sb, nunits); vtx_sec(v, 0, 64, f, pr, sr, sg, sb, nunits);
}

static uint32_t sec_draw(QgpuCore *c, Emit *e, uint32_t op, uint32_t nunits)
{
    emit(e, QGPU_CMD_HDR(op, QGPU_LEN_DRAW_N)); emit(e, 6); emit(e, VTX_OFF); emit(e, nunits);
    readback_cmd(e, 21);
    return qgpu_core_execute(c, CMD_OFF, e->off - e->start);
}

static void run_v11(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v;
    uint32_t st, s1, s2;
    static const uint32_t black = 0xFF000000;

    printf("-- v11 : couleur secondaire sur le chemin hérité --\n");
    CHECK(QGPU_VERTEX_SEC_WORDS(0) == 11 && QGPU_VERTEX_SEC_WORDS(4) == 27,
          "v11 : sommets de %d à %d mots", QGPU_VERTEX_SEC_WORDS(0), QGPU_VERTEX_SEC_WORDS(4));
    e.base = v.base = shmem;
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 13);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 13);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 21); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 21);
    qgpu_st32(shmem + TEX_OFF, black);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 380);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 380); emit(&e, 0); emit(&e, 1); emit(&e, 1); emit(&e, 0x1908); emit(&e, TEX_OFF);
    tparam(&e, 380, QGPU_TP_MIN_FILTER, 0x2600);
    tparam(&e, 380, QGPU_TP_MAG_FILTER, 0x2600);
    state(&e, QGPU_SK_TEXTURE, 1);
    state(&e, QGPU_SK_TEX_BIND, 380);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x2100);            /* MODULATE */
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v11 : contexte, surface, texture noire en MODULATE (st %u)", st);

    /* (a) spéculaire séparée : primaire × texture noire = 0, + secondaire */
    v.off = v.start = VTX_OFF;
    quad_sec(&v, 1, 0.2f, 0.4f, 0.6f, 1.0f, 1);
    e.off = e.start = CMD_OFF;
    st = sec_draw(c, &e, QGPU_OP_DRAW_TRIANGLES_SEC, 1);
    CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0x6699ff,
          "(a) texture noire, secondaire ajoutée APRÈS elle : %06x (attendu 6699ff, st %u)",
          px(shmem, 32, 32), st);

    /* (b) le même sommet par TEXN : pas de somme */
    v.off = v.start = VTX_OFF;
    {
        int k;
        for (k = 0; k < 6; k++) {
            float x = (k == 1 || k == 2 || k == 4) ? 64.0f : 0.0f;
            float y = (k == 2 || k == 4 || k == 5) ? 64.0f : 0.0f;
            emitf(&v, x); emitf(&v, y); emitf(&v, 0.0f); emitf(&v, 1.0f);
            emitf(&v, 0.2f); emitf(&v, 0.2f); emitf(&v, 0.2f); emitf(&v, 1.0f);
            emitf(&v, 0.5f); emitf(&v, 0.5f); emitf(&v, 0.0f); emitf(&v, 1.0f);
        }
    }
    e.off = e.start = CMD_OFF;
    st = sec_draw(c, &e, QGPU_OP_DRAW_TRIANGLES_TEXN, 1);
    CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0x000000,
          "(b) DRAW_TRIANGLES_TEXN : aucune somme : %06x (st %u)", px(shmem, 32, 32), st);

    /* (c) sans texture : 0,2 + 0,4 = 0,6 ; saturation 0,8 + 0,8 */
    v.off = v.start = VTX_OFF;
    quad_sec(&v, 1, 0.2f, 0.4f, 0.4f, 0.4f, 0);
    e.off = e.start = CMD_OFF;
    st = sec_draw(c, &e, QGPU_OP_DRAW_TRIANGLES_SEC, 0);
    CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0x999999,
          "(c) sans texture : 0,2 + 0,4 → %06x (attendu 999999, st %u)", px(shmem, 32, 32), st);
    v.off = v.start = VTX_OFF;
    quad_sec(&v, 1, 0.8f, 0.8f, 0.8f, 0.8f, 0);
    e.off = e.start = CMD_OFF;
    st = sec_draw(c, &e, QGPU_OP_DRAW_TRIANGLES_SEC, 0);
    CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0xffffff,
          "(c) somme saturée : %06x (st %u)", px(shmem, 32, 32), st);

    /* (d) le brouillard vient APRÈS la somme : facteur 0 → couleur du brouillard */
    v.off = v.start = VTX_OFF;
    quad_sec(&v, 0, 0.2f, 0.4f, 0.6f, 1.0f, 1);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_FOG, 1);
    state(&e, QGPU_SK_FOG_COLOR, 0xFFFF0000);
    st = sec_draw(c, &e, QGPU_OP_DRAW_TRIANGLES_SEC, 1);
    CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) == 0xff0000,
          "(d) brouillard après la somme : %06x (attendu ff0000, st %u)", px(shmem, 32, 32), st);

    /* (e) refus : QGPU_MAX_UNITS + 1 unités (5 avant la v17), longueur fausse */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_SEC, QGPU_LEN_DRAW_N));
    emit(&e, 6); emit(&e, VTX_OFF); emit(&e, QGPU_MAX_UNITS + 1);
    s1 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_SEC, QGPU_LEN_DRAW)); emit(&e, 6); emit(&e, VTX_OFF);
    s2 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(s1 == QGPU_ST_BAD_ARG && s2 == QGPU_ST_BAD_ARG,
          "(e) %d unités, longueur fausse : st %u %u", QGPU_MAX_UNITS + 1, s1, s2);

    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_FOG, 0);
    state(&e, QGPU_SK_TEXTURE, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_DESTROY, QGPU_LEN_CTX)); emit(&e, 13);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_DESTROY, QGPU_LEN_SURF)); emit(&e, 21);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v11 : contexte et surface rendus (st %u)", st);
}

/* ══════ v12 : sources croisées de GL_COMBINE (crossbar, OpenGL 1.4) ══════ */

/* Deux unités par DRAW_TRIANGLES_TEXN : sommet x y z brouillard, couleur, puis
   (s t r q) par unité. Unité 0 rouge, unité 1 (0,6 ; 1 ; 1). */
static uint32_t xbar_draw(QgpuCore *c, Emit *e, Emit *v, float pr, float pg, float pb)
{
    int k;
    v->off = v->start = VTX_OFF;
    for (k = 0; k < 6; k++) {
        float x = (k == 1 || k == 2 || k == 4) ? 64.0f : 0.0f;
        float y = (k == 2 || k == 4 || k == 5) ? 64.0f : 0.0f;
        emitf(v, x); emitf(v, y); emitf(v, 0.0f); emitf(v, 1.0f);
        emitf(v, pr); emitf(v, pg); emitf(v, pb); emitf(v, 1.0f);
        emitf(v, 0.5f); emitf(v, 0.5f); emitf(v, 0.0f); emitf(v, 1.0f);
        emitf(v, 0.5f); emitf(v, 0.5f); emitf(v, 0.0f); emitf(v, 1.0f);
    }
    clear_cmd(e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    emit(e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEXN, QGPU_LEN_DRAW_N));
    emit(e, 6); emit(e, VTX_OFF); emit(e, 2);
    readback_cmd(e, 22);
    return qgpu_core_execute(c, CMD_OFF, e->off - e->start);
}

static void run_v12(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v;
    uint32_t st, p;
    static const struct {
        uint32_t env0, cb0, src0, env1, src1; float pr, pg, pb; uint32_t want; const char *what;
    } xc[] = {
        /* unité 0 : REPLACE la texture de l'unité 1 ; unité 1 : REPLACE PREVIOUS */
        { 0x8570, QGPU_COMBINE(QGPU_CB_REPLACE, QGPU_CB_REPLACE, 0, 0),
          QGPU_COMBINE_SRC_RGB(0, QGPU_CS_TEXTURE0 + 1, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_A(0, QGPU_CS_TEXTURE0 + 1, QGPU_CA_ALPHA),
          0x8570, QGPU_COMBINE_SRC_RGB(0, QGPU_CS_PREVIOUS, QGPU_CO_COLOR) |
                  QGPU_COMBINE_SRC_A(0, QGPU_CS_PREVIOUS, QGPU_CA_ALPHA),
          1, 1, 1, 0x99FFFF, "unité 0 ← texture de l'unité 1" },
        /* unité 0 : MODULATE(TEXTURE0, TEXTURE1) = (0,6 0 0) */
        { 0x8570, QGPU_COMBINE(QGPU_CB_MODULATE, QGPU_CB_MODULATE, 0, 0),
          QGPU_COMBINE_SRC_RGB(0, QGPU_CS_TEXTURE0, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_RGB(1, QGPU_CS_TEXTURE0 + 1, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_A(0, QGPU_CS_TEXTURE0, QGPU_CA_ALPHA) |
          QGPU_COMBINE_SRC_A(1, QGPU_CS_TEXTURE0 + 1, QGPU_CA_ALPHA),
          0x8570, QGPU_COMBINE_SRC_RGB(0, QGPU_CS_PREVIOUS, QGPU_CO_COLOR) |
                  QGPU_COMBINE_SRC_A(0, QGPU_CS_PREVIOUS, QGPU_CA_ALPHA),
          1, 1, 1, 0x990000, "MODULATE(TEXTURE0, TEXTURE1)" },
        /* unité 0 : MODULATE ordinaire avec le vert primaire → noir ; unité 1
           REPLACE la texture de l'unité 0 (et non PREVIOUS) → rouge */
        { 0x2100, QGPU_COMBINE_DEFAULT, QGPU_COMBINE_SRC_DEFAULT,
          0x8570, QGPU_COMBINE_SRC_RGB(0, QGPU_CS_TEXTURE0, QGPU_CO_COLOR) |
                  QGPU_COMBINE_SRC_A(0, QGPU_CS_TEXTURE0, QGPU_CA_ALPHA),
          0, 1, 0, 0xFF0000, "unité 1 ← texture de l'unité 0 (en arrière)" },
    };
    unsigned i;

    printf("-- v12 : sources croisées de GL_COMBINE --\n");
    e.base = v.base = shmem;
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 14);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 14);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 22); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 22);
    qgpu_st32(shmem + TEX_OFF, 0xFFFF0000);
    qgpu_st32(shmem + TEX_OFF + 4, 0xFF99FFFF);
    tex1x1(&e, 390, 0x1908, TEX_OFF);
    tex1x1(&e, 391, 0x1908, TEX_OFF + 4);
    state(&e, QGPU_SK_TEXTURE, 1); state(&e, QGPU_SK_TEX_BIND, 390);
    state(&e, QGPU_SK_TEXTURE1, 1); state(&e, QGPU_SK_TEX1_BIND, 391);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v12 : contexte, deux unités (st %u)", st);
    for (i = 0; i < sizeof(xc) / sizeof(xc[0]); i++) {
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_TEX_ENV_MODE, xc[i].env0);
        state(&e, QGPU_SK_COMBINE0, xc[i].cb0);
        state(&e, QGPU_SK_COMBINE_SRC0, xc[i].src0);
        state(&e, QGPU_SK_TEX1_ENV_MODE, xc[i].env1);
        state(&e, QGPU_SK_COMBINE0 + 1, QGPU_COMBINE(QGPU_CB_REPLACE, QGPU_CB_REPLACE, 0, 0));
        state(&e, QGPU_SK_COMBINE_SRC0 + 1, xc[i].src1);
        st = xbar_draw(c, &e, &v, xc[i].pr, xc[i].pg, xc[i].pb);
        p = px(shmem, 32, 32);
        CHECK(st == QGPU_ST_OK && near_argb(p, xc[i].want, 1),
              "(%c) %s : %06x (attendu %06x, st %u)", 'a' + i, xc[i].what, p, xc[i].want, st);
    }
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_COMBINE0, QGPU_COMBINE_DEFAULT);
    state(&e, QGPU_SK_COMBINE_SRC0, QGPU_COMBINE_SRC_DEFAULT);
    state(&e, QGPU_SK_COMBINE0 + 1, QGPU_COMBINE_DEFAULT);
    state(&e, QGPU_SK_COMBINE_SRC0 + 1, QGPU_COMBINE_SRC_DEFAULT);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x2100); state(&e, QGPU_SK_TEX1_ENV_MODE, 0x2100);
    state(&e, QGPU_SK_TEXTURE, 0); state(&e, QGPU_SK_TEXTURE1, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_DESTROY, QGPU_LEN_CTX)); emit(&e, 14);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_DESTROY, QGPU_LEN_SURF)); emit(&e, 22);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v12 : contexte et surface rendus (st %u)", st);
}

static uint32_t g_present_dirty_n, g_present_dirty_off, g_present_dirty_len;

static void test_present_dirty(void *opaque, uint32_t off, uint32_t len)
{
    (void)opaque;
    g_present_dirty_n++;
    g_present_dirty_off = off;
    g_present_dirty_len = len;
}

static void run_v13(QgpuCore *c, uint8_t *shmem)
{
    enum { FB_W = 256u, FB_PITCH32 = FB_W * 4u, FB_PITCH16 = FB_W * 2u };
    uint8_t *fb = calloc(1, (size_t)FB_W * FB_W * 4);
    Emit e;
    uint32_t st, p, want;
    uint16_t pix;

    printf("-- v13 : SURF_PRESENT --\n");
    CHECK(fb != NULL, "tampon de scanout alloué");
    CHECK(QGPU_OP_SURF_PRESENT == 0x0019 && QGPU_LEN_SURF_PRESENT == 9,
          "opcode 0x%x longueur %d", QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT);
    CHECK(QGPU_OP_COPY_TEX == 0x001A && QGPU_LEN_COPY_TEX == 11,
          "COPY_TEX opcode 0x%x longueur %d", QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX);
    CHECK((QGPU_CAP_SCANOUT & (QGPU_CAP_GL14 | QGPU_CAP_ASYNC)) == 0,
          "QGPU_CAP_SCANOUT=0x%x disjoint", QGPU_CAP_SCANOUT);

    qgpu_core_reset(c);
    e.base = shmem; e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF0000, 1.0f);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v13 : surface rouge (st %u)", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT));
    emit(&e, 1); emit(&e, 0); emit(&e, FB_PITCH32);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_XRGB8888);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "PRESENT sans scanout : st %u", st);

    qgpu_core_set_scanout(c, fb, FB_W * FB_W * 4, test_present_dirty, NULL);
    g_present_dirty_n = 0;
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT));
    emit(&e, 1); emit(&e, 0); emit(&e, FB_PITCH32);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_XRGB8888);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = qgpu_ld32(fb + 10 * 4 + 20 * FB_PITCH32) & 0xFFFFFF;
    CHECK(st == QGPU_ST_OK && p == 0xFF0000,
          "PRESENT xRGB : st %u pixel %06x", st, p);
    CHECK(g_present_dirty_n == 1 && g_present_dirty_off == 0,
          "PRESENT marque sale : n=%u off=%u len=%u",
          g_present_dirty_n, g_present_dirty_off, g_present_dirty_len);

    memset(fb, 0, (size_t)FB_W * FB_W * 4);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT));
    emit(&e, 1); emit(&e, 0); emit(&e, FB_PITCH16);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_RGB1555);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    pix = (uint16_t)(((uint16_t)fb[20 * FB_PITCH16 + 10 * 2] << 8) |
                     fb[20 * FB_PITCH16 + 10 * 2 + 1]);
    want = 0x7C00;
    CHECK(st == QGPU_ST_OK && pix == want,
          "PRESENT 1555 : st %u pixel %04x (attendu %04x)", st, pix, want);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT));
    emit(&e, 1); emit(&e, FB_W * FB_W * 4 - 4); emit(&e, FB_PITCH32);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_XRGB8888);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB, "PRESENT hors VRAM : st %u", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT));
    emit(&e, 1); emit(&e, 0); emit(&e, FB_PITCH32);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, 99);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "PRESENT format inconnu : st %u", st);

    /* v16 (Q3) : quand le device a publié la géométrie de l'écran, un pas ou
       une profondeur qui ne sont pas les siens sont refusés (c'est le symptôme
       de Q1 : image écrite au pas d'un autre écran, statut OK). Sans
       géométrie (stride 0), rien n'est comparé — le cas des tests ci-dessus. */
    qgpu_core_set_scanout_geom(c, FB_PITCH32, FB_W, FB_W, 32);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT));
    emit(&e, 1); emit(&e, 0); emit(&e, FB_PITCH32 + 4);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_XRGB8888);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "PRESENT au pas d'un autre écran : st %u", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT));
    emit(&e, 1); emit(&e, 0); emit(&e, FB_PITCH32);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_RGB1555);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "PRESENT 1555 sur un écran 32 bits : st %u", st);
    memset(fb, 0, (size_t)FB_W * FB_W * 4);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_PRESENT, QGPU_LEN_SURF_PRESENT));
    emit(&e, 1); emit(&e, 0); emit(&e, FB_PITCH32);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_XRGB8888);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = qgpu_ld32(fb + 10 * 4 + 20 * FB_PITCH32) & 0xFFFFFF;
    CHECK(st == QGPU_ST_OK && p == 0xFF0000,
          "PRESENT au bon pas avec géométrie : st %u pixel %06x", st, p);
    qgpu_core_set_scanout_geom(c, 0, 0, 0, 0);

    /* 29/10 (QE P3) : TEX_PRESENT — la surface rouge copiée (SURF_TEX) dans
       une texture rectangle, présentée en 1555 depuis la texture ; texture
       absente refusée */
    CHECK(c->caps & QGPU_CAP_TEX_PRESENT, "TEX_PRESENT annoncé (caps 0x%x)", c->caps);
    CHECK(QGPU_OP_TEX_PRESENT == 0x0023 && QGPU_LEN_TEX_PRESENT == 9,
          "TEX_PRESENT opcode 0x%x longueur %d", QGPU_OP_TEX_PRESENT, QGPU_LEN_TEX_PRESENT);
    memset(fb, 0, (size_t)FB_W * FB_W * 4);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE3, QGPU_LEN_TEX_CREATE3)); emit(&e, 41);
    emit(&e, QGPU_TT_RECTANGLE);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
    emit(&e, 41); emit(&e, QGPU_TT_RECTANGLE); emit(&e, 0); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_PRESENT, QGPU_LEN_TEX_PRESENT));
    emit(&e, 41); emit(&e, 0); emit(&e, FB_PITCH16);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_RGB1555);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    pix = (uint16_t)(((uint16_t)fb[20 * FB_PITCH16 + 10 * 2] << 8) |
                     fb[20 * FB_PITCH16 + 10 * 2 + 1]);
    CHECK(st == QGPU_ST_OK && pix == 0x7C00,
          "TEX_PRESENT 1555 depuis la copie de la surface : st %u pixel %04x", st, pix);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_PRESENT, QGPU_LEN_TEX_PRESENT));
    emit(&e, 42); emit(&e, 0); emit(&e, FB_PITCH16);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_RGB1555);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "TEX_PRESENT d'une texture absente : st %u", st);

    /* COPY_TEX : surface rouge → texture noire, puis REPLACE. */
    {
        uint32_t i;
        e.off = e.start = TEX_OFF;
        for (i = 0; i < 64; i++)
            emit(&e, 0);
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 40);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
        emit(&e, 40); emit(&e, 0); emit(&e, 8); emit(&e, 8); emit(&e, 0x1908);
        emit(&e, TEX_OFF);
        tparam(&e, 40, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, 40, QGPU_TP_MAG_FILTER, 0x2600);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 40); emit(&e, QGPU_TT_2D); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 4); emit(&e, 4);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK, "COPY_TEX 4×4 : st %u", st);

        /* orientation OpenGL (24/09) : les deux lignes du HAUT de la surface
           passent en bleu (ciseau, origine en haut à gauche), copie 4×4 en
           (0,0) : la ligne 3 du niveau (haut de la fenêtre) est bleue, la
           ligne 0 (bas) rouge. */
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_SCISSOR, 1);
        state(&e, QGPU_SK_SCISSOR_X, 0); state(&e, QGPU_SK_SCISSOR_Y, 0);
        state(&e, QGPU_SK_SCISSOR_W, W); state(&e, QGPU_SK_SCISSOR_H, 2);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF0000FF, 1.0f);
        state(&e, QGPU_SK_SCISSOR, 0);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 40); emit(&e, QGPU_TT_2D); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 4); emit(&e, 4);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        {
            const uint32_t *lv0 = qgpu_core_tex_px(c, 40, 0, 0);   /* 27/09 : rapatrié si copie GPU */
            uint32_t bas = lv0 ? lv0[0] & 0xFFFFFF : 0, haut = lv0 ? lv0[3 * 8] & 0xFFFFFF : 0;
            CHECK(st == QGPU_ST_OK && bas == 0xFF0000 && haut == 0x0000FF,
                  "COPY_TEX orientation OpenGL : ligne 0 %06x (rouge), ligne 3 %06x (bleu), st %u",
                  bas, haut, st);
        }
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFFFF0000, 1.0f);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 40); emit(&e, QGPU_TT_2D); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 4); emit(&e, 4);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);

        e.off = e.start = VTX_OFF;
        tex_quad(&e, 1, 1, 1, 1, 1, 1);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_TEXTURE, 1);
        state(&e, QGPU_SK_TEX_BIND, 40);
        state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW));
        emit(&e, 6); emit(&e, VTX_OFF);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER));
        emit(&e, 1); emit(&e, RB_OFF); emit(&e, STRIDE);
        emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK && (px(shmem, 4, 4) & 0xFFFFFF) == 0xFF0000,
              "COPY_TEX texe (0,0) rouge : st %u pixel %06x", st, px(shmem, 4, 4));
        CHECK((px(shmem, 50, 50) & 0xFFFFFF) == 0,
              "COPY_TEX reste noir : %06x", px(shmem, 50, 50));

        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 40); emit(&e, QGPU_TT_2D); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 0); emit(&e, 4);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK, "COPY_TEX w=0 : st %u", st);

        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 40); emit(&e, QGPU_TT_2D); emit(&e, 0);
        emit(&e, 6); emit(&e, 0); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 4); emit(&e, 4);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG, "COPY_TEX hors niveau : st %u", st);

        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 99); emit(&e, QGPU_TT_2D); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 4); emit(&e, 4);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG, "COPY_TEX tex inconnue : st %u", st);
    }

    qgpu_core_reset(c);
    CHECK(c->scanout == fb, "reset conserve la cible de scanout");
    qgpu_core_set_scanout(c, NULL, 0, NULL, NULL);
    free(fb);
}

static void draw_raw_buf(Emit *e, uint32_t mode, uint32_t count, uint32_t vbuf,
                         uint32_t voff, uint32_t fmt, uint32_t ibuf, uint32_t ioff,
                         uint32_t itype, uint32_t nverts)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_DRAW_RAW_BUF, QGPU_LEN_DRAW_RAW_BUF));
    emit(e, mode); emit(e, count); emit(e, vbuf); emit(e, voff); emit(e, 0);
    emit(e, fmt); emit(e, ibuf); emit(e, ioff); emit(e, itype); emit(e, 0);
    emit(e, nverts);
}

static void run_v14(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v;
    float m[16], mv[16];
    uint32_t st, packed, i;

    printf("-- v14 : tampons hôte --\n");
    CHECK(QGPU_OP_BUF_CREATE == 0x001B && QGPU_LEN_BUF_CREATE == 3,
          "BUF_CREATE opcode 0x%x longueur %d", QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE);
    CHECK(QGPU_OP_BUF_DESTROY == 0x001C && QGPU_LEN_BUF == 2,
          "BUF_DESTROY opcode 0x%x longueur %d", QGPU_OP_BUF_DESTROY, QGPU_LEN_BUF);
    CHECK(QGPU_OP_BUF_SUBDATA == 0x001D && QGPU_LEN_BUF_SUBDATA == 5,
          "BUF_SUBDATA opcode 0x%x longueur %d", QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA);
    CHECK(QGPU_OP_DRAW_RAW_BUF == 0x0059 && QGPU_LEN_DRAW_RAW_BUF == 12,
          "DRAW_RAW_BUF opcode 0x%x longueur %d", QGPU_OP_DRAW_RAW_BUF,
          QGPU_LEN_DRAW_RAW_BUF);
    CHECK(QGPU_BUF_SHMEM == 0xFFFFFFFFu, "sentinelle BAR0 0x%x", QGPU_BUF_SHMEM);

    qgpu_core_reset(c);
    e.base = shmem; v.base = shmem;
    mat_ortho_px(m);
    mat_identity(mv);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v14 : contexte (st %u)", st);

    v.off = v.start = VTX_OFF;
    rv2c(&v, 4, 4, 1, 0, 0, 1); rv2c(&v, 60, 4, 1, 0, 0, 1); rv2c(&v, 4, 20, 1, 0, 0, 1);
    packed = v.off - v.start;

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
    emit(&e, 10); emit(&e, packed);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA));
    emit(&e, 10); emit(&e, 0); emit(&e, VTX_OFF); emit(&e, packed);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw_buf(&e, QGPU_PRIM_MODE_TRIANGLES, 3, 10, 0, VF_P2C,
                 QGPU_BUF_SHMEM, 0, QGPU_IDX_NONE, 3);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000 &&
          px(shmem, 8, 30) == 0x0000FF,
          "DRAW_RAW_BUF = DRAW_RAW : %06x %06x (st %u)",
          px(shmem, 30, 8), px(shmem, 8, 30), st);

    /* Réutiliser le tampon : plus aucun sommet dans BAR0. */
    memset(shmem + VTX_OFF, 0, packed);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw_buf(&e, QGPU_PRIM_MODE_TRIANGLES, 3, 10, 0, VF_P2C,
                 QGPU_BUF_SHMEM, 0, QGPU_IDX_NONE, 3);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000,
          "DRAW_RAW_BUF sans BAR0 : %06x (st %u)", px(shmem, 30, 8), st);

    /* Indices encore dans BAR0, sommets hôte. */
    shmem[IDX_OFF] = 0; shmem[IDX_OFF + 1] = 0;
    shmem[IDX_OFF + 2] = 0; shmem[IDX_OFF + 3] = 1;
    shmem[IDX_OFF + 4] = 0; shmem[IDX_OFF + 5] = 2;
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw_buf(&e, QGPU_PRIM_MODE_TRIANGLES, 3, 10, 0, VF_P2C,
                 QGPU_BUF_SHMEM, IDX_OFF, QGPU_IDX_U16, 3);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000,
          "DRAW_RAW_BUF indices BAR0 : %06x (st %u)", px(shmem, 30, 8), st);

    /* vbuf = SHMEM : même layout DRAW_RAW_BUF, offset dans BAR0. */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4, 4, 1, 0, 0, 1); rv2c(&v, 60, 4, 1, 0, 0, 1); rv2c(&v, 4, 20, 1, 0, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw_buf(&e, QGPU_PRIM_MODE_TRIANGLES, 3, QGPU_BUF_SHMEM, VTX_OFF, VF_P2C,
                 QGPU_BUF_SHMEM, 0, QGPU_IDX_NONE, 3);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000,
          "DRAW_RAW_BUF via BAR0 : %06x (st %u)", px(shmem, 30, 8), st);

    /* H4 par le chemin VBO : les sommets vivent sur l'HÔTE, le raw_fix_nan du
       plugin ne peut pas les atteindre — c'est l'exposition réelle que la
       contre-expertise a retenue. Un quatrième sommet entièrement NaN, jamais
       cité par les indices, ne doit plus rien coûter. */
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4, 4, 1, 0, 0, 1); rv2c(&v, 60, 4, 1, 0, 0, 1); rv2c(&v, 4, 20, 1, 0, 0, 1);
    for (i = 0; i < 6; i++) {
        emit(&v, 0x7FC00000u);
    }
    for (i = 0; i < 3; i++) {
        qgpu_st16(shmem + IDX_OFF + i * 2, (uint16_t)i);
    }
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
    emit(&e, 12); emit(&e, packed + 24);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA));
    emit(&e, 12); emit(&e, 0); emit(&e, VTX_OFF); emit(&e, packed + 24);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF0000FF, 1.0f);
    draw_raw_buf(&e, QGPU_PRIM_MODE_TRIANGLES, 3, 12, 0, VF_P2C,
                 QGPU_BUF_SHMEM, IDX_OFF, QGPU_IDX_U16, 4);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000 && px(shmem, 8, 30) == 0x0000FF,
          "H4/VBO : queue de sommets NaN jamais citée : %06x %06x (st %u)",
          px(shmem, 30, 8), px(shmem, 8, 30), st);

    /* Le NaN est maintenant dans un sommet CITÉ du tampon hôte : assaini, et
       le CLEAR puis le READBACK qui suivent s'exécutent. */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA));
    emit(&e, 12); emit(&e, 4); emit(&e, VTX_OFF + 18 * 4); emit(&e, 4);
    draw_raw_buf(&e, QGPU_PRIM_MODE_TRIANGLES, 3, 12, 0, VF_P2C,
                 QGPU_BUF_SHMEM, IDX_OFF, QGPU_IDX_U16, 4);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF204060, 1.0f);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 30) == 0x204060 && px(shmem, 2, 2) == 0x204060,
          "H4/VBO : NaN dans un sommet cité, le flux continue : %06x %06x (st %u)",
          px(shmem, 30, 30), px(shmem, 2, 2), st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_DESTROY, QGPU_LEN_BUF)); emit(&e, 12);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "H4/VBO : tampon libéré (st %u)", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
    emit(&e, 10); emit(&e, packed);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_LIMIT, "recréer un id : st %u", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
    emit(&e, 11); emit(&e, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "size 0 : st %u", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA));
    emit(&e, 10); emit(&e, packed - 4); emit(&e, VTX_OFF); emit(&e, 8);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB, "SUBDATA débordant : st %u", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA));
    emit(&e, 10); emit(&e, 0); emit(&e, VTX_OFF); emit(&e, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "SUBDATA len=0 : st %u", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_DESTROY, QGPU_LEN_BUF)); emit(&e, 10);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "BUF_DESTROY : st %u", st);

    e.off = e.start = CMD_OFF;
    draw_raw_buf(&e, QGPU_PRIM_MODE_TRIANGLES, 3, 10, 0, VF_P2C,
                 QGPU_BUF_SHMEM, 0, QGPU_IDX_NONE, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "DRAW après DESTROY : st %u", st);

    qgpu_core_reset(c);
    CHECK(!c->buf[10].used && c->buf[10].data == NULL,
          "reset libère les tampons");
}

/* ═══════════════════════ v16 : programmes ARB ═══════════════════════════════
 *
 * Le backend de référence ne les tient pas : sur lui, on vérifie les refus
 * (BACKEND pour les opcodes et l'activation, BAD_ARG non fatal pour un format
 * à attributs génériques). Sur le backend GL, si l'hôte compile, on vérifie
 * les pixels : c'est la seule preuve que le retournement de l'axe y, les
 * paramètres et les attributs génériques arrivent au bon endroit.
 */
#define ARENA_OFF 0x20000u

static void prog_create(Emit *e, uint32_t id, uint32_t target)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_PROG_CREATE, QGPU_LEN_PROG_CREATE));
    emit(e, id); emit(e, target);
}

/* copie `text` dans l'arène et émet PROG_STRING */
static void prog_string(Emit *e, uint8_t *shmem, uint32_t *arena, uint32_t id,
                        const char *text)
{
    uint32_t len = (uint32_t)strlen(text);
    memcpy(shmem + *arena, text, len);
    emit(e, QGPU_CMD_HDR(QGPU_OP_PROG_STRING, QGPU_LEN_PROG_STRING));
    emit(e, id); emit(e, len); emit(e, *arena);
    *arena += (len + 3) & ~3u;
}

static void prog_bind(Emit *e, uint32_t target, uint32_t id)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_PROG_BIND, QGPU_LEN_PROG_BIND));
    emit(e, target); emit(e, id);
}

/* PROG_ENV [cible, premier, n, off] ou PROG_LOCAL [id, premier, n, off] :
   n × 4 flottants copiés dans l'arène */
static void prog_params(Emit *e, uint8_t *shmem, uint32_t *arena, uint32_t op,
                        uint32_t a0, uint32_t first, uint32_t n, const float *v)
{
    uint32_t i;
    for (i = 0; i < n * 4; i++) {
        qgpu_st32(shmem + *arena + i * 4, qgpu_f2u(v[i]));
    }
    emit(e, QGPU_CMD_HDR(op, QGPU_LEN_PROG_PARAMS));
    emit(e, a0); emit(e, first); emit(e, n); emit(e, *arena);
    *arena += n * 16;
}

/* sommet P2 + couleur + générique 1 (10 mots) */
static void rv2cg(Emit *v, float x, float y, float r, float g, float b, float a,
                  float g0, float g1, float g2, float g3)
{
    emitf(v, x); emitf(v, y); emitf(v, r); emitf(v, g); emitf(v, b); emitf(v, a);
    emitf(v, g0); emitf(v, g1); emitf(v, g2); emitf(v, g3);
}

/* lignes de la matrice colonne m (rangées de state.matrix / program.env) */
static void mat_rows(const float *m, float *rows)
{
    int r, k;
    for (r = 0; r < 4; r++) {
        for (k = 0; k < 4; k++) {
            rows[r * 4 + k] = m[k * 4 + r];
        }
    }
}

/* v17 : huit unités de texture. Les clés, bits de format et offsets des unités
   4..7 viennent APRÈS tout le reste (un flux v16 reste valide tel quel), et le
   rendu les applique : unité 5 seule, puis unité 0 + unité 6 en GL_COMBINE.

   07/10/2026 — QGPU_CAP_FIXED4 (docs/backend-gl-unites-fixes.md) : un backend
   qui l'annonce (GL sur NVIDIA : 4 unités au pipeline FIXE, 8 sous programme)
   ne promet plus les unités 4..7 au pipeline fixe ; le plugin n'y envoie alors
   aucun dessin fixe qui en allume une (UNIT_LIM, rendu d'Apple). (a) et (b)
   y sont donc refaits SOUS PROGRAMME DE FRAGMENTS, ce que le device promet
   toujours : mêmes textures, mêmes coordonnées, mêmes pixels attendus. */
static void run_v17(QgpuCore *c, uint8_t *shmem)
{
    static const char fp_u5[] =
        "!!ARBfp1.0\n"
        "TEX result.color, fragment.texcoord[5], texture[5], 2D;\n"
        "END\n";
    static const char fp_u06[] =
        "!!ARBfp1.0\n"
        "TEMP a, b;\n"
        "TEX a, fragment.texcoord[0], texture[0], 2D;\n"
        "TEX b, fragment.texcoord[6], texture[6], 2D;\n"
        "MUL result.color, b, a;\n"
        "END\n";
    Emit e, v, t;
    float m[16];
    uint32_t st, p, i, arena = ARENA_OFF;
    const bool fixed4 = (c->caps & QGPU_CAP_FIXED4) != 0;

    printf("-- v17 : huit unités de texture (%s, %s) --\n", c->be->name,
           fixed4 ? "sous programme de fragments, QGPU_CAP_FIXED4" : "pipeline fixe");
    /* FIXED4 n'est annoncé qu'avec les programmes (sans eux, rien ne tient
       les unités 4..7) et jamais par le backend de référence. */
    CHECK(!fixed4 || ((c->caps & QGPU_CAP_PROGRAMS) && strcmp(c->be->name, "soft") != 0),
          "v17 : QGPU_CAP_FIXED4 seulement avec QGPU_CAP_PROGRAMS, hors backend soft (caps 0x%x)",
          c->caps);

    CHECK(QGPU_MAX_UNITS == 8 && QGPU_PROTO_VERSION >= 17 &&
          QGPU_VF_TEX(3) == 0x200 && QGPU_VF_TEX(4) == 0x4000000 && QGPU_VF_TEX(7) == 0x20000000 &&
          QGPU_VF_TEX_MASK == 0x3C0003C0 && (QGPU_VF_TEX_MASK & QGPU_VF_GEN_MASK) == 0 &&
          QGPU_SK_UNIT(3) == 39 && QGPU_SK_UNIT(4) == 101 && QGPU_SK_UNIT(7) == 113 &&
          QGPU_SK_COMBINE(3) == 46 && QGPU_SK_COMBINE(4) == 117 && QGPU_SK_COMBINE_SRC(7) == 124 &&
          QGPU_SK_TEX_LOD_BIAS(3) == 91 && QGPU_SK_TEX_LOD_BIAS(7) == 128 &&
          QGPU_SK_TEX_LOD_BIAS(7) + 1 == QGPU_SK_GEN_SIZES &&
          QGPU_MTX_COUNT == 10 && QGPU_CUR_COUNT == 12,
          "v17 : constantes des unités 4..7");
    CHECK(QGPU_VF_WORDS(QGPU_VF_POS(4) | 0x3C | QGPU_VF_TEX_MASK | QGPU_VF_GEN_MASK) == 111 &&
          qgpu_vf_offset(VF_P2C | (uint32_t)QGPU_VF_TEX(5) | (uint32_t)QGPU_VF_GEN(2),
                         (uint32_t)QGPU_VF_TEX(5)) == 6 &&
          qgpu_vf_offset(VF_P2C | (uint32_t)QGPU_VF_TEX(5) | (uint32_t)QGPU_VF_GEN(2),
                         (uint32_t)QGPU_VF_GEN(2)) == 10 &&
          qgpu_vf_offset(VF_P2C | (uint32_t)QGPU_VF_TEX(1) | (uint32_t)QGPU_VF_TEX(6),
                         (uint32_t)QGPU_VF_TEX(6)) == 10,
          "v17 : QGPU_VF_WORDS et offsets des unités 4..7 (avant les génériques)");

    qgpu_core_reset(c);
    e.base = shmem; v.base = shmem; t.base = shmem;
    mat_ortho_px(m);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    /* une matrice de texture et une valeur courante de l'unité 7 : acceptées */
    mat_identity(m);
    set_matrix(&e, QGPU_MTX_TEXTURE0 + 7, m);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SET_CURRENT, QGPU_LEN_SET_CURRENT));
    emit(&e, QGPU_CUR_TEXCOORD0 + 7); emitf(&e, 0.0f); emitf(&e, 0.0f); emitf(&e, 0.0f); emitf(&e, 1.0f);
    if (fixed4) {
        prog_create(&e, 1, QGPU_PT_FRAGMENT);
        prog_string(&e, shmem, &arena, 1, fp_u5);
        prog_create(&e, 2, QGPU_PT_FRAGMENT);
        prog_string(&e, shmem, &arena, 2, fp_u06);
    }
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v17 : contexte, matrice et valeur courante de l'unité 7%s (st %u)",
          fixed4 ? ", programmes des unités 5 et 0+6" : "", st);

    /* (a) l'unité 5 seule, REPLACE d'un texel (0x40, 0x80, 0xC0) */
    t.off = t.start = TEX_OFF;
    emit(&t, 0xFF4080C0); emit(&t, 0xFF80FF00);
    e.off = e.start = CMD_OFF;
    tex1x1(&e, 40, 0x1908, TEX_OFF);
    tex1x1(&e, 41, 0x1907, TEX_OFF + 4);
    state(&e, QGPU_SK_UNIT(5) + QGPU_SK_U_ENABLE, 1);
    state(&e, QGPU_SK_UNIT(5) + QGPU_SK_U_BIND, 40);
    state(&e, QGPU_SK_UNIT(5) + QGPU_SK_U_ENV_MODE, 0x1E01);          /* REPLACE */
    if (fixed4) {
        prog_bind(&e, QGPU_PT_FRAGMENT, 1);
        state(&e, QGPU_SK_FRAGMENT_PROGRAM, 1);
    }
    v.off = v.start = VTX_OFF;
    for (i = 0; i < 3; i++) {
        static const float xy[3][2] = { { 0, 0 }, { 64, 0 }, { 0, 64 } };
        emitf(&v, xy[i][0]); emitf(&v, xy[i][1]);
        emitf(&v, 0.5f); emitf(&v, 0.5f); emitf(&v, 0.0f); emitf(&v, 1.0f);
    }
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2 | QGPU_VF_TEX(5), 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 8, 8);
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x4080C0),
          "v17 (a) unité 5 seule, %s : %06x (st %u)",
          fixed4 ? "TEX texture[5] par programme" : "REPLACE", p, st);

    /* (b) unité 0 REPLACE blanc, unité 6 en GL_COMBINE MODULATE(texture, précédent)
       avec (0.5, 1, 0) ; l'unité 5 coupée */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_UNIT(5) + QGPU_SK_U_ENABLE, 0);
    state(&e, QGPU_SK_TEXTURE, 1); state(&e, QGPU_SK_TEX_BIND, 40);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);
    state(&e, QGPU_SK_UNIT(6) + QGPU_SK_U_ENABLE, 1);
    state(&e, QGPU_SK_UNIT(6) + QGPU_SK_U_BIND, 41);
    state(&e, QGPU_SK_UNIT(6) + QGPU_SK_U_ENV_MODE, 0x8570);          /* GL_COMBINE */
    state(&e, QGPU_SK_COMBINE(6), QGPU_COMBINE(QGPU_CB_MODULATE, QGPU_CB_MODULATE, 0, 0));
    state(&e, QGPU_SK_COMBINE_SRC(6),
          QGPU_COMBINE_SRC_RGB(0, QGPU_CS_TEXTURE, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_RGB(1, QGPU_CS_PREVIOUS, QGPU_CO_COLOR) |
          QGPU_COMBINE_SRC_A(0, QGPU_CS_TEXTURE, QGPU_CA_ALPHA) |
          QGPU_COMBINE_SRC_A(1, QGPU_CS_PREVIOUS, QGPU_CA_ALPHA));
    state(&e, QGPU_SK_TEX_LOD_BIAS(6), 0);
    if (fixed4) {
        prog_bind(&e, QGPU_PT_FRAGMENT, 2);
    }
    v.off = v.start = VTX_OFF;
    for (i = 0; i < 3; i++) {
        static const float xy[3][2] = { { 0, 0 }, { 64, 0 }, { 0, 64 } };
        emitf(&v, xy[i][0]); emitf(&v, xy[i][1]);
        emitf(&v, 0.5f); emitf(&v, 0.5f); emitf(&v, 0.0f); emitf(&v, 1.0f);
        emitf(&v, 0.5f); emitf(&v, 0.5f); emitf(&v, 0.0f); emitf(&v, 1.0f);
    }
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2 | QGPU_VF_TEX(0) | QGPU_VF_TEX(6),
             3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    p = px(shmem, 8, 8);
    /* texture 40 (0x4080C0) × texture 41 (0x80FF00) : (0x20, 0x80, 0x00) */
    CHECK(st == QGPU_ST_OK && near_rgb(p, 0x208000),
          "v17 (b) unités 0 et 6, %s : %06x (st %u)",
          fixed4 ? "MUL de texture[0] et texture[6] par programme" : "GL_COMBINE", p, st);
    if (fixed4) {
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_FRAGMENT_PROGRAM, 0);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK, "v17 : programme de fragments coupé (st %u)", st);
        printf("  –    v17 (a)/(b) au pipeline fixe : hors contrat sous QGPU_CAP_FIXED4 "
               "(%s : 4 unités fixes ; le plugin rend ces dessins par Apple)\n", c->be->name);
    }

    /* (c) bornes : clé au-delà de QGPU_SK_COUNT, unité 8 en texgen, bit 30 du format */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_COUNT, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "v17 (c) clé %d refusée (st %u)", QGPU_SK_COUNT, st);
    e.off = e.start = CMD_OFF;
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2 | 0x40000000, 3, QGPU_IDX_NONE, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "v17 (c) bit de format 30 refusé (st %u)", st);
}

/* Transport contrôlé même sans contexte GL ; le même banc exerce ensuite
   les vrais programmes du backend GL s'il démarre. */
static bool info_test_compile(QgpuCore *c, QgpuProgram *p)
{
    (void)c;
    return strstr(p->text, "FROB") == NULL;
}
static bool info_test_get(QgpuCore *c, QgpuProgram *p, uint32_t pname, uint32_t *value)
{
    (void)c; (void)p; (void)pname;
    *value = 0x01020304;
    return true;
}
static uint32_t info_test_query(QgpuCore *c, uint8_t *shmem,
                                uint32_t id, uint32_t pname, uint32_t off)
{
    Emit e = { shmem, CMD_OFF, CMD_OFF };
    emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_GETINFO, QGPU_LEN_PROG_GETINFO));
    emit(&e, id); emit(&e, pname); emit(&e, off);
    return qgpu_core_execute(c, CMD_OFF, e.off - e.start);
}
static void run_prog_getinfo(QgpuCore *c, uint8_t *shmem)
{
    const QgpuBackend *original = c->be;
    QgpuBackend mock = *original;
    uint32_t caps = c->caps, arena = ARENA_OFF, st, i;
    bool real = (caps & QGPU_CAP_PROG_GETINFO) != 0;
    Emit e = { shmem, CMD_OFF, CMD_OFF };
    static const uint32_t common[] = {0x88a2, 0x88a6, 0x88aa, 0x88ae, 0x88b6};
    static const char vp[] = "!!ARBvp1.0\nMOV result.position, vertex.position;\nEND\n";
    static const char fp[] = "!!ARBfp1.0\nMOV result.color, fragment.color;\nEND\n";
    printf("-- PROG_GETINFO : %s --\n", real ? "statistiques GL réelles" : "transport simulé");
    qgpu_core_reset(c);
    st = info_test_query(c, shmem, 1, 0x88a2, RB_OFF);
    CHECK(st == QGPU_ST_NO_CTX, "PROG_GETINFO sans contexte (%u)", st);
    e.off = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "PROG_GETINFO contexte (%u)", st);
    c->caps &= ~QGPU_CAP_PROG_GETINFO;
    qgpu_st32(shmem + RB_OFF, 0xaabbccdd);
    st = info_test_query(c, shmem, 1, 0x88a2, RB_OFF);
    CHECK(st == QGPU_ST_BACKEND && qgpu_ld32(shmem + RB_OFF) == 0xaabbccdd,
          "PROG_GETINFO sans capacité : sortie intacte (%u)", st);
    if (!real) {
        mock.prog_string = info_test_compile;
        mock.prog_getinfo = info_test_get;
        c->be = &mock;
    }
    c->caps = caps | QGPU_CAP_PROGRAMS | QGPU_CAP_PROG_GETINFO;
    e.off = CMD_OFF;
    prog_create(&e, 1, QGPU_PT_VERTEX);
    prog_create(&e, 2, QGPU_PT_FRAGMENT);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "PROG_GETINFO objets (%u)", st);
    st = info_test_query(c, shmem, 1, 0x88a2, RB_OFF);
    CHECK(st == QGPU_ST_BAD_ARG, "PROG_GETINFO avant compilation (%u)", st);
    e.off = CMD_OFF;
    prog_string(&e, shmem, &arena, 1, vp);
    prog_string(&e, shmem, &arena, 2, fp);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "PROG_GETINFO compilation avant tout dessin (%u)", st);
    for (i = 0; i < sizeof(common) / sizeof(common[0]); ++i) {
        unsigned id;
        for (id = 1; id <= 2; ++id) {
            qgpu_st32(shmem + RB_OFF, 0xaabbccdd);
            st = info_test_query(c, shmem, id, common[i], RB_OFF);
            CHECK(st == QGPU_ST_OK && qgpu_ld32(shmem + RB_OFF) != 0xaabbccdd &&
                  (!real || i != 0 || qgpu_ld32(shmem + RB_OFF) > 0) &&
                  (!real || i != 4 || qgpu_ld32(shmem + RB_OFF) == 1) &&
                  (real || (shmem[RB_OFF] == 1 && shmem[RB_OFF + 1] == 2 &&
                            shmem[RB_OFF + 2] == 3 && shmem[RB_OFF + 3] == 4)),
                  "PROG_GETINFO %u pname %x = %u (%u), BE", id, common[i],
                  qgpu_ld32(shmem + RB_OFF), st);
        }
    }
    for (i = 0x8808; i <= 0x880a; ++i) {
        st = info_test_query(c, shmem, 2, i, RB_OFF);
        CHECK(st == QGPU_ST_OK, "PROG_GETINFO FP %x (%u)", i, st);
        st = info_test_query(c, shmem, 1, i, RB_OFF);
        CHECK(st == QGPU_ST_BAD_ARG, "PROG_GETINFO FP %x refusé pour VP (%u)", i, st);
    }
    st = info_test_query(c, shmem, 1, 0x88b2, RB_OFF);
    CHECK(st == QGPU_ST_OK, "PROG_GETINFO VP address registers (%u)", st);
    st = info_test_query(c, shmem, 2, 0x88b2, RB_OFF);
    CHECK(st == QGPU_ST_BAD_ARG, "PROG_GETINFO address registers refusé pour FP (%u)", st);
    qgpu_st32(shmem + RB_OFF, 0xaabbccdd);
    st = info_test_query(c, shmem, 1, 0x88a3, RB_OFF);
    CHECK(st == QGPU_ST_BAD_ARG && qgpu_ld32(shmem + RB_OFF) == 0xaabbccdd,
          "PROG_GETINFO limite non admise, sortie intacte (%u)", st);
    st = info_test_query(c, shmem, QGPU_MAX_PROG, 0x88a2, RB_OFF);
    CHECK(st == QGPU_ST_BAD_ARG, "PROG_GETINFO id hors table (%u)", st);
    st = info_test_query(c, shmem, 3, 0x88a2, RB_OFF);
    CHECK(st == QGPU_ST_BAD_ARG, "PROG_GETINFO id absent (%u)", st);
    st = info_test_query(c, shmem, 1, 0x88a2, RB_OFF + 1);
    CHECK(st == QGPU_ST_OOB, "PROG_GETINFO offset non aligné (%u)", st);
    st = info_test_query(c, shmem, 1, 0x88a2, SHMEM_SIZE);
    CHECK(st == QGPU_ST_OOB, "PROG_GETINFO offset hors fenêtre (%u)", st);
    st = info_test_query(c, shmem, 1, 0x88a2, 0xfffffffc);
    CHECK(st == QGPU_ST_OOB, "PROG_GETINFO offset débordant (%u)", st);
    st = info_test_query(c, shmem, 1, 0x88a2, SHMEM_SIZE - 4);
    CHECK(st == QGPU_ST_OK, "PROG_GETINFO dernier mot de BAR0 (%u)", st);
    CHECK(c->cur_prg->bound[QGPU_PROG_VP] == -1 &&
          c->cur_prg->bound[QGPU_PROG_FP] == -1,
          "PROG_GETINFO ne lie pas les objets invités");
    e.off = CMD_OFF;
    prog_string(&e, shmem, &arena, 1, "!!ARBvp1.0\nFROB result.position, vertex.position;\nEND\n");
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "PROG_GETINFO texte refusé (%u)", st);
    qgpu_st32(shmem + RB_OFF, 0xaabbccdd);
    st = info_test_query(c, shmem, 1, 0x88a2, RB_OFF);
    CHECK(st == QGPU_ST_BAD_ARG && qgpu_ld32(shmem + RB_OFF) == 0xaabbccdd,
          "PROG_GETINFO ne rend pas les anciennes statistiques après refus (%u)", st);
    e.off = CMD_OFF;
    prog_string(&e, shmem, &arena, 1, vp);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && info_test_query(c, shmem, 1, 0x88a2, RB_OFF) == QGPU_ST_OK,
          "PROG_GETINFO nouveau texte valide rétablit les statistiques (%u)", st);
    qgpu_core_reset(c);
    c->be = original;
    c->caps = caps;
}

static void run_arb16(QgpuCore *c, uint8_t *shmem)
{
    static const char fp[] = "!!ARBfp1.0\nTEMP a, b;\nTEX a, {0.5, 0.5, 0, 1}, texture[9], 2D;\nTEX b, {0.5, 0.5, 0, 1}, texture[15], 2D;\nADD result.color, a, b;\nEND\n";
    Emit e = {shmem, CMD_OFF, CMD_OFF}, v = {shmem, VTX_OFF, VTX_OFF};
    uint32_t st, caps = c->caps, arena = ARENA_OFF;
    float m[16];
    if (!(caps & QGPU_CAP_ARB16)) return;
    printf("-- ARB16 : images 9 et 15, coordonnées toujours 8 --\n");
    qgpu_core_reset(c);
    /* La capacité ARB16 suffit : ne pas dépendre de l'annonce de GLSL. */
    c->caps &= ~QGPU_CAP_GLSL;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    mat_ortho_px(m); set_matrix(&e, QGPU_MTX_PROJECTION, m);
    qgpu_st32(shmem + TEX_OFF, 0xffff0000);
    qgpu_st32(shmem + TEX_OFF + 4, 0xff00ff00);
    tex1x1(&e, 1, 0x1908, TEX_OFF);
    tex1x1(&e, 2, 0x1908, TEX_OFF + 4);
    state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_ENABLE, 1);
    state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_BIND, 1);
    state(&e, QGPU_SK_UNIT(15) + QGPU_SK_U_ENABLE, 1);
    state(&e, QGPU_SK_UNIT(15) + QGPU_SK_U_BIND, 2);
    prog_create(&e, 1, QGPU_PT_FRAGMENT);
    prog_string(&e, shmem, &arena, 1, fp);
    prog_bind(&e, QGPU_PT_FRAGMENT, 1);
    state(&e, QGPU_SK_FRAGMENT_PROGRAM, 1);
    rv2c(&v, 4, 4, 1, 1, 1, 1); rv2c(&v, 60, 4, 1, 1, 1, 1); rv2c(&v, 4, 60, 1, 1, 1, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xff0000ff, 1);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0xffff00 &&
          c->cur_prg->prog[1].fp_samples[9] == QGPU_FPS_2D &&
          c->cur_prg->prog[1].fp_samples[15] == QGPU_FPS_2D,
          "ARB16 sans GLSL : images 9 rouge + 15 verte = jaune (%u, %06x)", st, px(shmem, 8, 8));
    e.off = CMD_OFF;
    state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_ENABLE, 0);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00ff00,
          "ARB16 image9 désactivée : aucune liaison périmée (%u, %06x)", st, px(shmem, 8, 8));
    e.off = CMD_OFF;
    state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_ENABLE, 1);
    tcreate3(&e, 3, QGPU_TT_RECTANGLE);
    { const uint32_t red = 0xffff0000;
      timage_argb(&e, shmem, 3, QGPU_TT_RECTANGLE, 0, 1, 1, 1, &red, TEX_OFF + 8); }
    state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_BIND, 3);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00ff00,
          "ARB16 image9 RECT au lieu de 2D : pas d'ancien rouge (%u, %06x)", st, px(shmem, 8, 8));
    /* Coordonnée 0 interpolée sans image en 0 ni programme de sommets. */
    e.off = CMD_OFF;
    { const uint32_t colors[2] = {0xff00ff00, 0xffff0000};
      static const char varying[] = "!!ARBfp1.0\nTEX result.color, fragment.texcoord[0], texture[9], 2D;\nEND\n";
      tcreate3(&e, 4, QGPU_TT_2D);
      timage_argb(&e, shmem, 4, QGPU_TT_2D, 0, 2, 1, 1, colors, TEX_OFF + 16);
      tparam(&e, 4, QGPU_TP_MIN_FILTER, 0x2600);
      tparam(&e, 4, QGPU_TP_MAG_FILTER, 0x2600);
      state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_BIND, 4);
      prog_string(&e, shmem, &arena, 1, varying);
    }
    v.off = VTX_OFF;
    rv2c(&v, 4, 4, 1, 1, 1, 1);
    emitf(&v, 0); emitf(&v, 0); emitf(&v, 0); emitf(&v, 1);
    rv2c(&v, 60, 4, 1, 1, 1, 1);
    emitf(&v, 1); emitf(&v, 0); emitf(&v, 0); emitf(&v, 1);
    rv2c(&v, 4, 60, 1, 1, 1, 1);
    emitf(&v, 0); emitf(&v, 1); emitf(&v, 0); emitf(&v, 1);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C | QGPU_VF_TEX(0), 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 8) == 0x00ff00 && px(shmem, 44, 8) == 0xff0000,
          "ARB16 sampler9 coordonnée0 variable sans image0 (%u, %06x/%06x)",
          st, px(shmem, 8, 8), px(shmem, 44, 8));
    c->caps &= ~QGPU_CAP_ARB16;
    e.off = CMD_OFF;
    prog_string(&e, shmem, &arena, 1, fp);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG && c->cur_prg->prog[1].broken,
          "ARB16 sans capacité : programme image9 refusé (%u)", st);
    c->caps = caps;
    qgpu_core_reset(c);
}

static void run_v16(QgpuCore *c, uint8_t *shmem)
{
    static const char vp_env[] =
        "!!ARBvp1.0\n"
        "PARAM mvp[4] = { program.env[0..3] };\n"
        "OUTPUT oPos = result.position;\n"
        "DP4 oPos.x, mvp[0], vertex.position;\n"
        "DP4 oPos.y, mvp[1], vertex.position;\n"
        "DP4 oPos.z, mvp[2], vertex.position;\n"
        "DP4 oPos.w, mvp[3], vertex.position;\n"
        "MUL result.color, vertex.attrib[1], program.local[0];\n"
        "END\n";
    static const char vp_inv[] =
        "!!ARBvp1.0\n"
        "OPTION ARB_position_invariant;\n"
        "MOV result.color, vertex.color;\n"
        "END\n";
    static const char vp_bad[] = "!!ARBvp1.0\nFROB result.color, vertex.color;\nEND\n";
    static const char fp_env[] = "!!ARBfp1.0\nMOV result.color, program.env[0];\nEND\n";
    Emit e, v;
    float m[16], mv[16], rows[16], one[4] = { 1, 1, 1, 1 }, blue[4] = { 0, 0, 1, 1 };
    float yellow[4] = { 1, 1, 0, 1 }, cyan[4] = { 0, 1, 1, 1 }, nan4[4];
    uint32_t st, arena = ARENA_OFF, packed;
    const uint32_t VF_P2CG1 = VF_P2C | (uint32_t)QGPU_VF_GEN(1);
    bool has = (c->caps & QGPU_CAP_PROGRAMS) != 0;

    printf("-- v16 : programmes ARB (%s) --\n", has ? "tenus par le backend" : "non tenus");
    CHECK(QGPU_OP_PROG_CREATE == 0x0070 && QGPU_OP_PROG_STRING == 0x0071 &&
          QGPU_OP_PROG_DESTROY == 0x0072 && QGPU_OP_PROG_BIND == 0x0073 &&
          QGPU_OP_PROG_ENV == 0x0074 && QGPU_OP_PROG_LOCAL == 0x0075,
          "opcodes PROG_* 0x70..0x75");
    CHECK(QGPU_LEN_PROG_CREATE == 3 && QGPU_LEN_PROG_STRING == 4 && QGPU_LEN_PROG == 2 &&
          QGPU_LEN_PROG_BIND == 3 && QGPU_LEN_PROG_PARAMS == 5, "longueurs PROG_*");
    CHECK(QGPU_SK_VERTEX_PROGRAM == 99 && QGPU_SK_FRAGMENT_PROGRAM == 100 &&
          QGPU_SK_COUNT == 162, "clés d'état 99, 100 ; QGPU_SK_COUNT %d (v21 : 162)", QGPU_SK_COUNT);
    CHECK(QGPU_VF_GEN(0) == 0x400 && QGPU_VF_GEN(15) == 0x2000000 && QGPU_VF_ALL == 0x3FFFFFFF &&
          QGPU_VF_MAX_WORDS == 111 && QGPU_VF_WORDS(VF_P2CG1) == 10 &&
          QGPU_VF_WORDS(QGPU_VF_POS(4) | 0x3FC | QGPU_VF_GEN_MASK) == 95,
          "bits de format génériques, QGPU_VF_WORDS");
    CHECK(qgpu_vf_offset(VF_P2CG1, (uint32_t)QGPU_VF_GEN(1)) == 6 &&
          qgpu_vf_offset(VF_P2CG1, (uint32_t)QGPU_VF_GEN(0)) == -1 &&
          qgpu_vf_offset(VF_P2C | (uint32_t)QGPU_VF_TEX(3) | (uint32_t)QGPU_VF_GEN(11),
                         (uint32_t)QGPU_VF_GEN(11)) == 10,
          "qgpu_vf_offset des génériques (après les textures)");
    CHECK(QGPU_CAP_PROGRAMS == 0x40 && QGPU_PT_VERTEX == 0x8620 && QGPU_PT_FRAGMENT == 0x8804 &&
          QGPU_MAX_PROG == 256 && QGPU_PROG_NONE == 0xFFFFFFFFu, "capacité, cibles, bornes (v21 : 256 programmes)");

    qgpu_core_reset(c);
    e.base = shmem; v.base = shmem;
    mat_ortho_px(m);
    mat_identity(mv);
    mat_rows(m, rows);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v16 : contexte (st %u)", st);

    /* triangle : couleur conventionnelle VERTE, générique 1 ROUGE */
    v.off = v.start = VTX_OFF;
    rv2cg(&v, 4, 4, 0, 1, 0, 1, 1, 0, 0, 1);
    rv2cg(&v, 60, 4, 0, 1, 0, 1, 1, 0, 0, 1);
    rv2cg(&v, 4, 20, 0, 1, 0, 1, 1, 0, 0, 1);
    packed = v.off - v.start;
    (void)packed;

    if (!has) {
        e.off = e.start = CMD_OFF;
        prog_create(&e, 1, QGPU_PT_VERTEX);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BACKEND, "sans capacité : PROG_CREATE = BACKEND (st %u)", st);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_VERTEX_PROGRAM, 1);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BACKEND && c->ctx[0].st.v[QGPU_SK_VERTEX_PROGRAM] == 0,
              "sans capacité : activer = BACKEND, rien d'écrit (st %u)", st);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_VERTEX_PROGRAM, 0);
        state(&e, QGPU_SK_FRAGMENT_PROGRAM, 0);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK, "sans capacité : poser 0 est accepté (st %u)", st);
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2CG1, 3, QGPU_IDX_NONE, 0);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
        readback_cmd(&e, 1);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG && c->status_pc == QGPU_LEN_CLEAR &&
              px(shmem, 30, 8) == 0x00FF00,
              "sans capacité : format générique = BAD_ARG non fatal, le CLEAR suivant "
              "s'exécute (st %u pc %u %06x)", st, c->status_pc, px(shmem, 30, 8));
        return;
    }

    /* (a) programme de sommets : MVP par program.env, couleur = attrib[1] × local[0] */
    e.off = e.start = CMD_OFF;
    prog_create(&e, 1, QGPU_PT_VERTEX);
    prog_string(&e, shmem, &arena, 1, vp_env);
    prog_params(&e, shmem, &arena, QGPU_OP_PROG_ENV, QGPU_PT_VERTEX, 0, 4, rows);
    prog_params(&e, shmem, &arena, QGPU_OP_PROG_LOCAL, 1, 0, 1, one);
    prog_bind(&e, QGPU_PT_VERTEX, 1);
    state(&e, QGPU_SK_VERTEX_PROGRAM, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2CG1, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000 && px(shmem, 8, 30) == 0x0000FF,
          "(a) vp : env = MVP, attrib[1] rouge, retournement y : %06x %06x (st %u pc %u)",
          px(shmem, 30, 8), px(shmem, 8, 30), st, c->status_pc);

    /* (b) local[0] change → la couleur suit (paramètre local poussé) */
    e.off = e.start = CMD_OFF;
    prog_params(&e, shmem, &arena, QGPU_OP_PROG_LOCAL, 1, 0, 1, blue);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2CG1, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0x000000,
          "(b) program.local remis : rouge × (0,0,1) = noir : %06x (st %u)", px(shmem, 30, 8), st);

    /* (c) clé à 0 : pipeline fixe, couleur conventionnelle verte, générique ignoré */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_VERTEX_PROGRAM, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2CG1, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0x00FF00 && px(shmem, 8, 30) == 0x0000FF,
          "(c) clé à 0 : pipeline fixe, vert : %06x %06x (st %u)",
          px(shmem, 30, 8), px(shmem, 8, 30), st);

    /* (d) programme de fragments : couleur = program.env[0] de la cible fragments */
    e.off = e.start = CMD_OFF;
    prog_create(&e, 2, QGPU_PT_FRAGMENT);
    prog_string(&e, shmem, &arena, 2, fp_env);
    prog_params(&e, shmem, &arena, QGPU_OP_PROG_ENV, QGPU_PT_FRAGMENT, 0, 1, yellow);
    prog_bind(&e, QGPU_PT_FRAGMENT, 2);
    state(&e, QGPU_SK_FRAGMENT_PROGRAM, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2CG1, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFFFF00 && px(shmem, 8, 30) == 0x0000FF,
          "(d) fp : env[0] jaune : %06x %06x (st %u)", px(shmem, 30, 8), px(shmem, 8, 30), st);
    e.off = e.start = CMD_OFF;
    prog_params(&e, shmem, &arena, QGPU_OP_PROG_ENV, QGPU_PT_FRAGMENT, 0, 1, cyan);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2CG1, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0x00FFFF,
          "(d) fp : env[0] remis, cyan : %06x (st %u)", px(shmem, 30, 8), st);

    /* (d bis) fragment.position sous programme de fragments (vitres de DOOM 3,
       24/09) : y est retourné pour suivre la convention de l'invité (ligne 0
       en haut = y de fenêtre GL le plus grand). Gris = y / 64 : clair en
       haut, sombre en bas. */
    if (has) {
        static const char fp_fpos[] =
            "!!ARBfp1.0\n"
            "# commentaire avant l'instruction\n"
            "MUL result.color, fragment.position.y, {0.015625, 0.015625, 0.015625, 1.0};\n"
            "END\n";
        uint32_t top, bot;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 3, QGPU_PT_FRAGMENT);
        prog_string(&e, shmem, &arena, 3, fp_fpos);
        prog_bind(&e, QGPU_PT_FRAGMENT, 3);
        v.off = v.start = VTX_OFF;
        rv2cg(&v, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1);
        rv2cg(&v, 128, 0, 1, 1, 1, 1, 0, 0, 0, 1);
        rv2cg(&v, 0, 128, 1, 1, 1, 1, 0, 0, 0, 1);
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2CG1, 3, QGPU_IDX_NONE, 0);
        readback_cmd(&e, 1);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        top = px(shmem, 8, 4) & 0xFF; bot = px(shmem, 8, 60) & 0xFF;
        CHECK(st == QGPU_ST_OK && top > 0xC0 && bot < 0x30,
              "(d bis) fragment.position.y retourné : haut %02x bas %02x (st %u)", top, bot, st);
        /* remettre l'état des épreuves suivantes : programme 2 lié, objet 3
           détruit, sommets d'origine (vert, générique 1 rouge) */
        e.off = e.start = CMD_OFF;
        prog_bind(&e, QGPU_PT_FRAGMENT, 2);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_DESTROY, QGPU_LEN_PROG)); emit(&e, 3);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        v.off = v.start = VTX_OFF;
        rv2cg(&v, 4, 4, 0, 1, 0, 1, 1, 0, 0, 1);
        rv2cg(&v, 60, 4, 0, 1, 0, 1, 1, 0, 0, 1);
        rv2cg(&v, 4, 20, 0, 1, 0, 1, 1, 0, 0, 1);
    }

    /* (e) les deux ensemble : vp (couleur attrib × local, ignorée) + fp (env) */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_VERTEX_PROGRAM, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2CG1, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0x00FFFF && px(shmem, 8, 30) == 0x0000FF,
          "(e) vp + fp : %06x %06x (st %u)", px(shmem, 30, 8), px(shmem, 8, 30), st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_FRAGMENT_PROGRAM, 0);
    prog_bind(&e, QGPU_PT_VERTEX, QGPU_PROG_NONE);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "(e) délier (st %u)", st);

    /* (f) refus du compilateur : BAD_ARG NON FATAL, programme cassé */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_NOP, QGPU_LEN_NOP));
    prog_create(&e, 3, QGPU_PT_VERTEX);
    prog_string(&e, shmem, &arena, 3, vp_bad);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF00FF00, 1.0f);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG && c->status_pc == QGPU_LEN_NOP + QGPU_LEN_PROG_CREATE &&
          px(shmem, 30, 8) == 0x00FF00 && c->ctx[0].prg.prog[3].broken,
          "(f) texte refusé : BAD_ARG non fatal, pc %u, CLEAR exécuté, cassé (st %u %06x)",
          c->status_pc, st, px(shmem, 30, 8));
    e.off = e.start = CMD_OFF;
    prog_bind(&e, QGPU_PT_VERTEX, 3);
    state(&e, QGPU_SK_VERTEX_PROGRAM, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2CG1, 3, QGPU_IDX_NONE, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG && px(shmem, 30, 8) == 0x00FF00,
          "(f) dessin sous programme cassé : jeté, la suite s'exécute (st %u %06x)",
          st, px(shmem, 30, 8));
    /* un texte valide le répare */
    e.off = e.start = CMD_OFF;
    prog_string(&e, shmem, &arena, 3, vp_inv);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2CG1, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && !c->ctx[0].prg.prog[3].broken &&
          px(shmem, 30, 8) == 0x00FF00 && px(shmem, 8, 30) == 0x0000FF,
          "(g) ARB_position_invariant : matrices du contexte, vertex.color vert, "
          "retournement dans la projection : %06x %06x (st %u)",
          px(shmem, 30, 8), px(shmem, 8, 30), st);

    /* (h) attrib[0] EST la position : le champ de position porte n'importe quoi */
    v.off = v.start = VTX_OFF;
    rv2cg(&v, 500, 500, 0, 1, 0, 1, 4, 4, 0, 1);
    rv2cg(&v, 500, 500, 0, 1, 0, 1, 60, 4, 0, 1);
    rv2cg(&v, 500, 500, 0, 1, 0, 1, 4, 20, 0, 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C | (uint32_t)QGPU_VF_GEN(0), 3,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0x00FF00 && px(shmem, 8, 30) == 0x0000FF,
          "(h) QGPU_VF_GEN(0) est la position : %06x %06x (st %u)",
          px(shmem, 30, 8), px(shmem, 8, 30), st);

    /* (i) fautes d'arguments */
    e.off = e.start = CMD_OFF;
    prog_create(&e, 3, QGPU_PT_VERTEX);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_LIMIT, "(i) id déjà pris = LIMIT (st %u)", st);
    e.off = e.start = CMD_OFF;
    prog_bind(&e, QGPU_PT_FRAGMENT, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(i) lier un vp à la cible fragments = BAD_ARG (st %u)", st);
    e.off = e.start = CMD_OFF;
    prog_create(&e, QGPU_MAX_PROG, QGPU_PT_VERTEX);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(i) id hors bornes = BAD_ARG (st %u)", st);
    e.off = e.start = CMD_OFF;
    prog_params(&e, shmem, &arena, QGPU_OP_PROG_ENV, QGPU_PT_VERTEX, QGPU_MAX_PROG_PARAMS - 1, 2, rows);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(i) env au-delà de QGPU_MAX_PROG_PARAMS = BAD_ARG (st %u)", st);
    nan4[0] = qgpu_u2f(0x7FC00000); nan4[1] = nan4[2] = nan4[3] = 0;
    e.off = e.start = CMD_OFF;
    prog_params(&e, shmem, &arena, QGPU_OP_PROG_LOCAL, 3, 5, 1, nan4);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG && c->ctx[0].prg.prog[3].local_hi == 0,
          "(i) NaN dans un paramètre = BAD_ARG, rien d'écrit (st %u)", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_STRING, QGPU_LEN_PROG_STRING));
    emit(&e, 3); emit(&e, 64); emit(&e, SHMEM_SIZE - 32);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB, "(i) texte hors fenêtre = OOB (st %u)", st);
    e.off = e.start = CMD_OFF;
    prog_string(&e, shmem, &arena, 3, "!!ARBfp1.0\nEND\n");
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG && !c->ctx[0].prg.prog[3].broken,
          "(i) en-tête d'une autre cible = BAD_ARG, programme intact (st %u)", st);

    /* (j) détruire un programme lié le délie ; le contexte libère les siens */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_DESTROY, QGPU_LEN_PROG)); emit(&e, 3);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C | (uint32_t)QGPU_VF_GEN(0), 3,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && c->ctx[0].prg.bound[QGPU_PROG_VP] == -1 &&
          !c->ctx[0].prg.prog[3].used && px(shmem, 30, 8) == 0x00FF00,
          "(j) PROG_DESTROY d'un programme lié : délié, pipeline fixe (st %u %06x)",
          st, px(shmem, 30, 8));
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_DESTROY, QGPU_LEN_CTX)); emit(&e, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && !c->ctx[0].prg.prog[1].used && !c->ctx[0].prg.prog[2].used &&
          c->ctx[0].prg.prog[1].priv == NULL,
          "(j) CTX_DESTROY libère les programmes (st %u)", st);
}

/* QGPU_CAP_GEN_SIZES : génériques à taille déclarée (clé QGPU_SK_GEN_SIZES).
   Le format de DOOM 3 / Prey : position 3f, couleur, génériques 8 (2f),
   9 (3f), 10 (3f). Le cœur complète (y = 0, z = 0, w = 1) : le rendu doit
   être, au bit près, celui des mêmes sommets envoyés à 4 composantes. */
#define GS_FMT  (QGPU_VF_POS(3) | QGPU_VF_COLOR | (uint32_t)QGPU_VF_GEN(8) | \
                 (uint32_t)QGPU_VF_GEN(9) | (uint32_t)QGPU_VF_GEN(10))
#define GS_KEY  ((uint32_t)(QGPU_GS(8, 2) | QGPU_GS(9, 3) | QGPU_GS(10, 3)))

/* un sommet du format GS_FMT : `full` = génériques à 4 flottants (forme
   d'origine), sinon à la taille déclarée par GS_KEY */
static void gs_vertex(Emit *v, float x, float y, int full)
{
    static const float g8[4] = { 1.0f, 0.25f, 0.0f, 1.0f };
    static const float g9[4] = { 0.5f, 0.5f, 0.0f, 1.0f };
    static const float g10[4] = { 0.5f, 1.0f, 0.0f, 1.0f };
    int k;
    emitf(v, x); emitf(v, y); emitf(v, 0.0f);
    emitf(v, 0.0f); emitf(v, 0.0f); emitf(v, 0.0f); emitf(v, 1.0f);   /* couleur ignorée */
    for (k = 0; k < (full ? 4 : 2); k++) emitf(v, g8[k]);
    for (k = 0; k < (full ? 4 : 3); k++) emitf(v, g9[k]);
    for (k = 0; k < (full ? 4 : 3); k++) emitf(v, g10[k]);
}

/* [mode, n, voff, pas, format, ioff, itype, premier, nverts] au complet */
static void draw_raw_at(Emit *e, uint32_t count, uint32_t voff, uint32_t pas,
                        uint32_t fmt, uint32_t nverts, uint32_t itype, uint32_t ioff)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW));
    emit(e, QGPU_PRIM_MODE_TRIANGLES); emit(e, count); emit(e, voff); emit(e, pas);
    emit(e, fmt); emit(e, ioff); emit(e, itype); emit(e, 0); emit(e, nverts);
}

static void run_gensizes(QgpuCore *c, uint8_t *shmem)
{
    /* couleur = (a8.x, a9.w × a10.y, a8.z + a9.z, a8.w × a10.w) : les w
       et z complétés par le cœur y entrent tous */
    static const char vp_gs[] =
        "!!ARBvp1.0\n"
        "PARAM mvp[4] = { program.env[0..3] };\n"
        "TEMP t;\n"
        "DP4 result.position.x, mvp[0], vertex.position;\n"
        "DP4 result.position.y, mvp[1], vertex.position;\n"
        "DP4 result.position.z, mvp[2], vertex.position;\n"
        "DP4 result.position.w, mvp[3], vertex.position;\n"
        "MOV t.x, vertex.attrib[8].x;\n"
        "MUL t.y, vertex.attrib[9].w, vertex.attrib[10].y;\n"
        "ADD t.z, vertex.attrib[8].z, vertex.attrib[9].z;\n"
        "MUL t.w, vertex.attrib[8].w, vertex.attrib[10].w;\n"
        "MOV result.color, t;\n"
        "END\n";
    static const float xy[3][2] = { { 4, 4 }, { 60, 4 }, { 4, 40 } };
    static uint32_t ref[W * H];
    Emit e, v;
    float m[16], mv[16], rows[16];
    uint32_t st, arena = ARENA_OFF, packed, sw, voff, i, k;
    const uint32_t full_w = (uint32_t)QGPU_VF_WORDS(GS_FMT);
    bool has = (c->caps & QGPU_CAP_GEN_SIZES) != 0;
    int same;

    printf("-- génériques à taille déclarée (%s) --\n",
           has ? "QGPU_CAP_GEN_SIZES annoncé" : "non annoncé");
    sw = (uint32_t)QGPU_VF_WORDS_GS(GS_FMT, GS_KEY);
    CHECK(QGPU_CAP_GEN_SIZES == 0x80 && QGPU_SK_GEN_SIZES == 129 &&
          QGPU_PROTO_VERSION >= 17 && GS_KEY == 0x3E0000 &&
          QGPU_GS(3, 4) == 0 && QGPU_GS_COUNT(GS_KEY, 8) == 2 &&
          QGPU_GS_COUNT(GS_KEY, 9) == 3 && QGPU_GS_COUNT(GS_KEY, 7) == 4,
          "constantes : capacité 0x80, clé 129, 2 bits par générique (clé 0x%x)", GS_KEY);
    CHECK(full_w == 3 + 4 + 12 && sw == 3 + 4 + 2 + 3 + 3 &&
          QGPU_VF_WORDS_GS(GS_FMT, 0) == full_w &&
          /* codes des génériques ABSENTS du format : sans effet */
          QGPU_VF_WORDS_GS(GS_FMT, GS_KEY | 0xFFFF) == sw &&
          /* DOOM 3 en jeu : 3 + 4 + (2 + 3 + 3 + 3) = 18 mots au lieu de 23 + 4 */
          QGPU_VF_WORDS_GS(GS_FMT | (uint32_t)QGPU_VF_GEN(11), GS_KEY | QGPU_GS(11, 3)) == 18 &&
          QGPU_VF_WORDS(GS_FMT | (uint32_t)QGPU_VF_GEN(11)) == 23,
          "QGPU_VF_WORDS_GS : %u mots au lieu de %u", sw, full_w);
    CHECK(qgpu_vf_offset_gs(GS_FMT, GS_KEY, (uint32_t)QGPU_VF_GEN(8)) == 7 &&
          qgpu_vf_offset_gs(GS_FMT, GS_KEY, (uint32_t)QGPU_VF_GEN(9)) == 9 &&
          qgpu_vf_offset_gs(GS_FMT, GS_KEY, (uint32_t)QGPU_VF_GEN(10)) == 12 &&
          qgpu_vf_offset_gs(GS_FMT, 0, (uint32_t)QGPU_VF_GEN(10)) ==
              qgpu_vf_offset(GS_FMT, (uint32_t)QGPU_VF_GEN(10)) &&
          qgpu_vf_offset(GS_FMT, (uint32_t)QGPU_VF_GEN(10)) == 15 &&
          qgpu_vf_offset_gs(GS_FMT, GS_KEY, (uint32_t)QGPU_VF_GEN(11)) == -1,
          "qgpu_vf_offset_gs : génériques 8, 9, 10 en 7, 9, 12");
    CHECK(has == ((c->caps & QGPU_CAP_PROGRAMS) != 0),
          "capacité annoncée si et seulement si QGPU_CAP_PROGRAMS (caps 0x%x)", c->caps);

    qgpu_core_reset(c);
    e.base = shmem; v.base = shmem;
    mat_ortho_px(m);
    mat_identity(mv);
    mat_rows(m, rows);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && c->ctx[0].st.v[QGPU_SK_GEN_SIZES] == 0,
          "contexte, clé initiale 0 (st %u)", st);

    if (!has) {
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_GEN_SIZES, GS_KEY);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BACKEND && c->ctx[0].st.v[QGPU_SK_GEN_SIZES] == 0,
              "sans capacité : poser une taille = BACKEND, rien d'écrit (st %u)", st);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_GEN_SIZES, 0);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK, "sans capacité : poser 0 est accepté (st %u)", st);
        return;
    }

    /* (a) référence : génériques à 4 flottants, clé à 0 (la forme v16/v17) */
    v.off = v.start = VTX_OFF;
    for (k = 0; k < 3; k++) gs_vertex(&v, xy[k][0], xy[k][1], 1);
    e.off = e.start = CMD_OFF;
    prog_create(&e, 1, QGPU_PT_VERTEX);
    prog_string(&e, shmem, &arena, 1, vp_gs);
    prog_params(&e, shmem, &arena, QGPU_OP_PROG_ENV, QGPU_PT_VERTEX, 0, 4, rows);
    prog_bind(&e, QGPU_PT_VERTEX, 1);
    state(&e, QGPU_SK_VERTEX_PROGRAM, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, GS_FMT, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    for (i = 0; i < W * H; i++) ref[i] = qgpu_ld32(shmem + RB_OFF + i * 4);
    CHECK(st == QGPU_ST_OK && pxa(shmem, 20, 8) == 0xFFFFFF00u && px(shmem, 50, 50) == 0x0000FF,
          "(a) référence 4 composantes : %08x %06x (st %u pc %u)",
          pxa(shmem, 20, 8), px(shmem, 50, 50), st, c->status_pc);

#define GS_SAME() do { same = 1; for (i = 0; i < W * H; i++) \
        if (qgpu_ld32(shmem + RB_OFF + i * 4) != ref[i]) { same = 0; break; } } while (0)

    /* (b) mêmes sommets à la taille déclarée : même image au bit près */
    v.off = v.start = VTX_OFF;
    for (k = 0; k < 3; k++) gs_vertex(&v, xy[k][0], xy[k][1], 0);
    packed = v.off - v.start;
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_GEN_SIZES, GS_KEY);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, GS_FMT, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    GS_SAME();
    CHECK(st == QGPU_ST_OK && packed == 3 * sw * 4 && same && pxa(shmem, 20, 8) == 0xFFFFFF00u,
          "(b) %u mots par sommet, image identique à la référence : %d %08x (st %u pc %u)",
          sw, same, pxa(shmem, 20, 8), st, c->status_pc);
    /* ce que le backend a reçu : la forme à 4 composantes, complétée */
    {
        const float *d = c->vbuf + 2 * full_w;          /* sommet 2 */
        CHECK(d[0] == 4.0f && d[1] == 40.0f &&
              d[7] == 1.0f && d[8] == 0.25f && d[9] == 0.0f && d[10] == 1.0f &&
              d[11] == 0.5f && d[12] == 0.5f && d[13] == 0.0f && d[14] == 1.0f &&
              d[15] == 0.5f && d[16] == 1.0f && d[17] == 0.0f && d[18] == 1.0f,
              "(b) sommets remis au backend : génériques complétés (0, 1)");
    }

    /* (c) codes posés pour des génériques ABSENTS du format : ignorés */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_GEN_SIZES, GS_KEY | 0xFFFFu | 0xC0000000u);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, GS_FMT, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    GS_SAME();
    CHECK(st == QGPU_ST_OK && same, "(c) codes des génériques absents ignorés (st %u)", st);

    /* (d) pas explicite : = déclaré accepté, < déclaré refusé, > déclaré
       (bourrage) accepté */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_GEN_SIZES, GS_KEY);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw_at(&e, 3, VTX_OFF, sw, GS_FMT, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    GS_SAME();
    CHECK(st == QGPU_ST_OK && same, "(d) pas explicite = %u (st %u)", sw, st);
    e.off = e.start = CMD_OFF;
    draw_raw_at(&e, 3, VTX_OFF, sw - 1, GS_FMT, 3, QGPU_IDX_NONE, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(d) pas %u < format déclaré = BAD_ARG (st %u)", sw - 1, st);
    v.off = v.start = VTX_OFF;
    for (k = 0; k < 3; k++) {
        gs_vertex(&v, xy[k][0], xy[k][1], 0);
        emitf(&v, 1e30f); emitf(&v, 1e30f);            /* bourrage jamais lu */
    }
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw_at(&e, 3, VTX_OFF, sw + 2, GS_FMT, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    GS_SAME();
    CHECK(st == QGPU_ST_OK && same, "(d) pas %u (bourrage) (st %u)", sw + 2, st);

    /* (e) indexé ÉPARS (conversion en suivant les indices) : sommets 0, 9, 4
       d'un tableau de 10, les autres hors de l'image */
    v.off = v.start = VTX_OFF;
    for (k = 0; k < 10; k++) {
        if (k == 0)      gs_vertex(&v, xy[0][0], xy[0][1], 0);
        else if (k == 9) gs_vertex(&v, xy[1][0], xy[1][1], 0);
        else if (k == 4) gs_vertex(&v, xy[2][0], xy[2][1], 0);
        else             gs_vertex(&v, 500, 500, 0);
    }
    qgpu_st32(shmem + VTX_OFF + 0x2000, 0);
    qgpu_st32(shmem + VTX_OFF + 0x2004, 9);
    qgpu_st32(shmem + VTX_OFF + 0x2008, 4);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw_at(&e, 3, VTX_OFF, 0, GS_FMT, 10, QGPU_IDX_U32, VTX_OFF + 0x2000);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    GS_SAME();
    CHECK(st == QGPU_ST_OK && same, "(e) indexé épars, tailles déclarées (st %u pc %u)",
          st, c->status_pc);

    /* (f) bornes comptées en mots DÉCLARÉS : trois sommets collés à la fin de
       BAR0 passent (ils déborderaient à 4 composantes), un mot plus loin = OOB */
    voff = SHMEM_SIZE - 3 * sw * 4;
    v.off = v.start = voff;
    for (k = 0; k < 3; k++) gs_vertex(&v, xy[k][0], xy[k][1], 0);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw_at(&e, 3, voff, 0, GS_FMT, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    GS_SAME();
    CHECK(st == QGPU_ST_OK && same, "(f) sommets déclarés jusqu'au dernier mot de BAR0 (st %u)", st);
    e.off = e.start = CMD_OFF;
    draw_raw_at(&e, 3, voff + 4, 0, GS_FMT, 3, QGPU_IDX_NONE, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB, "(f) un mot plus loin : OOB (st %u)", st);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_GEN_SIZES, 0);
    draw_raw_at(&e, 3, voff, 0, GS_FMT, 3, QGPU_IDX_NONE, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB,
          "(f) clé remise à 0 : les mêmes octets lus à 4 composantes = OOB (st %u)", st);

    /* (g) DRAW_RAW_BUF : tampon hôte rempli à la taille déclarée */
    v.off = v.start = VTX_OFF;
    for (k = 0; k < 3; k++) gs_vertex(&v, xy[k][0], xy[k][1], 0);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
    emit(&e, 10); emit(&e, packed);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA));
    emit(&e, 10); emit(&e, 0); emit(&e, VTX_OFF); emit(&e, packed);
    state(&e, QGPU_SK_GEN_SIZES, GS_KEY);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw_buf(&e, QGPU_PRIM_MODE_TRIANGLES, 3, 10, 0, GS_FMT,
                 QGPU_BUF_SHMEM, 0, QGPU_IDX_NONE, 3);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    GS_SAME();
    CHECK(st == QGPU_ST_OK && same, "(g) DRAW_RAW_BUF à la taille déclarée (st %u pc %u)",
          st, c->status_pc);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_GEN_SIZES, 0);
    draw_raw_buf(&e, QGPU_PRIM_MODE_TRIANGLES, 3, 10, 0, GS_FMT,
                 QGPU_BUF_SHMEM, 0, QGPU_IDX_NONE, 3);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB, "(g) le même tampon lu à 4 composantes déborde : OOB (st %u)", st);

    /* (h) non-régression : clé à 0, forme 4 composantes, même image ; la clé
       est un état DU CONTEXTE (un contexte neuf part de 0) */
    v.off = v.start = VTX_OFF;
    for (k = 0; k < 3; k++) gs_vertex(&v, xy[k][0], xy[k][1], 1);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, GS_FMT, 3, QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    state(&e, QGPU_SK_GEN_SIZES, GS_KEY);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    GS_SAME();
    CHECK(st == QGPU_ST_OK && same && c->ctx[0].st.v[QGPU_SK_GEN_SIZES] == GS_KEY &&
          c->ctx[1].st.v[QGPU_SK_GEN_SIZES] == 0,
          "(h) clé à 0 : forme 4 composantes inchangée ; clé propre au contexte (st %u)", st);

    /* (i) un format SANS générique ignore la clé (pipeline fixe, P3 + couleur) */
    v.off = v.start = VTX_OFF;
    for (k = 0; k < 3; k++) rv3c(&v, xy[k][0], xy[k][1], 0, 0, 1, 0, 1);
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_VERTEX_PROGRAM, 0);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, QGPU_VF_POS(3) | QGPU_VF_COLOR, 3,
             QGPU_IDX_NONE, 0);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 20, 8) == 0x00FF00,
          "(i) format sans générique : clé sans effet, vert %06x (st %u)", px(shmem, 20, 8), st);
#undef GS_SAME
}

/* ═══════════════════════ v18 : DRAW_NATIVE ══════════════════════════════════
 *
 * Les sommets de DOOM 3 tels qu'idTech4 les met dans ses VBO (idDrawVert,
 * 60 octets, grand-boutistes) : xyz 3f @0, st 2f @12, normale 3f @20,
 * tangentes 3f @32 et @44, couleur 4ub @56. Le cœur les convertit ; la preuve
 * est que le rendu est, au bit près, celui d'un DRAW_RAW construit à la main
 * avec les mêmes valeurs, et que le tableau remis au backend est le même.
 */
#define NAT_DESC_OFF   0x30000u
#define NAT_STAGE_OFF  0x40000u     /* sommets préparés avant BUF_SUBDATA */
#define NAT_IDX_OFF    0x3F000u     /* indices dans BAR0 */
#define IDV            60u          /* sizeof(idDrawVert) */

static void nat_desc(uint8_t *shmem, uint32_t k, uint32_t code, uint32_t buf,
                     uint32_t off, uint32_t stride, uint32_t type, uint32_t sz)
{
    uint8_t *d = shmem + NAT_DESC_OFF + k * QGPU_NATIVE_DESC_WORDS * 4;
    qgpu_st32(d, code); qgpu_st32(d + 4, buf); qgpu_st32(d + 8, off);
    qgpu_st32(d + 12, stride); qgpu_st32(d + 16, type); qgpu_st32(d + 20, sz);
}

static void draw_native(Emit *e, uint32_t mode, uint32_t count, uint32_t ibuf,
                        uint32_t ioff, uint32_t itype, uint32_t first,
                        uint32_t nattr, uint32_t aoff)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_DRAW_NATIVE, QGPU_LEN_DRAW_NATIVE));
    emit(e, mode); emit(e, count); emit(e, ibuf); emit(e, ioff); emit(e, itype);
    emit(e, first); emit(e, nattr); emit(e, aoff);
}

/* BUF_CREATE (si size) + BUF_SUBDATA depuis NAT_STAGE_OFF */
static void nat_buf(Emit *e, uint32_t id, uint32_t size, uint32_t len)
{
    if (size) {
        emit(e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
        emit(e, id); emit(e, size);
    }
    emit(e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA));
    emit(e, id); emit(e, 0); emit(e, NAT_STAGE_OFF); emit(e, len);
}

static void stf(uint8_t *p, float f) { qgpu_st32(p, qgpu_f2u(f)); }

/* les quatre sommets du quad : positions, st, normale, tangente, couleur */
static const float nat_xy[4][2] = { { 4, 4 }, { 60, 4 }, { 60, 60 }, { 4, 60 } };
static const float nat_st[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
static const uint8_t nat_rgba[4][4] = {
    { 255, 255, 255, 255 }, { 255, 128, 64, 255 }, { 128, 255, 64, 255 }, { 64, 128, 255, 255 }
};
static void nat_norm(int i, float *n) { n[0] = 0.25f * i; n[1] = 0.5f; n[2] = 1.0f; }
static void nat_tan(int i, float *t) { t[0] = 1.0f; t[1] = i / 3.0f; t[2] = 0.75f; }

/* un idDrawVert du quad (sommet q) à p ; q < 0 : tout NaN */
static void idvert(uint8_t *p, int q)
{
    float n[3], t[3];
    uint32_t j;
    if (q < 0) {
        for (j = 0; j < IDV; j += 4) qgpu_st32(p + j, 0x7FC00000u);
        return;
    }
    nat_norm(q, n); nat_tan(q, t);
    stf(p, nat_xy[q][0]); stf(p + 4, nat_xy[q][1]); stf(p + 8, 0.0f);
    stf(p + 12, nat_st[q][0]); stf(p + 16, nat_st[q][1]);
    for (j = 0; j < 3; j++) stf(p + 20 + j * 4, n[j]);
    for (j = 0; j < 3; j++) stf(p + 32 + j * 4, t[j]);
    for (j = 0; j < 3; j++) stf(p + 44 + j * 4, -t[j]);
    memcpy(p + 56, nat_rgba[q], 4);
}

/* la table idDrawVert du pipeline fixe : position, couleur, st */
static uint32_t nat_desc_fixed(uint8_t *shmem, uint32_t buf, uint32_t off, uint32_t stride)
{
    nat_desc(shmem, 0, QGPU_NA_POSITION, buf, off, stride, QGPU_NT_FLOAT, 3);
    nat_desc(shmem, 1, QGPU_NA_COLOR, buf, off + 56, stride, QGPU_NT_UBYTE, 4 | QGPU_NA_NORMALIZED);
    nat_desc(shmem, 2, QGPU_NA_TEX(0), buf, off + 12, stride, QGPU_NT_FLOAT, 2);
    return 3;
}

/* sommet DRAW_RAW équivalent : POS(3) | COLOR | TEX(0) */
#define NAT_FMT_FIXED  ((uint32_t)QGPU_VF_POS(3) | QGPU_VF_COLOR | (uint32_t)QGPU_VF_TEX(0))
static void nat_ref_fixed(Emit *v, int q)
{
    uint32_t k;
    emitf(v, nat_xy[q][0]); emitf(v, nat_xy[q][1]); emitf(v, 0.0f);
    for (k = 0; k < 4; k++) emitf(v, (float)nat_rgba[q][k] / 255.0f);
    emitf(v, nat_st[q][0]); emitf(v, nat_st[q][1]); emitf(v, 0.0f); emitf(v, 1.0f);
}

/* ── v20 : SURF_TEX — surface hôte → niveau de texture (aglSurfaceTexture) ──
 *
 * Une surface 16×8 (celle d'un drawable hors écran) : deux lignes du HAUT en
 * bleu, le reste rouge. SURF_TEX en fait le niveau 0 d'une texture 2D, puis
 * d'une texture rectangle, sans la lier : la ligne 0 du niveau est la ligne du
 * HAUT de la surface (orientation d'aglSurfaceTexture, l'inverse de COPY_TEX).
 * Dessinée avec t = 0 en haut (y = 0 de l'invité), l'image est à l'endroit. */
static void run_v20(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v;
    uint32_t st, s1, s2, s3, s4, s5;
    const uint32_t *lv;

    printf("-- v20 : SURF_TEX --\n");
    CHECK(QGPU_OP_SURF_TEX == 0x001E && QGPU_LEN_SURF_TEX == 5,
          "SURF_TEX opcode 0x%x longueur %d", QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX);
    CHECK(QGPU_CAP_SURF_TEX == 0x400 && (QGPU_CAP_SURF_TEX & (QGPU_CAP_CLIENTS | QGPU_CAP_NATIVE)) == 0,
          "QGPU_CAP_SURF_TEX=0x%x disjoint", QGPU_CAP_SURF_TEX);
    CHECK((c->caps & QGPU_CAP_SURF_TEX) != 0, "SURF_TEX annoncé par le cœur (caps 0x%x)", c->caps);

    qgpu_core_reset(c);
    e.base = shmem; e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 5); emit(&e, 16); emit(&e, 8); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 5);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFFFF0000, 1.0f);
    state(&e, QGPU_SK_SCISSOR, 1);
    state(&e, QGPU_SK_SCISSOR_X, 0); state(&e, QGPU_SK_SCISSOR_Y, 0);
    state(&e, QGPU_SK_SCISSOR_W, 16); state(&e, QGPU_SK_SCISSOR_H, 2);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF0000FF, 1.0f);
    state(&e, QGPU_SK_SCISSOR, 0);
    /* la surface source n'est PLUS liée : SURF_TEX ne le demande pas */
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 50);
    tparam(&e, 50, QGPU_TP_MIN_FILTER, 0x2600);
    tparam(&e, 50, QGPU_TP_MAG_FILTER, 0x2600);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
    emit(&e, 50); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, 5);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    lv = qgpu_core_tex_px(c, 50, 0, 0);
    CHECK(st == QGPU_ST_OK && lv && c->tex[50].level[0][0].w == 16 && c->tex[50].level[0][0].h == 8 &&
          c->tex[50].level[0][0].fmt == 0x1908 &&
          (lv[0] & 0xFFFFFF) == 0x0000FF && (lv[7 * 16] & 0xFFFFFF) == 0xFF0000,
          "SURF_TEX 2D 16×8, ligne 0 = haut (bleu %06x), ligne 7 rouge (%06x), st %u",
          lv ? lv[0] & 0xFFFFFF : 0, lv ? lv[7 * 16] & 0xFFFFFF : 0, st);

    /* dessinée t = 0 en haut : bleu en haut de la surface 1, rouge en bas */
    e.off = e.start = CMD_OFF;
    v.base = shmem; v.off = v.start = VTX_OFF;
    tex_quad(&v, 1, 1, 1, 1, 1, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
    state(&e, QGPU_SK_TEXTURE, 1);
    state(&e, QGPU_SK_TEX_BIND, 50);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW));
    emit(&e, 6); emit(&e, VTX_OFF);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 8, 4) == 0x0000FF && px(shmem, 8, 60) == 0xFF0000,
          "SURF_TEX échantillonnée : haut %06x (bleu), bas %06x (rouge), st %u",
          px(shmem, 8, 4), px(shmem, 8, 60), st);

    /* la surface change, la texture non (copie), jusqu'au SURF_TEX suivant */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 5);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    lv = qgpu_core_tex_px(c, 50, 0, 0);
    CHECK(st == QGPU_ST_OK && lv && (lv[0] & 0xFFFFFF) == 0x0000FF,
          "SURF_TEX est une copie : texture inchangée après effacement de la surface (%06x)",
          lv ? lv[0] & 0xFFFFFF : 0);

    /* rectangle : niveau 0 seulement ; cibles et objets vérifiés */
    e.off = e.start = CMD_OFF;
    tcreate3(&e, 51, QGPU_TT_RECTANGLE);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
    emit(&e, 51); emit(&e, QGPU_TT_RECTANGLE); emit(&e, 0); emit(&e, 5);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    lv = qgpu_core_tex_px(c, 51, 0, 0);
    CHECK(st == QGPU_ST_OK && lv && (lv[3 * 16 + 5] & 0xFFFFFF) == 0x00FF00 &&
          c->tex[51].level[0][0].w == 16,
          "SURF_TEX rectangle : st %u texel %06x", st, lv ? lv[3 * 16 + 5] & 0xFFFFFF : 0);
    {   /* 02/11 : au-delà de QGPU_MAX_TEX_DIM, le rectangle suit la surface (texture
           d'export sous Quartz Extreme), le 2D reste refusé. */
        uint32_t st_large, st_large2d, st_trop;
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
        emit(&e, 6); emit(&e, QGPU_MAX_TEX_DIM + 1); emit(&e, 4); emit(&e, QGPU_FMT_XRGB8888);
        tcreate3(&e, 53, QGPU_TT_RECTANGLE);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
        emit(&e, 53); emit(&e, QGPU_TT_RECTANGLE); emit(&e, 0); emit(&e, 6);
        st_large = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        e.off = e.start = CMD_OFF;
        tcreate3(&e, 54, QGPU_TT_2D);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
        emit(&e, 54); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, 6);
        st_large2d = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
        emit(&e, 7); emit(&e, QGPU_MAX_SURF_DIM + 1); emit(&e, 4); emit(&e, QGPU_FMT_XRGB8888);
        st_trop = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st_large == QGPU_ST_OK &&
              c->tex[53].level[0][0].w == QGPU_MAX_TEX_DIM + 1 &&
              st_large2d == QGPU_ST_BAD_ARG && st_trop == QGPU_ST_BAD_ARG,
              "SURF_TEX large : rectangle st %u, 2D st %u, surface trop large st %u",
              st_large, st_large2d, st_trop);
    }
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
    emit(&e, 51); emit(&e, QGPU_TT_RECTANGLE); emit(&e, 1); emit(&e, 5);
    s1 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
    emit(&e, 51); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, 5);
    s2 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
    emit(&e, 50); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, 77);
    s3 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
    emit(&e, 99); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, 5);
    s4 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    e.off = e.start = CMD_OFF;
    tcreate3(&e, 52, QGPU_TT_3D);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
    emit(&e, 52); emit(&e, QGPU_TT_3D); emit(&e, 0); emit(&e, 5);
    s5 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(s1 == QGPU_ST_BAD_ARG && s2 == QGPU_ST_BAD_ARG && s3 == QGPU_ST_BAD_ARG &&
          s4 == QGPU_ST_BAD_ARG && (s5 == QGPU_ST_BAD_ARG || s5 == QGPU_ST_BACKEND),
          "SURF_TEX refusés : niveau 1 d'un rectangle %u, cible ≠ %u, surface inconnue %u, "
          "texture inconnue %u, 3D %u", s1, s2, s3, s4, s5);

    /* TEX_READBACK (outil de vidage) : le niveau de la texture 2D 50 */
    CHECK(QGPU_OP_TEX_READBACK == 0x001F && QGPU_LEN_TEX_READBACK == 6 &&
          (c->caps & QGPU_CAP_TEX_READBACK),
          "TEX_READBACK opcode 0x%x longueur %d, annoncé (caps 0x%x)",
          QGPU_OP_TEX_READBACK, QGPU_LEN_TEX_READBACK, c->caps);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_READBACK, QGPU_LEN_TEX_READBACK));
    emit(&e, 50); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, RB_OFF); emit(&e, 16 + 16 * 8 * 4);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && qgpu_ld32(shmem + RB_OFF) == 16 && qgpu_ld32(shmem + RB_OFF + 4) == 8 &&
          qgpu_ld32(shmem + RB_OFF + 8) == 1 && qgpu_ld32(shmem + RB_OFF + 12) == 0x1908 &&
          (qgpu_ld32(shmem + RB_OFF + 16) & 0xFFFFFF) == 0x0000FF &&
          (qgpu_ld32(shmem + RB_OFF + 16 + 7 * 16 * 4) & 0xFFFFFF) == 0xFF0000,
          "TEX_READBACK 16×8 : en-tête %u×%u×%u fmt %x, texel 0 %06x, ligne 7 %06x (st %u)",
          qgpu_ld32(shmem + RB_OFF), qgpu_ld32(shmem + RB_OFF + 4), qgpu_ld32(shmem + RB_OFF + 8),
          qgpu_ld32(shmem + RB_OFF + 12), qgpu_ld32(shmem + RB_OFF + 16) & 0xFFFFFF,
          qgpu_ld32(shmem + RB_OFF + 16 + 7 * 16 * 4) & 0xFFFFFF, st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_READBACK, QGPU_LEN_TEX_READBACK));
    emit(&e, 50); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, RB_OFF); emit(&e, 64);
    s1 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_READBACK, QGPU_LEN_TEX_READBACK));
    emit(&e, 50); emit(&e, QGPU_TT_2D); emit(&e, 3); emit(&e, RB_OFF); emit(&e, 64);
    s2 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(s1 == QGPU_ST_BAD_ARG && s2 == QGPU_ST_OK && qgpu_ld32(shmem + RB_OFF) == 0,
          "TEX_READBACK : taille max trop petite refusée (%u), niveau absent 0×0 (%u)", s1, s2);

    /* 28/10 : fenêtre de lignes (vidage par bandes) — lignes 6..7 seules,
       en-tête du niveau entier ; lignes = 0 : l'en-tête seul ; hors du niveau
       refusé */
    CHECK(c->caps & QGPU_CAP_TEX_READBACK_ROWS, "TEX_READBACK par lignes annoncé (caps 0x%x)", c->caps);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_READBACK, QGPU_LEN_TEX_READBACK_ROWS));
    emit(&e, 50); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, RB_OFF); emit(&e, 16 + 2 * 16 * 4);
    emit(&e, 6); emit(&e, 2);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && qgpu_ld32(shmem + RB_OFF) == 16 && qgpu_ld32(shmem + RB_OFF + 4) == 8 &&
          (qgpu_ld32(shmem + RB_OFF + 16 + 1 * 16 * 4) & 0xFFFFFF) == 0xFF0000,
          "TEX_READBACK lignes 6..7 : en-tête %u×%u, ligne 7 %06x (st %u)",
          qgpu_ld32(shmem + RB_OFF), qgpu_ld32(shmem + RB_OFF + 4),
          qgpu_ld32(shmem + RB_OFF + 16 + 1 * 16 * 4) & 0xFFFFFF, st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_READBACK, QGPU_LEN_TEX_READBACK_ROWS));
    emit(&e, 50); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, RB_OFF); emit(&e, 16);
    emit(&e, 0); emit(&e, 0);
    s1 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_READBACK, QGPU_LEN_TEX_READBACK_ROWS));
    emit(&e, 50); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, RB_OFF); emit(&e, 4096);
    emit(&e, 7); emit(&e, 2);
    s2 = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(s1 == QGPU_ST_OK && qgpu_ld32(shmem + RB_OFF + 4) == 8 && s2 == QGPU_ST_BAD_ARG,
          "TEX_READBACK : en-tête seul (%u), fenêtre hors du niveau refusée (%u)", s1, s2);

    /* 27/09 : cibles échantillonnées par un programme de fragments, par unité
       (une unité lue sans texture rend la texture 0, pas la dernière liée) */
    if (c->caps & QGPU_CAP_PROGRAMS) {
        static const char fp_rect[] =
            "!!ARBfp1.0\n"
            "TEMP a, b;\n"
            "TEX a, fragment.texcoord[0], texture[1], 2D;\n"
            "TEX b, fragment.texcoord[1], texture [3] , RECT;\n"
            "ADD result.color, a, b;\n"
            "END\n";
        uint32_t arena = ARENA_OFF;
        const QgpuProgram *pg;
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
        prog_create(&e, 4, QGPU_PT_FRAGMENT);
        prog_string(&e, shmem, &arena, 4, fp_rect);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        pg = &c->ctx[0].prg.prog[4];
        CHECK(st == QGPU_ST_OK && pg->fp_samples[1] == QGPU_FPS_2D && pg->fp_samples[3] == QGPU_FPS_RECT &&
              !pg->fp_samples[0] && !pg->fp_samples[2],
              "fp : cibles échantillonnées par unité %02x %02x %02x %02x (st %u)",
              pg->fp_samples[0], pg->fp_samples[1], pg->fp_samples[2], pg->fp_samples[3], st);
    }
    qgpu_core_reset(c);
}

static void run_v19(QgpuCore *c, uint8_t *shmem);
static void run_a6(QgpuCore *c, uint8_t *shmem);
static void run_native(QgpuCore *c, uint8_t *shmem)
{
    static const char vp_nat[] =
        "!!ARBvp1.0\n"
        "PARAM mvp[4] = { program.env[0..3] };\n"
        "TEMP t;\n"
        "DP4 result.position.x, mvp[0], vertex.position;\n"
        "DP4 result.position.y, mvp[1], vertex.position;\n"
        "DP4 result.position.z, mvp[2], vertex.position;\n"
        "DP4 result.position.w, mvp[3], vertex.position;\n"
        "MOV t.x, vertex.attrib[8].x;\n"
        "ADD t.y, vertex.attrib[9].x, vertex.attrib[8].z;\n"
        "MUL t.z, vertex.attrib[10].y, vertex.attrib[10].w;\n"
        "MUL t.w, vertex.attrib[8].w, vertex.attrib[9].w;\n"
        "MOV result.color, t;\n"
        "END\n";
    static const uint32_t texels[4] = { 0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFFFF };
    static const uint16_t quad_idx[6] = { 0, 1, 2, 0, 2, 3 };
    static uint32_t ref[W * H], ref_arr[W * H], ref_tri[W * H];
    static float ref_vb[4 * 11];
    Emit e, v, t;
    float m[16], mv[16], rows[16];
    uint32_t st, i, k, n, arena = ARENA_OFF;
    const uint32_t fw = (uint32_t)QGPU_VF_WORDS(NAT_FMT_FIXED);
    bool progs = (c->caps & QGPU_CAP_PROGRAMS) != 0;
    int same;

#define NAT_SAME(r) do { same = 1; for (i = 0; i < W * H; i++) \
        if (qgpu_ld32(shmem + RB_OFF + i * 4) != (r)[i]) { same = 0; break; } } while (0)
#define NAT_RUN() (st = qgpu_core_execute(c, CMD_OFF, e.off - e.start))

    printf("-- v18 : DRAW_NATIVE (%s) --\n",
           (c->caps & QGPU_CAP_NATIVE) ? "QGPU_CAP_NATIVE annoncé" : "non annoncé");
    /* (1) constantes */
    CHECK(QGPU_OP_DRAW_NATIVE == 0x005A && QGPU_LEN_DRAW_NATIVE == 9 &&
          QGPU_CAP_NATIVE == 0x100 && QGPU_PROTO_VERSION >= 18 &&
          (QGPU_CAP_NATIVE & (QGPU_CAP_SOFT | QGPU_CAP_GL | QGPU_CAP_OCCLUSION |
                              QGPU_CAP_ASYNC | QGPU_CAP_GL14 | QGPU_CAP_SCANOUT |
                              QGPU_CAP_PROGRAMS | QGPU_CAP_GEN_SIZES)) == 0,
          "opcode 0x%x longueur %d, capacité 0x%x, version %d", QGPU_OP_DRAW_NATIVE,
          QGPU_LEN_DRAW_NATIVE, QGPU_CAP_NATIVE, QGPU_PROTO_VERSION);
    CHECK(QGPU_NATIVE_MAX_ATTRS == 24 && QGPU_NATIVE_DESC_WORDS == 6 &&
          QGPU_NA_TEX(7) == 15 && QGPU_NA_GEN(0) == 16 && QGPU_NA_GEN(15) == 31 &&
          QGPU_NA_CODE_MAX == 31 && QGPU_NA_NORMALIZED == 0x100 &&
          QGPU_NT_BYTE == 0x1400 && QGPU_NT_FLOAT == 0x1406 && QGPU_NT_DOUBLE == 0x140A,
          "codes d'attribut, types GL, table de 24 × 6 mots");
    CHECK((c->caps & QGPU_CAP_NATIVE) != 0, "capacité annoncée par le cœur (caps 0x%x)", c->caps);

    qgpu_core_reset(c);
    e.base = shmem; v.base = shmem; t.base = shmem;
    mat_ortho_px(m);
    mat_identity(mv);
    mat_rows(m, rows);
    t.off = t.start = TEX_OFF;
    for (k = 0; k < 4; k++) emit(&t, texels[k]);
    for (k = 0; k < 4; k++) idvert(shmem + NAT_STAGE_OFF + k * IDV, (int)k);
    for (k = 0; k < 6; k++) qgpu_st16(shmem + NAT_STAGE_OFF + 0x1000 + k * 2, quad_idx[k]);
    for (k = 0; k < 6; k++) qgpu_st16(shmem + NAT_IDX_OFF + k * 2, quad_idx[k]);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 5);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 5); emit(&e, 0); emit(&e, 2); emit(&e, 2); emit(&e, 0x1908); emit(&e, TEX_OFF);
    tparam(&e, 5, QGPU_TP_MIN_FILTER, 0x2600);
    tparam(&e, 5, QGPU_TP_MAG_FILTER, 0x2600);
    state(&e, QGPU_SK_TEXTURE, 1);
    state(&e, QGPU_SK_TEX_BIND, 5);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x2100);            /* MODULATE */
    /* tampon 20 : les 4 idDrawVert ; tampon 21 : les indices U16 */
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
    emit(&e, 20); emit(&e, 4 * IDV);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA));
    emit(&e, 20); emit(&e, 0); emit(&e, NAT_STAGE_OFF); emit(&e, 4 * IDV);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
    emit(&e, 21); emit(&e, 12);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA));
    emit(&e, 21); emit(&e, 0); emit(&e, NAT_STAGE_OFF + 0x1000); emit(&e, 12);
    NAT_RUN();
    CHECK(st == QGPU_ST_OK, "contexte, texture 2×2, tampons 20 (idDrawVert) et 21 (indices) (st %u pc %u)",
          st, c->status_pc);

    /* ── (2) pipeline fixe : la référence DRAW_RAW construite à la main ── */
    v.off = v.start = VTX_OFF;
    for (k = 0; k < 4; k++) nat_ref_fixed(&v, (int)k);
    for (k = 0; k < 6; k++) qgpu_st16(shmem + IDX_OFF + k * 2, quad_idx[k]);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, NAT_FMT_FIXED, 4, QGPU_IDX_U16, IDX_OFF);
    readback_cmd(&e, 1);
    NAT_RUN();
    for (i = 0; i < W * H; i++) ref[i] = qgpu_ld32(shmem + RB_OFF + i * 4);
    memcpy(ref_vb, c->vbuf, sizeof(float) * 4 * fw);
    CHECK(st == QGPU_ST_OK && fw == 11 && px(shmem, 32, 32) != 0x102030 &&
          px(shmem, 1, 1) == 0x102030,
          "(2) référence DRAW_RAW : %06x au centre (st %u)", px(shmem, 32, 32), st);

    n = nat_desc_fixed(shmem, 20, 0, IDV);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
    draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, 21, 0, QGPU_IDX_U16, 0, n, NAT_DESC_OFF);
    readback_cmd(&e, 1);
    NAT_RUN();
    NAT_SAME(ref);
    CHECK(st == QGPU_ST_OK && same, "(2) DRAW_NATIVE idDrawVert, indices U16 hôte : image identique (st %u pc %u)",
          st, c->status_pc);
    CHECK(memcmp(c->vbuf, ref_vb, sizeof(float) * 4 * fw) == 0 &&
          c->ibuf[5] == 3 && c->vbuf[fw + 4] == 128.0f / 255.0f,
          "(2) sommets remis au backend identiques à DRAW_RAW (couleur 4ub → %g)",
          (double)c->vbuf[fw + 4]);

    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
    draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                n, NAT_DESC_OFF);
    readback_cmd(&e, 1);
    NAT_RUN();
    NAT_SAME(ref);
    CHECK(st == QGPU_ST_OK && same, "(2) indices dans BAR0 (QGPU_BUF_SHMEM) : image identique (st %u)", st);

    /* indices U32 dans le tampon hôte */
    for (k = 0; k < 6; k++) qgpu_st32(shmem + NAT_STAGE_OFF + 0x1000 + k * 4, quad_idx[k]);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
    emit(&e, 22); emit(&e, 24);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA));
    emit(&e, 22); emit(&e, 0); emit(&e, NAT_STAGE_OFF + 0x1000); emit(&e, 24);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
    draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, 22, 0, QGPU_IDX_U32, 0, n, NAT_DESC_OFF);
    readback_cmd(&e, 1);
    NAT_RUN();
    NAT_SAME(ref);
    CHECK(st == QGPU_ST_OK && same, "(2) indices U32 : image identique (st %u)", st);

    /* ── (4) pas > somme des attributs, offset non nul, sommets NaN non cités ──
       tampon 23 : 40 octets de tête, puis 7 sommets au pas de 72 (12 octets de
       bourrage NaN par sommet) ; sommets 1, 4 et 6 tout NaN, jamais cités. */
    {
        static const int slot[7] = { 0, -1, 1, 2, -1, 3, -1 };
        static const uint16_t idx4[6] = { 0, 2, 3, 0, 3, 5 };
        const uint32_t pas = 72, tete = 40, sz = tete + 7 * pas;
        for (i = 0; i < sz; i += 4) qgpu_st32(shmem + NAT_STAGE_OFF + i, 0x7FC00000u);
        for (k = 0; k < 7; k++) idvert(shmem + NAT_STAGE_OFF + tete + k * pas, slot[k]);
        for (k = 0; k < 6; k++) qgpu_st16(shmem + NAT_IDX_OFF + k * 2, idx4[k]);
        n = nat_desc_fixed(shmem, 23, tete, pas);
        e.off = e.start = CMD_OFF;
        nat_buf(&e, 23, sz, sz);
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                    n, NAT_DESC_OFF);
        readback_cmd(&e, 1);
        NAT_RUN();
        NAT_SAME(ref);
        CHECK(st == QGPU_ST_OK && same,
              "(4) pas 72, offset 40, sommets NaN non cités (bloc dense assaini) : image identique (st %u pc %u)",
              st, c->status_pc);

        /* épars : un triangle (sommets 0, 1, 2 du quad) cité aux sommets 7,
           40 et 90 d'un tampon de 100 sommets NaN ; plage 7..90 > 3 indices */
        v.off = v.start = VTX_OFF;
        for (k = 0; k < 3; k++) nat_ref_fixed(&v, (int)k);
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, NAT_FMT_FIXED, 3, QGPU_IDX_NONE, 0);
        readback_cmd(&e, 1);
        NAT_RUN();
        for (i = 0; i < W * H; i++) ref_tri[i] = qgpu_ld32(shmem + RB_OFF + i * 4);
        for (k = 0; k < 100; k++) {
            idvert(shmem + NAT_STAGE_OFF + k * IDV, k == 7 ? 0 : k == 40 ? 1 : k == 90 ? 2 : -1);
        }
        qgpu_st32(shmem + NAT_IDX_OFF, 7);
        qgpu_st32(shmem + NAT_IDX_OFF + 4, 40);
        qgpu_st32(shmem + NAT_IDX_OFF + 8, 90);
        n = nat_desc_fixed(shmem, 24, 0, IDV);
        e.off = e.start = CMD_OFF;
        nat_buf(&e, 24, 100 * IDV, 100 * IDV);
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 3, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U32, 0,
                    n, NAT_DESC_OFF);
        readback_cmd(&e, 1);
        NAT_RUN();
        NAT_SAME(ref_tri);
        CHECK(st == QGPU_ST_OK && same && px(shmem, 40, 8) != 0x102030 &&
              c->ibuf[0] == 0 && c->ibuf[1] == 33 && c->ibuf[2] == 83 &&
              c->vbuf[1 * fw] == 0.0f && c->vbuf[1 * fw + 3] == 0.0f,
              "(4) indices épars 7/40/90 : rebasés 0/33/83, seuls les cités convertis, "
              "image identique (st %u)", st);
    }

    /* ── (5) non indexé, premier > 0 : 3 sommets NaN puis le quad déroulé ── */
    {
        static const int unrolled[6] = { 0, 1, 2, 0, 2, 3 };
        v.off = v.start = VTX_OFF;
        for (k = 0; k < 6; k++) nat_ref_fixed(&v, unrolled[k]);
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, NAT_FMT_FIXED, 6, QGPU_IDX_NONE, 0);
        readback_cmd(&e, 1);
        NAT_RUN();
        for (i = 0; i < W * H; i++) ref_arr[i] = qgpu_ld32(shmem + RB_OFF + i * 4);
        for (k = 0; k < 3; k++) idvert(shmem + NAT_STAGE_OFF + k * IDV, -1);
        for (k = 0; k < 6; k++) idvert(shmem + NAT_STAGE_OFF + (3 + k) * IDV, unrolled[k]);
        idvert(shmem + NAT_STAGE_OFF + 9 * IDV, -1);
        n = nat_desc_fixed(shmem, 25, 0, IDV);
        e.off = e.start = CMD_OFF;
        nat_buf(&e, 25, 10 * IDV, 10 * IDV);
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, 0xDEADBEEFu, 0x12345u, QGPU_IDX_NONE, 3,
                    n, NAT_DESC_OFF);
        readback_cmd(&e, 1);
        NAT_RUN();
        NAT_SAME(ref_arr);
        CHECK(st == QGPU_ST_OK && same && px(shmem, 32, 32) != 0x102030,
              "(5) non indexé, premier = 3 (ibuf/ioff ignorés) : image identique (st %u pc %u)",
              st, c->status_pc);
    }

    /* ── (6) types : pas 0 (serré), entiers normalisés ou non, double ──
       tampon 26 : 2 sommets. position 2 × SHORT brut ; couleur 4 × USHORT
       normalisé ; normale 3 × BYTE normalisé ; texcoord 0 1 × DOUBLE ;
       texcoord 1 3 × INT brut ; brouillard 1 × UINT normalisé ; couleur
       secondaire 3 × UBYTE normalisé ; texcoord 2 4 × FLOAT (NaN → 0). */
    {
        uint8_t *b = shmem + NAT_STAGE_OFF;
        uint32_t fmt6, o;
        double dd = 0.375;
        uint64_t du;
        memset(b, 0, 0x1000);
        /* 2 sommets par attribut, chaque attribut dans son bloc (pas 0) */
        qgpu_st16(b + 0, 10); qgpu_st16(b + 2, (uint16_t)-20);            /* pos v0 */
        qgpu_st16(b + 4, 50); qgpu_st16(b + 6, 60);                       /* pos v1 */
        qgpu_st16(b + 0x100, 65535); qgpu_st16(b + 0x102, 0);
        qgpu_st16(b + 0x104, 32768); qgpu_st16(b + 0x106, 13107);         /* couleur v0 */
        b[0x200] = 127; b[0x201] = 0x80; b[0x202] = 0;                     /* normale v0 */
        memcpy(&du, &dd, 8);
        qgpu_st32(b + 0x300, (uint32_t)(du >> 32)); qgpu_st32(b + 0x304, (uint32_t)du);
        qgpu_st32(b + 0x400, (uint32_t)-7); qgpu_st32(b + 0x404, 100000); qgpu_st32(b + 0x408, 3);
        qgpu_st32(b + 0x500, 0xFFFFFFFFu);                                 /* brouillard v0 */
        b[0x600] = 255; b[0x601] = 51; b[0x602] = 0;                       /* secondaire v0 */
        qgpu_st32(b + 0x700, 0x7FC00000u); stf(b + 0x704, 0.5f);
        stf(b + 0x708, 2.0f); stf(b + 0x70C, 3.0f);                        /* tex2 v0 */
        nat_desc(shmem, 0, QGPU_NA_POSITION, 26, 0x000, 0, QGPU_NT_SHORT, 2);
        nat_desc(shmem, 1, QGPU_NA_COLOR, 26, 0x100, 0, QGPU_NT_USHORT, 4 | QGPU_NA_NORMALIZED);
        nat_desc(shmem, 2, QGPU_NA_NORMAL, 26, 0x200, 0, QGPU_NT_BYTE, 3 | QGPU_NA_NORMALIZED);
        nat_desc(shmem, 3, QGPU_NA_TEX(0), 26, 0x300, 0, QGPU_NT_DOUBLE, 1);
        nat_desc(shmem, 4, QGPU_NA_TEX(1), 26, 0x400, 0, QGPU_NT_INT, 3);
        nat_desc(shmem, 5, QGPU_NA_FOG, 26, 0x500, 0, QGPU_NT_UINT, 1 | QGPU_NA_NORMALIZED);
        nat_desc(shmem, 6, QGPU_NA_SEC_COLOR, 26, 0x600, 0, QGPU_NT_UBYTE, 3 | QGPU_NA_NORMALIZED);
        nat_desc(shmem, 7, QGPU_NA_TEX(2), 26, 0x700, 0, QGPU_NT_FLOAT, 4);
        e.off = e.start = CMD_OFF;
        nat_buf(&e, 26, 0x800, 0x800);
        draw_native(&e, QGPU_PRIM_MODE_LINES, 2, 0, 0, QGPU_IDX_NONE, 0, 8, NAT_DESC_OFF);
        NAT_RUN();
        fmt6 = (uint32_t)QGPU_VF_POS(2) | QGPU_VF_NORMAL | QGPU_VF_COLOR | QGPU_VF_SEC_COLOR |
               QGPU_VF_FOG | (uint32_t)QGPU_VF_TEX(0) | (uint32_t)QGPU_VF_TEX(1) |
               (uint32_t)QGPU_VF_TEX(2);
        {
            const float *d = c->vbuf;
            const uint32_t w6 = (uint32_t)QGPU_VF_WORDS(fmt6);
            o = (uint32_t)qgpu_vf_offset(fmt6, QGPU_VF_TEX(2));
            CHECK(st == QGPU_ST_OK && w6 == 2 + 3 + 4 + 3 + 1 + 12 &&
                  d[0] == 10.0f && d[1] == -20.0f && d[w6] == 50.0f && d[w6 + 1] == 60.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_NORMAL)] == 1.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_NORMAL) + 1] == -1.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_NORMAL) + 2] == 1.0f / 255.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_COLOR)] == 1.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_COLOR) + 1] == 0.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_COLOR) + 2] == 32768.0f / 65535.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_COLOR) + 3] == 0.2f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_SEC_COLOR)] == 1.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_SEC_COLOR) + 1] == 0.2f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_FOG)] == 1.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_TEX(0))] == 0.375f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_TEX(0)) + 1] == 0.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_TEX(0)) + 3] == 1.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_TEX(1))] == -7.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_TEX(1)) + 1] == 100000.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_TEX(1)) + 2] == 3.0f &&
                  d[qgpu_vf_offset(fmt6, QGPU_VF_TEX(1)) + 3] == 1.0f &&
                  d[o] == 0.0f && d[o + 1] == 0.5f && d[o + 2] == 2.0f && d[o + 3] == 3.0f,
                  "(6) SHORT, USHORT/BYTE/UINT/UBYTE normalisés, DOUBLE, INT, FLOAT NaN → 0, "
                  "complétés (0,0,0,1), pas 0 serré (st %u pc %u)", st, c->status_pc);
        }
    }

    /* ── (1) refus : chacun BAD_ARG, non fatal (le CLEAR qui suit passe) ── */
    {
        struct { const char *what; int field; uint32_t val; } cmd_bad[] = {
            { "mode 10",               0, 10 },
            { "itype 3",               4, 3 },
            { "n = 0",                 1, 0 },
            { "n > QGPU_MAX_VERTS",    1, QGPU_MAX_VERTS + 1 },
            { "premier ≠ 0 indexé",    5, 1 },
            { "nattr 0",               6, 0 },
            { "nattr 25",              6, 25 },
            { "aoff non aligné",       7, NAT_DESC_OFF + 2 },
            { "aoff hors de BAR0",     7, SHMEM_SIZE - 8 },
            { "indices hors du tampon", 3, 4 },
            { "tampon d'indices inexistant", 2, 99 },
        };
        struct { const char *what; int k, word; uint32_t val; } desc_bad[] = {
            { "code 5",                1, 0, 5 },
            { "code 32",               1, 0, 32 },
            { "code en double",        2, 0, QGPU_NA_COLOR },
            { "tampon inexistant",     1, 1, 99 },
            /* QGPU_BUF_SHMEM : accepté sous QGPU_CAP_GEOM_HOST (A4),
               refus éprouvés par run_native_shmem */
            { "tampon 64 (hors de la table)", 1, 1, QGPU_MAX_BUF },
            { "type 0x1407",           1, 4, 0x1407 },
            { "taille 0",              2, 5, 0 },
            { "taille 5",              2, 5, 5 },
            { "drapeau réservé",       2, 5, 2 | 0x200 },
            { "position à 1 composante", 0, 5, 1 },
            { "sans position ni générique 0", 0, 0, QGPU_NA_TEX(1) },
            /* couleur : 58 + 60 × 3 + 4 = 242 > 240 */
            { "plage hors du tampon (offset)", 1, 2, 58 },
            /* position : 80 × 3 + 12 = 252 > 240 */
            { "plage hors du tampon (pas)", 0, 3, 80 },
        };
        const uint32_t nb = sizeof(cmd_bad) / sizeof(cmd_bad[0]);
        const uint32_t nd = sizeof(desc_bad) / sizeof(desc_bad[0]);
        uint32_t ok_all = 1, j;

        /* base valide : le quad du tampon 20, indices U16 du tampon 21 */
        for (k = 0; k < 4; k++) idvert(shmem + NAT_STAGE_OFF + k * IDV, (int)k);
        e.off = e.start = CMD_OFF;
        nat_buf(&e, 20, 0, 4 * IDV);
        NAT_RUN();
        for (j = 0; j < nb + nd; j++) {
            uint32_t args[8] = { QGPU_PRIM_MODE_TRIANGLES, 6, 21, 0, QGPU_IDX_U16, 0, 3, NAT_DESC_OFF };
            n = nat_desc_fixed(shmem, 20, 0, IDV);
            if (j < nb) {
                args[cmd_bad[j].field] = cmd_bad[j].val;
            } else {
                qgpu_st32(shmem + NAT_DESC_OFF + (desc_bad[j - nb].k * 6 + desc_bad[j - nb].word) * 4,
                          desc_bad[j - nb].val);
            }
            e.off = e.start = CMD_OFF;
            draw_native(&e, args[0], args[1], args[2], args[3], args[4], args[5], args[6], args[7]);
            clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000 | (j + 1), 1.0f);
            readback_cmd(&e, 1);
            NAT_RUN();
            if (st != QGPU_ST_BAD_ARG || c->status_pc != 0 || px(shmem, 32, 32) != j + 1) {
                ok_all = 0;
                printf("  FAIL refus « %s » : st %u pc %u px %06x\n",
                       j < nb ? cmd_bad[j].what : desc_bad[j - nb].what, st, c->status_pc,
                       px(shmem, 32, 32));
                failures++;
            }
        }
        CHECK(ok_all, "(1) %u refus, chacun BAD_ARG non fatal (le CLEAR suivant s'exécute)", nb + nd);

        /* indice qui sort du tampon des sommets (hi = 4 sur 4 sommets) */
        n = nat_desc_fixed(shmem, 20, 0, IDV);
        qgpu_st16(shmem + NAT_IDX_OFF, 4);
        e.off = e.start = CMD_OFF;
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 3, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                    n, NAT_DESC_OFF);
        NAT_RUN();
        CHECK(st == QGPU_ST_BAD_ARG, "(1) indice 4 sur un tampon de 4 sommets : BAD_ARG (st %u)", st);
        /* le dernier octet exact : offset + pas × hi + taille × octets = taille du tampon */
        qgpu_st16(shmem + NAT_IDX_OFF, 3);
        qgpu_st16(shmem + NAT_IDX_OFF + 2, 3);
        qgpu_st16(shmem + NAT_IDX_OFF + 4, 3);
        e.off = e.start = CMD_OFF;
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 3, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                    n, NAT_DESC_OFF);
        NAT_RUN();
        CHECK(st == QGPU_ST_OK, "(1) couleur du dernier sommet jusqu'au dernier octet du tampon (st %u)", st);
        /* plage > QGPU_MAX_VERTS */
        qgpu_st32(shmem + NAT_IDX_OFF, 0);
        qgpu_st32(shmem + NAT_IDX_OFF + 4, QGPU_MAX_VERTS);
        qgpu_st32(shmem + NAT_IDX_OFF + 8, 1);
        e.off = e.start = CMD_OFF;
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 3, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U32, 0,
                    n, NAT_DESC_OFF);
        NAT_RUN();
        CHECK(st == QGPU_ST_BAD_ARG, "(1) plage de %u sommets > QGPU_MAX_VERTS : BAD_ARG (st %u)",
              QGPU_MAX_VERTS + 1, st);
        /* premier + n au-delà de 32 bits */
        e.off = e.start = CMD_OFF;
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 3, 0, 0, QGPU_IDX_NONE, 0xFFFFFFFEu, n, NAT_DESC_OFF);
        NAT_RUN();
        CHECK(st == QGPU_ST_BAD_ARG, "(1) premier + n débordant 32 bits : BAD_ARG (st %u)", st);
        /* longueur de commande fausse */
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_NATIVE, QGPU_LEN_DRAW_NATIVE - 1));
        for (k = 0; k < 7; k++) emit(&e, 0);
        NAT_RUN();
        CHECK(st == QGPU_ST_BAD_ARG, "(1) longueur 8 : BAD_ARG (st %u)", st);
        /* générique : BAD_ARG sans QGPU_CAP_PROGRAMS, accepté avec */
        nat_desc(shmem, 2, QGPU_NA_GEN(8), 20, 12, IDV, QGPU_NT_FLOAT, 2);
        e.off = e.start = CMD_OFF;
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, 21, 0, QGPU_IDX_U16, 0, 3, NAT_DESC_OFF);
        NAT_RUN();
        CHECK(st == (progs ? QGPU_ST_OK : QGPU_ST_BAD_ARG),
              "(1) générique 8 %s QGPU_CAP_PROGRAMS : st %u", progs ? "avec" : "sans", st);
        /* générique 0 sans position : c'est la position (sous programme) */
        nat_desc(shmem, 0, QGPU_NA_GEN(0), 20, 0, IDV, QGPU_NT_FLOAT, 3);
        e.off = e.start = CMD_OFF;
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, 21, 0, QGPU_IDX_U16, 0, 1, NAT_DESC_OFF);
        NAT_RUN();
        CHECK(st == (progs ? QGPU_ST_OK : QGPU_ST_BAD_ARG) &&
              (!progs || (c->vbuf[0] == 0.0f && c->vbuf[1] == 0.0f && c->vbuf[2] == 4.0f &&
                          c->vbuf[5] == 1.0f)),
              "(1) générique 0 sans position : champ de position à zéro, attrib 0 = xyz1 (st %u)", st);
    }

    /* ── (3) programme ARB de sommets lisant vertex.attrib[8..10] (gl) ── */
    if (!progs) {
        printf("  –    (3) programmes non tenus par ce backend (épreuve gl)\n");
    } else {
        const uint32_t gfmt = (uint32_t)QGPU_VF_POS(3) | (uint32_t)QGPU_VF_GEN(8) |
                              (uint32_t)QGPU_VF_GEN(9) | (uint32_t)QGPU_VF_GEN(10);
        for (k = 0; k < 4; k++) idvert(shmem + NAT_STAGE_OFF + k * IDV, (int)k);
        v.off = v.start = VTX_OFF;
        for (k = 0; k < 4; k++) {
            float nn[3], tt[3];
            nat_norm((int)k, nn); nat_tan((int)k, tt);
            emitf(&v, nat_xy[k][0]); emitf(&v, nat_xy[k][1]); emitf(&v, 0.0f);
            emitf(&v, nat_st[k][0]); emitf(&v, nat_st[k][1]); emitf(&v, 0.0f); emitf(&v, 1.0f);
            emitf(&v, nn[0]); emitf(&v, nn[1]); emitf(&v, nn[2]); emitf(&v, 1.0f);
            emitf(&v, tt[0]); emitf(&v, tt[1]); emitf(&v, tt[2]); emitf(&v, 1.0f);
        }
        for (k = 0; k < 6; k++) qgpu_st16(shmem + IDX_OFF + k * 2, quad_idx[k]);
        e.off = e.start = CMD_OFF;
        nat_buf(&e, 20, 0, 4 * IDV);
        state(&e, QGPU_SK_TEXTURE, 0);
        prog_create(&e, 3, QGPU_PT_VERTEX);
        prog_string(&e, shmem, &arena, 3, vp_nat);
        prog_params(&e, shmem, &arena, QGPU_OP_PROG_ENV, QGPU_PT_VERTEX, 0, 4, rows);
        prog_bind(&e, QGPU_PT_VERTEX, 3);
        state(&e, QGPU_SK_VERTEX_PROGRAM, 1);
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, gfmt, 4, QGPU_IDX_U16, IDX_OFF);
        readback_cmd(&e, 1);
        NAT_RUN();
        for (i = 0; i < W * H; i++) ref[i] = qgpu_ld32(shmem + RB_OFF + i * 4);
        CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) != 0x102030 && px(shmem, 1, 1) == 0x102030,
              "(3) référence DRAW_RAW sous programme : %08x (st %u pc %u)",
              pxa(shmem, 32, 32), st, c->status_pc);

        nat_desc(shmem, 0, QGPU_NA_POSITION, 20, 0, IDV, QGPU_NT_FLOAT, 3);
        nat_desc(shmem, 1, QGPU_NA_GEN(8), 20, 12, IDV, QGPU_NT_FLOAT, 2);
        nat_desc(shmem, 2, QGPU_NA_GEN(9), 20, 20, IDV, QGPU_NT_FLOAT, 3);
        nat_desc(shmem, 3, QGPU_NA_GEN(10), 20, 32, IDV, QGPU_NT_FLOAT, 3);
        nat_desc(shmem, 4, QGPU_NA_GEN(11), 20, 44, IDV, QGPU_NT_FLOAT, 3);
        nat_desc(shmem, 5, QGPU_NA_COLOR, 20, 56, IDV, QGPU_NT_UBYTE, 4 | QGPU_NA_NORMALIZED);
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, 21, 0, QGPU_IDX_U16, 0, 4, NAT_DESC_OFF);
        readback_cmd(&e, 1);
        NAT_RUN();
        NAT_SAME(ref);
        CHECK(st == QGPU_ST_OK && same,
              "(3) DRAW_NATIVE sous programme, génériques 8 (2f), 9 et 10 (3f) complétés : "
              "image identique (st %u pc %u)", st, c->status_pc);
        /* l'idDrawVert complet (6 attributs : + tangente 11, couleur 4ub) :
           le programme ne les lit pas, l'image ne change pas */
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, 21, 0, QGPU_IDX_U16, 0, 6, NAT_DESC_OFF);
        readback_cmd(&e, 1);
        NAT_RUN();
        NAT_SAME(ref);
        CHECK(st == QGPU_ST_OK && same,
              "(3) idDrawVert complet (6 attributs dont générique 11 et couleur) : image identique (st %u)", st);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_VERTEX_PROGRAM, 0);
        NAT_RUN();
    }
#undef NAT_SAME
#undef NAT_RUN
}

/* ── A4, volet géométrie : DRAW_NATIVE lu dans BAR0 (QGPU_CAP_GEOM_HOST) ──
 *
 * Les tableaux CLIENTS d'un jeu (glVertexPointer sur la mémoire de
 * l'application) partent aux octets de l'application, recopiés tels quels
 * dans BAR0 ; l'hôte convertit. Épreuve : la même géométrie reconstruite À
 * L'OCTET côté hôte (c->vbuf, c->ibuf remis au backend) et la même image que
 * (i) la référence DRAW_RAW — ce que l'empaqueteur du plugin envoyait — et
 * (ii) DRAW_NATIVE depuis un tampon hôte (v18). */
#define NSH_OFF 0x60000u            /* tableaux « clients » dans BAR0 */
static void run_native_shmem(QgpuCore *c, uint8_t *shmem)
{
    static const uint32_t texels[4] = { 0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFFFF };
    static const uint16_t quad_idx[6] = { 0, 1, 2, 0, 2, 3 };
    static uint32_t ref[W * H], ref4[W * H];
    static float ref_vb[4 * 11];
    static uint32_t ref_ib[6];
    Emit e, v, t;
    float m[16], mv[16];
    uint32_t st, i, j, k, n;
    const uint32_t fw = (uint32_t)QGPU_VF_WORDS(NAT_FMT_FIXED);
    const uint32_t saved_caps = c->caps;
    int same, vsame;

#define NSH_SAME(r) do { same = 1; for (i = 0; i < W * H; i++) \
        if (qgpu_ld32(shmem + RB_OFF + i * 4) != (r)[i]) { same = 0; break; } } while (0)
#define NSH_VB() (vsame = memcmp(c->vbuf, ref_vb, sizeof(float) * 4 * fw) == 0 && \
                          memcmp(c->ibuf, ref_ib, sizeof(ref_ib)) == 0)
#define NSH_RUN() (st = qgpu_core_execute(c, CMD_OFF, e.off - e.start))

    printf("-- A4 : DRAW_NATIVE depuis BAR0 (%s) --\n",
           (c->caps & QGPU_CAP_GEOM_HOST) ? "QGPU_CAP_GEOM_HOST annoncé" : "non annoncé");
    CHECK(QGPU_CAP_GEOM_HOST == 0x00020000 &&
          (QGPU_CAP_GEOM_HOST & (QGPU_CAP_SOFT | QGPU_CAP_GL | QGPU_CAP_OCCLUSION |
                                    QGPU_CAP_ASYNC | QGPU_CAP_GL14 | QGPU_CAP_SCANOUT |
                                    QGPU_CAP_PROGRAMS | QGPU_CAP_GEN_SIZES | QGPU_CAP_NATIVE |
                                    QGPU_CAP_CLIENTS | QGPU_CAP_SURF_TEX |
                                    QGPU_CAP_TEX_READBACK | QGPU_CAP_GLSL |
                                    QGPU_CAP_COMBINE3 | QGPU_CAP_GLSL_PATHS)) == 0,
          "capacité 0x%x, distincte des autres", QGPU_CAP_GEOM_HOST);
    CHECK((c->caps & QGPU_CAP_GEOM_HOST) && (c->caps & QGPU_CAP_NATIVE),
          "annoncée par le cœur avec QGPU_CAP_NATIVE (caps 0x%x)", c->caps);

    qgpu_core_reset(c);
    e.base = shmem; v.base = shmem; t.base = shmem;
    mat_ortho_px(m);
    mat_identity(mv);
    t.off = t.start = TEX_OFF;
    for (k = 0; k < 4; k++) emit(&t, texels[k]);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 5);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE, QGPU_LEN_TEX_IMAGE));
    emit(&e, 5); emit(&e, 0); emit(&e, 2); emit(&e, 2); emit(&e, 0x1908); emit(&e, TEX_OFF);
    tparam(&e, 5, QGPU_TP_MIN_FILTER, 0x2600);
    tparam(&e, 5, QGPU_TP_MAG_FILTER, 0x2600);
    state(&e, QGPU_SK_TEXTURE, 1);
    state(&e, QGPU_SK_TEX_BIND, 5);
    state(&e, QGPU_SK_TEX_ENV_MODE, 0x2100);            /* MODULATE */
    /* tampon hôte 20 : les 4 idDrawVert (la voie v18, témoin) */
    for (k = 0; k < 4; k++) idvert(shmem + NAT_STAGE_OFF + k * IDV, (int)k);
    nat_buf(&e, 20, 4 * IDV, 4 * IDV);
    NSH_RUN();
    CHECK(st == QGPU_ST_OK, "contexte, texture 2×2, tampon hôte 20 (st %u pc %u)", st, c->status_pc);

    /* (a) référence : DRAW_RAW, sommets empaquetés (position 3f, couleur 4f, st 4f) */
    v.off = v.start = VTX_OFF;
    for (k = 0; k < 4; k++) nat_ref_fixed(&v, (int)k);
    for (k = 0; k < 6; k++) qgpu_st16(shmem + IDX_OFF + k * 2, quad_idx[k]);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, NAT_FMT_FIXED, 4, QGPU_IDX_U16, IDX_OFF);
    readback_cmd(&e, 1);
    NSH_RUN();
    for (i = 0; i < W * H; i++) ref[i] = qgpu_ld32(shmem + RB_OFF + i * 4);
    memcpy(ref_vb, c->vbuf, sizeof(float) * 4 * fw);
    memcpy(ref_ib, c->ibuf, sizeof(ref_ib));
    CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) != 0x102030 && px(shmem, 1, 1) == 0x102030,
          "(a) référence DRAW_RAW : %06x au centre (st %u)", px(shmem, 32, 32), st);
    /* la forme que le plugin empaquetait vraiment : position à 4 mots (w = 1) */
    v.off = v.start = VTX_OFF;
    for (k = 0; k < 4; k++) {
        uint32_t q;
        emitf(&v, nat_xy[k][0]); emitf(&v, nat_xy[k][1]); emitf(&v, 0.0f); emitf(&v, 1.0f);
        for (q = 0; q < 4; q++) emitf(&v, (float)nat_rgba[k][q] / 255.0f);
        emitf(&v, nat_st[k][0]); emitf(&v, nat_st[k][1]); emitf(&v, 0.0f); emitf(&v, 1.0f);
    }
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
    draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6,
             (uint32_t)QGPU_VF_POS(4) | QGPU_VF_COLOR | (uint32_t)QGPU_VF_TEX(0), 4,
             QGPU_IDX_U16, IDX_OFF);
    readback_cmd(&e, 1);
    NSH_RUN();
    for (i = 0; i < W * H; i++) ref4[i] = qgpu_ld32(shmem + RB_OFF + i * 4);
    NSH_SAME(ref);
    CHECK(st == QGPU_ST_OK && same, "(a) empaquetage du plugin (position 4 mots) : même image (st %u)", st);

    /* (b) idDrawVert entrelacés DANS BAR0, indices U16 dans BAR0 */
    for (k = 0; k < 4; k++) idvert(shmem + NSH_OFF + k * IDV, (int)k);
    for (k = 0; k < 6; k++) qgpu_st16(shmem + NAT_IDX_OFF + k * 2, quad_idx[k]);
    n = nat_desc_fixed(shmem, QGPU_BUF_SHMEM, NSH_OFF, IDV);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
    draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                n, NAT_DESC_OFF);
    readback_cmd(&e, 1);
    NSH_RUN();
    NSH_SAME(ref);
    NSH_VB();
    CHECK(st == QGPU_ST_OK && same && vsame,
          "(b) entrelacés dans BAR0 : sommets et indices remis au backend identiques à l'octet, "
          "même image (st %u pc %u)", st, c->status_pc);

    /* (c) la voie v18 (tampon hôte) donne la même chose : témoin */
    n = nat_desc_fixed(shmem, 20, 0, IDV);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
    draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                n, NAT_DESC_OFF);
    readback_cmd(&e, 1);
    NSH_RUN();
    NSH_SAME(ref);
    NSH_VB();
    CHECK(st == QGPU_ST_OK && same && vsame, "(c) témoin v18, tampon hôte : identique (st %u)", st);

    /* (d) tableaux séparés, comme glVertexPointer / glColorPointer /
       glTexCoordPointer sur trois blocs clients recopiés bout à bout : position
       3f serrée, couleur 4ub à un offset IMPAIR (aucun alignement exigé), st
       2f au pas de 12 ; position mêlée : tampon hôte, le reste dans BAR0 */
    {
        const uint32_t P = NSH_OFF + 0x1000, C = NSH_OFF + 0x2001, S = NSH_OFF + 0x3000;
        for (k = 0; k < 4; k++) {
            stf(shmem + P + k * 12, nat_xy[k][0]);
            stf(shmem + P + k * 12 + 4, nat_xy[k][1]);
            stf(shmem + P + k * 12 + 8, 0.0f);
            memcpy(shmem + C + k * 4, nat_rgba[k], 4);
            stf(shmem + S + k * 12, nat_st[k][0]);
            stf(shmem + S + k * 12 + 4, nat_st[k][1]);
            qgpu_st32(shmem + S + k * 12 + 8, 0x7FC00000u);   /* bourrage jamais lu */
        }
        nat_desc(shmem, 0, QGPU_NA_POSITION, QGPU_BUF_SHMEM, P, 0, QGPU_NT_FLOAT, 3);
        nat_desc(shmem, 1, QGPU_NA_COLOR, QGPU_BUF_SHMEM, C, 0, QGPU_NT_UBYTE, 4 | QGPU_NA_NORMALIZED);
        nat_desc(shmem, 2, QGPU_NA_TEX(0), QGPU_BUF_SHMEM, S, 12, QGPU_NT_FLOAT, 2);
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                    3, NAT_DESC_OFF);
        readback_cmd(&e, 1);
        NSH_RUN();
        NSH_SAME(ref);
        NSH_VB();
        CHECK(st == QGPU_ST_OK && same && vsame,
              "(d) trois tableaux séparés, couleur à offset impair, pas 0 et 12 : identique (st %u)", st);
        nat_desc(shmem, 0, QGPU_NA_POSITION, 20, 0, IDV, QGPU_NT_FLOAT, 3);
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                    3, NAT_DESC_OFF);
        readback_cmd(&e, 1);
        NSH_RUN();
        NSH_SAME(ref);
        NSH_VB();
        CHECK(st == QGPU_ST_OK && same && vsame,
              "(d) position dans un tampon hôte, couleur et st dans BAR0 : identique (st %u)", st);

        /* (e) non indexé, premier = 1 : le quad déroulé en 6 sommets après
           un sommet fou, st en SHORT brut (glTexCoordPointer(2, GL_SHORT)) */
        {
            static const int unrolled[6] = { 0, 1, 2, 0, 2, 3 };
            const uint32_t P2 = NSH_OFF + 0x4000, S2 = NSH_OFF + 0x5000;
            for (k = 0; k < 7; k++) {
                int q = k ? unrolled[k - 1] : 0;
                stf(shmem + P2 + k * 12, k ? nat_xy[q][0] : 1e30f);
                stf(shmem + P2 + k * 12 + 4, k ? nat_xy[q][1] : 1e30f);
                stf(shmem + P2 + k * 12 + 8, 0.0f);
                memcpy(shmem + C + 0x100 + k * 4, nat_rgba[q], 4);
                qgpu_st16(shmem + S2 + k * 4, (uint16_t)nat_st[q][0]);
                qgpu_st16(shmem + S2 + k * 4 + 2, (uint16_t)nat_st[q][1]);
            }
            v.off = v.start = VTX_OFF;
            for (k = 0; k < 6; k++) nat_ref_fixed(&v, unrolled[k]);
            e.off = e.start = CMD_OFF;
            clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
            draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 6, NAT_FMT_FIXED, 6, QGPU_IDX_NONE, 0);
            readback_cmd(&e, 1);
            NSH_RUN();
            for (i = 0; i < W * H; i++) ref4[i] = qgpu_ld32(shmem + RB_OFF + i * 4);
            {
                static float vb6[6 * 11];
                memcpy(vb6, c->vbuf, sizeof(vb6));
                nat_desc(shmem, 0, QGPU_NA_POSITION, QGPU_BUF_SHMEM, P2, 0, QGPU_NT_FLOAT, 3);
                nat_desc(shmem, 1, QGPU_NA_COLOR, QGPU_BUF_SHMEM, C + 0x100, 0, QGPU_NT_UBYTE,
                         4 | QGPU_NA_NORMALIZED);
                nat_desc(shmem, 2, QGPU_NA_TEX(0), QGPU_BUF_SHMEM, S2, 4, QGPU_NT_SHORT, 2);
                e.off = e.start = CMD_OFF;
                clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
                draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, 0, 0, QGPU_IDX_NONE, 1, 3, NAT_DESC_OFF);
                readback_cmd(&e, 1);
                NSH_RUN();
                NSH_SAME(ref4);
                CHECK(st == QGPU_ST_OK && same && memcmp(c->vbuf, vb6, sizeof(vb6)) == 0,
                      "(e) non indexé, premier = 1 (sommet 0 fou jamais lu), st SHORT : "
                      "sommets identiques à l'octet, même image (st %u pc %u)", st, c->status_pc);
            }
        }
    }

    /* (i) indexé, `premier` = base des indices : indices 1000..1003, les
       descripteurs désignent le sommet 1000 (le premier recopié) */
    for (k = 0; k < 6; k++) qgpu_st16(shmem + NAT_IDX_OFF + k * 2, (uint16_t)(1000 + quad_idx[k]));
    n = nat_desc_fixed(shmem, QGPU_BUF_SHMEM, NSH_OFF, IDV);
    e.off = e.start = CMD_OFF;
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
    draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 1000,
                n, NAT_DESC_OFF);
    readback_cmd(&e, 1);
    NSH_RUN();
    NSH_SAME(ref);
    NSH_VB();
    CHECK(st == QGPU_ST_OK && same && vsame,
          "(i) premier = 1000, base des indices 1000..1003 : sommets et indices identiques (st %u pc %u)",
          st, c->status_pc);
    e.off = e.start = CMD_OFF;
    draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 1001,
                n, NAT_DESC_OFF);
    NSH_RUN();
    CHECK(st == QGPU_ST_BAD_ARG, "(i) un indice sous la base : BAD_ARG (st %u)", st);
    c->caps &= ~(uint32_t)QGPU_CAP_GEOM_HOST;
    e.off = e.start = CMD_OFF;
    draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 1000,
                n, NAT_DESC_OFF);
    NSH_RUN();
    c->caps = saved_caps;
    CHECK(st == QGPU_ST_BAD_ARG, "(i) sans la capacité, premier ≠ 0 indexé : BAD_ARG, comme en v18 (st %u)", st);
    for (k = 0; k < 6; k++) qgpu_st16(shmem + NAT_IDX_OFF + k * 2, quad_idx[k]);

    /* (f) bornes : sur la fenêtre entière, refus non fatals */
    {
        uint32_t ok_all = 1;
        struct { const char *what; uint32_t off; uint32_t want; } cas[] = {
            /* dernier sommet (hi = 3) : off + 3 × 60 + 12 octets de position */
            { "dernier octet exact",        SHMEM_SIZE - 3 * IDV - 12, QGPU_ST_OK },
            { "un octet au-delà",           SHMEM_SIZE - 3 * IDV - 11, QGPU_ST_BAD_ARG },
            { "offset au-delà de BAR0",     SHMEM_SIZE + 16,           QGPU_ST_BAD_ARG },
            { "offset + pas × hi débordant 32 bits", 0xFFFFFF00u,      QGPU_ST_BAD_ARG },
        };
        for (j = 0; j < sizeof(cas) / sizeof(cas[0]); j++) {
            nat_desc(shmem, 0, QGPU_NA_POSITION, QGPU_BUF_SHMEM, cas[j].off, IDV, QGPU_NT_FLOAT, 3);
            e.off = e.start = CMD_OFF;
            draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                        1, NAT_DESC_OFF);
            clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000 | (j + 1), 1.0f);
            readback_cmd(&e, 1);
            NSH_RUN();
            if (st != cas[j].want || c->status_pc != 0 || px(shmem, 32, 32) != j + 1) {
                ok_all = 0;
                printf("  FAIL borne « %s » : st %u pc %u px %06x\n", cas[j].what, st,
                       c->status_pc, px(shmem, 32, 32));
                failures++;
            }
        }
        CHECK(ok_all, "(f) bornes sur BAR0 : dernier octet accepté, au-delà BAD_ARG non fatal");

        /* (g) device sans la capacité : BAD_ARG, non fatal */
        c->caps &= ~(uint32_t)QGPU_CAP_GEOM_HOST;
        n = nat_desc_fixed(shmem, QGPU_BUF_SHMEM, NSH_OFF, IDV);
        e.off = e.start = CMD_OFF;
        draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                    n, NAT_DESC_OFF);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000042, 1.0f);
        readback_cmd(&e, 1);
        NSH_RUN();
        c->caps = saved_caps;
        CHECK(st == QGPU_ST_BAD_ARG && c->status_pc == 0 && px(shmem, 32, 32) == 0x42,
              "(g) sans QGPU_CAP_GEOM_HOST : BAD_ARG non fatal (st %u pc %u)", st, c->status_pc);
    }

    /* (h) sous programme de sommets : génériques 8..11 d'idDrawVert lus dans
       BAR0 = mêmes génériques lus dans le tampon hôte (backend gl) */
    if (!(c->caps & QGPU_CAP_PROGRAMS)) {
        printf("  –    (h) programmes non tenus par ce backend (épreuve gl)\n");
    } else {
        static const char vp[] =
            "!!ARBvp1.0\n"
            "PARAM mvp[4] = { program.env[0..3] };\n"
            "TEMP t;\n"
            "DP4 result.position.x, mvp[0], vertex.position;\n"
            "DP4 result.position.y, mvp[1], vertex.position;\n"
            "DP4 result.position.z, mvp[2], vertex.position;\n"
            "DP4 result.position.w, mvp[3], vertex.position;\n"
            "MOV t.x, vertex.attrib[8].x;\n"
            "ADD t.y, vertex.attrib[9].x, vertex.attrib[8].z;\n"
            "MUL t.z, vertex.attrib[10].y, vertex.attrib[10].w;\n"
            "MUL t.w, vertex.attrib[8].w, vertex.attrib[11].z;\n"
            "MOV result.color, t;\n"
            "END\n";
        static uint32_t refp[W * H];
        static float vbp[4 * 32];
        float rows[16];
        uint32_t arena = ARENA_OFF, words;
        mat_rows(m, rows);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_TEXTURE, 0);
        prog_create(&e, 3, QGPU_PT_VERTEX);
        prog_string(&e, shmem, &arena, 3, vp);
        prog_params(&e, shmem, &arena, QGPU_OP_PROG_ENV, QGPU_PT_VERTEX, 0, 4, rows);
        prog_bind(&e, QGPU_PT_VERTEX, 3);
        state(&e, QGPU_SK_VERTEX_PROGRAM, 1);
        NSH_RUN();
        for (j = 0; j < 2; j++) {
            uint32_t b = j ? QGPU_BUF_SHMEM : 20, o = j ? NSH_OFF : 0;
            nat_desc(shmem, 0, QGPU_NA_POSITION, b, o, IDV, QGPU_NT_FLOAT, 3);
            nat_desc(shmem, 1, QGPU_NA_GEN(8), b, o + 12, IDV, QGPU_NT_FLOAT, 2);
            nat_desc(shmem, 2, QGPU_NA_GEN(9), b, o + 20, IDV, QGPU_NT_FLOAT, 3);
            nat_desc(shmem, 3, QGPU_NA_GEN(10), b, o + 32, IDV, QGPU_NT_FLOAT, 3);
            nat_desc(shmem, 4, QGPU_NA_GEN(11), b, o + 44, IDV, QGPU_NT_FLOAT, 3);
            nat_desc(shmem, 5, QGPU_NA_COLOR, b, o + 56, IDV, QGPU_NT_UBYTE, 4 | QGPU_NA_NORMALIZED);
            e.off = e.start = CMD_OFF;
            clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
            draw_native(&e, QGPU_PRIM_MODE_TRIANGLES, 6, QGPU_BUF_SHMEM, NAT_IDX_OFF, QGPU_IDX_U16, 0,
                        6, NAT_DESC_OFF);
            readback_cmd(&e, 1);
            NSH_RUN();
            words = (uint32_t)QGPU_VF_WORDS((uint32_t)QGPU_VF_POS(3) | QGPU_VF_COLOR |
                                            (uint32_t)QGPU_VF_GEN(8) | (uint32_t)QGPU_VF_GEN(9) |
                                            (uint32_t)QGPU_VF_GEN(10) | (uint32_t)QGPU_VF_GEN(11));
            if (!j) {
                for (i = 0; i < W * H; i++) refp[i] = qgpu_ld32(shmem + RB_OFF + i * 4);
                memcpy(vbp, c->vbuf, sizeof(float) * 4 * words);
                CHECK(st == QGPU_ST_OK && px(shmem, 32, 32) != 0x102030,
                      "(h) témoin sous programme, tampon hôte : %08x (st %u pc %u)",
                      pxa(shmem, 32, 32), st, c->status_pc);
            } else {
                NSH_SAME(refp);
                CHECK(st == QGPU_ST_OK && same && memcmp(c->vbuf, vbp, sizeof(float) * 4 * words) == 0,
                      "(h) génériques 8 (2f), 9..11 (3f) et couleur 4ub dans BAR0 : "
                      "sommets identiques à l'octet, même image (st %u)", st);
            }
        }
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_VERTEX_PROGRAM, 0);
        NSH_RUN();
    }
#undef NSH_SAME
#undef NSH_VB
#undef NSH_RUN
}

/* ── A4 : DRAW_RAW_SANE — le tri des sommets fous passe à l'hôte ──
 *
 * Référence : raw_scan_nan / raw_fix_nan du plugin, recopiés ici à la lettre
 * (guest/gldriver/pomppc_accel.c), appliqués à une COPIE des mots dans BAR0,
 * puis DRAW_RAW sur ce qu'ils laissent — c'est le flux d'avant. Épreuve :
 * DRAW_RAW_SANE sur les mots d'origine remet au backend les mêmes sommets et
 * les mêmes indices, à l'octet, et donne la même image ; sur des lots tirés au
 * hasard (sommets NaN, infinis, ≥ 1e9, w ≈ 0, indices hors bornes, modes). */
#define RS_SRC   0x70000u               /* sommets d'origine (BAR0) */
#define RS_ISRC  0x78000u               /* indices d'origine */
#define RS_VREF  0x80000u               /* copie filtrée par la référence */
#define RS_IREF  0x88000u
static uint32_t rs_seed = 12345;
static uint32_t rs_rand(void) { rs_seed = rs_seed * 1103515245u + 12345u; return rs_seed >> 8; }

static int rs_insane(uint32_t u) { return (u & 0x7fffffffu) >= 0x4e6e6b28u; }

/* raw_scan_nan + raw_fix_nan du plugin (u16 : indices de la fusion) ; rend
   0 = rien à soumettre, sinon *count et *nv mis à jour */
static int rs_guest_fix(uint8_t *w, uint32_t nv, uint32_t words, uint32_t fmt, int keep_w0,
                        uint32_t mode, uint8_t *idx16, uint32_t *count, uint32_t *nvo)
{
    static uint8_t bad[4096];
    uint32_t i, j, nbad = 0, o = 0;
    for (i = 0; i < nv; i++) {
        uint8_t b = 0;
        uint8_t *v = w + i * words * 4;
        if (!keep_w0 && QGPU_VF_POS_COUNT(fmt) == 4 &&
            (qgpu_ld32(v + 12) & 0x7fffffffu) < 0x358637bdu)
            b = 1;
        for (j = 0; j < words; j++)
            if (rs_insane(qgpu_ld32(v + j * 4))) {
                qgpu_st32(v + j * 4, 0);
                b = 1;
            }
        bad[i] = b;
        nbad += b;
    }
    *nvo = nv;
    if (!nbad)
        return 1;
    if (idx16 && mode == QGPU_PRIM_MODE_TRIANGLES) {
        for (i = 0; i + 2 < *count; i += 3) {
            uint32_t a = qgpu_ld16(idx16 + i * 2), b0 = qgpu_ld16(idx16 + i * 2 + 2),
                     c2 = qgpu_ld16(idx16 + i * 2 + 4);
            if (a < nv && b0 < nv && c2 < nv && !bad[a] && !bad[b0] && !bad[c2]) {
                qgpu_st16(idx16 + o * 2, (uint16_t)a);
                qgpu_st16(idx16 + o * 2 + 2, (uint16_t)b0);
                qgpu_st16(idx16 + o * 2 + 4, (uint16_t)c2);
                o += 3;
            }
        }
        *count = o;
        return o > 0;
    }
    if (!idx16 && mode == QGPU_PRIM_MODE_TRIANGLES) {
        for (i = 0; i + 2 < nv; i += 3)
            if (!bad[i] && !bad[i + 1] && !bad[i + 2]) {
                if (o != i)
                    memmove(w + o * words * 4, w + i * words * 4, words * 12);
                o += 3;
            }
        *count = o;
        *nvo = o;
        return o > 0;
    }
    return 0;
}

static void draw_raw_at2(Emit *e, uint32_t op, uint32_t mode, uint32_t count, uint32_t voff,
                         uint32_t fmt, uint32_t nverts, uint32_t itype, uint32_t ioff,
                         int with_flags, uint32_t flags)
{
    emit(e, QGPU_CMD_HDR(op, with_flags ? QGPU_LEN_DRAW_RAW_SANE : QGPU_LEN_DRAW_RAW));
    emit(e, mode); emit(e, count); emit(e, voff); emit(e, 0); emit(e, fmt);
    emit(e, ioff); emit(e, itype); emit(e, 0); emit(e, nverts);
    if (with_flags)
        emit(e, flags);
}

static void run_raw_sane(QgpuCore *c, uint8_t *shmem)
{
    static uint32_t img_ref[W * H];
    static float vb_ref[4096 * 16];
    static uint32_t ib_ref[4096];
    Emit e;
    float m[16], mv[16];
    uint32_t st, i, iter, n_ok = 0, n_drawn = 0, n_dropped = 0, n_filtered = 0, n_bad = 0;
    const uint32_t saved_caps = c->caps;
    int fail_told = 0;

    printf("-- A4 : DRAW_RAW_SANE (tri des sommets fous par l'hôte) --\n");
    CHECK(QGPU_OP_DRAW_RAW_SANE == 0x0090 && QGPU_LEN_DRAW_RAW_SANE == QGPU_LEN_DRAW_RAW + 1 &&
          QGPU_CAP_GEOM_HOST == 0x00020000 && (c->caps & QGPU_CAP_GEOM_HOST),
          "opcode 0x%x longueur %d, capacité annoncée (caps 0x%x)", QGPU_OP_DRAW_RAW_SANE,
          QGPU_LEN_DRAW_RAW_SANE, c->caps);

    qgpu_core_reset(c);
    e.base = shmem;
    mat_ortho_px(m);
    mat_identity(mv);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "contexte et surface (st %u)", st);

    for (iter = 0; iter < 400; iter++) {
        /* format : position 4 (w = 1) ou 3, couleur, parfois texcoord 0
           (sans texture : l'unité est éteinte, les mots comptent quand même) */
        uint32_t pos = (rs_rand() % 4) ? 4 : 3;
        uint32_t fmt = (uint32_t)QGPU_VF_POS(pos) | QGPU_VF_COLOR |
                       ((rs_rand() & 1) ? (uint32_t)QGPU_VF_TEX(0) : 0);
        uint32_t words = (uint32_t)QGPU_VF_WORDS(fmt);
        uint32_t nv = 3 + rs_rand() % 60, mode, indexed, count, nvo, cnt_ref, j;
        uint32_t keep = rs_rand() % 5 == 0 ? QGPU_RAWS_KEEP_W0 : 0;
        uint32_t nbad_want = rs_rand() % 3 == 0 ? 0 : 1 + rs_rand() % 4;
        int drew, same = 1, vsame = 1;
        uint32_t rmode = rs_rand() % 10;
        mode = rmode < 6 ? QGPU_PRIM_MODE_TRIANGLES :
               rmode < 8 ? QGPU_PRIM_MODE_TRIANGLE_STRIP : QGPU_PRIM_MODE_TRIANGLE_FAN;
        indexed = rs_rand() & 1;
        if (!indexed && mode == QGPU_PRIM_MODE_TRIANGLES)
            nv -= nv % 3;
        count = indexed ? 3 * (1 + rs_rand() % 40) + (rs_rand() % 7 == 0 ? rs_rand() % 3 : 0) : nv;
        for (i = 0; i < nv; i++) {
            uint8_t *v = shmem + RS_SRC + i * words * 4;
            stf(v, (float)(rs_rand() % 80) - 8.0f);
            stf(v + 4, (float)(rs_rand() % 80) - 8.0f);
            stf(v + 8, 0.0f);
            if (pos == 4) stf(v + 12, 1.0f);
            for (j = pos; j < words; j++) stf(v + j * 4, (float)(rs_rand() % 256) / 255.0f);
        }
        for (j = 0; j < nbad_want; j++) {
            uint8_t *v = shmem + RS_SRC + (rs_rand() % nv) * words * 4;
            static const uint32_t fous[5] = { 0x7FC00000u, 0x7F800000u, 0xFF800000u,
                                              0x4e6e6b28u, 0xCE6E6B29u };
            uint32_t kind = rs_rand() % 6;
            if (kind == 5 && pos == 4)
                stf(v + 12, (rs_rand() & 1) ? 0.0f : 5e-7f);      /* w ≈ 0 */
            else
                qgpu_st32(v + (rs_rand() % words) * 4, fous[kind % 5]);
        }
        if (indexed) {
            for (i = 0; i < count; i++) {
                /* rarement : un indice hors bornes */
                uint32_t x = rs_rand() % 41 == 0 ? nv + rs_rand() % 3 : rs_rand() % nv;
                qgpu_st16(shmem + RS_ISRC + i * 2, (uint16_t)x);
            }
        }
        /* référence : filtre invité sur une copie, puis DRAW_RAW */
        memcpy(shmem + RS_VREF, shmem + RS_SRC, nv * words * 4);
        if (indexed)
            memcpy(shmem + RS_IREF, shmem + RS_ISRC, count * 2);
        cnt_ref = count;
        drew = rs_guest_fix(shmem + RS_VREF, nv, words, fmt, keep != 0, mode,
                            indexed ? shmem + RS_IREF : NULL, &cnt_ref, &nvo);
        e.off = e.start = CMD_OFF;
        clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
        if (drew)
            draw_raw_at2(&e, QGPU_OP_DRAW_RAW, mode, cnt_ref, RS_VREF, fmt, nvo,
                         indexed ? QGPU_IDX_U16 : QGPU_IDX_NONE, indexed ? RS_IREF : 0, 0, 0);
        readback_cmd(&e, 1);
        {
            uint32_t st_ref, pc_ref;
            if (drew && c->vbuf) c->vbuf[0] = -12345.0f;
            st_ref = qgpu_core_execute(c, CMD_OFF, e.off - e.start); pc_ref = c->status_pc;
            for (i = 0; i < W * H; i++) img_ref[i] = qgpu_ld32(shmem + RB_OFF + i * 4);
            if (drew && st_ref == QGPU_ST_OK) {
                memcpy(vb_ref, c->vbuf, (size_t)nvo * words * sizeof(float));
                if (indexed) memcpy(ib_ref, c->ibuf, cnt_ref * sizeof(uint32_t));
            }
            /* nouvelle voie : DRAW_RAW_SANE sur les mots d'origine */
            e.off = e.start = CMD_OFF;
            clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF102030, 1.0f);
            draw_raw_at2(&e, QGPU_OP_DRAW_RAW_SANE, mode, count, RS_SRC, fmt, nv,
                         indexed ? QGPU_IDX_U16 : QGPU_IDX_NONE, indexed ? RS_ISRC : 0, 1, keep);
            readback_cmd(&e, 1);
            if (c->vbuf) c->vbuf[0] = -12345.0f;
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            for (i = 0; i < W * H; i++)
                if (qgpu_ld32(shmem + RB_OFF + i * 4) != img_ref[i]) { same = 0; break; }
            if (drew && st_ref == QGPU_ST_OK)
                vsame = memcmp(vb_ref, c->vbuf, (size_t)nvo * words * sizeof(float)) == 0 &&
                        (!indexed || memcmp(ib_ref, c->ibuf, cnt_ref * sizeof(uint32_t)) == 0);
            if (st == st_ref && c->status_pc == pc_ref && same && vsame) {
                n_ok++;
                n_drawn += drew && st_ref == QGPU_ST_OK;
                n_dropped += !drew;
                n_filtered += drew && (cnt_ref != count || nvo != nv);
                n_bad += st_ref != QGPU_ST_OK;
            } else if (fail_told++ < 5) {
                printf("  FAIL tirage %u : mode %u %s n %u nv %u fmt %x keep %u : st %u/%u pc %u image %s sommets %s\n",
                       iter, mode, indexed ? "indexé" : "non indexé", count, nv, fmt, keep,
                       st_ref, st, c->status_pc, same ? "=" : "≠", vsame ? "=" : "≠");
            }
        }
    }
    if (fail_told)
        failures++;
    CHECK(n_ok == 400,
          "400 lots tirés : %u identiques (image, sommets et indices à l'octet, statut) — "
          "%u dessinés dont %u filtrés, %u jetés, %u refusés par les deux voies",
          n_ok, n_drawn, n_filtered, n_dropped, n_bad);
    CHECK(n_filtered > 20 && n_dropped > 20 && n_drawn > 100,
          "le tirage couvre filtre, rejet et dessin intact");

    /* drapeau réservé, génériques déclarés courts, device sans la capacité */
    e.off = e.start = CMD_OFF;
    draw_raw_at2(&e, QGPU_OP_DRAW_RAW_SANE, QGPU_PRIM_MODE_TRIANGLES, 3, RS_SRC,
                 (uint32_t)QGPU_VF_POS(3), 3, QGPU_IDX_NONE, 0, 1, 2);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000011, 1.0f);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG && c->status_pc == 0 && px(shmem, 32, 32) == 0x11,
          "drapeau réservé : BAD_ARG non fatal (st %u)", st);
    c->caps &= ~(uint32_t)QGPU_CAP_GEOM_HOST;
    e.off = e.start = CMD_OFF;
    draw_raw_at2(&e, QGPU_OP_DRAW_RAW_SANE, QGPU_PRIM_MODE_TRIANGLES, 3, RS_SRC,
                 (uint32_t)QGPU_VF_POS(3), 3, QGPU_IDX_NONE, 0, 1, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    c->caps = saved_caps;
    CHECK(st == QGPU_ST_BAD_OPCODE, "sans QGPU_CAP_GEOM_HOST : BAD_OPCODE, comme un device d'avant (st %u)", st);
}

static void run_v15(QgpuCore *c, uint8_t *shmem)
{
    enum { PITCH16 = W * 2u };
    Emit e;
    uint32_t st, i, p;
    uint16_t pix;
    float d;

    printf("-- v15 : SURF/DEPTH xfer 16 bits --\n");
    CHECK(QGPU_LEN_SURF_XFER_PF == 9, "LEN_SURF_XFER_PF %d", QGPU_LEN_SURF_XFER_PF);
    CHECK(QGPU_DF_UNORM16 == 1 && QGPU_PF_RGB1555 == 1,
          "formats 16 bits couleur=%d profondeur=%d",
          QGPU_PF_RGB1555, QGPU_DF_UNORM16);

    qgpu_core_reset(c);
    e.base = shmem; e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H);
    emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    clear_cmd(&e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000, 1.0f);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v15 : surface rouge (st %u)", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, STRIDE);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 20) == 0xFF0000,
          "READBACK LEN 8 encore 8888 : %06x (st %u)", px(shmem, 10, 20), st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER_PF));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, PITCH16);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_RGB1555);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    pix = qgpu_ld16(shmem + RB_OFF + 20 * PITCH16 + 10 * 2);
    CHECK(st == QGPU_ST_OK && pix == 0x7C00,
          "READBACK 1555 : st %u pixel %04x", st, pix);

    for (i = 0; i < W * H; i++) {
        qgpu_st16(shmem + RB_OFF + i * 2, 0x03E0);
    }
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_UPLOAD, QGPU_LEN_SURF_XFER_PF));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, PITCH16);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_RGB1555);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 1); emit(&e, RB_OFF + 0x8000); emit(&e, STRIDE);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    /* H3 : le bit 15 de RGB1555 n'est pas un alpha (pack_rgb1555 le jette) et
       la surface est en XRGB8888 : un transfert en milliers de couleurs doit
       arriver OPAQUE. Le test v15 masquait l'alpha, ce qui cachait une
       surface entièrement transparente — DST_ALPHA inversé, COPY_TEX
       invisible. On lit donc le mot ENTIER. */
    p = qgpu_ld32(shmem + RB_OFF + 0x8000 + 8 * STRIDE + 8 * 4);
    CHECK(st == QGPU_ST_OK && p == 0xFF00FF00u,
          "UPLOAD 1555 → READBACK 8888, alpha compris : %08x (st %u)", p, st);

    for (i = 0; i < W * H; i++) {
        qgpu_st16(shmem + RB_OFF + i * 2, 0x8000);
    }
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_UPLOAD, QGPU_LEN_SURF_XFER_PF));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, PITCH16);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_DF_UNORM16);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 1); emit(&e, RB_OFF + 0x8000); emit(&e, STRIDE);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    d = qgpu_u2f(qgpu_ld32(shmem + RB_OFF + 0x8000 + 8 * STRIDE + 8 * 4));
    CHECK(st == QGPU_ST_OK && d > 0.49f && d < 0.51f,
          "UPLOAD UNORM16 → float : %g (st %u)", d, st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DEPTH_READBACK, QGPU_LEN_SURF_XFER_PF));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, PITCH16);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_DF_UNORM16);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    pix = qgpu_ld16(shmem + RB_OFF + 8 * PITCH16 + 8 * 2);
    CHECK(st == QGPU_ST_OK && pix == 0x8000,
          "READBACK UNORM16 : %04x (st %u)", pix, st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER_PF));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, STRIDE);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, 99);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "format couleur inconnu : st %u", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER_PF));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, 1);
    emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_PF_RGB1555);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "stride 1555 trop petit : st %u", st);

    qgpu_core_reset(c);
}

typedef struct { QgpuCore *c; uint8_t *shmem; } BackendRun;

/* Tout ce qui suit l'initialisation, sur le thread « de rendu ». */
/* ── 27/09 : copies surface → texture sur le GPU de l'hôte ─────────────────
 *
 * Le même flux joué deux fois sur le backend gl : relecture CPU
 * (c->gpu_copy = false, l'ancien chemin, référence) puis copie GPU
 * (be->tex_copy). Toutes les cibles et les formats que COPY_TEX et SURF_TEX
 * peuvent viser, des rectangles décalés, une sous-image par-dessus une copie
 * GPU (rapatriement), des mipmaps automatiques (restent sur la relecture),
 * un redimensionnement de SURF_TEX ; puis on compare les texels (dans les
 * composantes que le format garde) et un dessin de la texture, à l'octet. */
#define GC_PAT1  0x20000u      /* motif 64×64 de la surface 1 */
#define GC_PAT7  0x24000u      /* motif 24×12 de la surface 7 */
#define GC_TEXD  0x26000u      /* 32×16 texels constants */
#define GC_SUBD  0x27000u      /* 2×2 texels de sous-image */
#define GC_NLV   11
#define GC_MAXPX (64 * 64)

static uint32_t gc_pat(uint32_t x, uint32_t y, uint32_t k)
{
    return ((128u + x + y + k) & 255) << 24 | ((x * 4 + k) & 255) << 16 |
           ((y * 4) & 255) << 8 | (((x ^ y) * 3 + k) & 255);
}

static void run_gpu_copy(QgpuCore *c, uint8_t *shmem)
{
    /* niveaux relus : texture, face, niveau, masque des composantes gardées */
    static const struct { uint32_t tex, face, lvl, mask; const char *nom; } lv[GC_NLV] = {
        { 60, 0, 0, 0xFFFFFFFF, "2D RGBA, rectangle décalé + sous-image + 2e copie" },
        { 61, 0, 0, 0x00FF0000, "2D LUMINANCE" },
        { 62, 4, 0, 0x00FFFFFF, "cube face +Z, RGB" },
        { 62, 0, 0, 0x00FFFFFF, "cube face +X (intacte)" },
        { 63, 0, 0, 0xFFFFFFFF, "rectangle RGBA" },
        { 64, 0, 0, 0xFFFFFFFF, "SURF_TEX 2D redimensionnée" },
        { 65, 0, 0, 0xFFFFFFFF, "SURF_TEX rectangle" },
        { 66, 0, 0, 0xFFFFFFFF, "3D, tranche 2" },
        { 67, 0, 0, 0xFFFFFFFF, "1D" },
        { 68, 0, 0, 0xFFFFFFFF, "2D mipmaps auto (relecture), niveau 0" },
        { 68, 0, 1, 0xFFFFFFFF, "2D mipmaps auto (relecture), niveau 1" },
    };
    static uint32_t got[2][GC_NLV][GC_MAXPX], n[2][GC_NLV], img[2][64 * 64];
    static uint32_t sts[2][16];
    uint64_t gpu_copies[2] = { 0, 0 }, fetches[2] = { 0, 0 };
    bool keep = c->gpu_copy, has3d = (c->caps & QGPU_CAP_GL14) != 0;
    Emit e, v;
    uint32_t m, i, x, y, k;
    int bad;

    printf("-- copies surface → texture sur le GPU (27/09) --\n");
    if (!c->be->tex_copy) {
        printf("  –    backend %s sans tex_copy : relecture seule (ignoré)\n", c->be->name);
        return;
    }
    e.base = v.base = shmem;
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++)
            qgpu_st32(shmem + GC_PAT1 + (y * 64 + x) * 4, gc_pat(x, y, 0));
    for (y = 0; y < 12; y++)
        for (x = 0; x < 24; x++)
            qgpu_st32(shmem + GC_PAT7 + (y * 24 + x) * 4, gc_pat(x, y, 77));
    for (i = 0; i < 32 * 16; i++)
        qgpu_st32(shmem + GC_TEXD + i * 4, 0xFF102030);
    for (i = 0; i < 4; i++)
        qgpu_st32(shmem + GC_SUBD + i * 4, 0xFFABCDEF);

    for (m = 0; m < 2; m++) {
        QgpuCopyStats before;
        uint32_t ns = 0;

        qgpu_core_reset(c);
        c->gpu_copy = m == 1;
        before = c->cstats;
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
        emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
        emit(&e, 7); emit(&e, 24); emit(&e, 12); emit(&e, QGPU_FMT_XRGB8888);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_UPLOAD, QGPU_LEN_SURF_XFER));
        emit(&e, 1); emit(&e, GC_PAT1); emit(&e, 64 * 4); emit(&e, 0); emit(&e, 0);
        emit(&e, 64); emit(&e, 64);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_UPLOAD, QGPU_LEN_SURF_XFER));
        emit(&e, 7); emit(&e, GC_PAT7); emit(&e, 24 * 4); emit(&e, 0); emit(&e, 0);
        emit(&e, 24); emit(&e, 12);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
        sts[m][ns++] = qgpu_core_execute(c, CMD_OFF, e.off - e.start);

        /* 60 : 2D RGBA 32×16 constante, rectangle décalé */
        e.off = e.start = CMD_OFF;
        tcreate3(&e, 60, QGPU_TT_2D);
        timage3(&e, 60, QGPU_TT_2D, 0, 32, 16, 1, 0x1908, 0x80E1, 0x8367, GC_TEXD, 32 * 4, 0);
        tparam(&e, 60, QGPU_TP_MIN_FILTER, 0x2600);
        tparam(&e, 60, QGPU_TP_MAG_FILTER, 0x2600);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 60); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, 3); emit(&e, 2); emit(&e, 0);
        emit(&e, 5); emit(&e, 7); emit(&e, 20); emit(&e, 9);
        /* 61 : luminance 16×16 */
        tcreate3(&e, 61, QGPU_TT_2D);
        timage3(&e, 61, QGPU_TT_2D, 0, 16, 16, 1, 0x1909, 0x1909, 0x1401, QGPU_TEX_NO_DATA, 0, 0);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 61); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, 0); emit(&e, 0); emit(&e, 0);
        emit(&e, 10); emit(&e, 20); emit(&e, 16); emit(&e, 16);
        /* 62 : cube RGB, face +Z */
        tcreate3(&e, 62, QGPU_TT_CUBE_MAP);
        for (k = 0; k < 6; k++)
            timage3(&e, 62, QGPU_TT_CUBE_FACE(k), 0, 16, 16, 1, 0x1907, 0x1907, 0x1401,
                    QGPU_TEX_NO_DATA, 0, 0);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 62); emit(&e, QGPU_TT_CUBE_FACE(4)); emit(&e, 0); emit(&e, 2); emit(&e, 1); emit(&e, 0);
        emit(&e, 30); emit(&e, 40); emit(&e, 12); emit(&e, 13);
        /* 63 : rectangle 40×30 */
        tcreate3(&e, 63, QGPU_TT_RECTANGLE);
        timage3(&e, 63, QGPU_TT_RECTANGLE, 0, 40, 30, 1, 0x1908, 0x1908, 0x1401,
                QGPU_TEX_NO_DATA, 0, 0);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 63); emit(&e, QGPU_TT_RECTANGLE); emit(&e, 0); emit(&e, 0); emit(&e, 0); emit(&e, 0);
        emit(&e, 1); emit(&e, 2); emit(&e, 40); emit(&e, 30);
        sts[m][ns++] = qgpu_core_execute(c, CMD_OFF, e.off - e.start);

        /* 64 : SURF_TEX 2D de 7 (24×12), de 1 (64×64), de 7 encore ; 65 : rectangle */
        e.off = e.start = CMD_OFF;
        tcreate3(&e, 64, QGPU_TT_2D);
        for (k = 0; k < 3; k++) {
            emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
            emit(&e, 64); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, k == 1 ? 1 : 7);
        }
        tcreate3(&e, 65, QGPU_TT_RECTANGLE);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_TEX, QGPU_LEN_SURF_TEX));
        emit(&e, 65); emit(&e, QGPU_TT_RECTANGLE); emit(&e, 0); emit(&e, 7);
        sts[m][ns++] = qgpu_core_execute(c, CMD_OFF, e.off - e.start);

        /* 66 : 3D 8×8×4, tranche 2 */
        if (has3d) {
            e.off = e.start = CMD_OFF;
            tcreate3(&e, 66, QGPU_TT_3D);
            timage3(&e, 66, QGPU_TT_3D, 0, 8, 8, 4, 0x1908, 0x1908, 0x1401, QGPU_TEX_NO_DATA, 0, 0);
            emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
            emit(&e, 66); emit(&e, QGPU_TT_3D); emit(&e, 0); emit(&e, 1); emit(&e, 1); emit(&e, 2);
            emit(&e, 3); emit(&e, 3); emit(&e, 6); emit(&e, 5);
            sts[m][ns++] = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        }
        /* 67 : 1D 32 ; 68 : 2D 16×16 à mipmaps automatiques */
        e.off = e.start = CMD_OFF;
        tcreate3(&e, 67, QGPU_TT_1D);
        timage3(&e, 67, QGPU_TT_1D, 0, 32, 1, 1, 0x1908, 0x1908, 0x1401, QGPU_TEX_NO_DATA, 0, 0);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 67); emit(&e, QGPU_TT_1D); emit(&e, 0); emit(&e, 4); emit(&e, 0); emit(&e, 0);
        emit(&e, 9); emit(&e, 33); emit(&e, 20); emit(&e, 1);
        tcreate3(&e, 68, QGPU_TT_2D);
        tparam(&e, 68, QGPU_TP_GENERATE_MIPMAP, 1);
        timage3(&e, 68, QGPU_TT_2D, 0, 16, 16, 1, 0x1908, 0x1908, 0x1401, QGPU_TEX_NO_DATA, 0, 0);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 68); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, 0); emit(&e, 0); emit(&e, 0);
        emit(&e, 20); emit(&e, 20); emit(&e, 16); emit(&e, 16);
        /* sous-image par-dessus la copie GPU de 60 (rapatriement), puis une
           seconde copie GPU ailleurs dans le même niveau */
        tsub(&e, 60, QGPU_TT_2D, 0, 0, 0, 0, 2, 2, 1, 0x80E1, 0x8367, GC_SUBD);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_COPY_TEX, QGPU_LEN_COPY_TEX));
        emit(&e, 60); emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, 20); emit(&e, 10); emit(&e, 0);
        emit(&e, 0); emit(&e, 0); emit(&e, 10); emit(&e, 5);
        sts[m][ns++] = qgpu_core_execute(c, CMD_OFF, e.off - e.start);

        /* dessin de 60 (REPLACE, NEAREST) sur toute la surface 1 */
        v.off = v.start = VTX_OFF;
        tex_quad(&v, 1, 1, 1, 1, 1, 1);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_TEXTURE, 1);
        state(&e, QGPU_SK_TEX_BIND, 60);
        state(&e, QGPU_SK_TEX_ENV_MODE, 0x1E01);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES_TEX, QGPU_LEN_DRAW));
        emit(&e, 6); emit(&e, VTX_OFF);
        state(&e, QGPU_SK_TEXTURE, 0);
        readback_cmd(&e, 1);
        sts[m][ns++] = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        memcpy(img[m], shmem + RB_OFF, sizeof(img[m]));

        gpu_copies[m] = (c->cstats.copy_tex_gpu - before.copy_tex_gpu) +
                        (c->cstats.surf_tex_gpu - before.surf_tex_gpu);
        fetches[m] = c->cstats.fetch - before.fetch;
        for (i = 0; i < GC_NLV; i++) {
            const QgpuTexture *t = &c->tex[lv[i].tex];
            const QgpuTexLevel *l = &t->level[lv[i].face][lv[i].lvl];
            const uint32_t *p;
            n[m][i] = 0;
            if (lv[i].tex == 66 && !has3d)
                continue;
            p = qgpu_core_tex_px(c, lv[i].tex, lv[i].face, lv[i].lvl);
            if (p && l->w * l->h * l->d <= GC_MAXPX) {
                n[m][i] = l->w * l->h * l->d;
                for (k = 0; k < n[m][i]; k++)
                    got[m][i][k] = p[k] & lv[i].mask;
            }
        }
        for (i = 0; i < ns; i++)
            CHECK(sts[m][i] == QGPU_ST_OK, "%s, étape %u : st %u",
                  m ? "copie GPU" : "relecture", i, sts[m][i]);
    }
    c->gpu_copy = keep;

    CHECK(gpu_copies[0] == 0 && gpu_copies[1] == (has3d ? 11u : 10u) && fetches[1] >= 1,
          "copies par le GPU : relecture %llu, GPU %llu (attendu %u : tout sauf les mipmaps "
          "automatiques), rapatriements %llu",
          (unsigned long long)gpu_copies[0], (unsigned long long)gpu_copies[1],
          has3d ? 11u : 10u, (unsigned long long)fetches[1]);
    for (i = 0; i < GC_NLV; i++) {
        if (lv[i].tex == 66 && !has3d)
            continue;
        bad = -1;
        for (k = 0; k < n[0][i] && bad < 0; k++)
            if (got[0][i][k] != got[1][i][k])
                bad = (int)k;
        CHECK(n[0][i] && n[0][i] == n[1][i] && bad < 0,
              "texels identiques relecture/GPU — %s (%u texels%s, 1er écart %d : %08x/%08x)",
              lv[i].nom, n[0][i], n[0][i] == n[1][i] ? "" : " : TAILLES DIFFÉRENTES", bad,
              bad >= 0 ? got[0][i][bad] : 0, bad >= 0 ? got[1][i][bad] : 0);
    }
    /* repères absolus (la relecture elle-même est éprouvée ailleurs) */
    CHECK(got[1][0][0] == 0xFFABCDEF && got[1][0][2 * 32 + 3] == gc_pat(5, 7 + 8, 0) &&
          got[1][0][10 * 32 + 20] == gc_pat(0, 4, 0) && got[1][0][15 * 32 + 31] == 0xFF102030,
          "60 : sous-image %08x, copie retournée (3,2)=%08x (attendu %08x), 2e copie %08x, "
          "hors copie %08x", got[1][0][0], got[1][0][2 * 32 + 3], gc_pat(5, 15, 0),
          got[1][0][10 * 32 + 20], got[1][0][15 * 32 + 31]);
    CHECK(n[1][5] == 24 * 12 && got[1][5][0] == gc_pat(0, 0, 77) &&
          got[1][5][11 * 24 + 23] == gc_pat(23, 11, 77),
          "SURF_TEX redimensionnée : %u texels, ligne 0 = haut (%08x)", n[1][5], got[1][5][0]);
    CHECK(!memcmp(img[0], img[1], sizeof(img[0])),
          "dessin de la texture 60 identique à l'octet (relecture / GPU)");
}


/* ── v21 : programmes GLSL ────────────────────────────────────────────────── */

static void glsl_text(Emit *e, uint8_t *shmem, uint32_t *arena, uint32_t op, uint32_t id,
                      uint32_t a1, const char *text)
{
    uint32_t len = (uint32_t)strlen(text);
    memcpy(shmem + *arena, text, len);
    emit(e, QGPU_CMD_HDR(op, op == QGPU_OP_GLSL_SOURCE ? QGPU_LEN_GLSL_SOURCE
                                                       : QGPU_LEN_GLSL_ATTRIB));
    emit(e, id); emit(e, a1); emit(e, len); emit(e, *arena);
    *arena += (len + 3) & ~3u;
}
#define glsl_vs(e, sh, ar, id, t) glsl_text(e, sh, ar, QGPU_OP_GLSL_SOURCE, id, QGPU_GLSL_VERTEX, t)
#define glsl_fs(e, sh, ar, id, t) glsl_text(e, sh, ar, QGPU_OP_GLSL_SOURCE, id, QGPU_GLSL_FRAGMENT, t)
#define glsl_attrib(e, sh, ar, id, loc, n) glsl_text(e, sh, ar, QGPU_OP_GLSL_ATTRIB, id, loc, n)

static void glsl_uniform(Emit *e, uint8_t *shmem, uint32_t *arena, uint32_t id, uint32_t slot,
                         uint32_t type, uint32_t n, const char *name)
{
    uint32_t len = (uint32_t)strlen(name);
    memcpy(shmem + *arena, name, len);
    emit(e, QGPU_CMD_HDR(QGPU_OP_GLSL_UNIFORM, QGPU_LEN_GLSL_UNIFORM));
    emit(e, id); emit(e, slot); emit(e, type); emit(e, n); emit(e, len); emit(e, *arena);
    *arena += (len + 3) & ~3u;
}

static void glsl_link(Emit *e, uint32_t id)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_GLSL_LINK, QGPU_LEN_GLSL_LINK));
    emit(e, id);
}

/* n emplacements de 4 mots bruts */
static void glsl_values(Emit *e, uint8_t *shmem, uint32_t *arena, uint32_t id, uint32_t first,
                        uint32_t n, const uint32_t *w)
{
    uint32_t i;
    for (i = 0; i < n * 4; i++) {
        qgpu_st32(shmem + *arena + i * 4, w[i]);
    }
    emit(e, QGPU_CMD_HDR(QGPU_OP_GLSL_UNIFORMS, QGPU_LEN_GLSL_UNIFORMS));
    emit(e, id); emit(e, first); emit(e, n); emit(e, *arena);
    *arena += n * 16;
}

static void glsl_valf(Emit *e, uint8_t *shmem, uint32_t *arena, uint32_t id, uint32_t slot,
                      float x, float y, float z, float w)
{
    uint32_t v[4] = { qgpu_f2u(x), qgpu_f2u(y), qgpu_f2u(z), qgpu_f2u(w) };
    glsl_values(e, shmem, arena, id, slot, 1, v);
}

static void glsl_vali(Emit *e, uint8_t *shmem, uint32_t *arena, uint32_t id, uint32_t slot,
                      int32_t x, int32_t y, int32_t z, int32_t w)
{
    uint32_t v[4] = { (uint32_t)x, (uint32_t)y, (uint32_t)z, (uint32_t)w };
    glsl_values(e, shmem, arena, id, slot, 1, v);
}

static int near_px(uint32_t p, uint32_t want, int tol)
{
    int k;
    for (k = 0; k < 3; k++) {
        int a = (int)((p >> (8 * k)) & 255), b = (int)((want >> (8 * k)) & 255);
        if (a - b > tol || b - a > tol) {
            return 0;
        }
    }
    return 1;
}

/* Contexte 0, surface 1, projection « pixels ». */
static uint32_t v21_setup(QgpuCore *c, uint8_t *shmem)
{
    Emit e;
    float m[16], mv[16];
    qgpu_core_reset(c);
    e.base = shmem;
    mat_ortho_px(m);
    mat_identity(mv);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888 | QGPU_FMT_FLAG_DEPTH);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 1);
    set_matrix(&e, QGPU_MTX_PROJECTION, m);
    set_matrix(&e, QGPU_MTX_MODELVIEW, mv);
    return qgpu_core_execute(c, CMD_OFF, e.off - e.start);
}

/* triangle haut-gauche (4,4) (60,4) (4,20), couleur conventionnelle */
static void v21_tri(uint8_t *shmem, float r, float g, float b)
{
    Emit v;
    v.base = shmem;
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4, 4, r, g, b, 1);
    rv2c(&v, 60, 4, r, g, b, 1);
    rv2c(&v, 4, 20, r, g, b, 1);
}

/* quadrilatère plein écran */
static void v21_full(uint8_t *shmem)
{
    Emit v;
    v.base = shmem;
    v.off = v.start = VTX_OFF;
    rv2c(&v, 0, 0, 1, 1, 1, 1);
    rv2c(&v, 64, 0, 1, 1, 1, 1);
    rv2c(&v, 64, 64, 1, 1, 1, 1);
    rv2c(&v, 0, 64, 1, 1, 1, 1);
}

/* efface en bleu, dessine le triangle (ou le plein écran), relit */
static uint32_t v21_draw(QgpuCore *c, Emit *e, uint32_t fmt, int full)
{
    clear_cmd(e, QGPU_CLEAR_COLOR | QGPU_CLEAR_DEPTH, 0xFF0000FF, 1.0f);
    if (full) {
        draw_raw(e, QGPU_PRIM_MODE_QUADS, 4, fmt, 4, QGPU_IDX_NONE, 0);
    } else {
        draw_raw(e, QGPU_PRIM_MODE_TRIANGLES, 3, fmt, 3, QGPU_IDX_NONE, 0);
    }
    readback_cmd(e, 1);
    return qgpu_core_execute(c, CMD_OFF, e->off - e->start);
}

/* Un programme de sommets + fragments, défini et lié ; rend le statut. */
static uint32_t v21_prog(QgpuCore *c, uint8_t *shmem, uint32_t *arena, uint32_t id,
                         const char *vs, const char *fs)
{
    Emit e;
    e.base = shmem;
    e.off = e.start = CMD_OFF;
    prog_create(&e, id, QGPU_PT_GLSL);
    if (vs) {
        glsl_vs(&e, shmem, arena, id, vs);
    }
    if (fs) {
        glsl_fs(&e, shmem, arena, id, fs);
    }
    glsl_link(&e, id);
    return qgpu_core_execute(c, CMD_OFF, e.off - e.start);
}

/* DarkPlaces : textes extraits de ses sources (tests/dp_glsl_extract.py),
   facultatifs. Chaque ligne du fichier de permutations est « V F|préambule » :
   shaders de sommets / fragments présents, et les #define que DarkPlaces place
   devant le texte (R_GLSL_CompilePermutation). */
static char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    char *b;
    long n;
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    if (b) {
        b[n] = 0;
        if (len) {
            *len = (size_t)n;
        }
    }
    return b;
}

static void run_v21_dp(QgpuCore *c, uint8_t *shmem)
{
    const char *dir = getenv("QGPU_TEST_DP");
    char path[512], *body, *perms, *line, *save = NULL;
    uint32_t n = 0, bad = 0, st, id = 0, npp_kept = 0;
    size_t blen;

    if (!dir || !*dir) {
        printf("  –    DarkPlaces : QGPU_TEST_DP non posé (ignoré)\n");
        return;
    }
    snprintf(path, sizeof(path), "%s/default.glsl", dir);
    body = slurp(path, &blen);
    snprintf(path, sizeof(path), "%s/permutations.txt", dir);
    perms = slurp(path, NULL);
    if (!body || !perms) {
        CHECK(0, "DarkPlaces : %s illisible", dir);
        free(body);
        free(perms);
        return;
    }
    for (line = strtok_r(perms, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        /* « V F|préambule », « \n » littéraux → fins de ligne */
        char *pre = malloc(strlen(line) + 1), *vs, *fs;
        size_t i, o = 0, pl;
        uint32_t arena = ARENA_OFF;
        int hv = line[0] == '1', hf = line[2] == '1';
        Emit e;
        if (strlen(line) < 4 || line[3] != '|') {
            free(pre);
            continue;
        }
        line += 4;
        for (i = 0; line[i]; i++) {
            if (line[i] == '\\' && line[i + 1] == 'n') {
                pre[o++] = '\n';
                i++;
            } else {
                pre[o++] = line[i];
            }
        }
        pre[o] = 0;
        pl = o;
        vs = malloc(pl + blen + 32);
        fs = malloc(pl + blen + 32);
        snprintf(vs, pl + blen + 32, "#define VERTEX_SHADER\n%s%s", pre, body);
        snprintf(fs, pl + blen + 32, "#define FRAGMENT_SHADER\n%s%s", pre, body);
        /* le texte que GLEngine range : conditions faites par le plugin
           (pomppc_glslpp.h, contournement du préprocesseur de Tiger) */
        {
            unsigned long nf;
            char *v2 = glsl_pp_fix(vs, strlen(vs), &nf), *f2 = glsl_pp_fix(fs, strlen(fs), &nf);
            if (v2) { free(vs); vs = v2; } else { npp_kept++; }
            if (f2) { free(fs); fs = f2; } else { npp_kept++; }
        }
        st = v21_setup(c, shmem);
        e.base = shmem;
        e.off = e.start = CMD_OFF;
        prog_create(&e, id, QGPU_PT_GLSL);
        if (hv) {
            glsl_vs(&e, shmem, &arena, id, vs);
        }
        if (hf) {
            glsl_fs(&e, shmem, &arena, id, fs);
        }
        glsl_link(&e, id);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        n++;
        if (st != QGPU_ST_OK) {
            QgpuProgram *p = &c->ctx[0].prg.prog[id];
            bad++;
            printf("  FAIL DarkPlaces « %.60s » : st %u\n%s\n", line, st,
                   p->glsl && p->glsl->log ? p->glsl->log : "");
        }
        free(pre);
        free(vs);
        free(fs);
    }
    CHECK(n > 0 && bad == 0 && npp_kept == 0,
          "DarkPlaces : %u permutations, conditions faites comme le plugin (%u texte(s) gardé(s) "
          "tel(s) quel(s)), compilées et liées par l'hôte (%u refus)", n, npp_kept, bad);
    free(body);
    free(perms);
}

/* ── A4 : bloc d'état (STATE_BLOCK) ─────────────────────────────────────────
 *
 * Le cœur tire les clés de l'état brut de GLEngine. L'équivalence avec
 * compute_state du plugin se prouve dans l'invité (drapeau de contrôle
 * F_CHECK sur les jeux et les scènes gltest) ; ici : le contrat (longueurs,
 * drapeaux, refus), les fenêtres, quelques valeurs calculées à la main, les
 * clés chaudes jamais touchées, seules les clés changées posées, l'arrêt au
 * premier refus, le contrôle. */
typedef struct { uint32_t a[QGPU_SB_HDR + QGPU_SB_WORDS]; } SbBlk;

/* index du mot de l'état de GLEngine `off` dans les fenêtres, -1 hors fenêtre */
static int sb_idx(uint32_t off)
{
    static const uint32_t wo[4] = { QGPU_SB_W0_OFF, QGPU_SB_W1_OFF, QGPU_SB_W2_OFF, QGPU_SB_W3_OFF };
    static const uint32_t wn[4] = { QGPU_SB_W0_N, QGPU_SB_W1_N, QGPU_SB_W2_N, QGPU_SB_W3_N };
    uint32_t i, base = 0;
    for (i = 0; i < 4; i++) {
        if (off >= wo[i] && off < wo[i] + 4 * wn[i])
            return (int)(QGPU_SB_HDR + base + (off - wo[i]) / 4);
        base += wn[i];
    }
    return -1;
}

static void sb_b8(SbBlk *b, uint32_t off, uint32_t v)
{
    int i = sb_idx(off & ~3u);
    unsigned sh = 8 * (3 - (off & 3));
    if (i >= 0) b->a[i] = (b->a[i] & ~(0xFFu << sh)) | ((v & 0xFF) << sh);
}

static void sb_b16(SbBlk *b, uint32_t off, uint32_t v)
{
    int i = sb_idx(off & ~3u);
    unsigned sh = 8 * (2 - (off & 2));
    if (i >= 0) b->a[i] = (b->a[i] & ~(0xFFFFu << sh)) | ((v & 0xFFFF) << sh);
}

static void sb_b32(SbBlk *b, uint32_t off, uint32_t v)
{
    int i = sb_idx(off);
    if (i >= 0) b->a[i] = v;
}

static uint32_t sb_send(QgpuCore *c, uint8_t *shmem, const SbBlk *b, const uint32_t *chk)
{
    Emit e;
    uint32_t i;
    e.base = shmem;
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_STATE_BLOCK, chk ? QGPU_LEN_STATE_BLOCK_CHECK : QGPU_LEN_STATE_BLOCK));
    for (i = 0; i < QGPU_SB_HDR + QGPU_SB_WORDS; i++)
        emit(&e, b->a[i]);
    for (i = 0; chk && i < QGPU_SK_COUNT; i++)
        emit(&e, chk[i]);
    return qgpu_core_execute(c, CMD_OFF, e.off - e.start);
}

static void run_stblock(QgpuCore *c, uint8_t *shmem)
{
    SbBlk b;
    Emit e;
    uint32_t st, v[QGPU_SK_COUNT], ref[QGPU_SK_COUNT], sets;
    uint64_t diff;
    const uint32_t all = QGPU_SB_F_ALL & ~QGPU_SB_F_CHECK;
    unsigned k;
    printf("-- A4 : bloc d'état (STATE_BLOCK) --\n");
    CHECK(QGPU_OP_STATE_BLOCK == 0x0080 && QGPU_CAP_STATE_BLOCK == 0x8000 &&
          QGPU_SB_WORDS == 104 && QGPU_LEN_STATE_BLOCK == 109 &&
          QGPU_LEN_STATE_BLOCK_CHECK == 109 + QGPU_SK_COUNT &&
          QGPU_LEN_STATE_BLOCK_CHECK - 1 <= QGPU_MAX_CMD_ARGS_LONG, "contrat A4");
    CHECK(c->caps & QGPU_CAP_STATE_BLOCK, "A4 : capacité annoncée par le cœur");
    /* chaque offset lu est dans une fenêtre (même liste que le cœur) */
    {
        static const uint32_t offs[] = { 0x24ad, 0x24ae, 0x2d44, 0x2d46, 0x2d48, 0x2d4a, 0x2d4b,
            0x2d4c, 0x2d4d, 0x2d60, 0x2d64, 0x2d66, 0x2d68, 0x2d6e, 0x2d70, 0x2d7c, 0x2d80, 0x2d82,
            0x2d84, 0x2db4, 0x2dc4, 0x2dc8, 0x2de0, 0x2dec, 0x2df0, 0x2df8, 0x2e04, 0x2e0a, 0x2e0b,
            0x2e20, 0x2e26, 0x2e28, 0x2e2c, 0x2e30, 0x2e33, 0x2e38, 0x2e40, 0x2e43, 0x2e44,
            0x30bc, 0x30c0, 0x30c4, 0x30c8, 0x30cc, 0x30d4, 0x3168, 0x316c, 0x3170, 0x3172,
            0x3174, 0x3176, 0x3178, 0x317a, 0x317b, 0x317c, 0x317d, 0x3180, 0x318c, 0x3190,
            0x3194, 0x3198, 0x319c, 0x31a0, 0x31a2, 0x31a4, 0x31a6, 0x31c0 };
        unsigned i, bad = 0;
        for (i = 0; i < sizeof(offs) / sizeof(offs[0]); i++)
            if (sb_idx(offs[i] & ~3u) < 0) bad++;
        CHECK(!bad, "A4 : %u offset(s) de GLEngine hors des fenêtres", bad);
    }

    /* sans contexte, longueurs et drapeaux */
    qgpu_core_reset(c);
    memset(&b, 0, sizeof(b));
    b.a[0] = all | QGPU_SB_F_RAW;
    b.a[1] = W; b.a[2] = H;
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_NO_CTX, "A4 sans contexte : %u", st);
    st = v21_setup(c, shmem);
    CHECK(st == QGPU_ST_OK, "A4 contexte : %u", st);
    e.base = shmem;
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_STATE_BLOCK, QGPU_LEN_STATE_BLOCK - 1));
    for (k = 0; k < QGPU_LEN_STATE_BLOCK - 2; k++) emit(&e, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "A4 longueur fausse : %u", st);
    b.a[0] = all | 0x10;
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_BAD_ARG, "A4 drapeau inconnu : %u", st);
    b.a[0] = all | QGPU_SB_F_CHECK;
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_BAD_ARG, "A4 F_CHECK sans vecteur : %u", st);
    b.a[0] = all;
    b.a[1] = QGPU_MAX_SURF_DIM + 1;
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_BAD_ARG, "A4 largeur hors bornes : %u", st);
    {   /* sans la capacité : opcode inconnu */
        uint32_t caps = c->caps;
        c->caps &= ~QGPU_CAP_STATE_BLOCK;
        b.a[1] = W;
        st = sb_send(c, shmem, &b, NULL);
        c->caps = caps;
        CHECK(st == QGPU_ST_BAD_OPCODE, "A4 sans capacité : %u", st);
    }

    /* état brut tout à zéro (sauf l'atténuation de point 1, 0, 0, que le
       backend de référence exige) : valeurs neutres de compute_state */
    memset(&b, 0, sizeof(b));
    b.a[0] = all | QGPU_SB_F_RAW;
    b.a[1] = W; b.a[2] = H;
    sb_b32(&b, 0x30cc, qgpu_f2u(1.0f));
    /* clés chaudes posées avant : le bloc ne doit pas y toucher */
    e.off = e.start = CMD_OFF;
    state(&e, QGPU_SK_UNIT(5) + QGPU_SK_U_ENV_MODE, 0x1E01);
    state(&e, QGPU_SK_COMBINE(2), QGPU_COMBINE_DEFAULT);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "A4 clés chaudes : %u", st);
    st = sb_send(c, shmem, &b, NULL);
    {
        const uint32_t *s = c->ctx[0].st.v;
        CHECK(st == QGPU_ST_OK && s[QGPU_SK_DEPTH_TEST] == 0 && s[QGPU_SK_DEPTH_FUNC] == 0x0201 &&
              s[QGPU_SK_DEPTH_WRITE] == 0 && s[QGPU_SK_COLOR_MASK] == 0 &&
              s[QGPU_SK_BLEND_SRC_RGB] == 1 && s[QGPU_SK_BLEND_EQ_A] == 0x8006 &&
              s[QGPU_SK_ALPHA_FUNC] == 0x0207 && s[QGPU_SK_STENCIL_FUNC] == 0x0207 &&
              s[QGPU_SK_STENCIL_OP_ZPASS] == 0x1E00 && s[QGPU_SK_STENCIL_VALUE_MASK] == 0xFF &&
              s[QGPU_SK_LINE_WIDTH] == qgpu_f2u(1.0f) && s[QGPU_SK_POINT_SIZE] == qgpu_f2u(1.0f) &&
              s[QGPU_SK_SHADE_MODEL] == 0x1D01 && s[QGPU_SK_CULL_MODE] == 0x0405 &&
              s[QGPU_SK_FRONT_FACE] == 0x0901 && s[QGPU_SK_COLOR_MAT_FACE] == 0x0408 &&
              s[QGPU_SK_COLOR_MAT_MODE] == 0x1602 && s[QGPU_SK_COLOR_CONTROL] == 0x81F9 &&
              s[QGPU_SK_FOG_DENSITY] == qgpu_f2u(0.0f) && s[QGPU_SK_LOGIC_OP_MODE] == QGPU_LO_COPY &&
              s[QGPU_SK_POLYGON_MODE_BACK] == QGPU_POLY_FILL && s[QGPU_SK_LINE_STIPPLE_FACTOR] == 1 &&
              s[QGPU_SK_POINT_SIZE_MAX] == qgpu_f2u(64.0f) && s[QGPU_SK_COLOR_SUM] == QGPU_CSUM_OFF &&
              s[QGPU_SK_UNIT(5) + QGPU_SK_U_ENV_MODE] == 0x1E01 &&
              s[QGPU_SK_COMBINE(2)] == QGPU_COMBINE_DEFAULT,
              "A4 état neutre : %u (profondeur %x, point max %x)", st,
              s[QGPU_SK_DEPTH_FUNC], s[QGPU_SK_POINT_SIZE_MAX]);
    }
    /* même bloc : aucune clé posée */
    sets = (uint32_t)c->sb_sets;
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_OK && c->sb_sets == sets, "A4 bloc identique : %u clés posées",
          (unsigned)(c->sb_sets - sets));

    /* valeurs calculées à la main */
    sb_b8(&b, 0x2dc8, 1); sb_b16(&b, 0x2dc4, 0x0203);             /* profondeur LEQUAL */
    sb_b8(&b, 0x2e44, 1);
    sb_b8(&b, 0x2e40, 1); sb_b8(&b, 0x2e42, 1);                   /* R et B */
    sb_b8(&b, 0x2d84, 1); sb_b16(&b, 0x2d68, 0x0302); sb_b16(&b, 0x2d6a, 0x0303);
    sb_b16(&b, 0x2d6c, 1); sb_b16(&b, 0x2d6e, 0); sb_b16(&b, 0x2d80, 0x8006); sb_b16(&b, 0x2d82, 0x800A);
    sb_b8(&b, 0x3190, 1);                                          /* ciseaux 8,4 16×10 */
    sb_b32(&b, 0x3180, 8); sb_b32(&b, 0x3184, 4); sb_b32(&b, 0x3188, 16); sb_b32(&b, 0x318c, 10);
    sb_b32(&b, 0x31c0, 1); b.a[3] = 8; b.a[0] |= QGPU_SB_F_STENCIL; /* stencil */
    sb_b16(&b, 0x31a0, 0x0202); sb_b32(&b, 0x319c, 0x1FF); sb_b32(&b, 0x3198, 0x0F);
    sb_b16(&b, 0x31a2, 0x1E01); sb_b16(&b, 0x31a4, 0x1E02); sb_b16(&b, 0x31a6, 0x8507);
    sb_b8(&b, 0x2e0a, 1);                                          /* brouillard 0,5 0,25 1 1 */
    sb_b32(&b, 0x2de0, qgpu_f2u(0.5f)); sb_b32(&b, 0x2de4, qgpu_f2u(0.25f));
    sb_b32(&b, 0x2de8, qgpu_f2u(1.0f)); sb_b32(&b, 0x2dec, qgpu_f2u(1.0f));
    sb_b32(&b, 0x2e20, qgpu_f2u(2.6f));                            /* ligne 2,6 → 3 */
    sb_b8(&b, 0x317d, 1); sb_b32(&b, 0x3168, qgpu_f2u(1e9f));      /* décalage borné */
    sb_b16(&b, 0x3170, QGPU_POLY_LINE);                            /* brut : LINE */
    b.a[QGPU_SB_HDR + QGPU_SB_WORDS - 8 + 6] = qgpu_f2u(40.0f);    /* biais d'unité 6 */
    st = sb_send(c, shmem, &b, NULL);
    {
        const uint32_t *s = c->ctx[0].st.v;
        CHECK(st == QGPU_ST_OK && s[QGPU_SK_DEPTH_TEST] == 1 && s[QGPU_SK_DEPTH_FUNC] == 0x0203 &&
              s[QGPU_SK_DEPTH_WRITE] == 1 && s[QGPU_SK_COLOR_MASK] == 5 && s[QGPU_SK_BLEND] == 1 &&
              s[QGPU_SK_BLEND_SRC_RGB] == 0x0302 && s[QGPU_SK_BLEND_EQ_A] == 0x800A &&
              s[QGPU_SK_SCISSOR] == 1 && s[QGPU_SK_SCISSOR_X] == 8 &&
              s[QGPU_SK_SCISSOR_Y] == H - 14 && s[QGPU_SK_SCISSOR_W] == 16 && s[QGPU_SK_SCISSOR_H] == 10 &&
              s[QGPU_SK_STENCIL_TEST] == 1 && s[QGPU_SK_STENCIL_FUNC] == 0x0202 &&
              s[QGPU_SK_STENCIL_REF] == 0xFF && s[QGPU_SK_STENCIL_VALUE_MASK] == 0x0F &&
              s[QGPU_SK_STENCIL_OP_ZPASS] == 0x8507 &&
              s[QGPU_SK_FOG] == 1 && s[QGPU_SK_FOG_COLOR] == 0xFF8040FF &&
              s[QGPU_SK_LINE_WIDTH] == qgpu_f2u(3.0f) &&
              s[QGPU_SK_POLY_OFFSET] == 1 && s[QGPU_SK_POLY_FACTOR] == qgpu_f2u(999999.0f) &&
              s[QGPU_SK_POLYGON_MODE_FRONT] == QGPU_POLY_LINE &&
              s[QGPU_SK_TEX_LOD_BIAS(6)] == qgpu_f2u(16.0f),
              "A4 valeurs : %u (ciseaux y %u, brouillard %08x)", st, s[QGPU_SK_SCISSOR_Y],
              s[QGPU_SK_FOG_COLOR]);
    }
    /* chemin non brut : modes de polygone pleins ; sans F_STENCIL : pas de test */
    b.a[0] &= ~(QGPU_SB_F_RAW | QGPU_SB_F_STENCIL);
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_OK && c->ctx[0].st.v[QGPU_SK_POLYGON_MODE_FRONT] == QGPU_POLY_FILL &&
          c->ctx[0].st.v[QGPU_SK_STENCIL_TEST] == 0 && c->ctx[0].st.v[QGPU_SK_STENCIL_REF] == 0,
          "A4 chemin non brut : %u", st);
    /* brouillard coupé : couleur conservée sous F_VALID, 0 sinon */
    sb_b8(&b, 0x2e0a, 0);
    b.a[0] |= QGPU_SB_F_VALID;
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_OK && c->ctx[0].st.v[QGPU_SK_FOG_COLOR] == 0xFF8040FF,
          "A4 couleur de brouillard conservée : %08x", c->ctx[0].st.v[QGPU_SK_FOG_COLOR]);
    b.a[0] &= ~QGPU_SB_F_VALID;
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_OK && c->ctx[0].st.v[QGPU_SK_FOG_COLOR] == 0,
          "A4 couleur de brouillard sans F_VALID : %08x", c->ctx[0].st.v[QGPU_SK_FOG_COLOR]);
    /* sans F_V7 : ni éclairage ni faces (plage 1..LIGHTING) */
    b.a[0] &= ~QGPU_SB_F_V7;
    sb_b16(&b, 0x3176, 0x0404);
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_OK && c->ctx[0].st.v[QGPU_SK_CULL_MODE] == 0x0405, "A4 sans F_V7 : %u", st);
    b.a[0] |= QGPU_SB_F_V7;
    /* premier refus : statut de SET_STATE, clés suivantes non posées */
    sb_b16(&b, 0x2dc4, 0x0999);                                    /* profondeur invalide */
    sb_b8(&b, 0x2d66, 1); sb_b16(&b, 0x2d64, 0x0201);             /* alpha après */
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_BAD_ARG && c->ctx[0].st.v[QGPU_SK_DEPTH_FUNC] == 0x0203 &&
          c->ctx[0].st.v[QGPU_SK_ALPHA_TEST] == 0, "A4 refus au premier écart : %u", st);
    sb_b16(&b, 0x2dc4, 0x0203);
    st = sb_send(c, shmem, &b, NULL);
    CHECK(st == QGPU_ST_OK && c->ctx[0].st.v[QGPU_SK_ALPHA_TEST] == 1, "A4 reprise : %u", st);

    /* contrôle : vecteur de l'invité identique → 0 écart ; faux → compté,
       et c'est le vecteur de l'invité qui est posé */
    qgpu_state_block_compute(b.a, &c->ctx[0].st, v);
    memcpy(ref, v, sizeof(ref));
    b.a[0] |= QGPU_SB_F_CHECK;
    diff = c->sb_diff;
    st = sb_send(c, shmem, &b, ref);
    CHECK(st == QGPU_ST_OK && c->sb_diff == diff, "A4 contrôle identique : %u", st);
    ref[QGPU_SK_BLEND_DST_RGB] = 0x0304;
    ref[QGPU_SK_UNIT(3) + QGPU_SK_U_BIND] = 77;                    /* chaude : ignorée */
    st = sb_send(c, shmem, &b, ref);
    CHECK(st == QGPU_ST_OK && c->sb_diff == diff + 1 &&
          c->ctx[0].st.v[QGPU_SK_BLEND_DST_RGB] == 0x0304 &&
          c->ctx[0].st.v[QGPU_SK_UNIT(3) + QGPU_SK_U_BIND] != 77,
          "A4 contrôle en écart : %u (écarts %llu)", st, (unsigned long long)(c->sb_diff - diff));
    qgpu_core_reset(c);
}

static void run_v22(QgpuCore *c, uint8_t *shmem)
{
    Emit e = {0}, v = {0};
    uint32_t st, caps = c->caps, src = 0, before;
    unsigned u, i, fn, scale, alpha;
    printf("-- v22 : ATI_texture_env_combine3 --\n");
    CHECK(QGPU_PROTO_VERSION == 22 && QGPU_CAP_COMBINE3 == 0x2000, "contrat v22");
    st = v21_setup(c, shmem);
    CHECK(st == QGPU_ST_OK, "v22 contexte : %u", st);
    e.base = v.base = shmem;
    /* Chaque unité refuse l'extension sans capacité, sans mutation. */
    c->caps &= ~QGPU_CAP_COMBINE3;
    for (u = 0; u < QGPU_MAX_UNITS; u++) {
        const uint32_t values[] = {
            QGPU_COMBINE(QGPU_CB_MODULATE_ADD, QGPU_CB_REPLACE, 0, 0),
            QGPU_COMBINE(QGPU_CB_REPLACE, QGPU_CB_MODULATE_SUBTRACT, 0, 0),
            QGPU_COMBINE_DEFAULT | QGPU_COMBINE_LITERAL_RGB(2, QGPU_CL_ONE),
            QGPU_COMBINE_DEFAULT | QGPU_COMBINE_LITERAL_A(2, QGPU_CL_ZERO)
        };
        for (i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
            before = c->ctx[0].st.v[QGPU_SK_COMBINE(u)];
            e.off = e.start = CMD_OFF;
            state(&e, QGPU_SK_COMBINE(u), values[i]);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            CHECK(st == QGPU_ST_BACKEND && c->ctx[0].st.v[QGPU_SK_COMBINE(u)] == before,
                  "v22 sans capacité unité%u cas%u : %u", u, i, st);
        }
    }
    c->caps = caps;
    {
        const uint32_t bad[] = {11, 0x60, 0x70, 0x300, 0xC00, 0x1000000,
                               3u << 12, 3u << 14, 3u << 16, 3u << 18, 3u << 20, 3u << 22};
        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            before = c->ctx[0].st.v[QGPU_SK_COMBINE(7)];
            e.off = e.start = CMD_OFF;
            state(&e, QGPU_SK_COMBINE(7), bad[i]);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            CHECK(st == QGPU_ST_BAD_ARG && c->ctx[0].st.v[QGPU_SK_COMBINE(7)] == before,
                  "v22 valeur invalide %x sans mutation : %u", bad[i], st);
        }
    }
    if (!(caps & QGPU_CAP_COMBINE3)) return;
    qgpu_st32(shmem + TEX_OFF, 0xCCCCCCCC);
    e.off = e.start = CMD_OFF;
    tex1x1(&e, 40, 0x1908, TEX_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "v22 texture : %u", st);
    for (i = 0; i < 3; i++) {
        const unsigned sources[] = {QGPU_CS_TEXTURE, QGPU_CS_PRIMARY, QGPU_CS_CONSTANT};
        src |= QGPU_COMBINE_SRC_RGB(i, sources[i], QGPU_CO_COLOR) |
               QGPU_COMBINE_SRC_A(i, sources[i], QGPU_CA_ALPHA);
    }
    v.off = v.start = VTX_OFF;
    rv2c(&v, 4, 4, .2f, .2f, .2f, .2f);
    rv2c(&v, 60, 4, .2f, .2f, .2f, .2f);
    rv2c(&v, 4, 20, .2f, .2f, .2f, .2f);
    for (u = 0; u <= 7; u += 7) {
        if (u >= 4 && (caps & QGPU_CAP_FIXED4)) {
            /* 07/10 : l'unité 7 n'existe qu'au pipeline programmable de
               l'hôte (NVIDIA : 4 unités fixes) ; le plugin n'y pose rien. */
            printf("  –    v22 unité %u : hors contrat sous QGPU_CAP_FIXED4\n", u);
            continue;
        }
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_UNIT(0) + QGPU_SK_U_ENABLE, 0);
        state(&e, QGPU_SK_UNIT(u) + QGPU_SK_U_ENABLE, 1);
        state(&e, QGPU_SK_UNIT(u) + QGPU_SK_U_BIND, 40);
        state(&e, QGPU_SK_UNIT(u) + QGPU_SK_U_ENV_MODE, 0x8570);
        state(&e, QGPU_SK_UNIT(u) + QGPU_SK_U_ENV_COLOR, 0xBFBFBFBF);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK, "v22 unité %u : %u", u, st);
        for (alpha = 0; alpha < 2; alpha++) for (fn = 8; fn <= 10; fn++) for (scale = 0; scale < 3; scale++) {
            float want = .8f * (191.0f / 255) + (fn == 10 ? -.2f : .2f) - (fn == 9 ? .5f : 0);
            unsigned b;
            want *= 1u << scale;
            b = (unsigned)((want > 1 ? 1 : want < 0 ? 0 : want) * 255 + .5f);
            e.off = e.start = CMD_OFF;
            state(&e, QGPU_SK_COMBINE_SRC(u), src);
            state(&e, QGPU_SK_COMBINE(u), alpha ?
                  QGPU_COMBINE(QGPU_CB_REPLACE, fn, 0, scale) | QGPU_COMBINE_LITERAL_RGB(0, QGPU_CL_ONE) :
                  QGPU_COMBINE(fn, QGPU_CB_REPLACE, scale, 0));
            state(&e, QGPU_SK_BLEND, alpha);
            state(&e, QGPU_SK_BLEND_SRC_RGB, 0x0302); /* SRC_ALPHA */
            state(&e, QGPU_SK_BLEND_DST_RGB, 0);
            st = v21_draw(c, &e, VF_P2C, 0);
            if (fn == QGPU_CB_MODULATE_SUBTRACT && qgpu_gl_combine4(c)) {
                /* NV_texture_env_combine4 n'a pas de soustraction : a0·a2 */
                float ap = .8f * (191.0f / 255) * (1u << scale);
                unsigned ba = (unsigned)((ap > 1 ? 1 : ap) * 255 + .5f);
                printf("  –    v22 unité%u %s fn10 scale%u : approché en combine4 (%06x, a0·a2 = %02x)\n",
                       u, alpha ? "alpha" : "RGB", 1u << scale, px(shmem, 8, 8), ba);
                continue;
            }
            CHECK(st == QGPU_ST_OK && near_px(px(shmem, 8, 8), b * 0x010101u, 3),
                  "v22 unité%u %s fn%u scale%u : %06x attendu %02x (st %u)",
                  u, alpha ? "alpha" : "RGB", fn, 1u << scale, px(shmem, 8, 8), b, st);
        }
        for (i = 0; i < 6; i++) for (alpha = 0; alpha < 2; alpha++) {
            /* ZERO/ONE sur chacun des trois arguments, opérande inversé. */
            unsigned arg = i / 2, lit = (i & 1) + 1;
            uint32_t cb = QGPU_COMBINE(QGPU_CB_MODULATE_ADD, QGPU_CB_MODULATE_ADD, 0, 0);
            uint32_t ls = 0;
            unsigned k;
            for (k = 0; k < 3; k++) {
                /* Après inversion : Arg1=0 pour isoler Arg0/2 ;
                   Arg0=0 pour isoler Arg1. */
                unsigned other = k == 1 || (arg == 1 && k == 0) ? QGPU_CL_ONE : QGPU_CL_ZERO;
                cb |= QGPU_COMBINE_LITERAL_RGB(k, k == arg ? lit : other) |
                      QGPU_COMBINE_LITERAL_A(k, k == arg ? lit : other);
                ls |= QGPU_COMBINE_SRC_RGB(k, QGPU_CS_TEXTURE0 + 3, QGPU_CO_ONE_MINUS_COLOR) |
                      QGPU_COMBINE_SRC_A(k, QGPU_CS_TEXTURE0 + 3, QGPU_CA_ONE_MINUS_ALPHA);
            }
            if (alpha) {
                /* RGB=1 pour voir l'alpha via SRC_ALPHA/ZERO. */
                cb = (cb & ~0x3F00Fu) | QGPU_CB_REPLACE | QGPU_COMBINE_LITERAL_RGB(0, QGPU_CL_ZERO);
            }
            e.off = e.start = CMD_OFF;
            state(&e, QGPU_SK_BLEND, alpha);
            state(&e, QGPU_SK_COMBINE(u), cb);
            state(&e, QGPU_SK_COMBINE_SRC(u), ls);
            st = v21_draw(c, &e, VF_P2C, 0);
            CHECK(st == QGPU_ST_OK && near_px(px(shmem, 8, 8), lit == QGPU_CL_ZERO ? 0xFFFFFF : 0, 2),
                  "v22 sources littérales arg%u lit%u alpha%u : %06x st%u", arg, lit, alpha, px(shmem, 8, 8), st);
        }
    }
}

static void run_v21(QgpuCore *c, uint8_t *shmem)
{
    static const char vs_basic[] =
        "void main()\n{\n    gl_FrontColor = gl_Color;\n    gl_Position = ftransform();\n}\n";
    static const char fs_tint[] =
        "uniform vec4 tint;\nvoid main()\n{\n    gl_FragColor = gl_Color * tint;\n}\n";
    bool has = (c->caps & QGPU_CAP_GLSL) != 0;
    uint32_t st, arena = ARENA_OFF, fixed_img[W * H];
    Emit e;

    printf("-- v21 : programmes GLSL (%s) --\n", has ? "tenus par le backend" : "non tenus");
    CHECK(QGPU_PROTO_VERSION >= 21 && QGPU_CAP_GLSL == 0x1000 && QGPU_PT_GLSL == 0x8B40,
          "version 21, QGPU_CAP_GLSL, QGPU_PT_GLSL");
    CHECK(QGPU_OP_GLSL_SOURCE == 0x76 && QGPU_OP_GLSL_ATTRIB == 0x77 &&
          QGPU_OP_GLSL_UNIFORM == 0x78 && QGPU_OP_GLSL_LINK == 0x79 &&
          QGPU_OP_GLSL_UNIFORMS == 0x7A && QGPU_OP_GLSL_INFO_LOG == 0x7B,
          "opcodes GLSL_* 0x76..0x7B");
    CHECK(QGPU_SK_UNIT(8) == 130 && QGPU_SK_UNIT(15) + 3 == 161 && QGPU_SK_COUNT == 162 &&
          QGPU_SK_UNIT(7) == 113 && QGPU_MAX_IMAGE_UNITS == 16 && QGPU_MAX_PROG == 256,
          "clés des unités d'image 130..161, QGPU_SK_COUNT %d", QGPU_SK_COUNT);
    CHECK(QGPU_GT_SLOTS(QGPU_GT_FLOAT_MAT4) == 4 && QGPU_GT_SLOTS(QGPU_GT_FLOAT_MAT3) == 3 &&
          QGPU_GT_SLOTS(QGPU_GT_FLOAT_VEC4) == 1 && QGPU_GT_IS_SAMPLER(QGPU_GT_SAMPLER_2D_RECT),
          "emplacements par type");

    st = v21_setup(c, shmem);
    CHECK(st == QGPU_ST_OK, "v21 : contexte (st %u)", st);
    e.base = shmem;

    if (!has) {
        e.off = e.start = CMD_OFF;
        prog_create(&e, 1, QGPU_PT_GLSL);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BACKEND, "sans capacité : PROG_CREATE GLSL = BACKEND (st %u)", st);
        e.off = e.start = CMD_OFF;
        glsl_link(&e, 1);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BACKEND, "sans capacité : GLSL_LINK = BACKEND (st %u)", st);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_BIND, 3);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK((c->caps & QGPU_CAP_ARB16)
              ? (st == QGPU_ST_OK && c->ctx[0].st.v[QGPU_SK_UNIT(9) + QGPU_SK_U_BIND] == 3)
              : (st == QGPU_ST_BACKEND && c->ctx[0].st.v[QGPU_SK_UNIT(9) + QGPU_SK_U_BIND] == 0),
              "sans GLSL : unité d'image 9 admise seulement avec ARB16 (st %u)", st);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_ENABLE, 0);
        state(&e, QGPU_SK_UNIT(15) + QGPU_SK_U_ENV_MODE, 0x2100);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK, "sans capacité : 0 et valeurs initiales acceptés (st %u)", st);
        return;
    }

    /* (0) référence : pipeline fixe, triangle blanc */
    v21_tri(shmem, 1, 1, 1);
    e.off = e.start = CMD_OFF;
    st = v21_draw(c, &e, VF_P2C, 0);
    memcpy(fixed_img, shmem + RB_OFF, sizeof(fixed_img));
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFFFFFF && px(shmem, 8, 30) == 0x0000FF,
          "(0) référence fixe : %06x %06x", px(shmem, 30, 8), px(shmem, 8, 30));

    /* (a) sommets + fragments, uniform vec4 */
    st = v21_prog(c, shmem, &arena, 1, vs_basic, fs_tint);
    CHECK(st == QGPU_ST_OK, "(a) programme lié (st %u pc %u)", st, c->status_pc);
    e.off = e.start = CMD_OFF;
    glsl_uniform(&e, shmem, &arena, 2, 0, QGPU_GT_FLOAT_VEC4, 1, "tint");  /* id 2 : absent */
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "GLSL_UNIFORM d'un programme inexistant = BAD_ARG (st %u)", st);
    /* une déclaration après la liaison : refusée (une définition commence par ses textes) */
    e.off = e.start = CMD_OFF;
    glsl_uniform(&e, shmem, &arena, 1, 0, QGPU_GT_FLOAT_VEC4, 1, "tint");
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "GLSL_UNIFORM après GLSL_LINK = BAD_ARG (st %u)", st);
    /* on redéfinit : textes, déclaration, liaison */
    e.off = e.start = CMD_OFF;
    glsl_vs(&e, shmem, &arena, 1, vs_basic);
    glsl_fs(&e, shmem, &arena, 1, fs_tint);
    glsl_uniform(&e, shmem, &arena, 1, 5, QGPU_GT_FLOAT_VEC4, 1, "tint");
    glsl_valf(&e, shmem, &arena, 1, 5, 1, 0, 1, 1);
    glsl_link(&e, 1);
    prog_bind(&e, QGPU_PT_GLSL, 1);
    v21_tri(shmem, 1, 1, 1);
    st = v21_draw(c, &e, VF_P2C, 0);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF00FF && px(shmem, 8, 30) == 0x0000FF,
          "(a) ftransform + gl_Color × tint magenta, retournement : %06x %06x (st %u pc %u)",
          px(shmem, 30, 8), px(shmem, 8, 30), st, c->status_pc);
    {
        int x, y, diff = 0;
        for (y = 0; y < (int)H; y++) {
            for (x = 0; x < (int)W; x++) {
                uint32_t a = qgpu_ld32((uint8_t *)fixed_img + (y * W + x) * 4) & 0xFFFFFF;
                uint32_t b = px(shmem, x, y);
                if ((a == 0x0000FF) != (b == 0x0000FF)) {
                    diff++;
                }
            }
        }
        CHECK(diff == 0, "(a) même couverture que le pipeline fixe : %d pixel(s) d'écart", diff);
    }
    /* la valeur change → suit */
    e.off = e.start = CMD_OFF;
    glsl_valf(&e, shmem, &arena, 1, 5, 0, 1, 0, 1);
    st = v21_draw(c, &e, VF_P2C, 0);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0x00FF00,
          "(a) uniform changé : vert %06x (st %u)", px(shmem, 30, 8), st);

    /* (b) état intégré : matrices séparées, gl_LightSource, gl_TextureMatrix[1] ×
       gl_MultiTexCoord1 d'une unité SANS texture (valeur courante) */
    {
        static const char vs[] =
            "void main()\n{\n"
            "    gl_Position = gl_ProjectionMatrix * (gl_ModelViewMatrix * gl_Vertex);\n"
            "    gl_FrontColor = gl_LightSource[0].diffuse;\n"
            "    gl_TexCoord[0] = gl_TextureMatrix[1] * gl_MultiTexCoord1;\n"
            "}\n";
        static const char fs[] =
            "void main()\n{\n    gl_FragColor = gl_Color + vec4(gl_TexCoord[0].x, 0.0, 0.0, 0.0);\n}\n";
        static const float zero[4] = { 0, 0, 0, 1 }, green[4] = { 0, 1, 0, 1 };
        static const float pos[4] = { 0, 0, 1, 0 }, sdir[3] = { 0, 0, -1 };
        float tm[16];
        st = v21_prog(c, shmem, &arena, 2, vs, fs);
        mat_identity(tm);
        tm[0] = 2.0f;
        e.off = e.start = CMD_OFF;
        set_light(&e, 0, 1, zero, green, zero, pos, sdir, 0, 180, 1, 0, 0);
        set_matrix(&e, QGPU_MTX_TEXTURE0 + 1, tm);
        set_current(&e, QGPU_CUR_TEXCOORD0 + 1, 0.5f, 0, 0, 1);
        prog_bind(&e, QGPU_PT_GLSL, 2);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFFFF00 && px(shmem, 8, 30) == 0x0000FF,
              "(b) gl_LightSource[0].diffuse + gl_TextureMatrix[1] × valeur courante : "
              "%06x %06x (st %u)", px(shmem, 30, 8), px(shmem, 8, 30), st);
        e.off = e.start = CMD_OFF;
        set_light(&e, 0, 0, zero, green, zero, pos, sdir, 0, 180, 1, 0, 0);
        mat_identity(tm);
        set_matrix(&e, QGPU_MTX_TEXTURE0 + 1, tm);
        set_current(&e, QGPU_CUR_TEXCOORD0 + 1, 0, 0, 0, 1);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    }

    /* (c) fragments seuls : le sommet reste au pipeline fixe (et retourné) */
    {
        static const char fs[] = "void main()\n{\n    gl_FragColor = vec4(0.0, 1.0, 1.0, 1.0);\n}\n";
        st = v21_prog(c, shmem, &arena, 3, NULL, fs);
        e.off = e.start = CMD_OFF;
        prog_bind(&e, QGPU_PT_GLSL, 3);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0x00FFFF && px(shmem, 8, 30) == 0x0000FF,
              "(c) fragments seuls : cyan, bien placé : %06x %06x (st %u)",
              px(shmem, 30, 8), px(shmem, 8, 30), st);
    }

    /* (d) sommets seuls : le fragment reste au pipeline fixe */
    {
        static const char vs[] =
            "uniform vec4 col;\nvoid main()\n{\n    gl_FrontColor = col;\n"
            "    gl_Position = ftransform();\n}\n";
        e.off = e.start = CMD_OFF;
        prog_create(&e, 4, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 4, vs);
        glsl_uniform(&e, shmem, &arena, 4, 0, QGPU_GT_FLOAT_VEC4, 1, "col");
        glsl_valf(&e, shmem, &arena, 4, 0, 1, 1, 0, 1);
        glsl_link(&e, 4);
        prog_bind(&e, QGPU_PT_GLSL, 4);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFFFF00 && px(shmem, 8, 30) == 0x0000FF,
              "(d) sommets seuls, uniform avant la liaison : jaune %06x %06x (st %u pc %u)",
              px(shmem, 30, 8), px(shmem, 8, 30), st, c->status_pc);
    }

    /* (e) types d'uniforms : float, vec2, vec3 ; int, bool, ivec2 ; mat2, mat3,
       mat4 (colonnes) ; tableaux vec4[3] et float[2] */
    {
        static const char fs1[] =
            "uniform float f;\nuniform vec2 v2;\nuniform vec3 v3;\n"
            "void main()\n{\n    gl_FragColor = vec4(f, v2.y, v3.z, 1.0);\n}\n";
        static const char fs2[] =
            "uniform int i;\nuniform bool b;\nuniform ivec2 iv;\n"
            "void main()\n{\n"
            "    gl_FragColor = vec4(i == 3 ? 1.0 : 0.0, b ? 1.0 : 0.0, iv.y == -2 ? 1.0 : 0.0, 1.0);\n"
            "}\n";
        static const char fs3[] =
            "uniform mat2 m2;\nuniform mat3 m3;\nuniform mat4 m4;\n"
            "void main()\n{\n    gl_FragColor = vec4(m2[1][0], m3[2][1], m4[3][2], 1.0);\n}\n";
        static const char fs4[] =
            "uniform vec4 arr[3];\nuniform float fa[2];\n"
            "void main()\n{\n    gl_FragColor = vec4(arr[2].x, arr[1].y, fa[1], 1.0);\n}\n";
        uint32_t m[9 * 4];
        memset(m, 0, sizeof(m));

        e.off = e.start = CMD_OFF;
        prog_create(&e, 5, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 5, vs_basic);
        glsl_fs(&e, shmem, &arena, 5, fs1);
        glsl_uniform(&e, shmem, &arena, 5, 0, QGPU_GT_FLOAT, 1, "f");
        glsl_uniform(&e, shmem, &arena, 5, 1, QGPU_GT_FLOAT_VEC2, 1, "v2");
        glsl_uniform(&e, shmem, &arena, 5, 2, QGPU_GT_FLOAT_VEC3, 1, "v3");
        glsl_link(&e, 5);
        glsl_valf(&e, shmem, &arena, 5, 0, 1, 7, 7, 7);
        glsl_valf(&e, shmem, &arena, 5, 1, 7, 0.5f, 7, 7);
        glsl_valf(&e, shmem, &arena, 5, 2, 7, 7, 0.25f, 7);
        prog_bind(&e, QGPU_PT_GLSL, 5);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && near_px(px(shmem, 30, 8), 0xFF8040, 1),
              "(e) float, vec2, vec3 : %06x (st %u)", px(shmem, 30, 8), st);

        e.off = e.start = CMD_OFF;
        prog_create(&e, 6, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 6, vs_basic);
        glsl_fs(&e, shmem, &arena, 6, fs2);
        glsl_uniform(&e, shmem, &arena, 6, 0, QGPU_GT_INT, 1, "i");
        glsl_uniform(&e, shmem, &arena, 6, 1, QGPU_GT_BOOL, 1, "b");
        glsl_uniform(&e, shmem, &arena, 6, 2, QGPU_GT_INT_VEC2, 1, "iv");
        glsl_vali(&e, shmem, &arena, 6, 0, 3, 0, 0, 0);
        glsl_vali(&e, shmem, &arena, 6, 1, 1, 0, 0, 0);
        glsl_vali(&e, shmem, &arena, 6, 2, 5, -2, 0, 0);
        glsl_link(&e, 6);
        prog_bind(&e, QGPU_PT_GLSL, 6);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFFFFFF,
              "(e) int, bool, ivec2 : %06x (st %u)", px(shmem, 30, 8), st);

        e.off = e.start = CMD_OFF;
        prog_create(&e, 7, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 7, vs_basic);
        glsl_fs(&e, shmem, &arena, 7, fs3);
        glsl_uniform(&e, shmem, &arena, 7, 10, QGPU_GT_FLOAT_MAT2, 1, "m2");     /* 10, 11 */
        glsl_uniform(&e, shmem, &arena, 7, 12, QGPU_GT_FLOAT_MAT3, 1, "m3");     /* 12..14 */
        glsl_uniform(&e, shmem, &arena, 7, 15, QGPU_GT_FLOAT_MAT4, 1, "m4");     /* 15..18 */
        glsl_link(&e, 7);
        /* m2[1] = colonne 1 = emplacement 11 : x = 1 */
        m[1 * 4 + 0] = qgpu_f2u(1.0f);
        /* m3[2] = emplacement 12 + 2 = 14 → m[4 * 4 + 1] */
        m[4 * 4 + 1] = qgpu_f2u(0.5f);
        /* m4[3] = emplacement 15 + 3 = 18 → m[8 * 4 + 2] */
        m[8 * 4 + 2] = qgpu_f2u(0.25f);
        glsl_values(&e, shmem, &arena, 7, 10, 9, m);
        prog_bind(&e, QGPU_PT_GLSL, 7);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && near_px(px(shmem, 30, 8), 0xFF8040, 1),
              "(e) mat2, mat3, mat4 par colonnes : %06x (st %u)", px(shmem, 30, 8), st);

        e.off = e.start = CMD_OFF;
        prog_create(&e, 8, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 8, vs_basic);
        glsl_fs(&e, shmem, &arena, 8, fs4);
        glsl_uniform(&e, shmem, &arena, 8, 0, QGPU_GT_FLOAT_VEC4, 3, "arr");     /* 0..2 */
        glsl_uniform(&e, shmem, &arena, 8, 3, QGPU_GT_FLOAT, 2, "fa");           /* 3, 4 */
        glsl_link(&e, 8);
        glsl_valf(&e, shmem, &arena, 8, 2, 1, 0, 0, 0);
        glsl_valf(&e, shmem, &arena, 8, 1, 0, 0.5f, 0, 0);
        glsl_valf(&e, shmem, &arena, 8, 4, 0.25f, 0, 0, 0);
        prog_bind(&e, QGPU_PT_GLSL, 8);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && near_px(px(shmem, 30, 8), 0xFF8040, 1),
              "(e) tableaux vec4[3], float[2] : %06x (st %u)", px(shmem, 30, 8), st);
    }

    /* (f) échantillonneurs : unité 0 (rouge) + unité d'image 9 (vert) ; puis
       l'unité 10, échantillonnée SANS texture, rend du noir */
    {
        static const char fs[] =
            "uniform sampler2D a;\nuniform sampler2D b;\n"
            "void main()\n{\n    gl_FragColor = texture2D(a, vec2(0.5)) + texture2D(b, vec2(0.5));\n}\n";
        static const uint32_t red[4] = { 0xFFFF0000, 0xFFFF0000, 0xFFFF0000, 0xFFFF0000 };
        static const uint32_t grn[4] = { 0xFF00FF00, 0xFF00FF00, 0xFF00FF00, 0xFF00FF00 };
        e.off = e.start = CMD_OFF;
        tcreate3(&e, 5, QGPU_TT_2D);
        timage_argb(&e, shmem, 5, QGPU_TT_2D, 0, 2, 2, 1, red, 0x80000);
        tparam(&e, 5, QGPU_TP_MIN_FILTER, 0x2600);
        tcreate3(&e, 6, QGPU_TT_2D);
        timage_argb(&e, shmem, 6, QGPU_TT_2D, 0, 2, 2, 1, grn, 0x80100);
        tparam(&e, 6, QGPU_TP_MIN_FILTER, 0x2600);
        state(&e, QGPU_SK_UNIT(0) + QGPU_SK_U_ENABLE, 1);
        state(&e, QGPU_SK_UNIT(0) + QGPU_SK_U_BIND, 5);
        state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_ENABLE, 1);
        state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_BIND, 6);
        prog_create(&e, 9, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 9, vs_basic);
        glsl_fs(&e, shmem, &arena, 9, fs);
        glsl_uniform(&e, shmem, &arena, 9, 0, QGPU_GT_SAMPLER_2D, 1, "a");
        glsl_uniform(&e, shmem, &arena, 9, 1, QGPU_GT_SAMPLER_2D, 1, "b");
        glsl_vali(&e, shmem, &arena, 9, 0, 0, 0, 0, 0);
        glsl_vali(&e, shmem, &arena, 9, 1, 9, 0, 0, 0);
        glsl_link(&e, 9);
        prog_bind(&e, QGPU_PT_GLSL, 9);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFFFF00,
              "(f) unité 0 + unité d'image 9 : jaune %06x (st %u pc %u)",
              px(shmem, 30, 8), st, c->status_pc);
        e.off = e.start = CMD_OFF;
        glsl_vali(&e, shmem, &arena, 9, 1, 10, 0, 0, 0);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000,
              "(f) unité 10 sans texture : noir, reste le rouge %06x (st %u)",
              px(shmem, 30, 8), st);
        e.off = e.start = CMD_OFF;
        glsl_vali(&e, shmem, &arena, 9, 1, 16, 0, 0, 0);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG && c->ctx[0].prg.prog[9].glsl->val[1][0] == 10,
              "(f) sampler = 16 : BAD_ARG, rien d'écrit (st %u, %u)", st,
              c->ctx[0].prg.prog[9].glsl->val[1][0]);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_UNIT(0) + QGPU_SK_U_ENABLE, 0);
        state(&e, QGPU_SK_UNIT(9) + QGPU_SK_U_ENABLE, 0);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    }

    /* (g) attribut nommé à l'emplacement 3 (QGPU_VF_GEN(3)) */
    {
        static const char vs[] =
            "attribute vec4 teinte;\nvoid main()\n{\n    gl_FrontColor = teinte;\n"
            "    gl_Position = ftransform();\n}\n";
        static const char fs[] = "void main()\n{\n    gl_FragColor = gl_Color;\n}\n";
        Emit v;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 10, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 10, vs);
        glsl_fs(&e, shmem, &arena, 10, fs);
        glsl_attrib(&e, shmem, &arena, 10, 3, "teinte");
        glsl_link(&e, 10);
        prog_bind(&e, QGPU_PT_GLSL, 10);
        v.base = shmem;
        v.off = v.start = VTX_OFF;
        rv2c(&v, 4, 4, 1, 1, 1, 1);  emitf(&v, 1); emitf(&v, 0); emitf(&v, 1); emitf(&v, 1);
        rv2c(&v, 60, 4, 1, 1, 1, 1); emitf(&v, 1); emitf(&v, 0); emitf(&v, 1); emitf(&v, 1);
        rv2c(&v, 4, 20, 1, 1, 1, 1); emitf(&v, 1); emitf(&v, 0); emitf(&v, 1); emitf(&v, 1);
        st = v21_draw(c, &e, VF_P2C | (uint32_t)QGPU_VF_GEN(3), 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF00FF,
              "(g) attribut « teinte » à l'emplacement 3 : magenta %06x (st %u pc %u)",
              px(shmem, 30, 8), st, c->status_pc);
    }

    /* (h) gl_FragCoord : y compté depuis le BAS de la surface, comme dans
       l'invité (ligne 0 de la surface = y de fenêtre le plus grand) */
    {
        static const char fs[] =
            "void main()\n{\n"
            "    gl_FragColor = gl_FragCoord.y > 32.0 ? vec4(1.0, 0.0, 0.0, 1.0)\n"
            "                                        : vec4(0.0, 1.0, 0.0, 1.0);\n"
            "    if (gl_FragCoord.y < 1.0 && gl_FragCoord.x < 1.0)\n"
            "        gl_FragColor = vec4(1.0);\n"
            "}\n";
        st = v21_prog(c, shmem, &arena, 11, vs_basic, fs);
        e.off = e.start = CMD_OFF;
        prog_bind(&e, QGPU_PT_GLSL, 11);
        v21_full(shmem);
        st = v21_draw(c, &e, VF_P2C, 1);
        CHECK(st == QGPU_ST_OK && px(shmem, 10, 2) == 0xFF0000 && px(shmem, 10, 60) == 0x00FF00 &&
              px(shmem, 0, 63) == 0xFFFFFF && px(shmem, 0, 0) == 0xFF0000,
              "(h) gl_FragCoord : haut rouge %06x, bas vert %06x, (0, 0) GL = coin bas "
              "gauche %06x (st %u)", px(shmem, 10, 2), px(shmem, 10, 60), px(shmem, 0, 63), st);
    }

    /* (i) refus de l'hôte : BAD_ARG non fatal, journal, dessin jeté */
    {
        static const char bad[] = "void main()\n{\n    gl_FragColor = frob(1.0);\n}\n";
        uint32_t pc_link;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 12, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 12, vs_basic);
        glsl_fs(&e, shmem, &arena, 12, bad);
        pc_link = (e.off - e.start) / 4;
        glsl_link(&e, 12);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
        memset(shmem + 0x90000, 0xAA, 256);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_GLSL_INFO_LOG, QGPU_LEN_GLSL_INFO_LOG));
        emit(&e, 12); emit(&e, 256); emit(&e, 0x90000);
        readback_cmd(&e, 1);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG && c->status_pc == pc_link && px(shmem, 30, 30) == 0x00FF00 &&
              c->ctx[0].prg.prog[12].broken && shmem[0x90000] != 0 &&
              memchr(shmem + 0x90000, 0, 256) != NULL,
              "(i) texte refusé : BAD_ARG non fatal au GLSL_LINK (pc %u/%u), la suite "
              "s'exécute, journal « %.40s » (st %u)", c->status_pc, pc_link,
              (const char *)shmem + 0x90000, st);
        e.off = e.start = CMD_OFF;
        prog_bind(&e, QGPU_PT_GLSL, 12);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF000000, 1.0f);
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFFFFFFFF, 1.0f);
        readback_cmd(&e, 1);
        v21_tri(shmem, 1, 0, 0);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG && px(shmem, 30, 30) == 0xFFFFFF,
              "(i) dessin sous programme cassé : jeté (BAD_ARG non fatal), suite exécutée "
              "(st %u %06x)", st, px(shmem, 30, 30));
        /* redéfinition : le même identifiant repart */
        e.off = e.start = CMD_OFF;
        glsl_vs(&e, shmem, &arena, 12, vs_basic);
        glsl_fs(&e, shmem, &arena, 12, fs_tint);
        glsl_uniform(&e, shmem, &arena, 12, 0, QGPU_GT_FLOAT_VEC4, 1, "tint");
        glsl_valf(&e, shmem, &arena, 12, 0, 0, 0, 1, 1);
        glsl_link(&e, 12);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0x0000FF && px(shmem, 8, 30) == 0x0000FF &&
              !c->ctx[0].prg.prog[12].broken,
              "(i) redéfini après refus : bleu %06x (st %u)", px(shmem, 30, 8), st);
    }

    /* (j) GLSL prime sur ARB ; PROG_BIND NONE rend la main à ARB ; détruire
       délie */
    {
        static const char fp_env[] = "!!ARBfp1.0\nMOV result.color, program.env[0];\nEND\n";
        float yellow[4] = { 1, 1, 0, 1 };
        e.off = e.start = CMD_OFF;
        prog_create(&e, 13, QGPU_PT_FRAGMENT);
        prog_string(&e, shmem, &arena, 13, fp_env);
        prog_params(&e, shmem, &arena, QGPU_OP_PROG_ENV, QGPU_PT_FRAGMENT, 0, 1, yellow);
        prog_bind(&e, QGPU_PT_FRAGMENT, 13);
        state(&e, QGPU_SK_FRAGMENT_PROGRAM, 1);
        prog_bind(&e, QGPU_PT_GLSL, 3);                /* cyan (c) */
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0x00FFFF,
              "(j) GLSL lié + programme ARB actif : GLSL (cyan) %06x (st %u)", px(shmem, 30, 8), st);
        e.off = e.start = CMD_OFF;
        prog_bind(&e, QGPU_PT_GLSL, QGPU_PROG_NONE);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFFFF00,
              "(j) GLSL délié : ARB (jaune) %06x (st %u)", px(shmem, 30, 8), st);
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_FRAGMENT_PROGRAM, 0);
        prog_bind(&e, QGPU_PT_GLSL, 3);
        emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_DESTROY, QGPU_LEN_PROG)); emit(&e, 3);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFFFFFF &&
              c->ctx[0].prg.bound[QGPU_PROG_GLSL] == -1,
              "(j) PROG_DESTROY du programme lié : délié, pipeline fixe %06x (st %u)",
              px(shmem, 30, 8), st);
    }

    /* (k) validation */
    {
        uint32_t nanv[4] = { 0x7FC00000, 0, 0, 0 };
        e.off = e.start = CMD_OFF;
        glsl_values(&e, shmem, &arena, 1, 5, 1, nanv);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG && c->ctx[0].prg.prog[1].glsl->val[5][0] == 0,
              "(k) NaN dans un vec4 : BAD_ARG, rien d'écrit (st %u)", st);
        e.off = e.start = CMD_OFF;
        prog_create(&e, 14, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 14, vs_basic);
        glsl_uniform(&e, shmem, &arena, 14, 0, QGPU_GT_FLOAT_VEC4, 1, "gl_Color");
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG, "(k) nom « gl_… » : BAD_ARG (st %u)", st);
        e.off = e.start = CMD_OFF;
        glsl_uniform(&e, shmem, &arena, 14, 0, QGPU_GT_FLOAT_MAT4, 2, "m");
        glsl_uniform(&e, shmem, &arena, 14, 7, QGPU_GT_FLOAT, 1, "x");
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG && c->status_pc == QGPU_LEN_GLSL_UNIFORM,
              "(k) déclarations qui se recouvrent : BAD_ARG à la 2e (st %u pc %u)",
              st, c->status_pc);
        e.off = e.start = CMD_OFF;
        glsl_uniform(&e, shmem, &arena, 14, QGPU_MAX_GLSL_SLOTS - 3, QGPU_GT_FLOAT_MAT4, 1, "big");
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG, "(k) déclaration hors table : BAD_ARG (st %u)", st);
        e.off = e.start = CMD_OFF;
        glsl_attrib(&e, shmem, &arena, 14, 16, "a");
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG, "(k) attribut à l'emplacement 16 : BAD_ARG (st %u)", st);
        e.off = e.start = CMD_OFF;
        prog_string(&e, shmem, &arena, 14, "!!ARBfp1.0\nEND\n");
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG, "(k) PROG_STRING d'un programme GLSL : BAD_ARG (st %u)", st);
        e.off = e.start = CMD_OFF;
        prog_bind(&e, QGPU_PT_GLSL, 13);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG, "(k) PROG_BIND GLSL d'un programme ARB : BAD_ARG (st %u)", st);
        e.off = e.start = CMD_OFF;
        prog_bind(&e, QGPU_PT_GLSL, 14);            /* jamais lié */
        draw_raw(&e, QGPU_PRIM_MODE_TRIANGLES, 3, VF_P2C, 3, QGPU_IDX_NONE, 0);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG, "(k) dessin sous programme jamais lié : BAD_ARG (st %u)", st);
        e.off = e.start = CMD_OFF;
        prog_bind(&e, QGPU_PT_GLSL, QGPU_PROG_NONE);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    }
    run_v21_dp(c, shmem);
}

/* ── 29/09 : correctifs du bug hunt du cœur ──────────────────────────────────
 *
 * (a) comptabilité mémoire : après TOUTE la suite, détruire les quatre
 *     tranches doit ramener le compte à zéro exactement (chaque prise a sa
 *     reprise) ; puis les plafonds refusent, par tranche et en tout ;
 * (b) requêtes d'occlusion par contexte : le GL de l'hôte comptait les
 *     dessins de TOUS les contextes dans la requête ouverte, et un second
 *     BEGIN (autre contexte) échouait en BACKEND ;
 * (c) client_reset délie la requête qu'un contexte d'une autre tranche avait
 *     ouverte sur un identifiant de la tranche détruite ;
 * (d) program.env d'un contexte recréé au même identifiant : 0, pas les
 *     valeurs de l'ancien (GL : un seul jeu d'env sur l'hôte). */
static void fx_tri_rect(Emit *v, float x0, float y0, float x1, float y1)
{
    vertex(v, x0, y0, 1, 1, 1); vertex(v, x1, y0, 1, 1, 1); vertex(v, x1, y1, 1, 1, 1);
    vertex(v, x0, y0, 1, 1, 1); vertex(v, x1, y1, 1, 1, 1); vertex(v, x0, y1, 1, 1, 1);
}

static void fx_bind(Emit *e, uint32_t ctx)
{
    emit(e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(e, ctx);
}

/* Reste du 29/09 : QGPU_ST_NO_MEM non fatal, niveaux et tampons refusés
   tolérés par leurs mises à jour, règle de compte rendu, et noms d'uniforms
   GLSL composés (QGPU_CAP_GLSL_PATHS). */
static void run_reste0929(QgpuCore *c, uint8_t *shmem)
{
    static const char vs_basic[] =
        "void main()\n{\n    gl_FrontColor = gl_Color;\n    gl_Position = ftransform();\n}\n";
    static const char fs_struct[] =
        "struct L { vec4 c; float k; };\nuniform L l[2];\n"
        "void main()\n{\n    gl_FragColor = l[1].c * l[0].k;\n}\n";
    static const char *const bad[] = {
        "l.gl_x", "l[01].c", "a..b", "a[]", "1a", "a.", "a[1", "a[123456]", "a b", "gl_x.y"
    };
    Emit e;
    uint32_t st, n0, k, arena = ARENA_OFF;
    const uint64_t MiB = 1u << 20;
    uint64_t cap_t = c->mem_cap_total, cap_s = c->mem_cap_slot, m0;

    printf("-- 29/09 (reste) : NO_MEM non fatal, noms GLSL composés\n");
    CHECK(QGPU_ST_NO_MEM == 11 && QGPU_REG_NOMEM == 0x4C && QGPU_CAP_GLSL_PATHS == 0x4000,
          "contrat : NO_MEM 11, registre 0x4C, capacité 0x4000");
    st = v21_setup(c, shmem);
    CHECK(st == QGPU_ST_OK, "(n) contexte et surface (st %u)", st);
    e.base = shmem;

    /* (n1) tout refus du plafond est NON fatal : le lot va au bout */
    c->mem_cap_total = 8 * MiB;
    c->mem_cap_slot = 8 * MiB;
    n0 = c->nomem_cmds;
    m0 = c->mem_total;                  /* la surface de v21_setup */
    e.off = e.start = CMD_OFF;
    tcreate3(&e, 0, QGPU_TT_2D);
    timage3(&e, 0, QGPU_TT_2D, 0, 2048, 2048, 1, 0x1908, 0x80E1, 0x8367, QGPU_TEX_NO_DATA, 0, 0);
    tsub(&e, 0, QGPU_TT_2D, 0, 0, 0, 0, 1, 1, 1, 0x80E1, 0x8367, ARENA_OFF);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, 0);
    emit(&e, QGPU_MAX_BUF_SIZE);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA)); emit(&e, 0);
    emit(&e, 0); emit(&e, ARENA_OFF); emit(&e, 4);
    clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
    readback_cmd(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_NO_MEM && c->status_pc == QGPU_LEN_TEX_CREATE3 &&
          c->nomem_cmds - n0 == 4 && px(shmem, 5, 5) == 0x00FF00,
          "(n1) image, sous-image, tampon, sous-données refusés ; CLEAR et relecture "
          "exécutés : st %u pc %u, %u refus, pixel %06x", st, c->status_pc,
          c->nomem_cmds - n0, px(shmem, 5, 5));
    CHECK(!c->buf[0].used && c->buf[0].nomem && (c->tex[0].nomem[0] & 1) &&
          !c->tex[0].level[0][0].px && c->mem_total == m0,
          "(n1) rien d'alloué, refus notés (tampon %d, niveau %u), %llu octets comptés (%llu)",
          c->buf[0].nomem, c->tex[0].nomem[0], (unsigned long long)c->mem_total,
          (unsigned long long)m0);

    /* (n2) un ARRÊT après un NO_MEM se dit lui-même : NO_MEM rendu = lot entier */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, 1);
    emit(&e, QGPU_MAX_BUF_SIZE);
    emit(&e, QGPU_CMD_HDR(0x7FF0, 1));
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_OPCODE && c->status_pc == QGPU_LEN_BUF_CREATE,
          "(n2) NO_MEM puis opcode inconnu : l'arrêt est rendu (st %u pc %u)", st, c->status_pc);

    /* (n3) un tampon refusé se détruit sans faute, son identifiant resert */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_DESTROY, QGPU_LEN_BUF)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, 1); emit(&e, 64);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_SUBDATA, QGPU_LEN_BUF_SUBDATA)); emit(&e, 1);
    emit(&e, 0); emit(&e, ARENA_OFF); emit(&e, 4);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && !c->buf[0].nomem && c->buf[1].used && !c->buf[1].nomem,
          "(n3) BUF_DESTROY d'un refusé = OK, BUF_CREATE neuf sur un refusé = OK (st %u pc %u)",
          st, c->status_pc);

    /* (n4) le niveau redéfini sous le plafond redevient une cible normale */
    e.off = e.start = CMD_OFF;
    timage3(&e, 0, QGPU_TT_2D, 0, 4, 4, 1, 0x1908, 0x80E1, 0x8367, QGPU_TEX_NO_DATA, 0, 0);
    tsub(&e, 0, QGPU_TT_2D, 0, 0, 0, 0, 1, 1, 1, 0x80E1, 0x8367, ARENA_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && c->tex[0].nomem[0] == 0 && c->tex[0].level[0][0].px,
          "(n4) niveau 4×4 accepté, sous-image OK, refus effacé (st %u pc %u)",
          st, c->status_pc);
    e.off = e.start = CMD_OFF;
    tsub(&e, 0, QGPU_TT_2D, 1, 0, 0, 0, 1, 1, 1, 0x80E1, 0x8367, ARENA_OFF);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(n4) sous-image d'un niveau jamais défini : BAD_ARG, "
          "comme avant (st %u)", st);
    c->mem_cap_total = cap_t;
    c->mem_cap_slot = cap_s;
    for (k = 0; k < QGPU_MAX_CLIENTS; k++) {
        qgpu_core_client_reset(c, k);
    }
    CHECK(c->mem_total == 0 && !c->buf[0].nomem, "(n) tout rendu (%llu octets)",
          (unsigned long long)c->mem_total);

    /* (g) noms d'uniforms composés */
    if (!(c->caps & QGPU_CAP_GLSL)) {
        CHECK(!(c->caps & QGPU_CAP_GLSL_PATHS), "(g) sans GLSL, pas de QGPU_CAP_GLSL_PATHS");
        return;
    }
    CHECK(c->caps & QGPU_CAP_GLSL_PATHS, "(g) QGPU_CAP_GLSL_PATHS annoncé avec GLSL");
    st = v21_setup(c, shmem);
    e.off = e.start = CMD_OFF;
    prog_create(&e, 1, QGPU_PT_GLSL);
    glsl_vs(&e, shmem, &arena, 1, vs_basic);
    glsl_fs(&e, shmem, &arena, 1, fs_struct);
    glsl_uniform(&e, shmem, &arena, 1, 0, QGPU_GT_FLOAT, 1, "l[0].k");
    glsl_uniform(&e, shmem, &arena, 1, 1, QGPU_GT_FLOAT_VEC4, 1, "l[1].c");
    glsl_valf(&e, shmem, &arena, 1, 0, 1, 0, 0, 0);
    glsl_valf(&e, shmem, &arena, 1, 1, 1, 0, 1, 1);
    glsl_link(&e, 1);
    prog_bind(&e, QGPU_PT_GLSL, 1);
    v21_tri(shmem, 1, 1, 1);
    st = v21_draw(c, &e, VF_P2C, 0);
    CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF00FF,
          "(g) uniform L l[2] : l[1].c × l[0].k = magenta (%06x, st %u pc %u)",
          px(shmem, 30, 8), st, c->status_pc);
    e.off = e.start = CMD_OFF;
    prog_create(&e, 2, QGPU_PT_GLSL);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        e.off = e.start = CMD_OFF;
        glsl_uniform(&e, shmem, &arena, 2, k, QGPU_GT_FLOAT, 1, bad[k]);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_BAD_ARG, "(g) nom « %s » refusé (st %u)", bad[k], st);
    }
    e.off = e.start = CMD_OFF;
    glsl_attrib(&e, shmem, &arena, 2, 1, "s.m");
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "(g) GLSL_ATTRIB reste limité aux identifiants (st %u)", st);
}

/* Bug hunt 3 : NO_MEM sur les PROGRAMMES — le correctif « non fatal » ne les
   couvrait pas (repros de scratchpad/bh3-nomem/poc.c). Un PROG_CREATE refusé
   faisait tomber les commandes suivantes du lot en BAD_ARG fatal ; un texte
   refusé laissait l'ancien agir, ou le LINK réussir avec un étage manquant.
   Et le format d'une base redéfinie avant un refus de mipmaps. */
static void run_bh3(QgpuCore *c, uint8_t *shmem)
{
    static const char fp_red[] = "!!ARBfp1.0\nMOV result.color, {1,0,0,1};\nEND\n";
    static const char fp_green[] = "!!ARBfp1.0\nMOV result.color, {0,1,0,1};\nEND\n";
    static const char vs[] =
        "void main()\n{\n    gl_FrontColor = vec4(0.0,1.0,0.0,1.0);\n"
        "    gl_Position = ftransform();\n}\n";
    static const char fs[] = "void main()\n{\n    gl_FragColor = vec4(1.0,0.0,0.0,1.0);\n}\n";
    Emit e;
    uint32_t st, arena = ARENA_OFF, k;
    uint64_t cap_t = c->mem_cap_total, cap_s = c->mem_cap_slot;

    printf("-- bug hunt 3 : NO_MEM sur les programmes, format sous refus de mipmaps\n");
    e.base = shmem;
    if (c->caps & QGPU_CAP_PROGRAMS) {
        /* (p1) PROG_CREATE refusé : STRING/BIND/LOCAL rendent NO_MEM, le lot
           va au bout ; lié et actif, le programme refusé jette le dessin */
        st = v21_setup(c, shmem);
        c->mem_cap_total = c->mem_cap_slot = c->mem_total;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 1, QGPU_PT_FRAGMENT);
        prog_string(&e, shmem, &arena, 1, fp_red);
        prog_bind(&e, QGPU_PT_FRAGMENT, 1);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
        readback_cmd(&e, 1);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_NO_MEM && px(shmem, 5, 5) == 0x00FF00,
              "(p1) PROG_CREATE refusé puis STRING + BIND : non fatal, CLEAR exécuté "
              "(st %u pc %u, pixel %06x)", st, c->status_pc, px(shmem, 5, 5));
        c->mem_cap_total = cap_t;
        c->mem_cap_slot = cap_s;
        e.off = e.start = CMD_OFF;
        state(&e, QGPU_SK_FRAGMENT_PROGRAM, 1);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(px(shmem, 30, 8) == 0x0000FF && (st == QGPU_ST_BAD_ARG || st == QGPU_ST_OK),
              "(p1) dessin sous le programme refusé : jeté, non fatal (pixel %06x, st %u)",
              px(shmem, 30, 8), st);
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_DESTROY, QGPU_LEN_PROG)); emit(&e, 1);
        prog_create(&e, 1, QGPU_PT_FRAGMENT);
        prog_string(&e, shmem, &arena, 1, fp_red);
        prog_bind(&e, QGPU_PT_FRAGMENT, 1);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000,
              "(p1) DESTROY du refusé puis CREATE sous le plafond : rouge (st %u, %06x)",
              st, px(shmem, 30, 8));

        /* (p2) PROG_STRING de redéfinition refusé : l'ANCIEN texte n'agit plus */
        c->mem_cap_total = c->mem_cap_slot = c->mem_total + 10;
        e.off = e.start = CMD_OFF;
        prog_string(&e, shmem, &arena, 1, fp_green);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_NO_MEM && px(shmem, 30, 8) == 0x0000FF &&
              c->ctx[0].prg.prog[1].broken,
              "(p2) texte vert refusé : programme cassé, dessin jeté, pas l'ancien rouge "
              "(st %u, pixel %06x)", st, px(shmem, 30, 8));
        c->mem_cap_total = cap_t;
        c->mem_cap_slot = cap_s;
    }
    if (c->caps & QGPU_CAP_GLSL) {
        /* (p3) GLSL : source de fragments refusée — le LINK ne lie PAS le seul
           étage de sommets (vert = FS manquant rendu par le pipeline fixe) */
        st = v21_setup(c, shmem);
        arena = ARENA_OFF;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 1, QGPU_PT_GLSL);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        c->mem_cap_total = c->mem_cap_slot = c->mem_total + sizeof(vs) - 1;
        e.off = e.start = CMD_OFF;
        glsl_vs(&e, shmem, &arena, 1, vs);
        glsl_fs(&e, shmem, &arena, 1, fs);
        glsl_link(&e, 1);
        prog_bind(&e, QGPU_PT_GLSL, 1);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_NO_MEM && px(shmem, 30, 8) == 0x0000FF &&
              c->ctx[0].prg.prog[1].broken,
              "(p3) FS refusé : LINK refusé, programme cassé, dessin jeté (st %u, %06x)",
              st, px(shmem, 30, 8));
        c->mem_cap_total = cap_t;
        c->mem_cap_slot = cap_s;
        e.off = e.start = CMD_OFF;
        glsl_vs(&e, shmem, &arena, 1, vs);
        glsl_fs(&e, shmem, &arena, 1, fs);
        glsl_link(&e, 1);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFF0000,
              "(p3) redéfinition sous le plafond : rouge (st %u, %06x)", st, px(shmem, 30, 8));

        /* (p4) PROG_CREATE GLSL refusé : GLSL_SOURCE rend NO_MEM, le lot suit */
        st = v21_setup(c, shmem);
        arena = ARENA_OFF;
        c->mem_cap_total = c->mem_cap_slot = c->mem_total;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 1, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 1, vs);
        glsl_link(&e, 1);
        clear_cmd(&e, QGPU_CLEAR_COLOR, 0xFF00FF00, 1.0f);
        readback_cmd(&e, 1);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_NO_MEM && px(shmem, 5, 5) == 0x00FF00,
              "(p4) PROG_CREATE GLSL refusé puis SOURCE + LINK : non fatal (st %u pc %u, %06x)",
              st, c->status_pc, px(shmem, 5, 5));
        c->mem_cap_total = cap_t;
        c->mem_cap_slot = cap_s;
    }

    /* (m) base redéfinie en profondeur, mipmaps auto refusées : le format de
       la texture est celui de la NOUVELLE base */
    st = v21_setup(c, shmem);
    e.off = e.start = CMD_OFF;
    tcreate3(&e, 0, QGPU_TT_2D);
    tparam(&e, 0, QGPU_TP_GENERATE_MIPMAP, 1);
    timage3(&e, 0, QGPU_TT_2D, 0, 4, 4, 1, 0x1908, 0x80E1, 0x8367, QGPU_TEX_NO_DATA, 0, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    c->mem_cap_total = c->mem_cap_slot = c->mem_total + 256 * 256 * 4 + 1000;
    e.off = e.start = CMD_OFF;
    timage3(&e, 0, QGPU_TT_2D, 0, 256, 256, 1, 0x1902, 0x1902, 0x1406, QGPU_TEX_NO_DATA, 0, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_NO_MEM && c->tex[0].base_format == 0x1902 &&
          qgpu_texture_is_depth(&c->tex[0]),
          "(m) base en profondeur, mipmaps refusées : format 0x%x (0x1902), st %u",
          c->tex[0].base_format, st);
    c->mem_cap_total = cap_t;
    c->mem_cap_slot = cap_s;
    for (k = 0; k < QGPU_MAX_CLIENTS; k++) {
        qgpu_core_client_reset(c, k);
    }
    CHECK(c->mem_total == 0, "(bh3) tout rendu (%llu octets)", (unsigned long long)c->mem_total);
}

/* Bug hunt 4 : les deux trous du correctif C6 (passe 3), et un décompte
   mémoire contrôlé EXACTEMENT avant/après (mem_give s'arrête à 0 : une
   sur-restitution passerait sous un simple « tout rendu à 0 »). */
static void run_bh4(QgpuCore *c, uint8_t *shmem)
{
    static const char vsu[] =
        "uniform vec4 col;\nvoid main()\n{\n    gl_FrontColor = col;\n"
        "    gl_Position = ftransform();\n}\n";
    static const char fs2[] = "void main()\n{\n    gl_FragColor = gl_Color;\n}\n";
    static const char vs[] =
        "void main()\n{\n    gl_FrontColor = vec4(0.0,1.0,0.0,1.0);\n"
        "    gl_Position = ftransform();\n}\n";
    static const char fp_red[] = "!!ARBfp1.0\nMOV result.color, {1,0,0,1};\nEND\n";
    Emit e;
    uint32_t st, arena, k;
    uint64_t cap_t = c->mem_cap_total, cap_s = c->mem_cap_slot, m0, sum;

    printf("-- bug hunt 4 : GLSL sans source acceptée, case refusée recréée\n");
    e.base = shmem;
    if (c->caps & QGPU_CAP_GLSL) {
        /* (q1) le lot du plugin — SOURCE VS + FS + UNIFORM + LINK — avec
           TOUTES les sources refusées, puis le même lot sous le plafond */
        st = v21_setup(c, shmem);
        m0 = c->mem_total;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 1, QGPU_PT_GLSL);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        for (k = 0; k < 3; k++) {
            if (k == 0) {
                c->mem_cap_total = c->mem_cap_slot = c->mem_total;
            } else {
                c->mem_cap_total = cap_t;
                c->mem_cap_slot = cap_s;
            }
            arena = ARENA_OFF;
            e.off = e.start = CMD_OFF;
            glsl_vs(&e, shmem, &arena, 1, vsu);
            glsl_fs(&e, shmem, &arena, 1, fs2);
            glsl_uniform(&e, shmem, &arena, 1, 0, QGPU_GT_FLOAT_VEC4, 1, "col");
            glsl_link(&e, 1);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            if (k == 0) {
                CHECK(st == QGPU_ST_NO_MEM && c->ctx[0].prg.prog[1].broken,
                      "(q1) sources toutes refusées : LINK en NO_MEM, pas BAD_ARG "
                      "(st %u pc %u)", st, c->status_pc);
            } else {
                CHECK(st == QGPU_ST_OK && c->ctx[0].prg.prog[1].compiled &&
                      !c->ctx[0].prg.prog[1].broken &&
                      c->ctx[0].prg.prog[1].glsl->nsrc == 2 &&
                      c->ctx[0].prg.prog[1].glsl->nunif == 1,
                      "(q1) essai %u sous le plafond : lié, 2 sources, 1 uniform, rien "
                      "d'empilé (st %u pc %u, nsrc %u)", k, st, c->status_pc,
                      c->ctx[0].prg.prog[1].glsl->nsrc);
            }
        }
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_DESTROY, QGPU_LEN_PROG)); emit(&e, 1);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK && c->mem_total == m0,
              "(q1) décompte exact : %llu octets après destruction (%llu avant)",
              (unsigned long long)c->mem_total, (unsigned long long)m0);

        /* (q2) case refusée en VERTEX, liée VP, recréée GLSL : plus liée VP */
        st = v21_setup(c, shmem);
        arena = ARENA_OFF;
        c->mem_cap_total = c->mem_cap_slot = c->mem_total;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 2, QGPU_PT_VERTEX);
        prog_bind(&e, QGPU_PT_VERTEX, 2);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        c->mem_cap_total = cap_t;
        c->mem_cap_slot = cap_s;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 2, QGPU_PT_GLSL);
        glsl_vs(&e, shmem, &arena, 2, vs);
        glsl_link(&e, 2);
        state(&e, QGPU_SK_VERTEX_PROGRAM, 1);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK && c->ctx[0].prg.bound[QGPU_PROG_VP] == -1 &&
              !qgpu_prog_active(&c->ctx[0].st, &c->ctx[0].prg, QGPU_PROG_VP),
              "(q2) refusé VERTEX lié puis recréé GLSL : délié du VP (st %u, bound %d)",
              st, c->ctx[0].prg.bound[QGPU_PROG_VP]);
        e.off = e.start = CMD_OFF;
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && px(shmem, 30, 8) == 0xFFFFFF,
              "(q2) dessin : pipeline fixe, pas le programme GLSL au VP (st %u, %06x)",
              st, px(shmem, 30, 8));
    }
    if (c->caps & QGPU_CAP_PROGRAMS) {
        /* (q3) même chose, recréée FRAGMENT */
        st = v21_setup(c, shmem);
        arena = ARENA_OFF;
        c->mem_cap_total = c->mem_cap_slot = c->mem_total;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 3, QGPU_PT_VERTEX);
        prog_bind(&e, QGPU_PT_VERTEX, 3);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        c->mem_cap_total = cap_t;
        c->mem_cap_slot = cap_s;
        e.off = e.start = CMD_OFF;
        prog_create(&e, 3, QGPU_PT_FRAGMENT);
        prog_string(&e, shmem, &arena, 3, fp_red);
        state(&e, QGPU_SK_VERTEX_PROGRAM, 1);
        v21_tri(shmem, 1, 1, 1);
        st = v21_draw(c, &e, VF_P2C, 0);
        CHECK(st == QGPU_ST_OK && c->ctx[0].prg.bound[QGPU_PROG_VP] == -1 &&
              px(shmem, 30, 8) == 0xFFFFFF,
              "(q3) refusé VERTEX lié puis recréé FRAGMENT : délié, dessin fixe "
              "(st %u pc %u, %06x)", st, c->status_pc, px(shmem, 30, 8));
    }
    c->mem_cap_total = cap_t;
    c->mem_cap_slot = cap_s;
    for (sum = 0, k = 0; k < QGPU_MAX_CLIENTS; k++) {
        sum += c->mem_slot[k];
    }
    CHECK(sum == c->mem_total, "(bh4) somme des tranches = total (%llu / %llu)",
          (unsigned long long)sum, (unsigned long long)c->mem_total);
    for (k = 0; k < QGPU_MAX_CLIENTS; k++) {
        qgpu_core_client_reset(c, k);
    }
    CHECK(c->mem_total == 0, "(bh4) tout rendu (%llu octets)",
          (unsigned long long)c->mem_total);
}

static void run_fix0929(QgpuCore *c, uint8_t *shmem)
{
    Emit e, v;
    uint32_t st, k, n1;
    const uint64_t MiB = 1u << 20;
    uint64_t cap_t = c->mem_cap_total, cap_s = c->mem_cap_slot;

    printf("-- 29/09 : mémoire hôte, requêtes par contexte, env ARB\n");
    for (k = 0; k < QGPU_MAX_CLIENTS; k++) {
        qgpu_core_client_reset(c, k);
    }
    CHECK(c->mem_total == 0 && c->mem_slot[0] == 0 && c->mem_slot[1] == 0 &&
          c->mem_slot[2] == 0 && c->mem_slot[3] == 0,
          "(a) toute la suite rendue : %llu octets encore comptés",
          (unsigned long long)c->mem_total);

    /* (a) plafonds : 64 Mio en tout, 48 par tranche */
    c->mem_cap_total = 64 * MiB;
    c->mem_cap_slot = 48 * MiB;
    e.base = shmem; e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE3, QGPU_LEN_TEX_CREATE3)); emit(&e, 0);
    emit(&e, QGPU_TT_2D);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_IMAGE3, QGPU_LEN_TEX_IMAGE3)); emit(&e, 0);
    emit(&e, QGPU_TT_2D); emit(&e, 0); emit(&e, 1024); emit(&e, 1024); emit(&e, 1);
    emit(&e, 0x1908); emit(&e, 0x80E1); emit(&e, 0x8367); emit(&e, QGPU_TEX_NO_DATA);
    emit(&e, 0); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, 0);
    emit(&e, QGPU_MAX_BUF_SIZE);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, 1);
    emit(&e, QGPU_MAX_BUF_SIZE);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && c->mem_slot[0] == 36 * MiB && c->mem_total == 36 * MiB,
          "(a) texture 1024² + 2 tampons de 16 Mio : %llu Mio comptés (36) (st %u)",
          (unsigned long long)(c->mem_slot[0] / MiB), st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, 2);
    emit(&e, QGPU_MAX_BUF_SIZE);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_NO_MEM && !c->buf[2].used && c->mem_slot[0] == 36 * MiB,
          "(a) plafond de la tranche 0 : NO_MEM, rien alloué (st %u, %llu Mio)", st,
          (unsigned long long)(c->mem_slot[0] / MiB));
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
    emit(&e, QGPU_CLIENT_BUF_IDS); emit(&e, QGPU_MAX_BUF_SIZE);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE));
    emit(&e, QGPU_CLIENT_BUF_IDS + 1); emit(&e, QGPU_MAX_BUF_SIZE);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_NO_MEM && c->status_pc == 3 && c->mem_slot[1] == 16 * MiB &&
          c->mem_total == 52 * MiB,
          "(a) tranche 1 : un tampon, puis le plafond TOTAL (st %u pc %u, %llu Mio)",
          st, c->status_pc, (unsigned long long)(c->mem_total / MiB));
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_DESTROY, QGPU_LEN_TEX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_DESTROY, QGPU_LEN_BUF)); emit(&e, 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && c->mem_slot[0] == 16 * MiB,
          "(a) destructions rendues : tranche 0 à %llu Mio (16) (st %u)",
          (unsigned long long)(c->mem_slot[0] / MiB), st);
    qgpu_core_client_reset(c, 0);
    qgpu_core_client_reset(c, 1);
    CHECK(c->mem_total == 0, "(a) client_reset rend le reste : %llu octets",
          (unsigned long long)c->mem_total);
    c->mem_cap_total = cap_t;
    c->mem_cap_slot = cap_s;

    /* contextes 0 et 1 sur la surface 0 */
    qgpu_core_reset(c);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    fx_bind(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 0);
    fx_bind(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "(b) deux contextes sur une surface (st %u)", st);

    if (c->caps & QGPU_CAP_OCCLUSION) {
        v.base = shmem; v.off = v.start = VTX_OFF;
        fx_tri_rect(&v, 8, 8, 25, 24);
        /* référence : un dessin seul */
        e.off = e.start = CMD_OFF;
        query_op(&e, QGPU_OP_QUERY_BEGIN, 0);
        draw_cmd(&e, 6);
        query_op(&e, QGPU_OP_QUERY_END, 0);
        query_result(&e, 0, QRES_OFF);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        n1 = qword(shmem, QRES_OFF, 1);
        CHECK(st == QGPU_ST_OK && n1 > 0, "(b) un dessin seul : %u échantillons (st %u)",
              n1, st);
        /* A (ctx 0) ouvre q1 ; B (ctx 1) dessine hors requête, ouvre q2,
           dessine, la ferme, redessine ; A dessine deux fois entre-temps. */
        e.off = e.start = CMD_OFF;
        query_op(&e, QGPU_OP_QUERY_BEGIN, 1);
        fx_bind(&e, 1);
        draw_cmd(&e, 6);
        query_op(&e, QGPU_OP_QUERY_BEGIN, 2);
        draw_cmd(&e, 6);
        fx_bind(&e, 0);
        draw_cmd(&e, 6);
        fx_bind(&e, 1);
        draw_cmd(&e, 6);
        query_op(&e, QGPU_OP_QUERY_END, 2);
        draw_cmd(&e, 6);
        fx_bind(&e, 0);
        draw_cmd(&e, 6);
        query_op(&e, QGPU_OP_QUERY_END, 1);
        query_result(&e, 1, QRES_OFF + 8);
        query_result(&e, 2, QRES_OFF + 16);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK && qword(shmem, QRES_OFF + 8, 1) == 2 * n1 &&
              qword(shmem, QRES_OFF + 16, 1) == 2 * n1,
              "(b) requêtes de deux contextes entrelacées : A %u, B %u (%u attendus "
              "chacun) (st %u pc %u)", qword(shmem, QRES_OFF + 8, 1),
              qword(shmem, QRES_OFF + 16, 1), 2 * n1, st, c->status_pc);

        /* (c) le contexte 0 (tranche 0) ouvre un identifiant de la tranche 1 */
        {
            uint32_t q = QGPU_CLIENT_QUERY_IDS + 4, cb = QGPU_CLIENT_CTX_IDS * 2;
            e.off = e.start = CMD_OFF;
            emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, cb);
            fx_bind(&e, cb);
            emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 0);
            fx_bind(&e, 0);
            query_op(&e, QGPU_OP_QUERY_BEGIN, q);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            qgpu_core_client_reset(c, 1);
            CHECK(st == QGPU_ST_OK && c->ctx[0].query == -1 && !c->query[q].active,
                  "(c) client_reset(1) délie la requête %u du contexte 0 : %d (st %u)",
                  q, c->ctx[0].query, st);
            e.off = e.start = CMD_OFF;
            fx_bind(&e, cb);
            query_op(&e, QGPU_OP_QUERY_BEGIN, q);
            draw_cmd(&e, 6);
            query_op(&e, QGPU_OP_QUERY_END, q);
            query_result(&e, q, QRES_OFF);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            CHECK(st == QGPU_ST_OK && qword(shmem, QRES_OFF, 1) == n1,
                  "(c) la tranche 2 reprend l'identifiant %u : %u échantillons (st %u pc %u)",
                  q, qword(shmem, QRES_OFF, 1), st, c->status_pc);
            e.off = e.start = CMD_OFF;
            fx_bind(&e, 0);
            query_op(&e, QGPU_OP_QUERY_END, q);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            CHECK(st == QGPU_ST_BAD_ARG, "(c) l'ancien END du contexte 0 est refusé : st %u", st);
        }
    }

    /* (d) program.env d'un contexte recréé */
    if (c->caps & QGPU_CAP_PROGRAMS) {
        static const char fp[] = "!!ARBfp1.0\nMOV result.color, program.env[0];\nEND\n";
        static const float quad[12] = { -1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1 };
        static const float red[4] = { 1, 0, 0, 1 };
        const uint32_t TXT = 0x9000u, ENV = 0xB000u, CTX = 5;
        uint32_t pass, pix[2];
        memcpy(shmem + TXT, fp, sizeof(fp) - 1);
        for (k = 0; k < 12; k++) qgpu_st32(shmem + VTX_OFF + k * 4, qgpu_f2u(quad[k]));
        for (k = 0; k < 4; k++) qgpu_st32(shmem + ENV + k * 4, qgpu_f2u(red[k]));
        for (pass = 0; pass < 2; pass++) {
            e.off = e.start = CMD_OFF;
            if (pass) {
                emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_DESTROY, QGPU_LEN_CTX)); emit(&e, CTX);
            }
            emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, CTX);
            fx_bind(&e, CTX);
            emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 0);
            emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_CREATE, QGPU_LEN_PROG_CREATE));
            emit(&e, 1); emit(&e, QGPU_PT_FRAGMENT);
            emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_STRING, QGPU_LEN_PROG_STRING));
            emit(&e, 1); emit(&e, sizeof(fp) - 1); emit(&e, TXT);
            emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_BIND, QGPU_LEN_PROG_BIND));
            emit(&e, QGPU_PT_FRAGMENT); emit(&e, 1);
            state(&e, QGPU_SK_FRAGMENT_PROGRAM, 1);
            if (!pass) {
                emit(&e, QGPU_CMD_HDR(QGPU_OP_PROG_ENV, QGPU_LEN_PROG_PARAMS));
                emit(&e, QGPU_PT_FRAGMENT); emit(&e, 0); emit(&e, 1); emit(&e, ENV);
            }
            emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_RAW, QGPU_LEN_DRAW_RAW));
            emit(&e, QGPU_PRIM_MODE_TRIANGLES); emit(&e, 3); emit(&e, VTX_OFF); emit(&e, 0);
            emit(&e, QGPU_VF_POS(4)); emit(&e, 0); emit(&e, QGPU_IDX_NONE); emit(&e, 0);
            emit(&e, 3);
            readback_cmd(&e, 0);
            st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
            pix[pass] = st == QGPU_ST_OK ? px(shmem, 10, 10) : 0xDEAD;
        }
        CHECK(pix[0] == 0xFF0000 && pix[1] == 0,
              "(d) env[0] rouge, puis contexte %u recréé sans env : %06x puis %06x (0)",
              CTX, pix[0], pix[1]);
    }
    /* Bug hunt 3 : qgpu_core_reset() force mem_total à 0, le contrôler
       après lui ne prouvait rien. Ce sont les destructions de tranche qui
       doivent rendre CHAQUE octet — sans dérive — et le reset suit. */
    {
        uint32_t k;
        for (k = 0; k < QGPU_MAX_CLIENTS; k++) {
            qgpu_core_client_reset(c, k);
        }
        CHECK(c->mem_total == 0, "(a) destruction des %u tranches : %llu octets comptés",
              QGPU_MAX_CLIENTS, (unsigned long long)c->mem_total);
    }
    qgpu_core_reset(c);
}

static void *run_backend_body(void *arg)
{
    BackendRun *r = arg;
    QgpuCore *c = r->c;
    uint8_t *shmem = r->shmem;
    uint32_t len, st;
    Emit e;

    len = build_scene(shmem);
    st = qgpu_core_execute(c, CMD_OFF, len);
    CHECK(st == QGPU_ST_OK, "scène : statut %u (pc %u)", st, c->status_pc);
    CHECK(px(shmem, 8, 8) == 0xFF0000, "intérieur du triangle rouge : %06x", px(shmem, 8, 8));
    CHECK(px(shmem, 58, 58) == 0x00FF00, "intérieur du triangle vert (sens horaire) : %06x", px(shmem, 58, 58));
    CHECK(px(shmem, 40, 30) == 0x0000FF, "fond bleu : %06x", px(shmem, 40, 30));
    CHECK(px(shmem, 2, 2) == 0x0000FF, "coin hors triangle : %06x", px(shmem, 2, 2));

    /* Gouraud : sommet rouge → vert, milieu ≈ moitié-moitié. */
    e.base = shmem; e.off = e.start = VTX_OFF;
    vertex(&e, 0, 0, 1, 0, 0); vertex(&e, 64, 0, 0, 1, 0); vertex(&e, 0, 64, 1, 0, 0);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES, QGPU_LEN_DRAW)); emit(&e, 3); emit(&e, VTX_OFF);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    {
        uint32_t p = px(shmem, 31, 1), r = p >> 16, g = (p >> 8) & 255;
        CHECK(st == QGPU_ST_OK && r > 100 && r < 156 && g > 100 && g < 156,
              "Gouraud au milieu de l'arête rouge→vert : %06x", p);
    }

    /* Upload puis readback : aller-retour exact. */
    e.off = e.start = VTX_OFF;
    emit(&e, 0x123456); emit(&e, 0xABCDEF);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_UPLOAD, QGPU_LEN_SURF_XFER));
    emit(&e, 1); emit(&e, VTX_OFF); emit(&e, 8); emit(&e, 10); emit(&e, 20); emit(&e, 2); emit(&e, 1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 1); emit(&e, RB_OFF); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK && px(shmem, 10, 20) == 0x123456 && px(shmem, 11, 20) == 0xABCDEF,
          "upload/readback : %06x %06x", px(shmem, 10, 20), px(shmem, 11, 20));

    /* Erreurs : chacune doit être signalée avec le bon pc, sans casser la suite. */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_NOP, 1));
    emit(&e, QGPU_CMD_HDR(0x7777, 1));
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_OPCODE && c->status_pc == 1, "opcode inconnu : st %u pc %u", st, c->status_pc);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_DRAW_TRIANGLES, QGPU_LEN_DRAW)); emit(&e, 3); emit(&e, SHMEM_SIZE - 8);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB, "sommets hors fenêtre : st %u", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_READBACK, QGPU_LEN_SURF_XFER));
    emit(&e, 1); emit(&e, SHMEM_SIZE - 64); emit(&e, STRIDE); emit(&e, 0); emit(&e, 0); emit(&e, W); emit(&e, H);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OOB, "readback débordant : st %u", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CLEAR, 9));
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_HEADER, "longueur dépassant le flux : st %u", st);

    st = qgpu_core_execute(c, SHMEM_SIZE - 4, 8);
    CHECK(st == QGPU_ST_BAD_SUBMIT, "soumission hors fenêtre : st %u", st);

    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 5);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_BAD_ARG, "bind d'un contexte inexistant : st %u", st);

    run_v2(c, shmem);
    run_v3(c, shmem);
    run_v4(c, shmem);
    run_v5(c, shmem);
    run_v6(c, shmem);
    run_v7(c, shmem);
    run_v8(c, shmem);
    run_zs(c, shmem);
    run_v9(c, shmem);
    run_v10(c, shmem);
    run_v11(c, shmem);
    run_v12(c, shmem);
    run_v13(c, shmem);
    run_v14(c, shmem);
    run_v15(c, shmem);
    run_v16(c, shmem);
    run_prog_getinfo(c, shmem);
    run_arb16(c, shmem);
    run_v17(c, shmem);
    run_gensizes(c, shmem);
    run_native(c, shmem);
    run_native_shmem(c, shmem); /* A4, volet géométrie */
    run_raw_sane(c, shmem);     /* A4 : tri des sommets fous par l'hôte */
    run_v19(c, shmem);
    run_a6(c, shmem);           /* 07/10 : L2 vue du cœur */
    run_v20(c, shmem);
    run_v21(c, shmem);          /* GLSL */
    run_v22(c, shmem);          /* ATI_texture_env_combine3 */
    run_gpu_copy(c, shmem);     /* 27/09 */
    run_fix0929(c, shmem);      /* 29/09 : bug hunt du cœur */
    run_reste0929(c, shmem);    /* 29/09 : reste (NO_MEM, noms GLSL composés) */
    run_bh3(c, shmem);          /* bug hunt 3 : NO_MEM des programmes */
    run_bh4(c, shmem);          /* bug hunt 4 : GLSL sans source, recréation */
    run_stblock(c, shmem);      /* A4 : bloc d'état */

    qgpu_core_reset(c);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CLEAR, QGPU_LEN_CLEAR)); emit(&e, 1); emit(&e, 0); emit(&e, 0);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_NO_CTX, "après reset, plus de contexte : st %u", st);

    qgpu_core_fini(c);
    return NULL;
}

/* ── v19 : transport séparé — le device possède la disposition des clients ──
 *
 * Le kext ne compile plus qgpu_proto.h : il lit QGPU_REG_CLIENTS, laisse le
 * plugin lire la table QGPU_REG_LAYOUT, et écrit QGPU_REG_CLIENT_RESET quand
 * un client s'en va. Le device (qgpu-pci.c) transmet au cœur ; ce que le cœur
 * promet se teste ici : la table, et une destruction qui ne touche QUE la
 * tranche visée, toutes classes comprises, en déliant les surfaces des
 * contextes des autres tranches. */
static void run_v19(QgpuCore *c, uint8_t *shmem)
{
    Emit e; uint32_t st, k, bad = 0;
    const uint32_t c1 = QGPU_CLIENT_CTX_IDS;          /* premier contexte de la tranche 1 */
    const uint32_t s1 = QGPU_CLIENT_SURF_IDS;
    const uint32_t t1 = QGPU_CLIENT_TEX_IDS;
    const uint32_t b1 = QGPU_CLIENT_BUF_IDS;
    const uint32_t q1 = QGPU_CLIENT_QUERY_IDS;
    static const uint32_t want[QGPU_CLASS_COUNT] = {
        QGPU_CLIENT_CTX_IDS, QGPU_CLIENT_SURF_IDS, QGPU_CLIENT_TEX_IDS,
        QGPU_CLIENT_QUERY_IDS, QGPU_CLIENT_BUF_IDS
    };

    printf("-- v19 : tranches de clients possédées par le device --\n");
    CHECK(QGPU_CAP_CLIENTS == 0x200 && QGPU_REG_CLIENTS == 0x80 &&
          QGPU_REG_CLIENT_RESET == 0x84 && QGPU_REG_LAYOUT == 0x88 &&
          QGPU_REG_LAYOUT_CLASS(QGPU_REG_LAYOUT_CLASSES - 1) < QGPU_CTRL_TOPADDR &&
          QGPU_CTRL_TOPADDR <= QGPU_CTRL_BAR_SIZE,
          "registres v19 : CLIENTS 0x%x CLIENT_RESET 0x%x LAYOUT 0x%x..0x%x sous 0x%x",
          QGPU_REG_CLIENTS, QGPU_REG_CLIENT_RESET, QGPU_REG_LAYOUT,
          QGPU_REG_LAYOUT_CLASS(QGPU_REG_LAYOUT_CLASSES - 1), QGPU_CTRL_TOPADDR);
    CHECK(QGPU_CLASS_COUNT <= QGPU_REG_LAYOUT_CLASSES && QGPU_CLASS_CTX == 0 &&
          QGPU_CLASS_SURF == 1, "classes : %d ≤ %d entrées, ctx = 0, surf = 1",
          QGPU_CLASS_COUNT, QGPU_REG_LAYOUT_CLASSES);
    CHECK((c->caps & QGPU_CAP_CLIENTS) != 0, "QGPU_CAP_CLIENTS annoncé par le cœur (0x%x)", c->caps);
    for (k = 0; k < QGPU_CLASS_COUNT; k++) {
        if (qgpu_core_client_ids(k) != want[k]) {
            bad++;
        }
    }
    CHECK(bad == 0 && qgpu_core_client_ids(QGPU_CLASS_COUNT) == 0 &&
          qgpu_core_client_ids(QGPU_REG_LAYOUT_CLASSES) == 0,
          "table : ctx %u surf %u tex %u query %u buf %u, classe inconnue = 0",
          qgpu_core_client_ids(0), qgpu_core_client_ids(1), qgpu_core_client_ids(2),
          qgpu_core_client_ids(3), qgpu_core_client_ids(4));
    CHECK(QGPU_MAX_CLIENTS * QGPU_CLIENT_CTX_IDS <= QGPU_MAX_CTX &&
          QGPU_MAX_CLIENTS * QGPU_CLIENT_SURF_IDS <= QGPU_MAX_SURF &&
          QGPU_MAX_CLIENTS * QGPU_CLIENT_TEX_IDS <= QGPU_MAX_TEX &&
          QGPU_MAX_CLIENTS * QGPU_CLIENT_QUERY_IDS <= QGPU_MAX_QUERIES &&
          QGPU_MAX_CLIENTS * QGPU_CLIENT_BUF_IDS <= QGPU_MAX_BUF,
          "les plages de %d clients tiennent dans les limites", QGPU_MAX_CLIENTS);

    /* Deux tranches peuplées : 0 (ctx 0, surf 0, tex 0, buf 0, requête 0) et
       1 (ctx c1, surf s1, tex t1, buf b1). Le contexte c1 lie la surface 0 de
       l'AUTRE tranche ; le contexte 0 est le contexte courant. */
    qgpu_core_reset(c);
    e.base = shmem; e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, c1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, s1); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, t1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, 0); emit(&e, 64);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, b1); emit(&e, 64);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, c1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_BIND, QGPU_LEN_SURF)); emit(&e, s1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "deux tranches peuplées : st %u (pc %u)", st, c->status_pc);
    if (c->caps & QGPU_CAP_OCCLUSION) {
        e.off = e.start = CMD_OFF;
        emit(&e, QGPU_CMD_HDR(QGPU_OP_QUERY_BEGIN, QGPU_LEN_QUERY)); emit(&e, 0);
        st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
        CHECK(st == QGPU_ST_OK && c->query[0].used && c->query[0].active,
              "requête 0 ouverte sur le contexte 0 : st %u", st);
    }

    CHECK(qgpu_core_client_reset(c, QGPU_MAX_CLIENTS) == QGPU_ST_BAD_ARG,
          "tranche %d : BAD_ARG, rien détruit (ctx 0 %s)", QGPU_MAX_CLIENTS,
          c->ctx[0].used ? "vivant" : "MORT");

    st = qgpu_core_client_reset(c, 0);
    CHECK(st == QGPU_ST_OK && c->status == QGPU_ST_OK, "destruction de la tranche 0 : st %u", st);
    CHECK(!c->ctx[0].used && !c->surf[0].used && !c->tex[0].used && !c->buf[0].used &&
          !c->query[0].used,
          "tranche 0 vide : ctx %d surf %d tex %d buf %d requête %d",
          c->ctx[0].used, c->surf[0].used, c->tex[0].used, c->buf[0].used, c->query[0].used);
    CHECK(c->ctx[c1].used && c->surf[s1].used && c->tex[t1].used && c->buf[b1].used,
          "tranche 1 intacte : ctx %u surf %u tex %u buf %u", c1, s1, t1, b1);
    CHECK(c->ctx[c1].surf == -1, "la surface 0 détruite est déliée du contexte %u (%d)",
          c1, c->ctx[c1].surf);
    CHECK(c->cur_ctx == -1, "plus de contexte courant (%d)", c->cur_ctx);

    /* Recréer les identifiants de la tranche 0 : libres. Ceux de la 1 : pris. */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_SURF_CREATE, QGPU_LEN_SURF_CREATE));
    emit(&e, 0); emit(&e, W); emit(&e, H); emit(&e, QGPU_FMT_XRGB8888);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, 0); emit(&e, 64);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, c1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_LIMIT && c->status_pc == 12,
          "tranche 0 recréée, contexte %u de la tranche 1 toujours pris : st %u pc %u",
          c1, st, c->status_pc);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_BIND, QGPU_LEN_CTX)); emit(&e, c1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CLEAR, QGPU_LEN_CLEAR));
    emit(&e, QGPU_CLEAR_COLOR); emit(&e, 0); emitf(&e, 1.0f);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_NO_SURF, "le contexte %u n'a plus de surface : st %u", c1, st);

    /* La dernière tranche, puis le reste : plus rien. */
    for (k = 0; k < QGPU_MAX_CLIENTS; k++) {
        qgpu_core_client_reset(c, k);
    }
    bad = 0;
    for (k = 0; k < QGPU_MAX_CTX; k++)     bad += c->ctx[k].used;
    for (k = 0; k < QGPU_MAX_SURF; k++)    bad += c->surf[k].used;
    for (k = 0; k < QGPU_MAX_TEX; k++)     bad += c->tex[k].used;
    for (k = 0; k < QGPU_MAX_BUF; k++)     bad += c->buf[k].used;
    for (k = 0; k < QGPU_MAX_QUERIES; k++) bad += c->query[k].used;
    CHECK(bad == 0 && q1 > 0, "toutes les tranches détruites : %u objet(s) restant(s)", bad);
}

/* ── A6, 07/10 : L2 de docs/architecture.md vue du cœur ──────────────────────
 *
 * Le kext rend une tranche même quand son nettoyage a échoué
 * (`destroyClientObjects` ne rend rien, `slotGated` libère quand même). Deux
 * cas, que ce test fixe tels qu'ils se présentent au nouvel occupant :
 *   (a) CLIENT_RESET jamais mis en file (refusé, ou file non drainée à
 *       l'échéance) : les objets de l'ancien occupant restent, et la première
 *       création du nouveau sur le même identifiant est une faute FATALE
 *       (QGPU_ST_LIMIT) qui arrête le flux ;
 *   (b) CLIENT_RESET accepté mais retardé (le kext a cessé d'attendre) : la
 *       file est FIFO, la destruction passe donc AVANT la première soumission
 *       du nouvel occupant, qui crée ses objets sans erreur. Ce qui reste à
 *       risque dans ce cas, ce sont les octets de BAR0 encore lus par les
 *       dernières soumissions de l'ancien (M1), pas les objets.
 * Plus (c) : un CLIENT_RESET de la même tranche mis en file APRÈS la
 * réattribution détruit les objets du nouvel occupant. Le kext d'aujourd'hui
 * ne réessaie que sur QUEUE_FULL (rien n'était parti) ; une correction de L2
 * qui relancerait un nettoyage manqué plus tard doit donc le faire AVANT de
 * rendre le créneau, jamais après. */
static void run_a6(QgpuCore *c, uint8_t *shmem)
{
    Emit e; uint32_t st, k;
    const uint32_t c1 = QGPU_CLIENT_CTX_IDS;
    const uint32_t t1 = QGPU_CLIENT_TEX_IDS;
    const uint32_t b1 = QGPU_CLIENT_BUF_IDS;
    uint64_t base;

    printf("-- A6 : nettoyage de tranche manqué ou retardé (L2) --\n");
    qgpu_core_reset(c);
    for (k = 0; k < QGPU_MAX_CLIENTS; k++) {
        qgpu_core_client_reset(c, k);
    }
    base = c->mem_total;

    /* Ancien occupant de la tranche 1, et un voisin dans la tranche 0. */
    e.base = shmem; e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, 0);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, c1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, t1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, b1); emit(&e, 64);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "A6 : tranches 0 et 1 peuplées : st %u (pc %u)", st, c->status_pc);

    /* (a) Nettoyage jamais parti : premier flux du nouvel occupant. */
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, c1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, c1 + 1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_LIMIT && c->status_pc == 0 && !c->ctx[c1 + 1].used,
          "A6 (a) objets laissés : CTX_CREATE %u → st %u pc %u, flux arrêté (ctx %u %s)",
          c1, st, c->status_pc, c1 + 1, c->ctx[c1 + 1].used ? "CRÉÉ" : "non créé");
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, t1);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_LIMIT, "A6 (a) TEX_CREATE %u sur la texture laissée : st %u", t1, st);

    /* (b) Nettoyage accepté mais retardé : FIFO, il passe avant le nouvel
       occupant, qui crée alors tout sans erreur. Le voisin est intact. */
    st = qgpu_core_client_reset(c, 1);
    CHECK(st == QGPU_ST_OK && !c->ctx[c1].used && !c->tex[t1].used && !c->buf[b1].used &&
          c->ctx[0].used,
          "A6 (b) CLIENT_RESET tardif : st %u, tranche 1 vide, tranche 0 intacte", st);
    e.off = e.start = CMD_OFF;
    emit(&e, QGPU_CMD_HDR(QGPU_OP_CTX_CREATE, QGPU_LEN_CTX)); emit(&e, c1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_TEX_CREATE, QGPU_LEN_TEX)); emit(&e, t1);
    emit(&e, QGPU_CMD_HDR(QGPU_OP_BUF_CREATE, QGPU_LEN_BUF_CREATE)); emit(&e, b1); emit(&e, 64);
    st = qgpu_core_execute(c, CMD_OFF, e.off - e.start);
    CHECK(st == QGPU_ST_OK, "A6 (b) le nouvel occupant recrée ses objets : st %u (pc %u)",
          st, c->status_pc);

    /* (c) Un nettoyage relancé après la réattribution détruit le nouvel
       occupant : c'est au kext de ne pas le faire (voir L2). */
    st = qgpu_core_client_reset(c, 1);
    CHECK(st == QGPU_ST_OK && !c->ctx[c1].used && !c->tex[t1].used && !c->buf[b1].used,
          "A6 (c) CLIENT_RESET rejoué après réattribution : objets du nouvel occupant détruits");
    st = qgpu_core_client_reset(c, 1);
    CHECK(st == QGPU_ST_OK, "A6 (c) CLIENT_RESET d'une tranche vide : st %u", st);

    qgpu_core_client_reset(c, 0);
    CHECK(c->mem_total == base, "A6 : mémoire rendue (%llu octets, attendu %llu)",
          (unsigned long long)c->mem_total, (unsigned long long)base);
}

static void run_backend(const char *name)
{
    uint8_t *shmem = calloc(1, SHMEM_SIZE);
    static QgpuCore c;                  /* ~10 Mio depuis les 32 contextes par client (26/09) : hors de la pile */
    BackendRun r = { &c, shmem };
    pthread_t th;

    printf("== backend %s\n", name);
    if (!qgpu_core_init(&c, name, shmem, SHMEM_SIZE)) {
        printf("  –    indisponible sur cet hôte (ignoré)\n");
        free(shmem);
        return;
    }
    CHECK(!strcmp(c.be->name, name), "backend actif : %s", c.be->name);
    if (pthread_create(&th, NULL, run_backend_body, &r) != 0) {
        CHECK(0, "thread de rendu du test");
        qgpu_core_fini(&c);
    } else {
        pthread_join(th, NULL);
    }
    free(shmem);
}

int main(void)
{
    run_backend("soft");
    run_backend("gl");
    printf("%s (%d échec(s))\n", failures ? "ÉCHEC" : "OK", failures);
    return failures ? 1 : 0;
}
