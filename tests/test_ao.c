#define STRIDE_WORLD_CHUNKS_X 8
#define STRIDE_WORLD_CHUNKS_Z 8
#define STRIDE_CHUNK_SIZE 16
#define STRIDE_WORLD_HEIGHT 64
#define STRIDE_QUAD_SMALL 1
#define STRIDE_GREEDY_MESH 1
#include "stride_voxel.h"

static int find_ao(int x, int y, int z, int face) {
    Section *sec = &g_sections[sec_offset(0, 0, 0)];
    for (size_t i = 0; i < sec->quad_count; i++) {
        uint64_t q = sec->quads[i];
        int qx = (int)(q & 0x1FFFu), qy = (int)((q >> 13) & 0x1FFu), qz = (int)((q >> 22) & 0x1FFFu);
        int qf = (int)((q >> 43) & 7u);
        if (qx == x && qy == y && qz == z && qf == face) return (int)((q >> 60) & 15u);
    }
    return -1;
}

int main(void) {
    if (!voxel_world_init()) { printf("FAIL init\n"); return 1; }
    /* A at (5,5,5); +x face (f=0) neighbour layer x=6.
       Occluders at (6,5,6) [c1/c2 side1] and (6,6,5) [c2/c3 side2]
       -> corner c2 (su=+,sv=+) occluded, others lit: mask 0b1011. */
    set_block_world(5, 5, 5, BLOCK_STONE);
    set_block_world(6, 5, 6, BLOCK_STONE);
    set_block_world(6, 6, 5, BLOCK_STONE);
    /* Control B at (10,10,10): no occluders anywhere -> mask 0xF. */
    set_block_world(10, 10, 10, BLOCK_STONE);

    int direct = face_ao_mask(5, 5, 5, 0);
    printf("direct face_ao_mask(A,+x) = %d (want 11)\n", direct);
    if (direct != 11) { printf("FAIL direct\n"); return 1; }
    if (face_ao_mask(10, 10, 10, 0) != 15) { printf("FAIL control direct\n"); return 1; }

    Section *sec = &g_sections[sec_offset(0, 0, 0)];
    sec->quad_count = 0;
    mesh_section_bitrow(0, 0, 0);
    int aoA = find_ao(5, 5, 5, 0), aoB = find_ao(10, 10, 10, 0);
    printf("bitrow: A=%d (want 11) B=%d (want 15)\n", aoA, aoB);
    if (aoA != 11 || aoB != 15) { printf("FAIL bitrow\n"); return 1; }

    sec->quad_count = 0;
    mesh_section_greedy(0, 0, 0);
    aoA = find_ao(5, 5, 5, 0); aoB = find_ao(10, 10, 10, 0);
    printf("greedy: A=%d (want 11) B=%d (want 15)\n", aoA, aoB);
    if (aoA != 11 || aoB != 15) { printf("FAIL greedy\n"); return 1; }

    printf("PASS AO test\n");
    return 0;
}
