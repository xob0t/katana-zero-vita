/*
 * psych_petal.c
 *
 * Native Draw and Step for obj_rosepetal, the rose petals the giant scatters in the last part of the secret
 * Psychiatrist fight (~105 at once).
 *
 * Draw (gml_Object_obj_rosepetal_Draw_0, APK 1.1.10):
 *
 *   if (dead) draw_sprite_ext(sprite_index, animation_index, x, y + 1, 2 * size, 2 * size, 0, col, 1);
 *   else {
 *       draw_sprite_ext(sprite_index, animation_index, x, y - (1 - spd) * 30, 2 * size, 2 * size, 0, col, 1);
 *       if (!collision)
 *           draw_sprite_ext(sprite_index, animation_index, x, y - (1 - spd) * 30, 2 * size, 2 * size, 0, c_black,
 *               1 - (size - 1) - 0.3);
 *   }
 *
 * compiled to direct YYGML_draw_sprite_ext calls: sprite (int)(int64)sprite_index, image (float)animation_index,
 * (float) of the double expressions above in that order of operations, colour INT64_RValue(col). The native reads the
 * same variables through the same getters and makes the same calls with the same arguments; it writes nothing, as the
 * event. Values that aren't reals run the original event. exp_psychpetal0 keeps the original; exp_psychpetalverify
 * (debug) runs the native with its calls recorded instead of submitted, then the original with its
 * YYGML_draw_sprite_ext calls recorded (an entry hook that is only active then), and compares them bit for bit
 * ([PSYCHPETAL] line); exp_psychpetalfault is a negative control (alpha + 0.001 on the shadow draw).
 *
 * Step (gml_Object_obj_rosepetal_Step_0, APK 1.1.10):
 *
 *   Exact native replacement for the per-petal physics, flutter oscillation, bounds destroy, animation_code(), and
 *   ground landing checks. Non-ordinary instances, first-tick `!set`, settled colliding petals (`dead && collision`,
 *   whose original `place_meeting` probes can touch the collision dirty list), or non-real/non-finite/overflowing
 *   fields fall back to the original event before any write or RNG call. exp_psychpetalstep0 keeps the original;
 *   exp_psychpetalstepverify (debug) snapshots plain present instance variables, x/y/sprite_index, and RNG state on
 *   non-colliding non-destroying ticks, runs both native and original, and compares them bit for bit
 *   ([PSYCHPETALSTEP] line); exp_psychpetalstepfault is a negative control (base_x + 1e-6 on compared ticks only).
 */
#include <vitasdk.h>
#include <string.h>
#include <math.h>

#include "main.h"
#include "so_util.h"
#include "katana_internal.h"

#define ABI __attribute__((pcs("aapcs")))
#define KIND(v) ((v)->kind & 0xffffff)
typedef void ABI (*draw_ext_fn)(void *self, int sprite, float image, float x, float y, float xs, float ys, float rot,
	int col, float alpha);
typedef int ABI (*bool_fn)(const gml_rvalue *v);
typedef int64_t ABI (*int64_fn)(const gml_rvalue *v);
typedef double ABI (*real_fn)(const gml_rvalue *v);
typedef double ABI (*random_fn)(double range);
typedef void ABI (*getvalue_fn)(const gml_rvalue *target, int var, int index, gml_rvalue *out, int a, int b);
typedef void ABI (*setdirect_fn)(void *self, int var, int index, gml_rvalue *val);
typedef void ABI (*setpos_fn)(void *self, float x, float y);
typedef void ABI (*getter_fn)(void *self, int index, gml_rvalue *out);
typedef gml_rvalue *ABI (*legacy_fn)(void *self, void *other, gml_rvalue *result, int argc, int funcid, gml_rvalue **argv);
typedef gml_rvalue *ABI (*script_fn)(void *self, void *other, gml_rvalue *result, int argc, gml_rvalue **argv);
typedef void ABI (*destroy_fn)(void *self, void *other, int argc, gml_rvalue **argv);
typedef gml_rvalue *ABI (*vget_fn)(void *self, int slot);

static event_func orig_petal_draw, orig_petal_step;
static draw_ext_fn draw_ext, orig_draw_ext;
static bool_fn bool_rvalue;
static int64_fn int64_rvalue;
static real_fn real_rvalue_ex;
static random_fn yy_random;
static getvalue_fn get_value;
static setdirect_fn set_direct;
static setpos_fn set_position;
static getter_fn gv_room_height;
static legacy_fn legacy;
static script_fn fn_animation_code, fn_begin_animation;
static destroy_fn fn_instance_destroy;
static vget_fn standard_get, standard_ref;
static double *epsilon;
static const gml_rvalue *const_arg0, *const_false;
static uint32_t *rng_state, *rng_index;
static unsigned reject[4];

// As the compiled event reads a value it passes on: the double if it is a real, else REAL_RValue_Ex
static inline double as_real(const gml_rvalue *v) {
	return KIND(v) == 0 ? v->val : real_rvalue_ex(v);
}
static int *v_dead, *v_collision, *v_animation_index, *v_spd, *v_size, *v_col, *v_sprite_index, *v_x, *v_y;
static int *v_fr, *v_set, *v_base_x, *v_momentum_hsp, *v_momentum_vsp, *v_vsp, *v_vsp_max, *v_spd_mult, *v_dist,
	*v_offset, *v_dir;
static int *v_anim_finished, *v_anim_float, *v_anim_max, *v_anim_speed, *v_anim_loop;
static const int *g_func_place_meeting, *g_func_round;
static int f_place_meeting = -1, f_round = -1;
static int verify, fault, ab_skip, native_on;
static int step_on, step_verify, step_fault;
static unsigned n_native, n_fallback, n_verified, n_mismatch, n_draws;
static unsigned ns_native, ns_dead, ns_fallback, ns_verified, ns_mismatch, ns_reject[5];

static inline uint32_t u32_at(const void *p, size_t off) {
	uint32_t v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}

static inline float f32_at(const void *p, size_t off) {
	float v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}

static inline int standard_object(const void *p) {
	if (!p)
		return 0;
	const void *vt = (const void *)(uintptr_t)u32_at(p, 0);
	return vt && u32_at(vt, 8) == (uintptr_t)standard_get && u32_at(vt, 12) == (uintptr_t)standard_ref;
}

static inline int ordinary_instance(const void *p) {
	return standard_object(p) && !u32_at(p, 0x70) && !u32_at(p, 0x74);
}

static inline gml_rvalue *peek_var(const void *p, int slot) {
	if (!standard_object(p))
		return NULL;
	const void *ht = (const void *)(uintptr_t)u32_at(p, 0x24);
	if (!ht)
		return NULL;
	uint32_t mask = u32_at(ht, 8);
	uint32_t key = ((uint32_t)slot + 1u) & 0x7fffffffu;
	const uint8_t *entries = (const uint8_t *)(uintptr_t)u32_at(ht, 16);
	if (!key || !entries || mask > 65535u || (mask & (mask + 1u)))
		return NULL;
	for (uint32_t i = key & mask, d = 0; d <= mask; ++d, i = (i + 1u) & mask) {
		uint32_t k = u32_at(entries + 12u * i, 8);
		if (k == key)
			return (gml_rvalue *)(uintptr_t)u32_at(entries + 12u * i, 0);
		if (!k || d > ((i - (k & mask)) & mask))
			break;
	}
	return NULL;
}

static inline int is_real_finite(const gml_rvalue *v) {
	return v && KIND(v) == 0 && isfinite(v->val);
}

static inline int is_bool_like(const gml_rvalue *v) {
	return v && (KIND(v) == 0 || KIND(v) == 13) && isfinite(v->val);
}


typedef struct { void *self; int sprite; float f[6]; int col; float alpha; } draw_call;
typedef struct { draw_call c[4]; int n; } call_list;
static call_list *cur;
static int submit = 1;

static void ABI record_draw(void *self, int sprite, float image, float x, float y, float xs, float ys, float rot,
		int col, float alpha) {
	if (cur && cur->n < 4) {
		draw_call *d = &cur->c[cur->n++];
		d->self = self;
		d->sprite = sprite;
		d->f[0] = image; d->f[1] = x; d->f[2] = y; d->f[3] = xs; d->f[4] = ys; d->f[5] = rot;
		d->col = col;
		d->alpha = alpha;
	} else if (cur)
		cur->n++;
}

// Entry hook on YYGML_draw_sprite_ext (verify mode only): records while a list is open, then draws
static void ABI draw_ext_hook(void *self, int sprite, float image, float x, float y, float xs, float ys, float rot,
		int col, float alpha) {
	record_draw(self, sprite, image, x, y, xs, ys, rot, col, alpha);
	orig_draw_ext(self, sprite, image, x, y, xs, ys, rot, col, alpha);
}

static inline void submit_draw(void *self, int sprite, float image, float x, float y, float xs, float ys, float rot,
		int col, float alpha) {
	if (cur)
		record_draw(self, sprite, image, x, y, xs, ys, rot, col, alpha);
	if (submit)
		draw_ext(self, sprite, image, x, y, xs, ys, rot, col, alpha);
}

static int native_draw(void *self) {
	int fast = ordinary_instance(self);
	gml_rvalue *dead = fast ? peek_var(self, v_dead[1]) : gml_vget(self, v_dead[1]);
	gml_rvalue *anim = fast ? peek_var(self, v_animation_index[1]) : gml_vget(self, v_animation_index[1]);
	gml_rvalue *size = fast ? peek_var(self, v_size[1]) : gml_vget(self, v_size[1]);
	gml_rvalue *col = fast ? peek_var(self, v_col[1]) : gml_vget(self, v_col[1]);
	// size and spd go through YYRValue operators: reals only (anything else runs the original)
	if (!dead || !anim || !size || !col || KIND(size) != 0) {
		reject[0]++;
		return 0;
	}
	int is_dead = bool_rvalue(dead);
	gml_rvalue *spd = NULL, *collision = NULL;
	if (!is_dead) {
		spd = fast ? peek_var(self, v_spd[1]) : gml_vget(self, v_spd[1]);
		collision = fast ? peek_var(self, v_collision[1]) : gml_vget(self, v_collision[1]);
		if (!spd || !collision || KIND(spd) != 0) {
			reject[1]++;
			return 0;
		}
	}
	int sprite;
	float x;
	double gy_val;
	if (fast) {
		sprite = (int)u32_at(self, 0x88);
		x = f32_at(self, 0xb8);
		gy_val = (double)f32_at(self, 0xbc);
	} else {
		gml_rvalue self_rv = {0, 0, 6}, spr = {0, 0, 5}, gx = {0, 0, 5}, gy = {0, 0, 5};
		memcpy(&self_rv.val, &self, sizeof(self));
		get_value(&self_rv, v_sprite_index[1], (int)0x80000000, &spr, 0, 0);
		get_value(&self_rv, v_x[1], (int)0x80000000, &gx, 0, 0);
		get_value(&self_rv, v_y[1], (int)0x80000000, &gy, 0, 0);
		if (KIND(&gy) != 0 || ((1u << (spr.kind & 31)) & 0x46) || ((1u << (gx.kind & 31)) & 0x46)) {
			reject[2]++; // y goes through YYRValue operators
			return 0;
		}
		sprite = (int)(int64_t)as_real(&spr);
		x = (float)as_real(&gx);
		gy_val = gy.val;
	}
	float image = (float)as_real(anim), scale = (float)(2.0 * size->val);
	int colour = (int)int64_rvalue(col);
	if (is_dead) {
		submit_draw(self, sprite, image, x, (float)(gy_val + 1.0), scale, scale, 0.0f, colour, 1.0f);
		return 1;
	}
	float y = (float)(gy_val - (1.0 - spd->val) * 30.0);
	submit_draw(self, sprite, image, x, y, scale, scale, 0.0f, colour, 1.0f);
	// The original reads collision after the first draw (which writes nothing)
	if (!bool_rvalue(collision)) {
		float alpha = (float)((1.0 - (size->val - 1.0)) - 0.3);
		if (fault)
			alpha += 0.001f;
		submit_draw(self, sprite, image, x, y, scale, scale, 0.0f, 0, alpha);
	}
	return 1;
}

static int same_call(const draw_call *a, const draw_call *b) {
	return a->self == b->self && a->sprite == b->sprite && !memcmp(a->f, b->f, sizeof(a->f)) && a->col == b->col &&
		!memcmp(&a->alpha, &b->alpha, sizeof(float));
}

// psychPetals=N in yyl.cfg (default 2, 1..4): only one petal in N is drawn (a visible cut, docs/changes.md). Every
// petal still exists and runs its Step: the Step draws random numbers (random(3) when a petal turns), so the fight's
// random sequence stays as it was; petals only fall and settle on blocks, nothing reads them to hurt or stop the
// player. The petal is chosen from its instance address, so it stays drawn or hidden for its whole life.
int psych_petals = 2;
extern int psych_cut_off; // exp_psychcutab: the cuts are off in this report window (psych_fix.c)
static unsigned n_hidden;

static inline int petal_hidden(void *self) {
	if (psych_petals <= 1 || psych_cut_off)
		return 0;
	uintptr_t a = (uintptr_t)self;
	return ((a >> 4) ^ (a >> 7) ^ (a >> 11) ^ (a >> 15)) % (unsigned)psych_petals != 0;
}

static void petal_draw(void *self, void *other) {
	if (petal_hidden(self)) {
		n_hidden++;
		return;
	}
	if (ab_skip || !native_on) {
		orig_petal_draw(self, other);
		return;
	}
	if (!verify) {
		if (native_draw(self))
			n_native++;
		else {
			n_fallback++;
			orig_petal_draw(self, other);
		}
		return;
	}
	call_list a = {0}, b = {0};
	cur = &a;
	submit = 0;
	int ok = native_draw(self);
	submit = 1;
	cur = ok ? &b : NULL;
	orig_petal_draw(self, other);
	cur = NULL;
	if (!ok) {
		n_fallback++;
		return;
	}
	n_native++;
	n_verified++;
	n_draws += a.n;
	int bad = a.n != b.n || a.n > 4;
	for (int k = 0; !bad && k < a.n; k++)
		bad = !same_call(&a.c[k], &b.c[k]);
	if (bad) {
		if (n_mismatch < 10)
			debugPrintf("[PSYCHPETAL] verify: native %d draws, original %d; first alpha %f / %f\n", a.n, b.n,
				a.n ? a.c[a.n - 1].alpha : 0.0f, b.n ? b.c[b.n - 1].alpha : 0.0f);
		n_mismatch++;
	}
}

static int petal_place_meeting_block(void *self, void *other, double px, double py) {
	gml_rvalue rx = {px, 0, 0}, ry = {py, 0, 0}, robj = {0, 0, 15}, res = {0, 0, 5};
	uint64_t ref = 0x0100000000000039ULL; // obj_block (57)
	memcpy(&robj.val, &ref, 8);
	gml_rvalue *args[3] = {&rx, &ry, &robj};
	gml_rvalue *out = legacy(self, other, &res, 3, f_place_meeting, args);
	return bool_rvalue(out);
}

/* Native exact gml_Object_obj_rosepetal_Step_0 (APK 1.1.10, 0x48309a8).
 * Admission and derived-value finite guards are read-only; any missing/non-real/non-finite/overflowing
 * variable, unset first tick, settled colliding petal, or non-ordinary instance falls back to
 * orig_petal_step before any write or RNG call.
 * Returns: 1 if handled natively, 0 if rejected (fall back to orig_petal_step),
 * or -1 (only when verify_pass != 0) to skip replay comparison and run natively without fault. */
static int native_step(void *self, void *other, int verify_pass, int inject_fault) {
	if (!ordinary_instance(self) || !global_obj_ptr || !*global_obj_ptr) {
		ns_reject[0]++;
		return 0;
	}
	gml_rvalue *fr_v = peek_var(*global_obj_ptr, v_fr[1]);
	gml_rvalue *set_v = peek_var(self, v_set[1]);
	gml_rvalue *dead_v = peek_var(self, v_dead[1]);
	gml_rvalue *col_v = peek_var(self, v_collision[1]);
	if (!is_real_finite(fr_v) || !is_bool_like(set_v) || !is_bool_like(dead_v) || !is_bool_like(col_v)) {
		ns_reject[1]++;
		return 0;
	}
	// First tick (`!set`) adjusts depth and sets `set = true`: let the original handle it once.
	if (!bool_rvalue(set_v)) {
		ns_reject[2]++;
		return 0;
	}
	int is_dead = bool_rvalue(dead_v);
	int is_col = bool_rvalue(col_v);
	if (is_col && !is_dead && (f_place_meeting < 0 || f_round < 0)) {
		ns_reject[3]++;
		return 0;
	}
	double eps = *epsilon;
	double fr = fr_v->val;
	gml_rvalue rh_rv = {0, 0, 5};
	gv_room_height(self, 0, &rh_rv);
	if (!is_real_finite(&rh_rv)) {
		ns_reject[3]++;
		return 0;
	}
	double rh = rh_rv.val;
	float inst_x = f32_at(self, 0xb8);
	float inst_y = f32_at(self, 0xbc);
	if (!isfinite(inst_x) || !isfinite(inst_y)) {
		ns_reject[3]++;
		return 0;
	}

	if (is_dead) {
		if (is_col || (double)inst_x < -eps || !isfinite((double)inst_y - rh) || ((double)inst_y - rh) > eps) {
			ns_reject[4]++;
			return 0; // colliding settled petals run place_meeting in original; rare destroy runs original
		}
		gml_rvalue ares = {0, 0, 5};
		fn_animation_code(self, other, &ares, 0, NULL);
		ns_dead++;
		return 1;
	}

	gml_rvalue *base_x_v = peek_var(self, v_base_x[1]);
	gml_rvalue *mh_v = peek_var(self, v_momentum_hsp[1]);
	gml_rvalue *mv_v = peek_var(self, v_momentum_vsp[1]);
	gml_rvalue *vsp_v = peek_var(self, v_vsp[1]);
	gml_rvalue *vsp_max_v = peek_var(self, v_vsp_max[1]);
	gml_rvalue *size_v = peek_var(self, v_size[1]);
	gml_rvalue *spd_mult_v = peek_var(self, v_spd_mult[1]);
	gml_rvalue *dist_v = peek_var(self, v_dist[1]);
	gml_rvalue *offset_v = peek_var(self, v_offset[1]);
	gml_rvalue *spd_v = peek_var(self, v_spd[1]);
	gml_rvalue *dir_v = peek_var(self, v_dir[1]);
	if (!is_real_finite(base_x_v) || !is_real_finite(mh_v) || !is_real_finite(mv_v) ||
		!is_real_finite(vsp_v) || !is_real_finite(vsp_max_v) || !is_real_finite(size_v) ||
		!is_real_finite(spd_mult_v) || !is_real_finite(dist_v) || !is_real_finite(offset_v) ||
		!is_real_finite(spd_v) || !is_real_finite(dir_v)) {
		ns_reject[1]++;
		return 0;
	}

	double base_x = base_x_v->val;
	double mh = mh_v->val;
	double mv = mv_v->val;
	double vsp = vsp_v->val;
	double vsp_max = vsp_max_v->val;
	double size = size_v->val;
	double spd_mult = spd_mult_v->val;
	double dist = dist_v->val;
	double offset = offset_v->val;
	double spd = spd_v->val;
	double dir = dir_v->val;

	// Line 9-10: momentum integration (y truncates to float at Variable_SetValue_Direct)
	base_x += mh * fr;
	double y1_d = (double)inst_y + mv * fr;
	float y1_f = (float)y1_d;
	double y1 = (double)y1_f;

	// Line 12-17: momentum damping
	if (fabs(fr) > eps) {
		if (fabs(mv) > eps)
			mv /= 1.05;
		if (fabs(mh) > eps)
			mh /= 1.05;
		if ((fabs(mv) - 0.1) < -eps)
			mv = 0.0;
		if ((fabs(mh) - 0.1) < -eps)
			mh = 0.0;
	}

	// Line 20-22: horizontal drift for non-colliding petals
	if (!is_col)
		base_x -= ((2.0 * fr) * size) * spd_mult;

	// Line 25-30: vertical acceleration and fall
	double vsp_diff = vsp - vsp_max;
	if (!isfinite(vsp_diff)) {
		ns_reject[3]++;
		return 0;
	}
	if (vsp_diff < -eps)
		vsp += (0.02 * fr) * spd_mult;
	double y2_d = y1 + (((vsp * fr) * size) * spd_mult);
	float y2_f = (float)y2_d;

	// Line 33-49: flutter sway oscillation (defer yy_random until all guards pass)
	double half_dist = dist / 2.0;
	double off_diff = offset - half_dist;
	if (!isfinite(off_diff)) {
		ns_reject[3]++;
		return 0;
	}
	if (off_diff < -eps)
		spd += (0.01 * fr) * spd_mult;
	int will_turn = 0;
	if (off_diff > eps) {
		spd -= (0.01 * fr) * spd_mult;
		if (!isfinite(spd)) {
			ns_reject[3]++;
			return 0;
		}
		if (spd <= eps) {
			spd = 0.0;
			offset = 0.0;
			dir = -dir;
			base_x = (double)inst_x;
			will_turn = 1;
		}
	}

	// Line 52-53: update offset and x (on will_turn, offset == 0 so x == base_x for any new dist in [4, 7])
	offset += (spd * fr) * spd_mult;
	double base_x_eff = inject_fault ? base_x + 1e-6 : base_x;
	double x_clean = will_turn ? base_x : base_x + (((dist * dir) * offset) * size);
	double x_val = will_turn ? base_x_eff : base_x_eff + (((dist * dir) * offset) * size);
	float x_clean_f = (float)x_clean;
	float x_f = (float)x_val;

	// Guard every derived value BEFORE consuming RNG or mutating state (prevents Inf/NaN divergence)
	double probe_y_guard = is_col ? ((double)y2_f - (1.0 - spd) * 30.0) : 0.0;
	if (!isfinite(base_x) || !isfinite(base_x_eff) || !isfinite(mh) || !isfinite(mv) || !isfinite(vsp) ||
		!isfinite(y1_d) || !isfinite(y1_f) || !isfinite(y2_d) || !isfinite(y2_f) ||
		!isfinite(spd) || !isfinite(offset) || !isfinite(x_clean) || !isfinite(x_clean_f) ||
		!isfinite(x_val) || !isfinite(x_f) || !isfinite((double)y2_f - rh) ||
		(is_col && (!isfinite(probe_y_guard) || !isfinite(probe_y_guard - 20.0) || !isfinite((float)probe_y_guard))) ||
		(will_turn && (!isfinite(dir * 8.0) || !isfinite((dir * 8.0) * size)))) {
		ns_reject[3]++;
		return 0;
	}

	// In verify replay mode, never execute paths that cannot be cleanly rewound (collision/landing or destroy)
	if (verify_pass) {
		if (is_col)
			return -1;
		if ((double)x_clean_f < -eps || (double)x_f < -eps || ((double)y2_f - rh) > eps)
			return -1;
	}

	if (will_turn) {
		dist = yy_random(3.0) + 4.0;
		x_val = base_x_eff + (((dist * dir) * offset) * size);
		x_f = (float)x_val;
	}

	// Commit scalar variables (preserving kind 0)
	base_x_v->val = base_x_eff;
	mh_v->val = mh;
	mv_v->val = mv;
	vsp_v->val = vsp;
	dist_v->val = dist;
	offset_v->val = offset;
	spd_v->val = spd;
	dir_v->val = dir;

	// Preserve -0.0 sign bits on equal-coordinate writes (original SV_Y/SV_X return early on float equality)
	float y_stored = (y1_f == inst_y) ? inst_y : y1_f;
	y_stored = (y2_f == y_stored) ? y_stored : y2_f;
	float x_stored = (x_f == inst_x) ? inst_x : x_f;

	if (verify_pass) {
		// Trial pass is non-colliding and non-destroying: write x/y directly so SetPosition does not
		// mutate bounding-box dirty flags or collision-list membership before orig_petal_step runs.
		memcpy((uint8_t *)self + 0xb8, &x_stored, 4);
		memcpy((uint8_t *)self + 0xbc, &y_stored, 4);
	} else {
		// Preserve SetPosition's dirty-flag effect if the two y moves cancelled while x stayed fixed
		if (y1_f != inst_y && y2_f == inst_y && x_f == inst_x)
			set_position(self, inst_x, y1_f);
		set_position(self, x_stored, y_stored);
	}

	double cur_x = (double)f32_at(self, 0xb8);
	double cur_y = (double)f32_at(self, 0xbc);

	// Line 56-63: out-of-bounds destroy checks
	if (!is_col && cur_x < -eps)
		fn_instance_destroy(self, other, 0, NULL);
	if ((cur_y - rh) > eps)
		fn_instance_destroy(self, other, 0, NULL);

	// Line 66: animation_code()
	gml_rvalue ares = {0, 0, 5};
	fn_animation_code(self, other, &ares, 0, NULL);

	// Line 69-79: ground landing (only when collision is enabled and not dead)
	if (is_col) {
		double probe_y = cur_y - (1.0 - spd) * 30.0;
		if (petal_place_meeting_block(self, other, cur_x, probe_y) &&
			!petal_place_meeting_block(self, other, cur_x, probe_y - 20.0)) {
			gml_rvalue ly = {probe_y, 0, 0};
			set_direct(self, v_y[1], (int)0x80000000, &ly);
			gml_rvalue *sp = standard_ref(self, v_spd[1]);
			if (sp) {
				sp->val = 0.0;
				sp->flags = 0;
				sp->kind = 0;
			}

			gml_rvalue spr_arg = {0, 0, 15}, arg1 = *const_arg0, arg2 = *const_false, bres = {0, 0, 5};
			uint64_t sref = 0x01000001000006c7ULL; // spr_rosepetal_fall (1735)
			memcpy(&spr_arg.val, &sref, 8);
			gml_rvalue *bargs[3] = {&spr_arg, &arg1, &arg2};
			fn_begin_animation(self, other, &bres, 3, bargs);

			gml_rvalue *dp = standard_ref(self, v_dead[1]);
			if (dp) {
				dp->val = 1.0;
				dp->flags = 0;
				dp->kind = 13;
			}

			gml_rvalue r_in = {(double)f32_at(self, 0xbc), 0, 0}, r_res = {0, 0, 5};
			gml_rvalue *r_args[1] = {&r_in};
			gml_rvalue *r_out = legacy(self, other, &r_res, 1, f_round, r_args);
			double snapped_y = as_real(r_out) - 5.0;
			gml_rvalue sy = {snapped_y, 0, 0};
			set_direct(self, v_y[1], (int)0x80000000, &sy);

			for (;;) {
				double cx = (double)f32_at(self, 0xb8);
				double cy = (double)f32_at(self, 0xbc);
				if (petal_place_meeting_block(self, other, cx, cy + 1.0))
					break;
				gml_rvalue ny = {cy + 1.0, 0, 0};
				set_direct(self, v_y[1], (int)0x80000000, &ny);
			}
		}
	}
	return 1;
}

#define PETAL_SNAP_VARS 20
typedef struct {
	gml_rvalue vars[PETAL_SNAP_VARS];
	int present[PETAL_SNAP_VARS];
	gml_rvalue sprite_index;
	float x, y;
	uint32_t rng[16], rng_i;
} petal_snap;

static void petal_snap_slots(int *slots[PETAL_SNAP_VARS]) {
	slots[0] = v_set; slots[1] = v_dead; slots[2] = v_collision; slots[3] = v_base_x;
	slots[4] = v_momentum_hsp; slots[5] = v_momentum_vsp; slots[6] = v_vsp; slots[7] = v_vsp_max;
	slots[8] = v_size; slots[9] = v_spd_mult; slots[10] = v_dist; slots[11] = v_offset;
	slots[12] = v_spd; slots[13] = v_dir; slots[14] = v_animation_index; slots[15] = v_anim_finished;
	slots[16] = v_anim_float; slots[17] = v_anim_max; slots[18] = v_anim_speed; slots[19] = v_anim_loop;
}

static inline int is_plain_rvalue(const gml_rvalue *v) {
	return ((1u << (v->kind & 31)) & 0x46u) == 0;
}

static int snap_can_rewind(const petal_snap *s) {
	if (!is_plain_rvalue(&s->sprite_index))
		return 0;
	for (int i = 0; i < PETAL_SNAP_VARS; i++) {
		// Animation slots (14..19) must already exist as plain values so animation_code cannot
		// insert a new map key or release a reference-counted value during replay.
		if (i >= 14 && !s->present[i])
			return 0;
		if (s->present[i] && !is_plain_rvalue(&s->vars[i]))
			return 0;
	}
	return 1;
}

static void snap_petal(void *self, petal_snap *s) {
	int *slots[PETAL_SNAP_VARS];
	petal_snap_slots(slots);
	for (int i = 0; i < PETAL_SNAP_VARS; i++) {
		gml_rvalue *v = slots[i] ? peek_var(self, slots[i][1]) : NULL;
		s->present[i] = v != NULL;
		if (v)
			s->vars[i] = *v;
	}
	gml_rvalue self_rv = {0, 0, 6};
	memcpy(&self_rv.val, &self, sizeof(self));
	s->sprite_index = (gml_rvalue){0, 0, 5};
	get_value(&self_rv, v_sprite_index[1], (int)0x80000000, &s->sprite_index, 0, 0);
	s->x = f32_at(self, 0xb8);
	s->y = f32_at(self, 0xbc);
	if (rng_state && rng_index) {
		memcpy(s->rng, rng_state, sizeof(s->rng));
		s->rng_i = *rng_index;
	}
}

static void restore_petal(void *self, const petal_snap *s) {
	int *slots[PETAL_SNAP_VARS];
	petal_snap_slots(slots);
	for (int i = 0; i < PETAL_SNAP_VARS; i++) {
		if (!s->present[i])
			continue;
		gml_rvalue *v = slots[i] ? peek_var(self, slots[i][1]) : NULL;
		if (v)
			*v = s->vars[i];
	}
	memcpy((uint8_t *)self + 0xb8, &s->x, 4);
	memcpy((uint8_t *)self + 0xbc, &s->y, 4);
	if (rng_state && rng_index) {
		memcpy(rng_state, s->rng, sizeof(s->rng));
		*rng_index = s->rng_i;
	}
}

static int same_snap(const petal_snap *a, const petal_snap *b) {
	if (memcmp(&a->x, &b->x, sizeof(float)) || memcmp(&a->y, &b->y, sizeof(float)))
		return 0;
	if (KIND(&a->sprite_index) != KIND(&b->sprite_index) ||
		memcmp(&a->sprite_index.val, &b->sprite_index.val, sizeof(double)))
		return 0;
	if (rng_state && rng_index && (memcmp(a->rng, b->rng, sizeof(a->rng)) || a->rng_i != b->rng_i))
		return 0;
	for (int i = 0; i < PETAL_SNAP_VARS; i++) {
		if (a->present[i] != b->present[i])
			return 0;
		if (!a->present[i])
			continue;
		if (KIND(&a->vars[i]) != KIND(&b->vars[i]))
			return 0;
		if (memcmp(&a->vars[i].val, &b->vars[i].val, sizeof(double)))
			return 0;
	}
	return 1;
}

static void petal_step(void *self, void *other) {
	if (ab_skip || !step_on) {
		orig_petal_step(self, other);
		return;
	}
	if (!step_verify) {
		if (native_step(self, other, 0, 0) > 0)
			ns_native++;
		else {
			ns_fallback++;
			orig_petal_step(self, other);
		}
		return;
	}
	if (!ordinary_instance(self)) {
		ns_fallback++;
		orig_petal_step(self, other);
		return;
	}
	petal_snap pre = {0}, post_nat = {0}, post_orig = {0};
	snap_petal(self, &pre);
	if (!snap_can_rewind(&pre)) {
		if (native_step(self, other, 0, 0) > 0)
			ns_native++;
		else {
			ns_fallback++;
			orig_petal_step(self, other);
		}
		return;
	}
	int rc = native_step(self, other, 1, step_fault);
	if (rc == 0) {
		ns_fallback++;
		orig_petal_step(self, other);
		return;
	}
	if (rc < 0) {
		// Path cannot be cleanly rewound (collision/landing or destroy): run natively without fault
		if (native_step(self, other, 0, 0) > 0)
			ns_native++;
		else {
			ns_fallback++;
			orig_petal_step(self, other);
		}
		return;
	}
	snap_petal(self, &post_nat);
	restore_petal(self, &pre);
	orig_petal_step(self, other);
	snap_petal(self, &post_orig);
	ns_native++;
	ns_verified++;
	if (!same_snap(&post_nat, &post_orig)) {
		if (ns_mismatch < 10)
			debugPrintf("[PSYCHPETALSTEP] verify mismatch: x %.6f/%.6f y %.6f/%.6f base_x %.9f/%.9f dead %d/%d rng_i %u/%u\n",
				post_nat.x, post_orig.x, post_nat.y, post_orig.y,
				post_nat.vars[3].val, post_orig.vars[3].val,
				post_nat.present[1] ? bool_rvalue(&post_nat.vars[1]) : -1,
				post_orig.present[1] ? bool_rvalue(&post_orig.vars[1]) : -1,
				post_nat.rng_i, post_orig.rng_i);
		ns_mismatch++;
	}
}

void psych_petal_report(int frames, int ab_off) {
	ab_skip = ab_off;
	if (!debugMode)
		return;
	if (n_native + n_fallback + n_hidden) {
		debugPrintf("[PSYCHPETAL] native %.1f, original %.1f, hidden %.1f per frame (rejects %u %u %u)", (double)n_native / frames,
			(double)n_fallback / frames, (double)n_hidden / frames, reject[0], reject[1], reject[2]);
		if (verify)
			debugPrintf(" | verify: %u Draws (%u draw calls) compared, %u mismatches (total)%s\n", n_verified, n_draws,
				n_mismatch, fault ? " FAULT INJECTED" : "");
		else
			debugPrintf("\n");
		n_native = n_fallback = n_hidden = 0;
	}
	if (ns_native + ns_fallback) {
		debugPrintf("[PSYCHPETALSTEP] native %.1f (dead %.1f), original %.1f per frame (rejects %u %u %u %u %u)",
			(double)ns_native / frames, (double)ns_dead / frames, (double)ns_fallback / frames,
			ns_reject[0], ns_reject[1], ns_reject[2], ns_reject[3], ns_reject[4]);
		if (step_verify)
			debugPrintf(" | verify: %u Steps compared, %u mismatches (total)%s\n", ns_verified, ns_mismatch,
				step_fault ? " FAULT INJECTED" : "");
		else
			debugPrintf("\n");
		ns_native = ns_dead = ns_fallback = 0;
	}
}

void psych_petal_late_install(void) {
	if (g_func_place_meeting)
		f_place_meeting = g_func_place_meeting[1];
	if (g_func_round)
		f_round = g_func_round[1];
}

void *entry_hook(uintptr_t entry, void *replacement);

// native: the native Draw (else the original draws the petals that are shown)
int psych_petal_install(gml_func_entry *table, int native) {
	if (psych_petals < 1)
		psych_petals = 1;
	if (psych_petals > 4)
		psych_petals = 4;
	native_on = native;
#define SYM(n) so_symbol(&yoyoloader_mod, n)
	draw_ext = (draw_ext_fn)SYM("_Z21YYGML_draw_sprite_extP9CInstanceiffffffif");
	bool_rvalue = (bool_fn)SYM("_Z11BOOL_RValuePK6RValue");
	int64_rvalue = (int64_fn)SYM("_Z12INT64_RValuePK6RValue");
	real_rvalue_ex = (real_fn)SYM("_Z14REAL_RValue_ExPK6RValue");
	get_value = (getvalue_fn)SYM("_Z23YYGML_Variable_GetValueRK8YYRValueiiP6RValuebb");
	standard_get = (vget_fn)SYM("_ZN12YYObjectBase19InternalGetYYVarRefEi");
	standard_ref = (vget_fn)SYM("_ZN12YYObjectBase20InternalGetYYVarRefLEi");
	struct { int **v; const char *n; } vars[] = {
		{&v_dead, "g_VAR_dead"}, {&v_collision, "g_VAR_collision"}, {&v_animation_index, "g_VAR_animation_index"},
		{&v_spd, "g_VAR_spd"}, {&v_size, "g_VAR_size"}, {&v_col, "g_VAR_col"}, {&v_sprite_index, "g_VAR_sprite_index"},
		{&v_x, "g_VAR_x"}, {&v_y, "g_VAR_y"},
	};
	for (unsigned k = 0; k < sizeof(vars) / sizeof(vars[0]); k++)
		if (!(*vars[k].v = (int *)SYM(vars[k].n)))
			return 0;
	if (!draw_ext || !bool_rvalue || !int64_rvalue || !get_value || !real_rvalue_ex)
		native_on = native = 0;
	verify = native && debugMode && exp_flag("psychpetalverify");
	int draw_ok = 0;
	if (native_on || psych_petals != 1) {
		if (verify) {
			fault = exp_flag("psychpetalfault");
			orig_draw_ext = (draw_ext_fn)entry_hook((uintptr_t)draw_ext, (void *)draw_ext_hook);
			if (!orig_draw_ext) {
				debugPrintf("[PSYCHPETAL] verify: draw hook NOT installed\n");
				verify = 0;
			} else
				draw_ext = orig_draw_ext; // the native's own draws bypass the recorder (they record themselves)
		}
		event_func o = gml_replace(table, "gml_Object_obj_rosepetal_Draw_0", petal_draw);
		if (o) {
			orig_petal_draw = o;
			draw_ok = 1;
		}
	}

	// Native Step for obj_rosepetal (exact, exp_psychpetalstep0 disables)
	if (!exp_flag("psychpetalstep0")) {
		yy_random = (random_fn)SYM("_Z12YYGML_randomd");
		set_direct = (setdirect_fn)SYM("_Z24Variable_SetValue_DirectP12YYObjectBaseiiP6RValue");
		set_position = (setpos_fn)SYM("_ZN9CInstance11SetPositionEff");
		gv_room_height = (getter_fn)SYM("_Z13GV_RoomHeightP9CInstanceiP6RValue");
		legacy = (legacy_fn)SYM("_Z24YYGML_CallLegacyFunctionP9CInstanceS0_R8YYRValueiiPPS1_");
		fn_animation_code = (script_fn)SYM("_Z25gml_Script_animation_codeP9CInstanceS0_R8YYRValueiPPS1_");
		fn_begin_animation = (script_fn)SYM("_Z26gml_Script_begin_animationP9CInstanceS0_R8YYRValueiPPS1_");
		fn_instance_destroy = (destroy_fn)SYM("_Z22YYGML_instance_destroyP9CInstanceS0_iPP8YYRValue");
		epsilon = (double *)SYM("g_GMLMathEpsilon");
		const_arg0 = (const gml_rvalue *)SYM("gs_constArg0_74F076F2");
		const_false = (const gml_rvalue *)SYM("gs_constFalse");
		g_func_place_meeting = (const int *)SYM("g_FUNC_place_meeting");
		g_func_round = (const int *)SYM("g_FUNC_round");
		rng_state = (uint32_t *)SYM("state");
		rng_index = (uint32_t *)SYM("g_RndIndex");
		struct { int **v; const char *n; } svars[] = {
			{&v_fr, "g_VAR_fr"}, {&v_set, "g_VAR_set"}, {&v_base_x, "g_VAR_base_x"},
			{&v_momentum_hsp, "g_VAR_momentum_hsp"}, {&v_momentum_vsp, "g_VAR_momentum_vsp"},
			{&v_vsp, "g_VAR_vsp"}, {&v_vsp_max, "g_VAR_vsp_max"}, {&v_spd_mult, "g_VAR_spd_mult"},
			{&v_dist, "g_VAR_dist"}, {&v_offset, "g_VAR_offset"}, {&v_dir, "g_VAR_dir"},
		};
		int sok = bool_rvalue && real_rvalue_ex && get_value && yy_random && set_direct && set_position &&
			gv_room_height && legacy && fn_animation_code && fn_begin_animation && fn_instance_destroy &&
			standard_get && standard_ref && epsilon && const_arg0 && const_false && g_func_place_meeting &&
			g_func_round;
		for (unsigned k = 0; sok && k < sizeof(svars) / sizeof(svars[0]); k++)
			if (!(*svars[k].v = (int *)SYM(svars[k].n)))
				sok = 0;
		v_anim_finished = (int *)SYM("g_VAR_animation_finished");
		v_anim_float = (int *)SYM("g_VAR_animation_float");
		v_anim_max = (int *)SYM("g_VAR_animation_max");
		v_anim_speed = (int *)SYM("g_VAR_animation_speed");
		v_anim_loop = (int *)SYM("g_VAR_animation_loop");
		if (sok) {
			event_func so = gml_replace(table, "gml_Object_obj_rosepetal_Step_0", petal_step);
			if (so) {
				orig_petal_step = so;
				step_on = 1;
				step_verify = debugMode && exp_flag("psychpetalstepverify");
				step_fault = step_verify && exp_flag("psychpetalstepfault");
				debugPrintf("psychiatrist fight: native rose petal Step installed%s\n",
					step_verify ? " (verify on)" : "");
			}
		}
	}
	return draw_ok;
}
