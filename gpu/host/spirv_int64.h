// SPDX-License-Identifier: GPL-3.0-or-later
// 64-bit integers in SPIR-V as pairs of 32-bit ones (vulkan_adapt.c), for a driver whose shader
// compiler refuses OpCapability Int64 (Maleoon 920, driver 0xb910b669: "SPV01: Unsupported
// capability (11)").
//
// A 64-bit integer becomes a uvec2, low half first: the same eight bytes at the same alignment, so
// buffers, push constants and the layout decorations stay as they are. metal2vulkan's shaders use
// them for buffer addresses above all, and SPIR-V 1.5 makes a physical storage buffer pointer of a
// uvec2 by OpBitcast, with no 64-bit integer in between. Values keep their ids; what only moves a
// value (a load, a phi, a call) changes its type alone, and arithmetic is written out on the halves.
//
// What it does not know (vectors of 64-bit integers, 64-bit atomics, division) it does not touch:
// lower_int64_spirv returns NULL and says why.
#ifndef IDROID_SPIRV_INT64_H
#define IDROID_SPIRV_INT64_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct Lower64 {
    const uint32_t* in;
    size_t words;
    uint32_t bound;       // the module's own ids are below it
    uint32_t next;        // the next id free
    uint8_t* is_type;     // by id: a type
    uint8_t* is64;        // by id: the type is a 64-bit integer (1 unsigned, 2 signed)
    uint8_t* width;       // by id: the width of an integer type of 8, 16 or 32 bits
    uint32_t* type_of;    // by id: a value's type
    uint32_t* const_at;   // by id: where the OpConstant of a 64-bit value is in the module
    uint32_t* same;       // by id: the type that stands for this one (0: itself)
    uint32_t u32, boolean, pair, carry;  // uint, bool, uvec2, struct {uint, uint}
    uint32_t f32, two32;  // float and 2^32 in it
    struct { uint32_t value, id; } * pool;  // 32-bit constants made here
    size_t npool, cpool;
    uint32_t* out;
    size_t n, cap;
    int failed;           // out of memory
    const char* why;
} Lower64;

static void l64_word(Lower64* l, uint32_t w) {
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 4096;
        uint32_t* p = (uint32_t*)realloc(l->out, cap * 4);
        if (!p) { l->failed = 1; return; }
        l->out = p;
        l->cap = cap;
    }
    l->out[l->n++] = w;
}

static void l64_op(Lower64* l, uint32_t op, const uint32_t* args, uint32_t n) {
    l64_word(l, (n + 1) << 16 | op);
    for (uint32_t i = 0; i < n; i++) l64_word(l, args[i]);
}
#define L64_OP(l, op, ...)                                   \
    do {                                                     \
        const uint32_t args_[] = {__VA_ARGS__};              \
        l64_op(l, op, args_, sizeof args_ / sizeof *args_);  \
    } while (0)

// A 32-bit constant's id. Every one is asked for in the first pass too, before any is written.
static uint32_t l64_const(Lower64* l, uint32_t value) {
    for (size_t i = 0; i < l->npool; i++)
        if (l->pool[i].value == value) return l->pool[i].id;
    if (l->npool == l->cpool) {
        size_t cap = l->cpool ? l->cpool * 2 : 64;
        void* p = realloc(l->pool, cap * sizeof *l->pool);
        if (!p) { l->failed = 1; return 0; }
        l->pool = p;
        l->cpool = cap;
    }
    l->pool[l->npool].value = value;
    return l->pool[l->npool++].id = l->next++;
}

static int l64_wide(const Lower64* l, uint32_t id) {
    return id < l->bound && l->type_of[id] && l->is64[l->type_of[id]];
}
static uint32_t l64_type(const Lower64* l, uint32_t id) {
    return id < l->bound && l->same[id] ? l->same[id] : id;
}

// `op` on `a` and `b` (0: none) in a new id of type `type`.
static uint32_t l64_new(Lower64* l, uint32_t op, uint32_t type, uint32_t a, uint32_t b) {
    uint32_t id = l->next++;
    if (b) L64_OP(l, op, type, id, a, b);
    else L64_OP(l, op, type, id, a);
    return id;
}
static uint32_t l64_select(Lower64* l, uint32_t cond, uint32_t a, uint32_t b) {
    uint32_t id = l->next++;
    L64_OP(l, 169, l->u32, id, cond, a, b);
    return id;
}
// Half `h` of a value: 0 low, 1 high.
static uint32_t l64_half(Lower64* l, uint32_t id, uint32_t h) {
    if (l->const_at[id]) return l64_const(l, l->in[l->const_at[id] + 3 + h]);
    uint32_t r = l->next++;
    L64_OP(l, 81, l->u32, r, id, h);
    return r;
}
static void l64_pair(Lower64* l, uint32_t id, uint32_t lo, uint32_t hi) { L64_OP(l, 80, l->pair, id, lo, hi); }

// A scalar integer of 32 bits or fewer as a uint, sign-extended or not.
static uint32_t l64_to_u32(Lower64* l, uint32_t id, int sign) {
    uint32_t type = l64_type(l, l->type_of[id]);
    if (type == l->u32) return id;
    return l64_new(l, l->width[type] == 32 ? 124 : sign ? 114 : 113, l->u32, id, 0);
}

// OpTypeVoid to OpTypePipe, and the later OpType... (not OpTypeForwardPointer, which declares none).
static int l64_is_type_op(uint32_t op) {
    return (op >= 19 && op <= 38) || op == 322 || op == 327 || op == 4456 ||
           op == 4472 || op == 5341;
}

// The arithmetic of one instruction with a 64-bit value in it. 1: written; 0: copy it as it is; -1: not known.
static int l64_instruction(Lower64* l, const uint32_t* w, uint32_t n, uint32_t op) {
    const int typed = n >= 3 && w[1] < l->bound && l->is_type[w[1]];
    const uint32_t type = typed ? l64_type(l, w[1]) : 0, id = typed ? w[2] : 0;
    const int wide = typed && l->is64[w[1]];
    const uint32_t a = typed && n > 3 ? w[3] : 0, b = typed && n > 4 ? w[4] : 0;
    switch (op) {
        case 65: case 66: case 67: case 70: {  // access chains: an index's low half
            uint32_t args[64];
            int any = 0;
            for (uint32_t i = 4; i < n; i++) any |= l64_wide(l, w[i]);
            if (!any) return 0;
            if (n > 64) return -1;
            args[0] = type;
            for (uint32_t i = 2; i < n; i++) args[i - 1] = i >= 4 && l64_wide(l, w[i]) ? l64_half(l, w[i], 0) : w[i];
            l64_op(l, op, args, n - 1);
            return 1;
        }
        case 124:  // OpBitcast
            if (!wide && !l64_wide(l, a)) return 0;
            L64_OP(l, type == l64_type(l, l->type_of[a]) ? 83 : 124, type, id, a);
            return 1;
        case 117: case 120:  // OpConvertPtrToU, OpConvertUToPtr
            if (!wide && !l64_wide(l, a)) return 0;
            L64_OP(l, 124, type, id, a);
            return 1;
        case 113: case 114: {  // OpUConvert, OpSConvert
            const int from = l64_wide(l, a);
            if (!wide && !from) return 0;
            if (wide && from) {
                L64_OP(l, 83, type, id, a);
            } else if (wide) {
                if (!l->width[l->type_of[a]]) return -1;
                uint32_t lo = l64_to_u32(l, a, op == 114);
                l64_pair(l, id, lo, op == 114 ? l64_new(l, 195, l->u32, lo, l64_const(l, 31)) : l64_const(l, 0));
            } else {
                if (!l->width[w[1]]) return -1;
                uint32_t lo = l64_half(l, a, 0);
                L64_OP(l, type == l->u32 ? 83 : l->width[type] == 32 ? 124 : op, type, id, lo);
            }
            return 1;
        }
        case 111: case 112: {  // OpConvertSToF, OpConvertUToF
            if (!l64_wide(l, a)) return 0;
            if (type != l->f32) return -1;
            uint32_t lo = l64_half(l, a, 0), hi = l64_half(l, a, 1), below = 0;
            if (op == 111) {  // the magnitude: a small negative number's halves are large and cancel
                const uint32_t zero = l64_const(l, 0), one = l64_const(l, 1);
                const uint32_t m = l64_new(l, 195, l->u32, hi, l64_const(l, 31));
                below = l64_new(l, 171, l->boolean, m, zero);
                lo = l64_new(l, 130, l->u32, l64_new(l, 198, l->u32, lo, m), m);
                const uint32_t carry = l64_new(l, 167, l->boolean, below, l64_new(l, 170, l->boolean, lo, zero));
                hi = l64_new(l, 128, l->u32, l64_new(l, 198, l->u32, hi, m), l64_select(l, carry, one, zero));
            }
            hi = l64_new(l, 133, type, l64_new(l, 112, type, hi, 0), l->two32);
            lo = l64_new(l, 112, type, lo, 0);
            if (!below) {
                L64_OP(l, 129, type, id, hi, lo);
            } else {
                uint32_t size = l64_new(l, 129, type, hi, lo);
                L64_OP(l, 169, type, id, below, l64_new(l, 127, type, size, 0), size);
            }
            return 1;
        }
        case 197: case 198: case 199: case 200:  // or, xor, and, not: on the pair itself
            return 0;
        case 126: case 128: case 130: case 132: {  // OpSNegate, OpIAdd, OpISub, OpIMul
            if (!wide) return 0;
            const uint32_t zero = l64_const(l, 0), one = l64_const(l, 1);
            const uint32_t x = op == 126 ? 0 : a, y = op == 126 ? a : b;
            const uint32_t xl = x ? l64_half(l, x, 0) : zero, xh = x ? l64_half(l, x, 1) : zero;
            const uint32_t yl = l64_half(l, y, 0), yh = l64_half(l, y, 1);
            if (op == 132) {
                uint32_t full = l64_new(l, 151, l->carry, xl, yl), lo = l->next++, hi = l->next++;
                L64_OP(l, 81, l->u32, lo, full, 0);
                L64_OP(l, 81, l->u32, hi, full, 1);
                hi = l64_new(l, 128, l->u32, hi, l64_new(l, 132, l->u32, xl, yh));
                l64_pair(l, id, lo, l64_new(l, 128, l->u32, hi, l64_new(l, 132, l->u32, xh, yl)));
                return 1;
            }
            const uint32_t step = op == 128 ? 128 : 130;
            uint32_t lo = l64_new(l, step, l->u32, xl, yl);
            uint32_t over = l64_new(l, 176, l->boolean, step == 128 ? lo : xl, step == 128 ? xl : yl);
            uint32_t hi = l64_new(l, step, l->u32, xh, yh);
            l64_pair(l, id, lo, l64_new(l, step, l->u32, hi, l64_select(l, over, one, zero)));
            return 1;
        }
        case 194: case 195: case 196: {  // shifts: logical right, arithmetic right, left
            const int by64 = l64_wide(l, b);
            if (!wide && !by64) return 0;
            if (!by64 && !l->width[l->type_of[b]]) return -1;
            uint32_t s = by64 ? l64_half(l, b, 0) : l64_to_u32(l, b, 0);
            if (!wide) {
                L64_OP(l, op, type, id, a, s);
                return 1;
            }
            const uint32_t zero = l64_const(l, 0), one = l64_const(l, 1), c31 = l64_const(l, 31), c32 = l64_const(l, 32);
            const uint32_t lo = l64_half(l, a, 0), hi = l64_half(l, a, 1);
            const uint32_t big = l64_new(l, 174, l->boolean, s, c32), m = l64_new(l, 199, l->u32, s, c31);
            const uint32_t back = l64_new(l, 198, l->u32, m, c31);  // 31 - m
            if (op == 196) {
                uint32_t low = l64_new(l, 196, l->u32, lo, m);
                uint32_t over = l64_new(l, 194, l->u32, l64_new(l, 194, l->u32, lo, one), back);
                uint32_t high = l64_new(l, 197, l->u32, l64_new(l, 196, l->u32, hi, m), over);
                uint32_t rl = l64_select(l, big, zero, low);
                l64_pair(l, id, rl, l64_select(l, big, low, high));
            } else {
                uint32_t high = l64_new(l, op, l->u32, hi, m);
                uint32_t over = l64_new(l, 196, l->u32, l64_new(l, 196, l->u32, hi, one), back);
                uint32_t low = l64_new(l, 197, l->u32, l64_new(l, 194, l->u32, lo, m), over);
                uint32_t rl = l64_select(l, big, high, low);
                l64_pair(l, id, rl, l64_select(l, big, op == 194 ? zero : l64_new(l, 195, l->u32, hi, c31), high));
            }
            return 1;
        }
        case 170: case 171: {  // OpIEqual, OpINotEqual
            if (!l64_wide(l, a)) return 0;
            uint32_t lo = l64_new(l, op, l->boolean, l64_half(l, a, 0), l64_half(l, b, 0));
            uint32_t hi = l64_new(l, op, l->boolean, l64_half(l, a, 1), l64_half(l, b, 1));
            L64_OP(l, op == 170 ? 167 : 166, type, id, lo, hi);  // OpLogicalAnd, OpLogicalOr
            return 1;
        }
        case 172: case 173: case 174: case 175: case 176: case 177: case 178: case 179: {
            // UGreaterThan, SGreaterThan, UGreaterThanEqual, SGreaterThanEqual, and the same of Less
            if (!l64_wide(l, a)) return 0;
            const int less = op >= 176, sign = op & 1;
            const uint32_t strict = (less ? 176 : 172) + sign, low = less ? (op >= 178 ? 178 : 176) : (op >= 174 ? 174 : 172);
            const uint32_t ah = l64_half(l, a, 1), bh = l64_half(l, b, 1);
            uint32_t past = l64_new(l, strict, l->boolean, ah, bh);
            uint32_t level = l64_new(l, 170, l->boolean, ah, bh);
            uint32_t lo = l64_new(l, low, l->boolean, l64_half(l, a, 0), l64_half(l, b, 0));
            L64_OP(l, 166, type, id, past, l64_new(l, 167, l->boolean, level, lo));
            return 1;
        }
        case 169: {  // OpSelect: by half, as a scalar condition choosing a vector is SPIR-V 1.4's
            if (!wide) return 0;
            const uint32_t c = w[5];
            uint32_t lo = l64_select(l, a, l64_half(l, b, 0), l64_half(l, c, 0));
            l64_pair(l, id, lo, l64_select(l, a, l64_half(l, b, 1), l64_half(l, c, 1)));
            return 1;
        }
        case 1: case 54: case 55: case 57: case 61: case 81: case 83: case 245:
            return 0;  // undef, function, parameter, call, load, extract, copy, phi: the type alone
        case 251:
            return l64_wide(l, w[1]) ? -1 : 0;  // OpSwitch: its literals are as wide as its selector
        default:
            if (wide) return -1;
            if (op >= 109 && op <= 215)
                for (uint32_t i = 3; typed && i < n; i++)
                    if (l64_wide(l, w[i])) return -1;
            return 0;
    }
}

// The module with its 64-bit integers as pairs of 32-bit ones: a new allocation of `*out_words` words.
// NULL with `*why` NULL: it has none (or is no SPIR-V); with `*why` set, it has some this does not know.
static uint32_t* lower_int64_spirv(const uint32_t* in, size_t words, size_t* out_words, const char** why) {
    *why = NULL;
    if (!in || words < 5 || in[0] != 0x07230203u || in[3] == 0 || in[3] > (1u << 24)) return NULL;
    int has = 0;
    for (size_t i = 5; i < words && (in[i] & 0xffff) == 17 && in[i] >> 16 == 2; i += 2) has |= in[i + 1] == 11;
    if (!has) return NULL;
    Lower64 l;
    memset(&l, 0, sizeof l);
    l.in = in;
    l.words = words;
    l.bound = l.next = in[3];
    l.is_type = (uint8_t*)calloc(l.bound, 1);
    l.is64 = (uint8_t*)calloc(l.bound, 1);
    l.width = (uint8_t*)calloc(l.bound, 1);
    l.type_of = (uint32_t*)calloc(l.bound, 4);
    l.const_at = (uint32_t*)calloc(l.bound, 4);
    l.same = (uint32_t*)calloc(l.bound, 4);
    if (!l.is_type || !l.is64 || !l.width || !l.type_of || !l.const_at || !l.same) goto fail;
    // First pass: the types, each value's type, and the halves of the constants.
    for (uint32_t c = 0; c < 2; c++) l64_const(&l, c);
    l64_const(&l, 31);
    l64_const(&l, 32);
    int multiplies = 0, to_float = 0;
    for (size_t i = 5; i < words;) {
        const uint32_t *w = in + i, n = w[0] >> 16, op = w[0] & 0xffff;
        if (!n || i + n > words) { l.why = "a broken module"; goto fail; }
        if (op == 17 && w[1] == 12) { l.why = "64-bit atomics"; goto fail; }
        if (l64_is_type_op(op) && n >= 2) {
            if (w[1] >= l.bound) { l.why = "a broken module"; goto fail; }
            l.is_type[w[1]] = 1;
            if (op == 20) l.boolean = w[1];
            if (op == 21 && n == 4 && w[2] == 64) l.is64[w[1]] = w[3] ? 2 : 1;
            else if (op == 21 && n == 4) l.width[w[1]] = (uint8_t)w[2];
            if (op == 21 && n == 4 && w[2] == 32 && !w[3]) l.u32 = w[1];
            if (op == 22 && w[2] == 32) l.f32 = w[1];
            if (op == 23 && w[2] < l.bound && l.is64[w[2]]) { l.why = "a vector of 64-bit integers"; goto fail; }
            if (op == 23 && l.u32 && w[2] == l.u32 && w[3] == 2) l.pair = w[1];
        } else if (n >= 3 && op >= 41 && w[1] < l.bound && l.is_type[w[1]] && w[2] < l.bound) {
            l.type_of[w[2]] = w[1];
            const int wide = l.is64[w[1]];
            if (wide && op == 43) {
                l.const_at[w[2]] = (uint32_t)i;
                l64_const(&l, w[3]);
                l64_const(&l, w[4]);
            } else if (wide && op >= 48 && op <= 52) {
                l.why = "a 64-bit specialization constant";
                goto fail;
            }
            multiplies |= wide && op == 132;
            to_float |= op == 111 || op == 112;
        } else if (op == 1 && n == 3 && w[1] < l.bound && l.is_type[w[1]] && w[2] < l.bound) {
            l.type_of[w[2]] = w[1];
        }
        i += n;
    }
    if (!l.u32) l.u32 = l.next++;
    if (!l.boolean) l.boolean = l.next++;
    if (!l.pair) l.pair = l.next++;
    if (multiplies) l.carry = l.next++;
    if (to_float && l.f32) l.two32 = l.next++;
    for (uint32_t t = 0; t < l.bound; t++)
        if (l.is64[t]) l.same[t] = l.pair;
    const size_t constants = l.npool;
    // Second pass: the module again.
    for (int k = 0; k < 5; k++) l64_word(&l, in[k]);
    int typed_yet = 0, functions = 0;
    struct { size_t at; uint32_t n; } shapes[256];  // the function types written
    int nshapes = 0;
    for (size_t i = 5; i < words && !l.failed;) {
        const uint32_t *w = in + i, n = w[0] >> 16, op = w[0] & 0xffff;
        i += n;
        if (op == 17 && w[1] == 11) continue;
        // A wrap decoration names one instruction of integer arithmetic, which a pair's is not.
        if (op == 71 && n >= 3 && l64_wide(&l, w[1]) && (w[2] == 42 || w[2] == 4469 || w[2] == 4470)) continue;
        if (!typed_yet && l64_is_type_op(op)) {
            typed_yet = 1;
            L64_OP(&l, 21, l.u32, 32, 0);
            L64_OP(&l, 20, l.boolean);
            L64_OP(&l, 23, l.pair, l.u32, 2);
            if (l.carry) L64_OP(&l, 30, l.carry, l.u32, l.u32);
            for (size_t c = 0; c < constants; c++) L64_OP(&l, 43, l.u32, l.pool[c].id, l.pool[c].value);
        }
        if (l64_is_type_op(op)) {
            if (w[1] == l.u32 || w[1] == l.boolean || w[1] == l.pair || l.is64[w[1]]) continue;
            const size_t at = l.n;
            l64_word(&l, w[0]);
            l64_word(&l, w[1]);
            for (uint32_t k = 2; k < n; k++) {
                // Which operands are types: an array's element (its length may be 64-bit), a struct's
                // members, a pointer's pointee, a function's result and parameters.
                const int is_type = (op == 28 && k == 2) || op == 29 || op == 30 || (op == 32 && k == 3) || op == 33;
                if (op == 28 && k == 3 && l64_wide(&l, w[k])) l64_word(&l, l64_half(&l, w[k], 0));
                else l64_word(&l, is_type ? l64_type(&l, w[k]) : w[k]);
            }
            // Two function types may have become one, which SPIR-V declares once.
            for (int s = 0; op == 33 && !l.failed && s < nshapes; s++)
                if (shapes[s].n == n && !memcmp(l.out + shapes[s].at + 2, l.out + at + 2, (n - 2) * 4)) {
                    l.same[w[1]] = l.out[shapes[s].at + 1];
                    l.n = at;
                    break;
                }
            if (op == 33 && l.n != at) {
                if (nshapes == 256) { l.why = "more than 256 function types"; goto fail; }
                shapes[nshapes].at = at;
                shapes[nshapes++].n = n;
            }
            continue;
        }
        if (op == 54 && !functions) {
            functions = 1;
            if (l.two32) L64_OP(&l, 43, l.f32, l.two32, 0x4f800000u);  // 2^32
        }
        if (op == 43 && l.is64[w[1]]) {
            l64_pair(&l, w[2], l64_const(&l, w[3]), l64_const(&l, w[4]));
            l.out[l.n - 5] = 5u << 16 | 44;  // OpConstantComposite
            continue;
        }
        if (functions) {
            const int done = l64_instruction(&l, w, n, op);
            if (done < 0) { l.why = "a 64-bit operation it does not know"; *out_words = op; goto fail; }
            if (done) continue;
        }
        const size_t at = l.n;
        for (uint32_t k = 0; k < n; k++) l64_word(&l, w[k]);
        if (l.failed) break;
        if (n >= 3 && w[1] < l.bound && l.is_type[w[1]] && op > 16) l.out[at + 1] = l64_type(&l, w[1]);
        if (op == 1 && l.is_type[w[1]]) l.out[at + 1] = l64_type(&l, w[1]);
        if (op == 54) l.out[at + 4] = l64_type(&l, w[4]);
    }
    if (l.failed || l.npool != constants) { l.why = l.failed ? "no memory" : "a constant not counted"; goto fail; }
    l.out[3] = l.next;
    *out_words = l.n;
    goto done;
fail:
    *why = l.why ? l.why : "no memory";
    free(l.out);
    l.out = NULL;
done:
    free(l.is_type);
    free(l.is64);
    free(l.width);
    free(l.type_of);
    free(l.const_at);
    free(l.same);
    free(l.pool);
    return l.out;
}

#endif
