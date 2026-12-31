/*
 * xbased HLE GPU — interpreter shaders (uber.h). Pure.
 *
 * The vertex stage runs the program's steps (hle_uber_prog: each parsed on the
 * CPU once into words) on the same register files as vsh.c's text names them
 * (R0-R11, R12 = oPos, v0-v15, c[192], the outputs, A0), with the same
 * operations in plain floats (vsh.c's k_lib), the MAC and the ILU operation of
 * a step both read before either writes; then vsh.c's tail with the key's
 * switches read from the config. The pixel stage samples the four stages by
 * their mode and runs the eight combiners and the final one from the key's
 * words, as psh.c writes them out: the same arithmetic as their own shaders.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "hw/xbox/hle/shader/ff.h"
#include "hw/xbox/hle/shader/ffhw.h"
#include "hw/xbox/hle/shader/uber.h"
#include "subprojects/nv2a_vsh_cpu/src/nv2a_vsh_disassembler.h"

typedef struct Buf {
    char *p;
    size_t cap, len;
    bool overflow;
} Buf;

static __attribute__((format(printf, 2, 3))) void put(Buf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->p + b->len, b->cap > b->len ? b->cap - b->len : 0, fmt, ap);
    va_end(ap);
    if (n < 0 || b->len + (size_t)n >= b->cap) {
        b->overflow = true;
        b->len = b->cap;
        return;
    }
    b->len += (size_t)n;
}

/* ---- the program's steps ---------------------------------------------------------
 * A step, two uvec4 in the text: the MAC's word, its inputs a, b and c; the
 * ILU's word, its input, two words free. An operation's word: what it does
 * (MAC_*, or the ILU's number in k_ilu) and from bit 10 where it goes, two
 * places of 11 bits. All that can be told of a step here is told here: the
 * stage runs these for every vertex, and with each step's opcodes, files and
 * masks taken apart there 14,500 vertices took an Adreno 660 80 ms. */
enum { IN_C = 1, IN_A0 = 2, IN_V = 4, IN_SW = 8 };      /* an input: c[], by A0, v[] (else R[]), swizzled */
enum { OUT_R = 1 << 8, OUT_O = 2 << 8, OUT_ONE = 3 << 8 };   /* a place: R[], O[], oFog's or A0's one number */
enum { MAC_ON = 1, MAC_MUL = 2, MAC_ADD = 4, MAC_DOT = 8, MAC_W1 = 16, MAC_W0 = 32, MAC_OP = 64, MAC_B = 512 };

/* (index 4-11, swizzle 12-19 2 bits a component, negated 31); false: none there */
static bool in_word(const Nv2aVshInput *in, uint32_t *w)
{
    uint32_t sw = 0, ix = in->index & 255u, f = 0;
    for (unsigned i = 0; i < 4; i++) {
        sw |= (uint32_t)(in->swizzle[i] & 3u) << (2 * i);
    }
    switch (in->type) {
    case NV2ART_TEMPORARY:                      /* (R12: oPos) */
        ix = ix > 12 ? 11 : ix;
        break;
    case NV2ART_INPUT:
        f = IN_V;
        ix &= 15;
        break;
    case NV2ART_CONTEXT:
        f = in->is_relative ? IN_C | IN_A0 : IN_C;
        ix = in->is_relative ? ix : ix % 192;
        break;
    default:
        return false;
    }
    *w = f | (sw != 0xE4 ? IN_SW : 0u) | ix << 4 | sw << 12 | (in->is_negated ? 1u << 31 : 0u);
    return true;
}

/* (the mask x y z w = bits 0-3, the index 4-7; oFog: the component it takes,
 * the last one written, A0: index 1); 0: nowhere */
static uint32_t out_word(const Nv2aVshOutput *o)
{
    static const int8_t at[16] = { -1, -1, -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, -1, -1, -1 };   /* (the text's O_*) */
    const uint32_t wm = (uint32_t)o->writemask, ix = o->index & 15u;
    const uint32_t m = (wm >> 3 & 1u) | (wm >> 1 & 2u) | (wm << 1 & 4u) | (wm << 3 & 8u);
    if (o->type == NV2ART_ADDRESS) {
        return OUT_ONE | 1u << 4;
    }
    if (!m || (o->type != NV2ART_TEMPORARY && o->type != NV2ART_OUTPUT)) {
        return 0;
    }
    if (o->type == NV2ART_TEMPORARY) {
        return OUT_R | (ix == 12 ? 12u : ix % 12u) << 4 | m;
    }
    if (ix == 5) {
        return OUT_ONE | (m & 8u ? 3u : m & 4u ? 2u : m & 2u ? 1u : 0u);
    }
    return !ix ? OUT_R | 12u << 4 | m : at[ix] < 0 ? 0u : OUT_O | (uint32_t)at[ix] << 4 | m;
}

unsigned hle_uber_prog(const uint32_t *tokens, unsigned nslots, uint32_t *cfg)
{
    static const uint16_t k_mac[] = {
        [NV2AOP_MOV] = MAC_ON,
        [NV2AOP_MUL] = MAC_ON | MAC_B | MAC_MUL,
        [NV2AOP_ADD] = MAC_ON | MAC_ADD,
        [NV2AOP_MAD] = MAC_ON | MAC_B | MAC_MUL | MAC_ADD,
        [NV2AOP_DP3] = MAC_ON | MAC_B | MAC_DOT | MAC_W0,
        [NV2AOP_DPH] = MAC_ON | MAC_B | MAC_DOT | MAC_W1,
        [NV2AOP_DP4] = MAC_ON | MAC_B | MAC_DOT,
        [NV2AOP_DST] = MAC_ON | MAC_B | 1 * MAC_OP,
        [NV2AOP_MIN] = MAC_ON | MAC_B | 2 * MAC_OP,
        [NV2AOP_MAX] = MAC_ON | MAC_B | 3 * MAC_OP,
        [NV2AOP_SLT] = MAC_ON | MAC_B | 4 * MAC_OP,
        [NV2AOP_SGE] = MAC_ON | MAC_B | 5 * MAC_OP,
        [NV2AOP_ARL] = MAC_ON,
        [NV2AOP_LIT] = 0,
    };
    static const uint8_t k_ilu[] = {
        [NV2AOP_MOV] = 1, [NV2AOP_RCP] = 2, [NV2AOP_RCC] = 3, [NV2AOP_RSQ] = 4,
        [NV2AOP_EXP] = 5, [NV2AOP_LOG] = 6, [NV2AOP_LIT] = 7,
    };
    unsigned n = 0;
    for (unsigned s = 0; s < nslots && s < HLE_VSH_MAX_SLOTS; s++) {
        Nv2aVshStep st;
        memset(&st, 0, sizeof(st));
        if (nv2a_vsh_parse_step(&st, tokens + 4 * s) != NV2AVPR_SUCCESS) {
            return 0;
        }
        uint32_t *w = cfg + HLE_UBER_STEPS_AT + HLE_UBER_STEP_WORDS * n;
        memset(w, 0, HLE_UBER_STEP_WORDS * 4);
        const uint32_t mo = out_word(&st.mac.outputs[0]) << 10 | out_word(&st.mac.outputs[1]) << 21;
        const uint32_t io = out_word(&st.ilu.outputs[0]) << 10 | out_word(&st.ilu.outputs[1]) << 21;
        const uint32_t mk = mo ? k_mac[st.mac.opcode] : 0, ik = io ? k_ilu[st.ilu.opcode] : 0;
        if (mk) {
            w[0] = mk | mo;
            /* (an ADD's second: the parser's inputs[1], the c of the text's) */
            if (!in_word(&st.mac.inputs[0], &w[1]) || ((mk & MAC_B) && !in_word(&st.mac.inputs[1], &w[2])) ||
                ((mk & MAC_ADD) && !in_word(&st.mac.inputs[mk & MAC_B ? 2 : 1], &w[3]))) {
                return 0;
            }
        }
        if (ik) {
            w[4] = ik | io;
            if (!in_word(&st.ilu.inputs[0], &w[5])) {
                return 0;
            }
        }
        n += mk || ik || (st.is_final && !n);       /* (no steps: the fixed function's, uber.h) */
        if (st.is_final) {
            return n;
        }
    }
    return 0;
}

/* Stage s's texture read as the pixel stage's text takes it: the kind of image (fetch), 4 where there is one,
 * << 4 where its coordinates come from (the switch before it). Told apart here, not there: the Xbox Series X's
 * compiler took a chain of conditions on the mode wrong (a dependent read as a volume's, and Splinter Cell:
 * Pandora Tomorrow's glow grew until the picture was white). */
static uint32_t stage_read(const HlePshKey *k, unsigned s)
{
    enum { K2D = 4, RAW = 5, VOL = 6, CUBE = 7 };
    enum { ST, STR = 1 << 4, DIR = 2 << 4, ST_DIR = 3 << 4, DIR_2D = 4 << 4, BUMP = 5 << 4, DOT_ST = 6 << 4,
           DOT = 7 << 4, DOT_2D = 8 << 4, RFL = 9 << 4, RFL_2D = 10 << 4, DEP_AR = 11 << 4, DEP_GB = 12 << 4 };
    const bool other = HLE_PSH_TKIND(k, s), vol = (k->vol >> s) & 1;
    switch ((k->tex_modes >> (5 * s)) & 31u) {
    case HLE_PST_NONE:
    case HLE_PST_PASSTHRU:
    case HLE_PST_CLIPPLANE:
    case HLE_PST_DOTPRODUCT:
        return 0;
    case HLE_PST_PROJECT2D:
        return other ? CUBE | ST_DIR : vol ? VOL | ST : K2D | ST;
    case HLE_PST_PROJECT3D:
        return VOL | STR;
    case HLE_PST_CUBEMAP:
        return other ? RAW | DIR_2D : CUBE | DIR;
    case HLE_PST_BUMPENVMAP:
    case HLE_PST_BUMPENVMAP_LUM:
        return !s ? K2D | ST : vol ? VOL | BUMP : K2D | BUMP;
    case HLE_PST_DOT_ST:
        return K2D | DOT_ST;
    case HLE_PST_DOT_RFLCT_DIFF:
    case HLE_PST_DOT_STR_CUBE:
        return other ? RAW | DOT_2D : CUBE | DOT;
    case HLE_PST_DOT_RFLCT_SPEC:
    case HLE_PST_DOT_RFLCT_SPEC_CONST:
        return other ? RAW | RFL_2D : CUBE | RFL;
    case HLE_PST_DOT_STR_3D:
        return other ? K2D | DOT : VOL | DOT;
    case HLE_PST_DPNDNT_AR:
        return !s ? K2D | ST : RAW | DEP_AR;
    case HLE_PST_DPNDNT_GB:
        return !s ? K2D | ST : RAW | DEP_GB;
    default:
        return K2D | ST;
    }
}

/* The pixel stage's registers, by their places in its file: the NV2A's but the zero
 * one, then the final combiner's two (v1 + r0, whose place takes the results no
 * register keeps before it, and E F) */
enum { RG_C0, RG_C1, RG_FOG, RG_V0, RG_V1, RG_T0, RG_R0 = RG_T0 + 4, RG_R1, RG_NONE, RG_V1R0 = RG_NONE, RG_EF };
static const int8_t k_rg[16] = { -1, RG_C0, RG_C1, RG_FOG, RG_V0, RG_V1, -1, -1, RG_T0, RG_T0 + 1, RG_T0 + 2, RG_T0 + 3,
                                 RG_R0, RG_R1, RG_V1R0, RG_EF };

static uint32_t f2w(float f)
{
    uint32_t w;
    memcpy(&w, &f, 4);
    return w;
}

/* An input of a combiner (psh.c in_expr) as the pixel stage takes it: max(x, w0) * w1 + w2,
 * x its register's place (w3, bit 4: its alpha), for every mapping: the registers are never
 * over 1. The zero register: what the mapping makes of 0, and no register. True: always 0. */
static bool comb_in(uint32_t *w, unsigned in, bool final, float half)
{
    static const float k_map[8][3] = { { 0, 1, 0 }, { 0, -1, 1 }, { 0, 2, -1 }, { 0, -2, 1 },
                                       { 0, 1, 0 }, { 0, -1, 0 }, { -1, 1, 0 }, { -1, -1, 0 } };
    const unsigned m = in >> 5 & 7, n = in & 15;
    const int at = n < 14 || final ? k_rg[n] : -1;
    const float add = m == 4 ? -half : m == 5 ? half : k_map[m][2];
    w[0] = f2w(k_map[m][0]);
    w[1] = f2w(at < 0 ? 0.0f : k_map[m][1]);
    w[2] = f2w(add);
    w[3] = (uint32_t)(at < 0 ? RG_FOG : at) | (in & 0x10);
    return at < 0 && add == 0.0f;
}

/* A result's place: a register it may be written to, else none */
static uint32_t comb_out(unsigned n)
{
    n &= 15;
    return n == 4 || n == 5 || (n >= 8 && n < 14) ? (uint32_t)k_rg[n] : RG_NONE;
}

/* Combiner s's words (HLE_UBER_COMB_WORDS): its four inputs, colour and alpha of each; the
 * output mapping, what it multiplies by and adds; what it does (COMB_*), the results' places
 * (4 bits each: AB, CD and the sum, colour and alpha), its constants' */
enum { COMB_C0 = 1, COMB_C1 = 2, COMB_CD = 4, COMB_DOT_AB = 8, COMB_DOT_CD = 16, COMB_MUX = 32, COMB_MUX_A = 64,
       COMB_TO_AB = 128, COMB_TO_CD = 256, COMB_TO_SUM = 512, COMB_BLUE_AB = 1024, COMB_BLUE_CD = 2048 };
static void comb_words(const HlePshKey *k, unsigned s, float half, uint32_t *w)
{
    static const float k_out[8][2] = { { 1, 0 }, { 1, -1 }, { 2, 0 }, { 2, -2 }, { 4, 0 }, { 1, 0 }, { 0.5f, 0 }, { 1, 0 } };
    const uint32_t ro = k->rgb_out[s], ao = k->alpha_out[s];
    uint32_t does = 0;
    bool nul[2][4];
    for (unsigned i = 0; i < 4; i++) {
        nul[0][i] = comb_in(w + 8 * i, k->rgb_in[s] >> (24 - 8 * i) & 255, false, half);
        nul[1][i] = comb_in(w + 8 * i + 4, k->alpha_in[s] >> (24 - 8 * i) & 255, false, half);
        for (unsigned a = 3; a < 8; a += 4) {
            does |= (w[8 * i + a] & 15) == RG_C0 ? COMB_C0 : (w[8 * i + a] & 15) == RG_C1 ? COMB_C1 : 0;
        }
    }
    const float *mc = k_out[ro >> 15 & 7], *ma = k_out[ao >> 15 & 7];
    w[32] = f2w(mc[0]);
    w[33] = f2w(ma[0]);
    w[34] = f2w(mc[1] * half);
    w[35] = f2w(ma[1] * half);
    const uint32_t ab = comb_out(ro >> 4), cd = comb_out(ro), sum = comb_out(ro >> 8);
    const uint32_t aab = comb_out(ao >> 4), acd = comb_out(ao), asum = comb_out(ao >> 8);
    does |= (ro & 0x80000) && ab != RG_NONE ? COMB_BLUE_AB | COMB_TO_AB : 0;
    does |= (ro & 0x40000) && cd != RG_NONE ? COMB_BLUE_CD | COMB_TO_CD : 0;
    does |= (ab != RG_NONE || aab != RG_NONE ? COMB_TO_AB : 0) | (cd != RG_NONE || acd != RG_NONE ? COMB_TO_CD : 0) |
            (sum != RG_NONE || asum != RG_NONE ? COMB_TO_SUM : 0);
    does |= (ro & 0x2000 ? COMB_DOT_AB : 0) | (ro & 0x1000 ? COMB_DOT_CD : 0) | (ro & 0x4000 ? COMB_MUX : 0) |
            (ao & 0x4000 ? COMB_MUX_A : 0);
    if ((does & (COMB_TO_CD | COMB_MUX | COMB_MUX_A)) || !((nul[0][2] || nul[0][3]) && (nul[1][2] || nul[1][3]))) {
        does |= COMB_CD;
    }
    w[36] = does;
    w[37] = ab | aab << 4 | cd << 8 | acd << 12 | sum << 16 | asum << 20;
    w[38] = (k->count & 0x1000) ? s : 0;
    w[39] = 8 + ((k->count & 0x10000) ? s : 0);
}

/* The final combiner's (as comb_words): E, F, A with G as its alpha, B, C, D; 0 of its
 * switches: D3D's own, the fog over the colour */
enum { FIN_ON = 1, FIN_C0 = 2, FIN_C1 = 4, FIN_V1R0 = 8, FIN_EF = 16, FIN_V1_INV = 32, FIN_R0_INV = 64, FIN_CLAMP = 128 };
static uint32_t final_words(const HlePshKey *k, float half, uint32_t *w)
{
    const uint32_t a = k->final_abcd, e = k->final_efg;
    if (!a && !e) {
        return 0;
    }
    const uint8_t in[6] = { e >> 24, e >> 16 & 255, a >> 24, a >> 16 & 255, a >> 8 & 255, a & 255 };
    uint32_t does = FIN_ON | (e & 0x40 ? FIN_V1_INV : 0) | (e & 0x20 ? FIN_R0_INV : 0) | (e & 0x80 ? FIN_CLAMP : 0);
    for (unsigned i = 0; i < 6; i++) {
        comb_in(w + 8 * i, in[i], i >= 2, half);
        comb_in(w + 8 * i + 4, i == 2 ? e >> 8 & 255 : 0, true, half);
        for (unsigned j = 3; j < 8; j += 4) {
            const unsigned at = w[8 * i + j] & 15;
            does |= at == RG_C0 ? FIN_C0 : at == RG_C1 ? FIN_C1 : at == RG_V1R0 ? FIN_V1R0 : at == RG_EF ? FIN_EF : 0;
        }
    }
    return does;
}

void hle_uber_keys(const HleVshKey *vk, const HlePshKey *pk, uint32_t nsteps, uint32_t *cfg)
{
    memset(cfg, 0, HLE_UBER_STEPS_AT * 4);
    cfg[0] = vk->in_mask;
    cfg[1] = (uint32_t)vk->int_mask | (uint32_t)vk->cmp_mask << 16;
    cfg[2] = (uint32_t)vk->w1_mask;
    cfg[3] = 0;                         /* a point list's size: vk/draw.c sets it */
    cfg[4] = (vk->flat ? HLE_UBER_V_FLAT : 0u) | (vk->spec_off ? HLE_UBER_V_SPECOFF : 0u) |
             (vk->wbuf ? HLE_UBER_V_WBUF : 0u) | (vk->zfree ? HLE_UBER_V_ZFREE : 0u) |
             (uint32_t)vk->fog_table << 8;
    cfg[5] = nsteps;
    if (pk) {
        uint32_t *w = cfg + HLE_UBER_PIXEL_AT, *cb = cfg + HLE_UBER_COMB_AT;
        const unsigned n = pk->count & 0xFF ? (pk->count & 0xFF) < 8 ? pk->count & 0xFF : 8 : 0;
        unsigned stages = 0;
        /* (the bias's half: 0x80 / 0xFF where a MUX is on the MSB, psh.c) */
        float half = 0.5f;
        for (unsigned s = 0; s < n && (pk->count & 0x100); s++) {
            half = ((pk->rgb_out[s] | pk->alpha_out[s]) & 0x4000) ? 128.0f / 255.0f : half;
        }
        for (unsigned s = 0; s < n; s++) {
            comb_words(pk, s, half, cb + HLE_UBER_COMB_WORDS * s);
        }
        w[7] = final_words(pk, half, cb + HLE_UBER_COMB_WORDS * 8);
        for (unsigned s = 0; s < 4; s++) {
            w[8 + s] = pk->ckey[s];
            w[6] |= stage_read(pk, s) << (8 * s);
            stages = pk->tex_modes >> (5 * s) & 31 ? s + 1 : stages;
        }
        w[0] = n | (pk->count & 0x100) | stages << 16;
        w[1] = pk->tex_modes;
        w[2] = pk->dot_map;
        w[3] = pk->input_tex;
        w[4] = pk->compare;
        w[5] = (uint32_t)pk->alpha_test | (uint32_t)pk->alpha_func << 1 | (uint32_t)pk->fog << 4 |
               (uint32_t)pk->fog_abs << 8 | (uint32_t)pk->out_bgra << 9 | (uint32_t)pk->specular << 10 |
               (uint32_t)pk->flat << 11 | (uint32_t)pk->alpha_kill << 12 | (uint32_t)pk->two_side << 16 |
               (uint32_t)pk->vol << 20;
        w[12] = (uint32_t)pk->shadow | (uint32_t)pk->shadow_fmt << 8 | (uint32_t)pk->shadow_col << 16;
        w[13] = pk->dither | (uint32_t)pk->sblend << 8 | (uint32_t)pk->two_d << 16;   /* (psh.h HlePshKey) */
    }
}

/* ---- the vertex stage ------------------------------------------------------------ */

/* A word of the config. Its component is picked by comparisons: by an index
 * worked out in a loop Qualcomm's own compiler read the first turn's word at
 * every turn (each vertex attribute came out as the position). */
#define UB_CW_GLSL \
    "uint pick(uvec4 v, uint k) { return k == 0u ? v.x : k == 1u ? v.y : k == 2u ? v.z : v.w; }\n" \
    "uint cw(uint i) { return pick(u[i >> 2], i & 3u); }\n"

/* k / n rounded once (r the float nearest 1 / n), as a GPU's own fetch gives a byte
 * or a 16-bit number: by the product alone, an unpack function or, on a Radeon 890M,
 * an input read by an index, half the bytes came out a float step away. Halo 2 has
 * its bones' weights in bytes, and a second layer drawn by these shaders over a first
 * one drawn by the title's own failed the depth test here and there. */
#define UB_QUOT_GLSL \
    "vec4 quot(vec4 k, float n, float r) {\n" \
    "  precise vec4 q = k * r;\n" \
    "  precise vec4 e = fma(vec4(-n), q, k);\n" \
    "  precise vec4 o = fma(e, vec4(r), q);\n" \
    "  return o;\n" \
    "}\n" \
    "vec4 un8(vec4 k) { return quot(k, 255.0, uintBitsToFloat(0x3B808081u)); }\n"

static const char k_vs_head[] =
    "layout(set = 1, binding = 0, std140) uniform VshConst { vec4 c[192]; vec4 vcur[16]; };\n"
    "layout(set = %u, binding = 0, std140) uniform UberCfg { uvec4 u[%u]; };\n"
    "invariant gl_Position;\n"
    "layout(location = 0) out vec4 vDiffuse;\n"
    "layout(location = 1) out vec4 vSpecular;\n"
    "layout(location = 2) out vec4 vTex0;\n"
    "layout(location = 3) out vec4 vTex1;\n"
    "layout(location = 4) out vec4 vTex2;\n"
    "layout(location = 5) out vec4 vTex3;\n"
    "layout(location = 6) out float vFog;\n"
    "layout(location = 7) out vec4 vBack0;\n"
    "layout(location = 8) out vec4 vBack1;\n"
    "layout(location = 9) out float vW;\n"
    /* the colours again, flat: the pixel stage takes these under SHADEMODE FLAT */
    "layout(location = 18) flat out vec4 vDiffuseF;\n"
    "layout(location = 19) flat out vec4 vSpecularF;\n"
    "layout(location = 20) flat out vec4 vBack0F;\n"
    "layout(location = 21) flat out vec4 vBack1F;\n"
    HLE_SNAP_OUT_GLSL
    UB_CW_GLSL
    UB_QUOT_GLSL
    "%s"                                                /* VIN(i): attribute i (vs_head) */
    /* vsh.c's k_lib: the operations as the stand-ins do them */
    "%s"                                                /* mulz (ff.h) */
    HLE_NVDOT_GLSL
    "vec4 dst4(vec4 a, vec4 b) { return vec4(1.0, mulz(a, b).y, a.z, b.w); }\n"
    "vec4 rcp4(float x) { return vec4(x == 0.0 ? uintBitsToFloat(0x7F800000u) : 1.0 / x); }\n"
    "vec4 rcc4(float x) {\n"
    "  float r = 1.0 / x;\n"
    "  float m = clamp(abs(r), uintBitsToFloat(0x1F800000u), uintBitsToFloat(0x5F800000u));\n"
    "  return vec4((r < 0.0 || (r == 0.0 && floatBitsToUint(r) != 0u)) ? -m : m);\n"
    "}\n"
    "vec4 rsq4(float x) {\n"
    "  float a = abs(x);\n"
    "  return vec4(a == 0.0 ? uintBitsToFloat(0x7F800000u) : inversesqrt(a));\n"
    "}\n"
    "vec4 exp4(float x) {\n"
    "  float f = floor(x);\n"
    "  return vec4(exp2(f), x - f, exp2(x), 1.0);\n"
    "}\n"
    "vec4 log4(float x) {\n"
    "  float a = abs(x);\n"
    "  if (a == 0.0) return vec4(-uintBitsToFloat(0x7F800000u), 1.0,\n"
    "                            -uintBitsToFloat(0x7F800000u), 1.0);\n"
    "  float e = floor(log2(a));\n"
    "  return vec4(e, a / exp2(e), log2(a), 1.0);\n"
    "}\n"
    "vec4 lit4(vec4 s) {\n"
    "  float x = max(s.x, 0.0), y = max(s.y, 0.0);\n"
    "  float w = clamp(s.w, -127.9961, 127.9961);\n"
    "  return vec4(1.0, x, x > 0.0 ? exp2(w * log2(y)) : 0.0, 1.0);\n"
    "}\n"
    /* the registers: R12 is oPos; O the other outputs, V the inputs. No array over 256 bytes
     * (Mesa keeps a larger one in memory on an Adreno) nor all of them more than its 48 registers */
    "const int O_D0 = 0, O_D1 = 1, O_FOG = 2, O_PTS = 3, O_B0 = 4, O_B1 = 5, O_T0 = 6;\n"
    "vec4 R[13];\n"
    "vec4 O[10];\n"
    "vec4 V[16];\n"
    "uint gIn;\n"
    "int A0;\n"
    "bool fogw;\n"
    "vec4 rd(uint w) {\n"                          /* an input (uber.c in_word) */
    "  int i = int((w >> 4) & 255u);\n"
    "  vec4 v;\n"
    "  if ((w & 1u) != 0u) v = c[(w & 2u) != 0u ? clamp(A0 + i, 0, 191) : i];\n"
    /* (one not in the arrays: the register's current value) */
    "  else if ((w & 4u) != 0u) v = ((gIn >> uint(i)) & 1u) != 0u ? V[i] : vcur[i];\n"
    "  else v = R[i];\n"
    "  if ((w & 8u) != 0u) v = vec4(v[(w >> 12) & 3u], v[(w >> 14) & 3u], v[(w >> 16) & 3u], v[(w >> 18) & 3u]);\n"
    "  return (w >> 31) != 0u ? -v : v;\n"
    "}\n"
    "vec4 mac(uvec4 p) {\n"                        /* (k_mac) */
    "  vec4 a = rd(p.y), b = vec4(0.0);\n"
    "  if ((p.x & 512u) != 0u) b = rd(p.z);\n"
    "  if ((p.x & 8u) != 0u) {\n"
    "    if ((p.x & 48u) != 0u) a.w = (p.x & 16u) != 0u ? 1.0 : 0.0;\n"
    "    if ((p.x & 32u) != 0u) b.w = 0.0;\n"
    "    a = vec4(nvdot(a, b));\n"
    "  } else if ((p.x & 448u) != 0u) {\n"
    "    switch ((p.x >> 6) & 7u) {\n"
    "    case 1u: a = dst4(a, b); break;\n"
    "    case 2u: a = min(a, b); break;\n"
    "    case 3u: a = max(a, b); break;\n"
    "    case 4u: a = vec4(lessThan(a, b)); break;\n"
    "    case 5u: a = vec4(greaterThanEqual(a, b)); break;\n"
    "    }\n"
    "  } else {\n"
    "    if ((p.x & 2u) != 0u) a = mulz(a, b);\n"
    "    if ((p.x & 4u) != 0u) a += rd(p.w);\n"
    "  }\n"
    "  return a;\n"
    "}\n"
    "vec4 ilu(uvec4 p) {\n"                        /* (k_ilu) */
    "  vec4 a = rd(p.y);\n"
    "  switch (p.x & 7u) {\n"
    "  case 2u: a = rcp4(a.x); break;\n"
    "  case 3u: a = rcc4(a.x); break;\n"
    "  case 4u: a = rsq4(a.x); break;\n"
    "  case 5u: a = exp4(a.x); break;\n"
    "  case 6u: a = log4(a.x); break;\n"
    "  case 7u: a = lit4(a); break;\n"
    "  }\n"
    "  return a;\n"
    "}\n"
    /* a result into one of its places (uber.c out_word); A0 the floor of x a little over (an index
     * computed as a whole number lands on it). Each written component is picked on its own: mix()
     * with the bvec4 mask lost components on the Series X's D3D12 driver (a lamp's light without
     * its red) */
    "void wr(uint w, vec4 v) {\n"
    "  uint i = (w >> 4) & 15u, k = (w >> 8) & 3u;\n"
    "  if (k == 3u) {\n"
    "    if (i == 0u) { O[O_FOG].x = v[w & 3u]; fogw = true; }\n"
    "    else A0 = int(floor(v.x + " HLE_ARL_OVER "));\n"
    "  } else if (k == 1u) {\n"
    "    if ((w & 15u) != 15u) { vec4 o = R[i];\n"
    "      v = vec4((w & 1u) != 0u ? v.x : o.x, (w & 2u) != 0u ? v.y : o.y, (w & 4u) != 0u ? v.z : o.z, (w & 8u) != 0u ? v.w : o.w); }\n"
    "    R[i] = v;\n"
    "  } else {\n"
    "    if ((w & 15u) != 15u) { vec4 o = O[i];\n"
    "      v = vec4((w & 1u) != 0u ? v.x : o.x, (w & 2u) != 0u ? v.y : o.y, (w & 4u) != 0u ? v.z : o.z, (w & 8u) != 0u ? v.w : o.w); }\n"
    "    O[i] = v;\n"
    "  }\n"
    "}\n";

static const char k_vs_main[] =
    "void main() {\n"
    "  vSnap = vec2(0.0);\n"
    "  vKey = vec3(0.0);\n"
    "  uint inm = cw(0u), cmpm = cw(1u) >> 16, w1m = cw(2u) & 0xFFFFu;\n"
    "  uint fl = cw(4u);\n"
    "  gIn = inm & 0xFFFFu;\n"
    "  [[dont_unroll]] for (uint left = gIn; left != 0u; left &= left - 1u) {\n"
    "    int i = findLSB(left);\n"
    "    uint bit = 1u << uint(i);\n"
    "    vec4 a = VIN(i);\n"
    "    if ((cmpm & bit) != 0u) {\n"
    "      int p = int(a.x) | (int(a.y) << 16);\n"     /* packed 11:11:10 as two 16-bit halves */
    "      a = vec4(vec3(bitfieldExtract(p, 0, 11), bitfieldExtract(p, 11, 11), bitfieldExtract(p, 22, 10)) /\n"
    "               vec3(1023.0, 1023.0, 511.0), 1.0);\n"
    "    } else if ((w1m & bit) != 0u) a.w = 1.0;\n"
    "    if (((inm >> 16) & bit) != 0u) a = vec4(a.xy, 0.0, a.z);\n"   /* "3W" (vsh.h) */
    "    V[i] = a;\n"
    "  }\n"
    "  if (cw(5u) == 0u) {\n"                    /* (the fixed function reads V itself: rd) */
    "    [[dont_unroll]] for (int i = 0; i < 16; i++) if (((gIn >> uint(i)) & 1u) == 0u) V[i] = vcur[i];\n"
    "  }\n"
    "  for (int i = 0; i < 12; i++) R[i] = vec4(0.0);\n"
    "  R[12] = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "  for (int i = 0; i < 10; i++) O[i] = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "  O[O_PTS].x = float(cw(3u)) / 8.0;\n"            /* a point list's size register (vsh.h psize) */
    "  A0 = 0;\n"
    "  fogw = false;\n";

static const char k_vs_prog[] =
    "  uint ns = min(cw(5u), %uu);\n"
    "  [[dont_unroll]] for (uint s = 0u; s < ns; s++) {\n"
    "    uvec4 p = u[%uu + 2u * s], q = u[%uu + 2u * s];\n"
    "    vec4 m = vec4(0.0), l = vec4(0.0);\n"       /* (both read before either writes) */
    "    if (p.x != 0u) m = mac(p);\n"
    "    if (q.x != 0u) l = ilu(q);\n"
    "    if ((p.x & 0x000C0000u) != 0u) wr(p.x >> 10, m);\n"
    "    if ((p.x & 0x60000000u) != 0u) wr(p.x >> 21, m);\n"
    "    if ((q.x & 0x000C0000u) != 0u) wr(q.x >> 10, l);\n"
    "    if ((q.x & 0x60000000u) != 0u) wr(q.x >> 21, l);\n"
    "  }\n";

static const char k_vs_tail[] =
    "  vec4 oPos = R[12], oD0 = O[O_D0], oD1 = O[O_D1], oFog = O[O_FOG], oPts = O[O_PTS], oB0 = O[O_B0], oB1 = O[O_B1];\n"
    "  bool so = (fl & %uu) != 0u;\n"
    "  vDiffuse = clamp(oD0, 0.0, 1.0);\n"
    "  vSpecular = so ? vec4(0.0, 0.0, 0.0, 1.0) : clamp(oD1, 0.0, 1.0);\n"
    "  vBack0 = clamp(oB0, 0.0, 1.0);\n"
    "  vBack1 = so ? vec4(0.0, 0.0, 0.0, 1.0) : clamp(oB1, 0.0, 1.0);\n"
    "  vDiffuseF = vDiffuse; vSpecularF = vSpecular; vBack0F = vBack0; vBack1F = vBack1;\n"
    "  vTex0 = O[O_T0]; vTex1 = O[O_T0 + 1]; vTex2 = O[O_T0 + 2]; vTex3 = O[O_T0 + 3];\n"
    "  uint ft = (fl >> 8) & 255u;\n"
    "  vFog = fogw ? oFog.x : ft != 0u ? 0.0 : 1.0;\n"
    /* (the NV2A's 64-pixel point limit, vsh.c) */
    "  gl_PointSize = clamp(oPts.x, 1.0, 63.875) * float(max((pc.flags >> 16) & 255u, 1u)) * " HLE_POINT_AA_GLSL ";\n"
    "  float w = oPos.w;\n"
    "  if (w == 0.0) w = 1.0;\n"
    "  if (isinf(w)) w = w > 0.0 ? uintBitsToFloat(0x5F800000u) : uintBitsToFloat(0xDF800000u);\n"
    "  vec2 scr = oPos.xy;\n"
    "%s"
    "  vec2 ndc = scr * pc.vp + vec2(-1.0, 1.0);\n"
    "  if (pc.psc[18] == %uu) oPos.z = (oPos.z > 0.0 && oPos.z < 16777215.0 ? roundEven(oPos.z) : oPos.z) +\n"
    "                                   uintBitsToFloat(pc.psc[19]);\n"
    "%s"
    "  gl_Position = vec4(ndc * w, (fl & %uu) != 0u ? 0.0 : zC, w);\n"
    "%s%s"
    "  vW = w;\n"
    "}\n";


/* the outputs (vsh.c tail) */
static void vs_tail(Buf *b)
{
    put(b, k_vs_tail, HLE_UBER_V_SPECOFF,
        HLE_SUBPIXEL_GLSL("scr", "w") HLE_AA_CORNER_GLSL("scr") HLE_TEXEL_EDGE_GLSL("scr"),
        HLE_UBER_ZSNAP,
        g_hle_glsl_zinv ? HLE_ZNORM_GLSL("oPos.z", "zN") HLE_ZRANGE_GLSL("zN") HLE_ZCLIP_INV_GLSL("zN", "w", "zC")
                        : HLE_ZNORM_GLSL("oPos.z", "zN") HLE_ZRANGE_GLSL("zN") HLE_ZCLIP_GLSL("zN", "w", "zC"),
        HLE_UBER_V_ZFREE | HLE_UBER_V_WBUF,
        g_hle_glsl_fognan ? HLE_FOGNAN_VS_GLSL : "", g_hle_glsl_zw ? HLE_ZW_NUDGE_GLSL : "");
}

/* An attribute read from the arrays (uber.h pull) as the host's vertex fetch
 * gives it: missing components 0, 0, 1. It may lie off a word's edge (a 16-bit
 * attribute's place in a vertex, a stride of 6 or 3). */
static const char k_vs_pull[] =
    "layout(set = %u, binding = 1) uniform usamplerBuffer uArr;\n"
    "vec4 pull(int i) {\n"
    "  uint d = cw(%uu + uint(i)), ty = d & 7u, n = ((d >> 3) & 3u) + 1u;\n"
    "  uint a = (d >> 5) & 15u, b = a < 6u ? 10u + a : a - 5u;\n"        /* (hle_uber_place) */
    "  uint p = pick(pc.mvp[b >> 2], b & 3u), st = p & 127u;\n"
    "  st = st < 65u ? st * 4u : st < 97u ? st * 4u - 258u : st * 2u - 193u;\n"   /* (hle_uber_stride) */
    "  uint at = (p >> 7) * %uu + st * uint(gl_VertexIndex) + (d >> 9), o = (at >> 2) & 3u, sh = (at & 3u) * 8u;\n"
    /* (four words a read, a second one where the attribute lies over a texel's edge) */
    "  uvec4 x = texelFetch(uArr, int(at >> 4)), y = uvec4(0u);\n"
    "  if ((at & 15u) != 0u) y = texelFetch(uArr, int(at >> 4) + 1);\n"
    "  uvec4 r = x;\n"
    "  uint e = y.x;\n"
    "  if (o == 1u) { r = uvec4(x.yzw, y.x); e = y.y; }\n"
    "  if (o == 2u) { r = uvec4(x.zw, y.xy); e = y.z; }\n"
    "  if (o == 3u) { r = uvec4(x.w, y.xyz); e = y.w; }\n"
    "  if (sh != 0u) r = (r >> sh) | (uvec4(r.yzw, e) << (32u - sh));\n"
    "  vec4 v;\n"
    "  if (ty == 1u) v = uintBitsToFloat(r);\n"
    "  else if (ty < 4u) {\n"
    "    v = un8(vec4(r.x & 255u, (r.x >> 8) & 255u, (r.x >> 16) & 255u, r.x >> 24));\n"
    "    if (ty == 2u) v = v.zyxw;\n"
    "  } else if (ty < 6u) {\n"
    "    ivec2 lo = bitfieldExtract(ivec2(r.xy), 0, 16), hi = ivec2(r.xy) >> 16;\n"
    "    v = vec4(lo.x, hi.x, lo.y, hi.y);\n"
    "    if (ty == 4u) v = max(quot(v, 32767.0, uintBitsToFloat(0x38000100u)), -1.0);\n"
    "  } else v = vec4(r.x & 0xFFFFu, r.x >> 16, r.y & 0xFFFFu, r.y >> 16);\n"
    "  return vec4(v.x, n > 1u ? v.y : 0.0, n > 2u ? v.z : 0.0, n > 3u ? v.w : 1.0);\n"
    "}\n"
    "#define VIN(i) pull(i)\n";

/* from's places in b's text made to; false without room */
static bool reword(Buf *b, const char *from, const char *to)
{
    const size_t fl = strlen(from), tl = strlen(to);
    for (char *p = strstr(b->p, from); p; p = strstr(p + tl, from)) {
        if (b->len + tl - fl >= b->cap) {
            return false;
        }
        memmove(p + tl, p + fl, b->len - (size_t)(p - b->p) - fl + 1);
        memcpy(p, to, tl);
        b->len += tl - fl;
    }
    return true;
}

static void vs_head(Buf *b, unsigned set, unsigned pull)
{
    char in[4096];
    if (pull) {
        snprintf(in, sizeof(in), k_vs_pull, set, (unsigned)HLE_UBER_LAYOUT_AT, pull);
    } else {
        /* (HLE_UBER_BYTES_AT: which of them are bytes) */
        snprintf(in, sizeof(in), "layout(location = 0) in vec4 vin[16];\n"
                 "vec4 got(int i) {\n"
                 "  vec4 v = vin[i];\n"
                 "  return (uint(pc.mvp[%u][%u]) >> uint(i) & 1u) != 0u ? un8(roundEven(v * 255.0)) : v;\n"
                 "}\n"
                 "#define VIN(i) got(i)\n", HLE_UBER_BYTES_AT / 4, HLE_UBER_BYTES_AT % 4);
    }
    put(b, k_vs_head, set, (unsigned)(HLE_UBER_WORDS / 4), in, hle_mulz_glsl());
}

/* (pull) the push block's mvp as words, what the text reads of it as floats the
 * same: the arrays' places aren't floats a driver may flush */
static bool vs_words(Buf *b)
{
    return reword(b, "mat4 mvp;", "uvec4 mvp[4];") && reword(b, "pc.mvp[2]", "uintBitsToFloat(pc.mvp[2])") &&
           (!g_hle_glsl_zinv || reword(b, "pc.mvp[1]", "uintBitsToFloat(pc.mvp[1])")) &&
           reword(b, "pc.mvp[m >> 2]", "uintBitsToFloat(pc.mvp[m >> 2])");
}

/* ---- the fixed function's vertex stage (ffhw.h) -------------------------------------
 * ffhw.c's arithmetic, as its text has it, from the key in words 64 - 75 (HleFfhwKey's
 * bytes): skinning, the normal, texture coordinate generation and matrices, the
 * lights (one side, D3D's spot, the specular power through pow), the colours, the
 * fog coordinate, the point size, the screen position. */
static const char k_ff_lib[] =
    "const int CC = %d, CMV = %d, CIMV = %d, CTM = %d, CTG = %d, CVP = %d, CFP = %d, CEYE = %d;\n"
    "const int CAMB = %d, CEMI = %d, CPAR = %d, CPT = %d, CL = %d, LV = %d;\n"
    "const int LAMB = %d, LDIF = %d, LSPC = %d, LRNG = %d, LHALF = %d, LDIR = %d, LSPOT = %d, LPOS = %d, LATT = %d;\n"
    "uint kb(uint i) { return (cw(%uu + (i >> 2)) >> (8u * (i & 3u))) & 255u; }\n"
    "vec4 XF(vec4 v, int b) { return vec4(dot(v, c[b]), dot(v, c[b + 1]), dot(v, c[b + 2]), dot(v, c[b + 3])); }\n"
    "vec4 XFN(vec4 v, int b) {\n"
    "  return vec4(nvdot(v, c[b]), nvdot(v, c[b + 1]), nvdot(v, c[b + 2]), nvdot(v, c[b + 3]));\n"
    "}\n"
    /* ffhw.c src_rgb: the material's (the register holds it), the diffuse or the specular register */
    "vec3 srgb(uint s) { return s == 1u ? V[3].rgb : s == 2u ? V[4].rgb : vec3(1.0); }\n";

static const char k_ff_body[] =
    "  vec4 pos = V[0], n4 = vec4(V[2].xyz, 0.0), tPos;\n"
    "  vec3 tN;\n"
    "  uint sk = kb(4u);\n"
    "  if (sk == 0u || sk > 6u) {\n"          /* (ffhw.c skinning: k_skin's n 0 past 6 too) */
    "    tPos = XF(pos, CMV);\n"
    "    tN = XF(n4, CIMV).xyz;\n"
    "  } else {\n"                          /* 1 2G 2 2 3 3G 3 4G 4 (ffhw.c k_skin) */
    "    uint n = (sk + 3u) / 2u;\n"
    "    bool mw = (sk & 1u) != 0u;\n"
    "    tPos = vec4(0.0);\n"
    "    tN = vec3(0.0);\n"
    "    float wn = 1.0, wi;\n"
    "    for (uint i = 0u; i < n; i++) {\n"
    "      if (mw && i == n - 1u) wi = wn;\n"
    "      else { wi = V[1][i]; if (mw) wn -= wi; }\n"
    "      tPos += XF(pos, CMV + 4 * int(i)) * wi;\n"
    "      tN += XF(n4, CIMV + 4 * int(i)).xyz * wi;\n"
    "    }\n"
    "  }\n"
    "  if (kb(6u) != 0u) tN = normalize(tN);\n"
    /* ffhw.c texgen */
    "  for (int s = 0; s < 4; s++) {\n"
    "    vec4 t = V[9 + s];\n"
    "    for (int j = 0; j < 4; j++) {\n"
    "      uint g = kb(24u + uint(4 * s + j));\n"
    "      int pl = CTG + 4 * s + j;\n"
    "      if (g == 1u) t[j] = dot(c[pl], tPos);\n"
    "      else if (g == 2u) t[j] = dot(c[pl], pos);\n"
    "      else if (g == 3u && j < 2) { vec3 r = reflect(normalize(tPos.xyz), tN);\n"
    "        t[j] = r[j] / (2.0 * length(r + vec3(0.0, 0.0, 1.0))) + 0.5; }\n"
    "      else if (g == 4u && j < 3) t[j] = reflect(normalize(tPos.xyz), tN)[j];\n"
    "      else if (g == 5u && j < 3) t[j] = tN[j];\n"
    "    }\n"
    "    if (((kb(40u) >> uint(s)) & 1u) != 0u) t = XF(t, CTM + 4 * s);\n"
    "    O[O_T0 + s] = t;\n"
    "  }\n"
    /* ffhw.c lighting */
    "  uint lt = kb(5u);\n"
    "  vec4 fD0, fD1;\n"
    "  if (lt == 0u) {\n"
    "    fD0 = V[3]; fD1 = V[4];\n"
    "  } else {\n"
    "    uint s0 = kb(12u), s1 = kb(13u), s2 = kb(14u), s3 = kb(15u);\n"
    "    float a = s2 == 1u ? V[3].a : s2 == 2u ? V[4].a : c[CAMB].w;\n"
    "    fD0 = vec4((s1 == 0u ? c[CAMB].rgb : srgb(s1)) * c[CEMI].rgb + (s0 == 0u ? c[CAMB].rgb : srgb(s0)), a);\n"
    "    fD1 = vec4(0.0, 0.0, 0.0, V[4].a);\n"
    "    bool le = kb(7u) != 0u;\n"
    "    vec3 eyeV = le ? normalize(c[CEYE].xyz / c[CEYE].w - tPos.xyz / tPos.w) : vec3(0.0, 0.0, -1.0);\n"
    "    [[dont_unroll]] for (int li = 0; li < 8; li++) {\n"
    "      uint t = kb(16u + uint(li));\n"
    "      if (t == 0u) continue;\n"
    "      int L = CL + LV * li;\n"
    "      float att = 1.0, nl, nh;\n"
    "      bool lit = true;\n"
    "      if (t == 1u) {\n"
    "        vec3 Ld = normalize(c[L + LDIR].xyz);\n"
    "        nl = max(dot(tN, Ld), 0.0);\n"
    "        nh = le ? max(dot(tN, normalize(Ld + eyeV)), 0.0) : max(dot(tN, c[L + LHALF].xyz), 0.0);\n"
    "      } else {\n"
    "        vec3 VP = c[L + LPOS].xyz - tPos.xyz / tPos.w;\n"
    "        float d = length(VP);\n"
    "        lit = d <= c[L + LRNG].x;\n"
    "        VP = normalize(VP);\n"
    "        vec3 at = c[L + LATT].xyz;\n"
    "        att = 1.0 / (at.x + at.y * d + at.z * d * d);\n"
    "        nl = max(dot(tN, VP), 0.0);\n"
    "        nh = max(dot(tN, normalize(VP + eyeV)), 0.0);\n"
    "        if (t == 3u) {\n"                /* D3D's spot (ffhw.c) */
    "          vec4 sd = c[L + LSPOT];\n"
    "          float inv = 1.0 / length(sd.xyz), cphi = -inv * sd.w;\n"
    "          float sdv = dot(sd.xyz, VP), rho = inv * sdv;\n"
    "          if (rho <= cphi) att = 0.0;\n"
    "          else if (rho <= inv + cphi) att *= sdv + sd.w;\n"
    "        }\n"
    "      }\n"
    "      if (lit) {\n"
    "        float pf = nl == 0.0 || nh == 0.0 ? 0.0 : pow(nh, c[CPAR].x);\n"
    "        fD0.rgb += c[L + LAMB].rgb * att;\n"
    "        fD0.rgb += srgb(s2) * c[L + LDIF].rgb * (att * nl);\n"
    "        fD1.rgb += srgb(s3) * c[L + LSPC].rgb * (att * pf);\n"
    "      }\n"
    "    }\n"
    "  }\n"
    /* ffhw.c's colours after */
    "  vec4 fB0 = V[7], fB1 = V[8];\n"
    "  if (kb(10u) == 0u) {\n"
    "    fD1 = vec4(0.0, 0.0, 0.0, 1.0); fB1 = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "  } else {\n"
    "    if (kb(8u) == 0u) {\n"
    "      if (lt != 0u) fD0.rgb += fD1.rgb;\n"
    "      fD1 = V[4];\n"
    "    }\n"
    "    if (kb(9u) == 0u) { fD1.a = 1.0; fB1.a = 1.0; }\n"
    "  }\n"
    "  O[O_D0] = fD0; O[O_D1] = fD1; O[O_B0] = fB0; O[O_B1] = fB1;\n"
    /* ffhw.c's fog coordinate */
    "  uint fg = kb(11u);\n"
    "  fogw = fg != 0u;\n"
    "  if (fogw) {\n"
    "    uint m = fg - 1u;\n"
    "    vec3 fE = tPos.w != 0.0 && tPos.w != 1.0 ? tPos.xyz / tPos.w : tPos.xyz;\n"
    "    O[O_FOG].x = m == 0u ? clamp(V[4].a, 0.0, 1.0) : m == 1u ? length(fE) : m == 2u ? dot(c[CFP].xyz, fE) + c[CFP].w :\n"
    "             m == 3u ? abs(dot(c[CFP].xyz, fE) + c[CFP].w) : V[5].x;\n"
    "  }\n"
    "  if (kb(41u) != 0u) {\n"
    "    float de = length(tPos.xyz);\n"
    "    float pmin = min(c[CPT + 1].w, 63.875), pmax = min(c[CPT].w + pmin, 63.875);\n"
    "    O[O_PTS].x = clamp((inversesqrt(c[CPT].x + c[CPT].y * de + c[CPT].z * de * de) + c[CPT + 1].z) * c[CPT].w +\n"
    "                   c[CPT + 1].w, pmin, pmax);\n"
    "  } else {\n"
    "    O[O_PTS].x = max(c[CPAR].z, 1.0);\n"
    "  }\n"
    /* ffhw.c's screen position: DP4s rounded once, RCC and a multiply */
    "  vec4 sp = XFN(sk != 0u ? tPos : pos, CC);\n"
    "  float aw = clamp(abs(sp.w), 5.421011e-20, 1.8446744e19);\n"
    "  float sw = sp.w < 0.0 ? -aw : aw;\n"
    "  R[12] = vec4((mulz(sp.xyzz, rcc4(sp.w)) + c[CVP].xyzz).xyz, sw);\n";

/* The two in one text, by the config's step count (0: the fixed function's key):
 * a pipeline each was twice the pipelines to have ready, and what a driver
 * takes its time on is the pixel stage beside it. */
size_t hle_uber_vs_glsl(char *buf, size_t cap, unsigned set, unsigned pull)
{
    Buf b = { buf, cap, 0, false };
    put(&b, "#version 450\n#extension GL_EXT_control_flow_attributes : enable\n%s", hle_push_glsl());
    vs_head(&b, set, pull);
    put(&b, k_ff_lib, HLE_FFHW_C_COMPOSITE, HLE_FFHW_C_MODELVIEW, HLE_FFHW_C_INVMODELVIEW, HLE_FFHW_C_TEXMAT,
        HLE_FFHW_C_TEXGEN, HLE_FFHW_C_VPOFF, HLE_FFHW_C_FOGPLANE, HLE_FFHW_C_EYE, HLE_FFHW_C_AMBIENT,
        HLE_FFHW_C_EMISSION, HLE_FFHW_C_PARAMS, HLE_FFHW_C_POINT, HLE_FFHW_C_LIGHTS, HLE_FFHW_LIGHT_VEC4,
        HLE_FFHW_L_AMBIENT, HLE_FFHW_L_DIFFUSE, HLE_FFHW_L_SPECULAR, HLE_FFHW_L_RANGE, HLE_FFHW_L_HALF,
        HLE_FFHW_L_DIRECTION, HLE_FFHW_L_SPOT, HLE_FFHW_L_POSITION, HLE_FFHW_L_ATTENUATION,
        (unsigned)HLE_UBER_STEPS_AT);
    put(&b, "%s  if (cw(5u) == 0u) {\n%s  } else {\n", k_vs_main, k_ff_body);
    put(&b, k_vs_prog, (unsigned)HLE_VSH_MAX_SLOTS, (unsigned)HLE_UBER_STEPS_AT / 4, (unsigned)HLE_UBER_STEPS_AT / 4 + 1);
    /* a program writing no oFog: the fog its vertex finds left (vsh.c tail) */
    put(&b, "  if (!fogw) { int m = (fl & %uu) != 0u ? 0 : gl_VertexIndex %% 6; O[O_FOG].x = pc.mvp[m >> 2][m & 3]; "
        "fogw = true; }\n  }\n", HLE_UBER_V_MANY);
    vs_tail(&b);
    return b.overflow || (pull && !vs_words(&b)) ? 0 : b.len;
}

bool hle_uber_ff(const uint32_t *tokens, unsigned nslots, uint32_t *cfg)
{
    if (!hle_ffhw_is(tokens, nslots)) {
        return false;
    }
    memcpy(cfg + HLE_UBER_STEPS_AT, tokens, sizeof(HleFfhwKey));
    return true;
}

bool hle_uber_ff_ok(const HleVshKey *k, const uint32_t *tokens, unsigned nslots)
{
    return hle_ffhw_is(tokens, nslots) && !(k->zclamp && g_hle_glsl_zclamp);
}

/* ---- the pixel stage --------------------------------------------------------------
 * psh.c's arithmetic for the keys hle_uber_ps_ok takes: the colours as the
 * vertex stage gives them, the fog factor by its mode, the four stages by
 * their mode with their signed channels, the alpha kill and the colour key,
 * the combiners and the final one on a register file (psh.c reg: 0 zero, 1 C0,
 * 2 C1, 3 fog, 4 v0, 5 v1, 8 - 11 t0 - t3, 12 r0, 13 r1, the final combiner's
 * 14 v1 + r0 and 15 E F), the alpha test. */
/* what every form takes of the vertex stage, and what a 2D draw's does (ff.h HLE_SNAP_OUT_GLSL) */
#define FS_IN_GLSL \
    "layout(location = 0) in vec4 vDiffuse;\n" \
    "layout(location = 1) in vec4 vSpecular;\n" \
    "layout(location = 2) in vec4 vTex0i;\n" \
    "layout(location = 3) in vec4 vTex1i;\n" \
    "layout(location = 4) in vec4 vTex2i;\n" \
    "layout(location = 5) in vec4 vTex3i;\n" \
    "layout(location = 6) in float vFog;\n" \
    "layout(location = 18) flat in vec4 vDiffuseF;\n" \
    "layout(location = 19) flat in vec4 vSpecularF;\n" \
    "layout(location = 7) in vec4 vBack0;\n" \
    "layout(location = 8) in vec4 vBack1;\n" \
    "layout(location = 20) flat in vec4 vBack0F;\n" \
    "layout(location = 21) flat in vec4 vBack1F;\n"
#define FS_SNAP_IN_GLSL \
    "layout(location = 22) noperspective in vec2 vSnap;\n" \
    "layout(location = 23) noperspective in vec3 vKey;\n"
/* (ff.h g_hle_glsl_allin) all of it read, behind a test no draw's flags pass */
#define FS_ALLIN_GLSL \
    "  if (pc.flags == 0xFFFFFFFFu) {\n" \
    HLE_UBER_ALLIN_AT "vSpecular.x + vTex0i.x + vTex1i.x + vTex2i.x + vTex3i.x + vFog + vBack0.x + vBack1.x +\n" \
    "        vDiffuseF.x + vSpecularF.x + vBack0F.x + vBack1F.x + vW + vSnap.x + vKey.x == 0.0) discard;\n" \
    "  }\n"
static const char k_fs_head[] =
    "#extension GL_EXT_nonuniform_qualifier : require\n"
    "#extension GL_EXT_control_flow_attributes : enable\n"
    "#if UB_REGS\n"                                /* (ff.h g_hle_glsl_regs) */
    "#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require\n"
    "#define F float16_t\n#define F3 f16vec3\n#define F4 f16vec4\n"
    "#else\n"
    "#define F float\n#define F3 vec3\n#define F4 vec4\n"
    "#endif\n"
    "%s"
    "layout(set = %u, binding = 0, std140) uniform UberCfg { uvec4 u[%u]; uvec4 cb[%u]; };\n"
    "layout(set = 0, binding = 0) uniform texture2D uTex2D[];\n"
    "layout(set = 0, binding = 1) uniform sampler uSmp[];\n"
    "layout(set = 0, binding = 2) uniform textureCube uTexCube[];\n"
    "layout(set = 0, binding = 3) uniform texture3D uTex3D[];\n"
    FS_IN_GLSL
    "%s"
    "#if UB_ALLIN && !UB_2D\n" FS_SNAP_IN_GLSL "#endif\n"
    "layout(location = 0) out vec4 oColor;\n"
    HLE_DITHER_GLSL
    HLE_YUV_GLSL
    UB_CW_GLSL
    "F4 col(uint c) { return F4(unpackUnorm4x8(c).zyxw); }\n"
    HLE_NVPROJ_GLSL
    HLE_NVRECT_GLSL
    "#if UB_2D\n"
    HLE_2D1_GLSL
    "bool gQ;\n"                        /* the stage reads by its gX, gY */
    "#endif\n"
    "uint gVb;\n"                       /* the key's vol (HLE_PSH_RECT, HLE_PSH_RECT4) */
    /* psh.c rect_code: a linear texture kept to its own size */
    "vec2 rect(uint s, vec2 uv) {\n"
    "  if ((gVb & 0x20u) != 0u) {\n"
    "    uint r = floatBitsToUint(pc.scr[s]);\n"
    "    if (r != 0u)\n"
    "      uv = nvrectr(uv, r, (pc.flags & (256u << s)) != 0u ? 0.5 / float(pc.flags >> 24) : 0.5);\n"
    "  } else if ((gVb & 0x10u) != 0u) {\n"
    "    uint r = floatBitsToUint(pc.fog.w);\n"
    "    if (r != 0u && s == ((r >> 28 & 1u) | (r >> 30 & 2u)))\n"
    "      uv = nvrect(uv, (pc.flags & (256u << s)) != 0u ? 0.5 / float(pc.flags >> 24) : 0.5);\n"
    "  }\n"
    "  return uv;\n"
    "}\n"
    /* A stage's texture read, one place in the text for each kind of image: 0 a 2D
     * one as psh.c's samp reads it (a 2D draw's as its samp2d does), 1 a 2D one as
     * it comes, 2 a volume, 3 a cube map. psh.c's text has only the reads its key
     * needs; here each place the drivers found one was all of its reads again, the
     * filters and the 2D smoothing in it: 56 a call, five calls, 4 s of an RTX
     * 4080's compiler and 17 of the Xbox Series X's. samp's: the texel coordinates
     * of a linear texture, HLE_NEAREST_GLSL's nudge (nd), the convolution's taps
     * (sconv: j). The indices are the draw's: no nonuniformEXT, which AMD's
     * compilers make a loop of. */
    "vec4 fetch(uint s, uint kind, vec3 q, vec2 nd) {\n"
    "  uint tw = pc.tex[s], ti = tw & 0xFFFFu, si = (tw >> 16) & 0x0FFFu;\n"
    /* a border with a colour of its own (psh.c border_read): a 2D image's */
    "#if UB_BORDER\n"
    "  bool bd = (cw(12u) >> (25u + s) & 1u) != 0u;\n"
    "  vec4 e = vec4(0.0);\n"
    "#endif\n"
    "  if (kind == 2u) return texture(sampler3D(uTex3D[ti], uSmp[si]), q);\n"
    "  if (kind == 3u) {\n"
    "    if (q == vec3(0.0)) return vec4(0.0, 0.0, 0.0, 1.0);\n"
    "    return texture(samplerCube(uTexCube[ti], uSmp[si]), q);\n"
    "  }\n"
    "  uint cv = kind == 1u ? 0u : tw >> 29 & 3u, nt = cv == 0u ? 1u : cv == 1u ? 3u : 4u;\n"
    "  vec2 sz = vec2(textureSize(sampler2D(uTex2D[ti], uSmp[0]), 0)), dv = vec2(1.0), uv = q.xy;\n"
    "  if (kind == 0u) {\n"
    "    if ((pc.flags & (1u << s)) != 0u) dv = sz / ((pc.flags & (256u << s)) != 0u ? float(pc.flags >> 24) : 1.0);\n"
    "    uv = rect(s, uv) / dv;\n"
    "    if ((tw & 0x80000000u) != 0u) uv += nd * (1.0 / 256.0) / sz;\n"
    "  }\n"
    "  vec4 c = vec4(0.0);\n"
    "  [[dont_unroll]] for (uint j = 0u; j < nt; j++) {\n"
    "    vec2 o = vec2(0.0);\n"
    "    if (cv == 1u && j != 0u) o = vec2(j == 1u ? -1.0 : 1.0, 0.5);\n"
    "    if (cv >= 2u) o = vec2((j & 1u) != 0u ? 0.5 : -0.5, (j & 2u) != 0u ? 0.5 : -0.5);\n"
    "    o = uv + o / sz;\n"
    "    float w = cv == 0u ? 1.0 : cv == 1u && j == 0u ? 0.5 : 0.25;\n"
    "#if UB_2D && UB_BORDER\n"
    "    if (bd && gQ && gG) e += textureLod(sampler2D(uTex2D[ti], uSmp[si | %uu]), o, gL) * w;\n"
    "    if (bd && gQ && !gG) e += textureGrad(sampler2D(uTex2D[ti], uSmp[si | %uu]), o, gX / dv, gY / dv) * w;\n"
    "#endif\n"
    "#if UB_2D\n"
    "    if (gQ && gG) { c += textureLod(sampler2D(uTex2D[ti], uSmp[si]), o, gL) * w; continue; }\n"
    "    if (gQ) { c += textureGrad(sampler2D(uTex2D[ti], uSmp[si]), o, gX / dv, gY / dv) * w; continue; }\n"
    "#endif\n"
    "    c += texture(sampler2D(uTex2D[ti], uSmp[si]), o) * w;\n"
    "#if UB_BORDER\n"
    "    if (bd) e += texture(sampler2D(uTex2D[ti], uSmp[si | %uu]), o) * w;\n"
    "#endif\n"
    "  }\n"
    "#if UB_BORDER\n"
    "  if (bd) c += (e - c) * vec4(col(cw(16u + s)));\n"
    "#endif\n"
    "  return c;\n"
    "}\n"
    /* HLE_NEAREST_DIR_GLSL's, the stage's own */
    "vec2 ndir(uint s, vec4 t) {\n"
    HLE_NEAREST_WAY_GLSL
    "}\n"
    /* psh.c sfun: the signed channels converted, then filtered */
    "vec4 sgn4(vec4 c) {\n"
    "  vec4 v = floor(c * 255.0 + 0.5);\n"
    "  return max(mix(v, v - 256.0, greaterThanEqual(v, vec4(128.0))) / 127.0, -1.0);\n"
    "}\n"
    /* psh.c sbilod: a level's four texels signed, then blended (the stage's sampler, its
     * addressing with them), the next level's after them */
    "vec4 samps(uint s, vec2 uv, vec4 f, bvec4 m, bool pt) {\n"
    "  if (pt) return mix(f, sgn4(f), m);\n"
    "  uint ti = pc.tex[s] & 0xFFFFu, si = (pc.tex[s] >> 16) & 0x0FFFu;\n"
    "  uv = rect(s, uv);\n"
    "  if ((pc.flags & (1u << s)) != 0u)\n"
    "    uv /= vec2(textureSize(sampler2D(uTex2D[ti], uSmp[0]), 0)) / ((pc.flags & (256u << s)) != 0u ? float(pc.flags >> 24) : 1.0);\n"
    "  int nl = textureQueryLevels(sampler2D(uTex2D[ti], uSmp[si])), l0 = 0;\n"
    "  float lf = 0.0;\n"
    "  if (nl > 1) {\n"
    "    float lx = textureQueryLod(sampler2D(uTex2D[ti], uSmp[si]), uv).x;\n"
    "    l0 = min(int(floor(lx)), nl - 1);\n"
    "    lf = l0 + 1 < nl ? lx - float(l0) : 0.0;\n"
    "  }\n"
    "  vec4 v = vec4(0.0);\n"
    "  [[dont_unroll]] for (uint i = 0u; i < (lf > 0.0 ? 8u : 4u); i++) {\n"
    "    int l = l0 + int(i >> 2);\n"
    "    vec2 h = vec2(float(i & 1u), float((i >> 1) & 1u)), sz = vec2(textureSize(sampler2D(uTex2D[ti], uSmp[0]), l));\n"
    "    vec2 p = uv * sz - 0.5, b = floor(p), w = mix(1.0 - (p - b), p - b, h);\n"
    "    v += sgn4(textureLod(sampler2D(uTex2D[ti], uSmp[si]), (b + h + 0.5) / sz, float(l))) *\n"
    "         (w.x * w.y * (i < 4u ? 1.0 - lf : lf));\n"
    "  }\n"
    "  return mix(f, v, m);\n"
    "}\n"
    /* PSDotMapping of a texel to a vector (psh.c dmap; HILO_1 as the halves) */
    "vec3 dmap(uint m, vec4 c) {\n"
    "  if (m == 0u) return c.rgb;\n"
    "  if (m == 4u) { uvec4 i = uvec4(c * 255.0 + 0.5);\n"
    "    return vec3(float(i.a << 8 | i.r), float(i.g << 8 | i.b), 65535.0) / 65535.0; }\n"
    "  if (m == 3u) { vec3 v = floor(c.rgb * 255.0 + 0.5);\n"
    "    return mix(v, v - 256.0, greaterThanEqual(v, vec3(128.0))) / 127.0; }\n"
    "  if (m >= 4u) { vec2 h = c.rg * 2.0 - 1.0;\n"
    "    return vec3(h, sqrt(max(1.0 - dot(h, h), 0.0))); }\n"
    "  return c.rgb * 2.0 - 1.0;\n"
    "}\n"
    /* bytes as two's complement over 127 (bump offsets) */
    "vec2 sgn8(vec2 c) {\n"
    "  vec2 v = floor(c * 255.0 + 0.5);\n"
    "  return mix(v, v - 256.0, greaterThanEqual(v, vec2(128.0))) / 127.0;\n"
    "}\n"
    /* psh.c: the other kind of texture than a mode fetches (HLE_PSH_TKIND) */
    "vec2 cube2d(vec3 d) {\n"
    "  vec3 a = abs(d);\n"
    "  if (a.x > a.y && a.x > a.z) return vec2(d.x > 0.0 ? -d.z : d.z, d.y) / a.x;\n"
    "  if (a.y > a.x && a.y > a.z) return vec2(d.x, d.y > 0.0 ? -d.z : d.z) / a.y;\n"
    "  return vec2(d.z > 0.0 ? d.x : -d.x, d.y) / a.z;\n"
    "}\n"
    /* a shadow buffer (psh.c shadow_sample): the stored depth against r by the
     * function, the four results weighted; shw: the key's shadow | shadow_fmt << 8 |
     * shadow_col << 16 */
    "vec4 shsamp(uint s, vec4 tc, bool p3, uint shw) {\n"
    "  uint fn = (shw >> 4) & 7u, fmt = (shw >> (8u + 2u * s)) & 3u;\n"
    "  if (fn == 0u || fn == 7u) return vec4(fn != 0u ? 1.0 : 0.0);\n"
    "  uint ti = pc.tex[s] & 0xFFFFu, si = (pc.tex[s] >> 16) & 0x0FFFu;\n"
    "  vec3 pq = nvproj(tc);\n"
    "  vec2 uv = rect(s, pq.xy);\n"
    "  vec2 sz = vec2(textureSize(sampler2D(uTex2D[ti], uSmp[0]), 0));\n"
    "  if ((pc.flags & (1u << s)) != 0u)\n"
    "    uv /= sz / ((pc.flags & (256u << s)) != 0u ? float(pc.flags >> 24) : 1.0);\n"
    "  float m = fmt == 1u ? 16777215.0 : fmt == 2u ? 65535.0 : fmt == 3u ? 511.9375 : 1.0;\n"
    "  float r = p3 ? clamp(pq.z, 0.0, m) : 0.0;\n"
    "  vec4 d = textureGather(sampler2D(uTex2D[ti], uSmp[si]), uv) * m;\n"
    /* (a colour target holding D24S8 words: the depth its A, R and G bytes) */
    "  if (((shw >> (16u + s)) & 1u) != 0u)\n"
    "    d = floor(textureGather(sampler2D(uTex2D[ti], uSmp[si]), uv, 3) * 255.0 + 0.5) * 65536.0 +\n"
    "        floor(textureGather(sampler2D(uTex2D[ti], uSmp[si]), uv, 0) * 255.0 + 0.5) * 256.0 +\n"
    "        floor(textureGather(sampler2D(uTex2D[ti], uSmp[si]), uv, 1) * 255.0 + 0.5);\n"
    /* r at a 24 or 16-bit word's top, rounding only: just under it (psh.c
     * shadow_sample, #786); past that, beyond the range: the top itself */
    "  bool hi = (fmt == 1u || fmt == 2u) && r >= m && pq.z < m * 1.000003814697265625;\n"
    "  vec4 dd = hi ? d - m : d, rr = vec4(hi ? -0.5 : r);\n"
    "  vec4 q = vec4(fn == 1u ? lessThan(dd, rr) : fn == 2u ? equal(dd, rr) : fn == 3u ? lessThanEqual(dd, rr) :\n"
    "                fn == 4u ? greaterThan(dd, rr) : fn == 5u ? notEqual(dd, rr) : greaterThanEqual(dd, rr));\n"
    "  vec2 f = fract(uv * sz - 0.5);\n"
    "  return vec4(mix(mix(q.w, q.z, f.x), mix(q.x, q.y, f.x), f.y));\n"
    "}\n"
    "bool ckey(vec4 t, uint key, uint mask) {\n"
    "  uvec4 c = uvec4(clamp(t, 0.0, 1.0) * 255.0 + 0.5);\n"
    "  return (((c.a << 24) | (c.r << 16) | (c.g << 8) | c.b) & mask) == (key & mask);\n"
    "}\n"
    /* the registers (uber.c RG_*), read and written by the config's (uniform) places */
    "#if UB_REGS\n"
    "F4 rg[13];\n"
    "#define rC0 rg[0]\n#define rC1 rg[1]\n#define rFog rg[2]\n#define rV0 rg[3]\n#define rV1 rg[4]\n"
    "#define rT0 rg[5]\n#define rT1 rg[6]\n#define rT2 rg[7]\n#define rT3 rg[8]\n#define rR0 rg[9]\n"
    "#define rR1 rg[10]\n#define rVR rg[11]\n#define rEF rg[12]\n"
    "F4 grd(uint i) { return rg[i]; }\n"
    "void wr3(uint i, F3 v) { rg[i].rgb = v; }\n"
    "void wr1(uint i, F v) { rg[i].a = v; }\n"
    "#else\n"
    "F4 rC0, rC1, rFog, rV0, rV1, rT0, rT1, rT2, rT3, rR0, rR1, rVR, rEF;\n"
    "F4 grd(uint i) {\n"
    "  switch (i) {\n"
    "  case 0u: return rC0;\n"
    "  case 1u: return rC1;\n"
    "  case 2u: return rFog;\n"
    "  case 3u: return rV0;\n"
    "  case 4u: return rV1;\n"
    "  case 5u: return rT0;\n"
    "  case 6u: return rT1;\n"
    "  case 7u: return rT2;\n"
    "  case 8u: return rT3;\n"
    "  case 9u: return rR0;\n"
    "  case 10u: return rR1;\n"
    "  case 11u: return rVR;\n"
    "  }\n"
    "  return rEF;\n"
    "}\n"
    "void wr3(uint i, F3 v) {\n"
    "  switch (i) {\n"
    "  case 3u: rV0.rgb = v; break;\n"
    "  case 4u: rV1.rgb = v; break;\n"
    "  case 5u: rT0.rgb = v; break;\n"
    "  case 6u: rT1.rgb = v; break;\n"
    "  case 7u: rT2.rgb = v; break;\n"
    "  case 8u: rT3.rgb = v; break;\n"
    "  case 9u: rR0.rgb = v; break;\n"
    "  case 10u: rR1.rgb = v; break;\n"
    "  }\n"
    "}\n"
    "void wr1(uint i, F v) {\n"
    "  switch (i) {\n"
    "  case 3u: rV0.a = v; break;\n"
    "  case 4u: rV1.a = v; break;\n"
    "  case 5u: rT0.a = v; break;\n"
    "  case 6u: rT1.a = v; break;\n"
    "  case 7u: rT2.a = v; break;\n"
    "  case 8u: rT3.a = v; break;\n"
    "  case 9u: rR0.a = v; break;\n"
    "  case 10u: rR1.a = v; break;\n"
    "  }\n"
    "}\n"
    "#endif\n"
    "F4 tR0, tR1, tR2, tR3, tC0, tC1, tC2, tC3;\n"
    "F4 gT(uint i) { return i == 0u ? tC0 : i == 1u ? tC1 : i == 2u ? tC2 : tC3; }\n"
    "F4 gTR(uint i) { return i == 0u ? tR0 : i == 1u ? tR1 : i == 2u ? tR2 : tR3; }\n"
    /* a combiner's input, colour and alpha, from its words at cb[b] (comb_in) */
    "F4 inp(uint b) {\n"
    "  uvec4 p = cb[b], q = cb[b + 1u];\n"
    "  F4 g = grd(p.w & 15u), h = grd(q.w & 15u);\n"
    "  F4 x = F4((p.w & 16u) != 0u ? g.aaa : g.rgb, (q.w & 16u) != 0u ? h.a : h.b);\n"
    "  return max(x, F4(uintBitsToFloat(uvec4(p.xxx, q.x)))) * F4(uintBitsToFloat(uvec4(p.yyy, q.y))) +\n"
    "         F4(uintBitsToFloat(uvec4(p.zzz, q.z)));\n"
    "}\n"
    "F3 inp3(uint b) {\n"
    "  uvec4 p = cb[b];\n"
    "  F4 g = grd(p.w & 15u);\n"
    "  return max((p.w & 16u) != 0u ? g.aaa : g.rgb, F3(uintBitsToFloat(p.xxx))) * F3(uintBitsToFloat(p.yyy)) + F3(uintBitsToFloat(p.zzz));\n"
    "}\n"
    "void wr(uint d, F4 v) { wr3(d & 15u, v.rgb); wr1((d >> 4) & 15u, v.a); }\n"
    "F4 unit(F4 v) { return clamp(v, F4(0.0), F4(1.0)); }\n"
    "F3 unit(F3 v) { return clamp(v, F3(0.0), F3(1.0)); }\n";

static const char k_fs_start[] =
    "void main() {\n"
    "#if UB_ALLIN\n" FS_ALLIN_GLSL "#endif\n"
    "  uint cnt = cw(8u), tm = cw(9u), cmp = cw(12u), pf = cw(13u), vb = pf >> 20, shw = cw(20u);\n"
    "  uint dm = cw(10u), itx = cw(11u), tsg = dm >> 16;\n"
    "  gVb = vb;\n"
    "  bool fl = (pf & 0x800u) != 0u;\n"
    "  F4 v0 = F4(fl ? vDiffuseF : vDiffuse), v1 = F4(fl ? vSpecularF : vSpecular);\n"
    "  if ((pf & 0x10000u) != 0u && !gl_FrontFacing) {\n"
    "    v0 = F4(fl ? vBack0F : vBack0);\n"
    "    v1 = F4(fl ? vBack1F : vBack1);\n"
    "  }\n"
    "%s"
    /* the fog factor (psh.c: 0 none, 1 the vertex's, 2 EXP, 3 EXP2, 4 LINEAR, of the
     * signed distance or |distance| (fog_abs)) */
    "  uint fm = (pf >> 4) & 15u;\n"
    "  float fd = (pf & 0x100u) != 0u ? abs(vFog) : vFog;\n"
    "  float fogf = 1.0;\n"
    "  if (fm == 1u) fogf = isnan(vFog) ? 1.0 : clamp(vFog, 0.0, 1.0);\n"
    "  else if (fm == 2u) fogf = exp(-fd * pc.fog.z);\n"
    "  else if (fm == 3u) { float e = fd * pc.fog.z; fogf = exp(-e * e); }\n"
    "  else if (fm >= 4u) fogf = (pc.fog.y - fd) / (pc.fog.y - pc.fog.x);\n"
    "  if (fm >= 2u) fogf = NOFOG ? 1.0 : clamp(fogf, 0.0, 1.0);\n"
    /* the stages by their mode (psh.c: NONE, PROJECT2D, PROJECT3D, CUBEMAP, PASSTHRU,
     * CLIPPLANE; the full form: shadow buffers, BUMPENVMAP, BUMPENVMAP_LUM, the dot-product
     * and dependent stages, signed channels), each mode's coordinates and kind of read
     * (fetch), then the read, its alpha kill and colour key after it. A pixel is
     * discarded after the last stage: the others' derivatives need it till then.
     * A 2D draw's (ff.h HLE_2D_GLSL): all of it at the pixel's four places, the
     * combiners too, and what they give mixed */
    "  F4 outc = F4(0.0);\n"
    "  bool kill = false;\n"
    "#if UB_2D\n"
    "  quad2d();\n"
    "  vec2 sz = (gD - gC) / float((pc.flags >> 16) & 255u);\n"
    "  gBig = pc.tfactor != 0u && sz.x * sz.y > 76800.0;\n"
    "  vec4 c0 = vec4(0.0), c1 = vec4(0.0), c2 = vec4(0.0), c3 = vec4(0.0);\n"
    "  bvec4 x = bvec4(false);\n"
    "  [[dont_unroll]] for (uint pl = 0u; pl < 4u; pl++) {\n"
    "  if (((pl & 1u) != 0u && !gOn.x) || ((pl & 2u) != 0u && !gOn.y)) continue;\n"
    "  kill = false;\n"
    "#endif\n"
    "  uint sgm = 0u;\n"
    "  float dt1 = 0.0, dt2 = 0.0, dt3 = 0.0;\n"
    "  tC0 = tC1 = tC2 = tC3 = tR0 = tR1 = tR2 = tR3 = F4(0.0, 0.0, 0.0, 1.0);\n";

/* a stage (s) */
static const char k_fs_stage[] =
    "    uint m = (tm >> (5u * s)) & 31u;\n"
    "    vec4 tc = s == 0u ? vTex0i : s == 1u ? vTex1i : s == 2u ? vTex2i : vTex3i;\n"
    "    F4 t = F4(0.0, 0.0, 0.0, 1.0);\n"
    /* a point sprite's stage 3 reads the point's own coordinates (psh.c; this
     * form only for point lists: Dozen makes every stage before a pixel stage
     * reading them write them) */
    "#if UB_PSPRITE\n"
    "    if (s == 3u) tc = vec4(gl_PointCoord, 1.0, 1.0);\n"
    "#endif\n"
    "    bool tk = ((cmp >> (16u + s)) & 1u) != 0u, vol = ((vb >> s) & 1u) != 0u, sh = ((shw >> s) & 1u) != 0u;\n"
    "    bool shp = sh && (m == 1u || m == 2u);\n"
    /* the way into a quad of a point-sampled stage's coordinates (ff.h
     * HLE_TEX_NEAREST) */
    "    vec2 nd = ndir(s, tc);\n"
    /* (its read by the config's word: stage_read) */
    "    uint rd = (cw(14u) >> (8u * s)) & 255u;\n"
    "#if UB_2D\n"
    "    gQ = m == 1u && !vol && !tk && !sh;\n"
    "    if (gQ) flat2d(s, tc); else tc = unsnap(tc);\n"
    "    vec3 pj = nvproj(tc);\n"
    "    if (gQ) pj.xy = at2d(s, pl);\n"
    "#else\n"
    "    vec3 pj = nvproj(tc);\n"
    "#endif\n"
    "    vec3 q = vec3(pj.xy, 0.0);\n"
    "#if UB_FULL\n"
    "    uint ins = s == 3u ? (itx >> 20) & 3u : s == 2u ? (itx >> 16) & 1u : 0u;\n"
    "    F4 tin = gTR(ins);\n"
    /* (the dependent, the volume's and the cube map's coordinates by an if of
     * their own: as cases of the switch, or picked by ?:, Qualcomm's own
     * compiler lost the components that weren't q's already) */
    "    if (rd >> 4 >= 11u) q = vec3(rd >> 4 == 11u ? tin.ar : tin.gb, 0.0);\n"
    "    if (s != 0u && (m == 17u || (m >= 9u && m <= 14u) || m == 18u)) {\n"
    "      float dv = dot(tc.xyz, dmap((dm >> (4u * (max(s, 1u) - 1u))) & 7u, tin));\n"
    "      if (s == 1u) dt1 = dv; else if (s == 2u) dt2 = dv; else dt3 = dv;\n"
    "    }\n"
    "    if (s == 2u && m == 11u) {\n"
    "#if UB_PSPRITE\n"
    "      vec3 t3 = vec3(gl_PointCoord, 1.0);\n"
    "#else\n"
    "      vec3 t3 = vTex3i.xyz;\n"
    "#endif\n"
    "      dt3 = dot(t3, dmap((dm >> 8) & 7u, gTR((itx >> 20) & 3u)));\n"
    "    }\n"
    "#endif\n"
    "    if (m == 4u) t = F4(clamp(tc, 0.0, 1.0));\n"
    "    if (m == 17u) t = F4(0.0);\n"
    "    if (m == 5u) {\n"
    "      t = F4(0.0);\n"
    "      bvec4 ge = notEqual(uvec4(cmp >> (4u * s)) & uvec4(1u, 2u, 4u, 8u), uvec4(0u));\n"
    "      if (any(equal(ge, greaterThanEqual(tc, vec4(0.0))))) kill = true;\n"
    "    }\n"
    "#if UB_FULL\n"
    "    vec3 nv = vec3(dt1, dt2, dt3);\n"
    "#endif\n"
    "    if (rd >> 4 == 1u) q = pj;\n"
    "    if (rd >> 4 == 2u) q = tc.xyz;\n"
    "    switch (rd >> 4) {\n"
    "    case 3u: q = normalize(vec3(1.0, pj.y, -pj.x)); break;\n"
    "    case 4u: q = vec3(cube2d(tc.xyz), 0.0); break;\n"
    "#if UB_FULL\n"
    /* bump-env (stages 1 - 3): the input stage's (b, g) as signed bytes, or as the
     * texture unit gives them signed (psh.c bump_in), through the matrix; LUM's scale
     * by its r. (s, t) not divided by q: psh.c's offset texture */
    "    case 5u: {\n"
    "      uint mi = ((sgm >> ins) & 1u) != 0u ? (tsg >> (4u * ins)) & 12u : 0u;\n"
    "      vec2 bi = mi == 12u ? gT(ins).bg : sgn8(tin.bg);\n"
    "      uvec2 mt = s == 1u ? pc.bump.xy : s == 2u ? pc.bump.zw : pc.bump3;\n"
    "      q = vec3(tc.xy + mat2(unpackHalf2x16(mt.x), unpackHalf2x16(mt.y)) * bi, tc.z);\n"
    "      break; }\n"
    "    case 6u: q.xy = s == 2u ? nv.xy : nv.yz; break;\n"
    "    case 7u: q = nv; break;\n"
    "    case 8u: q = vec3(cube2d(nv), 0.0); break;\n"
    "    case 9u:\n"
    "    case 10u: {\n"
    "      vec3 e = vec3(vTex1i.w, vTex2i.w, UB_PSPRITE == 0 ? vTex3i.w : 1.0);\n"
    "      q = 2.0 * nv * dot(nv, e) / max(dot(nv, nv), 1e-8) - e;\n"
    "      if (rd >> 4 == 10u) q = vec3(cube2d(q), 0.0);\n"
    "      break; }\n"
    "#endif\n"
    "    }\n"
    "#if UB_FULL\n"
    "    if (shp) t = F4(shsamp(s, tc, m == 2u, shw)); else\n"
    "#endif\n"
    "    if ((rd & 4u) != 0u) t = F4(fetch(s, rd & 3u, q, nd));\n"
    "#if UB_FULL\n"
    "    if (m == 7u && s != 0u) {\n"
    "      vec2 l = unpackHalf2x16(pc.bumpl[max(s, 1u) - 1u]);\n"
    "      t.rgb *= F(clamp(l.x * tin.r + l.y, 0.0, 1.0));\n"
    "    }\n"
    "#endif\n"
    /* a signed stage (psh.c signed_stage): its texel as sampled kept (tr), the channels
     * the texture unit gives signed converted: flipped bytes centred on 0x80, a 2D
     * image gathered and filtered as signed, the others as sampled */
    "    F4 tr = t;\n"
    "#if UB_FULL\n"
    "    uint sg = (tsg >> (4u * s)) & 15u;\n"
    "    if (sg != 0u && m != 0u && m != 4u && m != 5u && m != 17u && !shp) {\n"
    "      sgm |= 1u << s;\n"
    "      bvec4 mk = bvec4((sg & 2u) != 0u, (sg & 4u) != 0u, (sg & 8u) != 0u, (sg & 1u) != 0u);\n"
    "      if (((itx >> s) & 1u) != 0u) {\n"
    "        tr = F4(mix(vec4(t), mod(floor(t * 255.0 + 0.5) + 128.0, 256.0) / 255.0, mk));\n"
    "        t = F4(mix(vec4(t), clamp((t * 255.0 - 128.0) / 127.0, -1.0, 1.0), mk));\n"
    "      } else if (m == 1u && !vol) {\n"
    "        t = F4(samps(s, pj.xy, t, mk, ((dm >> (12u + s)) & 1u) != 0u));\n"
    "      } else {\n"
    "        t = F4(mix(vec4(t), sgn4(t), mk));\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "    if (s == 0u) tR0 = tr; else if (s == 1u) tR1 = tr; else if (s == 2u) tR2 = tr; else tR3 = tr;\n"
    "    if (m != 0u && m != 4u && m != 5u && m != 17u) {\n"
    /* a YUY2 / UYVY texel back in YCbCr (psh.h HLE_PSH_YUV) */
    "      if (((cmp >> (20u + s)) & 1u) != 0u) t.rgb = F3(nvycc(t.rgb));\n"
    "      if (((pf >> (12u + s)) & 1u) != 0u && t.a == 0.0) kill = true;\n"
    "      uint ko = (tm >> (20u + 2u * s)) & 3u;\n"
    "      if (ko != 0u && ckey(t, cw(16u + s), ((tm >> (28u + s)) & 1u) != 0u ? 0x00FFFFFFu : 0xFFFFFFFFu)) {\n"
    "        if (ko == 1u) t.a = F(0.0); else if (ko == 2u) t = F4(0.0); else kill = true;\n"
    "      }\n"
    "    }\n"
    "    if (s == 0u) tC0 = t; else if (s == 1u) tC1 = t; else if (s == 2u) tC2 = t; else tC3 = t;\n"
    "  }\n";

static const char k_fs_rest[] =
    "#if !UB_2D\n"
    "  if (kill) discard;\n"
    "#endif\n"
    "  rFog = F4(col(pc.fog_color).rgb, F(fogf)); rV0 = v0; rV1 = v1;\n"
    "  rT0 = tC0; rT1 = tC1; rT2 = tC2; rT3 = tC3;\n"
    "  rR0 = F4(F3(0.0), tC0.a); rR1 = F4(0.0);\n"
    "  [[dont_unroll]] for (uint s = 0u, b = 0u; s < (cnt & 15u); s++, b += 10u) {\n"
    "    uvec4 f = cb[b + 9u];\n"                      /* (comb_words) */
    "    if ((f.x & 1u) != 0u) rC0 = col(pc.psc[f.z]);\n"
    "    if ((f.x & 2u) != 0u) rC1 = col(pc.psc[f.w]);\n"
    "    F4 A = inp(b), B = inp(b + 2u), ab = A * B, cd = F4(0.0);\n"
    "    if ((f.x & 8u) != 0u) ab.rgb = F3(dot(A.rgb, B.rgb));\n"
    "    F4 ms = ab;\n"
    "    if ((f.x & 4u) != 0u) {\n"
    "      A = inp(b + 4u); B = inp(b + 6u); cd = A * B;\n"
    "      if ((f.x & 16u) != 0u) cd.rgb = F3(dot(A.rgb, B.rgb));\n"
    "      ms = ab + cd;\n"
    "      if ((f.x & 96u) != 0u) {\n"
    "        float r0a = float(rR0.a);\n"
    "        bool mx = (cnt & 0x100u) != 0u ? r0a > 0.5 : (uint(r0a * 255.0) & 1u) == 1u;\n"
    "        F4 p = mx ? cd : ab;\n"
    "        if ((f.x & 32u) != 0u) ms.rgb = p.rgb;\n"
    "        if ((f.x & 64u) != 0u) ms.a = p.a;\n"
    "      }\n"
    "    }\n"
    "    F4 o = F4(uintBitsToFloat(cb[b + 8u])), lo = F4(-1.0), hi = F4(1.0);\n"
    "    if ((f.x & 128u) != 0u) { ab = clamp(ab * o.xxxy + o.zzzw, lo, hi); wr(f.y, ab); }\n"
    "    if ((f.x & 256u) != 0u) { cd = clamp(cd * o.xxxy + o.zzzw, lo, hi); wr(f.y >> 8, cd); }\n"
    "    if ((f.x & 512u) != 0u) wr(f.y >> 16, clamp(ms * o.xxxy + o.zzzw, lo, hi));\n"
    "    if ((f.x & 1024u) != 0u) wr1(f.y & 15u, ab.b);\n"
    "    if ((f.x & 2048u) != 0u) wr1((f.y >> 8) & 15u, cd.b);\n"
    "  }\n"
    "  uint fw = cw(15u);\n"                           /* (final_words) */
    "  if (fw == 0u) {\n"
    "    F3 b = (pf & 0x400u) != 0u ? rV1.rgb + rR0.rgb : rR0.rgb;\n"
    "    outc = F4(mix(rFog.rgb, unit(b), rFog.a), rR0.a);\n"
    "  } else {\n"
    "    if ((fw & 2u) != 0u) rC0 = col(pc.psc[16]);\n"
    "    if ((fw & 4u) != 0u) rC1 = col(pc.psc[17]);\n"
    "    if ((fw & 8u) != 0u) {\n"
    "      F3 v = ((fw & 32u) != 0u ? F3(1.0) - rV1.rgb : rV1.rgb) + ((fw & 64u) != 0u ? F3(1.0) - rR0.rgb : rR0.rgb);\n"
    "      rVR = F4((fw & 128u) != 0u ? unit(v) : v, F(0.0));\n"
    "    }\n"
    "    if ((fw & 16u) != 0u) rEF = F4(unit(inp3(80u)) * unit(inp3(82u)), F(0.0));\n"
    "    F4 A = unit(inp(84u));\n"
    "    F3 B = unit(inp3(86u)), C = unit(inp3(88u)), D = unit(inp3(90u));\n"
    "    outc = F4(A.rgb * B + (F3(1.0) - A.rgb) * C + D, A.a);\n"
    "  }\n"
    "  outc = unit(outc);\n"
    "  if (((cmp >> 24) & 1u) != 0u) outc.rgb = F3(clamp(nvrgb(outc.rgb), 0.0, 1.0));\n"
    /* the alpha test (psh.c k_cmp) */
    "  if ((pf & 1u) != 0u) {\n"
    "    uint af = (pf >> 1) & 7u;\n"
    "    float a = floor(outc.a * 255.0 + 0.5), r = floor(pc.alpha_ref * 255.0 + 0.5);\n"   /* bytes (psh.c) */
    "    bool ok = af == 1u ? a < r : af == 2u ? a == r : af == 3u ? a <= r : af == 4u ? a > r :\n"
    "              af == 5u ? a != r : af == 6u ? a >= r : af == 7u;\n"
    "    if (!ok) kill = true;\n"
    "  }\n"
    "#if UB_2D\n"
    "  if (pl == 0u) { c0 = c1 = c2 = c3 = vec4(outc); x = bvec4(kill); }\n"
    "  else if (pl == 1u) { c1 = vec4(outc); x.y = kill; }\n"
    "  else if (pl == 2u) { c2 = vec4(outc); x.z = kill; }\n"
    "  else { c3 = vec4(outc); x.w = kill; }\n"
    "  }\n"
    "  outc = F4(gOn.x || gOn.y ? mix2d(cw(21u) >> 16, c0, c1, c2, c3, x) : c0);\n"
    "  kill = x.x;\n"
    "#endif\n"
    "  if (kill) discard;\n"
    "  oColor = (pf & 0x200u) != 0u ? outc.bgra : outc;\n"
    "  uint dth = cw(21u) & 255u, sbl = cw(21u) >> 8 & 255u;\n"
    "  if (dth != 0u) oColor.rgb = nvdither(oColor.rgb, vec3(1.0 / 31.0, dth == 1u ? 1.0 / 63.0 : 1.0 / 31.0, 1.0 / 31.0));\n"
    /* one pass of a signed blend (psh.c: the positive part, 3, or the negative one's size, 4) */
    "  if (sbl >= 5u) {\n"
    HLE_FADE_GLSL("int(sbl)")
    "  } else if (sbl >= 3u) {\n"
    "    ivec4 sv = ivec4(floor(clamp(oColor, 0.0, 1.0) * 255.0 + 0.5));\n"
    "    sv -= 256 * (sv >> 7);\n"
    "    oColor = vec4(max(sbl == 3u ? sv : -sv, ivec4(0))) / 255.0;\n"
    "  }\n"
    "%s"
    "}\n";

size_t hle_uber_fs_glsl(char *buf, size_t cap, unsigned set, unsigned depth, unsigned form)
{
    const bool wb = depth == HLE_UBER_WBUF;
    Buf b = { buf, cap, 0, false };
    put(&b, "#version 450\n#define UB_FULL %u\n#define UB_PSPRITE %u\n#define UB_2D %u\n#define UB_REGS %u\n"
        "#define UB_ALLIN %u\n#define UB_BORDER %u\n#define NOFOG %s\n", form & 1u, form >> 1 & 1u, form >> 2 & 1u,
        g_hle_glsl_regs ? 1u : 0u, g_hle_glsl_allin ? 1u : 0u, g_hle_glsl_border ? 1u : 0u,
        g_hle_glsl_fognan ? HLE_FOGNAN_PS_GLSL : "isnan(fogf)");
    put(&b, k_fs_head, hle_push_glsl(), set, (unsigned)(HLE_UBER_COMB_AT / 4), (unsigned)((HLE_UBER_STEPS_AT - HLE_UBER_COMB_AT) / 4),
        wb || g_hle_glsl_allin ? HLE_WBUF_IN_GLSL : "", HLE_PSH_WHITE_AT, HLE_PSH_WHITE_AT, HLE_PSH_WHITE_AT);
    put(&b, k_fs_start, wb ? HLE_WBUF_CALC_GLSL : "");
    if (g_hle_glsl_stages && (form & HLE_UBER_FULL)) {
        for (unsigned s = 0; s < 4; s++) {
            put(&b, "  if (cnt >> 16 > %uu) {\n    const uint s = %uu;\n%s", s, s, k_fs_stage);
        }
    } else {
        put(&b, "  [[dont_unroll]] for (uint s = 0u; s < cnt >> 16; s++) {\n%s", k_fs_stage);
    }
    put(&b, k_fs_rest,
        wb ? HLE_WBUF_STORE_GLSL :
        depth == HLE_UBER_ZCUT ? "  { float zo = uintBitsToFloat(pc.psc[18]) + uintBitsToFloat(pc.psc[19]) *\n"
        "        max(abs(dFdx(gl_FragCoord.z)), abs(dFdy(gl_FragCoord.z))) * 16777215.0;\n"
        HLE_D24_CUT_GLSL("zo") "  }\n" : "");
    return b.overflow ? 0 : b.len;
}

size_t hle_uber_vs_empty(char *buf, size_t cap, const char *vs)
{
    const char *end = strstr(vs, "uint pick(");        /* (vs_head: the outputs before it) */
    Buf b = { buf, cap, 0, end == NULL };
    if (end) {
        put(&b, "%.*s", (int)(end - vs), vs);
        put(&b, "void main() {\n"
            "  gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
            "  gl_PointSize = 1.0;\n"
            "  vDiffuse = vSpecular = vTex0 = vTex1 = vTex2 = vTex3 = vBack0 = vBack1 = vec4(0.0);\n"
            "  vDiffuseF = vSpecularF = vBack0F = vBack1F = vec4(0.0);\n"
            "  vFog = vW = 0.0;\n"
            "  vSnap = vec2(0.0);\n"
            "  vKey = vec3(0.0);\n"
            "}\n");
    }
    return b.overflow ? 0 : b.len;
}

size_t hle_uber_fs_empty(char *buf, size_t cap)
{
    Buf b = { buf, cap, 0, false };
    put(&b, "#version 450\n%s" FS_IN_GLSL HLE_WBUF_IN_GLSL FS_SNAP_IN_GLSL
        "layout(location = 0) out vec4 oColor;\n"
        "void main() {\n" FS_ALLIN_GLSL "  oColor = vec4(1.0);\n}\n", hle_push_glsl());
    return b.overflow ? 0 : b.len;
}

unsigned hle_uber_fs_form(const HlePshKey *k)
{
    return (hle_uber_fs_full(k) ? HLE_UBER_FULL : 0u) | (k->point_sprite ? HLE_UBER_PSPRITE : k->two_d ? HLE_UBER_2D : 0u);
}

bool hle_uber_fs_full(const HlePshKey *k)
{
    if (HLE_PSH_TSIGN(k)) {
        return true;
    }
    for (unsigned s = 0; s < 4; s++) {
        const unsigned m = (k->tex_modes >> (5 * s)) & 0x1F;
        if (m >= HLE_PST_BUMPENVMAP ||
            (((k->shadow >> s) & 1) && (m == HLE_PST_PROJECT2D || m == HLE_PST_PROJECT3D))) {
            return true;
        }
    }
    return false;
}

bool hle_uber_ps_drops(const HlePshKey *k)
{
    if (k->alpha_test) {
        return true;
    }
    for (unsigned s = 0; s < 4; s++) {
        const unsigned m = (k->tex_modes >> (5 * s)) & 0x1F;
        if (m == HLE_PST_CLIPPLANE ||
            ((((k->alpha_kill >> s) & 1) || HLE_PSH_CKEY(k, s) == 3) && m != HLE_PST_NONE &&
             m != HLE_PST_PASSTHRU && m != HLE_PST_DOTPRODUCT)) {
            return true;
        }
    }
    return false;
}

unsigned hle_uber_fs_depth(const HlePshKey *k)
{
    return k->wbuf ? HLE_UBER_WBUF : (k->vol & HLE_PSH_ZCUT) ? HLE_UBER_ZCUT : HLE_UBER_Z;
}

/* ---- what the interpreters draw ----------------------------------------------- */

bool hle_uber_vs_ok(const HleVshKey *k, const uint32_t *tokens, unsigned nslots)
{
    if (!tokens || !nslots || hle_ffhw_is(tokens, nslots) || (k->zclamp && g_hle_glsl_zclamp)) {
        return false;                   /* (the fixed function's key: not theirs) */
    }
    unsigned fin = 0;
    while (fin < nslots && fin < HLE_VSH_MAX_SLOTS && !(tokens[4 * fin + 3] & 1)) {
        fin++;
    }
    return fin < nslots && fin < HLE_VSH_MAX_SLOTS;
}

bool hle_uber_ps_ok(const HlePshKey *k)
{
    /* psh.c's text past this subset: the target's pixel (the signed blending that
     * reads it too), debug views */
    /* (bits 20-24, HLE_PSH_YUV, are done here too; 25-28, a border's colour, for a 2D
     * image alone: a volume's and a cube map's are black meanwhile; 29 and 30, a title's
     * passes over its frame, as the console's meanwhile) */
    if (k->compare & ~0x7FFFFFFFu) {
        return false;
    }
    /* (a cylinder wrap's coordinates, psh.c nvcyl, are drawn without it: a moment's
     * seam at the wrap, where the draw left out was all of Yager's water) */
    if (k->fbfetch || k->sblend == 1 || k->sblend == 2 || k->wbuf > 1 || k->debug || k->fog > 4 ||
        (k->alpha_test && k->alpha_func >= 8)) {
        return false;
    }
    for (unsigned s = 0; s < 4; s++) {
        const unsigned m = (k->tex_modes >> (5 * s)) & 0x1F;
        /* (stage 0 fetches by its own coordinates alone; DOT_ST on stage 2 or 3,
         * as psh.c reads the dot before it) */
        if (m > HLE_PST_DOT_RFLCT_SPEC_CONST || (m >= HLE_PST_BUMPENVMAP && !s) ||
            (m == HLE_PST_DOT_ST && s < 2)) {
            return false;
        }
    }
    return true;
}
