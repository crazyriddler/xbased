#include "hw/xbox/hle/shader/uber.h"
#include "hw/xbox/hle/shader/ff.h"
#include "hw/xbox/hle/shader/ffhw.h"
#include "subprojects/nv2a_vsh_cpu/src/nv2a_vsh_disassembler.h"
#include "hle_test.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char buf[131072];

static void dump(const char *name)
{
    const char *dir = getenv("HLE_TEST_DUMP");
    if (dir) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        FILE *f = fopen(path, "wb");
        if (f) {
            fputs(buf, f);
            fclose(f);
        }
    }
}

/* test_vsh.c's program (the nv2a_vsh_cpu disassembler tests' instructions) */
static const uint32_t k_prog[][4] = {
    { 0x00000000, 0x0420061B, 0x083613FC, 0x5011F818 }, /* MOV oD0, v3 + RCP R1.w, R1.w */
    { 0x00000000, 0x00EC801B, 0x0836186C, 0x20702800 }, /* DP4 oPos.z, v0, c[100] */
    { 0x00000000, 0x0047401A, 0xC434186C, 0x2070E800 }, /* MUL oPos.xyz, R12.xyz, c[58].xyz */
    { 0x00000000, 0x0400001B, 0x083613FC, 0x2070F82C }, /* RCP oFog, v0.w */
    { 0x00000000, 0x01A00000, 0x0436106C, 0x20700FF8 }, /* ARL A0, R0.x */
    { 0x00000000, 0x006F20BF, 0x9C001456, 0x7C000002 }, /* ADD R0.xy, c[A0+121].zw, -c[A0+121].xy */
    { 0x00000000, 0x0240081B, 0x1436186C, 0x2F20F824 }, /* MUL R2, R1, c[0] + MOV oD1, v4 */
    { 0x00000000, 0x0087601B, 0xC400286C, 0x3070E801 }, /* MAD oPos.xyz, R12, R1.x, c[59] (final) */
};
#define NSLOTS (sizeof(k_prog) / sizeof(k_prog[0]))

static uint32_t cfg[HLE_UBER_WORDS];

static uint32_t rnd(void)
{
    static uint32_t x = 0x2545F491;
    x ^= x << 13;
    x ^= x >> 17;
    return x ^= x << 5;
}

static void test_text(void)
{
    size_t n = hle_uber_vs_glsl(buf, sizeof(buf), 2, 0);
    HT_CHECK(n > 0 && n == strlen(buf));
    HT_CHECK(strstr(buf, "layout(set = 2, binding = 0, std140) uniform UberCfg { uvec4 u[") != NULL);
    HT_CHECK(strstr(buf, "clamp(A0 + i, 0, 191)") != NULL && strstr(buf, "vFog = fogw ? oFog.x") != NULL);
    dump("uber.vert");
    /* the arrays read by the stage itself: no inputs, the push block's words */
    n = hle_uber_vs_glsl(buf, sizeof(buf), 2, 2);
    HT_CHECK(n > 0 && n == strlen(buf));
    HT_CHECK(strstr(buf, "in vec4 vin") == NULL && strstr(buf, "uvec4 mvp[4];") != NULL);
    HT_CHECK(strstr(buf, "uintBitsToFloat(pc.mvp[2]).y") != NULL && strstr(buf, "uint p = pick(pc.mvp[b >> 2], b & 3u)") != NULL);
    dump("uber_pull.vert");
    /* an array's word of the push block: 10 to 15, then 1 to 5, the fog's six values then one */
    HT_CHECK(strstr(buf, "b = a < 6u ? 10u + a : a - 5u;") != NULL);
    HT_CHECK(strstr(buf, "int m = (fl & 32u) != 0u ? 0 : gl_VertexIndex % 6;") != NULL && HLE_UBER_V_MANY == 32);
    uint32_t places = 0;
    for (unsigned a = 0; a < HLE_UBER_PULL_MANY; a++) {
        places |= 1u << hle_uber_place(a);
        HT_EQ_U32(hle_uber_place(a), a < 6 ? 10 + a : a - 5);
    }
    HT_EQ_U32(places, 0xFC3E);
    /* a stride's code, as the text reads it back */
    HT_CHECK(strstr(buf, "st < 65u ? st * 4u : st < 97u ? st * 4u - 258u : st * 2u - 193u") != NULL);
    for (uint32_t b = 0; b < 520; b++) {
        const int c = hle_uber_stride(b);
        HT_EQ_INT(c >= 0, !(b & 3) ? b <= 256 : !(b & 1) ? b <= 126 : b <= 61);
        HT_CHECK(c < 128 && (c < 0 || (uint32_t)(c < 65 ? c * 4 : c < 97 ? c * 4 - 258 : c * 2 - 193) == b));
    }
    /* the depths upside down where the draw's word has it (ff.h HLE_ZCLIP_INV_GLSL) */
    HT_CHECK(strstr(buf, "pc.mvp[1]") == NULL);
    g_hle_glsl_zinv = true;
    HT_CHECK(hle_uber_vs_glsl(buf, sizeof(buf), 2, 2) > 0);
    HT_CHECK(strstr(buf, "if (uintBitsToFloat(pc.mvp[1]).w != 0.0)") != NULL);
    dump("uber_pull_zinv.vert");
    HT_CHECK(hle_uber_vs_glsl(buf, sizeof(buf), 2, 0) > 0);
    HT_CHECK(strstr(buf, "zC = (1.0 - zN) * w;") != NULL);
    dump("uber_zinv.vert");
    g_hle_glsl_zinv = false;
    for (unsigned i = 0; i < 2 * HLE_UBER_DEPTHS * HLE_UBER_FORMS; i++) {
        const unsigned f = i % HLE_UBER_FORMS, d = i / HLE_UBER_FORMS % HLE_UBER_DEPTHS;
        g_hle_glsl_regs = i >= HLE_UBER_DEPTHS * HLE_UBER_FORMS;
        n = hle_uber_fs_glsl(buf, sizeof(buf), 3, d, f);
        HT_CHECK(n > 0 && n == strlen(buf));
        HT_CHECK((strstr(buf, "gl_FragDepth") != NULL) == (d != HLE_UBER_Z));
        HT_CHECK(strstr(buf, f & HLE_UBER_FULL ? "#define UB_FULL 1" : "#define UB_FULL 0") != NULL);
        HT_CHECK(strstr(buf, f & HLE_UBER_2D ? "#define UB_2D 1" : "#define UB_2D 0") != NULL);
        HT_CHECK(strstr(buf, g_hle_glsl_regs ? "#define UB_REGS 1" : "#define UB_REGS 0") != NULL);
        HT_CHECK(strstr(buf, "/ 127.0") != NULL);           /* psh.c's signed bytes */
        char name[32];
        snprintf(name, sizeof(name), "uber_z%u_f%u%s.frag", d, f, g_hle_glsl_regs ? "_regs" : "");
        dump(name);
    }
    g_hle_glsl_regs = false;
    HT_EQ_INT(hle_uber_fs_glsl(buf, 64, 3, HLE_UBER_Z, HLE_UBER_FULL), 0);
    /* every form reads all the vertex stage gives, and so does the one next to
     * empty; the vertex one next to empty gives all of it */
    static char vs[131072], none[131072];
    static const char *const k_out[] = { "vDiffuse", "vSpecular", "vTex0", "vTex1", "vTex2", "vTex3", "vFog", "vBack0",
                                         "vBack1", "vW", "vDiffuseF", "vSpecularF", "vBack0F", "vBack1F", "vSnap",
                                         "vKey" };
    HT_CHECK(hle_uber_vs_glsl(vs, sizeof(vs), 2, 2) > 0);
    unsigned outs = 0;
    for (const char *l = strstr(vs, " out "); l; l = strstr(l + 1, " out ")) {
        outs += l - vs > 12;
    }
    HT_EQ_U32(outs, sizeof(k_out) / sizeof(k_out[0]));      /* (one more: the test's list too) */
    n = hle_uber_vs_empty(none, sizeof(none), vs);
    HT_CHECK(n > 0 && n == strlen(none));
    HT_EQ_INT(hle_uber_vs_empty(buf, 64, vs), 0);
    HT_EQ_INT(hle_uber_vs_empty(buf, sizeof(buf), "void main() {}"), 0);
    g_hle_glsl_allin = true;
    for (unsigned i = 0; i <= HLE_UBER_DEPTHS * HLE_UBER_FORMS; i++) {
        const unsigned f = i % HLE_UBER_FORMS, d = i / HLE_UBER_FORMS;
        n = d < HLE_UBER_DEPTHS ? hle_uber_fs_glsl(buf, sizeof(buf), 3, d, f) : hle_uber_fs_empty(buf, sizeof(buf));
        HT_CHECK(n > 0 && n == strlen(buf));
        const char *all = strstr(buf, HLE_UBER_ALLIN_AT);
        HT_CHECK(all && !strstr(all + 1, HLE_UBER_ALLIN_AT));
        for (unsigned k = 0; k < outs && all; k++) {
            char in[32], at[32];
            snprintf(in, sizeof(in), "%s%s", k_out[k], strncmp(k_out[k], "vTex", 4) ? "" : "i");
            snprintf(at, sizeof(at), " %s%s", in, k == 6 || k == 9 ? " " : ".x ");
            const char *p = strstr(all, k ? at : "vDiffuse.x ");
            HT_CHECK(p && p < strstr(all, "discard;"));
            HT_CHECK(strstr(strstr(none, "void main()"), k_out[k]) != NULL);
        }
        char name[32];
        snprintf(name, sizeof(name), d < HLE_UBER_DEPTHS ? "uber_z%u_f%u_all.frag" : "uber_none.frag", d, f);
        dump(name);
    }
    g_hle_glsl_allin = false;
    memcpy(buf, none, strlen(none) + 1);
    dump("uber_none.vert");
}

static void test_ff(void)
{
    static uint32_t tok[4 * HLE_FFHW_SLOTS];
    HleFfhwKey k;
    memset(&k, 0, sizeof(k));
    k.magic = HLE_FFHW_MAGIC;
    k.skin = 3;
    k.light[2] = 3;
    k.points = 1;
    memcpy(tok, &k, sizeof(k));
    memset(cfg, 0, sizeof(cfg));
    HT_CHECK(hle_uber_ff(tok, HLE_FFHW_SLOTS, cfg));
    /* the bytes as kb() reads them: byte i of word 64 + i / 4 */
    HT_EQ_U32(cfg[HLE_UBER_STEPS_AT], HLE_FFHW_MAGIC);
    HT_EQ_U32(cfg[HLE_UBER_STEPS_AT + 1] & 0xFF, 3);                  /* skin: byte 4 */
    HT_EQ_U32((cfg[HLE_UBER_STEPS_AT + 4] >> 16) & 0xFF, 3);          /* light[2]: byte 18 */
    HT_EQ_U32((cfg[HLE_UBER_STEPS_AT + 10] >> 8) & 0xFF, 1);          /* points: byte 41 */
    HleVshKey vk = { .in_mask = 1 };
    HT_CHECK(hle_uber_ff_ok(&vk, tok, HLE_FFHW_SLOTS));
    HT_CHECK(!hle_uber_ff_ok(&vk, &k_prog[0][0], NSLOTS));
    HT_CHECK(!hle_uber_ff(&k_prog[0][0], NSLOTS, cfg));
    /* its text: ffhw.c's arithmetic from the key's bytes (D3D's spot, pow for the specular) */
    const size_t n = hle_uber_vs_glsl(buf, sizeof(buf), 2, 0);
    HT_CHECK(n > 0);
    HT_CHECK(strstr(buf, "uint kb(uint i)") != NULL);
    HT_CHECK(strstr(buf, "rho <= cphi") != NULL);
    HT_CHECK(strstr(buf, "pow(nh, c[CPAR].x)") != NULL);
    HT_EQ_INT(hle_uber_vs_glsl(buf, 64, 2, 0), 0);
}

static void test_prog(void)
{
    memset(cfg, 0xAB, sizeof(cfg));
    unsigned n = hle_uber_prog(&k_prog[0][0], NSLOTS, cfg);
    HT_EQ_INT(n, NSLOTS);
    const uint32_t *w = cfg + HLE_UBER_STEPS_AT;
    /* MOV oD0, v3 + RCP R1.w, R1.w */
    HT_EQ_U32(w[0], 1 | (2u << 8 | 0u << 4 | 15u) << 10);       /* on; O[0] (oD0).xyzw */
    HT_EQ_U32(w[1], 4 | 3u << 4 | 0xE4u << 12);                 /* v3, as it is */
    HT_EQ_U32(w[4], 2 | (1u << 8 | 1u << 4 | 8u) << 10);        /* RCP; R1.w */
    HT_EQ_U32(w[5], 8 | 1u << 4 | 0xFFu << 12);                 /* R1.wwww */
    /* ADD R0.xy, c[A0+121].zw, -c[A0+121].xy: relative, the second negated, no b */
    const uint32_t *a = w + 5 * HLE_UBER_STEP_WORDS;
    HT_EQ_U32(a[0], 1 | 4 | (1u << 8 | 0u << 4 | 3u) << 10);
    HT_EQ_U32(a[1] & 0xFFF, 1 | 2 | 8 | 121u << 4);
    HT_CHECK(!(a[1] >> 31) && a[3] >> 31);
    HT_EQ_U32(a[2], 0);
    HT_EQ_U32(a[3] & 0xFF7, 1 | 2 | 121u << 4);
    /* the words past the steps' are left alone */
    HT_EQ_U32(w[NSLOTS * HLE_UBER_STEP_WORDS], 0xABABABABu);
    /* no final slot: nothing */
    HT_EQ_INT(hle_uber_prog(&k_prog[0][0], NSLOTS - 1, cfg), 0);
}

/* ---- the steps: as the parser gives them (vsh.c in_expr, out_write) against
 * what the vertex stage makes of the config's words */
typedef struct {
    float r[13][4], o[13][4], v[16][4], c[192][4];
    int a0;
    bool fogw;
} VsFile;

static float mz(float a, float b) { return a == 0.0f || b == 0.0f ? 0.0f : a * b; }

/* (any arithmetic will do, one for both; the operations by vsh.c's numbers) */
static void vs_op(unsigned op, const float *a, const float *b, const float *c, float *x)
{
    const float d3 = mz(a[0], b[0]) + mz(a[1], b[1]) + mz(a[2], b[2]);
    for (unsigned i = 0; i < 4; i++) {
        switch (op) {
        case NV2AOP_MUL: x[i] = mz(a[i], b[i]); break;
        case NV2AOP_ADD: x[i] = a[i] + b[i]; break;
        case NV2AOP_MAD: x[i] = mz(a[i], b[i]) + c[i]; break;
        case NV2AOP_DP3: x[i] = d3 + mz(0.0f, 0.0f); break;
        case NV2AOP_DPH: x[i] = d3 + mz(1.0f, b[3]); break;
        case NV2AOP_DP4: x[i] = d3 + mz(a[3], b[3]); break;
        case NV2AOP_DST: x[i] = i == 0 ? 1.0f : i == 1 ? a[1] * b[1] : i == 2 ? a[2] : b[3]; break;
        case NV2AOP_MIN: x[i] = a[i] < b[i] ? a[i] : b[i]; break;
        case NV2AOP_MAX: x[i] = a[i] > b[i] ? a[i] : b[i]; break;
        case NV2AOP_SLT: x[i] = a[i] < b[i]; break;
        case NV2AOP_SGE: x[i] = a[i] >= b[i]; break;
        case NV2AOP_RCP: x[i] = a[0] * 0.5f + 1.0f; break;
        case NV2AOP_RCC: x[i] = a[0] * 0.5f + 2.0f; break;
        case NV2AOP_RSQ: x[i] = a[0] * 0.5f + 3.0f; break;
        case NV2AOP_EXP: x[i] = a[0] * 0.5f + 4.0f + (float)i; break;
        case NV2AOP_LOG: x[i] = a[0] * 0.5f + 5.0f + (float)i; break;
        case NV2AOP_LIT: x[i] = a[i] * 0.5f + 6.0f; break;
        default: x[i] = a[i]; break;            /* MOV, ARL */
        }
    }
}

static void step_in(const VsFile *f, const Nv2aVshInput *in, float *x)
{
    const float *s = NULL;
    static const float zero[4];
    switch (in->type) {
    case NV2ART_TEMPORARY: s = f->r[in->index > 12 ? 11 : in->index]; break;
    case NV2ART_INPUT: s = f->v[in->index & 15]; break;
    case NV2ART_CONTEXT: {
        const int i = in->is_relative ? f->a0 + (int)in->index : (int)in->index % 192;
        s = f->c[i < 0 ? 0 : i > 191 ? 191 : i];
        break; }
    default: s = zero; break;
    }
    for (unsigned i = 0; i < 4; i++) {
        x[i] = in->is_negated ? -s[in->swizzle[i] & 3] : s[in->swizzle[i] & 3];
    }
}

static void step_out(VsFile *f, const Nv2aVshOutput *o, const float *x)
{
    if (o->type == NV2ART_ADDRESS) {
        f->a0 = (int)floorf(x[0] + 0.001f);
        return;
    }
    if (o->type != NV2ART_TEMPORARY && o->type != NV2ART_OUTPUT) {
        return;
    }
    const unsigned ix = o->index & 15u, wm = o->writemask;
    if (o->type == NV2ART_OUTPUT && ix == 5 && wm) {
        f->o[5][0] = wm & 1 ? x[3] : wm & 2 ? x[2] : wm & 4 ? x[1] : x[0];
        f->fogw = true;
        return;
    }
    float *d = o->type == NV2ART_TEMPORARY ? f->r[ix == 12 ? 12 : ix % 12] : !ix ? f->r[12] :
               ix < 3 || ix > 12 ? NULL : f->o[ix];     /* (no such output) */
    for (unsigned i = 0; d && i < 4; i++) {
        d[i] = wm >> (3 - i) & 1 ? x[i] : d[i];
    }
}

static void step_run(VsFile *f, const Nv2aVshStep *st)
{
    float a[3][4], m[4], l[4];
    for (unsigned i = 0; i < 3; i++) {
        step_in(f, &st->mac.inputs[i], a[i]);
    }
    vs_op(st->mac.opcode, a[0], a[1], a[2], m);
    step_in(f, &st->ilu.inputs[0], a[0]);
    vs_op(st->ilu.opcode, a[0], a[0], a[0], l);
    for (unsigned i = 0; i < 2 && st->mac.opcode; i++) {
        step_out(f, &st->mac.outputs[i], m);
    }
    for (unsigned i = 0; i < 2 && st->ilu.opcode; i++) {
        step_out(f, &st->ilu.outputs[i], l);
    }
}

/* the text's rd, mac, ilu and wr (its O[] by the outputs' own numbers) */
static void word_in(const VsFile *f, uint32_t w, float *x)
{
    int i = (int)(w >> 4 & 255);
    if ((w & 3) == 3) {
        i = f->a0 + i < 0 ? 0 : f->a0 + i > 191 ? 191 : f->a0 + i;
    }
    HT_CHECK(i < (w & 1 ? 192 : w & 4 ? 16 : 13));
    const float *s = w & 1 ? f->c[i] : w & 4 ? f->v[i] : f->r[i];
    for (unsigned k = 0; k < 4; k++) {
        const float t = w & 8 ? s[w >> (12 + 2 * k) & 3] : s[k];
        x[k] = w >> 31 ? -t : t;
    }
}

static void word_out(VsFile *f, uint32_t w, const float *x)
{
    static const uint8_t out[10] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    const unsigned i = w >> 4 & 15, k = w >> 8 & 3;
    if (k == 3) {
        if (!i) {
            f->o[5][0] = x[w & 3];
            f->fogw = true;
        } else {
            f->a0 = (int)floorf(x[0] + 0.001f);
        }
        return;
    }
    HT_CHECK(i < (k == 1 ? 13 : 10));
    float *d = k == 1 ? f->r[i] : f->o[out[i]];
    for (unsigned c = 0; c < 4; c++) {
        d[c] = w >> c & 1 ? x[c] : d[c];
    }
}

static void word_run(VsFile *f, const uint32_t *p)
{
    static const uint8_t other[8] = { 0, NV2AOP_DST, NV2AOP_MIN, NV2AOP_MAX, NV2AOP_SLT, NV2AOP_SGE };
    static const uint8_t ilu[8] = { 0, NV2AOP_MOV, NV2AOP_RCP, NV2AOP_RCC, NV2AOP_RSQ, NV2AOP_EXP, NV2AOP_LOG,
                                    NV2AOP_LIT };
    const uint32_t *q = p + 4;
    float a[4], b[4] = { 0 }, c[4], m[4] = { 0 }, l[4] = { 0 };
    if (p[0]) {
        word_in(f, p[1], a);
        if (p[0] & 512) {
            word_in(f, p[2], b);
        }
        if (p[0] & 8) {
            a[3] = p[0] & 48 ? (p[0] & 16 ? 1.0f : 0.0f) : a[3];
            b[3] = p[0] & 32 ? 0.0f : b[3];
            vs_op(NV2AOP_DP4, a, b, b, m);
        } else if (p[0] & 448) {
            vs_op(other[p[0] >> 6 & 7], a, b, b, m);
        } else {
            for (unsigned i = 0; i < 4; i++) {
                m[i] = p[0] & 2 ? mz(a[i], b[i]) : a[i];
            }
            if (p[0] & 4) {
                word_in(f, p[3], c);
                for (unsigned i = 0; i < 4; i++) {
                    m[i] += c[i];
                }
            }
        }
    }
    if (q[0]) {
        word_in(f, q[1], a);
        vs_op(ilu[q[0] & 7], a, a, a, l);
    }
    for (unsigned k = 0; k < 4; k++) {
        const uint32_t w = (k < 2 ? p[0] : q[0]) >> (k & 1 ? 21 : 10);
        if (w & 0x300) {
            word_out(f, w, k < 2 ? m : l);
        }
    }
}

static void test_steps(void)
{
    static VsFile a, b;
    unsigned bad = 0, kinds = 0;
    for (unsigned n = 0; n < 20000; n++) {
        uint32_t t[8][4];
        Nv2aVshStep st[8];
        for (unsigned s = 0; s < 8; s++) {
            do {                                /* (a step it takes: every operand's file one there is) */
                t[s][0] = 0;
                for (unsigned i = 1; i < 4; i++) {
                    t[s][i] = rnd();
                }
                t[s][3] |= 1;
            } while (!hle_uber_prog(t[s], 1, cfg));
            t[s][3] = (t[s][3] & ~1u) | (s == 7);
            memset(&st[s], 0, sizeof(st[s]));
            HT_EQ_INT(nv2a_vsh_parse_step(&st[s], t[s]), NV2AVPR_SUCCESS);
        }
        memset(&a, 0, sizeof(a));
        for (unsigned i = 0; i < sizeof(a.v) / 4 + sizeof(a.c) / 4; i++) {      /* (v, then c) */
            (&a.v[0][0])[i] = (float)(int)(rnd() % 33u - 16u) * 0.5f;
        }
        for (unsigned i = 0; i < 13; i++) {
            a.o[i][3] = 1.0f;
        }
        a.r[12][3] = 1.0f;
        b = a;
        const unsigned ns = hle_uber_prog(&t[0][0], 8, cfg);
        HT_CHECK(ns);
        for (unsigned s = 0; s < 8; s++) {
            step_run(&a, &st[s]);
            kinds |= 1u << st[s].mac.opcode | 1u << st[s].ilu.opcode;
        }
        for (unsigned s = 0; s < ns; s++) {
            word_run(&b, cfg + HLE_UBER_STEPS_AT + s * HLE_UBER_STEP_WORDS);
        }
        bad += memcmp(&a, &b, sizeof(a)) != 0;
    }
    HT_EQ_INT(bad, 0);
    HT_EQ_U32(kinds, 0xFFFFFu);                 /* (every operation) */
}

static void test_keys(void)
{
    HleVshKey vk = { .in_mask = 0x19, .int_mask = 0x10, .cmp_mask = 0x8, .flat = 1, .spec_off = 1, .wbuf = 0,
                     .zfree = 1, .fog_table = 1, .w1_mask = 1 };
    HlePshKey pk;
    memset(&pk, 0, sizeof(pk));
    pk.rgb_in[0] = 0x08040000;
    pk.rgb_out[7] = 0xC0;
    pk.final_abcd = 0x11223344;
    pk.final_efg = 0x55667788;
    pk.count = 0x1101;
    pk.tex_modes = 1 | HLE_PSH_CKEY_BITS(0, 3, 1);
    pk.ckey[2] = 0xFF00FF00;
    pk.alpha_test = 1;
    pk.alpha_func = 4;
    pk.fog = 4;
    pk.fog_abs = 1;
    pk.out_bgra = 1;
    pk.specular = 1;
    pk.alpha_kill = 2;
    pk.vol = HLE_PSH_RECT | 1;
    hle_uber_keys(&vk, &pk, 7, cfg);
    HT_EQ_U32(cfg[0], 0x19);
    HT_EQ_U32(cfg[1], 0x10 | 0x8 << 16);
    HT_EQ_U32(cfg[2], 1);
    HT_EQ_U32(cfg[3], 0);
    HT_EQ_U32(cfg[4], HLE_UBER_V_FLAT | HLE_UBER_V_SPECOFF | HLE_UBER_V_ZFREE | 1u << 8);
    HT_EQ_U32(cfg[5], 7);
    const uint32_t *w = cfg + HLE_UBER_PIXEL_AT;
    HT_EQ_U32(w[0], 1 | 0x100 | 1 << 16);       /* one combiner, the MUX on the MSB, one stage */
    HT_EQ_U32(w[1], pk.tex_modes);
    HT_EQ_U32(w[10], 0xFF00FF00);
    HT_EQ_U32(w[5], 1 | 4 << 1 | 4 << 4 | 1 << 8 | 1 << 9 | 1 << 10 | 2 << 12 | (HLE_PSH_RECT | 1u) << 20);
    HT_EQ_U32(w[12], 0);
    HT_EQ_U32(w[13], 0);
    pk.dither = 2;
    hle_uber_keys(&vk, &pk, 7, cfg);
    HT_EQ_U32(w[13], 2);
    pk.dither = 0;
    HT_EQ_INT(hle_uber_fs_depth(&pk), HLE_UBER_Z);
    pk.wbuf = 1;
    HT_EQ_INT(hle_uber_fs_depth(&pk), HLE_UBER_WBUF);
    pk.wbuf = 0;
    pk.vol |= HLE_PSH_ZCUT;
    HT_EQ_INT(hle_uber_fs_depth(&pk), HLE_UBER_ZCUT);
    HT_CHECK(hle_uber_ps_ok(&pk));
    /* a 2D draw's form and word; a point sprite has none of it */
    HT_EQ_INT(hle_uber_fs_form(&pk), 0);
    pk.two_d = 1 | HLE_2D_MIX(1, 5);
    pk.sblend = 5;
    hle_uber_keys(&vk, &pk, 7, cfg);
    HT_EQ_U32(w[13], 5 << 8 | (1u | HLE_2D_MIX(1, 5)) << 16);
    HT_EQ_INT(hle_uber_fs_form(&pk), HLE_UBER_2D);
    HT_CHECK(hle_uber_ps_ok(&pk));
    pk.point_sprite = 1;
    HT_EQ_INT(hle_uber_fs_form(&pk), HLE_UBER_PSPRITE);
}

/* ---- the combiners: the key's own arithmetic (psh.c in_expr, out_expr, stage,
 * final_combiner) against what the pixel stage makes of the config's words */
typedef float Reg4[16][4];              /* the registers, NV2A's numbers: r, g, b, a */

static float lim(float x, float lo, float hi) { return x < lo ? lo : x > hi ? hi : x; }

static float key_in(const Reg4 g, unsigned in, unsigned c, bool final, float half)
{
    const unsigned n = in & 15;
    const float p = lim(g[n][in & 0x10 ? 3 : c == 3 ? 2 : c], 0.0f, 9.0f), x = g[n][in & 0x10 ? 3 : c == 3 ? 2 : c];
    const bool none = n == 0 || n == 6 || n == 7 || (n >= 14 && !final);
    const float v = none ? 0.0f : p, s = none ? 0.0f : x;
    switch (in >> 5 & 7) {
    case 0: return v;
    case 1: return 1.0f - lim(s, 0.0f, 1.0f);
    case 2: return 2.0f * v - 1.0f;
    case 3: return -2.0f * v + 1.0f;
    case 4: return v - half;
    case 5: return -v + half;
    case 6: return s;
    }
    return -s;
}

static float key_out(uint32_t o, float v, float half)
{
    static const float k_mul[8] = { 1, 1, 2, 2, 4, 1, 0.5f, 1 };
    const unsigned m = o >> 15 & 7;
    return lim((m == 1 || m == 3 ? v - half : v) * k_mul[m], -1.0f, 1.0f);
}

static void key_draw(const HlePshKey *k, Reg4 g, const float consts[18][4], float *out)
{
    const unsigned n = k->count & 0xFF;
    float half = 0.5f;
    for (unsigned s = 0; s < n; s++) {
        half = (k->count & 0x100) && ((k->rgb_out[s] | k->alpha_out[s]) & 0x4000) ? 128.0f / 255.0f : half;
    }
    for (unsigned s = 0; s < n; s++) {
        const uint32_t ro = k->rgb_out[s], ao = k->alpha_out[s];
        memcpy(g[1], consts[k->count & 0x1000 ? s : 0], 16);
        memcpy(g[2], consts[8 + (k->count & 0x10000 ? s : 0)], 16);
        float x[4][4], res[3][4];
        for (unsigned i = 0; i < 4; i++) {
            for (unsigned c = 0; c < 4; c++) {
                x[i][c] = key_in(g, (c == 3 ? k->alpha_in : k->rgb_in)[s] >> (24 - 8 * i) & 255, c, false, half);
            }
        }
        const float dab = x[0][0] * x[1][0] + x[0][1] * x[1][1] + x[0][2] * x[1][2];
        const float dcd = x[2][0] * x[3][0] + x[2][1] * x[3][1] + x[2][2] * x[3][2];
        const bool mx = k->count & 0x100 ? g[12][3] > 0.5f : (int)(g[12][3] * 255.0f) & 1;
        for (unsigned c = 0; c < 4; c++) {
            const uint32_t o = c == 3 ? ao : ro;
            const float ab = c < 3 && (ro & 0x2000) ? dab : x[0][c] * x[1][c];
            const float cd = c < 3 && (ro & 0x1000) ? dcd : x[2][c] * x[3][c];
            res[0][c] = key_out(o, ab, half);
            res[1][c] = key_out(o, cd, half);
            res[2][c] = key_out(o, o & 0x4000 ? (mx ? cd : ab) : ab + cd, half);
        }
        static const uint8_t k_at[3] = { 4, 0, 8 };
        for (unsigned c = 0; c < 5; c++) {
            for (unsigned i = 0; i < (c < 4 ? 3u : 2u); i++) {
                const unsigned d = (c == 3 ? ao : ro) >> k_at[i] & 15;
                if ((d == 4 || d == 5 || (d >= 8 && d < 14)) && (c < 4 || ro & (i ? 0x40000 : 0x80000))) {
                    g[d][c < 4 ? c : 3] = res[i][c < 4 ? c : 2];
                }
            }
        }
    }
    const uint32_t a = k->final_abcd, e = k->final_efg;
    if (!a && !e) {
        for (unsigned c = 0; c < 3; c++) {
            const float b = lim(g[12][c] + (k->specular ? g[5][c] : 0.0f), 0.0f, 1.0f);
            out[c] = g[3][c] * (1.0f - g[3][3]) + b * g[3][3];
        }
        out[3] = lim(g[12][3], 0.0f, 1.0f);
        return;
    }
    memcpy(g[1], consts[16], 16);
    memcpy(g[2], consts[17], 16);
    for (unsigned c = 0; c < 4; c++) {
        const float v = (e & 0x40 ? 1.0f - g[5][c] : g[5][c]) + (e & 0x20 ? 1.0f - g[12][c] : g[12][c]);
        g[15][c] = c == 3 ? 0.0f : lim(key_in(g, e >> 24, c, false, half), 0.0f, 1.0f) *
                                   lim(key_in(g, e >> 16 & 255, c, false, half), 0.0f, 1.0f);
        g[14][c] = c == 3 ? 0.0f : e & 0x80 ? lim(v, 0.0f, 1.0f) : v;
    }
    for (unsigned c = 0; c < 3; c++) {
        float x[4];
        for (unsigned i = 0; i < 4; i++) {
            x[i] = lim(key_in(g, a >> (24 - 8 * i) & 255, c, true, half), 0.0f, 1.0f);
        }
        out[c] = x[0] * x[1] + (1.0f - x[0]) * x[2] + x[3];
    }
    out[3] = lim(key_in(g, e >> 8 & 255, 3, true, half), 0.0f, 1.0f);
}

static float wf(uint32_t w)
{
    float f;
    memcpy(&f, &w, 4);
    return f;
}

/* (the text's inp: an input's colour and alpha from its eight words) */
static void words_in(const uint32_t *w, float g[13][4], float *x)
{
    for (unsigned c = 0; c < 4; c++) {
        const uint32_t *p = w + (c == 3 ? 4 : 0);
        HT_CHECK((p[3] & 15) < 13);
        const float v = g[p[3] & 15][p[3] & 16 ? 3 : c == 3 ? 2 : c], lo = wf(p[0]);
        x[c] = (v > lo ? v : lo) * wf(p[1]) + wf(p[2]);
    }
}

static void words_out(uint32_t d, float g[13][4], const float *v)
{
    HT_CHECK((d & 15) < 13 && (d >> 4 & 15) < 13);
    memcpy(g[d & 15], v, 12);
    g[d >> 4 & 15][3] = v[3];
}

/* (the text's main, from the combiners on) */
static void words_draw(const uint32_t *w, const uint32_t *cb, float g[13][4], const float consts[18][4], float *out)
{
    for (unsigned s = 0; s < (w[0] & 15); s++, cb += HLE_UBER_COMB_WORDS) {
        const uint32_t does = cb[36], to = cb[37];
        if (does & 1) {
            memcpy(g[0], consts[cb[38]], 16);
        }
        if (does & 2) {
            memcpy(g[1], consts[cb[39]], 16);
        }
        float x[4][4], ab[4], cd[4] = { 0 }, ms[4];
        for (unsigned i = 0; i < (does & 4 ? 4u : 2u); i++) {
            words_in(cb + 8 * i, g, x[i]);
        }
        const bool mx = w[0] & 0x100 ? g[9][3] > 0.5f : (int)(g[9][3] * 255.0f) & 1;
        for (unsigned c = 0; c < 4; c++) {
            ab[c] = c < 3 && (does & 8) ? x[0][0] * x[1][0] + x[0][1] * x[1][1] + x[0][2] * x[1][2] : x[0][c] * x[1][c];
            if (does & 4) {
                cd[c] = c < 3 && (does & 16) ? x[2][0] * x[3][0] + x[2][1] * x[3][1] + x[2][2] * x[3][2]
                                             : x[2][c] * x[3][c];
            }
            ms[c] = does & (c < 3 ? 32 : 64) ? (mx ? cd[c] : ab[c]) : ab[c] + cd[c];
            const float mul = wf(cb[c < 3 ? 32 : 33]), add = wf(cb[c < 3 ? 34 : 35]);
            ab[c] = lim(ab[c] * mul + add, -1.0f, 1.0f);
            cd[c] = lim(cd[c] * mul + add, -1.0f, 1.0f);
            ms[c] = lim(ms[c] * mul + add, -1.0f, 1.0f);
        }
        if (does & 128) {
            words_out(to, g, ab);
        }
        if (does & 256) {
            words_out(to >> 8, g, cd);
        }
        if (does & 512) {
            words_out(to >> 16, g, ms);
        }
        if (does & 1024) {
            g[to & 15][3] = ab[2];
        }
        if (does & 2048) {
            g[to >> 8 & 15][3] = cd[2];
        }
    }
    const uint32_t fin = w[7];
    cb = cfg + HLE_UBER_COMB_AT + 8 * HLE_UBER_COMB_WORDS;
    if (!fin) {
        for (unsigned c = 0; c < 3; c++) {
            const float b = lim(g[9][c] + (w[5] & 0x400 ? g[4][c] : 0.0f), 0.0f, 1.0f);
            out[c] = g[2][c] * (1.0f - g[2][3]) + b * g[2][3];
        }
        out[3] = lim(g[9][3], 0.0f, 1.0f);
        return;
    }
    if (fin & 2) {
        memcpy(g[0], consts[16], 16);
    }
    if (fin & 4) {
        memcpy(g[1], consts[17], 16);
    }
    float x[6][4];
    for (unsigned c = 0; c < 4 && (fin & 8); c++) {
        const float v = (fin & 32 ? 1.0f - g[4][c] : g[4][c]) + (fin & 64 ? 1.0f - g[9][c] : g[9][c]);
        g[11][c] = c == 3 ? 0.0f : fin & 128 ? lim(v, 0.0f, 1.0f) : v;
    }
    for (unsigned i = 0; i < 6; i++) {
        words_in(cb + 8 * i, g, x[i]);
        for (unsigned c = 0; c < 4; c++) {
            x[i][c] = lim(x[i][c], 0.0f, 1.0f);
        }
        for (unsigned c = 0; c < 4 && i == 1 && (fin & 16); c++) {
            g[12][c] = c == 3 ? 0.0f : x[0][c] * x[1][c];
        }
    }
    for (unsigned c = 0; c < 3; c++) {
        out[c] = x[2][c] * x[3][c] + (1.0f - x[2][c]) * x[4][c] + x[5][c];
    }
    out[3] = x[2][3];
}

static void test_combiners(void)
{
    static const uint8_t k_rg[11] = { 1, 2, 3, 4, 5, 8, 9, 10, 11, 12, 13 };  /* (uber.c RG_*, NV2A's numbers) */
    const HleVshKey vk = { .in_mask = 1 };
    unsigned off = 0;
    for (unsigned n = 0; n < 200000; n++) {
        HlePshKey k;
        memset(&k, 0, sizeof(k));
        for (unsigned s = 0; s < 8; s++) {
            k.rgb_in[s] = rnd();
            k.alpha_in[s] = rnd();
            k.rgb_out[s] = rnd() & 0xFFFFF & (rnd() & 1 ? ~0x4000u : ~0u);
            k.alpha_out[s] = rnd() & 0x3FFFF & (rnd() & 1 ? ~0x4000u : ~0u);
            for (unsigned i = 0; i < 4 && (n & 3); i++) {     /* (real ones: many zero inputs) */
                k.rgb_in[s] &= rnd() & 1 ? ~(0xFFu << 8 * i) : ~0u;
                k.alpha_in[s] &= rnd() & 1 ? ~(0xFFu << 8 * i) : ~0u;
            }
        }
        k.count = 1 + rnd() % 8 + (rnd() & 0x11100);
        k.final_abcd = n & 4 ? rnd() : 0;
        k.final_efg = n & 4 ? rnd() & 0xFFFFFFE0 : 0;
        k.specular = rnd() & 1;
        hle_uber_keys(&vk, &k, 1, cfg);
        float consts[18][4], a[4], b[4], g2[13][4];
        Reg4 g;
        memset(g, 0, sizeof(g));
        for (unsigned i = 0; i < 18; i++) {
            for (unsigned c = 0; c < 4; c++) {
                consts[i][c] = (float)(rnd() % 256) / 255.0f;
            }
        }
        for (unsigned i = 0; i < 11; i++) {
            for (unsigned c = 0; c < 4; c++) {
                g[k_rg[i]][c] = i == 2 ? (float)(rnd() % 256) / 255.0f : (float)(rnd() % 511) / 255.0f - 1.0f;
            }
        }
        for (unsigned i = 0; i < 13; i++) {
            for (unsigned c = 0; c < 4; c++) {
                g2[i][c] = i < 11 && i > 1 ? g[k_rg[i]][c] : 7.0f;      /* (never read before they are written) */
            }
        }
        key_draw(&k, g, consts, a);
        words_draw(cfg + HLE_UBER_PIXEL_AT, cfg + HLE_UBER_COMB_AT, g2, consts, b);
        for (unsigned c = 0; c < 4; c++) {
            off += !(a[c] - b[c] < 1e-3f && b[c] - a[c] < 1e-3f);
        }
    }
    HT_EQ_U32(off, 0);
}

static void test_gates(void)
{
    HleVshKey vk = { .in_mask = 1 };
    HT_CHECK(hle_uber_vs_ok(&vk, &k_prog[0][0], NSLOTS));
    HT_CHECK(!hle_uber_vs_ok(&vk, &k_prog[0][0], NSLOTS - 1));      /* no final slot */
    HT_CHECK(!hle_uber_vs_ok(&vk, NULL, 0));
    static uint32_t ff[4 * HLE_FFHW_SLOTS];
    ff[0] = HLE_FFHW_MAGIC;
    HT_CHECK(!hle_uber_vs_ok(&vk, ff, HLE_FFHW_SLOTS));             /* the fixed function's key */
    vk.zclamp = 1;
    g_hle_glsl_zclamp = true;
    HT_CHECK(!hle_uber_vs_ok(&vk, &k_prog[0][0], NSLOTS));
    g_hle_glsl_zclamp = false;
    HT_CHECK(hle_uber_vs_ok(&vk, &k_prog[0][0], NSLOTS));

    HlePshKey pk;
    memset(&pk, 0, sizeof(pk));
    pk.tex_modes = HLE_PST_PROJECT2D | HLE_PST_CUBEMAP << 5 | HLE_PST_CLIPPLANE << 10 | HLE_PST_PASSTHRU << 15;
    pk.count = 2;
    pk.vol = 1;
    pk.compare = 0xF00;
    pk.fog = 4;
    HT_CHECK(hle_uber_ps_ok(&pk));
    HlePshKey b = pk;
    b.tex_modes |= HLE_PST_BUMPENVMAP << 5;     /* (stage 1: a bump stage of theirs) */
    HT_CHECK(hle_uber_ps_ok(&b));
    b = pk;
    b.tex_modes = (pk.tex_modes & ~0x1Fu) | HLE_PST_BUMPENVMAP;     /* stage 0: not */
    HT_CHECK(!hle_uber_ps_ok(&b));
    b = pk;
    b.tex_modes = (pk.tex_modes & ~(0x1Fu << 10)) | (uint32_t)HLE_PST_DOT_ST << 10;  /* stage 2: theirs */
    HT_CHECK(hle_uber_ps_ok(&b) && hle_uber_fs_full(&b));
    b = pk;
    b.tex_modes = (pk.tex_modes & ~(0x1Fu << 5)) | (uint32_t)HLE_PST_DOT_ST << 5;    /* stage 1: not */
    HT_CHECK(!hle_uber_ps_ok(&b));
    HT_CHECK(!hle_uber_fs_full(&pk));
    b = pk;
    b.dot_map |= 1u << 16;                      /* a signed channel */
    HT_CHECK(hle_uber_ps_ok(&b));
    b = pk;
    b.shadow = 0x41;                            /* a shadow buffer on stage 0 */
    b.compare |= HLE_PSH_TKIND_BIT(2);
    HT_CHECK(hle_uber_ps_ok(&b));
    b.compare |= 0xFu << 25;                    /* borders of a colour Vulkan hasn't: drawn, black meanwhile */
    HT_CHECK(hle_uber_ps_ok(&b));
    b.compare |= HLE_PSH_EVEN | HLE_PSH_FINE;   /* a title's passes over its frame: the console's meanwhile */
    HT_CHECK(hle_uber_ps_ok(&b));
    b.compare |= 1u << 31;                      /* past the base's bits */
    HT_CHECK(!hle_uber_ps_ok(&b));
    b = pk;
    b.compare |= 1u << 24 | 1u << 20;           /* in YCbCr, stage 0's texture YUY2 (HLE_PSH_YUV) */
    HT_CHECK(hle_uber_ps_ok(&b));
    b = pk;
    b.vol |= HLE_PSH_RECT;
    HT_CHECK(hle_uber_ps_ok(&b));
    b.sblend = 1;
    HT_CHECK(!hle_uber_ps_ok(&b));
    b = pk;
    b.fbfetch = 1;
    HT_CHECK(!hle_uber_ps_ok(&b));
    b = pk;
    b.wbuf = 1;
    HT_CHECK(hle_uber_ps_ok(&b));
    b.wbuf = 2;
    HT_CHECK(!hle_uber_ps_ok(&b));
    b = pk;
    b.fog = 5;
    HT_CHECK(!hle_uber_ps_ok(&b));
    b = pk;
    b.point_sprite = 1;                         /* point sprites and two sides drawn too (#727) */
    HT_CHECK(hle_uber_ps_ok(&b));
    HT_CHECK(hle_uber_fs_form(&b) & 2u);
    b = pk;
    b.two_side = 1;
    HT_CHECK(hle_uber_ps_ok(&b));
}

/* A draw without colour gets an empty pixel stage of theirs where nothing drops a
 * pixel: never where the key's own text has something that does */
static void test_drops(void)
{
    static const uint8_t k_mode[] = { HLE_PST_NONE, HLE_PST_PROJECT2D, HLE_PST_PROJECT3D, HLE_PST_CUBEMAP,
                                      HLE_PST_PASSTHRU, HLE_PST_CLIPPLANE, HLE_PST_BUMPENVMAP,
                                      HLE_PST_DPNDNT_AR, HLE_PST_DOTPRODUCT };
    unsigned drops = 0, none = 0;
    for (unsigned n = 0; n < 4000; n++) {
        HlePshKey k;
        memset(&k, 0, sizeof(k));
        k.count = 1 + rnd() % 3;
        k.rgb_out[0] = k.alpha_out[0] = 0xC00;
        for (unsigned s = 0; s < 4; s++) {
            /* (as the interpreters take them: hle_uber_ps_ok) */
            const unsigned m = rnd() % 3 ? rnd() % 5 : rnd() % sizeof(k_mode);
            k.tex_modes |= (uint32_t)k_mode[s || m < 6 ? m : 1] << 5 * s;
            k.tex_modes |= rnd() % 4 ? 0 : HLE_PSH_CKEY_BITS(s, 1 + rnd() % 3, rnd() & 1);
        }
        k.alpha_kill = rnd() % 3 ? 0 : rnd() & 0xF;
        k.alpha_test = rnd() % 4 == 0;
        k.alpha_func = rnd() & 7;
        k.fog = rnd() % 5;
        k.two_d = rnd() % 4 == 0;
        if (!hle_uber_ps_ok(&k)) {
            continue;
        }
        unsigned unsup = 0;
        HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &unsup) > 0);
        if (k.two_d) {                  /* (its last word: dropped where its first place was) */
            char *d = strstr(buf, "  if (x.x) discard;\n");
            HT_CHECK(d);
            memset(d, ' ', strlen("  if (x.x) discard;"));
        }
        const bool own = strstr(buf, "discard") || strstr(buf, "gDead = true"), d = hle_uber_ps_drops(&k);
        HT_CHECK(d || !own);
        drops += d;
        none += !d;
    }
    HT_CHECK(drops > 500 && none > 500);
    HlePshKey k;
    memset(&k, 0, sizeof(k));
    k.count = 1;
    HT_CHECK(!hle_uber_ps_drops(&k));
    k.tex_modes = HLE_PST_PROJECT2D;
    k.alpha_kill = 2;                   /* (a stage without a texture) */
    HT_CHECK(!hle_uber_ps_drops(&k));
    k.alpha_kill = 1;
    HT_CHECK(hle_uber_ps_drops(&k));
    k.alpha_kill = 0;
    k.tex_modes |= HLE_PSH_CKEY_BITS(0, 2, 0);  /* (made transparent, not left out) */
    HT_CHECK(!hle_uber_ps_drops(&k));
    k.tex_modes |= HLE_PSH_CKEY_BITS(0, 3, 0);
    HT_CHECK(hle_uber_ps_drops(&k));
}

int main(void)
{
    HT_RUN(test_text);
    HT_RUN(test_prog);
    HT_RUN(test_steps);
    HT_RUN(test_keys);
    HT_RUN(test_combiners);
    HT_RUN(test_gates);
    HT_RUN(test_drops);
    HT_RUN(test_ff);
    return ht_failures ? 1 : 0;
}
