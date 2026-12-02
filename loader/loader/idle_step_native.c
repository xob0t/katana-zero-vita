/*
 * idle_step_native.c: exact fast paths for F_PointDistance and three high-frequency one-time-init Step events
 * (APK 1.1.10 runner, ELF addresses below).
 *
 *  1. F_PointDistance (0xdf9cac): 130-200+ calls/frame across AI, smoke, lights, minecart and player. When all 4
 *     arguments are plain reals (kind 0), computes the exact single-precision VFP math sqrtf(dy*dy + dx*dx) -> double
 *     without 4 YYGetFloat calls.
 *  2. obj_lightsource Step_1 (0x42f5e14): 45-129 calls/frame in combat/minecart rooms. Entire body is gated by
 *     `if (!got_rgb && color != 0)`; once got_rgb is truthy (> 0.5), returns immediately.
 *  3. obj_minecart_node Step_0 (0x438c1dc): 146 calls/frame in haunted_cart2. Entire body is gated by `if (!updated)`;
 *     once updated is truthy (> 0.5), returns immediately (skipping 300-byte stack frame + 11 RValue inits/frees).
 *  4. obj_smokecloud Step_1 (0x48fb304): 60-131 calls/frame in smoke rooms even with replays=1. Entire body is three
 *     one-time recording gates (`!recorded`, `in_place && !recorded_set`, `die && !recorded_death`); when all three
 *     gates are false, returns immediately.
 *
 * Compiled with -ffp-contract=off (exact_sources.cmake).
 *
 * Switches (exp_*, read at boot): idlestep0 (nothing installed); idlestepverify (differential verify of F_PointDistance
 * bit-for-bit and hash-check that skipped events mutate zero instance vars/fields); idlestepfault (negative control);
 * idlestepab (fast paths off in every other debug report window). Report line: [IDLESTEP].
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <kubridge.h>

#include "main.h"
#include "so_util.h"
#include "hooks.h"

#define ABI __attribute__((pcs("aapcs")))

typedef struct {
	union {
		double d;
		uint32_t w[2];
	} v;
	uint32_t flags, kind;
} RV;

typedef void ABI (*pdist_fn)(RV *res, void *self, void *other, int argc, RV *args);
typedef void ABI (*event_fn)(void *self, void *other);

enum {
	A_PDIST = 0xdf9cac,
	A_LIGHT_STEP1 = 0x42f5e14,
	A_NODE_STEP0 = 0x438c1dc,
	A_SMOKE_STEP1 = 0x48fb304,
};

static inline uint32_t rd_u32(const void *p, size_t off) {
	uint32_t v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}
static inline void *rd_ptr(const void *p, size_t off) {
	void *v;
	memcpy(&v, (const uint8_t *)p + off, sizeof(v));
	return v;
}

static pdist_fn orig_pdist;
static event_fn orig_light_step1, orig_node_step0, orig_smoke_step1;
static uintptr_t addr_pdist;

static uintptr_t std_get_fn;
static const uint8_t *g_managed_objects;
static const int32_t *var_got_rgb, *var_updated;
static const int32_t *var_recorded, *var_recorded_set, *var_recorded_death, *var_in_place, *var_die;

static int installed;
static int is_verify, is_fault, is_ab, ab_off;
static unsigned st_pd_fast, st_pd_fb, st_light_skip, st_node_skip, st_smoke_skip;
static unsigned v_pd_ok, v_pd_bad, v_skip_ok, v_skip_bad;

static inline RV *hash_peek(const void *entries, uint32_t mask, int32_t var_id) {
	uint32_t key = ((uint32_t)var_id + 1u) & 0x7fffffffu;
	if (!key)
		return NULL;
	uint32_t i = key & mask;
	for (uint32_t d = 0; d <= mask; d++, i = (i + 1u) & mask) {
		const uint8_t *e = (const uint8_t *)entries + 12u * i;
		uint32_t k = rd_u32(e, 8);
		if (k == key)
			return (RV *)rd_ptr(e, 0);
		if (!k || d > ((i - (k & mask)) & mask))
			break;
	}
	return NULL;
}

static inline int inst_table(void *self, const void **out_ent, uint32_t *out_mask) {
	if (!self)
		return 0;
	if (*g_managed_objects && (rd_u32(self, 0x7c) & 0x200000u))
		return 0;
	const void *vt = rd_ptr(self, 0);
	if (!vt || (uintptr_t)rd_ptr(vt, 8) != std_get_fn)
		return 0;
	const void *ht = rd_ptr(self, 0x24);
	if (!ht)
		return 0;
	uint32_t mask = rd_u32(ht, 8);
	const void *ent = rd_ptr(ht, 16);
	if (!ent || mask > 65535u || (mask & (mask + 1u)))
		return 0;
	*out_ent = ent;
	*out_mask = mask;
	return 1;
}

static inline int rv_truthy(const RV *rv) {
	if (!rv)
		return -1;
	uint32_t k = rv->kind & 0xffffffu;
	if (k != 0u && k != 13u)
		return -1;
	return rv->v.d > 0.5 ? 1 : 0;
}

static uint32_t inst_var_hash(void *self) {
	uint32_t h = 2166136261u ^ rd_u32(self, 0x7c);
	const void *ht = rd_ptr(self, 0x24);
	if (!ht)
		return h;
	uint32_t mask = rd_u32(ht, 8);
	const uint8_t *ent = (const uint8_t *)rd_ptr(ht, 16);
	if (!ent || mask > 65535u)
		return h;
	for (uint32_t i = 0; i <= mask; i++) {
		uint32_t k = rd_u32(ent + 12u * i, 8);
		if (!k)
			continue;
		const RV *rv = (const RV *)rd_ptr(ent + 12u * i, 0);
		h = (h ^ k) * 16777619u;
		if (rv) {
			h = (h ^ rv->v.w[0]) * 16777619u;
			h = (h ^ rv->v.w[1]) * 16777619u;
			h = (h ^ (rv->kind & 0xffffffu)) * 16777619u;
		}
	}
	return h;
}

static void verify_noop(const char *tag, event_fn orig, void *self, void *other) {
	uint32_t h0 = inst_var_hash(self);
	orig(self, other);
	uint32_t h1 = inst_var_hash(self);
	if (is_fault)
		h1 ^= 1u;
	if (h0 == h1) {
		v_skip_ok++;
	} else {
		if (v_skip_bad < 8)
			debugPrintf("[IDLESTEP] MISMATCH %s mutated inst %p (%08x -> %08x)\n", tag, self, h0, h1);
		v_skip_bad++;
	}
}

static void ABI fast_pdist(RV *res, void *self, void *other, int argc, RV *args) {
	if (ab_off || argc < 4 || !args ||
			(args[0].kind & 0xffffffu) != 0u || (args[1].kind & 0xffffffu) != 0u ||
			(args[2].kind & 0xffffffu) != 0u || (args[3].kind & 0xffffffu) != 0u) {
		st_pd_fb++;
		orig_pdist(res, self, other, argc, args);
		return;
	}
	volatile float dy = (float)args[3].v.d - (float)args[1].v.d;
	volatile float dx = (float)args[2].v.d - (float)args[0].v.d;
	volatile float dy2 = dy * dy;
	volatile float dx2 = dx * dx;
	volatile float sum = dy2 + dx2;
	double out = (double)sqrtf(sum);
	if (is_verify) {
		if (is_fault)
			out += 1.0;
		orig_pdist(res, self, other, argc, args);
		if ((res->kind & 0xffffffu) == 0u && memcmp(&out, &res->v.d, 8) == 0) {
			v_pd_ok++;
		} else {
			if (v_pd_bad < 8)
				debugPrintf("[IDLESTEP] MISMATCH pdist nat=%.17g ref=%.17g\n", out, res->v.d);
			v_pd_bad++;
		}
		st_pd_fast++;
		return;
	}
	res->v.d = out;
	res->kind = 0u;
	st_pd_fast++;
}

static void ABI fast_light_step1(void *self, void *other) {
	const void *ent;
	uint32_t mask;
	if (!ab_off && inst_table(self, &ent, &mask)) {
		int t = rv_truthy(hash_peek(ent, mask, var_got_rgb[1]));
		if (t == 1) {
			st_light_skip++;
			if (is_verify)
				verify_noop("light_step1", orig_light_step1, self, other);
			return;
		}
	}
	orig_light_step1(self, other);
}

static void ABI fast_node_step0(void *self, void *other) {
	const void *ent;
	uint32_t mask;
	if (!ab_off && inst_table(self, &ent, &mask)) {
		int t = rv_truthy(hash_peek(ent, mask, var_updated[1]));
		if (t == 1) {
			st_node_skip++;
			if (is_verify)
				verify_noop("node_step0", orig_node_step0, self, other);
			return;
		}
	}
	orig_node_step0(self, other);
}

static void ABI fast_smoke_step1(void *self, void *other) {
	const void *ent;
	uint32_t mask;
	if (!ab_off && inst_table(self, &ent, &mask)) {
		int rec = rv_truthy(hash_peek(ent, mask, var_recorded[1]));
		if (rec == 1) {
			int inp = rv_truthy(hash_peek(ent, mask, var_in_place[1]));
			int rec_s = (inp == 1) ? rv_truthy(hash_peek(ent, mask, var_recorded_set[1])) : 1;
			int die = rv_truthy(hash_peek(ent, mask, var_die[1]));
			int rec_d = (die == 1) ? rv_truthy(hash_peek(ent, mask, var_recorded_death[1])) : 1;
			if (inp >= 0 && rec_s == 1 && die >= 0 && rec_d == 1) {
				st_smoke_skip++;
				if (is_verify)
					verify_noop("smoke_step1", orig_smoke_step1, self, other);
				return;
			}
		}
	}
	orig_smoke_step1(self, other);
}

int idle_step_known_hook(uintptr_t addr, uint32_t w0, uint32_t w1) {
	if (!installed || w0 != 0xe51ff004u)
		return 0;
	return addr == addr_pdist && w1 == (uint32_t)(uintptr_t)fast_pdist;
}

void idle_step_native_install(void) {
	if (installed || exp_flag("idlestep0"))
		return;
	uintptr_t a_pd = so_symbol(&yoyoloader_mod, "_Z15F_PointDistanceR6RValueP9CInstanceS2_iPS_");
	uintptr_t a_ls = so_symbol(&yoyoloader_mod, "_Z33gml_Object_obj_lightsource_Step_1P9CInstanceS0_");
	uintptr_t a_mn = so_symbol(&yoyoloader_mod, "_Z35gml_Object_obj_minecart_node_Step_0P9CInstanceS0_");
	uintptr_t a_ss = so_symbol(&yoyoloader_mod, "_Z32gml_Object_obj_smokecloud_Step_1P9CInstanceS0_");
	if (!a_pd || !a_ls || !a_mn || !a_ss)
		return;
	uintptr_t bias = a_pd - A_PDIST;
	if (a_ls != bias + A_LIGHT_STEP1 || a_mn != bias + A_NODE_STEP0 || a_ss != bias + A_SMOKE_STEP1)
		return;
	if (rd_u32((void *)a_pd, 0) != 0xe92d48f0u || rd_u32((void *)a_pd, 4) != 0xe28db010u ||
			rd_u32((void *)a_ls, 0) != 0xe92d4bf0u || rd_u32((void *)a_ls, 4) != 0xe28db018u ||
			rd_u32((void *)a_mn, 0) != 0xe92d4ff0u || rd_u32((void *)a_mn, 4) != 0xe28db01cu ||
			rd_u32((void *)a_ss, 0) != 0xe92d4ff0u || rd_u32((void *)a_ss, 4) != 0xe28db01cu) {
		debugPrintf("native idle steps & point_distance: skipped (entry modified)\n");
		return;
	}
	// Check key exit branches for lightsource Step_1 and minecart_node Step_0
	if (rd_u32((void *)(a_ls + 0x74), 0) != 0x1a0000a1u || rd_u32((void *)(a_mn + 0x100), 0) != 0x1a000199u) {
		debugPrintf("native idle steps & point_distance: NOT installed (code mismatch)\n");
		return;
	}
	std_get_fn = so_symbol(&yoyoloader_mod, "_ZN12YYObjectBase19InternalGetYYVarRefEi");
	g_managed_objects = (const uint8_t *)so_symbol(&yoyoloader_mod, "g_enableManagedObjects");
	var_got_rgb = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_got_rgb");
	var_updated = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_updated");
	var_recorded = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_recorded");
	var_recorded_set = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_recorded_set");
	var_recorded_death = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_recorded_death");
	var_in_place = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_in_place");
	var_die = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_die");
	if (!std_get_fn || !g_managed_objects || !var_got_rgb || !var_updated ||
			!var_recorded || !var_recorded_set || !var_recorded_death || !var_in_place || !var_die) {
		debugPrintf("native idle steps & point_distance: NOT installed (symbols)\n");
		return;
	}
	orig_pdist = (pdist_fn)entry_hook(a_pd, fast_pdist);
	orig_light_step1 = (event_fn)entry_hook(a_ls, fast_light_step1);
	orig_node_step0 = (event_fn)entry_hook(a_mn, fast_node_step0);
	orig_smoke_step1 = (event_fn)entry_hook(a_ss, fast_smoke_step1);
	if (!orig_pdist || !orig_light_step1 || !orig_node_step0 || !orig_smoke_step1)
		return;
	addr_pdist = a_pd;
	if (debugMode) {
		is_verify = exp_flag("idlestepverify");
		is_fault = exp_flag("idlestepfault");
		is_ab = exp_flag("idlestepab");
	}
	installed = 1;
	debugPrintf("native idle steps & point_distance: installed%s%s%s\n",
		is_verify ? " [verify]" : "", is_fault ? " [FAULT]" : "", is_ab ? " [ab]" : "");
}

void idle_step_native_report(int frames) {
	if (!installed || !frames)
		return;
	if (is_verify || is_ab) {
		float f = (float)frames;
		if (is_verify)
			debugPrintf("[IDLESTEP] /f: pdist %.1f (fb %.1f) light1 %.1f node0 %.1f smoke1 %.1f%s | verify pdist %u ok %u mismatch, skip %u ok %u mismatch\n",
				st_pd_fast / f, st_pd_fb / f, st_light_skip / f, st_node_skip / f, st_smoke_skip / f,
				is_ab ? (ab_off ? " | A/B off" : " | A/B on") : "",
				v_pd_ok, v_pd_bad, v_skip_ok, v_skip_bad);
		else
			debugPrintf("[IDLESTEP] /f: pdist %.1f (fb %.1f) light1 %.1f node0 %.1f smoke1 %.1f%s\n",
				st_pd_fast / f, st_pd_fb / f, st_light_skip / f, st_node_skip / f, st_smoke_skip / f,
				is_ab ? (ab_off ? " | A/B off" : " | A/B on") : "");
	}
	st_pd_fast = st_pd_fb = st_light_skip = st_node_skip = st_smoke_skip = 0;
	if (is_ab)
		ab_off = !ab_off;
}
