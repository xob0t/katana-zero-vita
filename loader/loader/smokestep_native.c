/*
 * smokestep_native.c: exact native obj_smokecloud Step_0 (YYC event at 0x048fc824 in APK 1.1.10 libyoyo).
 *
 * Composes behind fx_rate.c (gml_replace on obj_smokecloud_Step_0) via an entry hook on the compiled event, so
 * both full-rate approach ticks (!in_place, 3.4 ms/f during a 131-cloud smoke vial burst) and settled/catch-up
 * ticks (1.1-1.3 ms/f) run natively with zero hash lookups, zero YYRValue copy/free traffic, inline F_PointDistance
 * math, direct place_native_query contact gates (respecting fx_rate.c's temporary place_meeting override), and
 * inline same-sprite begin_animation.
 *
 * Enemy and player physical contact hits (when place_meeting/instance_place are unmodified) are also handled
 * natively via a single place_native_query per actor class, updating self.obj, enemy first_attack_timer/whip_timer,
 * self.die, hspeed/vspeed and prev_speed without allocating or spinning with-iterators. Unexpected var types or
 * overridden collision builtins restore the 6 pre-contact vars and delegate cleanly to the original event.
 *
 * Compiled with -ffp-contract=off (exact_sources.cmake).
 *
 * Switches (exp_*, read at boot): smokestep0 (nothing installed); smokestepverify (differential verify against the
 * original event on non-destructive/non-RNG ticks, comparing all 18 cloud vars and instance motion/sprite fields
 * bit-for-bit); smokestepfault (negative control for verify); smokestepab (fast path off in every other debug report
 * window); smokestepprof (time per frame in obj_smokecloud Step_0). Report line: [SMOKESTEP].
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <kubridge.h>
#include <psp2/kernel/processmgr.h>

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

typedef struct {
	const char *name;
	void ABI (*func)(RV *res, void *self, void *other, int argc, RV *args);
	int argc;
} RunnerFunc;

typedef void ABI (*event_fn)(void *self, void *other);
typedef RV *ABI (*script_fn)(void *self, void *other, RV *res, int argc, RV **args);
typedef void ABI (*ss_builtin_fn)(RV *res, void *self, void *other, int argc, RV *args);
typedef void ABI (*setpos_fn)(void *inst, float x, float y);
typedef void ABI (*setspeed_fn)(void *inst, float spd);
typedef RV *ABI (*ref_fn)(void *inst, int id);
typedef float ABI (*pdir_fn)(float x1, float y1, float x2, float y2);
typedef void ABI (*destroy_fn)(void *self, void *other, int argc, RV **args);
typedef void ABI (*choose_fn)(RV *res, int argc, RV **args);
typedef int (*obj_find_fn)(const char *name);

extern void *place_native_query(void *self, float px, float py, int sel, int bool_only);
extern int crt_would_skip(void *inst);
extern int fx_anim_repeat;

enum {
	A_EVENT = 0x048fc824,
	SPR_APPEAR = 1848,
	SPR_DISSOLVE = 1849,
	SPR_LOOP = 1850,
};

enum {
	V_FR,
	V_DIR, V_DRAW_LAYER, V_OFFSET, V_VSP, V_HOFFSET, V_HSP,
	V_IN_PLACE, V_DEST_X, V_DEST_Y, V_IN_SCREEN, V_PREV_SPEED,
	V_DIE, V_ALPHA, V_STATE,
	V_ANIM_FIN, V_ANIM_IDX, V_ANIM_SPD, V_ANIM_SPEED,
	NVARS
};

static const char *const var_names[NVARS] = {
	"g_VAR_fr",
	"g_VAR_dir", "g_VAR_draw_layer", "g_VAR_offset", "g_VAR_vsp", "g_VAR_hoffset", "g_VAR_hsp",
	"g_VAR_in_place", "g_VAR_dest_x", "g_VAR_dest_y", "g_VAR_in_screen", "g_VAR_prev_speed",
	"g_VAR_die", "g_VAR_alpha", "g_VAR_state",
	"g_VAR_animation_finished", "g_VAR_animation_index", "g_VAR_anim_spd", "g_VAR_animation_speed",
};

static inline uint32_t rd_u32(const void *p, size_t off) {
	uint32_t v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}
static inline int32_t rd_i32(const void *p, size_t off) {
	int32_t v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}
static inline float rd_f32(const void *p, size_t off) {
	float v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}
static inline void *rd_ptr(const void *p, size_t off) {
	void *v;
	memcpy(&v, (const uint8_t *)p + off, sizeof(v));
	return v;
}

static event_fn orig_step;
static script_fn fn_begin_anim, fn_anim_code;
static ss_builtin_fn raw_place_meeting, raw_instance_place, raw_motion_add;
static setpos_fn fn_set_pos;
static setspeed_fn fn_set_speed, fn_set_hspeed, fn_set_vspeed;
static ref_fn fn_var_ref;
static pdir_fn fn_point_dir;
static destroy_fn fn_destroy;
static choose_fn fn_choose;

static const int32_t *var_desc[NVARS];
static const int32_t *var_anim_float_desc, *var_anim_max_desc, *var_anim_loop_desc;
static const int32_t *var_obj_desc, *var_fat_desc, *var_whip_desc;
static const int32_t *fn_pm_desc, *fn_ip_desc, *fn_ma_desc;
static RunnerFunc **g_functions;
static RunnerFunc **g_cur_function;
static void **g_global_obj;
static void **g_object_hash;
static uintptr_t std_get_fn, std_ref_fn;
static const double *g_epsilon;
static const uint8_t *g_profile_mode;
static const uint8_t *g_managed_objects;
static uint32_t *g_dirty_list, *g_test_list;

static int obj_enemy_id = -1, obj_player_id = -1, obj_slash_id = -1;
static void *obj_player_ptr;
static int installed;
static int ss_verify, ss_fault, ss_ab, ss_prof, ab_off;

static unsigned st_native, st_approach, st_settled, st_actor_hit, st_contact_fb, st_admit_fb;
static unsigned v_ok, v_bad, v_skip, v_actor_ok;
static uint32_t prof_us, prof_calls;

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

static inline int is_real(const RV *v) {
	return (v->kind & 0xffffffu) == 0u;
}
static inline int is_bool_or_real(const RV *v) {
	uint32_t k = v->kind & 0xffffffu;
	return k == 0u || k == 13u;
}
static inline int bool_val(const RV *v) {
	return v->v.d > 0.5;
}
static inline int asset_id(const RV *v, int *ok) {
	uint32_t k = v->kind & 0xffffffu;
	if (k == 15u) {
		*ok = 1;
		return (int32_t)v->v.w[0];
	}
	if (k == 0u) {
		double d = v->v.d;
		int32_t i = (int32_t)d;
		if ((double)i == d) {
			*ok = 1;
			return i;
		}
	}
	*ok = 0;
	return -1;
}
static inline void set_sprite_ref(RV *dst, int32_t id) {
	dst->v.w[0] = (uint32_t)id;
	dst->v.w[1] = 0x01000001u;
	dst->flags = 0;
	dst->kind = 15u;
}
static inline void set_real(RV *dst, double val) {
	dst->v.d = val;
	dst->kind = 0u;
}

// YYCompareVal(a, b, eps) for two finite reals: -1, 0, 1
static inline int cmp_real(double a, double b, double eps) {
	double d = a - b;
	if (fabs(d) <= eps)
		return 0;
	return d < 0.0 ? -1 : 1;
}

// F_PointDistance exact single-precision math (0xdf9cac..0xdf9d28)
static inline double point_dist_f32(float x1, float y1, float x2, float y2) {
	volatile float dy = y2 - y1;
	volatile float dx = x2 - x1;
	volatile float dy2 = dy * dy;
	volatile float dx2 = dx * dx;
	volatile float sum = dy2 + dx2;
	return (double)sqrtf(sum);
}

static inline int call_place_meeting(void *self, void *other, float x, float y, int obj_id) {
	RunnerFunc *f = *g_functions + fn_pm_desc[1];
	if (f->func == raw_place_meeting)
		return place_native_query(self, x, y, obj_id, 1) != NULL;
	RV args[3], res;
	args[0].v.d = (double)x; args[0].flags = 0; args[0].kind = 0;
	args[1].v.d = (double)y; args[1].flags = 0; args[1].kind = 0;
	args[2].v.w[0] = (uint32_t)obj_id; args[2].v.w[1] = 0x01000000u; args[2].flags = 0; args[2].kind = 15;
	res.v.d = 0.0; res.flags = 0; res.kind = 0;
	RunnerFunc *saved = *g_cur_function;
	*g_cur_function = f;
	f->func(&res, self, other, 3, args);
	*g_cur_function = saved;
	return res.v.d > 0.5;
}

static inline void call_motion_add(void *self, void *other, float dir_deg, double spd) {
	RunnerFunc *f = *g_functions + fn_ma_desc[1];
	RV args[2], res;
	args[0].v.d = (double)dir_deg; args[0].flags = 0; args[0].kind = 0;
	args[1].v.d = spd; args[1].flags = 0; args[1].kind = 0;
	res.v.d = 0.0; res.flags = 0; res.kind = 0;
	RunnerFunc *saved = *g_cur_function;
	*g_cur_function = f;
	f->func(&res, self, other, 2, args);
	*g_cur_function = saved;
}

static inline void call_begin_anim(void *self, void *other, const RV *state_rv, double spd, int loop) {
	RV a0 = *state_rv;
	RV a1 = { .v.d = spd, .flags = 0, .kind = 0 };
	RV a2 = { .v.d = loop ? 1.0 : 0.0, .flags = 0, .kind = 13 };
	RV *argv[3] = { &a0, &a1, &a2 };
	RV res = { .v.d = 0.0, .flags = 0, .kind = 5 };
	fn_begin_anim(self, other, &res, 3, argv);
}

static int admit_and_load(void *self, RV **out_v, double *out_fr) {
	if (!self || *g_profile_mode)
		return 0;
	if (rd_u32(self, 0x70) || rd_u32(self, 0x74)) // skeletons
		return 0;
	if (*g_managed_objects && (rd_u32(self, 0x7c) & 0x200000u))
		return 0;
	const void *vt = rd_ptr(self, 0);
	if (!vt || (uintptr_t)rd_ptr(vt, 8) != std_get_fn || (uintptr_t)rd_ptr(vt, 12) != std_ref_fn)
		return 0;
	void *gobj = *g_global_obj;
	if (!gobj)
		return 0;
	const void *ght = rd_ptr(gobj, 0x24);
	if (!ght)
		return 0;
	uint32_t gmask = rd_u32(ght, 8);
	const void *gent = rd_ptr(ght, 16);
	if (!gent || gmask > 65535u || (gmask & (gmask + 1u)))
		return 0;
	RV *fr_rv = hash_peek(gent, gmask, var_desc[V_FR][1]);
	if (!fr_rv || !is_real(fr_rv) || !isfinite(fr_rv->v.d))
		return 0;
	*out_fr = fr_rv->v.d;
	out_v[V_FR] = fr_rv;

	const void *ht = rd_ptr(self, 0x24);
	if (!ht)
		return 0;
	uint32_t mask = rd_u32(ht, 8);
	const void *ent = rd_ptr(ht, 16);
	if (!ent || mask > 65535u || (mask & (mask + 1u)))
		return 0;
	for (int i = V_DIR; i < NVARS; i++) {
		RV *rv = hash_peek(ent, mask, var_desc[i][1]);
		if (!rv)
			return 0;
		out_v[i] = rv;
	}
	// Check simple non-owning kinds and finite doubles
	if (!is_bool_or_real(out_v[V_DIR]) || !is_bool_or_real(out_v[V_DRAW_LAYER]) ||
			!is_real(out_v[V_OFFSET]) || !is_real(out_v[V_VSP]) ||
			!is_real(out_v[V_HOFFSET]) || !is_real(out_v[V_HSP]) ||
			!is_bool_or_real(out_v[V_IN_PLACE]) || !is_real(out_v[V_DEST_X]) || !is_real(out_v[V_DEST_Y]) ||
			!is_bool_or_real(out_v[V_IN_SCREEN]) || !is_real(out_v[V_PREV_SPEED]) ||
			!is_bool_or_real(out_v[V_DIE]) || !is_real(out_v[V_ALPHA]) ||
			!is_bool_or_real(out_v[V_ANIM_FIN]) || !is_real(out_v[V_ANIM_IDX]) ||
			!is_real(out_v[V_ANIM_SPD]) || !is_real(out_v[V_ANIM_SPEED]))
		return 0;
	int ok_state = 0;
	asset_id(out_v[V_STATE], &ok_state);
	if (!ok_state)
		return 0;
	if (!isfinite(out_v[V_OFFSET]->v.d) || !isfinite(out_v[V_VSP]->v.d) ||
			!isfinite(out_v[V_HOFFSET]->v.d) || !isfinite(out_v[V_HSP]->v.d) ||
			!isfinite(out_v[V_DEST_X]->v.d) || !isfinite(out_v[V_DEST_Y]->v.d) ||
			!isfinite(out_v[V_PREV_SPEED]->v.d) || !isfinite(out_v[V_ALPHA]->v.d))
		return 0;
	return 1;
}

static inline int can_direct_place(void) {
	return (*g_functions + fn_pm_desc[1])->func == raw_place_meeting &&
		(*g_functions + fn_ip_desc[1])->func == raw_instance_place;
}

static RV *peek_inst_var(void *self, const int32_t *desc) {
	if (!desc)
		return NULL;
	const void *ht = rd_ptr(self, 0x24);
	if (!ht)
		return NULL;
	uint32_t mask = rd_u32(ht, 8);
	const void *ent = rd_ptr(ht, 16);
	if (!ent || mask > 65535u || (mask & (mask + 1u)))
		return NULL;
	return hash_peek(ent, mask, desc[1]);
}

static void reload_self_vars(void *self, RV **v) {
	const void *ht = rd_ptr(self, 0x24);
	uint32_t mask = rd_u32(ht, 8);
	const void *ent = rd_ptr(ht, 16);
	for (int i = V_DIR; i < NVARS; i++)
		v[i] = hash_peek(ent, mask, var_desc[i][1]);
}

typedef struct {
	void *hit;
	RV *hsp, *vsp, *fat, *wt;
	int is_enemy;
} ActorContact;

static int prepare_actor_contact(void *self, void *hit, int is_enemy, int verifying, double eps, ActorContact *out) {
	if (!hit || (*g_managed_objects && (rd_u32(hit, 0x7c) & 0x200000u)))
		return 0;
	const void *vt = rd_ptr(hit, 0);
	if (!vt || (uintptr_t)rd_ptr(vt, 8) != std_get_fn)
		return 0;
	const void *ht = rd_ptr(hit, 0x24);
	if (!ht)
		return 0;
	uint32_t mask = rd_u32(ht, 8);
	const void *ent = rd_ptr(ht, 16);
	if (!ent || mask > 65535u || (mask & (mask + 1u)))
		return 0;
	RV *hsp = hash_peek(ent, mask, var_desc[V_HSP][1]);
	RV *vsp = hash_peek(ent, mask, var_desc[V_VSP][1]);
	if (!hsp || !vsp || !is_real(hsp) || !is_real(vsp) || !isfinite(hsp->v.d) || !isfinite(vsp->v.d))
		return 0;
	RV *fat = NULL, *wt = NULL;
	if (is_enemy) {
		if (verifying)
			return 0; // enemy contact mutates another instance's timers; verify skips it
		if (rd_i32(hit, 0x80) < 100000 || (rd_u32(hit, 0x7c) & 0x100007u) != 4u)
			return 0;
		fat = hash_peek(ent, mask, var_fat_desc[1]);
		wt = hash_peek(ent, mask, var_whip_desc[1]);
		if (!fat || !wt || !is_real(fat) || !is_real(wt) || !isfinite(fat->v.d))
			return 0;
	}
	if (verifying && (cmp_real(hsp->v.d, 0.0, eps) != 0 || cmp_real(vsp->v.d, 0.0, eps) != 0) &&
			!crt_would_skip(self))
		return 0; // SetHspeed/SetVspeed dirties self; subsequent slash query could update live R-tree without CRT skip
	RV *existing_obj = peek_inst_var(self, var_obj_desc);
	if (verifying && !existing_obj)
		return 0; // verify skips first-contact ticks that would insert a new self.obj hash key
	if (existing_obj && ((0x46u & (1u << (existing_obj->kind & 0x1fu))) != 0u))
		return 0;
	out->hit = hit;
	out->hsp = hsp;
	out->vsp = vsp;
	out->fat = fat;
	out->wt = wt;
	out->is_enemy = is_enemy;
	return 1;
}

static int players_ready_for_contact(void *self, int verifying, double eps) {
	if (!obj_player_ptr)
		return 0;
	// Verify every active obj_player instance passes prepare_actor_contact (read-only, zero collision side effects)
	// so we never mutate an enemy hit and then fail a subsequent player contact on the same tick.
	for (void *node = rd_ptr(obj_player_ptr, 0x44); node; node = rd_ptr(node, 0)) {
		void *inst = rd_ptr(node, 8);
		if (!inst)
			break;
		if (rd_u32(inst, 0x7c) & 0x100003u)
			continue;
		ActorContact tmp;
		if (!prepare_actor_contact(self, inst, 0, verifying, eps, &tmp))
			return 0;
	}
	return 1;
}

static void commit_actor_contact(void *self, RV **v, const ActorContact *c, double eps) {
	// Assign self.obj = instance ref (kind 15, w0 = id, w1 = 0x04000001).
	// If self.obj does not exist yet, InternalGetYYVarRefL may rehash self's table; reload v[] if so.
	RV *obj_rv = peek_inst_var(self, var_obj_desc);
	if (!obj_rv) {
		obj_rv = fn_var_ref(self, var_obj_desc[1]);
		reload_self_vars(self, v);
	}
	obj_rv->v.w[0] = rd_u32(c->hit, 0x80);
	obj_rv->v.w[1] = 0x04000001u;
	obj_rv->flags = 0;
	obj_rv->kind = 15u;
	if (c->is_enemy) {
		if (cmp_real(c->fat->v.d, 20.0, eps) < 0)
			set_real(c->fat, 20.0);
		set_real(c->wt, 30.0);
	}
	if (cmp_real(c->hsp->v.d, 0.0, eps) != 0) {
		v[V_DIE]->v.d = 1.0;
		v[V_DIE]->kind = 13u;
		fn_set_hspeed(self, (float)(c->hsp->v.d / 10.0));
	}
	if (cmp_real(c->vsp->v.d, 0.0, eps) != 0) {
		v[V_DIE]->v.d = 1.0;
		v[V_DIE]->kind = 13u;
		fn_set_vspeed(self, (float)(c->vsp->v.d / 10.0));
	}
	set_real(v[V_PREV_SPEED], (double)rd_f32(self, 0xd4));
}

// Returns 1 if handled natively, 0 if restored and caller must run orig_step (rare fallback).
static int run_native(void *self, void *other, RV **v, double fr, int verifying) {
	double eps = *g_epsilon;
	static const uint64_t k002_bits = 0x3f60624dd2f1a9fcull; // 0.002
	static const uint64_t k002s_bits = 0x3f947ae147ae147bull; // 0.02
	static const uint64_t k006_bits = 0x3faeb851eb851eb8ull; // 0.06
	static const uint64_t k008_bits = 0x3fb47ae147ae147bull; // 0.08
	static const uint64_t k020_bits = 0x3fc999999999999aull; // 0.2
	static const uint64_t k030_bits = 0x3fd3333333333333ull; // 0.3
	double k002, k002s, k006, k008, k020, k030;
	memcpy(&k002, &k002_bits, 8);
	memcpy(&k002s, &k002s_bits, 8);
	memcpy(&k006, &k006_bits, 8);
	memcpy(&k008, &k008_bits, 8);
	memcpy(&k020, &k020_bits, 8);
	memcpy(&k030, &k030_bits, 8);

	// Save the 6 pre-contact vars in case a rare enemy/player contact delegates to orig_step
	RV sv_dir = *v[V_DIR], sv_dl = *v[V_DRAW_LAYER];
	RV sv_off = *v[V_OFFSET], sv_vsp = *v[V_VSP];
	RV sv_hoff = *v[V_HOFFSET], sv_hsp = *v[V_HSP];

	// Lines 16-37: dir, draw_layer, vertical & horizontal oscillators
	set_real(v[V_DIR], 1.0);
	set_real(v[V_DRAW_LAYER], 0.0);
	{
		double p = v[V_OFFSET]->v.d, vel = v[V_VSP]->v.d;
		int c = cmp_real(p, 0.0, eps);
		if (c < 0) vel = fr * k002 + vel;
		if (c > 0) vel = vel - fr * k002;
		p = (fr * vel) + p;
		v[V_VSP]->v.d = vel;
		v[V_OFFSET]->v.d = p;
	}
	{
		double p = v[V_HOFFSET]->v.d, vel = v[V_HSP]->v.d;
		int c = cmp_real(p, 0.0, eps);
		if (c < 0) vel = fr * k002 + vel;
		if (c > 0) vel = vel - fr * k002;
		p = (fr * vel) + p;
		v[V_HSP]->v.d = vel;
		v[V_HOFFSET]->v.d = p;
	}

	double dx_dest = v[V_DEST_X]->v.d, dy_dest = v[V_DEST_Y]->v.d;
	if (!bool_val(v[V_IN_PLACE])) {
		if (!verifying)
			st_approach++;
		// Lines 72-90: approach dest_x, dest_y (exact float-narrowed SV_X / SV_Y semantics)
		double cx = (double)rd_f32(self, 0xb8);
		if (cmp_real(cx, dx_dest, eps) < 0) {
			double step = fr * (fabs(cx - dx_dest) / 10.0);
			float nx = (float)(step + cx);
			fn_set_pos(self, nx, rd_f32(self, 0xbc));
			cx = (double)rd_f32(self, 0xb8);
		}
		if (cmp_real(cx, dx_dest, eps) > 0) {
			double step = fr * (fabs(cx - dx_dest) / 10.0);
			float nx = (float)(cx - step);
			fn_set_pos(self, nx, rd_f32(self, 0xbc));
		}
		double cy = (double)rd_f32(self, 0xbc);
		if (cmp_real(cy, dy_dest, eps) < 0) {
			double step = fr * (fabs(cy - dy_dest) / 10.0);
			float ny = (float)(step + cy);
			fn_set_pos(self, rd_f32(self, 0xb8), ny);
			cy = (double)rd_f32(self, 0xbc);
		}
		if (cmp_real(cy, dy_dest, eps) > 0) {
			double step = fr * (fabs(cy - dy_dest) / 10.0);
			float ny = (float)(cy - step);
			fn_set_pos(self, rd_f32(self, 0xb8), ny);
		}
		double dist = point_dist_f32(rd_f32(self, 0xb8), rd_f32(self, 0xbc), (float)dx_dest, (float)dy_dest);
		if (cmp_real(dist, 4.0, eps) < 0) {
			v[V_IN_PLACE]->v.d = 1.0;
			v[V_IN_PLACE]->kind = 13u;
		}
	} else {
		if (!verifying)
			st_settled++;
		// Lines 94-136: in_screen contacts
		if (bool_val(v[V_IN_SCREEN])) {
			float fx = rd_f32(self, 0xb8), fy = rd_f32(self, 0xbc);
			if (can_direct_place()) {
				// Preserve exact runner order: enemy query -> enemy mutations (SetHspeed/SetVspeed may mark
				// self dirty) -> player query -> player mutations -> slash query.
				void *ehit = place_native_query(self, fx, fy, obj_enemy_id, 0);
				if (ehit) {
					ActorContact ec;
					if (!prepare_actor_contact(self, ehit, 1, verifying, eps, &ec) ||
							!players_ready_for_contact(self, verifying, eps)) {
						*v[V_DIR] = sv_dir; *v[V_DRAW_LAYER] = sv_dl;
						*v[V_OFFSET] = sv_off; *v[V_VSP] = sv_vsp;
						*v[V_HOFFSET] = sv_hoff; *v[V_HSP] = sv_hsp;
						if (!verifying) st_contact_fb++;
						return 0;
					}
					commit_actor_contact(self, v, &ec, eps);
					if (!verifying) st_actor_hit++;
				}
				void *phit = place_native_query(self, fx, fy, obj_player_id, 0);
				if (phit) {
					ActorContact pc;
					if (!prepare_actor_contact(self, phit, 0, verifying, eps, &pc)) {
						// Unreachable when ehit != NULL: players_ready_for_contact checked all active players
						// and commit_actor_contact already wrote non-owning kind 15 to self.obj.
						*v[V_DIR] = sv_dir; *v[V_DRAW_LAYER] = sv_dl;
						*v[V_OFFSET] = sv_off; *v[V_VSP] = sv_vsp;
						*v[V_HOFFSET] = sv_hoff; *v[V_HSP] = sv_hsp;
						if (!verifying) st_contact_fb++;
						return 0;
					}
					commit_actor_contact(self, v, &pc, eps);
					if (verifying) v_actor_ok++;
					else st_actor_hit++;
				}
				if (place_native_query(self, fx, fy, obj_slash_id, 1) != NULL)
					v[V_ALPHA]->v.d -= k002s;
			} else {
				if (call_place_meeting(self, other, fx, fy, obj_enemy_id) ||
						call_place_meeting(self, other, fx, fy, obj_player_id)) {
					*v[V_DIR] = sv_dir; *v[V_DRAW_LAYER] = sv_dl;
					*v[V_OFFSET] = sv_off; *v[V_VSP] = sv_vsp;
					*v[V_HOFFSET] = sv_hoff; *v[V_HSP] = sv_hsp;
					if (!verifying) st_contact_fb++;
					return 0;
				}
				if (call_place_meeting(self, other, fx, fy, obj_slash_id))
					v[V_ALPHA]->v.d -= k002s;
			}
		}
		// Lines 140-158: speed = prev_speed; seek dest if dist > 4; cap/decay/scale speed
		float pspd_f = (float)v[V_PREV_SPEED]->v.d;
		if (rd_f32(self, 0xd4) != pspd_f)
			fn_set_speed(self, pspd_f);
		float fx = rd_f32(self, 0xb8), fy = rd_f32(self, 0xbc);
		double dist = point_dist_f32(fx, fy, (float)dx_dest, (float)dy_dest);
		if (cmp_real(dist, 4.0, eps) > 0) {
			float dir_deg = fn_point_dir(fx, fy, (float)dx_dest, (float)dy_dest);
			call_motion_add(self, other, dir_deg, fr * k008);
		}
		double spd = (double)rd_f32(self, 0xd4);
		if (spd != 0.0) {
			if (cmp_real(spd, 1.0, eps) > 0) {
				fn_set_speed(self, 1.0f);
				spd = (double)rd_f32(self, 0xd4);
			}
			if (cmp_real(spd, 0.0, eps) > 0) {
				float ns = (float)(spd - fr * k006);
				if (rd_f32(self, 0xd4) != ns)
					fn_set_speed(self, ns);
				spd = (double)rd_f32(self, 0xd4);
			}
			if (cmp_real(spd, 0.0, eps) <= 0) {
				if (rd_f32(self, 0xd4) != 0.0f)
					fn_set_speed(self, 0.0f);
				spd = (double)rd_f32(self, 0xd4);
			}
			set_real(v[V_PREV_SPEED], spd);
			float final_spd = (float)(fr * spd);
			if (rd_f32(self, 0xd4) != final_spd)
				fn_set_speed(self, final_spd);
		} else {
			// spd == 0: > 1 false, > 0 false, <= 0 sets 0 (already 0), prev_speed = 0, speed = 0*fr = 0
			set_real(v[V_PREV_SPEED], 0.0);
		}
	}

	// Lines 163-206: state, destroy, begin_animation, animation_code
	if (bool_val(v[V_DIE]))
		set_sprite_ref(v[V_STATE], SPR_DISSOLVE);
	if (cmp_real(v[V_ALPHA]->v.d, 0.0, eps) <= 0)
		fn_destroy(self, other, 0, NULL);

	int ok_s = 0;
	int st_id = asset_id(v[V_STATE], &ok_s);
	int spr_id = rd_i32(self, 0x88);
	if (st_id == SPR_APPEAR) {
		if (spr_id == SPR_APPEAR)
			set_real(v[V_ANIM_SPEED], k020);
		else
			call_begin_anim(self, other, v[V_STATE], k020, 0);
	}
	spr_id = rd_i32(self, 0x88);
	if (st_id == SPR_LOOP && spr_id != SPR_LOOP) {
		RV cvals[9];
		RV *cargs[9];
		for (int i = 0; i < 9; i++) {
			cvals[i].v.d = (double)i;
			cvals[i].flags = 0;
			cvals[i].kind = 0;
			cargs[i] = &cvals[i];
		}
		RV cres = { .v.d = 0.0, .flags = 0, .kind = 0 };
		fn_choose(&cres, 9, cargs);
		*v[V_ANIM_IDX] = cres;
		call_begin_anim(self, other, v[V_STATE], v[V_ANIM_SPD]->v.d, 1);
	}
	if (st_id == SPR_DISSOLVE) {
		spr_id = rd_i32(self, 0x88);
		if (spr_id == SPR_DISSOLVE)
			set_real(v[V_ANIM_SPEED], k030);
		else
			call_begin_anim(self, other, v[V_STATE], k030, 0);
	}
	spr_id = rd_i32(self, 0x88);
	if (spr_id == SPR_DISSOLVE && bool_val(v[V_ANIM_FIN]))
		fn_destroy(self, other, 0, NULL);
	if (spr_id == SPR_APPEAR && bool_val(v[V_ANIM_FIN]))
		set_sprite_ref(v[V_STATE], SPR_LOOP);

	st_id = asset_id(v[V_STATE], &ok_s);
	if (!(!bool_val(v[V_IN_SCREEN]) && st_id == SPR_LOOP)) {
		RV ares = { .v.d = 0.0, .flags = 0, .kind = 5 };
		fn_anim_code(self, other, &ares, 0, NULL);
	}
	return 1;
}

typedef struct {
	RV vars[NVARS];
	RV a_float, a_max, a_loop, v_obj;
	int has_af, has_am, has_al, has_obj;
	uint32_t flags, spr, img_idx, img_spd, fld_184, x, y, dir, spd, hspd, vspd;
	uint32_t bbox[4], links[6];
} CloudSnap;

static void take_snap(void *self, CloudSnap *s) {
	const void *ht = rd_ptr(self, 0x24);
	uint32_t mask = rd_u32(ht, 8);
	const void *ent = rd_ptr(ht, 16);
	for (int i = V_DIR; i < NVARS; i++) {
		RV *rv = hash_peek(ent, mask, var_desc[i][1]);
		if (rv)
			s->vars[i] = *rv;
	}
	RV *af = peek_inst_var(self, var_anim_float_desc);
	RV *am = peek_inst_var(self, var_anim_max_desc);
	RV *al = peek_inst_var(self, var_anim_loop_desc);
	RV *ob = peek_inst_var(self, var_obj_desc);
	s->has_af = af != NULL; if (af) s->a_float = *af;
	s->has_am = am != NULL; if (am) s->a_max = *am;
	s->has_al = al != NULL; if (al) s->a_loop = *al;
	s->has_obj = ob != NULL; if (ob) s->v_obj = *ob;
	s->flags = rd_u32(self, 0x7c);
	s->spr = rd_u32(self, 0x88);
	s->img_idx = rd_u32(self, 0x98);
	s->img_spd = rd_u32(self, 0x9c);
	s->fld_184 = rd_u32(self, 0x184);
	s->x = rd_u32(self, 0xb8);
	s->y = rd_u32(self, 0xbc);
	s->dir = rd_u32(self, 0xd0);
	s->spd = rd_u32(self, 0xd4);
	s->hspd = rd_u32(self, 0xe4);
	s->vspd = rd_u32(self, 0xe8);
	memcpy(s->bbox, (const uint8_t *)self + 0xec, 16);
	memcpy(s->links, (const uint8_t *)self + 0x15c, 24);
}

static void restore_snap(void *self, const CloudSnap *s) {
	const void *ht = rd_ptr(self, 0x24);
	uint32_t mask = rd_u32(ht, 8);
	const void *ent = rd_ptr(ht, 16);
	for (int i = V_DIR; i < NVARS; i++) {
		RV *rv = hash_peek(ent, mask, var_desc[i][1]);
		if (rv)
			*rv = s->vars[i];
	}
	if (s->has_af) { RV *af = peek_inst_var(self, var_anim_float_desc); if (af) *af = s->a_float; }
	if (s->has_am) { RV *am = peek_inst_var(self, var_anim_max_desc); if (am) *am = s->a_max; }
	if (s->has_al) { RV *al = peek_inst_var(self, var_anim_loop_desc); if (al) *al = s->a_loop; }
	if (s->has_obj) { RV *ob = peek_inst_var(self, var_obj_desc); if (ob) *ob = s->v_obj; }
	memcpy((uint8_t *)self + 0x7c, &s->flags, 4);
	memcpy((uint8_t *)self + 0x88, &s->spr, 4);
	memcpy((uint8_t *)self + 0x98, &s->img_idx, 4);
	memcpy((uint8_t *)self + 0x9c, &s->img_spd, 4);
	memcpy((uint8_t *)self + 0x184, &s->fld_184, 4);
	memcpy((uint8_t *)self + 0xb8, &s->x, 4);
	memcpy((uint8_t *)self + 0xbc, &s->y, 4);
	memcpy((uint8_t *)self + 0xd0, &s->dir, 4);
	memcpy((uint8_t *)self + 0xd4, &s->spd, 4);
	memcpy((uint8_t *)self + 0xe4, &s->hspd, 4);
	memcpy((uint8_t *)self + 0xe8, &s->vspd, 4);
	memcpy((uint8_t *)self + 0xec, s->bbox, 16);
	memcpy((uint8_t *)self + 0x15c, s->links, 24);
}

enum { SS_MAXL = 2048 };
static void *ss_t0[SS_MAXL], *ss_ta[SS_MAXL], *ss_tb[SS_MAXL];
static void *ss_da[SS_MAXL], *ss_db[SS_MAXL];
static uint32_t ss_tw[SS_MAXL][3];

static int ss_walk_list(uint32_t *sentinel, void **out) {
	int n = 0;
	for (uint32_t *p = (uint32_t *)sentinel[0]; p != sentinel; p = (uint32_t *)p[0]) {
		if (!p || n == SS_MAXL)
			return -1;
		out[n++] = p;
	}
	return n;
}

static void ss_reset_list(uint32_t *sentinel, void **nodes, int n) {
	for (int i = 0; i < n; i++) {
		uint32_t *p = (uint32_t *)nodes[i];
		p[0] = p[1] = (uint32_t)(uintptr_t)p;
		p[2] = 0;
	}
	sentinel[0] = sentinel[1] = (uint32_t)(uintptr_t)sentinel;
}

static void ABI smokestep_hook(void *self, void *other) {
	if (ab_off) {
		orig_step(self, other);
		return;
	}
	uint32_t t0 = ss_prof ? sceKernelGetProcessTimeLow() : 0;
	RV *v[NVARS];
	double fr = 0.0;
	if (!admit_and_load(self, v, &fr)) {
		st_admit_fb++;
		orig_step(self, other);
		goto done;
	}
	if (ss_verify) {
		int ok_s = 0;
		int st_id = asset_id(v[V_STATE], &ok_s);
		int spr_id = rd_i32(self, 0x88);
		int dirty_empty = g_dirty_list[0] == (uint32_t)(uintptr_t)g_dirty_list;
		// Require empty dirty list and snapshot the full test list (like place_native.c) so rollback restores
		// every node cleanly without corrupting neighbors; skip destructive or RNG (choose) ticks.
		if (!dirty_empty || (rd_u32(self, 0x7c) & 8u) ||
				v[V_ALPHA]->v.d <= 0.05 || bool_val(v[V_DIE]) || spr_id == SPR_DISSOLVE ||
				(st_id == SPR_LOOP && spr_id != SPR_LOOP)) {
			v_skip++;
			orig_step(self, other);
			goto done;
		}
		CloudSnap s0, sa, sb;
		take_snap(self, &s0);
		int nt0 = ss_walk_list(g_test_list, ss_t0);
		if (nt0 < 0 || !s0.has_af || !s0.has_am || !s0.has_al) {
			v_skip++;
			orig_step(self, other);
			goto done;
		}
		for (int i = 0; i < nt0; i++)
			memcpy(ss_tw[i], ss_t0[i], 12);
		uint32_t test_sent0[2] = { g_test_list[0], g_test_list[1] };
		int saved_anim_rep = fx_anim_repeat;
		int handled = run_native(self, other, v, fr, 1);
		int nda = ss_walk_list(g_dirty_list, ss_da);
		int nta = ss_walk_list(g_test_list, ss_ta);
		if (!handled || nda < 0 || nta < 0) {
			fx_anim_repeat = saved_anim_rep;
			if (nda > 0) ss_reset_list(g_dirty_list, ss_da, nda);
			if (nta > 0) ss_reset_list(g_test_list, ss_ta, nta);
			for (int i = 0; i < nt0; i++) memcpy(ss_t0[i], ss_tw[i], 12);
			g_test_list[0] = test_sent0[0]; g_test_list[1] = test_sent0[1];
			restore_snap(self, &s0);
			v_skip++;
			orig_step(self, other);
			goto done;
		}
		if (ss_fault)
			v[V_OFFSET]->v.d += 1.0;
		take_snap(self, &sa);
		// Restore everything (dirty/test lists including all pre-existing nodes, SetSpriteIndex fields, vars)
		if (nda > 0) ss_reset_list(g_dirty_list, ss_da, nda);
		if (nta > 0) ss_reset_list(g_test_list, ss_ta, nta);
		for (int i = 0; i < nt0; i++) memcpy(ss_t0[i], ss_tw[i], 12);
		g_test_list[0] = test_sent0[0]; g_test_list[1] = test_sent0[1];
		restore_snap(self, &s0);
		fx_anim_repeat = saved_anim_rep;
		orig_step(self, other);
		take_snap(self, &sb);
		int ndb = ss_walk_list(g_dirty_list, ss_db);
		int ntb = ss_walk_list(g_test_list, ss_tb);

		int ok = (sa.x == sb.x && sa.y == sb.y && sa.spr == sb.spr &&
			sa.img_idx == sb.img_idx && sa.img_spd == sb.img_spd && sa.fld_184 == sb.fld_184 &&
			sa.flags == sb.flags && memcmp(sa.bbox, sb.bbox, 16) == 0 &&
			sa.dir == sb.dir && sa.spd == sb.spd && sa.hspd == sb.hspd && sa.vspd == sb.vspd &&
			nda == ndb && (nda <= 0 || memcmp(ss_da, ss_db, (size_t)nda * sizeof(void *)) == 0) &&
			nta == ntb && (nta <= 0 || memcmp(ss_ta, ss_tb, (size_t)nta * sizeof(void *)) == 0) &&
			sa.has_af == sb.has_af && (!sa.has_af || memcmp(&sa.a_float.v, &sb.a_float.v, 8) == 0) &&
			sa.has_am == sb.has_am && (!sa.has_am || memcmp(&sa.a_max.v, &sb.a_max.v, 8) == 0) &&
			sa.has_al == sb.has_al && (!sa.has_al || memcmp(&sa.a_loop.v, &sb.a_loop.v, 8) == 0) &&
			sa.has_obj == sb.has_obj && (!sa.has_obj ||
				((sa.v_obj.kind & 0xffffffu) == (sb.v_obj.kind & 0xffffffu) &&
				 memcmp(&sa.v_obj.v, &sb.v_obj.v, 8) == 0)));
		int bad_var = -1;
		for (int i = V_DIR; i < NVARS && ok; i++) {
			if ((sa.vars[i].kind & 0xffffffu) != (sb.vars[i].kind & 0xffffffu) ||
					memcmp(&sa.vars[i].v, &sb.vars[i].v, 8) != 0) {
				ok = 0;
				bad_var = i;
			}
		}
		if (ok) {
			v_ok++;
		} else {
			if (v_bad < 8)
				debugPrintf("[SMOKESTEP] MISMATCH var=%d (%s) x=%08x/%08x y=%08x/%08x spd=%08x/%08x spr=%u/%u\n",
					bad_var, bad_var >= 0 ? var_names[bad_var] : "field",
					sa.x, sb.x, sa.y, sb.y, sa.spd, sb.spd, sa.spr, sb.spr);
			v_bad++;
		}
		goto done;
	}
	if (!run_native(self, other, v, fr, 0))
		orig_step(self, other);
	else
		st_native++;
done:
	if (ss_prof) {
		prof_us += sceKernelGetProcessTimeLow() - t0;
		prof_calls++;
	}
}

void smokestep_native_install(void) {
	if (installed || exp_flag("smokestep0"))
		return;
	uintptr_t ev = so_symbol(&yoyoloader_mod, "_Z32gml_Object_obj_smokecloud_Step_0P9CInstanceS0_");
	if (!ev)
		return;
	uintptr_t bias = ev - A_EVENT;
	// Verify compiled event entry and key asset/constant instructions
	if (rd_u32((void *)ev, 0) != 0xe92d4ff0u || rd_u32((void *)ev, 4) != 0xe28db01cu ||
			rd_u32((void *)(bias + 0x49006d0), 0) != 0xe300a739u) {
		debugPrintf("native smoke cloud Step: NOT installed (code mismatch)\n");
		return;
	}
	for (int i = 0; i < NVARS; i++) {
		var_desc[i] = (const int32_t *)so_symbol(&yoyoloader_mod, var_names[i]);
		if (!var_desc[i])
			return;
	}
	var_anim_float_desc = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_animation_float");
	var_anim_max_desc = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_animation_max");
	var_anim_loop_desc = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_animation_loop");
	var_obj_desc = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_obj");
	var_fat_desc = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_first_attack_timer");
	var_whip_desc = (const int32_t *)so_symbol(&yoyoloader_mod, "g_VAR_whip_timer");
	fn_pm_desc = (const int32_t *)so_symbol(&yoyoloader_mod, "g_FUNC_place_meeting");
	fn_ip_desc = (const int32_t *)so_symbol(&yoyoloader_mod, "g_FUNC_instance_place");
	fn_ma_desc = (const int32_t *)so_symbol(&yoyoloader_mod, "g_FUNC_motion_add");
	g_functions = (RunnerFunc **)so_symbol(&yoyoloader_mod, "the_functions");
	g_cur_function = (RunnerFunc **)so_symbol(&yoyoloader_mod, "g_pFunction");
	g_global_obj = (void **)so_symbol(&yoyoloader_mod, "g_pGlobal");
	g_object_hash = (void **)so_symbol(&yoyoloader_mod, "g_ObjectHash");
	std_get_fn = so_symbol(&yoyoloader_mod, "_ZN12YYObjectBase19InternalGetYYVarRefEi");
	std_ref_fn = so_symbol(&yoyoloader_mod, "_ZN12YYObjectBase20InternalGetYYVarRefLEi");
	fn_var_ref = (ref_fn)std_ref_fn;
	g_epsilon = (const double *)so_symbol(&yoyoloader_mod, "g_GMLMathEpsilon");
	g_profile_mode = (const uint8_t *)so_symbol(&yoyoloader_mod, "g_bProfile");
	g_managed_objects = (const uint8_t *)so_symbol(&yoyoloader_mod, "g_enableManagedObjects");
	g_dirty_list = (uint32_t *)so_symbol(&yoyoloader_mod, "s_dirty_list");
	g_test_list = (uint32_t *)so_symbol(&yoyoloader_mod, "s_test_list");
	raw_place_meeting = (ss_builtin_fn)so_symbol(&yoyoloader_mod, "_Z14F_PlaceMeetingR6RValueP9CInstanceS2_iPS_");
	raw_instance_place = (ss_builtin_fn)so_symbol(&yoyoloader_mod, "_Z15F_InstancePlaceR6RValueP9CInstanceS2_iPS_");
	raw_motion_add = (ss_builtin_fn)so_symbol(&yoyoloader_mod, "_Z11F_MotionAddR6RValueP9CInstanceS2_iPS_");
	fn_set_pos = (setpos_fn)so_symbol(&yoyoloader_mod, "_ZN9CInstance11SetPositionEff");
	fn_set_speed = (setspeed_fn)so_symbol(&yoyoloader_mod, "_ZN9CInstance8SetSpeedEf");
	fn_set_hspeed = (setspeed_fn)so_symbol(&yoyoloader_mod, "_ZN9CInstance9SetHspeedEf");
	fn_set_vspeed = (setspeed_fn)so_symbol(&yoyoloader_mod, "_ZN9CInstance9SetVspeedEf");
	fn_point_dir = (pdir_fn)so_symbol(&yoyoloader_mod, "_Z21YYGML_point_directionffff");
	fn_destroy = (destroy_fn)so_symbol(&yoyoloader_mod, "_Z22YYGML_instance_destroyP9CInstanceS0_iPP8YYRValue");
	fn_choose = (choose_fn)so_symbol(&yoyoloader_mod, "_Z12YYGML_chooseR8YYRValueiPPS_");
	fn_begin_anim = (script_fn)so_symbol(&yoyoloader_mod, "_Z26gml_Script_begin_animationP9CInstanceS0_R8YYRValueiPPS1_");
	fn_anim_code = (script_fn)so_symbol(&yoyoloader_mod, "_Z25gml_Script_animation_codeP9CInstanceS0_R8YYRValueiPPS1_");
	obj_find_fn obj_find = (obj_find_fn)so_symbol(&yoyoloader_mod, "_Z11Object_FindPKc");
	if (!var_obj_desc || !var_fat_desc || !var_whip_desc ||
			!fn_pm_desc || !fn_ip_desc || !fn_ma_desc || !g_functions || !g_cur_function || !g_global_obj ||
			!std_get_fn || !std_ref_fn || !g_epsilon || !g_profile_mode || !g_managed_objects ||
			!g_dirty_list || !g_test_list || !raw_place_meeting || !raw_instance_place || !raw_motion_add ||
			!fn_set_pos || !fn_set_speed || !fn_set_hspeed || !fn_set_vspeed ||
			!fn_point_dir || !fn_destroy || !fn_choose || !fn_begin_anim || !fn_anim_code || !obj_find) {
		debugPrintf("native smoke cloud Step: NOT installed (symbols)\n");
		return;
	}
	obj_enemy_id = obj_find("obj_enemy");
	obj_player_id = obj_find("obj_player");
	obj_slash_id = obj_find("obj_slash");
	if (obj_enemy_id < 0 || obj_player_id < 0 || obj_slash_id < 0) {
		debugPrintf("native smoke cloud Step: NOT installed (objects)\n");
		return;
	}
	if (g_object_hash && *g_object_hash) {
		void *map = *g_object_hash;
		void *buckets = rd_ptr(map, 0);
		uint32_t mask = rd_u32(map, 4);
		for (void *entry = rd_ptr(buckets, (size_t)((uint32_t)obj_player_id & mask) * 8u);
				entry; entry = rd_ptr(entry, 4)) {
			if (rd_i32(entry, 8) == obj_player_id) {
				obj_player_ptr = rd_ptr(entry, 12);
				break;
			}
		}
	}
	orig_step = (event_fn)entry_hook(ev, smokestep_hook);
	if (!orig_step)
		return;
	if (debugMode) {
		ss_verify = exp_flag("smokestepverify");
		ss_fault = exp_flag("smokestepfault");
		ss_ab = exp_flag("smokestepab");
		ss_prof = exp_flag("smokestepprof");
	}
	installed = 1;
	debugPrintf("native smoke cloud Step: installed%s%s%s\n",
		ss_verify ? " [verify]" : "", ss_fault ? " [FAULT]" : "", ss_ab ? " [ab]" : "");
}

void smokestep_native_report(int frames) {
	if (!installed || !frames)
		return;
	if (ss_verify || ss_ab || ss_prof || st_native || st_contact_fb || st_admit_fb) {
		float f = (float)frames;
		if (ss_verify)
			debugPrintf("[SMOKESTEP] /f: nat %.1f (app %.1f set %.1f act %.1f) contact_fb %.1f admit_fb %.1f%s | verify ok %u (pact %u) mismatch %u skip %u\n",
				st_native / f, st_approach / f, st_settled / f, st_actor_hit / f, st_contact_fb / f, st_admit_fb / f,
				ss_ab ? (ab_off ? " | A/B off" : " | A/B on") : "",
				v_ok, v_actor_ok, v_bad, v_skip);
		else
			debugPrintf("[SMOKESTEP] /f: nat %.1f (app %.1f set %.1f act %.1f) contact_fb %.1f admit_fb %.1f%s\n",
				st_native / f, st_approach / f, st_settled / f, st_actor_hit / f, st_contact_fb / f, st_admit_fb / f,
				ss_ab ? (ab_off ? " | A/B off" : " | A/B on") : "");
		if (ss_prof)
			debugPrintf("[SMOKESTEP] prof: %.3fms/f (%.1f calls/f)\n", (prof_us / 1000.0f) / f, prof_calls / f);
	}
	st_native = st_approach = st_settled = st_actor_hit = st_contact_fb = st_admit_fb = 0;
	prof_us = prof_calls = 0;
	if (ss_ab)
		ab_off = !ab_off;
}
