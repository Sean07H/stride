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

    if (failures == 0) printf("anvil_demo PASS\n");
    else printf("anvil_demo FAIL (%d failures)\n", failures);
    return failures ? 1 : 0;
}
