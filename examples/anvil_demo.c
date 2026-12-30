/* anvil_demo.c -- M6 compatibility foundation checks (headless).
 *
 * Phase 1: NBT DOM round-trip over every tag type.
 * Phase 2: a hand-built synthetic vanilla chunk (palette names +
 *          LSB-packed data + sky-light nibble) applied to the world;
 *          unknown palette entries fall back to stone and count.
 * Phase 3: world -> Anvil region file -> clear -> read back;
 *          voxel block checksum must be identical.
 *
 * Build (zlib optional; without it chunks are stored uncompressed):
 *   gcc -O2 -std=c11 -I runtime -DSTRIDE_NBT_WITH_ZLIB \
 *       examples/anvil_demo.c -o anvil_demo -lm -lz
 * Exit code 0 = PASS.
 */
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
static int demo_mkdir(const char *p) { return _mkdir(p) == 0; }
static int demo_rmdir(const char *p) { return _rmdir(p) == 0; }
#else
#include <sys/stat.h>
#include <unistd.h>
static int demo_mkdir(const char *p) { return mkdir(p, 0777) == 0; }
static int demo_rmdir(const char *p) { return rmdir(p) == 0; }
#endif
#include "stride_voxel.h"
#include "stride_nbt.h"
#include "stride_anvil.h"

static int failures = 0;
#define CHECK(cond, what) do { \
    int _ok = (cond); \
    printf("  [%s] %s\n", _ok ? "ok" : "FAIL", (what)); \
    if (!_ok) failures++; \
} while (0)

/* Demo-local packer (independent reimplementation of the 1.16+
 * LSB-first convention) so phase 2 does not just round-trip the
 * header's own packer against itself. */
static void demo_pack(const uint16_t *vals, int bits, int64_t *out, size_t nlongs) {
    memset(out, 0, nlongs * sizeof(int64_t));
    for (int i = 0; i < 4096; i++) {
        size_t bitpos = (size_t)i * (size_t)bits;
        size_t li = bitpos / 64;
        int off = (int)(bitpos % 64);
        uint64_t v = vals[i];
        ((uint64_t *)out)[li] |= v << off;
        if (off + bits > 64) ((uint64_t *)out)[li + 1] |= v >> (64 - off);
    }
}

static int demo_lz4_literals(const uint8_t *src, size_t len,
                             uint8_t **out, size_t *out_len) {
    uint8_t *buf = (uint8_t *)malloc(len + len / 255 + 2);
    if (!buf) return 0;
    size_t o = 0;
    if (len < 15) {
        buf[o++] = (uint8_t)(len << 4);
    } else {
        buf[o++] = 0xF0;
        size_t rem = len - 15;
        while (rem >= 255) { buf[o++] = 255; rem -= 255; }
        buf[o++] = (uint8_t)rem;
    }
    memcpy(buf + o, src, len);
    *out = buf;
    *out_len = o + len;
    return 1;
}

#if defined(STRIDE_NBT_WITH_ZLIB)
static int demo_gzip(const uint8_t *src, size_t len, uint8_t **out, size_t *out_len) {
    size_t cap = len + 1024;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return 0;
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (deflateInit2(&strm, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        free(buf); return 0;
    }
    strm.next_in = (Bytef *)src;
    strm.avail_in = (uInt)len;
    strm.next_out = buf;
    strm.avail_out = (uInt)cap;
    int rc = deflate(&strm, Z_FINISH);
    size_t have = cap - strm.avail_out;
    deflateEnd(&strm);
    if (rc != Z_STREAM_END) { free(buf); return 0; }
    *out = buf;
    *out_len = have;
    return 1;
}
#endif

int main(int argc, char **argv) {
    if (!voxel_world_init()) { printf("FAIL init\n"); return 1; }
    generate_terrain();  /* fills sections; bulk-build gate stays on */

    /* ---- phase 1: NBT all-tag round-trip ---- */
    printf("== phase 1: NBT round-trip ==\n");
    {
        StrideNbt *root = stride_nbt_compound("");
        stride_nbt_add(root, stride_nbt_byte("b", -5));
        stride_nbt_add(root, stride_nbt_short("s", 12345));
        stride_nbt_add(root, stride_nbt_int("i", -1234567));
        stride_nbt_add(root, stride_nbt_long("l", 5000000000LL));
        stride_nbt_add(root, stride_nbt_float("f", 1.5f));
        stride_nbt_add(root, stride_nbt_double("d", -2.25));
        stride_nbt_add(root, stride_nbt_string("str", "hello"));
        uint8_t bytes[4] = {1, 2, 250, 0};
        stride_nbt_add(root, stride_nbt_byte_array("ba", bytes, 4));
        int32_t ints[3] = {7, -8, 9};
        stride_nbt_add(root, stride_nbt_int_array("ia", ints, 3));
        int64_t longs[2] = {11, -22};
        stride_nbt_add(root, stride_nbt_long_array("la", longs, 2));
        StrideNbt *lst = stride_nbt_list("lst", STRIDE_NBT_INT);
        stride_nbt_add(lst, stride_nbt_int(NULL, 3));
        stride_nbt_add(lst, stride_nbt_int(NULL, 4));
        stride_nbt_add(root, lst);
        StrideNbt *pal = stride_nbt_list("palette", STRIDE_NBT_COMPOUND);
        StrideNbt *e0 = stride_nbt_compound(NULL);
        stride_nbt_add(e0, stride_nbt_string("Name", "minecraft:air"));
        stride_nbt_add(pal, e0);
        stride_nbt_add(root, pal);
        StrideNbt *nested = stride_nbt_compound("nested");
        stride_nbt_add(nested, stride_nbt_int("x", 42));
        stride_nbt_add(root, nested);

        StrideNbtBuffer buf;
        memset(&buf, 0, sizeof(buf));
        CHECK(stride_nbt_write(root, &buf), "serialize all tag types");
        StrideNbt *back = NULL;
        CHECK(stride_nbt_parse(buf.data, buf.len, &back) && back != NULL, "parse back");
        if (back) {
            CHECK(stride_nbt_get_byte(back, "b", 0) == -5, "byte value");
            CHECK(stride_nbt_get_short(back, "s", 0) == 12345, "short value");
            CHECK(stride_nbt_get_int(back, "i", 0) == -1234567, "int value");
            CHECK(stride_nbt_get_long(back, "l", 0) == 5000000000LL, "long value");
            StrideNbt *fn = stride_nbt_find(back, "f");
            CHECK(fn && fn->u.f32 == 1.5f, "float value");
            StrideNbt *dn = stride_nbt_find(back, "d");
            CHECK(dn && dn->u.f64 == -2.25, "double value");
            const char *sv = stride_nbt_get_string(back, "str");
            CHECK(sv && strcmp(sv, "hello") == 0, "string value");
            StrideNbt *ba = stride_nbt_find(back, "ba");
            CHECK(ba && ba->u.bytes.len == 4 && ba->u.bytes.data[2] == 250, "byte array");
            StrideNbt *ia = stride_nbt_find(back, "ia");
            CHECK(ia && ia->u.ints.len == 3 && ia->u.ints.data[1] == -8, "int array");
            StrideNbt *la = stride_nbt_find(back, "la");
            CHECK(la && la->u.longs.len == 2 && la->u.longs.data[0] == 11, "long array");
            StrideNbt *el = stride_nbt_find(back, "lst");
            StrideNbt *el1 = el ? stride_nbt_list_get(el, 1) : NULL;
            CHECK(el1 && el1->u.i32 == 4, "list element");
            StrideNbt *pl = stride_nbt_find(back, "palette");
            StrideNbt *pe = pl ? stride_nbt_list_get(pl, 0) : NULL;
            const char *pn = pe ? stride_nbt_get_string(pe, "Name") : NULL;
            CHECK(pn && strcmp(pn, "minecraft:air") == 0, "palette entry name");
            StrideNbt *ne = stride_nbt_find(back, "nested");
            CHECK(ne && stride_nbt_get_int(ne, "x", 0) == 42, "nested compound");
            stride_nbt_free(back);
        }
        stride_nbt_buffer_free(&buf);
        stride_nbt_free(root);
        /* strict parse: truncated input must fail */
        StrideNbtBuffer tiny;
        memset(&tiny, 0, sizeof(tiny));
        StrideNbt *one = stride_nbt_compound("");
        stride_nbt_add(one, stride_nbt_int("x", 1));
        stride_nbt_write(one, &tiny);
        stride_nbt_free(one);
        StrideNbt *bad = NULL;
        CHECK(!stride_nbt_parse(tiny.data, tiny.len - 2, &bad) && bad == NULL,
              "truncated input rejected");
        stride_nbt_buffer_free(&tiny);
    }

    /* ---- phase 2: synthetic vanilla chunk ---- */
    printf("== phase 2: synthetic vanilla chunk ==\n");
    {
        const char *names[4] = { "minecraft:air", "minecraft:grass_block",
                                 "minecraft:stone", "minecraft:made_up_block" };
        uint16_t vals[4096];
        memset(vals, 0, sizeof(vals));
        vals[0] = 1;  /* (0,0,0) -> grass_block */
        vals[1] = 2;  /* (1,0,0) -> stone */
        vals[2] = 3;  /* (2,0,0) -> unknown -> stone fallback */
        int64_t packed[256];
        demo_pack(vals, 4, packed, 256);
        StrideNbt *root = stride_nbt_compound("");
        StrideNbt *sections = stride_nbt_list("sections", STRIDE_NBT_COMPOUND);
        stride_nbt_add(root, sections);
        StrideNbt *sec = stride_nbt_compound(NULL);
        stride_nbt_add(sec, stride_nbt_byte("Y", 1));
        StrideNbt *bs = stride_nbt_compound("block_states");
        stride_nbt_add(sec, bs);
        StrideNbt *pal = stride_nbt_list("palette", STRIDE_NBT_COMPOUND);
        stride_nbt_add(bs, pal);
        for (int i = 0; i < 4; i++) {
            StrideNbt *e = stride_nbt_compound(NULL);
            stride_nbt_add(e, stride_nbt_string("Name", names[i]));
            if (i == 2) {
                StrideNbt *pr = stride_nbt_compound("Properties");
                stride_nbt_add(pr, stride_nbt_string("facing", "north"));
                stride_nbt_add(e, pr);
            }
            stride_nbt_add(pal, e);
        }
        stride_nbt_add(bs, stride_nbt_long_array("data", packed, 256));
        uint8_t sky[2048];
        memset(sky, 0, sizeof(sky));
        sky[33 >> 1] = (uint8_t)(15 << 4);  /* idx 33 = (lx=1, ly=0, lz=2), odd -> high nibble */
        stride_nbt_add(sec, stride_nbt_byte_array("sky_light", sky, sizeof(sky)));
        stride_nbt_add(sections, sec);

        StrideAnvilStats st;
        CHECK(stride_anvil_apply_chunk(root, 0, 0, &st) == 1, "chunk applied");
        CHECK(st.unknown_entries == 1, "unknown palette entry counted");
        CHECK(st.property_entries == 1, "palette Properties counted (not interpreted)");
        CHECK(get_block_world(0, 16, 0) == BLOCK_GRASS, "grass_block -> GRASS");
        CHECK(get_block_world(1, 16, 0) == BLOCK_STONE, "stone -> STONE");
        CHECK(get_block_world(2, 16, 0) == BLOCK_STONE, "unknown -> STONE fallback");
        CHECK(get_sky_world(1, 16, 2) == 15, "sky nibble imported");
        stride_nbt_free(root);
    }

    /* ---- phase 3: world -> region -> clear -> read back ---- */
    printf("== phase 3: region round-trip ==\n");
    {
        set_block_world(16, 5, 3, BLOCK_LAMP);
        set_block_world(17, 5, 3, BLOCK_GLASS);
        set_block_world(20, 9, 20, BLOCK_PLANKS);
        set_block_world(21, 9, 20, BLOCK_WOOD);
        uint64_t before = voxel_block_checksum();
        const char *path = argc >= 2 ? argv[1] : "stride_anvil_demo_region.mca";
        StrideAnvilStats wst;
        CHECK(stride_anvil_write_region(path, 0, 0, &wst) == 1, "region written");
        CHECK(wst.chunks_loaded >= 1, "at least one chunk written");
        for (int x = 0; x < WORLD_W; x++)
            for (int z = 0; z < WORLD_D; z++)
                for (int y = 0; y < WORLD_H; y++)
                    set_block_world(x, y, z, BLOCK_AIR);
        CHECK(voxel_block_checksum() != before, "world cleared (checksum moved)");
        StrideAnvilStats rst;
        CHECK(stride_anvil_read_region(path, 0, 0, &rst) == 1, "region read back");
        CHECK(voxel_block_checksum() == before, "block checksum identical after round-trip");
        CHECK(get_block_world(16, 5, 3) == BLOCK_LAMP, "lamp survived round-trip");
        CHECK(get_block_world(0, 16, 0) == BLOCK_GRASS, "synthetic grass survived round-trip");
        if (argc < 2) remove(path);  /* argv[1]: keep fixture region file */
    }

    /* ---- phase 4: registry name round-trip (canonical ids) ---- */
    printf("== phase 4: registry round-trip ==\n");
    {
        int rt_ok = 1;
        for (int id = 0; id < 35; id++) {
            const char *nm = stride_anvil_name_from_block(id);
            if (stride_anvil_block_from_name(nm) != id) rt_ok = 0;
        }
        CHECK(rt_ok, "all 35 canonical blocks name round-trip");
        CHECK(stride_anvil_block_from_name("minecraft:deepslate") == BLOCK_DEEPSLATE,
              "deepslate exact (not lossy)");
        CHECK(stride_anvil_block_from_name("spruce_log") == BLOCK_WOOD,
              "unprefixed spruce_log -> WOOD");
        CHECK(stride_anvil_block_from_name("minecraft:bedrock") == BLOCK_BEDROCK,
              "bedrock exact");
    }

    /* ---- phase 5: LZ4 block decompression + type-4 region ---- */
    printf("== phase 5: LZ4 chunks ==\n");
    {
        /* fixed vector: match + extended match + final literals */
        const uint8_t vec[] = { 0x30, 'a', 'b', 'c', 0x03, 0x00,
                                0x0F, 0x03, 0x00, 0x01,
                                0x30, 'x', 'y', 'z' };
        char expect[30];
        for (int i = 0; i < 27; i++) expect[i] = (char)('a' + (i % 3));
        memcpy(expect + 27, "xyz", 3);
        uint8_t *out = NULL;
        size_t out_len = 0;
        CHECK(stride_anvil__lz4_decompress(vec, sizeof(vec), &out, &out_len) == 1
              && out_len == 30 && memcmp(out, expect, 30) == 0,
              "lz4 match/extended-match vector");
        free(out);
        /* literal-length extension: 20 literals */
        const char *twenty = "0123456789abcdefghij";
        uint8_t vec2[32];
        vec2[0] = 0xF0; vec2[1] = 5;
        memcpy(vec2 + 2, twenty, 20);
        out = NULL; out_len = 0;
        CHECK(stride_anvil__lz4_decompress(vec2, 22, &out, &out_len) == 1
              && out_len == 20 && memcmp(out, twenty, 20) == 0,
              "lz4 literal-extension vector");
        free(out);
        /* corrupt: zero offset, and truncated vector */
        const uint8_t bad_off[] = { 0x10, 'a', 0x00, 0x00 };
        out = NULL; out_len = 0;
        CHECK(stride_anvil__lz4_decompress(bad_off, sizeof(bad_off), &out, &out_len) == 0,
              "lz4 zero offset rejected");
        out = NULL; out_len = 0;
        CHECK(stride_anvil__lz4_decompress(vec, sizeof(vec) - 1, &out, &out_len) == 0,
              "lz4 truncated input rejected");
        /* region integration: chunk stored as compression type 4 */
        set_block_world(3, 20, 3, BLOCK_BEDROCK);
        StrideNbt *root = stride_anvil_build_chunk(0, 0);
        StrideNbtBuffer buf;
        memset(&buf, 0, sizeof(buf));
        CHECK(root && stride_nbt_write(root, &buf), "lz4 fixture NBT serialized");
        stride_nbt_free(root);
        uint8_t *compd = NULL;
        size_t comp_len = 0;
        CHECK(demo_lz4_literals(buf.data, buf.len, &compd, &comp_len) == 1,
              "lz4 fixture compressed (literals)");
        stride_nbt_buffer_free(&buf);
        const char *path = "stride_anvil_demo_lz4.mca";
        FILE *f = fopen(path, "wb");
        CHECK(f != NULL, "lz4 region file created");
        if (f) {
            uint8_t zeros[4096];
            memset(zeros, 0, sizeof(zeros));
            uint32_t total = (uint32_t)comp_len + 1;
            uint32_t nsectors = (total + 4 + 4095) / 4096;
            fwrite(zeros, 1, 4096, f);
            fwrite(zeros, 1, 4096, f);
            uint8_t hdr[5];
            hdr[0] = (uint8_t)(total >> 24); hdr[1] = (uint8_t)(total >> 16);
            hdr[2] = (uint8_t)(total >> 8); hdr[3] = (uint8_t)total;
            hdr[4] = 4;
            fwrite(hdr, 1, 5, f);
            fwrite(compd, 1, comp_len, f);
            uint32_t written = comp_len + 5;
            while (written < nsectors * 4096u) {
                uint32_t chunk = nsectors * 4096u - written;
                if (chunk > 4096) chunk = 4096;
                fwrite(zeros, 1, chunk, f);
                written += chunk;
            }
            uint32_t off = (2u << 8) | nsectors;
            uint8_t oh[4] = { (uint8_t)(off >> 24), (uint8_t)(off >> 16),
                              (uint8_t)(off >> 8), (uint8_t)off };
            fseek(f, 0, SEEK_SET);
            fwrite(oh, 1, 4, f);
            fclose(f);
        }
        free(compd);
        set_block_world(3, 20, 3, BLOCK_AIR);
        StrideAnvilStats rst;
        CHECK(stride_anvil_read_region(path, 0, 0, &rst) == 1 && rst.chunks_loaded == 1,
              "type-4 region chunk loaded");
        CHECK(get_block_world(3, 20, 3) == BLOCK_BEDROCK, "lz4 chunk content applied");
        remove(path);
    }

    /* ---- phase 6: world folder (level.dat + spawn region) ---- */
    printf("== phase 6: world folder ==\n");
    {
        demo_mkdir("stride_test_world");
        demo_mkdir("stride_test_world/region");
        StrideAnvilStats wst;
        CHECK(stride_anvil_write_region("stride_test_world/region/r.0.0.mca",
                                        0, 0, &wst) == 1, "world region written");
        StrideNbt *root = stride_nbt_compound("");
        StrideNbt *data = stride_nbt_compound("Data");
        stride_nbt_add(root, data);
        stride_nbt_add(data, stride_nbt_int("DataVersion", 1234));
        stride_nbt_add(data, stride_nbt_string("LevelName", "Demo World"));
        stride_nbt_add(data, stride_nbt_int("SpawnX", 8));
        stride_nbt_add(data, stride_nbt_int("SpawnY", 21));
        stride_nbt_add(data, stride_nbt_int("SpawnZ", 8));
        StrideNbtBuffer buf;
        memset(&buf, 0, sizeof(buf));
        CHECK(stride_nbt_write(root, &buf), "level.dat NBT serialized");
        stride_nbt_free(root);
        int wrote = 0;
        {
            FILE *f = fopen("stride_test_world/level.dat", "wb");
            if (f) {
#if defined(STRIDE_NBT_WITH_ZLIB)
                uint8_t *gz = NULL;
                size_t gz_len = 0;
                if (demo_gzip(buf.data, buf.len, &gz, &gz_len)) {
                    wrote = fwrite(gz, 1, gz_len, f) == gz_len;
                    free(gz);
                }
#else
                wrote = fwrite(buf.data, 1, buf.len, f) == buf.len;
#endif
                fclose(f);
            }
        }
        stride_nbt_buffer_free(&buf);
        CHECK(wrote, "level.dat written (gzipped when zlib built in)");
        StrideAnvilWorldInfo info;
        StrideAnvilStats rst;
        CHECK(stride_anvil_read_world("stride_test_world", &info, &rst) == 1,
              "world folder loaded");
        CHECK(info.data_version == 1234 && info.spawn_x == 8 && info.spawn_y == 21
              && info.spawn_z == 8 && info.region_x == 0 && info.region_z == 0
              && strcmp(info.level_name, "Demo World") == 0,
              "level.dat fields parsed");
        CHECK(rst.chunks_loaded >= 1, "spawn region chunks applied");
        /* negative spawn -> floor-divided region coords */
        StrideNbt *r2 = stride_nbt_compound("");
        StrideNbt *d2 = stride_nbt_compound("Data");
        stride_nbt_add(r2, d2);
        stride_nbt_add(d2, stride_nbt_int("SpawnX", -100));
        stride_nbt_add(d2, stride_nbt_int("SpawnZ", 600));
        StrideNbtBuffer b2;
        memset(&b2, 0, sizeof(b2));
        stride_nbt_write(r2, &b2);
        stride_nbt_free(r2);
        StrideAnvilWorldInfo info2;
        CHECK(stride_anvil_parse_level_dat(b2.data, b2.len, &info2) == 1
              && info2.region_x == -1 && info2.region_z == 1,
              "negative spawn region coords floor-divide");
        stride_nbt_buffer_free(&b2);
        if (argc < 2) {
            remove("stride_test_world/region/r.0.0.mca");
            remove("stride_test_world/level.dat");
            demo_rmdir("stride_test_world/region");
            demo_rmdir("stride_test_world");
        }
    }

    if (failures == 0) printf("anvil_demo PASS\n");
    else printf("anvil_demo FAIL (%d failures)\n", failures);
    return failures ? 1 : 0;
}
