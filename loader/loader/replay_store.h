/*
 * replay_store.h
 *
 * Compact fixed-pool replay frame store and smoke-cloud record store.
 * Pure C, zero per-frame heap allocations, host-testable (see tests/replay_store_test.c).
 *
 * Frame records are staged in a 32-frame uncompressed buffer; once a chunk fills (or is
 * finalized for bunker slot saving), its fields are transposed into Structure-of-Arrays
 * (SoA) layout and LZ4-compressed into a single fixed 4 MB byte pool. A 2-chunk LRU cache
 * keeps sequential forward/reverse playback and slow-mo ghost reads at <= 1 decompress
 * per 32 frames (~0.1 ms/s on Vita).
 *
 * Each frame also records whether combat30 (30 Hz) was active so mixed 30/60 Hz rooms
 * expand only their 30 Hz frames onto the 60 Hz bunker montage timeline.
 *
 * Slot 0 is the active room. Slots 1..11 hold saved bunker rooms for obj_bunker_replaymaster
 * so the 11-room bunker montage shares the same fixed pool without touching the GML GC heap.
 */
#ifndef REPLAY_STORE_H
#define REPLAY_STORE_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "lz4/lz4.h"

#define REPLAY_CHUNK_FRAMES      32
#define REPLAY_MAX_FRAME_OBJS    256
#define REPLAY_CHUNK_MAX_OBJS    (REPLAY_CHUNK_FRAMES * REPLAY_MAX_FRAME_OBJS) /* 8192 */
#define REPLAY_MAX_CHUNKS        640   /* 640 * 32 = 20480 frames (> global.max_record_frames 20000) */
#define REPLAY_MAX_SLOTS         12    /* slot 0 = live room, slots 1..11 = bunker rooms */
#define REPLAY_POOL_DEFAULT_SIZE (4 * 1024 * 1024)
#define REPLAY_CACHE_SLOTS       2
#define REPLAY_MAX_SMOKE         2048

typedef char replay_chunk_capacity_assert[
	(REPLAY_CHUNK_MAX_OBJS >= REPLAY_CHUNK_FRAMES * REPLAY_MAX_FRAME_OBJS) ? 1 : -1];

/* Exact 7-tuple recorded by gml_Script_record_me: [type, x, y, dir, angle, sprite, anim] */
typedef struct {
	float x;
	float y;
	float dir;
	float angle;
	float anim;
	int16_t sprite;
	uint16_t type;
} replay_obj_t;

typedef struct {
	uint32_t offset;      /* byte offset in pool */
	uint32_t comp_size;   /* compressed bytes in pool */
	uint32_t raw_size;    /* uncompressed SoA byte size */
	uint32_t start60;     /* cumulative 60 Hz timeline offset of this chunk in the slot */
	uint16_t n_frames;    /* 1..REPLAY_CHUNK_FRAMES */
	uint16_t total_objs;  /* 0..REPLAY_CHUNK_MAX_OBJS */
	uint16_t dur60;       /* sum of (frame_c30 ? 2 : 1) across this chunk's frames */
	uint16_t pad;
} replay_chunk_meta_t;

typedef struct {
	uint16_t n_frames;
	uint16_t total_objs;
	uint16_t dur60;
	uint16_t pad;
	uint16_t frame_counts[REPLAY_CHUNK_FRAMES];
	uint16_t frame_starts[REPLAY_CHUNK_FRAMES];
	uint8_t  frame_c30[REPLAY_CHUNK_FRAMES]; /* 1 = recorded at 30 Hz (combat30), 0 = 60 Hz */
	float cam_x[REPLAY_CHUNK_FRAMES];
	float cam_y[REPLAY_CHUNK_FRAMES];
	replay_obj_t objs[REPLAY_CHUNK_MAX_OBJS];
} replay_chunk_buf_t;

typedef struct {
	int slot;       /* -1 = empty */
	int chunk_idx;  /* -1 = empty */
	uint32_t stamp; /* LRU counter */
	replay_chunk_buf_t buf;
} replay_cache_entry_t;

typedef struct {
	float start_x, start_y;
	float dest_x, dest_y;
	float scale, angle;
	int32_t create_frame;
	int32_t set_frame;
	int32_t death_frame;
} replay_smoke_entry_t;

typedef struct {
	int frame_count;      /* total recorded frames in this slot */
	int frame_count_60hz; /* total 60 Hz equivalent frames (sum of c30 ? 2 : 1) */
	int n_chunks;         /* number of compressed chunks in pool */
	int has_live_chunk;   /* 1 if active staging chunk belongs to this slot (slot 0 only) */
	int has_c30;          /* 1 if any frame in this slot was recorded at 30 Hz (combat30) */
	int full;             /* 1 if pool filled up while recording this slot */
	uint32_t pool_bytes;  /* compressed bytes owned by this slot */
	replay_chunk_meta_t chunks[REPLAY_MAX_CHUNKS];
} replay_slot_t;

/* Header stored at the start of each uncompressed SoA chunk */
typedef struct {
	uint16_t n_frames;
	uint16_t total_objs;
} replay_soa_hdr_t;

typedef struct {
	uint8_t *pool;
	uint32_t pool_cap;
	uint32_t pool_used;          /* total bytes used across slots 1..11 + slot 0 */
	uint32_t bunker_pool_used;   /* bytes locked by slots 1..11 (slot 0 starts right after) */
	uint8_t *soa_scratch;        /* scratch buffer for SoA pack/unpack */
	uint32_t soa_scratch_cap;

	replay_slot_t slots[REPLAY_MAX_SLOTS];
	replay_chunk_buf_t live;     /* uncompressed staging chunk for slot 0 */
	int live_chunk_idx;          /* chunk index of live staging buffer */

	replay_cache_entry_t cache[REPLAY_CACHE_SLOTS];
	uint32_t cache_clock;

	/* Smoke recorder for the active room */
	replay_smoke_entry_t smoke[REPLAY_MAX_SMOKE];
	int smoke_count;

	/* Stats */
	uint32_t stat_chunks_compressed;
	uint32_t stat_chunks_decompressed;
	uint32_t stat_raw_bytes;
	uint32_t stat_comp_bytes;
	uint32_t stat_pool_full_hits;
	uint32_t stat_obj_caps;
} replay_store_t;

static inline uint32_t replay_soa_size(uint16_t n_frames, uint16_t total_objs) {
	return (uint32_t)sizeof(replay_soa_hdr_t)
		+ (uint32_t)n_frames * (sizeof(uint16_t) + sizeof(uint8_t) + 2u * sizeof(float))
		+ (uint32_t)total_objs * (sizeof(uint16_t) + sizeof(int16_t) + 5u * sizeof(float));
}

static inline uint32_t replay_max_soa_size(void) {
	return replay_soa_size(REPLAY_CHUNK_FRAMES, REPLAY_CHUNK_MAX_OBJS);
}

static inline void replay_cache_invalidate_slot(replay_store_t *s, int slot) {
	for (int i = 0; i < REPLAY_CACHE_SLOTS; i++) {
		if (slot < 0 || s->cache[i].slot == slot) {
			s->cache[i].slot = -1;
			s->cache[i].chunk_idx = -1;
		}
	}
}

static inline void replay_store_init(replay_store_t *s, uint8_t *pool, uint32_t pool_cap,
                                     uint8_t *soa_scratch, uint32_t soa_scratch_cap) {
	memset(s, 0, sizeof(*s));
	s->pool = pool;
	s->pool_cap = pool_cap;
	s->soa_scratch = soa_scratch;
	s->soa_scratch_cap = soa_scratch_cap;
	replay_cache_invalidate_slot(s, -1);
}

static inline void replay_store_reset_smoke(replay_store_t *s) {
	s->smoke_count = 0;
}

/* Reset slot 0 (active room) without disturbing bunker slots 1..11 */
static inline void replay_store_reset_room(replay_store_t *s) {
	replay_slot_t *sl = &s->slots[0];
	sl->frame_count = 0;
	sl->frame_count_60hz = 0;
	sl->n_chunks = 0;
	sl->has_live_chunk = 0;
	sl->has_c30 = 0;
	sl->full = 0;
	sl->pool_bytes = 0;
	s->live.n_frames = 0;
	s->live.total_objs = 0;
	s->live.dur60 = 0;
	s->live_chunk_idx = 0;
	s->pool_used = s->bunker_pool_used;
	s->smoke_count = 0;
	replay_cache_invalidate_slot(s, 0);
}

/* Clear all bunker slots 1..11 AND slot 0 */
static inline void replay_store_reset_all(replay_store_t *s) {
	for (int i = 0; i < REPLAY_MAX_SLOTS; i++) {
		memset(&s->slots[i], 0, sizeof(s->slots[i]));
	}
	s->live.n_frames = 0;
	s->live.total_objs = 0;
	s->live.dur60 = 0;
	s->live_chunk_idx = 0;
	s->pool_used = 0;
	s->bunker_pool_used = 0;
	s->smoke_count = 0;
	replay_cache_invalidate_slot(s, -1);
}

/* Pack chunk buffer into Structure-of-Arrays layout inside dst */
static inline uint32_t replay_pack_soa(const replay_chunk_buf_t *c, uint8_t *dst) {
	uint8_t *p = dst;
	replay_soa_hdr_t hdr;
	hdr.n_frames = c->n_frames;
	hdr.total_objs = c->total_objs;
	memcpy(p, &hdr, sizeof(hdr));
	p += sizeof(hdr);

	uint32_t nf = c->n_frames;
	uint32_t no = c->total_objs;
	memcpy(p, c->frame_counts, nf * sizeof(uint16_t)); p += nf * sizeof(uint16_t);
	memcpy(p, c->frame_c30, nf * sizeof(uint8_t));     p += nf * sizeof(uint8_t);
	memcpy(p, c->cam_x, nf * sizeof(float));           p += nf * sizeof(float);
	memcpy(p, c->cam_y, nf * sizeof(float));           p += nf * sizeof(float);

	for (uint32_t i = 0; i < no; i++) { uint16_t v = c->objs[i].type;   memcpy(p, &v, 2); p += 2; }
	for (uint32_t i = 0; i < no; i++) { int16_t  v = c->objs[i].sprite; memcpy(p, &v, 2); p += 2; }
	for (uint32_t i = 0; i < no; i++) { float    v = c->objs[i].x;      memcpy(p, &v, 4); p += 4; }
	for (uint32_t i = 0; i < no; i++) { float    v = c->objs[i].y;      memcpy(p, &v, 4); p += 4; }
	for (uint32_t i = 0; i < no; i++) { float    v = c->objs[i].dir;    memcpy(p, &v, 4); p += 4; }
	for (uint32_t i = 0; i < no; i++) { float    v = c->objs[i].angle;  memcpy(p, &v, 4); p += 4; }
	for (uint32_t i = 0; i < no; i++) { float    v = c->objs[i].anim;   memcpy(p, &v, 4); p += 4; }
	return (uint32_t)(p - dst);
}

/* Unpack Structure-of-Arrays buffer back into replay_chunk_buf_t */
static inline int replay_unpack_soa(const uint8_t *src, uint32_t src_len, replay_chunk_buf_t *c) {
	if (src_len < sizeof(replay_soa_hdr_t))
		return 0;
	replay_soa_hdr_t hdr;
	memcpy(&hdr, src, sizeof(hdr));
	if (hdr.n_frames > REPLAY_CHUNK_FRAMES || hdr.total_objs > REPLAY_CHUNK_MAX_OBJS)
		return 0;
	uint32_t need = replay_soa_size(hdr.n_frames, hdr.total_objs);
	if (src_len != need)
		return 0;

	const uint8_t *p = src + sizeof(hdr);
	uint32_t nf = hdr.n_frames;
	uint32_t no = hdr.total_objs;
	c->n_frames = hdr.n_frames;
	c->total_objs = hdr.total_objs;

	memcpy(c->frame_counts, p, nf * sizeof(uint16_t)); p += nf * sizeof(uint16_t);
	memcpy(c->frame_c30, p, nf * sizeof(uint8_t));     p += nf * sizeof(uint8_t);
	memcpy(c->cam_x, p, nf * sizeof(float));           p += nf * sizeof(float);
	memcpy(c->cam_y, p, nf * sizeof(float));           p += nf * sizeof(float);

	uint16_t acc = 0;
	uint16_t dur60 = 0;
	for (uint32_t f = 0; f < nf; f++) {
		c->frame_starts[f] = acc;
		acc = (uint16_t)(acc + c->frame_counts[f]);
		c->frame_c30[f] = c->frame_c30[f] ? 1u : 0u;
		dur60 = (uint16_t)(dur60 + (c->frame_c30[f] ? 2u : 1u));
	}
	if (acc != no)
		return 0;
	c->dur60 = dur60;

	for (uint32_t i = 0; i < no; i++) { memcpy(&c->objs[i].type,   p, 2); p += 2; }
	for (uint32_t i = 0; i < no; i++) { memcpy(&c->objs[i].sprite, p, 2); p += 2; }
	for (uint32_t i = 0; i < no; i++) { memcpy(&c->objs[i].x,      p, 4); p += 4; }
	for (uint32_t i = 0; i < no; i++) { memcpy(&c->objs[i].y,      p, 4); p += 4; }
	for (uint32_t i = 0; i < no; i++) { memcpy(&c->objs[i].dir,    p, 4); p += 4; }
	for (uint32_t i = 0; i < no; i++) { memcpy(&c->objs[i].angle,  p, 4); p += 4; }
	for (uint32_t i = 0; i < no; i++) { memcpy(&c->objs[i].anim,   p, 4); p += 4; }
	return 1;
}

/* Compress s->live into slot 0's chunk table and clear s->live. Returns 1 on success, 0 if full. */
static inline int replay_flush_live_chunk(replay_store_t *s) {
	replay_slot_t *sl = &s->slots[0];
	if (s->live.n_frames == 0)
		return 1;
	if (!s->pool || !s->soa_scratch || sl->n_chunks >= REPLAY_MAX_CHUNKS) {
		sl->full = 1;
		s->stat_pool_full_hits++;
		return 0;
	}
	uint32_t raw_size = replay_soa_size(s->live.n_frames, s->live.total_objs);
	if (raw_size > s->soa_scratch_cap) {
		sl->full = 1;
		s->stat_pool_full_hits++;
		return 0;
	}
	uint32_t packed = replay_pack_soa(&s->live, s->soa_scratch);
	uint32_t avail = s->pool_cap > s->pool_used ? s->pool_cap - s->pool_used : 0;
	if (avail < 64) {
		sl->full = 1;
		s->stat_pool_full_hits++;
		return 0;
	}
	int comp = LZ4_compress_default((const char *)s->soa_scratch,
	                                (char *)(s->pool + s->pool_used),
	                                (int)packed, (int)avail);
	if (comp <= 0) {
		sl->full = 1;
		s->stat_pool_full_hits++;
		return 0;
	}
	int idx = sl->n_chunks++;
	sl->chunks[idx].offset = s->pool_used;
	sl->chunks[idx].comp_size = (uint32_t)comp;
	sl->chunks[idx].raw_size = packed;
	sl->chunks[idx].start60 = (idx == 0) ? 0u : (sl->chunks[idx - 1].start60 + sl->chunks[idx - 1].dur60);
	sl->chunks[idx].n_frames = s->live.n_frames;
	sl->chunks[idx].total_objs = s->live.total_objs;
	sl->chunks[idx].dur60 = s->live.dur60;
	sl->chunks[idx].pad = 0;

	s->pool_used += (uint32_t)comp;
	sl->pool_bytes += (uint32_t)comp;
	s->stat_chunks_compressed++;
	s->stat_raw_bytes += packed;
	s->stat_comp_bytes += (uint32_t)comp;

	s->live.n_frames = 0;
	s->live.total_objs = 0;
	s->live.dur60 = 0;
	s->live_chunk_idx = sl->n_chunks;
	sl->has_live_chunk = 0;
	return 1;
}

/* Append one recorded frame to slot 0. `is_c30` is nonzero if recorded while combat30 (30 Hz) was active.
 * Returns the new frame index, or -1 if full/capped. */
static inline int replay_store_append_frame(replay_store_t *s, const replay_obj_t *objs, int n_objs,
                                            float cam_x, float cam_y, int is_c30) {
	replay_slot_t *sl = &s->slots[0];
	if (sl->full || sl->frame_count >= REPLAY_MAX_CHUNKS * REPLAY_CHUNK_FRAMES)
		return -1;

	if (n_objs < 0) n_objs = 0;
	if (n_objs > REPLAY_MAX_FRAME_OBJS) {
		n_objs = REPLAY_MAX_FRAME_OBJS;
		s->stat_obj_caps++;
	}

	uint16_t lf = s->live.n_frames;
	uint8_t c30_bit = is_c30 ? 1u : 0u;
	uint16_t dur = c30_bit ? 2u : 1u;

	s->live.frame_starts[lf] = s->live.total_objs;
	s->live.frame_counts[lf] = (uint16_t)n_objs;
	s->live.frame_c30[lf] = c30_bit;
	s->live.cam_x[lf] = cam_x;
	s->live.cam_y[lf] = cam_y;
	if (n_objs > 0) {
		memcpy(&s->live.objs[s->live.total_objs], objs, (size_t)n_objs * sizeof(replay_obj_t));
		s->live.total_objs = (uint16_t)(s->live.total_objs + n_objs);
	}
	s->live.n_frames = (uint16_t)(lf + 1);
	s->live.dur60 = (uint16_t)(s->live.dur60 + dur);
	sl->has_live_chunk = 1;
	sl->frame_count_60hz += (int)dur;
	if (c30_bit)
		sl->has_c30 = 1;

	int frame_idx = sl->frame_count++;
	if (s->live.n_frames == REPLAY_CHUNK_FRAMES) {
		if (!replay_flush_live_chunk(s)) {
			/* Keep the already-staged frames readable in s->live, just mark full so
			 * no further frames are added. */
			sl->has_live_chunk = 1;
		}
	}
	return frame_idx;
}

/* Save slot 0 (current room) into bunker slot `dst_slot` (1..REPLAY_MAX_SLOTS-1).
 * Flushes any partial live chunk into the pool and locks the pool watermark for bunker slots. */
static inline int replay_store_save_bunker_slot(replay_store_t *s, int dst_slot) {
	if (dst_slot < 1 || dst_slot >= REPLAY_MAX_SLOTS)
		return 0;
	/* Flush slot 0's partial live chunk into the compressed pool */
	if (s->live.n_frames > 0) {
		if (!replay_flush_live_chunk(s)) {
			/* Pool full: keep whatever compressed chunks already succeeded */
			s->slots[0].frame_count -= s->live.n_frames;
			s->slots[0].frame_count_60hz -= s->live.dur60;
			s->live.n_frames = 0;
			s->live.total_objs = 0;
			s->live.dur60 = 0;
			s->slots[0].has_live_chunk = 0;
		}
	}
	replay_slot_t *src = &s->slots[0];
	replay_slot_t *dst = &s->slots[dst_slot];

	/* Copy metadata to dst_slot and lock the pool bytes as bunker data */
	*dst = *src;
	dst->has_live_chunk = 0;
	dst->has_c30 = (dst->frame_count_60hz > dst->frame_count) ? 1 : 0;
	s->bunker_pool_used = s->pool_used;
	replay_cache_invalidate_slot(s, dst_slot);
	replay_cache_invalidate_slot(s, 0);

	/* Clear slot 0 metadata (its pool bytes now belong to dst_slot) */
	memset(src, 0, sizeof(*src));
	s->live.n_frames = 0;
	s->live.total_objs = 0;
	s->live.dur60 = 0;
	s->live_chunk_idx = 0;
	return dst->frame_count;
}

/* Retrieve chunk buffer containing `frame_idx` for `slot`. Returns pointer to chunk buffer
 * and writes local frame offset (0..59) to *local_frame, or NULL if out of range. */
static inline const replay_chunk_buf_t *replay_store_get_chunk(replay_store_t *s, int slot, int frame_idx,
                                                               int *local_frame) {
	if (slot < 0 || slot >= REPLAY_MAX_SLOTS || frame_idx < 0)
		return NULL;
	const replay_slot_t *sl = &s->slots[slot];
	if (frame_idx >= sl->frame_count)
		return NULL;

	int cidx = frame_idx / REPLAY_CHUNK_FRAMES;
	int lidx = frame_idx % REPLAY_CHUNK_FRAMES;
	if (local_frame)
		*local_frame = lidx;

	/* Fast path: uncompressed live staging chunk for slot 0 */
	if (slot == 0 && sl->has_live_chunk && cidx == s->live_chunk_idx) {
		if (lidx < s->live.n_frames)
			return &s->live;
		return NULL;
	}

	if (cidx < 0 || cidx >= sl->n_chunks)
		return NULL;

	/* Check 2-entry LRU cache */
	for (int i = 0; i < REPLAY_CACHE_SLOTS; i++) {
		if (s->cache[i].slot == slot && s->cache[i].chunk_idx == cidx) {
			s->cache[i].stamp = ++s->cache_clock;
			return lidx < s->cache[i].buf.n_frames ? &s->cache[i].buf : NULL;
		}
	}

	/* Evict LRU slot */
	int evict = 0;
	for (int i = 1; i < REPLAY_CACHE_SLOTS; i++) {
		if (s->cache[i].slot < 0 || s->cache[i].stamp < s->cache[evict].stamp)
			evict = i;
	}

	const replay_chunk_meta_t *m = &sl->chunks[cidx];
	if (!s->pool || !s->soa_scratch || m->raw_size > s->soa_scratch_cap ||
	    m->offset + m->comp_size > s->pool_cap)
		return NULL;

	int dec = LZ4_decompress_safe((const char *)(s->pool + m->offset),
	                              (char *)s->soa_scratch,
	                              (int)m->comp_size, (int)m->raw_size);
	if (dec != (int)m->raw_size)
		return NULL;

	replay_cache_entry_t *ce = &s->cache[evict];
	if (!replay_unpack_soa(s->soa_scratch, m->raw_size, &ce->buf))
		return NULL;

	ce->slot = slot;
	ce->chunk_idx = cidx;
	ce->stamp = ++s->cache_clock;
	s->stat_chunks_decompressed++;
	return lidx < ce->buf.n_frames ? &ce->buf : NULL;
}

/* Read one frame's objects and camera position from `slot`. Returns object count (>=0) or -1 on error. */
static inline int replay_store_get_frame(replay_store_t *s, int slot, int frame_idx,
                                         const replay_obj_t **out_objs, float *out_cam_x, float *out_cam_y) {
	int lf = 0;
	const replay_chunk_buf_t *c = replay_store_get_chunk(s, slot, frame_idx, &lf);
	if (!c) {
		if (out_objs) *out_objs = NULL;
		return -1;
	}
	if (out_objs) *out_objs = &c->objs[c->frame_starts[lf]];
	if (out_cam_x) *out_cam_x = c->cam_x[lf];
	if (out_cam_y) *out_cam_y = c->cam_y[lf];
	return (int)c->frame_counts[lf];
}

/* Read just camera_x / camera_y for a frame (uses chunk cache, 1 decompress per 32 frames) */
static inline int replay_store_get_camera(replay_store_t *s, int slot, int frame_idx,
                                          float *out_cam_x, float *out_cam_y) {
	int lf = 0;
	const replay_chunk_buf_t *c = replay_store_get_chunk(s, slot, frame_idx, &lf);
	if (!c)
		return 0;
	if (out_cam_x) *out_cam_x = c->cam_x[lf];
	if (out_cam_y) *out_cam_y = c->cam_y[lf];
	return 1;
}

/* Read camera_x, camera_y, and per-frame combat30 flag (0=60 Hz, 1=30 Hz) */
static inline int replay_store_get_camera_and_c30(replay_store_t *s, int slot, int frame_idx,
                                                  float *out_cam_x, float *out_cam_y, int *out_c30) {
	int lf = 0;
	const replay_chunk_buf_t *c = replay_store_get_chunk(s, slot, frame_idx, &lf);
	if (!c)
		return 0;
	if (out_cam_x) *out_cam_x = c->cam_x[lf];
	if (out_cam_y) *out_cam_y = c->cam_y[lf];
	if (out_c30) *out_c30 = (int)c->frame_c30[lf];
	return 1;
}

/* Map a 60 Hz montage timeline frame index `frame60` (0..frame_count_60hz-1) to the exact
 * stored frame index (0..frame_count-1), expanding only frames recorded with combat30 active. */
static inline int replay_store_map_60hz_frame(replay_store_t *s, int slot, int frame60) {
	if (slot < 0 || slot >= REPLAY_MAX_SLOTS)
		return 0;
	const replay_slot_t *sl = &s->slots[slot];
	if (sl->frame_count <= 0)
		return 0;
	if (frame60 <= 0)
		return 0;
	if (!sl->has_c30)
		return frame60 < sl->frame_count ? frame60 : sl->frame_count - 1;
	if (frame60 >= sl->frame_count_60hz)
		return sl->frame_count - 1;

	uint32_t target = (uint32_t)frame60;
	/* Check slot 0's live uncompressed staging chunk first if target falls in it */
	if (slot == 0 && sl->has_live_chunk && s->live.n_frames > 0) {
		uint32_t live_start = sl->n_chunks > 0
			? (sl->chunks[sl->n_chunks - 1].start60 + sl->chunks[sl->n_chunks - 1].dur60)
			: 0u;
		if (target >= live_start) {
			uint32_t rel = target - live_start;
			uint32_t acc = 0;
			for (uint16_t f = 0; f < s->live.n_frames; f++) {
				uint32_t d = s->live.frame_c30[f] ? 2u : 1u;
				if (rel < acc + d)
					return s->live_chunk_idx * REPLAY_CHUNK_FRAMES + (int)f;
				acc += d;
			}
			return sl->frame_count - 1;
		}
	}

	if (sl->n_chunks <= 0)
		return sl->frame_count - 1;

	/* Binary search compressed chunks by [start60, start60 + dur60) */
	int lo = 0, hi = sl->n_chunks - 1, cidx = sl->n_chunks - 1;
	while (lo <= hi) {
		int mid = lo + (hi - lo) / 2;
		uint32_t st = sl->chunks[mid].start60;
		uint32_t en = st + sl->chunks[mid].dur60;
		if (target < st) {
			hi = mid - 1;
		} else if (target >= en) {
			lo = mid + 1;
		} else {
			cidx = mid;
			break;
		}
	}

	const replay_chunk_buf_t *c = replay_store_get_chunk(s, slot, cidx * REPLAY_CHUNK_FRAMES, NULL);
	if (!c)
		return sl->frame_count - 1;
	uint32_t rel = target - sl->chunks[cidx].start60;
	uint32_t acc = 0;
	for (uint16_t f = 0; f < c->n_frames; f++) {
		uint32_t d = c->frame_c30[f] ? 2u : 1u;
		if (rel < acc + d)
			return cidx * REPLAY_CHUNK_FRAMES + (int)f;
		acc += d;
	}
	return cidx * REPLAY_CHUNK_FRAMES + (int)c->n_frames - 1;
}

/* Smoke cloud helpers (matching obj_smokecloud_Step_1 and obj_recordsmoke_Draw_0) */
static inline int replay_smoke_add(replay_store_t *s, float sx, float sy, float dx, float dy,
                                   float scale, float angle, int32_t create_frame) {
	if (s->smoke_count >= REPLAY_MAX_SMOKE)
		return -1;
	int id = s->smoke_count++;
	replay_smoke_entry_t *e = &s->smoke[id];
	e->start_x = sx;
	e->start_y = sy;
	e->dest_x = dx;
	e->dest_y = dy;
	e->scale = scale;
	e->angle = angle;
	e->create_frame = create_frame;
	e->set_frame = 1000000000;
	e->death_frame = 1000000000;
	return id;
}

static inline void replay_smoke_set_settled(replay_store_t *s, int id, int32_t frame) {
	if (id >= 0 && id < s->smoke_count)
		s->smoke[id].set_frame = frame;
}

static inline void replay_smoke_set_death(replay_store_t *s, int id, int32_t frame) {
	if (id >= 0 && id < s->smoke_count)
		s->smoke[id].death_frame = frame;
}

/* Compute smoke cloud interpolated position at playback_frame, matching obj_recordsmoke_Draw_0:
 * each step moves x += (dest_x - x) / 10.0, y += (dest_y - y) / 10.0. */
static inline void replay_smoke_pos_at(const replay_smoke_entry_t *e, int frame, float *out_x, float *out_y) {
	if (frame >= e->set_frame) {
		*out_x = e->dest_x;
		*out_y = e->dest_y;
		return;
	}
	int steps = frame - e->create_frame;
	if (steps <= 0) {
		*out_x = e->start_x;
		*out_y = e->start_y;
		return;
	}
	if (steps > 120) {
		*out_x = e->dest_x;
		*out_y = e->dest_y;
		return;
	}
	double x = e->start_x, y = e->start_y;
	double dx = e->dest_x, dy = e->dest_y;
	for (int i = 0; i < steps; i++) {
		x += (dx - x) / 10.0;
		y += (dy - y) / 10.0;
	}
	*out_x = (float)x;
	*out_y = (float)y;
}

#endif /* REPLAY_STORE_H */
