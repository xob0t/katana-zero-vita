// Host unit test of loader/loader/replay_store.h (SoA + LZ4 fixed-pool replay store & smoke recorder).
// gcc -O2 -Wall -Wextra -Werror -Iloader/loader tests/replay_store_test.c loader/loader/lz4/lz4.c -o replay-store-test -lm && ./replay-store-test
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "replay_store.h"

static int g_failures = 0;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL (%s:%d): ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fprintf(stderr, "\n"); \
		g_failures++; \
	} \
} while (0)

static replay_obj_t make_obj(int frame, int idx) {
	static const uint16_t types[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 16, 17, 99, 201, 205, 211 };
	replay_obj_t o;
	o.type = types[(frame + idx) % (sizeof(types) / sizeof(types[0]))];
	o.sprite = (int16_t)((idx * 37 + (frame & 3)) % 2237);
	/* Mix static props (doors/blood) with moving actors */
	if (idx % 3 == 0) {
		o.x = 128.0f + (float)idx * 16.0f + (float)frame * 1.25f;
		o.y = 240.0f - (float)(frame % 17) * 0.5f;
		o.dir = (frame & 1) ? 1.0f : -1.0f;
		o.angle = (float)((frame * 7 + idx * 13) % 360) + 0.25f;
		o.anim = (float)(frame % 12) * 0.5f;
	} else {
		o.x = 64.0f + (float)idx * 24.0f;
		o.y = 320.0f;
		o.dir = 1.0f;
		o.angle = 0.0f;
		o.anim = (float)(idx % 5);
	}
	return o;
}

static void test_roundtrip_and_seeking(void) {
	uint32_t soa_cap = replay_max_soa_size() + 64u;
	replay_store_t *s = (replay_store_t *)calloc(1, sizeof(replay_store_t));
	uint8_t *pool = (uint8_t *)malloc(REPLAY_POOL_DEFAULT_SIZE);
	uint8_t *scratch = (uint8_t *)malloc(soa_cap);
	replay_store_init(s, pool, REPLAY_POOL_DEFAULT_SIZE, scratch, soa_cap);

	const int total_frames = 325; /* 10 compressed chunks (320 frames) + 5 live frames */
	const int expected_chunks = total_frames / REPLAY_CHUNK_FRAMES;
	replay_obj_t frame_buf[REPLAY_MAX_FRAME_OBJS];

	for (int f = 0; f < total_frames; f++) {
		int n = (f == 0) ? 0 : (15 + (f % 45));
		for (int i = 0; i < n; i++)
			frame_buf[i] = make_obj(f, i);
		float cx = 320.0f + (float)f * 0.75f;
		float cy = 180.0f + (float)(f % 20) * 0.25f;
		int got_f = replay_store_append_frame(s, frame_buf, n, cx, cy, 0);
		CHECK(got_f == f, "append_frame returned %d, expected %d", got_f, f);
	}

	CHECK(s->slots[0].frame_count == total_frames, "frame_count %d != %d", s->slots[0].frame_count, total_frames);
	CHECK(s->slots[0].frame_count_60hz == total_frames, "frame_count_60hz %d != %d", s->slots[0].frame_count_60hz, total_frames);
	CHECK(s->slots[0].n_chunks == expected_chunks, "n_chunks %d != %d", s->slots[0].n_chunks, expected_chunks);
	CHECK(s->slots[0].has_live_chunk == 1, "expected live partial chunk");
	CHECK(s->stat_chunks_compressed == (uint32_t)expected_chunks,
		"expected %d compressed chunks, got %u", expected_chunks, s->stat_chunks_compressed);

	float ratio = (float)s->stat_raw_bytes / (float)s->stat_comp_bytes;
	printf("roundtrip: %d frames, raw %u B -> comp %u B (%.2fx LZ4)\n",
		total_frames, s->stat_raw_bytes, s->stat_comp_bytes, ratio);
	CHECK(ratio > 2.5f, "expected >2.5x LZ4 compression, got %.2fx", ratio);

	/* Forward sequential playback: should decompress each compressed chunk exactly once */
	uint32_t dec_before = s->stat_chunks_decompressed;
	for (int f = 0; f < total_frames; f++) {
		const replay_obj_t *objs = NULL;
		float cx = 0.0f, cy = 0.0f;
		int n = replay_store_get_frame(s, 0, f, &objs, &cx, &cy);
		int exp_n = (f == 0) ? 0 : (15 + (f % 45));
		CHECK(n == exp_n, "fwd frame %d: count %d != %d", f, n, exp_n);
		CHECK(cx == 320.0f + (float)f * 0.75f && cy == 180.0f + (float)(f % 20) * 0.25f,
			"fwd frame %d: camera mismatch", f);
		for (int i = 0; i < n && i < exp_n; i++) {
			replay_obj_t exp = make_obj(f, i);
			CHECK(memcmp(&objs[i], &exp, sizeof(exp)) == 0,
				"fwd frame %d obj %d bit mismatch", f, i);
		}
	}
	uint32_t fwd_dec = s->stat_chunks_decompressed - dec_before;
	CHECK(fwd_dec == (uint32_t)expected_chunks,
		"forward playback expected %d decompresses, got %u", expected_chunks, fwd_dec);

	/* Reverse (rewind) playback: live chunk + 2 cached chunks already warm -> expected_chunks - 2 decompresses */
	dec_before = s->stat_chunks_decompressed;
	for (int f = total_frames - 1; f >= 0; f--) {
		const replay_obj_t *objs = NULL;
		float cx = 0.0f, cy = 0.0f;
		int n = replay_store_get_frame(s, 0, f, &objs, &cx, &cy);
		int exp_n = (f == 0) ? 0 : (15 + (f % 45));
		CHECK(n == exp_n, "rev frame %d: count %d != %d", f, n, exp_n);
		for (int i = 0; i < n && i < exp_n; i++) {
			replay_obj_t exp = make_obj(f, i);
			CHECK(memcmp(&objs[i], &exp, sizeof(exp)) == 0,
				"rev frame %d obj %d bit mismatch", f, i);
		}
	}
	uint32_t rev_dec = s->stat_chunks_decompressed - dec_before;
	CHECK(rev_dec == (uint32_t)(expected_chunks - REPLAY_CACHE_SLOTS),
		"reverse playback with 2-slot LRU expected %d decompresses, got %u",
		expected_chunks - REPLAY_CACHE_SLOTS, rev_dec);

	/* Out-of-bounds checks */
	CHECK(replay_store_get_frame(s, 0, -1, NULL, NULL, NULL) == -1, "negative frame should return -1");
	CHECK(replay_store_get_frame(s, 0, total_frames, NULL, NULL, NULL) == -1, "past-end frame should return -1");

	free(s);
	free(pool);
	free(scratch);
}

static void test_pool_full_clamping(void) {
	uint32_t soa_cap = replay_max_soa_size() + 64u;
	uint32_t tiny_pool_cap = 8192; /* 8 KB pool: will fill after a couple chunks */
	replay_store_t *s = (replay_store_t *)calloc(1, sizeof(replay_store_t));
	uint8_t *pool = (uint8_t *)malloc(tiny_pool_cap);
	uint8_t *scratch = (uint8_t *)malloc(soa_cap);
	replay_store_init(s, pool, tiny_pool_cap, scratch, soa_cap);

	replay_obj_t buf[64];
	int recorded = 0;
	for (int f = 0; f < 1000; f++) {
		for (int i = 0; i < 64; i++) {
			buf[i] = make_obj(f * 13 + i, i);
			/* Make coordinates vary strongly to limit compressibility and force pool full quickly */
			buf[i].x = (float)((f * 1103515245u + i * 12345u) & 0xffffu);
			buf[i].y = (float)((f * 2654435761u + i * 97u) & 0xffffu);
		}
		int r = replay_store_append_frame(s, buf, 64, (float)f, (float)f * 2.0f, 0);
		if (r < 0)
			break;
		recorded++;
	}
	CHECK(s->slots[0].full == 1, "tiny pool should have hit full state");
	CHECK(recorded > 0 && recorded < 1000, "expected partial recording before full, got %d", recorded);
	CHECK(s->pool_used <= tiny_pool_cap, "pool_used %u exceeded cap %u", s->pool_used, tiny_pool_cap);

	/* Every recorded frame before full must still read back cleanly */
	for (int f = 0; f < s->slots[0].frame_count; f++) {
		const replay_obj_t *objs = NULL;
		float cx = -1.0f, cy = -1.0f;
		int n = replay_store_get_frame(s, 0, f, &objs, &cx, &cy);
		CHECK(n == 64 && objs != NULL, "clamped frame %d unreadable (n=%d)", f, n);
		CHECK(cx == (float)f && cy == (float)f * 2.0f, "clamped frame %d camera mismatch", f);
	}
	printf("pool-full: cleanly clamped at %d frames (%u / %u bytes)\n",
		s->slots[0].frame_count, s->pool_used, tiny_pool_cap);

	free(s);
	free(pool);
	free(scratch);
}

static void test_bunker_11_rooms_and_reclaim(void) {
	uint32_t soa_cap = replay_max_soa_size() + 64u;
	replay_store_t *s = (replay_store_t *)calloc(1, sizeof(replay_store_t));
	uint8_t *pool = (uint8_t *)malloc(REPLAY_POOL_DEFAULT_SIZE);
	uint8_t *scratch = (uint8_t *)malloc(soa_cap);
	replay_store_init(s, pool, REPLAY_POOL_DEFAULT_SIZE, scratch, soa_cap);

	replay_obj_t buf[32];
	for (int room = 1; room <= 11; room++) {
		/* Simulate a failed attempt in this room first, then room reset */
		for (int f = 0; f < 90; f++) {
			for (int i = 0; i < 20; i++) buf[i] = make_obj(f + 999, i);
			replay_store_append_frame(s, buf, 20, 0.0f, 0.0f, 0);
		}
		uint32_t bunker_before = s->bunker_pool_used;
		replay_store_reset_room(s);
		CHECK(s->pool_used == bunker_before, "reset_room did not reclaim failed attempt bytes (%u vs %u)",
			s->pool_used, bunker_before);

		/* Now record the winning run for bunker room `room` */
		int nframes = 75 + room * 10;
		int room_c30 = (room % 2 == 0) ? 1 : 0;
		for (int f = 0; f < nframes; f++) {
			for (int i = 0; i < 16; i++) {
				buf[i] = make_obj(f, i);
				buf[i].x = (float)(room * 1000 + f);
			}
			replay_store_append_frame(s, buf, 16, (float)(room * 100 + f), (float)(room * 10), room_c30);
		}
		int saved = replay_store_save_bunker_slot(s, room);
		CHECK(saved == nframes, "bunker room %d saved %d != %d", room, saved, nframes);
	}

	printf("bunker 11 rooms: total pool used %.1f KB / %.1f KB\n",
		s->bunker_pool_used / 1024.0f, s->pool_cap / 1024.0f);
	CHECK(s->bunker_pool_used < REPLAY_POOL_DEFAULT_SIZE / 4, "11 rooms used unexpectedly large pool");

	/* Verify every single room 1..11 reads back accurately */
	for (int room = 1; room <= 11; room++) {
		int nframes = 75 + room * 10;
		int room_c30 = (room % 2 == 0) ? 1 : 0;
		CHECK(s->slots[room].frame_count == nframes, "slot %d count mismatch", room);
		CHECK(s->slots[room].has_c30 == room_c30, "slot %d has_c30 mismatch", room);
		CHECK(s->slots[room].frame_count_60hz == (room_c30 ? nframes * 2 : nframes),
			"slot %d frame_count_60hz mismatch (%d)", room, s->slots[room].frame_count_60hz);
		for (int f = 0; f < nframes; f++) {
			const replay_obj_t *objs = NULL;
			float cx = 0.0f, cy = 0.0f;
			int n = replay_store_get_frame(s, room, f, &objs, &cx, &cy);
			CHECK(n == 16 && objs != NULL, "slot %d frame %d missing", room, f);
			CHECK(cx == (float)(room * 100 + f) && cy == (float)(room * 10), "slot %d frame %d cam mismatch", room, f);
			CHECK(objs[0].x == (float)(room * 1000 + f), "slot %d frame %d obj0.x mismatch", room, f);
		}
	}

	/* Verify reset_all reclaims 100% of the pool */
	replay_store_reset_all(s);
	CHECK(s->pool_used == 0 && s->bunker_pool_used == 0, "reset_all did not zero pool");

	free(s);
	free(pool);
	free(scratch);
}

static void test_smoke_recorder(void) {
	uint32_t soa_cap = replay_max_soa_size() + 64u;
	replay_store_t *s = (replay_store_t *)calloc(1, sizeof(replay_store_t));
	uint8_t *pool = (uint8_t *)malloc(65536);
	uint8_t *scratch = (uint8_t *)malloc(soa_cap);
	replay_store_init(s, pool, 65536, scratch, soa_cap);

	int id = replay_smoke_add(s, 100.0f, 200.0f, 200.0f, 100.0f, 2.0f, 45.0f, 10);
	CHECK(id == 0, "first smoke id should be 0");
	replay_smoke_set_settled(s, id, 25);
	replay_smoke_set_death(s, id, 100);

	float x = 0.0f, y = 0.0f;
	replay_smoke_pos_at(&s->smoke[id], 10, &x, &y);
	CHECK(x == 100.0f && y == 200.0f, "smoke at create_frame: got %.2f,%.2f", x, y);

	replay_smoke_pos_at(&s->smoke[id], 11, &x, &y);
	CHECK(fabsf(x - 110.0f) < 1e-4f && fabsf(y - 190.0f) < 1e-4f, "smoke at +1 frame: got %.2f,%.2f", x, y);

	replay_smoke_pos_at(&s->smoke[id], 25, &x, &y);
	CHECK(x == 200.0f && y == 100.0f, "smoke at set_frame: got %.2f,%.2f", x, y);

	replay_store_reset_smoke(s);
	CHECK(s->smoke_count == 0, "reset_smoke did not zero smoke_count");

	free(s);
	free(pool);
	free(scratch);
}

/* Regression test: sustained maximum object density (REPLAY_MAX_FRAME_OBJS = 256 per frame)
 * across multiple chunks must preserve every object in every frame with zero truncation. */
static void test_high_object_density(void) {
	uint32_t soa_cap = replay_max_soa_size() + 64u;
	replay_store_t *s = (replay_store_t *)calloc(1, sizeof(replay_store_t));
	uint8_t *pool = (uint8_t *)malloc(REPLAY_POOL_DEFAULT_SIZE);
	uint8_t *scratch = (uint8_t *)malloc(soa_cap);
	replay_store_init(s, pool, REPLAY_POOL_DEFAULT_SIZE, scratch, soa_cap);

	const int total_frames = 100; /* spans 3 full 32-frame chunks + 4 live frames */
	replay_obj_t frame_buf[REPLAY_MAX_FRAME_OBJS];
	for (int f = 0; f < total_frames; f++) {
		for (int i = 0; i < REPLAY_MAX_FRAME_OBJS; i++)
			frame_buf[i] = make_obj(f, i);
		int got_f = replay_store_append_frame(s, frame_buf, REPLAY_MAX_FRAME_OBJS, (float)f, (float)(f * 3), 0);
		CHECK(got_f == f, "high-density append %d returned %d", f, got_f);
	}

	CHECK(s->slots[0].full == 0, "high-density 100 frames should not fill 4 MB pool");
	CHECK(s->stat_obj_caps == 0, "expected 0 object caps at REPLAY_MAX_FRAME_OBJS, got %u", s->stat_obj_caps);

	for (int f = 0; f < total_frames; f++) {
		const replay_obj_t *objs = NULL;
		float cx = 0.0f, cy = 0.0f;
		int n = replay_store_get_frame(s, 0, f, &objs, &cx, &cy);
		CHECK(n == REPLAY_MAX_FRAME_OBJS, "high-density frame %d lost objects: got %d != %d",
			f, n, REPLAY_MAX_FRAME_OBJS);
		if (n == REPLAY_MAX_FRAME_OBJS && objs) {
			replay_obj_t first = make_obj(f, 0);
			replay_obj_t last = make_obj(f, REPLAY_MAX_FRAME_OBJS - 1);
			CHECK(memcmp(&objs[0], &first, sizeof(first)) == 0, "high-density frame %d first obj mismatch", f);
			CHECK(memcmp(&objs[REPLAY_MAX_FRAME_OBJS - 1], &last, sizeof(last)) == 0,
				"high-density frame %d last obj mismatch", f);
		}
	}
	printf("high-density: %d frames x %d objs preserved (pool %.1f KB)\n",
		total_frames, REPLAY_MAX_FRAME_OBJS, s->pool_used / 1024.0f);

	free(s);
	free(pool);
	free(scratch);
}

/* Regression test: mixed 30 Hz (combat30) and 60 Hz (scripted sequence) recording within one room
 * must expand only the 30 Hz frames on the 60 Hz bunker montage timeline. */
static void test_mixed_c30_60hz_timing(void) {
	uint32_t soa_cap = replay_max_soa_size() + 64u;
	replay_store_t *s = (replay_store_t *)calloc(1, sizeof(replay_store_t));
	uint8_t *pool = (uint8_t *)malloc(REPLAY_POOL_DEFAULT_SIZE);
	uint8_t *scratch = (uint8_t *)malloc(soa_cap);
	replay_store_init(s, pool, REPLAY_POOL_DEFAULT_SIZE, scratch, soa_cap);

	/* 30 frames at 30 Hz (60 montage ticks) + 60 frames at 60 Hz (60 ticks) + 15 frames at 30 Hz (30 ticks)
	 * = 105 stored frames -> 150 montage ticks (not 210). */
	const int seg1 = 30, seg2 = 60, seg3 = 15;
	const int total_stored = seg1 + seg2 + seg3;
	const int total_60hz = seg1 * 2 + seg2 + seg3 * 2;
	int expected_map[150];
	int pos = 0;

	replay_obj_t obj;
	for (int f = 0; f < total_stored; f++) {
		int is_c30 = (f < seg1) || (f >= seg1 + seg2);
		obj = make_obj(f, 0);
		obj.x = (float)f;
		int got_f = replay_store_append_frame(s, &obj, 1, (float)(100 + f), (float)(200 + f), is_c30);
		CHECK(got_f == f, "mixed-rate append %d returned %d", f, got_f);
		expected_map[pos++] = f;
		if (is_c30)
			expected_map[pos++] = f;
	}
	CHECK(pos == total_60hz, "expected_map length %d != %d", pos, total_60hz);
	CHECK(s->slots[0].frame_count == total_stored, "live stored count %d != %d", s->slots[0].frame_count, total_stored);
	CHECK(s->slots[0].frame_count_60hz == total_60hz, "live 60hz count %d != %d", s->slots[0].frame_count_60hz, total_60hz);
	CHECK(s->slots[0].has_c30 == 1, "live slot should have has_c30=1");

	/* Verify mapping while tail still lives in the uncompressed live chunk */
	for (int pf = 0; pf < total_60hz; pf++) {
		int mapped = replay_store_map_60hz_frame(s, 0, pf);
		CHECK(mapped == expected_map[pf], "live map[%d] = %d != %d", pf, mapped, expected_map[pf]);
	}

	/* Save into bunker slot 1 and verify compressed chunks + camera/c30 readback */
	int saved = replay_store_save_bunker_slot(s, 1);
	CHECK(saved == total_stored, "bunker mixed saved %d != %d", saved, total_stored);
	CHECK(s->slots[1].frame_count == total_stored, "slot 1 frame_count mismatch");
	CHECK(s->slots[1].frame_count_60hz == total_60hz, "slot 1 frame_count_60hz %d != %d",
		s->slots[1].frame_count_60hz, total_60hz);
	CHECK(s->slots[1].has_c30 == 1, "slot 1 should have has_c30=1");

	for (int pf = 0; pf < total_60hz; pf++) {
		int mapped = replay_store_map_60hz_frame(s, 1, pf);
		CHECK(mapped == expected_map[pf], "bunker map[%d] = %d != %d", pf, mapped, expected_map[pf]);
		const replay_obj_t *objs = NULL;
		float cx = 0.0f, cy = 0.0f;
		int n = replay_store_get_frame(s, 1, mapped, &objs, &cx, &cy);
		CHECK(n == 1 && objs != NULL && objs[0].x == (float)expected_map[pf],
			"bunker mapped frame %d (pf=%d) obj mismatch", mapped, pf);
		CHECK(cx == (float)(100 + expected_map[pf]) && cy == (float)(200 + expected_map[pf]),
			"bunker mapped frame %d (pf=%d) cam mismatch", mapped, pf);
	}
	/* Clamping past end and before start */
	CHECK(replay_store_map_60hz_frame(s, 1, -5) == 0, "negative pf should clamp to 0");
	CHECK(replay_store_map_60hz_frame(s, 1, total_60hz + 10) == total_stored - 1,
		"past-end pf should clamp to last stored frame");

	for (int f = 0; f < total_stored; f++) {
		float cx = 0.0f, cy = 0.0f;
		int got_c30 = -1;
		int exp_c30 = (f < seg1) || (f >= seg1 + seg2);
		CHECK(replay_store_get_camera_and_c30(s, 1, f, &cx, &cy, &got_c30) == 1, "get_camera_and_c30 failed");
		CHECK(got_c30 == exp_c30, "stored frame %d c30=%d != %d", f, got_c30, exp_c30);
	}

	printf("mixed 30/60Hz: %d stored frames -> %d montage 60Hz frames verified\n", total_stored, total_60hz);

	free(s);
	free(pool);
	free(scratch);
}

int main(void) {
	test_roundtrip_and_seeking();
	test_pool_full_clamping();
	test_bunker_11_rooms_and_reclaim();
	test_smoke_recorder();
	test_high_object_density();
	test_mixed_c30_60hz_timing();
	if (g_failures) {
		fprintf(stderr, "FAILED: %d check(s) failed\n", g_failures);
		return 1;
	}
	printf("ALL REPLAY STORE TESTS PASSED\n");
	return 0;
}
