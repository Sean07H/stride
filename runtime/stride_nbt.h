/* stride_nbt.h -- NBT (Named Binary Tag) DOM, parser and serializer.
 *
 * Platform-layer header for the Minecraft-compatibility track (M6):
 * NBT is the serialization format inside Anvil region files and
 * level.dat. Implemented from the public format specification
 * (big-endian tags; see docs/MINECRAFT_DESIGN.md section 6) -- no
 * Mojang code or data is involved. Self-contained: stddef/stdint/
 * stdlib/string only, includable on every platform.
 *
 * DOM model: each node has a tag type, an owned name (NULL for list
 * elements), and a payload. Compounds and lists share one child
 * array; a list node also records its element tag type. Build with
 * the stride_nbt_* constructors + stride_nbt_add, serialize with
 * stride_nbt_write, parse with stride_nbt_parse (strict: trailing
 * bytes are an error), inspect with stride_nbt_find/get_*.
 */
#ifndef STRIDE_NBT_H
#define STRIDE_NBT_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define STRIDE_NBT_END        0
#define STRIDE_NBT_BYTE       1
#define STRIDE_NBT_SHORT      2
#define STRIDE_NBT_INT        3
#define STRIDE_NBT_LONG       4
#define STRIDE_NBT_FLOAT      5
#define STRIDE_NBT_DOUBLE     6
#define STRIDE_NBT_BYTE_ARRAY 7
#define STRIDE_NBT_STRING     8
#define STRIDE_NBT_LIST       9
#define STRIDE_NBT_COMPOUND   10
#define STRIDE_NBT_INT_ARRAY  11
#define STRIDE_NBT_LONG_ARRAY 12

typedef struct StrideNbt StrideNbt;
struct StrideNbt {
    uint8_t type;
    char *name;  /* owned; NULL for list elements */
    union {
        int8_t i8;
        int16_t i16;
        int32_t i32;
        int64_t i64;
        float f32;
        double f64;
        char *str;                                   /* owned */
        struct { uint8_t *data; size_t len; } bytes; /* owned */
        struct { int32_t *data; size_t len; } ints;  /* owned */
        struct { int64_t *data; size_t len; } longs; /* owned */
        struct {                                     /* list + compound */
            uint8_t elem_type;
            StrideNbt **items;
            size_t len, cap;
        } kids;
    } u;
};

typedef struct {
    uint8_t *data;
    size_t len, cap;
    int oom;
} StrideNbtBuffer;

static char *stride_nbt__dup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static StrideNbt *stride_nbt_new(uint8_t type, const char *name) {
    StrideNbt *n = (StrideNbt *)calloc(1, sizeof(StrideNbt));
    if (!n) return NULL;
    n->type = type;
    n->name = stride_nbt__dup(name);
    return n;
}

static StrideNbt *stride_nbt_compound(const char *name) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_COMPOUND, name);
    if (n) n->u.kids.elem_type = STRIDE_NBT_COMPOUND;
    return n;
}

static StrideNbt *stride_nbt_list(const char *name, uint8_t elem_type) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_LIST, name);
    if (n) n->u.kids.elem_type = elem_type;
    return n;
}

static StrideNbt *stride_nbt_byte(const char *name, int v) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_BYTE, name);
    if (n) n->u.i8 = (int8_t)v;
    return n;
}

static StrideNbt *stride_nbt_short(const char *name, int v) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_SHORT, name);
    if (n) n->u.i16 = (int16_t)v;
    return n;
}

static StrideNbt *stride_nbt_int(const char *name, int32_t v) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_INT, name);
    if (n) n->u.i32 = v;
    return n;
}

static StrideNbt *stride_nbt_long(const char *name, int64_t v) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_LONG, name);
    if (n) n->u.i64 = v;
    return n;
}

static StrideNbt *stride_nbt_float(const char *name, float v) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_FLOAT, name);
    if (n) n->u.f32 = v;
    return n;
}

static StrideNbt *stride_nbt_double(const char *name, double v) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_DOUBLE, name);
    if (n) n->u.f64 = v;
    return n;
}

static StrideNbt *stride_nbt_string(const char *name, const char *v) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_STRING, name);
    if (n) n->u.str = stride_nbt__dup(v ? v : "");
    return n;
}

static int stride_nbt_set_bytes(StrideNbt *n, const uint8_t *data, size_t len) {
    if (!n || n->type != STRIDE_NBT_BYTE_ARRAY) return 0;
    free(n->u.bytes.data);
    n->u.bytes.data = NULL;
    n->u.bytes.len = 0;
    if (len) {
        n->u.bytes.data = (uint8_t *)malloc(len);
        if (!n->u.bytes.data) return 0;
        memcpy(n->u.bytes.data, data, len);
        n->u.bytes.len = len;
    }
    return 1;
}

static StrideNbt *stride_nbt_byte_array(const char *name, const uint8_t *data, size_t len) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_BYTE_ARRAY, name);
    if (n && !stride_nbt_set_bytes(n, data, len)) { free(n); return NULL; }
    return n;
}

static int stride_nbt_set_ints(StrideNbt *n, const int32_t *data, size_t len) {
    if (!n || n->type != STRIDE_NBT_INT_ARRAY) return 0;
    free(n->u.ints.data);
    n->u.ints.data = NULL;
    n->u.ints.len = 0;
    if (len) {
        n->u.ints.data = (int32_t *)malloc(len * sizeof(int32_t));
        if (!n->u.ints.data) return 0;
        memcpy(n->u.ints.data, data, len * sizeof(int32_t));
        n->u.ints.len = len;
    }
    return 1;
}

static StrideNbt *stride_nbt_int_array(const char *name, const int32_t *data, size_t len) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_INT_ARRAY, name);
    if (n && !stride_nbt_set_ints(n, data, len)) { free(n); return NULL; }
    return n;
}

static int stride_nbt_set_longs(StrideNbt *n, const int64_t *data, size_t len) {
    if (!n || n->type != STRIDE_NBT_LONG_ARRAY) return 0;
    free(n->u.longs.data);
    n->u.longs.data = NULL;
    n->u.longs.len = 0;
    if (len) {
        n->u.longs.data = (int64_t *)malloc(len * sizeof(int64_t));
        if (!n->u.longs.data) return 0;
        memcpy(n->u.longs.data, data, len * sizeof(int64_t));
        n->u.longs.len = len;
    }
    return 1;
}

static StrideNbt *stride_nbt_long_array(const char *name, const int64_t *data, size_t len) {
    StrideNbt *n = stride_nbt_new(STRIDE_NBT_LONG_ARRAY, name);
    if (n && !stride_nbt_set_longs(n, data, len)) { free(n); return NULL; }
    return n;
}

/* Append child to a compound (keeps its name) or a list (name
 * ignored on write). Returns child for chaining, NULL on failure. */
static StrideNbt *stride_nbt_add(StrideNbt *parent, StrideNbt *child) {
    if (!parent || !child) return NULL;
    if (parent->type != STRIDE_NBT_COMPOUND && parent->type != STRIDE_NBT_LIST) return NULL;
    if (parent->type == STRIDE_NBT_LIST && parent->u.kids.len == 0)
        parent->u.kids.elem_type = child->type;
    if (parent->u.kids.len == parent->u.kids.cap) {
        size_t ncap = parent->u.kids.cap ? parent->u.kids.cap * 2 : 8;
        StrideNbt **ni = (StrideNbt **)realloc(parent->u.kids.items, ncap * sizeof(StrideNbt *));
        if (!ni) return NULL;
        parent->u.kids.items = ni;
        parent->u.kids.cap = ncap;
    }
    parent->u.kids.items[parent->u.kids.len++] = child;
    return child;
}

static void stride_nbt_free(StrideNbt *n) {
    if (!n) return;
    free(n->name);
    switch (n->type) {
        case STRIDE_NBT_STRING: free(n->u.str); break;
        case STRIDE_NBT_BYTE_ARRAY: free(n->u.bytes.data); break;
        case STRIDE_NBT_INT_ARRAY: free(n->u.ints.data); break;
        case STRIDE_NBT_LONG_ARRAY: free(n->u.longs.data); break;
        case STRIDE_NBT_LIST:
        case STRIDE_NBT_COMPOUND:
            for (size_t i = 0; i < n->u.kids.len; i++) stride_nbt_free(n->u.kids.items[i]);
            free(n->u.kids.items);
            break;
        default: break;
    }
    free(n);
}

static StrideNbt *stride_nbt_find(const StrideNbt *compound, const char *name) {
    if (!compound || compound->type != STRIDE_NBT_COMPOUND || !name) return NULL;
    for (size_t i = 0; i < compound->u.kids.len; i++) {
        StrideNbt *c = compound->u.kids.items[i];
        if (c->name && strcmp(c->name, name) == 0) return c;
    }
    return NULL;
}

static StrideNbt *stride_nbt_list_get(const StrideNbt *list, size_t idx) {
    if (!list || list->type != STRIDE_NBT_LIST || idx >= list->u.kids.len) return NULL;
    return list->u.kids.items[idx];
}

static int stride_nbt_get_byte(const StrideNbt *compound, const char *name, int def) {
    StrideNbt *n = stride_nbt_find(compound, name);
    return (n && n->type == STRIDE_NBT_BYTE) ? n->u.i8 : def;
}

static int stride_nbt_get_short(const StrideNbt *compound, const char *name, int def) {
    StrideNbt *n = stride_nbt_find(compound, name);
    return (n && n->type == STRIDE_NBT_SHORT) ? n->u.i16 : def;
}

static int32_t stride_nbt_get_int(const StrideNbt *compound, const char *name, int32_t def) {
    StrideNbt *n = stride_nbt_find(compound, name);
    return (n && n->type == STRIDE_NBT_INT) ? n->u.i32 : def;
}

static int64_t stride_nbt_get_long(const StrideNbt *compound, const char *name, int64_t def) {
    StrideNbt *n = stride_nbt_find(compound, name);
    return (n && n->type == STRIDE_NBT_LONG) ? n->u.i64 : def;
}

static const char *stride_nbt_get_string(const StrideNbt *compound, const char *name) {
    StrideNbt *n = stride_nbt_find(compound, name);
    return (n && n->type == STRIDE_NBT_STRING) ? n->u.str : NULL;
}

/* ---- serialization ---- */

static void stride_nbt_buffer_free(StrideNbtBuffer *b) {
    if (!b) return;
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
    b->oom = 0;
}

static void stride_nbt__put(StrideNbtBuffer *b, const void *src, size_t n) {
    if (b->oom || n == 0) return;
    if (b->len + n > b->cap) {
        size_t ncap = b->cap ? b->cap : 256;
        while (ncap < b->len + n) ncap *= 2;
        uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
        if (!nd) { b->oom = 1; return; }
        b->data = nd;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void stride_nbt__put_u8(StrideNbtBuffer *b, uint8_t v) { stride_nbt__put(b, &v, 1); }

static void stride_nbt__put_u16(StrideNbtBuffer *b, uint16_t v) {
    uint8_t t[2] = { (uint8_t)(v >> 8), (uint8_t)v };
    stride_nbt__put(b, t, 2);
}

static void stride_nbt__put_u32(StrideNbtBuffer *b, uint32_t v) {
    uint8_t t[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    stride_nbt__put(b, t, 4);
}

static void stride_nbt__put_u64(StrideNbtBuffer *b, uint64_t v) {
    uint8_t t[8];
    for (int i = 0; i < 8; i++) t[i] = (uint8_t)(v >> (56 - 8 * i));
    stride_nbt__put(b, t, 8);
}

static void stride_nbt__write_name(StrideNbtBuffer *b, const char *name) {
    size_t n = name ? strlen(name) : 0;
    if (n > 0xFFFF) n = 0xFFFF;
    stride_nbt__put_u16(b, (uint16_t)n);
    if (n) stride_nbt__put(b, name, n);
}

static void stride_nbt__write_payload(StrideNbtBuffer *b, const StrideNbt *n);

static void stride_nbt__write_payload(StrideNbtBuffer *b, const StrideNbt *n) {
    switch (n->type) {
        case STRIDE_NBT_BYTE: stride_nbt__put_u8(b, (uint8_t)n->u.i8); break;
        case STRIDE_NBT_SHORT: stride_nbt__put_u16(b, (uint16_t)n->u.i16); break;
        case STRIDE_NBT_INT: stride_nbt__put_u32(b, (uint32_t)n->u.i32); break;
        case STRIDE_NBT_LONG: stride_nbt__put_u64(b, (uint64_t)n->u.i64); break;
        case STRIDE_NBT_FLOAT: {
            uint32_t bits; memcpy(&bits, &n->u.f32, 4);
            stride_nbt__put_u32(b, bits);
            break;
        }
        case STRIDE_NBT_DOUBLE: {
            uint64_t bits; memcpy(&bits, &n->u.f64, 8);
            stride_nbt__put_u64(b, bits);
            break;
        }
        case STRIDE_NBT_BYTE_ARRAY:
            stride_nbt__put_u32(b, (uint32_t)n->u.bytes.len);
            stride_nbt__put(b, n->u.bytes.data, n->u.bytes.len);
            break;
        case STRIDE_NBT_STRING: {
            size_t len = n->u.str ? strlen(n->u.str) : 0;
            if (len > 0xFFFF) len = 0xFFFF;
            stride_nbt__put_u16(b, (uint16_t)len);
            stride_nbt__put(b, n->u.str, len);
            break;
        }
        case STRIDE_NBT_LIST:
            stride_nbt__put_u8(b, n->u.kids.len ? n->u.kids.elem_type : STRIDE_NBT_END);
            stride_nbt__put_u32(b, (uint32_t)n->u.kids.len);
            for (size_t i = 0; i < n->u.kids.len; i++)
                stride_nbt__write_payload(b, n->u.kids.items[i]);
            break;
        case STRIDE_NBT_COMPOUND:
            for (size_t i = 0; i < n->u.kids.len; i++) {
                StrideNbt *c = n->u.kids.items[i];
                stride_nbt__put_u8(b, c->type);
                stride_nbt__write_name(b, c->name);
                stride_nbt__write_payload(b, c);
            }
            stride_nbt__put_u8(b, STRIDE_NBT_END);
            break;
        case STRIDE_NBT_INT_ARRAY:
            stride_nbt__put_u32(b, (uint32_t)n->u.ints.len);
            for (size_t i = 0; i < n->u.ints.len; i++)
                stride_nbt__put_u32(b, (uint32_t)n->u.ints.data[i]);
            break;
        case STRIDE_NBT_LONG_ARRAY:
            stride_nbt__put_u32(b, (uint32_t)n->u.longs.len);
            for (size_t i = 0; i < n->u.longs.len; i++)
                stride_nbt__put_u64(b, (uint64_t)n->u.longs.data[i]);
            break;
        default: break;
    }
}

/* Serialize a named root node. Returns 1 on success. */
static int stride_nbt_write(const StrideNbt *root, StrideNbtBuffer *out) {
    if (!root || !out || root->type == STRIDE_NBT_END) return 0;
    stride_nbt__put_u8(out, root->type);
    stride_nbt__write_name(out, root->name);
    stride_nbt__write_payload(out, root);
    return !out->oom;
}

/* ---- parsing ---- */

typedef struct {
    const uint8_t *data;
    size_t len, pos;
    int failed;
    size_t nodes;
} StrideNbtReader;

static uint8_t stride_nbt__get_u8(StrideNbtReader *r) {
    if (r->pos >= r->len) { r->failed = 1; return 0; }
    return r->data[r->pos++];
}

static uint16_t stride_nbt__get_u16(StrideNbtReader *r) {
    uint16_t hi = stride_nbt__get_u8(r), lo = stride_nbt__get_u8(r);
    return (uint16_t)((hi << 8) | lo);
}

static uint32_t stride_nbt__get_u32(StrideNbtReader *r) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v = (v << 8) | stride_nbt__get_u8(r);
    return v;
}

static uint64_t stride_nbt__get_u64(StrideNbtReader *r) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | stride_nbt__get_u8(r);
    return v;
}

static int32_t stride_nbt__get_len(StrideNbtReader *r) {
    int32_t n = (int32_t)stride_nbt__get_u32(r);
    if (n < 0) r->failed = 1;
    return n;
}

static StrideNbt *stride_nbt__parse_payload(StrideNbtReader *r, uint8_t type,
                                            const char *name, int depth);

static StrideNbt *stride_nbt__parse_payload(StrideNbtReader *r, uint8_t type,
                                            const char *name, int depth) {
    if (depth > 512 || ++r->nodes > 4000000) { r->failed = 1; return NULL; }
    StrideNbt *n = stride_nbt_new(type, name);
    if (!n) { r->failed = 1; return NULL; }
    switch (type) {
        case STRIDE_NBT_BYTE: n->u.i8 = (int8_t)stride_nbt__get_u8(r); break;
        case STRIDE_NBT_SHORT: n->u.i16 = (int16_t)stride_nbt__get_u16(r); break;
        case STRIDE_NBT_INT: n->u.i32 = (int32_t)stride_nbt__get_u32(r); break;
        case STRIDE_NBT_LONG: n->u.i64 = (int64_t)stride_nbt__get_u64(r); break;
        case STRIDE_NBT_FLOAT: {
            uint32_t bits = stride_nbt__get_u32(r);
            memcpy(&n->u.f32, &bits, 4);
            break;
        }
        case STRIDE_NBT_DOUBLE: {
            uint64_t bits = stride_nbt__get_u64(r);
            memcpy(&n->u.f64, &bits, 8);
            break;
        }
        case STRIDE_NBT_BYTE_ARRAY: {
            int32_t len = stride_nbt__get_len(r);
            if (!r->failed) {
                if ((size_t)len > r->len - r->pos) r->failed = 1;
                else stride_nbt_set_bytes(n, r->data + r->pos, (size_t)len);
                r->pos += (size_t)len;
            }
            break;
        }
        case STRIDE_NBT_STRING: {
            uint16_t len = stride_nbt__get_u16(r);
            if ((size_t)len > r->len - r->pos) { r->failed = 1; break; }
            char *s = (char *)malloc((size_t)len + 1);
            if (!s) { r->failed = 1; break; }
            memcpy(s, r->data + r->pos, len);
            s[len] = '\0';
            r->pos += len;
            n->u.str = s;
            break;
        }
        case STRIDE_NBT_LIST: {
            uint8_t elem = stride_nbt__get_u8(r);
            int32_t len = stride_nbt__get_len(r);
            n->u.kids.elem_type = elem;
            if (elem > STRIDE_NBT_LONG_ARRAY) r->failed = 1;
            for (int32_t i = 0; !r->failed && i < len; i++) {
                if (elem == STRIDE_NBT_END && len > 0) { r->failed = 1; break; }
                StrideNbt *c = stride_nbt__parse_payload(r, elem, NULL, depth + 1);
                if (!c) { r->failed = 1; break; }
                if (!stride_nbt_add(n, c)) { stride_nbt_free(c); r->failed = 1; break; }
            }
            break;
        }
        case STRIDE_NBT_COMPOUND: {
            n->u.kids.elem_type = STRIDE_NBT_COMPOUND;
            for (;;) {
                uint8_t ctype = stride_nbt__get_u8(r);
                if (r->failed) break;
                if (ctype == STRIDE_NBT_END) break;
                if (ctype > STRIDE_NBT_LONG_ARRAY) { r->failed = 1; break; }
                uint16_t nlen = stride_nbt__get_u16(r);
                if ((size_t)nlen > r->len - r->pos) { r->failed = 1; break; }
                char *nm = (char *)malloc((size_t)nlen + 1);
                if (!nm) { r->failed = 1; break; }
                memcpy(nm, r->data + r->pos, nlen);
                nm[nlen] = '\0';
                r->pos += nlen;
                StrideNbt *c = stride_nbt__parse_payload(r, ctype, nm, depth + 1);
                free(nm);
                if (!c) { r->failed = 1; break; }
                if (!stride_nbt_add(n, c)) { stride_nbt_free(c); r->failed = 1; break; }
            }
            break;
        }
        case STRIDE_NBT_INT_ARRAY: {
            int32_t len = stride_nbt__get_len(r);
            if (!r->failed && (size_t)len * 4u > r->len - r->pos) r->failed = 1;
            if (!r->failed && len > 0) {
                n->u.ints.data = (int32_t *)malloc((size_t)len * sizeof(int32_t));
                if (!n->u.ints.data) r->failed = 1;
                else {
                    n->u.ints.len = (size_t)len;
                    for (int32_t i = 0; i < len; i++)
                        n->u.ints.data[i] = (int32_t)stride_nbt__get_u32(r);
                }
            }
            break;
        }
        case STRIDE_NBT_LONG_ARRAY: {
            int32_t len = stride_nbt__get_len(r);
            if (!r->failed && (size_t)len * 8u > r->len - r->pos) r->failed = 1;
            if (!r->failed && len > 0) {
                n->u.longs.data = (int64_t *)malloc((size_t)len * sizeof(int64_t));
                if (!n->u.longs.data) r->failed = 1;
                else {
                    n->u.longs.len = (size_t)len;
                    for (int32_t i = 0; i < len; i++)
                        n->u.longs.data[i] = (int64_t)stride_nbt__get_u64(r);
                }
            }
            break;
        }
        default: r->failed = 1; break;
    }
    if (r->failed) { stride_nbt_free(n); return NULL; }
    return n;
}

/* Parse one named root tag (the NBT file/stream form). Strict:
 * trailing bytes are an error. Returns 1 and sets *out on success. */
static int stride_nbt_parse(const uint8_t *data, size_t len, StrideNbt **out) {
    if (!out) return 0;
    *out = NULL;
    if (!data || len == 0) return 0;
    StrideNbtReader r;
    r.data = data; r.len = len; r.pos = 0; r.failed = 0; r.nodes = 0;
    uint8_t type = stride_nbt__get_u8(&r);
    if (r.failed || type == STRIDE_NBT_END || type > STRIDE_NBT_LONG_ARRAY) return 0;
    uint16_t nlen = stride_nbt__get_u16(&r);
    if (r.failed || (size_t)nlen > r.len - r.pos) return 0;
    char *nm = (char *)malloc((size_t)nlen + 1);
    if (!nm) return 0;
    memcpy(nm, data + r.pos, nlen);
    nm[nlen] = '\0';
    r.pos += nlen;
    StrideNbt *root = stride_nbt__parse_payload(&r, type, nm, 0);
    free(nm);
    if (!root || r.failed) { stride_nbt_free(root); return 0; }
    if (r.pos != r.len) { stride_nbt_free(root); return 0; }
    *out = root;
    return 1;
}

#endif /* STRIDE_NBT_H */
