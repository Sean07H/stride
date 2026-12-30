/* stride_anvil.h -- Minecraft Anvil region compatibility (M6).
 *
 * Reads and writes vanilla .mca region files over the Stride voxel
 * grid: sector header, per-chunk compression byte (1=gzip, 2=zlib,
 * 3=uncompressed, 4=LZ4 block -- decompressed here; we never write
 * type 4), chunk NBT via stride_nbt.h,
 * 1.16+ paletted section storage (LSB-first packed long arrays,
 * entries may cross long boundaries; minimum 4 bits/entry; a
 * single-entry palette stores no data array), and sky-light nibble
 * arrays. Implemented from the public Anvil/chunk format
 * documentation and black-box observation only -- no Mojang code,
 * assets, or data files are involved or shipped.
 *
 * Block mapping is a documented SUBSET: the engine's 35 canonical
 * blocks map to their exact vanilla names, and ~35 common vanilla
 * blocks (log/leaves/plank variants, lamps) map to the nearest
 * canonical block. Unknown
 * palette entries become stone and are counted in the stats.
 * Palette-entry Properties are counted (stats.property_entries)
 * but not yet interpreted (facing, axis, ... are M7+ semantics);
 * writing never emits Properties. Direct
 * (non-paletted) sections -- bits > 8 -- are skipped and counted.
 *
 * Requires stride_voxel.h to be included first. Chunk payloads use
 * zlib when STRIDE_NBT_WITH_ZLIB is defined (link -lz); without it,
 * only uncompressed (type 3) chunks are read or written.
 *
 * DataVersion is written as 0 (placeholder): the correct pinned
 * value depends on the protocol version chosen in M7. Our own
 * reader ignores it, and this header's round-trips are exact.
 */
#ifndef STRIDE_ANVIL_H
#define STRIDE_ANVIL_H

#ifndef STRIDE_VOXEL_H
#error "stride_anvil.h requires stride_voxel.h to be included first"
#endif

#include "stride_nbt.h"
#include <stdio.h>

#if defined(STRIDE_NBT_WITH_ZLIB)
#include <zlib.h>
#endif

typedef struct {
    int chunks_seen;       /* non-empty slots examined */
    int chunks_loaded;     /* chunks applied (read) or written */
    int bad_chunks;        /* corrupt/unsupported, skipped */
    int sections;          /* sections applied or written */
    int direct_sections;   /* skipped: direct (non-paletted) storage */
    int unknown_entries;   /* palette entries with no mapping (read) */
    int property_entries;  /* palette entries carrying Properties (read) */
} StrideAnvilStats;

/* Vanilla name -> canonical block id. Canonical (exact round-trip)
 * entries come first so the reverse lookup finds them first. */
typedef struct { const char *vanilla; uint16_t ours; } StrideAnvilMap;
static const StrideAnvilMap stride_anvil_map_[] = {
    /* canonical (exact round-trip), in block-id order */
    { "minecraft:air",          BLOCK_AIR },
    { "minecraft:grass_block",  BLOCK_GRASS },
    { "minecraft:dirt",         BLOCK_DIRT },
    { "minecraft:stone",        BLOCK_STONE },
    { "minecraft:oak_log",      BLOCK_WOOD },
    { "minecraft:oak_leaves",   BLOCK_LEAVES },
    { "minecraft:glass",        BLOCK_GLASS },
    { "minecraft:oak_planks",   BLOCK_PLANKS },
    { "minecraft:sand",         BLOCK_SAND },
    { "minecraft:bricks",       BLOCK_BRICK },
    { "minecraft:glowstone",    BLOCK_LAMP },
    { "minecraft:cobblestone",  BLOCK_COBBLESTONE },
    { "minecraft:deepslate",    BLOCK_DEEPSLATE },
    { "minecraft:granite",      BLOCK_GRANITE },
    { "minecraft:diorite",      BLOCK_DIORITE },
    { "minecraft:andesite",     BLOCK_ANDESITE },
    { "minecraft:sandstone",    BLOCK_SANDSTONE },
    { "minecraft:gravel",       BLOCK_GRAVEL },
    { "minecraft:clay",         BLOCK_CLAY },
    { "minecraft:snow_block",   BLOCK_SNOW },
    { "minecraft:ice",          BLOCK_ICE },
    { "minecraft:mossy_cobblestone", BLOCK_MOSSY_COBBLE },
    { "minecraft:stone_bricks", BLOCK_STONE_BRICKS },
    { "minecraft:netherrack",   BLOCK_NETHERRACK },
    { "minecraft:soul_sand",    BLOCK_SOUL_SAND },
    { "minecraft:basalt",       BLOCK_BASALT },
    { "minecraft:tuff",         BLOCK_TUFF },
    { "minecraft:calcite",      BLOCK_CALCITE },
    { "minecraft:mud",          BLOCK_MUD },
    { "minecraft:podzol",       BLOCK_PODZOL },
    { "minecraft:red_sand",     BLOCK_RED_SAND },
    { "minecraft:packed_ice",   BLOCK_PACKED_ICE },
    { "minecraft:bedrock",      BLOCK_BEDROCK },
    { "minecraft:mycelium",     BLOCK_MYCELIUM },
    { "minecraft:coarse_dirt",  BLOCK_COARSE_DIRT },
    /* lossy neighbours: nearest canonical block */
    { "minecraft:rooted_dirt",  BLOCK_DIRT },
    { "minecraft:spruce_log",   BLOCK_WOOD },
    { "minecraft:birch_log",    BLOCK_WOOD },
    { "minecraft:jungle_log",   BLOCK_WOOD },
    { "minecraft:acacia_log",   BLOCK_WOOD },
    { "minecraft:dark_oak_log", BLOCK_WOOD },
    { "minecraft:mangrove_log", BLOCK_WOOD },
    { "minecraft:cherry_log",   BLOCK_WOOD },
    { "minecraft:pale_oak_log", BLOCK_WOOD },
    { "minecraft:stripped_oak_log", BLOCK_WOOD },
    { "minecraft:stripped_spruce_log", BLOCK_WOOD },
    { "minecraft:stripped_birch_log", BLOCK_WOOD },
    { "minecraft:stripped_jungle_log", BLOCK_WOOD },
    { "minecraft:spruce_leaves", BLOCK_LEAVES },
    { "minecraft:birch_leaves", BLOCK_LEAVES },
    { "minecraft:jungle_leaves", BLOCK_LEAVES },
    { "minecraft:acacia_leaves", BLOCK_LEAVES },
    { "minecraft:dark_oak_leaves", BLOCK_LEAVES },
    { "minecraft:mangrove_leaves", BLOCK_LEAVES },
    { "minecraft:cherry_leaves", BLOCK_LEAVES },
    { "minecraft:azalea_leaves", BLOCK_LEAVES },
    { "minecraft:flowering_azalea_leaves", BLOCK_LEAVES },
    { "minecraft:tinted_glass", BLOCK_GLASS },
    { "minecraft:spruce_planks", BLOCK_PLANKS },
    { "minecraft:birch_planks", BLOCK_PLANKS },
    { "minecraft:jungle_planks", BLOCK_PLANKS },
    { "minecraft:acacia_planks", BLOCK_PLANKS },
    { "minecraft:dark_oak_planks", BLOCK_PLANKS },
    { "minecraft:mangrove_planks", BLOCK_PLANKS },
    { "minecraft:cherry_planks", BLOCK_PLANKS },
    { "minecraft:bamboo_planks", BLOCK_PLANKS },
    { "minecraft:nether_bricks", BLOCK_BRICK },
    { "minecraft:sea_lantern",  BLOCK_LAMP },
    { "minecraft:lantern",      BLOCK_LAMP },
    { "minecraft:jack_o_lantern", BLOCK_LAMP },
    { "minecraft:shroomlight",  BLOCK_LAMP },
    { "minecraft:magma_block",  BLOCK_LAMP },
    { "minecraft:redstone_lamp", BLOCK_LAMP },
};

static int stride_anvil_block_from_name(const char *name) {
    if (!name) return -1;
    const char *n = name;
    if (strncmp(n, "minecraft:", 10) == 0) n += 10;
    for (size_t i = 0; i < sizeof(stride_anvil_map_) / sizeof(stride_anvil_map_[0]); i++) {
        const char *v = stride_anvil_map_[i].vanilla + 10;  /* strip prefix */
        if (strcmp(v, n) == 0) return stride_anvil_map_[i].ours;
    }
    return -1;
}

static const char *stride_anvil_name_from_block(int ours) {
    for (size_t i = 0; i < sizeof(stride_anvil_map_) / sizeof(stride_anvil_map_[0]); i++)
        if (stride_anvil_map_[i].ours == (uint16_t)ours) return stride_anvil_map_[i].vanilla;
    return "minecraft:air";
}

/* ---- palette packing (1.16+): LSB-first, entries may cross longs ---- */

static int stride_anvil_bits_for_palette(int palette_len) {
    if (palette_len <= 1) return 0;
    int bits = 4;
    while ((1 << bits) < palette_len) bits++;
    return bits;
}

static size_t stride_anvil_packed_longs(int bits) {
    if (bits <= 0) return 0;
    return ((size_t)4096 * (size_t)bits + 63) / 64;
}

static int64_t *stride_anvil_pack(const uint16_t *vals, int bits, size_t *out_len) {
    size_t n = stride_anvil_packed_longs(bits);
    *out_len = n;
    if (n == 0) return NULL;
    int64_t *data = (int64_t *)calloc(n, sizeof(int64_t));
    if (!data) return NULL;
    uint64_t mask = bits >= 64 ? UINT64_MAX : ((1ULL << bits) - 1ULL);
    for (int i = 0; i < 4096; i++) {
        size_t bitpos = (size_t)i * (size_t)bits;
        size_t li = bitpos / 64;
        int off = (int)(bitpos % 64);
        uint64_t v = (uint64_t)vals[i] & mask;
        ((uint64_t *)data)[li] |= v << off;
        if (off + bits > 64) ((uint64_t *)data)[li + 1] |= v >> (64 - off);
    }
    return data;
}

static uint16_t stride_anvil_unpack(const int64_t *data, int bits, int idx) {
    size_t bitpos = (size_t)idx * (size_t)bits;
    size_t li = bitpos / 64;
    int off = (int)(bitpos % 64);
    uint64_t v = ((const uint64_t *)data)[li] >> off;
    if (off + bits > 64) v |= ((const uint64_t *)data)[li + 1] << (64 - off);
    uint64_t mask = bits >= 64 ? UINT64_MAX : ((1ULL << bits) - 1ULL);
    return (uint16_t)(v & mask);
}

/* ---- chunk NBT -> world ---- */

/* Apply one parsed chunk root compound ("sections" list) into the
 * world at absolute chunk coords. Returns 1 if any section applied.
 * Sky-light nibbles are imported when present; the caller usually
 * still runs sunlight_full() afterwards for smoothness. */
static int stride_anvil_apply_chunk(StrideNbt *root, int chunk_x, int chunk_z,
                                    StrideAnvilStats *st) {
    StrideAnvilStats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof(*st));
    if (!root || root->type != STRIDE_NBT_COMPOUND) return 0;
    StrideNbt *sections = stride_nbt_find(root, "sections");
    if (!sections || sections->type != STRIDE_NBT_LIST) return 0;
    int applied = 0;
    for (size_t si = 0; si < sections->u.kids.len; si++) {
        StrideNbt *sec = sections->u.kids.items[si];
        if (!sec || sec->type != STRIDE_NBT_COMPOUND) continue;
        int sy = stride_nbt_get_byte(sec, "Y", 0);
        StrideNbt *bs = stride_nbt_find(sec, "block_states");
        if (!bs || bs->type != STRIDE_NBT_COMPOUND) continue;
        StrideNbt *palette = stride_nbt_find(bs, "palette");
        if (!palette || palette->type != STRIDE_NBT_LIST || palette->u.kids.len == 0) continue;
        int plen = (int)palette->u.kids.len;
        int bits = stride_anvil_bits_for_palette(plen);
        if (bits > 8) { st->direct_sections++; continue; }
        uint16_t mapped[256];
        int bad_pal = 0;
        for (int pi = 0; pi < plen && pi < 256; pi++) {
            StrideNbt *entry = palette->u.kids.items[pi];
            StrideNbt *props = entry ? stride_nbt_find(entry, "Properties") : NULL;
            if (props && props->type == STRIDE_NBT_COMPOUND) st->property_entries++;
            const char *nm = entry ? stride_nbt_get_string(entry, "Name") : NULL;
            int ours = stride_anvil_block_from_name(nm);
            if (ours < 0) { st->unknown_entries++; ours = BLOCK_STONE; }
            mapped[pi] = (uint16_t)ours;
        }
        if (plen > 256) bad_pal = 1;
        StrideNbt *data_node = stride_nbt_find(bs, "data");
        const int64_t *data = NULL;
        size_t data_len = 0;
        if (data_node && data_node->type == STRIDE_NBT_LONG_ARRAY) {
            data = data_node->u.longs.data;
            data_len = data_node->u.longs.len;
        }
        if (bits > 0 && (!data || data_len < stride_anvil_packed_longs(bits))) bad_pal = 1;
        if (bad_pal) continue;
        StrideNbt *sky = stride_nbt_find(sec, "sky_light");
        const uint8_t *sky_data = NULL;
        size_t sky_len = 0;
        if (sky && sky->type == STRIDE_NBT_BYTE_ARRAY) {
            sky_data = sky->u.bytes.data;
            sky_len = sky->u.bytes.len;
        }
        st->sections++;
        applied = 1;
        for (int idx = 0; idx < 4096; idx++) {
            int lx = idx & 15, lz = (idx >> 4) & 15, ly = (idx >> 8) & 15;
            int wy = sy * 16 + ly;
            if (wy < 0 || wy >= WORLD_H) continue;
            int pi = bits ? stride_anvil_unpack(data, bits, idx) : 0;
            if (pi >= plen) pi = plen - 1;
            int wx = chunk_x * 16 + lx, wz = chunk_z * 16 + lz;
            set_block_world(wx, wy, wz, mapped[pi]);
            if (sky_data && sky_len > (size_t)(idx >> 1)) {
                uint8_t byte = sky_data[idx >> 1];
                int nib = (idx & 1) ? (byte >> 4) : (byte & 15);
                set_sky_world(wx, wy, wz, (uint8_t)nib);
            }
        }
    }
    return applied;
}

/* ---- world -> chunk NBT ---- */

/* Build a chunk root compound from the current world grid. Caller
 * frees with stride_nbt_free. */
static StrideNbt *stride_anvil_build_chunk(int chunk_x, int chunk_z) {
    StrideNbt *root = stride_nbt_compound("");
    if (!root) return NULL;
    stride_nbt_add(root, stride_nbt_int("DataVersion", 0));  /* placeholder, see header */
    stride_nbt_add(root, stride_nbt_int("xPos", chunk_x));
    stride_nbt_add(root, stride_nbt_int("zPos", chunk_z));
    StrideNbt *sections = stride_nbt_list("sections", STRIDE_NBT_COMPOUND);
    if (!sections) { stride_nbt_free(root); return NULL; }
    stride_nbt_add(root, sections);
    for (int sy = 0; sy < (WORLD_H >> 4); sy++) {
        uint16_t palette_ids[4096];
        int plen = 0;
        int pal_index[4096];
        for (int ly = 0; ly < 16; ly++)
            for (int lz = 0; lz < 16; lz++)
                for (int lx = 0; lx < 16; lx++) {
                    int idx = (ly << 8) | (lz << 4) | lx;
                    uint16_t id = get_block_world(chunk_x * 16 + lx, sy * 16 + ly,
                                                  chunk_z * 16 + lz);
                    int f = -1;
                    for (int p = 0; p < plen; p++) if (palette_ids[p] == id) { f = p; break; }
                    if (f < 0) { f = plen; palette_ids[plen++] = id; }
                    pal_index[idx] = f;
                }
        StrideNbt *sec = stride_nbt_compound(NULL);
        StrideNbt *bs = stride_nbt_compound("block_states");
        StrideNbt *pal = stride_nbt_list("palette", STRIDE_NBT_COMPOUND);
        if (!sec || !bs || !pal) {
            stride_nbt_free(sec); stride_nbt_free(bs); stride_nbt_free(pal);
            stride_nbt_free(root);
            return NULL;
        }
        for (int p = 0; p < plen; p++) {
            StrideNbt *entry = stride_nbt_compound(NULL);
            stride_nbt_add(entry, stride_nbt_string(
                "Name", stride_anvil_name_from_block(palette_ids[p])));
            stride_nbt_add(pal, entry);
        }
        stride_nbt_add(bs, pal);
        int bits = stride_anvil_bits_for_palette(plen);
        if (bits > 0) {
            uint16_t vals[4096];
            for (int i = 0; i < 4096; i++) vals[i] = (uint16_t)pal_index[i];
            size_t nlongs = 0;
            int64_t *packed = stride_anvil_pack(vals, bits, &nlongs);
            StrideNbt *dn = stride_nbt_long_array("data", packed, nlongs);
            free(packed);
            stride_nbt_add(bs, dn);
        }
        stride_nbt_add(sec, stride_nbt_byte("Y", sy));
        stride_nbt_add(sec, bs);
        uint8_t sky[2048];
        memset(sky, 0, sizeof(sky));
        for (int ly = 0; ly < 16; ly++)
            for (int lz = 0; lz < 16; lz++)
                for (int lx = 0; lx < 16; lx++) {
                    int idx = (ly << 8) | (lz << 4) | lx;
                    uint8_t v = get_sky_world(chunk_x * 16 + lx, sy * 16 + ly,
                                              chunk_z * 16 + lz);
                    if (idx & 1) sky[idx >> 1] |= (uint8_t)(v << 4);
                    else sky[idx >> 1] |= (uint8_t)(v & 15);
                }
        stride_nbt_add(sec, stride_nbt_byte_array("sky_light", sky, sizeof(sky)));
        stride_nbt_add(sections, sec);
    }
    return root;
}

/* ---- compression helpers ---- */

typedef struct { uint8_t *data; size_t len, cap; int oom; } StrideAnvilBuffer;

static void stride_anvil__append(StrideAnvilBuffer *b, const void *src, size_t n) {
    if (b->oom || n == 0) return;
    if (b->len + n > b->cap) {
        size_t ncap = b->cap ? b->cap : 4096;
        while (ncap < b->len + n) ncap *= 2;
        uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
        if (!nd) { b->oom = 1; return; }
        b->data = nd;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

/* LZ4 block format decompression (compression type 4): sequences of
 * token/literals/[len-ext]/offset/matchlen-ext; the final sequence is
 * literals only. No dictionary, no frame header. Bounds-checked;
 * output capped at 32 MiB. Returns 1 on success. */
static int stride_anvil__lz4_decompress(const uint8_t *src, size_t src_len,
                                        uint8_t **out, size_t *out_len) {
    *out = NULL; *out_len = 0;
    if (!src || src_len == 0) return 0;
    StrideAnvilBuffer b;
    memset(&b, 0, sizeof(b));
    size_t ip = 0;
    int failed = 0;
    while (ip < src_len && !failed) {
        uint8_t token = src[ip++];
        size_t litlen = token >> 4;
        if (litlen == 15) {
            uint8_t ext;
            do {
                if (ip >= src_len || litlen > (32u << 20)) { failed = 1; break; }
                ext = src[ip++];
                litlen += ext;
            } while (ext == 255);
        }
        if (failed || litlen > src_len - ip) { failed = 1; break; }
        stride_anvil__append(&b, src + ip, litlen);
        ip += litlen;
        if (b.oom) { failed = 1; break; }
        if (ip >= src_len) break;  /* final literals-only sequence */
        if (src_len - ip < 2) { failed = 1; break; }
        size_t offset = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
        ip += 2;
        if (offset == 0 || offset > b.len) { failed = 1; break; }
        size_t matchlen = token & 15;
        if (matchlen == 15) {
            uint8_t ext;
            do {
                if (ip >= src_len || matchlen > (32u << 20)) { failed = 1; break; }
                ext = src[ip++];
                matchlen += ext;
            } while (ext == 255);
        }
        if (failed) break;
        matchlen += 4;
        for (size_t i = 0; i < matchlen; i++) {
            if (b.len > (32u << 20)) { failed = 1; break; }
            uint8_t byte = b.data[b.len - offset];
            stride_anvil__append(&b, &byte, 1);
            if (b.oom) { failed = 1; break; }
        }
    }
    if (failed || b.oom) { free(b.data); return 0; }
    *out = b.data;
    *out_len = b.len;
    return 1;
}

#if defined(STRIDE_NBT_WITH_ZLIB)
static int stride_anvil__inflate(const uint8_t *src, size_t src_len,
                                 uint8_t **out, size_t *out_len) {
    *out = NULL; *out_len = 0;
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (inflateInit2(&strm, 15 + 32) != Z_OK) return 0;  /* auto zlib/gzip */
    strm.next_in = (Bytef *)src;
    strm.avail_in = (uInt)src_len;
    StrideAnvilBuffer b;
    memset(&b, 0, sizeof(b));
    uint8_t tmp[65536];
    int rc;
    do {
        strm.next_out = tmp;
        strm.avail_out = sizeof(tmp);
        rc = inflate(&strm, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) break;
        size_t have = sizeof(tmp) - strm.avail_out;
        stride_anvil__append(&b, tmp, have);
        if (b.oom) { rc = Z_MEM_ERROR; break; }
    } while (rc != Z_STREAM_END && (strm.avail_in > 0 || strm.avail_out == 0));
    inflateEnd(&strm);
    if (rc != Z_STREAM_END) { free(b.data); return 0; }
    *out = b.data;
    *out_len = b.len;
    return 1;
}

static int stride_anvil__deflate(const uint8_t *src, size_t src_len,
                                 uint8_t **out, size_t *out_len) {
    *out = NULL; *out_len = 0;
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (deflateInit2(&strm, 6, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return 0;
    strm.next_in = (Bytef *)src;
    strm.avail_in = (uInt)src_len;
    StrideAnvilBuffer b;
    memset(&b, 0, sizeof(b));
    uint8_t tmp[65536];
    int rc;
    do {
        strm.next_out = tmp;
        strm.avail_out = sizeof(tmp);
        rc = deflate(&strm, Z_FINISH);
        if (rc != Z_OK && rc != Z_STREAM_END) break;
        stride_anvil__append(&b, tmp, sizeof(tmp) - strm.avail_out);
        if (b.oom) { rc = Z_MEM_ERROR; break; }
    } while (rc != Z_STREAM_END);
    deflateEnd(&strm);
    if (rc != Z_STREAM_END) { free(b.data); return 0; }
    *out = b.data;
    *out_len = b.len;
    return 1;
}
#endif /* STRIDE_NBT_WITH_ZLIB */

/* ---- region file IO ---- */

static uint32_t stride_anvil__be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void stride_anvil__put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* Read region (rx, rz) into the world. Returns 1 if the file
 * opened and at least one chunk loaded; stats always filled. */
static int stride_anvil_read_region(const char *path, int rx, int rz,
                                    StrideAnvilStats *st) {
    StrideAnvilStats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof(*st));
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t header[8192];
    if (fread(header, 1, sizeof(header), f) != sizeof(header)) { fclose(f); return 0; }
    int any = 0;
    for (int i = 0; i < 1024; i++) {
        uint32_t off = stride_anvil__be32(header + i * 4);
        if (off == 0) continue;
        st->chunks_seen++;
        long sector = (long)(off >> 8);
        uint32_t nsectors = off & 0xFF;
        uint8_t rec[5];
        if (fseek(f, sector * 4096L, SEEK_SET) != 0 || fread(rec, 1, 5, f) != 5) {
            st->bad_chunks++; continue;
        }
        uint32_t clen = stride_anvil__be32(rec);
        uint8_t comp = rec[4];
        if (clen < 1 || (size_t)clen + 4 > (size_t)nsectors * 4096u) {
            st->bad_chunks++; continue;
        }
        uint8_t *payload = (uint8_t *)malloc(clen - 1);
        if (!payload) { st->bad_chunks++; continue; }
        if (fread(payload, 1, clen - 1, f) != clen - 1) {
            free(payload); st->bad_chunks++; continue;
        }
        uint8_t *raw = NULL;
        size_t raw_len = 0;
        int have_raw = 0;
        if (comp == 3) { raw = payload; raw_len = clen - 1; have_raw = 1; payload = NULL; }
        else if (comp == 4)
            have_raw = stride_anvil__lz4_decompress(payload, clen - 1, &raw, &raw_len);
#if defined(STRIDE_NBT_WITH_ZLIB)
        else if (comp == 1 || comp == 2)
            have_raw = stride_anvil__inflate(payload, clen - 1, &raw, &raw_len);
#endif
        free(payload);
        if (!have_raw) { st->bad_chunks++; continue; }
        StrideNbt *root = NULL;
        if (!stride_nbt_parse(raw, raw_len, &root)) {
            free(raw); st->bad_chunks++; continue;
        }
        free(raw);
        int cx = rx * 32 + (i % 32), cz = rz * 32 + (i / 32);
        StrideAnvilStats cst;
        if (stride_anvil_apply_chunk(root, cx, cz, &cst)) {
            st->chunks_loaded++;
            st->sections += cst.sections;
            st->direct_sections += cst.direct_sections;
            st->unknown_entries += cst.unknown_entries;
            any = 1;
        } else {
            st->bad_chunks++;
            st->direct_sections += cst.direct_sections;
        }
        stride_nbt_free(root);
    }
    fclose(f);
    return any;
}

/* ---- world folder (level.dat + spawn region) ---- */

typedef struct {
    int spawn_x, spawn_y, spawn_z;
    int data_version;
    int region_x, region_z;  /* derived from spawn chunk coords */
    char level_name[64];
} StrideAnvilWorldInfo;

static int stride_anvil__floor_div(int a, int b) {
    int q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
    return q;
}

static int stride_anvil__join(char *dst, size_t cap, const char *dir, const char *rel) {
    size_t dlen = strlen(dir);
    int need_slash = dlen > 0 && dir[dlen - 1] != '/' && dir[dlen - 1] != '\\';
    int n = snprintf(dst, cap, "%s%s%s", dir, need_slash ? "/" : "", rel);
    return n >= 0 && (size_t)n < cap;
}

static int stride_anvil__read_all(const char *path, uint8_t **out, size_t *out_len) {
    *out = NULL; *out_len = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long size = ftell(f);
    if (size < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 0; }
    uint8_t *buf = (uint8_t *)malloc(size > 0 ? (size_t)size : 1);
    if (!buf) { fclose(f); return 0; }
    if (size > 0 && fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf); fclose(f); return 0;
    }
    fclose(f);
    *out = buf;
    *out_len = (size_t)size;
    return 1;
}

/* Parse raw (already decompressed) level.dat NBT bytes. Looks for
 * the "Data" compound (falls back to the root), reads DataVersion,
 * LevelName and SpawnX/SpawnY/SpawnZ (defaults 0/64/0), and derives
 * the spawn region coords. Returns 1 on success. */
static int stride_anvil_parse_level_dat(const uint8_t *data, size_t len,
                                        StrideAnvilWorldInfo *info) {
    if (!info) return 0;
    memset(info, 0, sizeof(*info));
    info->spawn_y = 64;
    StrideNbt *root = NULL;
    if (!stride_nbt_parse(data, len, &root)) return 0;
    StrideNbt *d = stride_nbt_find(root, "Data");
    if (!d || d->type != STRIDE_NBT_COMPOUND) d = root;
    info->data_version = stride_nbt_get_int(d, "DataVersion", 0);
    const char *ln = stride_nbt_get_string(d, "LevelName");
    if (ln) {
        size_t n = strlen(ln);
        if (n > sizeof(info->level_name) - 1) n = sizeof(info->level_name) - 1;
        memcpy(info->level_name, ln, n);
        info->level_name[n] = '\0';
    }
    info->spawn_x = stride_nbt_get_int(d, "SpawnX", 0);
    info->spawn_y = stride_nbt_get_int(d, "SpawnY", 64);
    info->spawn_z = stride_nbt_get_int(d, "SpawnZ", 0);
    info->region_x = stride_anvil__floor_div(stride_anvil__floor_div(info->spawn_x, 16), 32);
    info->region_z = stride_anvil__floor_div(stride_anvil__floor_div(info->spawn_z, 16), 32);
    stride_nbt_free(root);
    return 1;
}

/* Load a whole vanilla world directory: parse <dir>/level.dat
 * (gzip/zlib via STRIDE_NBT_WITH_ZLIB, or raw NBT), then apply the
 * spawn region <dir>/region/r.<rx>.<rz>.mca into the world. Info
 * is filled whenever level.dat parsed, even if the region is
 * missing. Returns 1 if the region loaded at least one chunk. */
static int stride_anvil_read_world(const char *world_dir,
                                   StrideAnvilWorldInfo *info,
                                   StrideAnvilStats *st) {
    StrideAnvilWorldInfo dummy_info;
    StrideAnvilStats dummy_st;
    if (!info) info = &dummy_info;
    if (!st) st = &dummy_st;
    memset(&dummy_info, 0, sizeof(dummy_info));
    memset(st, 0, sizeof(*st));
    if (!world_dir) return 0;
    char path[1024];
    if (!stride_anvil__join(path, sizeof(path), world_dir, "level.dat")) return 0;
    uint8_t *bytes = NULL;
    size_t bytes_len = 0;
    if (!stride_anvil__read_all(path, &bytes, &bytes_len)) return 0;
    int have_info = 0;
#if defined(STRIDE_NBT_WITH_ZLIB)
    {
        uint8_t *raw = NULL;
        size_t raw_len = 0;
        if (stride_anvil__inflate(bytes, bytes_len, &raw, &raw_len)) {
            have_info = stride_anvil_parse_level_dat(raw, raw_len, info);
            free(raw);
        }
    }
#endif
    if (!have_info)
        have_info = stride_anvil_parse_level_dat(bytes, bytes_len, info);
    free(bytes);
    if (!have_info) return 0;
    char rel[64];
    snprintf(rel, sizeof(rel), "region/r.%d.%d.mca", info->region_x, info->region_z);
    if (!stride_anvil__join(path, sizeof(path), world_dir, rel)) return 0;
    return stride_anvil_read_region(path, info->region_x, info->region_z, st);
}

/* Write region (rx, rz) from the current world. Only chunks with a
 * non-air block are written. Returns 1 on success. */
static int stride_anvil_write_region(const char *path, int rx, int rz,
                                     StrideAnvilStats *st) {
    StrideAnvilStats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof(*st));
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    uint8_t zeros[8192];
    memset(zeros, 0, sizeof(zeros));
    if (fwrite(zeros, 1, sizeof(zeros), f) != sizeof(zeros)) { fclose(f); return 0; }
    uint32_t offsets[1024];
    uint32_t times_[1024];
    memset(offsets, 0, sizeof(offsets));
    memset(times_, 0, sizeof(times_));
    uint32_t now = (uint32_t)time(NULL);
    int ok = 1;
    long next_sector = 2;
    for (int lz = 0; lz < 32 && ok; lz++)
        for (int lx = 0; lx < 32 && ok; lx++) {
            int cx = rx * 32 + lx, cz = rz * 32 + lz;
            int any_block = 0;
            for (int sy = 0; sy < (WORLD_H >> 4) && !any_block; sy++)
                for (int ly = 0; ly < 16 && !any_block; ly++)
                    for (int lzx = 0; lzx < 16 && !any_block; lzx++)
                        for (int lxx = 0; lxx < 16; lxx++)
                            if (get_block_world(cx * 16 + lxx, sy * 16 + ly,
                                                cz * 16 + lzx) != BLOCK_AIR) {
                                any_block = 1; break;
                            }
            if (!any_block) continue;
            StrideNbt *root = stride_anvil_build_chunk(cx, cz);
            if (!root) { ok = 0; break; }
            StrideNbtBuffer buf;
            memset(&buf, 0, sizeof(buf));
            int wok = stride_nbt_write(root, &buf);
            stride_nbt_free(root);
            if (!wok) { stride_nbt_buffer_free(&buf); ok = 0; break; }
            uint8_t *payload = NULL;
            size_t payload_len = 0;
            uint8_t comp = 3;
            int own_payload = 0;
#if defined(STRIDE_NBT_WITH_ZLIB)
            if (stride_anvil__deflate(buf.data, buf.len, &payload, &payload_len)) {
                comp = 2;
                own_payload = 1;
            }
#endif
            if (!own_payload) { payload = buf.data; payload_len = buf.len; }
            uint32_t total = (uint32_t)payload_len + 1;
            uint32_t nsectors = (total + 4 + 4095) / 4096;
            uint8_t hdr[5];
            stride_anvil__put_be32(hdr, total);
            hdr[4] = comp;
            int idx = lz * 32 + lx;
            offsets[idx] = (uint32_t)((next_sector << 8) | nsectors);
            times_[idx] = now;
            if (fwrite(hdr, 1, 5, f) != 5) ok = 0;
            if (ok && fwrite(payload, 1, payload_len, f) != payload_len) ok = 0;
            static const uint8_t pad4[4096] = {0};
            uint32_t written = payload_len + 5;
            while (ok && written < nsectors * 4096u) {
                uint32_t chunk = nsectors * 4096u - written;
                if (chunk > 4096) chunk = 4096;
                if (fwrite(pad4, 1, chunk, f) != chunk) ok = 0;
                written += chunk;
            }
            if (own_payload) free(payload);
            stride_nbt_buffer_free(&buf);
            next_sector += (long)nsectors;
            st->chunks_seen++;
            st->chunks_loaded++;
            st->sections += (WORLD_H >> 4);
        }
    if (ok) {
        uint8_t hdr[8192];
        memset(hdr, 0, sizeof(hdr));
        for (int i = 0; i < 1024; i++) {
            stride_anvil__put_be32(hdr + i * 4, offsets[i]);
            stride_anvil__put_be32(hdr + 4096 + i * 4, times_[i]);
        }
        if (fseek(f, 0, SEEK_SET) != 0) ok = 0;
        else if (fwrite(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) ok = 0;
    }
    fclose(f);
    return ok;
}

#endif /* STRIDE_ANVIL_H */
