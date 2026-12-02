/*
 * meeting_native.c: exact natives for block_meeting, ground_meeting, on_a_slope, and jumpdown_meeting.
 * Target libyoyo SHA256 ab7014c19c449858c8ea53c75b2c7cd3d78642d6aad60297aa0d7db456bd4701 (Katana ZERO 1.1.10); ELF
 * addresses below.
 *
 * Combat rooms (bunker2_3, haunted_alien2, club_4_2) spend ~1.20 / 0.90 / 0.34 ms/frame in block_meeting (27-100
 * calls/f), ~1.13 / 0.85 / 0.34 ms/frame in ground_meeting (19-60 calls/f), and ~0.68 / 0.42 / 0.06 ms/frame in
 * on_a_slope (calling ground_meeting up to 6 times through YYC script dispatch). Each compiled script spends ~4-10 us
 * on SYYStackTrace setup, RValue temporaries, YYGML_CallLegacyFunction / F_PlaceMeeting / F_InstancePlace /
 * PerformColTest plumbing, and YYGML_Variable_GetValue instance-hash lookups for obj_firstframe.first and
 * blk.draw_layer.
 *
 * The four scripts (verified by FNV-1a code hash at install):
 *   block_meeting(x, y)     @ 0x153c770: if (obj_firstframe.first) return place_meeting(x, y, obj_block);
 *                                        blk = instance_place(x, y, draw_layer == 1 ? obj_block_background : obj_block);
 *                                        return blk != noone && blk.draw_layer == draw_layer;
 *   ground_meeting(x, y)    @ 0x19d2164: if (block_meeting(x, y)) return true;
 *                                        if (vsp >= 0) {
 *                                            if (place_meeting(x, y, obj_jumpthrough) && !place_meeting(x, y - abs(vsp) - 1, obj_jumpthrough)) return true;
 *                                            if (is_player && place_meeting(x, y, obj_cable) && !place_meeting(x, y - abs(vsp) - 1, obj_cable)) {
 *                                                if (on_cable == false && state == 3) on_cable = true;
 *                                                return true;
 *                                            }
 *                                        }
 *                                        return false;
 *   on_a_slope()            @ 0x31defe8: (ground_meeting(x, y+1) && ground_meeting(x+2, y) && !ground_meeting(x-2, y))
 *                                        || (ground_meeting(x, y+1) && ground_meeting(x-2, y) && !ground_meeting(x+2, y))
 *                                        Preserves both short-circuit chains in exact order while avoiding YYC script
 *                                        dispatch and RValue temporary overhead.
 *   jumpdown_meeting(x, y)  @ 0x314b480: self.arg0 = x; self.arg1 = y; same as ground_meeting with (jumpdown == false)
 *                                        instead of (vsp >= 0).
 *
 * This file is built with -ffp-contract=off. All queries go through place_native_query() directly (bypassing
 * YYGML_CallLegacyFunction / F_InstancePlace / PerformColTest), instance variables are read directly via inlined
 * YYObjectBase::InternalReadYYVar (verified by code hash), and obj_firstframe.first is read from obj_firstframe's
 * single active instance when no object-change or activation is pending. Any unexpected type or missing precondition
 * runs the original script before any side effect occurs.
 *
 * Switches (exp_*, read at boot): meetingnative0 (nothing installed); meetingverify (differential check: runs native,
 * restores any mutated vars, runs original with nested hooks bypassed, compares result RV and mutated vars; game
 * continues with original state); meetingfault (negative control: inverts 1 in 64 native results per script);
 * meetingab (in-run A/B, toggling all four natives per report window); meetingprof (per-script time in us/call and
 * ms/frame). Report: [MEETING] (debugMode).
 */
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <psp2/kernel/processmgr.h>

#include "main.h"
#include "so_util.h"
#include "hooks.h"

#define ABI __attribute__((pcs("aapcs")))
#define U32(p, o) (*(uint32_t *)((char *)(p) + (o)))
#define I32(p, o) (*(int32_t *)((char *)(p) + (o)))
#define F32(p, o) (*(float *)((char *)(p) + (o)))
#define PTR(p, o) (*(char **)((char *)(p) + (o)))

typedef struct __attribute__((packed, aligned(4))) {
	union { double d; uint64_t bits; uint32_t w[2]; int32_t i32; } v;
	uint32_t flags, kind;
} RV;

typedef RV *ABI (*script_fn)(void *self, void *other, RV *result, int argc, RV **argv);
typedef RV *ABI (*var_fn)(void *inst, int id);
typedef int ABI (*compare_fn)(const RV *a, const RV *b, double eps, int throw_err);
typedef bool ABI (*bool_fn)(const RV *v);
typedef double ABI (*real_fn)(const RV *v);
typedef void ABI (*free_fn)(RV *v);
typedef void ABI (*varget_fn)(const RV *inst, int id, int index, RV *out, int, int);
typedef int (*obj_find_fn)(const char *name);

extern void *place_native_query(void *self, float px, float py, int sel, int bool_only);
extern int place_native_selector_safe(int sel);
extern int crt_would_skip(void *inst);

enum {
	OBJ_BLOCK_BG = 0x36,
	OBJ_BLOCK = 0x39,
	OBJ_CABLE = 0x5f,
	OBJ_FIRSTFRAME = 0x1b4,
	OBJ_JUMPTHROUGH = 0x24a,

	A_BLOCK_MEETING = 0x153c770,
	A_GROUND_MEETING = 0x19d2164,
	A_ON_A_SLOPE = 0x31defe8,
	A_JUMPDOWN_MEETING = 0x314b480,
	A_READ_YYVAR = 0xf214ac,
};

#define KIND(v) ((v)->kind & 0xffffffu)
#define NEEDS_FREE(v) ((0x46u >> (KIND(v) & 31u)) & 1u && KIND(v) < 32u)

static int installed;
static int m_verify, m_fault, m_ab, m_prof, m_ab_off;
static int in_verify; // >0 while running reference orig_* so nested script calls stay original

static script_fn orig_block, orig_ground, orig_slope, orig_jumpdown;
static compare_fn yy_compare;
static bool_fn yy_bool;
static real_fn yy_real_ex;
static free_fn yy_free;
static varget_fn yy_var_get;
static obj_find_fn object_find;
static const double *epsilon;
static void ***object_hash;
static const uint32_t *change_array, *activate_array;
static const int *v_first, *v_draw_layer, *v_vsp, *v_is_player, *v_on_cable, *v_state, *v_arg0, *v_arg1, *v_jumpdown;
static uint32_t *v_dirty_list, *v_test_list;
static void **v_inst_ptr, **v_inst_list;

static void *cached_hash;
static void *ff_object;
static int objs_verified; // 0 unchecked, 1 ok, -1 mismatch

// Per-window stats: [0]=block, [1]=ground, [2]=slope, [3]=jumpdown
static unsigned m_nat[4], m_fb[4];
static uint32_t m_us[4][2], m_us_n[4][2]; // [script][native?]
// Session verify stats
static unsigned mv_calls[4], mv_bad[4], mv_skipped[4];
static unsigned fault_cnt[4];

static inline int apart(const RV *a, const RV *b) {
	uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
	return x >= y + 16 || y >= x + 16;
}

static inline RV *rd_vtable(void *inst, const int *desc) {
	return (*(var_fn *)(*(uint8_t **)inst + 8))(inst, desc[1]);
}
static inline RV *wr_vtable(void *inst, const int *desc) {
	return (*(var_fn *)(*(uint8_t **)inst + 0xc))(inst, desc[1]);
}

// Inline YYObjectBase::InternalReadYYVar (0xf214ac..0xf21544): pure read, returns NULL if absent
static inline RV *read_yyvar(void *inst, int id) {
	const uint32_t *map = *(const uint32_t *const *)((const char *)inst + 0x24);
	if (!map)
		return NULL;
	uint32_t key = (uint32_t)(id + 1) & 0x7fffffffu;
	uint32_t mask = map[2];
	const uint32_t *entries = (const uint32_t *)map[4];
	uint32_t idx = key & mask;
	uint32_t k = entries[idx * 3 + 2];
	if (k == key)
		return (RV *)entries[idx * 3];
	uint32_t size = map[0];
	uint32_t dist = 0;
	while (k != 0) {
		uint32_t probe = (size - (k & mask) + idx) & mask;
		if ((int32_t)dist > (int32_t)probe)
			return NULL;
		idx = (idx + 1) & mask;
		dist++;
		k = entries[idx * 3 + 2];
		if (k == key)
			return (RV *)entries[idx * 3];
	}
	return NULL;
}

static inline int compare_real(double a, double b, int throw_err) {
	double d = a - b, eps = *epsilon;
	if (d != d) {
		RV x = { .v.d = a, .flags = 0, .kind = 0 };
		RV y = { .v.d = b, .flags = 0, .kind = 0 };
		return yy_compare(&x, &y, eps, throw_err);
	}
	int r = d < 0.0 ? -1 : 1;
	return fabs(d) <= eps ? 0 : r;
}

static int verify_obj_ids(void) {
	if (objs_verified)
		return objs_verified > 0;
	if (!*object_hash)
		return 0;
	int ok = object_find("obj_block") == OBJ_BLOCK &&
		object_find("obj_block_background") == OBJ_BLOCK_BG &&
		object_find("obj_firstframe") == OBJ_FIRSTFRAME &&
		object_find("obj_jumpthrough") == OBJ_JUMPTHROUGH &&
		object_find("obj_cable") == OBJ_CABLE;
	objs_verified = ok ? 1 : -1;
	return ok;
}

// Returns 0 (false), 1 (true), or -1 (fallback to original script)
static inline int read_firstframe(void) {
	if (!verify_obj_ids() || v_first[1] < 0 || v_draw_layer[1] < 0)
		return -1;
	if (change_array[2] || activate_array[2])
		return -1;
	void *h = *object_hash;
	if (!h)
		return -1;
	if (h != cached_hash) {
		cached_hash = h;
		ff_object = NULL;
	}
	if (!ff_object) {
		uint32_t *hash = (uint32_t *)h;
		uint32_t *node = ((uint32_t **)hash[0])[2 * ((uint32_t)OBJ_FIRSTFRAME & hash[1])];
		for (; node; node = (uint32_t *)node[1]) {
			if ((int)node[2] == OBJ_FIRSTFRAME) {
				ff_object = (void *)node[3];
				break;
			}
		}
		if (!ff_object)
			return -1;
	}
	if (I32(ff_object, 0x4c) != 1)
		return -1;
	uint32_t *node = *(uint32_t **)((char *)ff_object + 0x44);
	void *ff = node ? (void *)node[2] : NULL;
	if (!ff || node[0] || (U32(ff, 0x7c) & 0x100007u) != 4u)
		return -1;
	RV *vf = read_yyvar(ff, v_first[1]);
	if (!vf || (KIND(vf) != 13 && KIND(vf) != 0))
		return -1;
	return vf->v.d > 0.5 ? 1 : 0;
}

// Core block_meeting(self, x, y). Returns 1 on success (*out = 0/1), 0 to fall back (no query done yet).
static int block_meeting_core(void *self, double x, double y, int *out) {
	int first = read_firstframe();
	if (first < 0)
		return 0;
	if (first) {
		*out = place_native_query(self, (float)x, (float)y, OBJ_BLOCK, 1) != NULL;
		return 1;
	}
	RV *sdl = read_yyvar(self, v_draw_layer[1]);
	if (!sdl || KIND(sdl) != 0)
		return 0;
	int sel = (compare_real(sdl->v.d, 1.0, 0) == 0) ? OBJ_BLOCK_BG : OBJ_BLOCK;
	void *blk = place_native_query(self, (float)x, (float)y, sel, 0);
	if (!blk) {
		*out = 0;
		return 1;
	}
	RV *bdl = read_yyvar(blk, v_draw_layer[1]);
	if (bdl) {
		if (KIND(bdl) == 0)
			*out = (compare_real(bdl->v.d, sdl->v.d, 0) == 0);
		else
			*out = (yy_compare(bdl, sdl, *epsilon, 0) == 0);
		return 1;
	}
	// Fallback variable get if blk lacks draw_layer in its map
	RV bref = { .v.bits = 0, .flags = 0, .kind = 15 };
	uint32_t br[2] = { U32(blk, 0x80), 0x4000001u };
	memcpy(&bref.v, br, 8);
	RV tmp = { .v.bits = 0, .flags = 0, .kind = 0xffffffu };
	yy_var_get(&bref, v_draw_layer[1], (int)0x80000000, &tmp, 0, 0);
	int eq = (yy_compare(&tmp, sdl, *epsilon, 0) == 0);
	if (NEEDS_FREE(&tmp))
		yy_free(&tmp);
	*out = eq;
	return 1;
}

// Shared jumpthrough + player cable tail of ground_meeting and jumpdown_meeting
static int jumpthrough_cable_tail(void *self, double x, double y) {
	float fx = (float)x, fy = (float)y;
	if (place_native_query(self, fx, fy, OBJ_JUMPTHROUGH, 1)) {
		RV *vsp = read_yyvar(self, v_vsp[1]);
		if (!vsp)
			vsp = rd_vtable(self, v_vsp);
		double vsp_d = (KIND(vsp) == 0) ? vsp->v.d : yy_real_ex(vsp);
		double y2 = (y - fabs(vsp_d)) - 1.0;
		if (!place_native_query(self, fx, (float)y2, OBJ_JUMPTHROUGH, 1))
			return 1;
	}
	RV *isp = read_yyvar(self, v_is_player[1]);
	if (!isp)
		isp = rd_vtable(self, v_is_player);
	int is_pl = (KIND(isp) == 0 || KIND(isp) == 13) ? (isp->v.d > 0.5) : (yy_bool(isp) != 0);
	if (!is_pl)
		return 0;
	if (!place_native_query(self, fx, fy, OBJ_CABLE, 1))
		return 0;
	RV *vsp = read_yyvar(self, v_vsp[1]);
	if (!vsp)
		vsp = rd_vtable(self, v_vsp);
	double vsp_d = (KIND(vsp) == 0) ? vsp->v.d : yy_real_ex(vsp);
	double y2 = (y - fabs(vsp_d)) - 1.0;
	if (place_native_query(self, fx, (float)y2, OBJ_CABLE, 1))
		return 0;
	// Player landing on cable: if (on_cable == false && state == 3) on_cable = true;
	RV *oc = read_yyvar(self, v_on_cable[1]);
	if (!oc)
		oc = rd_vtable(self, v_on_cable);
	RV r_false = { .v.d = 0.0, .flags = 0, .kind = 13 };
	if (yy_compare(oc, &r_false, *epsilon, 0) == 0) {
		RV *st = read_yyvar(self, v_state[1]);
		if (!st)
			st = rd_vtable(self, v_state);
		RV r_three = { .v.d = 3.0, .flags = 0, .kind = 0 };
		if (yy_compare(st, &r_three, *epsilon, 0) == 0) {
			RV *slot = wr_vtable(self, v_on_cable);
			if (NEEDS_FREE(slot))
				yy_free(slot);
			slot->v.d = 1.0;
			slot->kind = 13;
		}
	}
	return 1;
}

// Core ground_meeting(self, x, y). Returns 1 on success (*out = 0/1), 0 to fall back (no query done yet).
static int ground_meeting_core(void *self, double x, double y, int *out) {
	if (v_vsp[1] < 0 || v_is_player[1] < 0 || v_on_cable[1] < 0 || v_state[1] < 0)
		return 0;
	int bm = 0;
	if (!block_meeting_core(self, x, y, &bm))
		return 0;
	if (bm) {
		*out = 1;
		return 1;
	}
	RV *vsp = read_yyvar(self, v_vsp[1]);
	if (!vsp)
		vsp = rd_vtable(self, v_vsp);
	int cmp_vsp;
	if (KIND(vsp) == 0)
		cmp_vsp = compare_real(vsp->v.d, 0.0, 1);
	else {
		RV zero = { .v.d = 0.0, .flags = 0, .kind = 0 };
		cmp_vsp = yy_compare(vsp, &zero, *epsilon, 1);
	}
	if (cmp_vsp < 0) {
		*out = 0;
		return 1;
	}
	*out = jumpthrough_cable_tail(self, x, y);
	return 1;
}

// Core jumpdown_meeting(self, arg0, arg1). Returns 1 on success (*out = 0/1), 0 to fall back (no state changed).
static int jumpdown_meeting_core(void *self, const RV *a0, const RV *a1, int *out) {
	if (v_arg0[1] < 0 || v_arg1[1] < 0 || v_jumpdown[1] < 0 || v_vsp[1] < 0 ||
			v_is_player[1] < 0 || v_on_cable[1] < 0 || v_state[1] < 0)
		return 0;
	// Check block_meeting preconditions BEFORE mutating self.arg0 / self.arg1
	int first = read_firstframe();
	if (first < 0)
		return 0;
	if (!first) {
		RV *sdl = read_yyvar(self, v_draw_layer[1]);
		if (!sdl || KIND(sdl) != 0)
			return 0;
	}
	// Write self.arg0 = *a0; self.arg1 = *a1 (both are KIND == 0 reals)
	RV v0 = *a0, v1 = *a1;
	RV *s0 = read_yyvar(self, v_arg0[1]);
	if (!s0)
		s0 = wr_vtable(self, v_arg0);
	if (s0 != a0) {
		if (NEEDS_FREE(s0))
			yy_free(s0);
		*s0 = v0;
	}
	RV *s1 = read_yyvar(self, v_arg1[1]);
	if (!s1)
		s1 = wr_vtable(self, v_arg1);
	if (s1 != a1) {
		if (NEEDS_FREE(s1))
			yy_free(s1);
		*s1 = v1;
	}
	double x = v0.v.d, y = v1.v.d;
	int bm = 0;
	if (!block_meeting_core(self, x, y, &bm))
		return 0;
	if (bm) {
		*out = 1;
		return 1;
	}
	RV *jd = read_yyvar(self, v_jumpdown[1]);
	if (!jd)
		jd = rd_vtable(self, v_jumpdown);
	RV r_false = { .v.d = 0.0, .flags = 0, .kind = 13 };
	if (yy_compare(jd, &r_false, *epsilon, 0) != 0) {
		*out = 0;
		return 1;
	}
	*out = jumpthrough_cable_tail(self, x, y);
	return 1;
}

static void record_verify_diff(int id, const char *name, const char *what, const RV *na, const RV *orv) {
	mv_bad[id]++;
	if (mv_bad[id] <= 8)
		debugPrintf("[MEETING] verify %s: %s differs (native kind=%u val=%f, orig kind=%u val=%f)\n",
			name, what, (unsigned)na->kind, na->v.d, (unsigned)orv->kind, orv->v.d);
}

static int verify_tree_safe(void *self, int include_ground) {
	if (!v_dirty_list || v_dirty_list[0] != (uint32_t)v_dirty_list)
		return 0;
	if (!crt_would_skip(self))
		return 0;
	if (!place_native_selector_safe(OBJ_BLOCK) || !place_native_selector_safe(OBJ_BLOCK_BG))
		return 0;
	if (include_ground && (!place_native_selector_safe(OBJ_JUMPTHROUGH) || !place_native_selector_safe(OBJ_CABLE)))
		return 0;
	return 1;
}

static RV *ABI native_block_meeting(void *self, void *other, RV *result, int argc, RV **argv) {
	if (in_verify || (m_ab_off && !m_verify)) {
		uint32_t t0 = m_prof && !in_verify ? sceKernelGetProcessTimeLow() : 0;
		RV *r = orig_block(self, other, result, argc, argv);
		if (m_prof && !in_verify) { m_us[0][0] += sceKernelGetProcessTimeLow() - t0; m_us_n[0][0]++; }
		return r;
	}
	uint32_t t0 = m_prof ? sceKernelGetProcessTimeLow() : 0;
	int ans = 0, ok = 0;
	if (result && self && I32(self, 0x50) == 1 && argc >= 2 && argv && argv[0] && argv[1] &&
			KIND(argv[0]) == 0 && KIND(argv[1]) == 0 && apart(result, argv[0]) && apart(result, argv[1]) &&
			(!m_verify || verify_tree_safe(self, 0))) {
		ok = block_meeting_core(self, argv[0]->v.d, argv[1]->v.d, &ans);
	}
	if (ok) {
		RV before = *result;
		if (m_verify && m_fault && ++fault_cnt[0] % 64 == 0)
			ans = !ans;
		result->v.d = ans ? 1.0 : 0.0;
		result->kind = 13;
		m_nat[0]++;
		if (m_verify) {
			RV check = before;
			in_verify++;
			orig_block(self, other, &check, argc, argv);
			in_verify--;
			mv_calls[0]++;
			if (check.kind != result->kind || check.v.bits != result->v.bits || check.flags != result->flags)
				record_verify_diff(0, "block_meeting", "result", result, &check);
			*result = check;
		}
		if (m_prof) { m_us[0][1] += sceKernelGetProcessTimeLow() - t0; m_us_n[0][1]++; }
		return result;
	}
	m_fb[0]++;
	if (m_verify)
		mv_skipped[0]++;
	in_verify++;
	RV *r = orig_block(self, other, result, argc, argv);
	in_verify--;
	if (m_prof) { m_us[0][0] += sceKernelGetProcessTimeLow() - t0; m_us_n[0][0]++; }
	return r;
}

static RV *ABI native_ground_meeting(void *self, void *other, RV *result, int argc, RV **argv) {
	if (in_verify || (m_ab_off && !m_verify)) {
		uint32_t t0 = m_prof && !in_verify ? sceKernelGetProcessTimeLow() : 0;
		RV *r = orig_ground(self, other, result, argc, argv);
		if (m_prof && !in_verify) { m_us[1][0] += sceKernelGetProcessTimeLow() - t0; m_us_n[1][0]++; }
		return r;
	}
	uint32_t t0 = m_prof ? sceKernelGetProcessTimeLow() : 0;
	int ans = 0, ok = 0;
	RV *oc_slot = NULL, oc_before = {0}, oc_after_nat = {0};
	int has_oc = 0;
	if (result && self && I32(self, 0x50) == 1 && argc >= 2 && argv && argv[0] && argv[1] &&
			KIND(argv[0]) == 0 && KIND(argv[1]) == 0 && apart(result, argv[0]) && apart(result, argv[1]) &&
			(!m_verify || verify_tree_safe(self, 1))) {
		if (m_verify && v_on_cable[1] >= 0) {
			oc_slot = read_yyvar(self, v_on_cable[1]);
			if (oc_slot) { oc_before = *oc_slot; has_oc = 1; }
		}
		ok = ground_meeting_core(self, argv[0]->v.d, argv[1]->v.d, &ans);
	}
	if (ok) {
		RV before = *result;
		if (m_verify && m_fault && ++fault_cnt[1] % 64 == 0)
			ans = !ans;
		result->v.d = ans ? 1.0 : 0.0;
		result->kind = 13;
		m_nat[1]++;
		if (m_verify) {
			if (has_oc) {
				oc_after_nat = *oc_slot;
				*oc_slot = oc_before;
			}
			RV check = before;
			in_verify++;
			orig_ground(self, other, &check, argc, argv);
			in_verify--;
			mv_calls[1]++;
			if (check.kind != result->kind || check.v.bits != result->v.bits || check.flags != result->flags)
				record_verify_diff(1, "ground_meeting", "result", result, &check);
			if (has_oc && (oc_slot->kind != oc_after_nat.kind || oc_slot->v.bits != oc_after_nat.v.bits))
				record_verify_diff(1, "ground_meeting", "on_cable", &oc_after_nat, oc_slot);
			*result = check;
		}
		if (m_prof) { m_us[1][1] += sceKernelGetProcessTimeLow() - t0; m_us_n[1][1]++; }
		return result;
	}
	m_fb[1]++;
	if (m_verify)
		mv_skipped[1]++;
	in_verify++;
	RV *r = orig_ground(self, other, result, argc, argv);
	in_verify--;
	if (m_prof) { m_us[1][0] += sceKernelGetProcessTimeLow() - t0; m_us_n[1][0]++; }
	return r;
}

// Verify collision-state snapshot (used when m_verify is set on on_a_slope)
#define M_MAXL 128
typedef struct {
	uint32_t self_f[7]; // flags, x, y, bbox[4]
	uint32_t links[6];  // +0x15c..+0x173 (test + dirty node links)
	void *res, *list;
	int nd, nt;
	void *dirty[M_MAXL], *test[M_MAXL];
	uint32_t test_w[M_MAXL][3];
	uint32_t test_sent[2];
} MColSnap;
static MColSnap mc_pre, mc_nat, mc_ori;

static int m_walk(uint32_t *sent, void **out) {
	int n = 0;
	for (uint32_t *p = (uint32_t *)sent[0]; p != sent; p = (uint32_t *)p[0]) {
		if (!p || n == M_MAXL)
			return -1;
		out[n++] = p;
	}
	return n;
}
static void m_list_reset(uint32_t *sent, void **nodes, int n) {
	for (int i = 0; i < n; i++) {
		uint32_t *p = nodes[i];
		p[0] = p[1] = (uint32_t)p;
		p[2] = 0;
	}
	sent[0] = sent[1] = (uint32_t)sent;
}
static int m_col_take(MColSnap *s, void *self) {
	if (!v_dirty_list || !v_test_list || !v_inst_ptr || !v_inst_list)
		return 0;
	s->self_f[0] = U32(self, 0x7c);
	s->self_f[1] = U32(self, 0xb8);
	s->self_f[2] = U32(self, 0xbc);
	memcpy(&s->self_f[3], (char *)self + 0xec, 16);
	memcpy(s->links, (char *)self + 0x15c, 24);
	s->res = *v_inst_ptr;
	s->list = *v_inst_list;
	s->nd = m_walk(v_dirty_list, s->dirty);
	s->nt = m_walk(v_test_list, s->test);
	if (s->nd < 0 || s->nt < 0)
		return 0;
	for (int i = 0; i < s->nt; i++)
		memcpy(s->test_w[i], s->test[i], 12);
	s->test_sent[0] = v_test_list[0];
	s->test_sent[1] = v_test_list[1];
	return 1;
}
static void m_col_restore(const MColSnap *pre, const MColSnap *cur, void *self) {
	if (cur->nd > 0)
		m_list_reset(v_dirty_list, (void **)cur->dirty, cur->nd);
	if (cur->nt > 0)
		m_list_reset(v_test_list, (void **)cur->test, cur->nt);
	for (int i = 0; i < pre->nt; i++)
		memcpy(pre->test[i], pre->test_w[i], 12);
	v_test_list[0] = pre->test_sent[0];
	v_test_list[1] = pre->test_sent[1];
	U32(self, 0x7c) = pre->self_f[0];
	U32(self, 0xb8) = pre->self_f[1];
	U32(self, 0xbc) = pre->self_f[2];
	memcpy((char *)self + 0xec, &pre->self_f[3], 16);
	memcpy((char *)self + 0x15c, pre->links, 24);
	*v_inst_ptr = pre->res;
	*v_inst_list = pre->list;
}
static int m_col_same(const MColSnap *a, const MColSnap *b) {
	if (memcmp(a->self_f, b->self_f, sizeof(a->self_f)) || memcmp(a->links, b->links, sizeof(a->links)))
		return 0;
	if (a->nd != b->nd || (a->nd > 0 && memcmp(a->dirty, b->dirty, (size_t)a->nd * sizeof(void *))))
		return 0;
	if (a->nt != b->nt || (a->nt > 0 && memcmp(a->test, b->test, (size_t)a->nt * sizeof(void *))))
		return 0;
	if ((a->res != NULL) != (b->res != NULL) || a->list != b->list)
		return 0;
	return 1;
}

static int ground_meeting_admit(void *self) {
	if (v_vsp[1] < 0 || v_is_player[1] < 0 || v_on_cable[1] < 0 || v_state[1] < 0)
		return 0;
	int first = read_firstframe();
	if (first < 0)
		return 0;
	if (!first) {
		RV *sdl = read_yyvar(self, v_draw_layer[1]);
		if (!sdl || KIND(sdl) != 0)
			return 0;
	}
	return 1;
}

static RV *ABI native_on_a_slope(void *self, void *other, RV *result, int argc, RV **argv) {
	if (in_verify || (m_ab_off && !m_verify)) {
		uint32_t t0 = m_prof && !in_verify ? sceKernelGetProcessTimeLow() : 0;
		RV *r = orig_slope(self, other, result, argc, argv);
		if (m_prof && !in_verify) { m_us[2][0] += sceKernelGetProcessTimeLow() - t0; m_us_n[2][0]++; }
		return r;
	}
	uint32_t t0 = m_prof ? sceKernelGetProcessTimeLow() : 0;
	int ans = 0, ok = 0;
	RV *oc_slot = NULL, oc_before = {0}, oc_after_nat = {0};
	int has_oc = 0, has_col = 0;
	if (result && self && I32(self, 0x50) == 1 && ground_meeting_admit(self) &&
			(!m_verify || verify_tree_safe(self, 1))) {
		if (m_verify) {
			if (v_on_cable[1] >= 0) {
				oc_slot = read_yyvar(self, v_on_cable[1]);
				if (oc_slot) { oc_before = *oc_slot; has_oc = 1; }
			}
			has_col = m_col_take(&mc_pre, self) && mc_pre.nd == 0;
		}
		double x = (double)F32(self, 0xb8);
		double y = (double)F32(self, 0xbc);
		int a = 0, b = 0, c = 0;
		ok = 1;
		// Chain 1: ground_meeting(x, y + 1) && ground_meeting(x + 2, y) && !ground_meeting(x - 2, y)
		if (ground_meeting_core(self, x, y + 1.0, &a) && a) {
			if (ground_meeting_core(self, x + 2.0, y, &b) && b) {
				if (ground_meeting_core(self, x - 2.0, y, &c) && !c)
					ans = 1;
			}
		}
		// Chain 2: ground_meeting(x, y + 1) && ground_meeting(x - 2, y) && !ground_meeting(x + 2, y)
		if (!ans) {
			a = b = c = 0;
			if (ground_meeting_core(self, x, y + 1.0, &a) && a) {
				if (ground_meeting_core(self, x - 2.0, y, &b) && b) {
					if (ground_meeting_core(self, x + 2.0, y, &c) && !c)
						ans = 1;
				}
			}
		}
	}
	if (ok) {
		RV before = *result;
		if (m_verify && m_fault && ++fault_cnt[2] % 64 == 0)
			ans = !ans;
		result->v.d = ans ? 1.0 : 0.0;
		result->kind = 13;
		m_nat[2]++;
		if (m_verify) {
			if (has_oc) {
				oc_after_nat = *oc_slot;
				*oc_slot = oc_before;
			}
			int nat_col_ok = has_col && m_col_take(&mc_nat, self);
			if (nat_col_ok)
				m_col_restore(&mc_pre, &mc_nat, self);
			RV check = before;
			in_verify++;
			orig_slope(self, other, &check, argc, argv);
			in_verify--;
			mv_calls[2]++;
			if (check.kind != result->kind || check.v.bits != result->v.bits || check.flags != result->flags)
				record_verify_diff(2, "on_a_slope", "result", result, &check);
			if (has_oc && (oc_slot->kind != oc_after_nat.kind || oc_slot->v.bits != oc_after_nat.v.bits))
				record_verify_diff(2, "on_a_slope", "on_cable", &oc_after_nat, oc_slot);
			if (nat_col_ok && m_col_take(&mc_ori, self) && !m_col_same(&mc_nat, &mc_ori)) {
				mv_bad[2]++;
				if (mv_bad[2] <= 8)
					debugPrintf("[MEETING] verify on_a_slope: collision state differs (flags %08x/%08x, dirty %d/%d, test %d/%d)\n",
						(unsigned)mc_nat.self_f[0], (unsigned)mc_ori.self_f[0], mc_nat.nd, mc_ori.nd, mc_nat.nt, mc_ori.nt);
			}
			*result = check;
		}
		if (m_prof) { m_us[2][1] += sceKernelGetProcessTimeLow() - t0; m_us_n[2][1]++; }
		return result;
	}
	m_fb[2]++;
	if (m_verify)
		mv_skipped[2]++;
	in_verify++;
	RV *r = orig_slope(self, other, result, argc, argv);
	in_verify--;
	if (m_prof) { m_us[2][0] += sceKernelGetProcessTimeLow() - t0; m_us_n[2][0]++; }
	return r;
}

static RV *ABI native_jumpdown_meeting(void *self, void *other, RV *result, int argc, RV **argv) {
	if (in_verify || (m_ab_off && !m_verify)) {
		uint32_t t0 = m_prof && !in_verify ? sceKernelGetProcessTimeLow() : 0;
		RV *r = orig_jumpdown(self, other, result, argc, argv);
		if (m_prof && !in_verify) { m_us[3][0] += sceKernelGetProcessTimeLow() - t0; m_us_n[3][0]++; }
		return r;
	}
	uint32_t t0 = m_prof ? sceKernelGetProcessTimeLow() : 0;
	int ans = 0, ok = 0;
	RV *oc_slot = NULL, oc_before = {0}, oc_after_nat = {0};
	RV *a0_slot = NULL, *a1_slot = NULL, a0_nat = {0}, a1_nat = {0};
	int has_oc = 0;
	if (result && self && I32(self, 0x50) == 1 && argc >= 2 && argv && argv[0] && argv[1] &&
			KIND(argv[0]) == 0 && KIND(argv[1]) == 0 && apart(result, argv[0]) && apart(result, argv[1]) &&
			(!m_verify || verify_tree_safe(self, 1))) {
		if (m_verify && v_on_cable[1] >= 0) {
			oc_slot = read_yyvar(self, v_on_cable[1]);
			if (oc_slot) { oc_before = *oc_slot; has_oc = 1; }
		}
		ok = jumpdown_meeting_core(self, argv[0], argv[1], &ans);
	}
	if (ok) {
		RV before = *result;
		if (m_verify && m_fault && ++fault_cnt[3] % 64 == 0)
			ans = !ans;
		result->v.d = ans ? 1.0 : 0.0;
		result->kind = 13;
		m_nat[3]++;
		if (m_verify) {
			if (has_oc) {
				oc_after_nat = *oc_slot;
				*oc_slot = oc_before;
			}
			a0_slot = read_yyvar(self, v_arg0[1]);
			a1_slot = read_yyvar(self, v_arg1[1]);
			if (a0_slot) a0_nat = *a0_slot;
			if (a1_slot) a1_nat = *a1_slot;
			RV check = before;
			in_verify++;
			orig_jumpdown(self, other, &check, argc, argv);
			in_verify--;
			mv_calls[3]++;
			if (check.kind != result->kind || check.v.bits != result->v.bits || check.flags != result->flags)
				record_verify_diff(3, "jumpdown_meeting", "result", result, &check);
			if (has_oc && (oc_slot->kind != oc_after_nat.kind || oc_slot->v.bits != oc_after_nat.v.bits))
				record_verify_diff(3, "jumpdown_meeting", "on_cable", &oc_after_nat, oc_slot);
			if (a0_slot && (a0_slot->kind != a0_nat.kind || a0_slot->v.bits != a0_nat.v.bits))
				record_verify_diff(3, "jumpdown_meeting", "arg0", &a0_nat, a0_slot);
			if (a1_slot && (a1_slot->kind != a1_nat.kind || a1_slot->v.bits != a1_nat.v.bits))
				record_verify_diff(3, "jumpdown_meeting", "arg1", &a1_nat, a1_slot);
			*result = check;
		}
		if (m_prof) { m_us[3][1] += sceKernelGetProcessTimeLow() - t0; m_us_n[3][1]++; }
		return result;
	}
	m_fb[3]++;
	if (m_verify)
		mv_skipped[3]++;
	in_verify++;
	RV *r = orig_jumpdown(self, other, result, argc, argv);
	in_verify--;
	if (m_prof) { m_us[3][0] += sceKernelGetProcessTimeLow() - t0; m_us_n[3][0]++; }
	return r;
}

void meeting_native_report(int frames) {
	if (!installed || frames <= 0)
		return;
	float f = (float)frames;
	debugPrintf("[MEETING] per frame: block %.1f (fb %.1f), ground %.1f (fb %.1f), slope %.1f (fb %.1f), jumpdown %.1f (fb %.1f) | A/B %s\n",
		m_nat[0] / f, m_fb[0] / f, m_nat[1] / f, m_fb[1] / f,
		m_nat[2] / f, m_fb[2] / f, m_nat[3] / f, m_fb[3] / f,
		!m_ab ? "-" : m_ab_off ? "off" : "on");
	if (m_verify) {
		unsigned tot = mv_calls[0] + mv_calls[1] + mv_calls[2] + mv_calls[3];
		unsigned bad = mv_bad[0] + mv_bad[1] + mv_bad[2] + mv_bad[3];
		debugPrintf("[MEETING] verify: %u calls (%u mismatches: block %u/%u, ground %u/%u, slope %u/%u, jumpdown %u/%u), skipped %u/%u/%u/%u (session)\n",
			tot, bad, mv_bad[0], mv_calls[0], mv_bad[1], mv_calls[1], mv_bad[2], mv_calls[2], mv_bad[3], mv_calls[3],
			mv_skipped[0], mv_skipped[1], mv_skipped[2], mv_skipped[3]);
	}
	if (m_prof) {
		static const char *const names[4] = { "block", "ground", "slope", "jumpdown" };
		for (int i = 0; i < 4; i++) {
			uint32_t tot_us = m_us[i][0] + m_us[i][1];
			debugPrintf("[MEETING] time %s: %.3f ms/f (nat %.2f us x %.1f, orig %.2f us x %.1f)\n",
				names[i], tot_us / 1000.0f / f,
				m_us_n[i][1] ? (float)m_us[i][1] / m_us_n[i][1] : 0.0f, m_us_n[i][1] / f,
				m_us_n[i][0] ? (float)m_us[i][0] / m_us_n[i][0] : 0.0f, m_us_n[i][0] / f);
		}
	}
	memset(m_nat, 0, sizeof(m_nat));
	memset(m_fb, 0, sizeof(m_fb));
	memset(m_us, 0, sizeof(m_us));
	memset(m_us_n, 0, sizeof(m_us_n));
	if (m_ab)
		m_ab_off = !m_ab_off;
}

static uint32_t code_hash(uintptr_t start, uintptr_t end) {
	uint32_t h = 0x811c9dc5u;
	for (uintptr_t a = start; a < end; a += 4) {
		uint32_t w = U32(a, 0);
		if ((w >> 24) == 0xea || (w >> 24) == 0xeb) {
			uintptr_t to = a + 8 + (uintptr_t)((int32_t)(w << 8) >> 6);
			if (to < start || to >= end)
				continue;
		}
		h = (h ^ w) * 0x01000193u;
	}
	return h;
}

#define SYM(name) so_symbol(&yoyoloader_mod, name)

void meeting_native_install(void) {
	if (exp_flag("meetingnative0")) {
		debugPrintf("native meeting scripts: off (exp_meetingnative0)\n");
		return;
	}
	uintptr_t e_block = SYM("_Z24gml_Script_block_meetingP9CInstanceS0_R8YYRValueiPPS1_");
	uintptr_t e_ground = SYM("_Z25gml_Script_ground_meetingP9CInstanceS0_R8YYRValueiPPS1_");
	uintptr_t e_slope = SYM("_Z21gml_Script_on_a_slopeP9CInstanceS0_R8YYRValueiPPS1_");
	uintptr_t e_jumpdown = SYM("_Z27gml_Script_jumpdown_meetingP9CInstanceS0_R8YYRValueiPPS1_");
	uintptr_t e_readvar = SYM("_ZN12YYObjectBase17InternalReadYYVarEi");
	yy_compare = (compare_fn)SYM("_Z12YYCompareValRK6RValueS1_db");
	yy_bool = (bool_fn)SYM("_Z11BOOL_RValuePK6RValue");
	yy_real_ex = (real_fn)SYM("_Z14REAL_RValue_ExPK6RValue");
	yy_free = (free_fn)SYM("_Z16FREE_RValue__PreP6RValue");
	yy_var_get = (varget_fn)SYM("_Z23YYGML_Variable_GetValueRK8YYRValueiiP6RValuebb");
	object_find = (obj_find_fn)SYM("_Z11Object_FindPKc");
	epsilon = (const double *)SYM("g_GMLMathEpsilon");
	object_hash = (void ***)SYM("g_ObjectHash");
	change_array = (const uint32_t *)SYM("g_InstanceChangeArray");
	activate_array = (const uint32_t *)SYM("g_InstanceActivateDeactive");
	v_first = (const int *)SYM("g_VAR_first");
	v_draw_layer = (const int *)SYM("g_VAR_draw_layer");
	v_vsp = (const int *)SYM("g_VAR_vsp");
	v_is_player = (const int *)SYM("g_VAR_is_player");
	v_on_cable = (const int *)SYM("g_VAR_on_cable");
	v_state = (const int *)SYM("g_VAR_state");
	v_arg0 = (const int *)SYM("g_VAR_arg0");
	v_arg1 = (const int *)SYM("g_VAR_arg1");
	v_jumpdown = (const int *)SYM("g_VAR_jumpdown");
	v_dirty_list = (uint32_t *)SYM("s_dirty_list");
	v_test_list = (uint32_t *)SYM("s_test_list");
	v_inst_ptr = (void **)SYM("s_instancePtr");
	v_inst_list = (void **)SYM("s_instanceList");
	if (!e_block || !e_ground || !e_slope || !e_jumpdown || !e_readvar || !yy_compare || !yy_bool ||
			!yy_real_ex || !yy_free || !yy_var_get || !object_find || !epsilon || !object_hash ||
			!change_array || !activate_array || !v_first || !v_draw_layer || !v_vsp || !v_is_player ||
			!v_on_cable || !v_state || !v_arg0 || !v_arg1 || !v_jumpdown) {
		debugPrintf("native meeting scripts: NOT installed (symbols)\n");
		return;
	}
	uintptr_t bias = e_block - A_BLOCK_MEETING;
	if (e_ground != bias + A_GROUND_MEETING || e_slope != bias + A_ON_A_SLOPE ||
			e_jumpdown != bias + A_JUMPDOWN_MEETING || e_readvar != bias + A_READ_YYVAR) {
		debugPrintf("native meeting scripts: NOT installed (addresses)\n");
		return;
	}
	static const uint32_t ranges[][3] = {
		{ 0x153c770, 0x153d07c, 0x1856f879 },
		{ 0x19d2164, 0x19d2e2c, 0xec631fbc },
		{ 0x31defe8, 0x31dff90, 0x31557d10 },
		{ 0x314b480, 0x314c698, 0x8ccb63dd },
		{ 0xf214ac,  0xf21544,  0x557af9ca },
	};
	for (unsigned i = 0; i < sizeof(ranges) / sizeof(ranges[0]); i++) {
		if (code_hash(bias + ranges[i][0], bias + ranges[i][1]) != ranges[i][2]) {
			debugPrintf("native meeting scripts: NOT installed (code at 0x%08X)\n", (unsigned)ranges[i][0]);
			return;
		}
	}
	m_verify = exp_flag("meetingverify");
	m_fault = exp_flag("meetingfault");
	m_ab = exp_flag("meetingab");
	m_prof = exp_flag("meetingprof");
	orig_block = (script_fn)entry_hook(e_block, (void *)native_block_meeting);
	orig_ground = (script_fn)entry_hook(e_ground, (void *)native_ground_meeting);
	orig_slope = (script_fn)entry_hook(e_slope, (void *)native_on_a_slope);
	orig_jumpdown = (script_fn)entry_hook(e_jumpdown, (void *)native_jumpdown_meeting);
	if (!orig_block || !orig_ground || !orig_slope || !orig_jumpdown) {
		debugPrintf("native meeting scripts: NOT installed (entry hooks)\n");
		return;
	}
	installed = 1;
	debugPrintf("native meeting scripts: installed (block/ground/slope/jumpdown)%s%s%s\n",
		m_verify ? " (verify)" : "", m_fault ? " (fault control)" : "", m_ab ? " (A/B)" : "");
}
#undef SYM
