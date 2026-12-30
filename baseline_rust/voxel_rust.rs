// Optimized Rust baseline for the Stride voxel workload.
//
// This is a competent, performance-oriented Rust implementation of the
// exact same demo (terrain, skylight, meshing, village structures, and
// the 100-round building simulation) with the same checksums. It is the
// bar Stride has to beat: palette chunks, packed skylight nibbles,
// dirty-chunk light regions and per-chunk mesh buffers, parallel
// meshing with scoped threads. It deliberately does NOT use the
// Horizon-style specializations (slab-uniform early-outs, padded
// border runs, opacity bit-rows) that Stride v0.3 adds.
//
// Build: rustc -O -C target-cpu=native -C lto=fat -C codegen-units=1 \
//          -C panic=abort --edition 2021 voxel_rust.rs -o voxel_rust

use std::time::Instant;

const CHUNKS_X: usize = 8;
const CHUNKS_Z: usize = 8;
const CS: usize = 16;
const WORLD_H: usize = 64;
const WORLD_W: usize = CHUNKS_X * CS;
const WORLD_D: usize = CHUNKS_Z * CS;
const CHUNK_CELLS: usize = CS * CS * WORLD_H;
const NCHUNKS: usize = CHUNKS_X * CHUNKS_Z;

const AIR: u16 = 0;
const GRASS: u16 = 1;
const DIRT: u16 = 2;
const STONE: u16 = 3;
const WOOD: u16 = 4;
const LEAVES: u16 = 5;
const GLASS: u16 = 6;
const PLANKS: u16 = 7;
const SAND: u16 = 8;
const BRICK: u16 = 9;
const LAMP: u16 = 10;

#[inline(always)]
fn is_opaque(id: u16) -> bool {
    id != AIR && id != LEAVES && id != GLASS
}

#[inline(always)]
fn face_visible(cur: u16, neighbor: u16) -> bool {
    if cur == AIR {
        return false;
    }
    if cur == GLASS {
        return neighbor != GLASS && !is_opaque(neighbor);
    }
    if is_opaque(cur) {
        return !is_opaque(neighbor);
    }
    neighbor == AIR || neighbor == GLASS
}

fn block_color(id: u16) -> (u8, u8, u8) {
    match id {
        GRASS => (106, 176, 64),
        DIRT => (134, 96, 67),
        STONE => (128, 128, 128),
        WOOD => (102, 82, 50),
        LEAVES => (58, 122, 42),
        GLASS => (190, 225, 232),
        PLANKS => (168, 132, 78),
        SAND => (219, 206, 158),
        BRICK => (150, 97, 83),
        LAMP => (255, 214, 120),
        _ => (200, 80, 200),
    }
}

fn splitmix64(mut x: u64) -> u64 {
    x = x.wrapping_add(0x9e3779b97f4a7c15);
    x = (x ^ (x >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)).wrapping_mul(0x94d049bb133111eb);
    x ^ (x >> 31)
}

fn world_hash2(x: i32, z: i32, seed: u32) -> u32 {
    let mut h = seed ^ ((x as u32).wrapping_mul(374761393)) ^ ((z as u32).wrapping_mul(668265263));
    h = (h ^ (h >> 13)).wrapping_mul(1274126177);
    h ^ (h >> 16)
}

fn world_hash3(x: i32, y: i32, z: i32, seed: u32) -> u32 {
    let mut h = seed
        ^ ((x as u32).wrapping_mul(374761393))
        ^ ((y as u32).wrapping_mul(2246822519))
        ^ ((z as u32).wrapping_mul(668265263));
    h = (h ^ (h >> 13)).wrapping_mul(1274126177);
    h ^ (h >> 16)
}

fn world_vnoise(x: f32, z: f32, seed: u32) -> f32 {
    let xi = x.floor() as i32;
    let zi = z.floor() as i32;
    let xf = x - xi as f32;
    let zf = z - zi as f32;
    let u = xf * xf * (3.0 - 2.0 * xf);
    let v = zf * zf * (3.0 - 2.0 * zf);
    let a = (world_hash2(xi, zi, seed) >> 8) as f32 * (1.0 / 16777216.0);
    let b = (world_hash2(xi + 1, zi, seed) >> 8) as f32 * (1.0 / 16777216.0);
    let c = (world_hash2(xi, zi + 1, seed) >> 8) as f32 * (1.0 / 16777216.0);
    let d = (world_hash2(xi + 1, zi + 1, seed) >> 8) as f32 * (1.0 / 16777216.0);
    a + (b - a) * u + (c - a) * v + (a - b - c + d) * u * v
}

fn terrain_height_at(x: i32, z: i32) -> i32 {
    let n = 0.65 * world_vnoise(x as f32 * 0.045, z as f32 * 0.045, 1337)
        + 0.35 * world_vnoise(x as f32 * 0.17, z as f32 * 0.17, 99991);
    let mut h = 18 + (n * 22.0) as i32;
    if h < 8 {
        h = 8;
    }
    if h > WORLD_H as i32 - 16 {
        h = WORLD_H as i32 - 16;
    }
    h
}

#[derive(Clone, Copy, Default)]
#[repr(C)]
struct Vertex {
    x: i16,
    y: i16,
    z: i16,
    r: u8,
    g: u8,
    b: u8,
    sky: u8,
    face: u8,
    pad: [u8; 2],
}

struct Chunk {
    palette: [u16; 128],
    palette_count: u16,
    indices: Vec<u8>,
    sky: Vec<u8>,
    glow: Vec<u8>,
}

struct World {
    chunks: Vec<Chunk>,
    meshes: Vec<Vec<Vertex>>,
    mesh_dirty: Vec<bool>,
    light_dirty: Vec<bool>,
    queue: Vec<u32>,
    counting: bool,
    edit_attempts: u64,
    edit_changes: u64,
    last_light_ms: f64,
    last_mesh_ms: f64,
    sim_edit_ms: f64,
    sim_update_ms: f64,
    sim_light_ms: f64,
    sim_mesh_ms: f64,
}

#[inline(always)]
fn chunk_offset(cx: usize, cz: usize) -> usize {
    cz * CHUNKS_X + cx
}

#[inline(always)]
fn cell_index(lx: usize, y: usize, lz: usize) -> usize {
    ((y * CS) + lz) * CS + lx
}

impl World {
    fn new() -> World {
        let mut chunks = Vec::with_capacity(NCHUNKS);
        for _ in 0..NCHUNKS {
            let mut palette = [0u16; 128];
            palette[0] = AIR;
            chunks.push(Chunk {
                palette,
                palette_count: 1,
                indices: vec![0; CHUNK_CELLS],
                sky: vec![0; (CHUNK_CELLS + 1) / 2],
                glow: vec![0; (CHUNK_CELLS + 1) / 2],
            });
        }
        World {
            chunks,
            meshes: (0..NCHUNKS).map(|_| Vec::with_capacity(1024)).collect(),
            mesh_dirty: vec![false; NCHUNKS],
            light_dirty: vec![false; NCHUNKS],
            queue: Vec::new(),
            counting: false,
            edit_attempts: 0,
            edit_changes: 0,
            last_light_ms: 0.0,
            last_mesh_ms: 0.0,
            sim_edit_ms: 0.0,
            sim_update_ms: 0.0,
            sim_light_ms: 0.0,
            sim_mesh_ms: 0.0,
        }
    }

    fn counting_reset(&mut self) {
        self.counting = false;
        self.edit_attempts = 0;
        self.edit_changes = 0;
    }
    fn counting_begin(&mut self) {
        self.counting = true;
    }
    fn counting_end(&mut self) {
        self.counting = false;
    }

    #[inline]
    fn palette_find_or_add(&mut self, ci: usize, id: u16) -> usize {
        let ch = &mut self.chunks[ci];
        for i in 0..ch.palette_count as usize {
            if ch.palette[i] == id {
                return i;
            }
        }
        if ch.palette_count as usize >= 128 {
            return 0;
        }
        let idx = ch.palette_count as usize;
        ch.palette[idx] = id;
        ch.palette_count += 1;
        idx
    }

    #[inline(always)]
    fn chunk_block(&self, ci: usize, lx: usize, y: usize, lz: usize) -> u16 {
        let ch = &self.chunks[ci];
        ch.palette[ch.indices[cell_index(lx, y, lz)] as usize]
    }

    #[inline]
    fn get_block(&self, x: i32, y: i32, z: i32) -> u16 {
        if y < 0 {
            return STONE;
        }
        if y >= WORLD_H as i32 || x < 0 || x >= WORLD_W as i32 || z < 0 || z >= WORLD_D as i32 {
            return AIR;
        }
        let (x, y, z) = (x as usize, y as usize, z as usize);
        self.chunk_block(chunk_offset(x / CS, z / CS), x % CS, y, z % CS)
    }

    #[inline]
    fn mark_dirty(&mut self, cx: i32, cz: i32) {
        if cx < 0 || cz < 0 || cx >= CHUNKS_X as i32 || cz >= CHUNKS_Z as i32 {
            return;
        }
        let i = chunk_offset(cx as usize, cz as usize);
        self.mesh_dirty[i] = true;
        self.light_dirty[i] = true;
    }

    #[inline]
    fn mark_mesh_dirty(&mut self, cx: usize, cz: usize) {
        self.mesh_dirty[chunk_offset(cx, cz)] = true;
    }

    fn set_block(&mut self, x: i32, y: i32, z: i32, id: u16) -> bool {
        if x < 0 || x >= WORLD_W as i32 || z < 0 || z >= WORLD_D as i32 || y < 0 || y >= WORLD_H as i32 {
            return false;
        }
        if self.counting {
            self.edit_attempts += 1;
        }
        let (x, y, z) = (x as usize, y as usize, z as usize);
        let (cx, cz) = (x / CS, z / CS);
        let (lx, lz) = (x % CS, z % CS);
        let ci = chunk_offset(cx, cz);
        let idx = cell_index(lx, y, lz);
        let old_idx = self.chunks[ci].indices[idx] as usize;
        let old = self.chunks[ci].palette[old_idx];
        if old == id {
            return false;
        }
        let new_idx = self.palette_find_or_add(ci, id);
        self.chunks[ci].indices[idx] = new_idx as u8;
        self.mark_dirty(cx as i32, cz as i32);
        if lx == 0 {
            self.mark_dirty(cx as i32 - 1, cz as i32);
        }
        if lx == CS - 1 {
            self.mark_dirty(cx as i32 + 1, cz as i32);
        }
        if lz == 0 {
            self.mark_dirty(cx as i32, cz as i32 - 1);
        }
        if lz == CS - 1 {
            self.mark_dirty(cx as i32, cz as i32 + 1);
        }
        if self.counting {
            self.edit_changes += 1;
        }
        true
    }

    #[inline(always)]
    fn chunk_get_sky(&self, ci: usize, lx: usize, y: usize, lz: usize) -> u8 {
        let idx = cell_index(lx, y, lz);
        let byte = self.chunks[ci].sky[idx >> 1];
        if idx & 1 == 1 {
            byte >> 4
        } else {
            byte & 15
        }
    }

    #[inline(always)]
    fn chunk_set_sky(&mut self, ci: usize, lx: usize, y: usize, lz: usize, v: u8) {
        let idx = cell_index(lx, y, lz);
        let byte = &mut self.chunks[ci].sky[idx >> 1];
        if idx & 1 == 1 {
            *byte = (*byte & 0x0F) | (v << 4);
        } else {
            *byte = (*byte & 0xF0) | (v & 15);
        }
    }

    #[inline]
    fn get_sky(&self, x: i32, y: i32, z: i32) -> u8 {
        if y >= WORLD_H as i32 {
            return 15;
        }
        if y < 0 || x < 0 || x >= WORLD_W as i32 || z < 0 || z >= WORLD_D as i32 {
            return 0;
        }
        let (x, y, z) = (x as usize, y as usize, z as usize);
        self.chunk_get_sky(chunk_offset(x / CS, z / CS), x % CS, y, z % CS)
    }

    fn set_sky(&mut self, x: i32, y: i32, z: i32, v: u8) {
        if x < 0 || x >= WORLD_W as i32 || z < 0 || z >= WORLD_D as i32 || y < 0 || y >= WORLD_H as i32 {
            return;
        }
        let (xu, yu, zu) = (x as usize, y as usize, z as usize);
        let (cx, cz) = (xu / CS, zu / CS);
        let ci = chunk_offset(cx, cz);
        if self.chunk_get_sky(ci, xu % CS, yu, zu % CS) == v {
            return;
        }
        self.chunk_set_sky(ci, xu % CS, yu, zu % CS, v);
        self.mark_mesh_dirty(cx, cz);
    }

    #[inline(always)]
    fn chunk_get_glow(&self, ci: usize, lx: usize, y: usize, lz: usize) -> u8 {
        let idx = cell_index(lx, y, lz);
        let byte = self.chunks[ci].glow[idx >> 1];
        if idx & 1 == 1 {
            byte >> 4
        } else {
            byte & 15
        }
    }

    #[inline(always)]
    fn chunk_set_glow(&mut self, ci: usize, lx: usize, y: usize, lz: usize, v: u8) {
        let idx = cell_index(lx, y, lz);
        let byte = &mut self.chunks[ci].glow[idx >> 1];
        if idx & 1 == 1 {
            *byte = (*byte & 0x0F) | (v << 4);
        } else {
            *byte = (*byte & 0xF0) | (v & 15);
        }
    }

    #[inline]
    fn get_glow(&self, x: i32, y: i32, z: i32) -> u8 {
        if y < 0 || y >= WORLD_H as i32 || x < 0 || x >= WORLD_W as i32 || z < 0 || z >= WORLD_D as i32 {
            return 0;
        }
        let (x, y, z) = (x as usize, y as usize, z as usize);
        self.chunk_get_glow(chunk_offset(x / CS, z / CS), x % CS, y, z % CS)
    }

    fn set_glow(&mut self, x: i32, y: i32, z: i32, v: u8) {
        if x < 0 || x >= WORLD_W as i32 || z < 0 || z >= WORLD_D as i32 || y < 0 || y >= WORLD_H as i32 {
            return;
        }
        let (xu, yu, zu) = (x as usize, y as usize, z as usize);
        let (cx, cz) = (xu / CS, zu / CS);
        let ci = chunk_offset(cx, cz);
        if self.chunk_get_glow(ci, xu % CS, yu, zu % CS) == v {
            return;
        }
        self.chunk_set_glow(ci, xu % CS, yu, zu % CS, v);
        self.mark_mesh_dirty(cx, cz);
    }

    #[inline]
    fn queue_push(&mut self, x: i32, y: i32, z: i32) {
        self.queue
            .push(((y as u32 & 255) << 16) | ((z as u32 & 255) << 8) | (x as u32 & 255));
    }

    #[inline]
    fn light_try_spread(&mut self, x: i32, y: i32, z: i32, cur_sky: i32) {
        if x < 0 || x >= WORLD_W as i32 || z < 0 || z >= WORLD_D as i32 || y < 0 || y >= WORLD_H as i32 {
            return;
        }
        if is_opaque(self.get_block(x, y, z)) {
            return;
        }
        let desired = cur_sky - 1;
        if desired <= 0 || desired <= self.get_sky(x, y, z) as i32 {
            return;
        }
        self.set_sky(x, y, z, desired as u8);
        self.queue_push(x, y, z);
    }

    fn light_bfs(&mut self) {
        const DX: [i32; 6] = [1, -1, 0, 0, 0, 0];
        const DY: [i32; 6] = [0, 0, 1, -1, 0, 0];
        const DZ: [i32; 6] = [0, 0, 0, 0, 1, -1];
        let mut head = 0usize;
        while head < self.queue.len() {
            let code = self.queue[head];
            head += 1;
            let x = (code & 255) as i32;
            let z = ((code >> 8) & 255) as i32;
            let y = ((code >> 16) & 255) as i32;
            let cur = self.get_sky(x, y, z) as i32;
            if cur <= 1 {
                continue;
            }
            for d in 0..6 {
                self.light_try_spread(x + DX[d], y + DY[d], z + DZ[d], cur);
            }
        }
        self.queue.clear();
    }

    #[inline]
    fn glow_try_spread(&mut self, x: i32, y: i32, z: i32, cur_glow: i32) {
        if x < 0 || x >= WORLD_W as i32 || z < 0 || z >= WORLD_D as i32 || y < 0 || y >= WORLD_H as i32 {
            return;
        }
        if is_opaque(self.get_block(x, y, z)) {
            return;
        }
        let desired = cur_glow - 1;
        if desired <= 0 || desired <= self.get_glow(x, y, z) as i32 {
            return;
        }
        self.set_glow(x, y, z, desired as u8);
        self.queue_push(x, y, z);
    }

    fn glow_bfs(&mut self) {
        const DX: [i32; 6] = [1, -1, 0, 0, 0, 0];
        const DY: [i32; 6] = [0, 0, 1, -1, 0, 0];
        const DZ: [i32; 6] = [0, 0, 0, 0, 1, -1];
        let mut head = 0usize;
        while head < self.queue.len() {
            let code = self.queue[head];
            head += 1;
            let x = (code & 255) as i32;
            let z = ((code >> 8) & 255) as i32;
            let y = ((code >> 16) & 255) as i32;
            let cur = self.get_glow(x, y, z) as i32;
            if cur <= 1 {
                continue;
            }
            for d in 0..6 {
                self.glow_try_spread(x + DX[d], y + DY[d], z + DZ[d], cur);
            }
        }
        self.queue.clear();
    }

    // Full blocklight recompute (lamp-seeded BFS), in the same
    // recompute-from-scratch style as this baseline's skylight
    // region updates. Chunks whose glow changed (either direction)
    // are marked mesh-dirty so the combined bake stays fresh.
    fn glow_recompute_full(&mut self) {
        let mut had_glow = vec![false; NCHUNKS];
        for (ci, ch) in self.chunks.iter_mut().enumerate() {
            had_glow[ci] = ch.glow.iter().any(|&b| b != 0);
            for b in ch.glow.iter_mut() {
                *b = 0;
            }
        }
        self.queue.clear();
        for ci in 0..NCHUNKS {
            let cx = ci % CHUNKS_X;
            let cz = ci / CHUNKS_X;
            for y in 0..WORLD_H {
                for lz in 0..CS {
                    for lx in 0..CS {
                        if self.chunk_block(ci, lx, y, lz) == LAMP {
                            self.chunk_set_glow(ci, lx, y, lz, 15);
                            self.queue_push((cx * CS + lx) as i32, y as i32, (cz * CS + lz) as i32);
                        }
                    }
                }
            }
        }
        self.glow_bfs();
        for ci in 0..NCHUNKS {
            if had_glow[ci] || self.chunks[ci].glow.iter().any(|&b| b != 0) {
                self.mark_mesh_dirty(ci % CHUNKS_X, ci / CHUNKS_X);
            }
        }
    }

    fn light_seed_columns(&mut self, cx0: i32, cz0: i32, cx1: i32, cz1: i32) {
        for cz in cz0..=cz1 {
            for cx in cx0..=cx1 {
                let ci = chunk_offset(cx as usize, cz as usize);
                let wx0 = cx as usize * CS;
                let wz0 = cz as usize * CS;
                for lz in 0..CS {
                    for lx in 0..CS {
                        let mut open = true;
                        for y in (0..WORLD_H).rev() {
                            let id = self.chunk_block(ci, lx, y, lz);
                            if is_opaque(id) {
                                open = false;
                            } else if open {
                                self.chunk_set_sky(ci, lx, y, lz, 15);
                                self.queue_push((wx0 + lx) as i32, y as i32, (wz0 + lz) as i32);
                            }
                        }
                    }
                }
            }
        }
    }

    fn sunlight_full(&mut self) {
        for ch in self.chunks.iter_mut() {
            for b in ch.sky.iter_mut() {
                *b = 0;
            }
        }
        self.queue.clear();
        self.light_seed_columns(0, 0, CHUNKS_X as i32 - 1, CHUNKS_Z as i32 - 1);
        self.light_bfs();
        self.glow_recompute_full();
    }

    fn light_recompute_region(&mut self, mut cx0: i32, mut cz0: i32, mut cx1: i32, mut cz1: i32) {
        if cx0 < 0 {
            cx0 = 0;
        }
        if cz0 < 0 {
            cz0 = 0;
        }
        if cx1 >= CHUNKS_X as i32 {
            cx1 = CHUNKS_X as i32 - 1;
        }
        if cz1 >= CHUNKS_Z as i32 {
            cz1 = CHUNKS_Z as i32 - 1;
        }
        for cz in cz0..=cz1 {
            for cx in cx0..=cx1 {
                let ci = chunk_offset(cx as usize, cz as usize);
                for b in self.chunks[ci].sky.iter_mut() {
                    *b = 0;
                }
            }
        }
        self.queue.clear();
        self.light_seed_columns(cx0, cz0, cx1, cz1);
        let x_lo = cx0 as usize * CS;
        let x_hi = (cx1 as usize + 1) * CS - 1;
        let z_lo = cz0 as usize * CS;
        let z_hi = (cz1 as usize + 1) * CS - 1;
        if x_lo > 0 {
            for z in z_lo..=z_hi {
                for y in 0..WORLD_H {
                    if self.get_sky(x_lo as i32 - 1, y as i32, z as i32) > 0 {
                        self.queue_push(x_lo as i32 - 1, y as i32, z as i32);
                    }
                }
            }
        }
        if x_hi < WORLD_W - 1 {
            for z in z_lo..=z_hi {
                for y in 0..WORLD_H {
                    if self.get_sky(x_hi as i32 + 1, y as i32, z as i32) > 0 {
                        self.queue_push(x_hi as i32 + 1, y as i32, z as i32);
                    }
                }
            }
        }
        if z_lo > 0 {
            for x in x_lo..=x_hi {
                for y in 0..WORLD_H {
                    if self.get_sky(x as i32, y as i32, z_lo as i32 - 1) > 0 {
                        self.queue_push(x as i32, y as i32, z_lo as i32 - 1);
                    }
                }
            }
        }
        if z_hi < WORLD_D - 1 {
            for x in x_lo..=x_hi {
                for y in 0..WORLD_H {
                    if self.get_sky(x as i32, y as i32, z_hi as i32 + 1) > 0 {
                        self.queue_push(x as i32, y as i32, z_hi as i32 + 1);
                    }
                }
            }
        }
        self.light_bfs();
        for cz in cz0..=cz1 {
            for cx in cx0..=cx1 {
                self.mark_mesh_dirty(cx as usize, cz as usize);
            }
        }
    }

    fn light_update_dirty(&mut self) {
        let ncx = CHUNKS_X as i32;
        let ncz = CHUNKS_Z as i32;
        let n = NCHUNKS;
        let mut visited = vec![false; n];
        let mut stack: Vec<usize> = Vec::new();
        const DDX: [i32; 4] = [1, -1, 0, 0];
        const DDZ: [i32; 4] = [0, 0, 1, -1];
        for cz0 in 0..ncz {
            for cx0 in 0..ncx {
                let start = chunk_offset(cx0 as usize, cz0 as usize);
                if !self.light_dirty[start] || visited[start] {
                    continue;
                }
                let (mut minx, mut maxx, mut minz, mut maxz) = (cx0, cx0, cz0, cz0);
                stack.push(start);
                visited[start] = true;
                while let Some(cur) = stack.pop() {
                    self.light_dirty[cur] = false;
                    let cx = (cur % ncx as usize) as i32;
                    let cz = (cur / ncx as usize) as i32;
                    if cx < minx {
                        minx = cx;
                    }
                    if cx > maxx {
                        maxx = cx;
                    }
                    if cz < minz {
                        minz = cz;
                    }
                    if cz > maxz {
                        maxz = cz;
                    }
                    for d in 0..4 {
                        let nx = cx + DDX[d];
                        let nz = cz + DDZ[d];
                        if nx < 0 || nz < 0 || nx >= ncx || nz >= ncz {
                            continue;
                        }
                        let ni = chunk_offset(nx as usize, nz as usize);
                        if self.light_dirty[ni] && !visited[ni] {
                            visited[ni] = true;
                            stack.push(ni);
                        }
                    }
                }
                self.light_recompute_region(minx - 1, minz - 1, maxx + 1, maxz + 1);
            }
        }
        self.glow_recompute_full();
    }

    fn mesh_chunk(&self, cx: usize, cz: usize, out: &mut Vec<Vertex>) {
        const FDX: [i32; 6] = [1, -1, 0, 0, 0, 0];
        const FDY: [i32; 6] = [0, 0, 1, -1, 0, 0];
        const FDZ: [i32; 6] = [0, 0, 0, 0, 1, -1];
        const CORNERS: [[[i32; 3]; 4]; 6] = [
            [[1, 0, 0], [1, 1, 0], [1, 1, 1], [1, 0, 1]],
            [[0, 0, 1], [0, 1, 1], [0, 1, 0], [0, 0, 0]],
            [[0, 1, 0], [0, 1, 1], [1, 1, 1], [1, 1, 0]],
            [[0, 0, 1], [0, 0, 0], [1, 0, 0], [1, 0, 1]],
            [[0, 0, 1], [1, 0, 1], [1, 1, 1], [0, 1, 1]],
            [[1, 0, 0], [0, 0, 0], [0, 1, 0], [1, 1, 0]],
        ];
        out.clear();
        let ci = chunk_offset(cx, cz);
        let wx0 = cx * CS;
        let wz0 = cz * CS;
        for y in 0..WORLD_H {
            for lz in 0..CS {
                for lx in 0..CS {
                    let id = self.chunk_block(ci, lx, y, lz);
                    if id == AIR {
                        continue;
                    }
                    let wx = (wx0 + lx) as i32;
                    let wz = (wz0 + lz) as i32;
                    let (r, g, b) = block_color(id);
                    for f in 0..6 {
                        let nx = wx + FDX[f];
                        let ny = y as i32 + FDY[f];
                        let nz = wz + FDZ[f];
                        let nid = self.get_block(nx, ny, nz);
                        if !face_visible(id, nid) {
                            continue;
                        }
                        let sky = self.get_sky(nx, ny, nz).max(self.get_glow(nx, ny, nz)); // combined baked light
                        for c in 0..4 {
                            out.push(Vertex {
                                x: (wx + CORNERS[f][c][0]) as i16,
                                y: (y as i32 + CORNERS[f][c][1]) as i16,
                                z: (wz + CORNERS[f][c][2]) as i16,
                                r,
                                g,
                                b,
                                sky,
                                face: f as u8,
                                pad: [0, 0],
                            });
                        }
                    }
                }
            }
        }
    }

    fn parallel_mesh(&self, indices: &[usize]) -> Vec<(usize, Vec<Vertex>)> {
        if indices.len() < 4 {
            return indices
                .iter()
                .map(|&i| {
                    let mut v = Vec::with_capacity(1024);
                    self.mesh_chunk(i % CHUNKS_X, i / CHUNKS_X, &mut v);
                    (i, v)
                })
                .collect();
        }
        let threads = std::thread::available_parallelism()
            .map(|n| n.get())
            .unwrap_or(1)
            .min(4)
            .max(1);
        if threads <= 1 {
            return indices
                .iter()
                .map(|&i| {
                    let mut v = Vec::with_capacity(1024);
                    self.mesh_chunk(i % CHUNKS_X, i / CHUNKS_X, &mut v);
                    (i, v)
                })
                .collect();
        }
        let per = (indices.len() + threads - 1) / threads;
        std::thread::scope(|scope| {
            let mut handles = Vec::new();
            for part in indices.chunks(per) {
                let part: &[usize] = part;
                handles.push(scope.spawn(move || {
                    part.iter()
                        .map(|&i| {
                            let mut v = Vec::with_capacity(1024);
                            self.mesh_chunk(i % CHUNKS_X, i / CHUNKS_X, &mut v);
                            (i, v)
                        })
                        .collect::<Vec<(usize, Vec<Vertex>)>>()
                }));
            }
            let mut out = Vec::new();
            for h in handles {
                out.extend(h.join().expect("mesh worker panicked"));
            }
            out
        })
    }

    fn mesh_all(&mut self) {
        let indices: Vec<usize> = (0..NCHUNKS).collect();
        for (i, v) in self.parallel_mesh(&indices) {
            self.meshes[i] = v;
        }
        for d in self.mesh_dirty.iter_mut() {
            *d = false;
        }
        for d in self.light_dirty.iter_mut() {
            *d = false;
        }
    }

    fn mesh_dirty_chunks(&mut self) {
        let indices: Vec<usize> = (0..NCHUNKS).filter(|&i| self.mesh_dirty[i]).collect();
        for (i, v) in self.parallel_mesh(&indices) {
            self.meshes[i] = v;
        }
        for d in self.mesh_dirty.iter_mut() {
            *d = false;
        }
    }

    fn world_update_after_edits(&mut self) {
        let t = Instant::now();
        self.light_update_dirty();
        self.last_light_ms = t.elapsed().as_secs_f64() * 1e3;
        let t = Instant::now();
        self.mesh_dirty_chunks();
        self.last_mesh_ms = t.elapsed().as_secs_f64() * 1e3;
    }

    fn mesh_stats(&self) -> (u64, u64) {
        let vertices: u64 = self.meshes.iter().map(|m| m.len() as u64).sum();
        (vertices / 4, vertices)
    }

    fn block_checksum(&self) -> u64 {
        let mut sum: u64 = 0;
        for ci in 0..NCHUNKS {
            let cx = ci % CHUNKS_X;
            let cz = ci / CHUNKS_X;
            for y in 0..WORLD_H {
                for lz in 0..CS {
                    for lx in 0..CS {
                        let id = self.chunk_block(ci, lx, y, lz) as u64;
                        let wx = (cx * CS + lx) as u64;
                        let wz = (cz * CS + lz) as u64;
                        sum = sum.wrapping_add(splitmix64(
                            wx.wrapping_mul(0x100000001b3)
                                ^ (y as u64).wrapping_mul(0x9e3779b97f4a7c15)
                                ^ wz.wrapping_mul(0xc2b2ae3d27d4eb4f)
                                ^ (id + 1).wrapping_mul(0x165667b19e3779f9),
                        ));
                    }
                }
            }
        }
        sum
    }

    fn light_checksum(&self) -> u64 {
        let mut sum: u64 = 0;
        for ci in 0..NCHUNKS {
            let cx = ci % CHUNKS_X;
            let cz = ci / CHUNKS_X;
            for y in 0..WORLD_H {
                for lz in 0..CS {
                    for lx in 0..CS {
                        let sky = self.chunk_get_sky(ci, lx, y, lz) as u64;
                        let wx = (cx * CS + lx) as u64;
                        let wz = (cz * CS + lz) as u64;
                        sum = sum.wrapping_add(splitmix64(
                            wx.wrapping_mul(0x100000001b3)
                                ^ (y as u64).wrapping_mul(0x9e3779b97f4a7c15)
                                ^ wz.wrapping_mul(0xc2b2ae3d27d4eb4f)
                                ^ (sky + 1).wrapping_mul(0x165667b19e3779f9),
                        ));
                    }
                }
            }
        }
        sum
    }

    fn mesh_checksum(&self) -> u64 {
        // Coverage checksum over unit faces (cell, face, id, neighbour
        // combined light = max(sky, glow), matching the stored bake).
        // Stride's greedy mesher merges these into rectangles, so
        // vertex counts differ by design; the covered surface must match.
        const FDX: [i32; 6] = [1, -1, 0, 0, 0, 0];
        const FDY: [i32; 6] = [0, 0, 1, -1, 0, 0];
        const FDZ: [i32; 6] = [0, 0, 0, 0, 1, -1];
        let mut sum: u64 = 0;
        for ci in 0..NCHUNKS {
            let cx0 = ci % CHUNKS_X;
            let cz0 = ci / CHUNKS_X;
            for y in 0..WORLD_H {
                for lz in 0..CS {
                    for lx in 0..CS {
                        let id = self.chunk_block(ci, lx, y, lz);
                        if id == AIR {
                            continue;
                        }
                        let wx = (cx0 * CS + lx) as i32;
                        let wz = (cz0 * CS + lz) as i32;
                        for f in 0..6 {
                            let nid = self.get_block(wx + FDX[f], y as i32 + FDY[f], wz + FDZ[f]);
                            if !face_visible(id, nid) {
                                continue;
                            }
                            let sky = self.get_sky(wx + FDX[f], y as i32 + FDY[f], wz + FDZ[f]).max(self.get_glow(wx + FDX[f], y as i32 + FDY[f], wz + FDZ[f])) as u64; // combined baked light
                            let h = (wx as u64).wrapping_mul(0x100000001b3)
                                ^ (y as u64).wrapping_mul(0x9e3779b97f4a7c15)
                                ^ (wz as u64).wrapping_mul(0xc2b2ae3d27d4eb4f)
                                ^ ((id as u64 + 1).wrapping_mul(0x165667b19e3779f9))
                                ^ ((f as u64).wrapping_mul(0x2545f4914f6cdd1d))
                                ^ ((sky + 1).wrapping_mul(0x27d4eb2f165667c5));
                            sum = sum.wrapping_add(splitmix64(h));
                        }
                    }
                }
            }
        }
        sum
    }

    fn generate_terrain(&mut self) {
        for z in 0..WORLD_D as i32 {
            for x in 0..WORLD_W as i32 {
                let h = terrain_height_at(x, z);
                for y in 0..WORLD_H as i32 {
                    let mut id = AIR;
                    if y == h {
                        id = GRASS;
                    } else if y > h - 4 && y < h {
                        id = DIRT;
                    } else if y < h {
                        id = STONE;
                    }
                    if id == STONE && y >= 3 && y < h - 5 && world_hash3(x, y, z, 777) % 89 == 0 {
                        id = AIR;
                    }
                    self.set_block(x, y, z, id);
                }
            }
        }
        for z in 0..WORLD_D as i32 {
            for x in 0..WORLD_W as i32 {
                if world_hash2(x, z, 4242) % 613 != 0 {
                    continue;
                }
                let h = terrain_height_at(x, z);
                if h + 6 >= WORLD_H as i32 {
                    continue;
                }
                for dy in 3..=4 {
                    for dx in -1..=1 {
                        for dz in -1..=1 {
                            if dx == 0 && dz == 0 {
                                continue;
                            }
                            if dy == 4 && dx != 0 && dz != 0 {
                                continue;
                            }
                            self.set_block(x + dx, h + dy, z + dz, LEAVES);
                        }
                    }
                    if dy == 3 {
                        self.set_block(x + 2, h + dy, z, LEAVES);
                        self.set_block(x - 2, h + dy, z, LEAVES);
                        self.set_block(x, h + dy, z + 2, LEAVES);
                        self.set_block(x, h + dy, z - 2, LEAVES);
                    }
                }
                self.set_block(x, h + 5, z, LEAVES);
                self.set_block(x + 1, h + 5, z, LEAVES);
                self.set_block(x - 1, h + 5, z, LEAVES);
                self.set_block(x, h + 5, z + 1, LEAVES);
                self.set_block(x, h + 5, z - 1, LEAVES);
                for dy in 1..=4 {
                    self.set_block(x, h + dy, z, WOOD);
                }
            }
        }
    }

    fn simulate_building(&mut self, rounds: i32, edits_per_round: i32, seed: u32) {
        const MATERIALS: [u16; 7] = [STONE, PLANKS, BRICK, GLASS, WOOD, LAMP, SAND];
        let mut cx = 30i32;
        let mut cz = 30i32;
        for round in 0..rounds {
            let mh = world_hash2(round * 31 + 7, 77, seed ^ 0xABCD);
            cx += (mh % 3) as i32 - 1;
            cz += ((mh >> 8) % 3) as i32 - 1;
            if cx < 16 {
                cx = 16;
            }
            if cx > WORLD_W as i32 - 17 {
                cx = WORLD_W as i32 - 17;
            }
            if cz < 16 {
                cz = 16;
            }
            if cz > WORLD_D as i32 - 17 {
                cz = WORLD_D as i32 - 17;
            }
            let t_edit = Instant::now();
            for e in 0..edits_per_round {
                let h = world_hash3(round * 131 + e * 17, e * 13 + round, seed as i32, 0xBEEF);
                let dx = (h % 5) as i32 - 2;
                let dy = ((h >> 4) % 3) as i32;
                let dz = ((h >> 8) % 5) as i32 - 2;
                let id = if (h >> 16) % 6 == 5 { AIR } else { MATERIALS[((h >> 20) % 7) as usize] };
                let ground = terrain_height_at(cx + dx, cz + dz);
                self.set_block(cx + dx, ground + 2 + dy, cz + dz, id);
            }
            self.sim_edit_ms += t_edit.elapsed().as_secs_f64() * 1e3;
            let t_upd = Instant::now();
            self.world_update_after_edits();
            self.sim_update_ms += t_upd.elapsed().as_secs_f64() * 1e3;
            self.sim_light_ms += self.last_light_ms;
            self.sim_mesh_ms += self.last_mesh_ms;
        }
    }

    fn render_preview(&self, path: &str) -> bool {
        const W: usize = 640;
        const H: usize = 360;
        let mut pixels = vec![0u8; W * H * 3];
        let pos: [f32; 3] = [4.5, terrain_height_at(4, 4) as f32 + 30.0, 4.5];
        let tgt: [f32; 3] = [46.0, 28.0, 46.0];
        let mut fwd: [f32; 3] = [tgt[0] - pos[0], tgt[1] - pos[1], tgt[2] - pos[2]];
        let flen = (fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]).sqrt();
        for i in 0..3 {
            fwd[i] /= flen;
        }
        let mut right: [f32; 3] = [-fwd[2], 0.0, fwd[0]];
        let rlen = (right[0] * right[0] + right[2] * right[2]).sqrt();
        if rlen < 1e-6 {
            right = [1.0, 0.0, 0.0];
        } else {
            right[0] /= rlen;
            right[2] /= rlen;
        }
        let up: [f32; 3] = [
            right[1] * fwd[2] - right[2] * fwd[1],
            right[2] * fwd[0] - right[0] * fwd[2],
            right[0] * fwd[1] - right[1] * fwd[0],
        ];
        const TAN_H: f32 = 0.7002;
        let tan_v = TAN_H * H as f32 / W as f32;

        for py in 0..H {
            let sy = (1.0 - 2.0 * (py as f32 + 0.5) / H as f32) * tan_v;
            for px in 0..W {
                let sx = (2.0 * (px as f32 + 0.5) / W as f32 - 1.0) * TAN_H;
                let mut ray: [f32; 3] = [
                    fwd[0] + right[0] * sx + up[0] * sy,
                    fwd[1] + right[1] * sx + up[1] * sy,
                    fwd[2] + right[2] * sx + up[2] * sy,
                ];
                let rlen2 = (ray[0] * ray[0] + ray[1] * ray[1] + ray[2] * ray[2]).sqrt();
                for i in 0..3 {
                    ray[i] /= rlen2;
                }
                let mut voxel: [i32; 3] = [
                    pos[0].floor() as i32,
                    pos[1].floor() as i32,
                    pos[2].floor() as i32,
                ];
                let mut stepv = [0i32; 3];
                let mut tdelta = [0.0f32; 3];
                let mut tmax = [0.0f32; 3];
                for i in 0..3 {
                    stepv[i] = if ray[i] > 0.0 { 1 } else { -1 };
                    tdelta[i] = (1.0 / ray[i]).abs();
                    tmax[i] = if ray[i] > 0.0 {
                        (voxel[i] as f32 + 1.0 - pos[i]) * tdelta[i]
                    } else {
                        (pos[i] - voxel[i] as f32) * tdelta[i]
                    };
                }
                let mut t = 0.0f32;
                let mut axis = -1i32;
                let mut sign = 0i32;
                let mut id = self.get_block(voxel[0], voxel[1], voxel[2]);
                let mut steps = 0;
                while id == AIR && steps < 256 {
                    steps += 1;
                    if tmax[0] < tmax[1] && tmax[0] < tmax[2] {
                        axis = 0;
                        t = tmax[0];
                        tmax[0] += tdelta[0];
                        voxel[0] += stepv[0];
                        sign = stepv[0];
                    } else if tmax[1] < tmax[2] {
                        axis = 1;
                        t = tmax[1];
                        tmax[1] += tdelta[1];
                        voxel[1] += stepv[1];
                        sign = stepv[1];
                    } else {
                        axis = 2;
                        t = tmax[2];
                        tmax[2] += tdelta[2];
                        voxel[2] += stepv[2];
                        sign = stepv[2];
                    }
                    if t > 220.0 {
                        break;
                    }
                    id = self.get_block(voxel[0], voxel[1], voxel[2]);
                }

                let (cr, cg, cb): (f32, f32, f32);
                if id != AIR {
                    let (rr, gg, bb) = block_color(id);
                    let shade = if axis == 1 {
                        if sign > 0 { 1.0 } else { 0.5 }
                    } else if axis == 0 {
                        0.78
                    } else {
                        0.62
                    };
                    let sky = self.get_sky(voxel[0], voxel[1], voxel[2]) as f32;
                    let bright = (0.35 + 0.65 * sky / 15.0) * shade;
                    let fog = 1.0 - (-t * 0.006).exp();
                    cr = rr as f32 * bright + (158.0 - rr as f32 * bright) * fog;
                    cg = gg as f32 * bright + (194.0 - gg as f32 * bright) * fog;
                    cb = bb as f32 * bright + (235.0 - bb as f32 * bright) * fog;
                } else {
                    let bh = ray[1] * 0.5 + 0.5;
                    cr = 158.0 + (82.0 - 158.0) * bh;
                    cg = 194.0 + (135.0 - 194.0) * bh;
                    cb = 235.0 + (224.0 - 235.0) * bh;
                }
                let p = (py * W + px) * 3;
                pixels[p] = cr.clamp(0.0, 255.0) as u8;
                pixels[p + 1] = cg.clamp(0.0, 255.0) as u8;
                pixels[p + 2] = cb.clamp(0.0, 255.0) as u8;
            }
        }

        let mut out: Vec<u8> = format!("P6\n{} {}\n255\n", W, H).into_bytes();
        out.extend_from_slice(&pixels);
        std::fs::write(path, out).is_ok()
    }
}

fn fill_box(w: &mut World, x0: i32, y0: i32, z0: i32, x1: i32, y1: i32, z1: i32, id: u16) {
    let (xa, xb) = (x0.min(x1), x0.max(x1));
    let (ya, yb) = (y0.min(y1), y0.max(y1));
    let (za, zb) = (z0.min(z1), z0.max(z1));
    for y in ya..=yb {
        for z in za..=zb {
            for x in xa..=xb {
                w.set_block(x, y, z, id);
            }
        }
    }
}

fn perimeter_layer(w: &mut World, y: i32, x0: i32, z0: i32, x1: i32, z1: i32, id: u16) {
    for x in x0..=x1 {
        w.set_block(x, y, z0, id);
        w.set_block(x, y, z1, id);
    }
    for z in (z0 + 1)..z1 {
        w.set_block(x0, y, z, id);
        w.set_block(x1, y, z, id);
    }
}

fn foundation_base(x0: i32, z0: i32, x1: i32, z1: i32) -> i32 {
    let mut base = WORLD_H as i32;
    for z in z0..=z1 {
        for x in x0..=x1 {
            base = base.min(terrain_height_at(x, z));
        }
    }
    base
}

fn fill_under(w: &mut World, x0: i32, z0: i32, x1: i32, z1: i32, floor_y: i32) {
    for z in z0..=z1 {
        for x in x0..=x1 {
            let top = terrain_height_at(x, z);
            for y in (top + 1)..floor_y {
                w.set_block(x, y, z, STONE);
            }
        }
    }
}

fn build_house_at(
    w: &mut World,
    ox: i32,
    oz: i32,
    mut width: i32,
    mut depth: i32,
    mut wall_h: i32,
    material: u16,
    roof: u16,
    windows: u16,
) {
    if width < 5 {
        width = 5;
    }
    if depth < 5 {
        depth = 5;
    }
    if wall_h < 3 {
        wall_h = 3;
    }
    let (x0, z0) = (ox, oz);
    let (x1, z1) = (ox + width - 1, oz + depth - 1);
    let base = foundation_base(x0, z0, x1, z1);
    let floor_y = base + 1;
    fill_under(w, x0, z0, x1, z1, floor_y);
    fill_box(w, x0, floor_y, z0, x1, floor_y, z1, PLANKS);
    let y_start = floor_y + 1;
    for level in 0..wall_h {
        let y = y_start + level;
        for x in x0..=x1 {
            for z in z0..=z1 {
                if x != x0 && x != x1 && z != z0 && z != z1 {
                    continue;
                }
                let mut id = material;
                let corner = (x == x0 || x == x1) && (z == z0 || z == z1);
                if corner {
                    id = WOOD;
                } else if level == wall_h - 2 {
                    if (z == z0 || z == z1) && (x - x0) % 3 == 1 {
                        id = windows;
                    } else if (x == x0 || x == x1) && z == z0 + depth / 2 {
                        id = windows;
                    }
                }
                w.set_block(x, y, z, id);
            }
        }
    }
    let door_x = x0 + width / 2;
    w.set_block(door_x, y_start, z0, AIR);
    w.set_block(door_x, y_start + 1, z0, AIR);
    let (mut rx0, mut rx1, mut rz0, mut rz1) = (x0 - 1, x1 + 1, z0 - 1, z1 + 1);
    let mut ry = y_start + wall_h;
    loop {
        if rx1 - rx0 <= 3 && rz1 - rz0 <= 3 {
            fill_box(w, rx0, ry, rz0, rx1, ry, rz1, roof);
            break;
        }
        perimeter_layer(w, ry, rx0, rz0, rx1, rz1, roof);
        rx0 += 1;
        rx1 -= 1;
        rz0 += 1;
        rz1 -= 1;
        ry += 1;
    }
    w.set_block(x0 + width / 2, y_start + wall_h - 2, z0 + depth / 2, LAMP);
}

fn build_tower_at(
    w: &mut World,
    ox: i32,
    oz: i32,
    mut height: i32,
    mut radius: i32,
    material: u16,
    lamp: u16,
) {
    if radius < 2 {
        radius = 2;
    }
    if height < 6 {
        height = 6;
    }
    let (x0, x1) = (ox - radius, ox + radius);
    let (z0, z1) = (oz - radius, oz + radius);
    let base = foundation_base(x0, z0, x1, z1);
    let floor_y = base + 1;
    fill_under(w, x0, z0, x1, z1, floor_y);
    fill_box(w, x0, floor_y, z0, x1, floor_y, z1, STONE);
    let y_start = floor_y + 1;
    for level in 0..height {
        let y = y_start + level;
        for x in x0..=x1 {
            for z in z0..=z1 {
                if x != x0 && x != x1 && z != z0 && z != z1 {
                    continue;
                }
                let mut id = material;
                if level == height / 2 && z == z0 && x == ox {
                    id = GLASS;
                }
                w.set_block(x, y, z, id);
            }
        }
    }
    w.set_block(ox, y_start, z0, AIR);
    w.set_block(ox, y_start + 1, z0, AIR);
    let top_y = floor_y + height;
    fill_box(w, x0, top_y, z0, x1, top_y, z1, STONE);
    for x in x0..=x1 {
        for z in z0..=z1 {
            if x != x0 && x != x1 && z != z0 && z != z1 {
                continue;
            }
            if (x + z) % 2 == 0 {
                w.set_block(x, top_y + 1, z, material);
            }
        }
    }
    w.set_block(ox, top_y + 1, oz, WOOD);
    w.set_block(ox, top_y + 2, oz, lamp);
}

fn build_bridge(w: &mut World, x0: i32, z0: i32, x1: i32, z1: i32, mut width: i32, material: u16) {
    if width < 1 {
        width = 1;
    }
    let dx = x1 - x0;
    let dz = z1 - z0;
    let mut steps = dx.abs().max(dz.abs());
    if steps < 1 {
        steps = 1;
    }
    let center = |s: i32| -> (i32, i32) {
        let t = s as f32 / steps as f32;
        (
            (x0 as f32 + dx as f32 * t + 0.5).floor() as i32,
            (z0 as f32 + dz as f32 * t + 0.5).floor() as i32,
        )
    };
    let mut deck_y = 0i32;
    for s in 0..=steps {
        let (cx, cz) = center(s);
        deck_y = deck_y.max(terrain_height_at(cx, cz) + 3);
    }
    let along_x = dx.abs() >= dz.abs();
    for s in 0..=steps {
        let (cx, cz) = center(s);
        let lo = -(width / 2);
        let hi = lo + width - 1;
        for o in lo..=hi {
            let (bx, bz) = if along_x { (cx, cz + o) } else { (cx + o, cz) };
            w.set_block(bx, deck_y, bz, material);
            if o == lo || o == hi {
                w.set_block(bx, deck_y + 1, bz, BRICK);
            }
        }
        if s % 8 == 0 {
            let ground = terrain_height_at(cx, cz);
            for y in (ground + 1)..deck_y {
                w.set_block(cx, y, cz, WOOD);
            }
        }
    }
}

fn elapsed_ms(t: Instant) -> f64 {
    t.elapsed().as_secs_f64() * 1e3
}

fn main() {
    let mut w = World::new();
    w.counting_reset();

    let t = Instant::now();
    w.generate_terrain();
    let terrain_ms = elapsed_ms(t);

    let t = Instant::now();
    w.sunlight_full();
    let initial_light_ms = elapsed_ms(t);

    let t = Instant::now();
    w.mesh_all();
    let initial_mesh_ms = elapsed_ms(t);

    let mut build_edits_ms = 0.0;
    let mut update_ms = 0.0;
    let mut light_update_ms = 0.0;
    let mut mesh_update_ms = 0.0;

    w.counting_begin();
    let t = Instant::now();
    build_house_at(&mut w, 26, 30, 12, 10, 5, PLANKS, BRICK, GLASS);
    build_edits_ms += elapsed_ms(t);
    let t = Instant::now();
    build_house_at(&mut w, 54, 34, 12, 10, 5, PLANKS, BRICK, GLASS);
    build_edits_ms += elapsed_ms(t);
    let t = Instant::now();
    build_house_at(&mut w, 34, 64, 12, 10, 5, PLANKS, BRICK, GLASS);
    build_edits_ms += elapsed_ms(t);
    let t = Instant::now();
    build_tower_at(&mut w, 88, 48, 16, 3, STONE, LAMP);
    build_edits_ms += elapsed_ms(t);
    let t = Instant::now();
    build_bridge(&mut w, 10, 92, 112, 92, 3, PLANKS);
    build_edits_ms += elapsed_ms(t);

    let t = Instant::now();
    w.world_update_after_edits();
    update_ms += elapsed_ms(t);
    light_update_ms += w.last_light_ms;
    mesh_update_ms += w.last_mesh_ms;

    let e0 = w.sim_edit_ms;
    let u0 = w.sim_update_ms;
    let l0 = w.sim_light_ms;
    let m0 = w.sim_mesh_ms;
    w.simulate_building(100, 24, 42);
    build_edits_ms += w.sim_edit_ms - e0;
    update_ms += w.sim_update_ms - u0;
    light_update_ms += w.sim_light_ms - l0;
    mesh_update_ms += w.sim_mesh_ms - m0;
    w.counting_end();

    let t = Instant::now();
    if !w.render_preview("voxel_preview.ppm") {
        eprintln!("warning: render failed");
    }
    let render_ms = elapsed_ms(t);

    let (faces, vertices) = w.mesh_stats();
    let total_core_ms = terrain_ms + initial_light_ms + initial_mesh_ms + build_edits_ms + update_ms;

    println!(
        "{{\"time_ms\":{:.3},\"total_core_ms\":{:.3},\"terrain_ms\":{:.3},\"initial_light_ms\":{:.3},\"initial_mesh_ms\":{:.3},\"build_edits_ms\":{:.3},\"update_ms\":{:.3},\"light_update_ms\":{:.3},\"mesh_update_ms\":{:.3},\"render_ms\":{:.3},\"faces\":{},\"vertices\":{},\"edits_attempted\":{},\"edits_changed\":{},\"block_checksum\":{},\"light_checksum\":{},\"mesh_checksum\":{}}}",
        total_core_ms,
        total_core_ms,
        terrain_ms,
        initial_light_ms,
        initial_mesh_ms,
        build_edits_ms,
        update_ms,
        light_update_ms,
        mesh_update_ms,
        render_ms,
        faces,
        vertices,
        w.edit_attempts,
        w.edit_changes,
        w.block_checksum(),
        w.light_checksum(),
        w.mesh_checksum()
    );
}
