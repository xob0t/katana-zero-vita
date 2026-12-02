/*
 * draw_extras_native.c
 *
 * Exact C natives for four small, pure, zero-RNG, zero-instance-creation Draw events/scripts (APK 1.1.10):
 *
 * 1. obj_spaceoscillator:Draw_0 (0x4936bbc, 3.0 KB):
 *      draw_sprite_ext(spr_spaceoscillator_left, image_index, x, y, 2, 2, 0, c_white, 1);
 *      i = 0;
 *      repeat (image_xscale / 2) {
 *          draw_sprite_ext(spr_spaceoscillator_mid, image_index, x + 32 * i, y, 2, 2, 0, c_white, 1);
 *          i += 1;
 *      }
 *      draw_sprite_ext(spr_spaceoscillator_right, image_index, x + 32 * i, y, 2, 2, 0, c_white, 1);
 *
 * 2. obj_lighttunnel:Draw_0 (0x42fd81c, 8.8 KB):
 *      Updates self.fr (and self.pframe when obj_record exists and is not playing back), advances
 *      animation_index += 0.3 * fr (wrapping > 8 by -= 8), updates every second entry in self.light[i].color
 *      via the 8-color rainbow switch on fmod(round(animation_index + i), 8) (using llrint, as F_Round does),
 *      then draws each tile (0 .. image_xscale / 2 - 1) with YYGML_draw_sprite_ext and leaves self.i at the end
 *      index. Falls back cleanly if obj_record.play is true or on any unexpected variable kind / array state.
 *
 * 3. Non-surface enemy Other_25 (user event 15) — five identical 17-line handlers sharing one C implementation:
 *      obj_enemy_meele:Other_25 (0x3debe20), obj_enemy_grunt:Other_25 (0x3dbb158),
 *      obj_enemy_machinegun:Other_25 (0x3dd59d4), obj_enemy_sci:Other_25 (0x3e1dfcc),
 *      obj_enemy_shieldcop:Other_25 (0x3e38918):
 *      if (shading)
 *          draw_sprite_ext(sprite_index, animation_index, x, y, dir * width, height, image_angle, image_blend, image_alpha);
 *      else {
 *          if (global.blackout) {
 *              draw_sprite_ext(sprite_index, animation_index, x, y, dir * width, height, image_angle, 0x404040, image_alpha);
 *              draw_sprite_ext(sprite_index, animation_index, x, y, dir * width, height, image_angle, 0x000000, 0.75 * image_alpha);
 *          } else
 *              draw_sprite_ext(sprite_index, animation_index, x, y, dir * width, height, image_angle, 0xffffff, 1);
 *          draw_sprite_recolored(sprite_index, animation_index, x, y, dir * width, height, image_angle, true);
 *      }
 *
 * 4. gml_Script_draw_enemy_icons (0x18f44c8, 10.0 KB, 67 GML lines):
 *      Checks show_icons; short-circuits place_meeting(x, y, obj_canthear) when CObjectGM::m_nTotalInstances for
 *      obj_canthear (0x62) is 0 (exact same check ShouldUseFastCollision does before returning NULL with no side
 *      effects) and skips wobble/prev_icon lookups on idle enemies; otherwise runs place_meeting, updates ear_index
 *      or prev_icon + wobble spring (via Variable_SetValue on icon transitions), reads wobble.x/y directly from the
 *      wobble CInstance, and emits the exact YYGML_draw_sprite_ext calls.
 *
 * Instance variable reads inline YYObjectBase::InternalReadYYVar (0xf214ac) directly.
 * The 7 object events install via gml_replace (0 entry hooks); draw_enemy_icons installs via 1 entry_hook.
 * Built with -ffp-contract=off (loader/exact_sources.cmake) so every double operation rounds identically to the
 * runner.
 *
 * Switches (debugMode required for verify/fault/ab; all read only here):
 *   exp_drawextras0      keeps all 4 originals (off-switch)
 *   exp_drawextrasverify runs native (draws/recolor suppressed and recorded) then original (recorded and submitted)
 *                        after restoring any modified state, comparing every draw call, recolor call, place_meeting
 *                        call, and modified variable bit-for-bit ([DRAWEXTRAS] verify line)
 *   exp_drawextrasfault  negative control (with exp_drawextrasverify): perturbs native output in each target so
 *                        mismatches must appear
 *   exp_drawextrasab     in-run A/B by report window, timing each target per call ([DRAWEXTRAS] line)
 */
#include <vitasdk.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "main.h"
#include "so_util.h"
#include "katana_internal.h"

#define ABI __attribute__((pcs("aapcs")))

typedef int ABI (*bool_fn)(const gml_rvalue *v);
typedef int ABI (*int32_fn)(const gml_rvalue *v);
typedef void ABI (*free_rv_fn)(gml_rvalue *v);
typedef void ABI (*get_value_fn)(const gml_rvalue *target, int var, int index, gml_rvalue *out, int a, int b);
typedef int ABI (*var_set_rv_fn)(const gml_rvalue *target, int var, int index, gml_rvalue *val);
typedef gml_rvalue *ABI (*legacy_fn)(void *self, void *other, gml_rvalue *result, int argc, int funcid, gml_rvalue **argv);
typedef void ABI (*draw_ext_fn)(void *self, int sprite, float subimg, float x, float y, float xscale, float yscale,
	float rot, int col, float alpha);
typedef gml_rvalue *ABI (*script_fn)(void *self, void *other, gml_rvalue *result, int argc, gml_rvalue **argv);

#define ARRAY_NONE ((int)0x80000000)
#define KIND(v) ((v)->kind & 0xffffffu)
#define REFCOUNTED(k) ((1u << ((k) & 31u)) & 0x46u)

#define OBJ_RECORD 0x352
#define OBJ_CANTHEAR 0x62
#define SPR_OSC_LEFT 0x753
#define SPR_OSC_MID 0x754
#define SPR_OSC_RIGHT 0x755
#define SPR_CANTHEAR 0xee
#define SPR_EXCLAIM 0x250
#define SPR_FOLLOW 0x251
#define SPR_QUESTION 0x252

#define MAX_TUNNEL_LIGHTS 512
#define MAX_LOG_DRAWS 512
#define MAX_LOG_MEETS 8
#define N_ENEMY_SIBLINGS 5

static const char *const enemy_names[N_ENEMY_SIBLINGS] = {
	"gml_Object_obj_enemy_meele_Other_25",
	"gml_Object_obj_enemy_grunt_Other_25",
	"gml_Object_obj_enemy_machinegun_Other_25",
	"gml_Object_obj_enemy_sci_Other_25",
	"gml_Object_obj_enemy_shieldcop_Other_25",
};

enum {
	V_I, V_FR, V_PLAY, V_PFRAME, V_PLAYBACK_FRAME, V_ANIM_INDEX, V_LIGHT, V_COLOR,
	V_BLACKOUT, V_SHADING, V_DIR, V_WIDTH, V_HEIGHT,
	V_SHOW_ICONS, V_FOLLOWING_PLAYER, V_ACTIVE, V_EXCLAIM_OVERRIDE, V_ALERT_TIMER,
	V_PREV_ICON, V_WOBBLE, V_EAR_INDEX, V_X, V_Y, V_HSPEED, V_VSPEED,
	NVARS
};
static const char *const var_names[NVARS] = {
	"g_VAR_i", "g_VAR_fr", "g_VAR_play", "g_VAR_pframe", "g_VAR_playback_frame",
	"g_VAR_animation_index", "g_VAR_light", "g_VAR_color",
	"g_VAR_blackout", "g_VAR_shading", "g_VAR_dir", "g_VAR_width", "g_VAR_height",
	"g_VAR_show_icons", "g_VAR_following_player", "g_VAR_active", "g_VAR_exclaim_override",
	"g_VAR_alert_timer", "g_VAR_prev_icon", "g_VAR_wobble", "g_VAR_ear_index",
	"g_VAR_x", "g_VAR_y", "g_VAR_hspeed", "g_VAR_vspeed",
};
static const int *vars[NVARS];
static inline int id_of(int v) { return vars[v][1]; }

static const int *fn_instance_exists, *fn_place_meeting;
static const double *epsilon;
static const uint32_t *id_hash; // CInstance::ms_ID2Instance
static void **object_hash_ptr;  // g_ObjectHash
static void *canthear_obj;      // CObjectGM* for obj_canthear (0x62), resolved in late install
static uint8_t *instance_not_found;
static const uint8_t *managed_objects;
static const gml_rvalue *const_true;

static bool_fn yy_bool;
static int32_fn yy_int32;
static free_rv_fn yy_free;
static get_value_fn get_value;
static var_set_rv_fn var_set_rv;
static legacy_fn legacy;
static draw_ext_fn draw_ext;
static script_fn draw_recolored;

static event_func orig_osc, orig_tunnel, orig_enemy[N_ENEMY_SIBLINGS];
static script_fn orig_icons;

static int dx_installed, dx_verify, dx_fault, dx_ab, dx_ab_off;

// Counters per report window (reset on report) and totals for verify
static unsigned c_osc_nat, c_osc_fb, c_osc_orig;
static unsigned c_tun_nat, c_tun_fb, c_tun_orig;
static unsigned c_enm_nat, c_enm_fb, c_enm_orig;
static unsigned c_ico_nat, c_ico_fb, c_ico_orig;
static uint32_t us_osc, us_tun, us_enm, us_ico;

static unsigned v_osc_ok, v_osc_bad, v_tun_ok, v_tun_bad, v_enm_ok, v_enm_bad, v_ico_ok, v_ico_bad;
static unsigned v_osc_draws, v_tun_draws, v_enm_draws, v_enm_recol, v_ico_draws, v_ico_sk;
static unsigned v_mismatch_logged;

// ---------------------------------------------------------------------------------------------------------------
// Helpers

static inline int finite_real(const gml_rvalue *v) {
	return v && KIND(v) == 0 && isfinite(v->val);
}

static inline int truth_kind(const gml_rvalue *v) {
	if (!v)
		return 0;
	unsigned k = KIND(v);
	return k == 0 || k == 7 || k == 10 || k == 13;
}

// Exact inline of BOOL_RValue (0xec9c5c) for truth_kind values.
static inline int fast_bool(const gml_rvalue *v) {
	unsigned k = KIND(v);
	if (k == 0 || k == 13)
		return v->val > 0.5;
	if (k == 7) {
		int32_t i;
		memcpy(&i, &v->val, 4);
		return i > 0;
	}
	return yy_bool(v);
}

// YYCompareVal for two finite reals (exact match to runner's epsilon comparison)
static inline int cmp_real(double a, double b) {
	double d = a - b;
	if (fabs(d) <= *epsilon)
		return 0;
	return d < 0.0 ? -1 : 1;
}

static inline gml_rvalue real_rv(double d) {
	gml_rvalue v = { d, 0, 0 };
	return v;
}

static inline gml_rvalue obj_ref(int obj) {
	gml_rvalue v;
	uint32_t w[4] = { (uint32_t)obj, 0x1000000u, 0, 15u };
	memcpy(&v, w, sizeof(v));
	return v;
}

static inline gml_rvalue spr_ref(int spr) {
	gml_rvalue v;
	uint32_t w[4] = { (uint32_t)spr, 0x1000001u, 0, 15u };
	memcpy(&v, w, sizeof(v));
	return v;
}

// Exact inline of YYObjectBase::InternalReadYYVar (0xf214ac) for CInstances (m_yyvars == NULL).
static inline gml_rvalue *read_inst_var(void *obj, int slot) {
	void *flat;
	memcpy(&flat, (char *)obj + 4, sizeof(flat));
	if (flat)
		return NULL;
	void *map;
	memcpy(&map, (char *)obj + 0x24, sizeof(map));
	if (!map)
		return NULL;
	uint32_t key = (uint32_t)(slot + 1) & 0x7fffffffu;
	uint32_t size = *(const uint32_t *)map;
	uint32_t mask = *(const uint32_t *)((const char *)map + 8);
	const uint32_t *entries;
	memcpy(&entries, (const char *)map + 0x10, sizeof(entries));
	uint32_t idx = key & mask;
	for (uint32_t dist = 0; ; dist++) {
		const uint32_t *e = entries + idx * 3;
		uint32_t ek = e[2];
		if (ek == key) {
			gml_rvalue *rv;
			memcpy(&rv, e, sizeof(rv));
			return rv;
		}
		if (!ek)
			return NULL;
		uint32_t edist = (size - (ek & mask) + idx) & mask;
		if ((int32_t)dist > (int32_t)edist)
			return NULL;
		idx = (idx + 1) & mask;
	}
}

static void *lookup_object_by_id(int obj_id) {
	if (!object_hash_ptr || !*object_hash_ptr)
		return NULL;
	const uint32_t *ht = (const uint32_t *)*object_hash_ptr;
	const uint32_t *buckets;
	memcpy(&buckets, ht, sizeof(buckets));
	if (!buckets)
		return NULL;
	uint32_t mask = ht[1];
	uintptr_t node = buckets[(mask & (uint32_t)obj_id) * 2];
	for (unsigned trips = 0; node && trips < 4096; trips++) {
		if (*(int *)(node + 8) == obj_id)
			return *(void **)(node + 0xc);
		node = *(uintptr_t *)(node + 4);
	}
	return NULL;
}

// True when Command_InstancePlace(self, x, y, OBJ_CANTHEAR) is guaranteed to return NULL immediately with zero side
// effects via ShouldUseFastCollision returning -1 (CObjectGM::m_nTotalInstances at +0x4c == 0, non-managed).
static inline int canthear_is_empty(void) {
	if (!canthear_obj) {
		canthear_obj = lookup_object_by_id(OBJ_CANTHEAR);
		if (!canthear_obj)
			return 0;
	}
	if (*managed_objects && (*(const uint32_t *)((const char *)canthear_obj + 0x50) & 0x80u))
		return 0;
	return *(const int *)((const char *)canthear_obj + 0x4c) == 0;
}

// Lookup in CInstance::ms_ID2Instance without checking active flags (caller inspects flags).
static void *lookup_id_raw(int id) {
	const uint32_t *buckets;
	memcpy(&buckets, id_hash, sizeof(buckets));
	if (!buckets)
		return NULL;
	uint32_t mask = id_hash[1];
	uintptr_t node = buckets[(mask & (uint32_t)id) * 2];
	for (unsigned trips = 0; node && trips < 4096; trips++) {
		if (*(int *)(node + 8) == id)
			return *(void **)(node + 0xc);
		node = *(uintptr_t *)(node + 4);
	}
	return NULL;
}

// Resolve an instance RValue (kind 6 pointer or instance id > 99999).
// Returns 1 if resolved to an active CInstance (flags & 0x100001 == 0), -1 if found by id with flags & 0x100001 != 0,
// 0 if not resolvable / error / non-CInstance.
static int resolve_instance(const gml_rvalue *rv, void **out_inst, int *out_by_id) {
	unsigned k = KIND(rv);
	if (k == 6) {
		void *p = NULL;
		memcpy(&p, &rv->val, sizeof(p));
		if (!p || *(uint32_t *)((char *)p + 0x50) != 1)
			return 0;
		*out_inst = p;
		*out_by_id = 0;
		return 1;
	}
	if (k <= 15 && ((1u << k) & 0xa481u)) {
		int id = yy_int32(rv);
		if (id <= 99999)
			return 0;
		void *p = lookup_id_raw(id);
		if (!p)
			return 0;
		if (*(uint32_t *)((char *)p + 0x7c) & 0x100001u)
			return -1;
		if (*(uint32_t *)((char *)p + 0x50) != 1)
			return 0;
		*out_inst = p;
		*out_by_id = 1;
		return 1;
	}
	return 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Verify infrastructure (only hooked/active when exp_drawextrasverify is set in debugMode)

typedef struct {
	void *self;
	int sprite;
	float f[6];
	int col;
	float alpha;
} draw_rec;

typedef struct {
	int argc;
	gml_rvalue args[8];
} recol_rec;

typedef struct {
	gml_rvalue args[3];
	int res;
} meet_rec;

typedef struct {
	draw_rec draws[MAX_LOG_DRAWS];
	recol_rec recols[2];
	meet_rec meets[MAX_LOG_MEETS];
	int ndraw, nrecol, nmeet, overflow;
} call_log;

static call_log vlogs[2], *cur_log;
static int suppress_draw, suppress_recol, in_recolored;
static draw_ext_fn orig_draw_ext_hook;
static script_fn orig_recolored_hook;
static runner_function *rf_place_meeting;
static builtin_fn real_place_meeting;

static void ABI rec_draw_ext(void *self, int sprite, float subimg, float x, float y, float xs, float ys, float rot,
	int col, float alpha) {
	if (cur_log && !in_recolored) {
		if (cur_log->ndraw < MAX_LOG_DRAWS) {
			draw_rec *d = &cur_log->draws[cur_log->ndraw++];
			d->self = self;
			d->sprite = sprite;
			d->f[0] = subimg; d->f[1] = x; d->f[2] = y; d->f[3] = xs; d->f[4] = ys; d->f[5] = rot;
			d->col = col;
			d->alpha = alpha;
		} else {
			cur_log->overflow = 1;
		}
		if (suppress_draw)
			return;
	}
	orig_draw_ext_hook(self, sprite, subimg, x, y, xs, ys, rot, col, alpha);
}

static gml_rvalue *ABI rec_recolored(void *self, void *other, gml_rvalue *result, int argc, gml_rvalue **argv) {
	if (cur_log) {
		if (cur_log->nrecol < 2) {
			recol_rec *r = &cur_log->recols[cur_log->nrecol++];
			r->argc = argc;
			memset(r->args, 0, sizeof(r->args));
			for (int i = 0; i < argc && i < 8; i++)
				r->args[i] = *argv[i];
		} else {
			cur_log->overflow = 1;
		}
		if (suppress_recol) {
			result->val = 0.0;
			result->flags = 0;
			result->kind = 5;
			return result;
		}
	}
	in_recolored++;
	gml_rvalue *ret = orig_recolored_hook(self, other, result, argc, argv);
	in_recolored--;
	return ret;
}

static void rec_place_meeting(gml_rvalue *result, void *self, void *other, int argc, gml_rvalue *args) {
	real_place_meeting(result, self, other, argc, args);
	if (cur_log && argc == 3) {
		if (cur_log->nmeet < MAX_LOG_MEETS) {
			meet_rec *m = &cur_log->meets[cur_log->nmeet++];
			memcpy(m->args, args, sizeof(m->args));
			m->res = yy_bool(result);
		} else {
			cur_log->overflow = 1;
		}
	}
}

static inline int same_rv(const gml_rvalue *a, const gml_rvalue *b) {
	return !memcmp(&a->val, &b->val, 8) && KIND(a) == KIND(b);
}

static int compare_draws(const char *tag, const call_log *a, const call_log *b) {
	int bad = 0;
	if (a->overflow || b->overflow || a->ndraw != b->ndraw) {
		if (v_mismatch_logged++ < 20)
			debugPrintf("[DRAWEXTRAS] %s verify: draw count nat=%d orig=%d (ovf %d/%d)\n",
				tag, a->ndraw, b->ndraw, a->overflow, b->overflow);
		return 1;
	}
	for (int i = 0; i < a->ndraw; i++) {
		if (memcmp(&a->draws[i], &b->draws[i], sizeof(draw_rec))) {
			if (v_mismatch_logged++ < 20)
				debugPrintf("[DRAWEXTRAS] %s verify: draw[%d] spr %d/%d sub %g/%g xy (%g,%g)/(%g,%g) sc (%g,%g)/(%g,%g) col %x/%x a %g/%g\n",
					tag, i, a->draws[i].sprite, b->draws[i].sprite,
					a->draws[i].f[0], b->draws[i].f[0],
					a->draws[i].f[1], a->draws[i].f[2], b->draws[i].f[1], b->draws[i].f[2],
					a->draws[i].f[3], a->draws[i].f[4], b->draws[i].f[3], b->draws[i].f[4],
					a->draws[i].col, b->draws[i].col, a->draws[i].alpha, b->draws[i].alpha);
			bad++;
		}
	}
	return bad;
}

static void reset_log(call_log *l) {
	l->ndraw = 0;
	l->nrecol = 0;
	l->nmeet = 0;
	l->overflow = 0;
}

// ---------------------------------------------------------------------------------------------------------------
// 1. obj_spaceoscillator:Draw_0

static int native_osc(void *self) {
	if (!self || *(uint32_t *)((char *)self + 0x50) != 1)
		return 0;
	void *skel;
	memcpy(&skel, (char *)self + 0x70, sizeof(skel));
	if (skel)
		return 0;
	gml_rvalue *vi = read_inst_var(self, id_of(V_I));
	if (!vi || REFCOUNTED(vi->kind))
		return 0;
	float img, fx, fy, xs;
	memcpy(&img, (char *)self + 0x98, 4);
	memcpy(&fx, (char *)self + 0xb8, 4);
	memcpy(&fy, (char *)self + 0xbc, 4);
	memcpy(&xs, (char *)self + 0xa4, 4);
	if (!isfinite(img) || !isfinite(fx) || !isfinite(fy) || !isfinite(xs))
		return 0;
	gml_rvalue half = real_rv((double)xs / 2.0);
	int count = yy_int32(&half);
	if (count < 0 || count > 500)
		return 0;

	draw_ext(self, SPR_OSC_LEFT, img, fx, fy, 2.0f, 2.0f, 0.0f, 0xffffff, 1.0f);
	double dx = (double)fx;
	for (int k = 0; k < count; k++) {
		float ox = (float)(dx + 32.0 * (double)k);
		draw_ext(self, SPR_OSC_MID, img, ox, fy, 2.0f, 2.0f, 0.0f, 0xffffff, 1.0f);
	}
	double end_i = (double)count;
	float rx = (float)(dx + 32.0 * end_i);
	if (dx_fault)
		rx += 0.5f;
	draw_ext(self, SPR_OSC_RIGHT, img, rx, fy, 2.0f, 2.0f, 0.0f, 0xffffff, 1.0f);
	vi->val = end_i;
	vi->kind = 0;
	return 1;
}

static void osc_draw_inner(void *self, void *other) {
	if (dx_ab_off) {
		c_osc_orig++;
		orig_osc(self, other);
		return;
	}
	if (!dx_verify || !orig_draw_ext_hook) {
		if (native_osc(self))
			c_osc_nat++;
		else {
			c_osc_fb++;
			orig_osc(self, other);
		}
		return;
	}
	gml_rvalue *vi = (self && *(uint32_t *)((char *)self + 0x50) == 1) ? read_inst_var(self, id_of(V_I)) : NULL;
	if (!vi || REFCOUNTED(vi->kind)) {
		c_osc_fb++;
		orig_osc(self, other);
		return;
	}
	gml_rvalue pre_i = *vi;
	reset_log(&vlogs[0]);
	reset_log(&vlogs[1]);
	cur_log = &vlogs[0];
	suppress_draw = 1;
	int ok = native_osc(self);
	suppress_draw = 0;
	cur_log = NULL;
	if (!ok) {
		c_osc_fb++;
		orig_osc(self, other);
		return;
	}
	c_osc_nat++;
	gml_rvalue post_nat_i = *vi;
	*vi = pre_i;
	cur_log = &vlogs[1];
	orig_osc(self, other);
	cur_log = NULL;
	int bad = compare_draws("osc", &vlogs[0], &vlogs[1]);
	if (!same_rv(&post_nat_i, vi)) {
		if (v_mismatch_logged++ < 20)
			debugPrintf("[DRAWEXTRAS] osc verify: i nat %.17g/%x orig %.17g/%x\n",
				post_nat_i.val, post_nat_i.kind, vi->val, vi->kind);
		bad++;
	}
	if (bad)
		v_osc_bad++;
	else
		v_osc_ok++;
	v_osc_draws += (unsigned)vlogs[0].ndraw;
}

static void osc_draw_wrapper(void *self, void *other) {
	if (!dx_ab) {
		osc_draw_inner(self, other);
		return;
	}
	uint32_t t0 = sceKernelGetProcessTimeLow();
	osc_draw_inner(self, other);
	us_osc += sceKernelGetProcessTimeLow() - t0;
}

// ---------------------------------------------------------------------------------------------------------------
// 2. obj_lighttunnel:Draw_0

static const double tunnel_colors[9] = {
	65280.0,    // 0: 0x00ff00 (c_lime)
	65535.0,    // 1: 0x00ffff (c_yellow)
	4235519.0,  // 2: 0x40a0ff (c_orange)
	255.0,      // 3: 0x0000ff (c_red)
	255.0,      // 4: 0x0000ff (c_red)
	8388736.0,  // 5: 0x800080 (c_purple)
	16711680.0, // 6: 0xff0000 (c_blue)
	16776960.0, // 7: 0xffff00 (c_aqua)
	65280.0,    // 8: 0x00ff00 (c_lime)
};

typedef struct {
	gml_rvalue *vfr, *vpframe, *vanim, *vi;
	gml_rvalue *light_slots[MAX_TUNNEL_LIGHTS];
	double light_colors[MAX_TUNNEL_LIGHTS];
	int n_lights;
	int has_record;
	gml_rvalue gfr_val, pbf_val;
	double new_anim, half_xscale;
	int32_t spr;
	float fx, fy;
} tunnel_plan;

static int plan_tunnel(void *self, void *other, tunnel_plan *p) {
	if (!self || *(uint32_t *)((char *)self + 0x50) != 1)
		return 0;
	if (!*global_obj_ptr || id_of(V_COLOR) <= 9999 || *epsilon >= 0.5)
		return 0;
	int fie = fn_instance_exists[1];
	if (fie < 0)
		return 0;
	gml_rvalue *gfr = gml_vget(*global_obj_ptr, id_of(V_FR));
	if (!finite_real(gfr))
		return 0;

	gml_rvalue *vfr = read_inst_var(self, id_of(V_FR));
	gml_rvalue *vanim = read_inst_var(self, id_of(V_ANIM_INDEX));
	gml_rvalue *vi = read_inst_var(self, id_of(V_I));
	gml_rvalue *vlight = read_inst_var(self, id_of(V_LIGHT));
	if (!vfr || REFCOUNTED(vfr->kind) || !finite_real(vanim) || !vi || REFCOUNTED(vi->kind) ||
		!vlight || KIND(vlight) != 2)
		return 0;

	// instance_exists(obj_record)
	gml_rvalue rec_ref = obj_ref(OBJ_RECORD), res = { 0.0, 0, 5 };
	gml_rvalue *argv1[1] = { &rec_ref };
	int has_rec = yy_bool(legacy(self, other, &res, 1, fie, argv1));
	if (REFCOUNTED(res.kind))
		yy_free(&res);

	gml_rvalue *vpframe = NULL;
	gml_rvalue pbf = { 0.0, 0, 5 };
	if (has_rec) {
		gml_rvalue play_rv = { 0.0, 0, 5 };
		get_value(&rec_ref, id_of(V_PLAY), ARRAY_NONE, &play_rv, 0, 0);
		int is_play = yy_bool(&play_rv);
		if (REFCOUNTED(play_rv.kind))
			yy_free(&play_rv);
		if (is_play)
			return 0; // replay playback mode: fallback to original
		vpframe = read_inst_var(self, id_of(V_PFRAME));
		if (!vpframe || REFCOUNTED(vpframe->kind))
			return 0;
		get_value(&rec_ref, id_of(V_PLAYBACK_FRAME), ARRAY_NONE, &pbf, 0, 0);
		if (REFCOUNTED(pbf.kind)) {
			yy_free(&pbf);
			return 0;
		}
	}

	int32_t spr;
	float fx, fy, xs;
	memcpy(&spr, (char *)self + 0x88, 4);
	memcpy(&fx, (char *)self + 0xb8, 4);
	memcpy(&fy, (char *)self + 0xbc, 4);
	memcpy(&xs, (char *)self + 0xa4, 4);
	if (!isfinite(fx) || !isfinite(fy) || !isfinite(xs))
		return 0;
	double half = (double)xs / 2.0;
	if (half < -1.0 || half > 1000.0)
		return 0;

	double new_anim = vanim->val + (0.3 * gfr->val);
	if (cmp_real(new_anim, 8.0) >= 1)
		new_anim -= 8.0;
	if (!isfinite(new_anim) || fabs(new_anim) > 1e12)
		return 0;

	uint8_t *arr = NULL;
	memcpy(&arr, &vlight->val, sizeof(arr));
	if (!arr)
		return 0;
	int len;
	gml_rvalue *elems = NULL;
	memcpy(&len, arr + 0x1c, 4);
	memcpy(&elems, arr + 4, sizeof(elems));

	int n_lights = 0;
	int col_id = id_of(V_COLOR);
	for (int k = 0; cmp_real((double)k, half) < 0; k += 2) {
		double rounded = (double)llrint(new_anim + (double)k);
		double m = fmod(rounded, 8.0);
		int case_idx = -1;
		if (m == 0.0)
			case_idx = 0;
		else if (m >= 1.0 && m <= 8.0 && m == floor(m))
			case_idx = (int)m;
		if (case_idx < 0)
			continue; // no case matches in original switch
		if (k >= len || !elems || n_lights >= MAX_TUNNEL_LIGHTS)
			return 0;
		void *linst = NULL;
		int by_id = 0;
		int r = resolve_instance(&elems[k], &linst, &by_id);
		if (r == 0)
			return 0;
		if (r < 0) {
			// Found by id with flags & 0x100001 != 0: Variable_SetValue is a silent no-op
			p->light_slots[n_lights] = NULL;
			p->light_colors[n_lights] = 0.0;
			n_lights++;
			continue;
		}
		if (*managed_objects) {
			void *obj_def;
			memcpy(&obj_def, (char *)linst + 0x68, sizeof(obj_def));
			if (obj_def && (*(uint8_t *)((char *)obj_def + 0x50) & 0x80u))
				return 0;
		}
		gml_rvalue *cslot = read_inst_var(linst, col_id);
		if (!cslot || REFCOUNTED(cslot->kind))
			return 0;
		p->light_slots[n_lights] = cslot;
		p->light_colors[n_lights] = tunnel_colors[case_idx];
		n_lights++;
	}

	p->vfr = vfr;
	p->vpframe = vpframe;
	p->vanim = vanim;
	p->vi = vi;
	p->n_lights = n_lights;
	p->has_record = has_rec;
	p->gfr_val = *gfr;
	p->pbf_val = pbf;
	p->new_anim = new_anim;
	p->half_xscale = half;
	p->spr = spr;
	p->fx = fx;
	p->fy = fy;
	return 1;
}

static void exec_tunnel(void *self, const tunnel_plan *p) {
	*p->vfr = p->gfr_val;
	if (p->has_record)
		*p->vpframe = p->pbf_val;
	p->vanim->val = p->new_anim;
	for (int j = 0; j < p->n_lights; j++) {
		if (p->light_slots[j]) {
			p->light_slots[j]->val = p->light_colors[j];
			p->light_slots[j]->kind = 0;
		}
	}
	double dx = (double)p->fx;
	int k = 0;
	while (cmp_real((double)k, p->half_xscale) < 0) {
		float sub = (float)(p->new_anim + (double)k);
		float px = (float)(dx + (double)k * 32.0);
		if (dx_fault && k == 0)
			px += 0.5f;
		draw_ext(self, p->spr, sub, px, p->fy, 2.0f, 2.0f, 0.0f, 0xffffff, 1.0f);
		k++;
	}
	p->vi->val = (double)k;
	p->vi->kind = 0;
}

static tunnel_plan tun_plan_buf;
static gml_rvalue tun_pre_colors[MAX_TUNNEL_LIGHTS], tun_post_colors[MAX_TUNNEL_LIGHTS];

static void tunnel_draw_inner(void *self, void *other) {
	if (dx_ab_off) {
		c_tun_orig++;
		orig_tunnel(self, other);
		return;
	}
	tunnel_plan *p = &tun_plan_buf;
	if (!plan_tunnel(self, other, p)) {
		c_tun_fb++;
		orig_tunnel(self, other);
		return;
	}
	if (!dx_verify || !orig_draw_ext_hook) {
		exec_tunnel(self, p);
		c_tun_nat++;
		return;
	}
	// Verify: snapshot state, run native (suppressed), save post-native, restore, run original, compare
	gml_rvalue pre_fr = *p->vfr, pre_anim = *p->vanim, pre_i = *p->vi;
	gml_rvalue pre_pframe = p->has_record ? *p->vpframe : (gml_rvalue){ 0.0, 0, 5 };
	for (int j = 0; j < p->n_lights; j++)
		if (p->light_slots[j])
			tun_pre_colors[j] = *p->light_slots[j];

	reset_log(&vlogs[0]);
	reset_log(&vlogs[1]);
	cur_log = &vlogs[0];
	suppress_draw = 1;
	exec_tunnel(self, p);
	suppress_draw = 0;
	cur_log = NULL;
	c_tun_nat++;

	gml_rvalue nat_fr = *p->vfr, nat_anim = *p->vanim, nat_i = *p->vi;
	gml_rvalue nat_pframe = p->has_record ? *p->vpframe : (gml_rvalue){ 0.0, 0, 5 };
	for (int j = 0; j < p->n_lights; j++)
		if (p->light_slots[j])
			tun_post_colors[j] = *p->light_slots[j];

	*p->vfr = pre_fr;
	*p->vanim = pre_anim;
	*p->vi = pre_i;
	if (p->has_record)
		*p->vpframe = pre_pframe;
	for (int j = 0; j < p->n_lights; j++)
		if (p->light_slots[j])
			*p->light_slots[j] = tun_pre_colors[j];

	cur_log = &vlogs[1];
	orig_tunnel(self, other);
	cur_log = NULL;

	int bad = compare_draws("tunnel", &vlogs[0], &vlogs[1]);
	if (!same_rv(&nat_fr, p->vfr) || !same_rv(&nat_anim, p->vanim) || !same_rv(&nat_i, p->vi) ||
		(p->has_record && !same_rv(&nat_pframe, p->vpframe))) {
		if (v_mismatch_logged++ < 20)
			debugPrintf("[DRAWEXTRAS] tunnel verify: vars differ (anim %.17g/%.17g i %.17g/%.17g fr %.17g/%.17g)\n",
				nat_anim.val, p->vanim->val, nat_i.val, p->vi->val, nat_fr.val, p->vfr->val);
		bad++;
	}
	for (int j = 0; j < p->n_lights; j++) {
		if (p->light_slots[j] && !same_rv(&tun_post_colors[j], p->light_slots[j])) {
			if (v_mismatch_logged++ < 20)
				debugPrintf("[DRAWEXTRAS] tunnel verify: light[%d].color nat %.17g/%x orig %.17g/%x\n",
					j * 2, tun_post_colors[j].val, tun_post_colors[j].kind,
					p->light_slots[j]->val, p->light_slots[j]->kind);
			bad++;
		}
	}
	if (bad)
		v_tun_bad++;
	else
		v_tun_ok++;
	v_tun_draws += (unsigned)vlogs[0].ndraw;
}

static void tunnel_draw_wrapper(void *self, void *other) {
	if (!dx_ab) {
		tunnel_draw_inner(self, other);
		return;
	}
	uint32_t t0 = sceKernelGetProcessTimeLow();
	tunnel_draw_inner(self, other);
	us_tun += sceKernelGetProcessTimeLow() - t0;
}

// ---------------------------------------------------------------------------------------------------------------
// 3. obj_enemy_{meele,grunt,machinegun,sci,shieldcop}:Other_25

static int native_enemy_other25(void *self, void *other) {
	if (!self || *(uint32_t *)((char *)self + 0x50) != 1 || !*global_obj_ptr)
		return 0;
	gml_rvalue *vblackout = gml_vget(*global_obj_ptr, id_of(V_BLACKOUT));
	gml_rvalue *vshading = read_inst_var(self, id_of(V_SHADING));
	gml_rvalue *vanim = read_inst_var(self, id_of(V_ANIM_INDEX));
	gml_rvalue *vdir = read_inst_var(self, id_of(V_DIR));
	gml_rvalue *vwidth = read_inst_var(self, id_of(V_WIDTH));
	gml_rvalue *vheight = read_inst_var(self, id_of(V_HEIGHT));
	if (!truth_kind(vblackout) || !truth_kind(vshading) ||
		!finite_real(vanim) || !finite_real(vdir) || !finite_real(vwidth) || !finite_real(vheight))
		return 0;

	int32_t spr;
	float fx, fy, fangle, falpha;
	uint32_t ublend;
	memcpy(&spr, (char *)self + 0x88, 4);
	memcpy(&fangle, (char *)self + 0xac, 4);
	memcpy(&falpha, (char *)self + 0xb0, 4);
	memcpy(&ublend, (char *)self + 0xb4, 4);
	memcpy(&fx, (char *)self + 0xb8, 4);
	memcpy(&fy, (char *)self + 0xbc, 4);
	if (!isfinite(fx) || !isfinite(fy) || !isfinite(fangle) || !isfinite(falpha))
		return 0;

	double xscale_d = vdir->val * vwidth->val;
	float fsub = (float)vanim->val;
	float fxscale = (float)xscale_d;
	float fyscale = (float)vheight->val;

	if (fast_bool(vshading)) {
		float draw_x = dx_fault ? fx + 0.5f : fx;
		draw_ext(self, spr, fsub, draw_x, fy, fxscale, fyscale, fangle, (int)ublend, falpha);
		return 1;
	}

	if (fast_bool(vblackout)) {
		float draw_x = dx_fault ? fx + 0.5f : fx;
		draw_ext(self, spr, fsub, draw_x, fy, fxscale, fyscale, fangle, 0x404040, falpha);
		float a2 = (float)(0.75 * (double)falpha);
		draw_ext(self, spr, fsub, fx, fy, fxscale, fyscale, fangle, 0x000000, a2);
	} else {
		float draw_x = dx_fault ? fx + 0.5f : fx;
		draw_ext(self, spr, fsub, draw_x, fy, fxscale, fyscale, fangle, 0xffffff, 1.0f);
	}

	gml_rvalue args[8];
	args[0] = spr_ref(spr);
	args[1] = *vanim;
	args[2] = real_rv((double)fx);
	args[3] = real_rv((double)fy);
	args[4] = real_rv(xscale_d);
	args[5] = *vheight;
	args[6] = real_rv((double)fangle);
	args[7] = *const_true;
	gml_rvalue *argv[8] = {
		&args[0], &args[1], &args[2], &args[3], &args[4], &args[5], &args[6], &args[7]
	};
	gml_rvalue res = { 0.0, 0, 5 };
	draw_recolored(self, other, &res, 8, argv);
	if (REFCOUNTED(res.kind))
		yy_free(&res);
	return 1;
}

static void enemy_other25_inner(int idx, void *self, void *other) {
	event_func orig = orig_enemy[idx];
	if (dx_ab_off) {
		c_enm_orig++;
		orig(self, other);
		return;
	}
	if (!dx_verify || !orig_draw_ext_hook || !orig_recolored_hook) {
		if (native_enemy_other25(self, other))
			c_enm_nat++;
		else {
			c_enm_fb++;
			orig(self, other);
		}
		return;
	}
	reset_log(&vlogs[0]);
	reset_log(&vlogs[1]);
	cur_log = &vlogs[0];
	suppress_draw = 1;
	suppress_recol = 1;
	int ok = native_enemy_other25(self, other);
	suppress_draw = 0;
	suppress_recol = 0;
	cur_log = NULL;
	if (!ok) {
		c_enm_fb++;
		orig(self, other);
		return;
	}
	c_enm_nat++;
	cur_log = &vlogs[1];
	orig(self, other);
	cur_log = NULL;

	int bad = compare_draws("enemy25", &vlogs[0], &vlogs[1]);
	if (vlogs[0].nrecol != vlogs[1].nrecol) {
		if (v_mismatch_logged++ < 20)
			debugPrintf("[DRAWEXTRAS] enemy25 verify: recolor count nat=%d orig=%d\n",
				vlogs[0].nrecol, vlogs[1].nrecol);
		bad++;
	} else {
		for (int i = 0; i < vlogs[0].nrecol; i++) {
			recol_rec *a = &vlogs[0].recols[i], *b = &vlogs[1].recols[i];
			if (a->argc != b->argc || a->argc != 8) {
				bad++;
			} else {
				for (int j = 0; j < 8; j++) {
					if (!same_rv(&a->args[j], &b->args[j])) {
						if (v_mismatch_logged++ < 20)
							debugPrintf("[DRAWEXTRAS] enemy25 verify: recol[%d] arg[%d] nat %.17g/%x orig %.17g/%x\n",
								i, j, a->args[j].val, a->args[j].kind, b->args[j].val, b->args[j].kind);
						bad++;
					}
				}
			}
		}
	}
	if (bad)
		v_enm_bad++;
	else
		v_enm_ok++;
	v_enm_draws += (unsigned)vlogs[0].ndraw;
	v_enm_recol += (unsigned)vlogs[0].nrecol;
}

static void enemy_other25_entry(int idx, void *self, void *other) {
	if (!dx_ab) {
		enemy_other25_inner(idx, self, other);
		return;
	}
	uint32_t t0 = sceKernelGetProcessTimeLow();
	enemy_other25_inner(idx, self, other);
	us_enm += sceKernelGetProcessTimeLow() - t0;
}

static void enemy_other25_0(void *s, void *o) { enemy_other25_entry(0, s, o); }
static void enemy_other25_1(void *s, void *o) { enemy_other25_entry(1, s, o); }
static void enemy_other25_2(void *s, void *o) { enemy_other25_entry(2, s, o); }
static void enemy_other25_3(void *s, void *o) { enemy_other25_entry(3, s, o); }
static void enemy_other25_4(void *s, void *o) { enemy_other25_entry(4, s, o); }
static const event_func enemy_wrappers[N_ENEMY_SIBLINGS] = {
	enemy_other25_0, enemy_other25_1, enemy_other25_2, enemy_other25_3, enemy_other25_4,
};

// ---------------------------------------------------------------------------------------------------------------
// 4. gml_Script_draw_enemy_icons

static inline void set_wobble_real(const gml_rvalue *vwobble, int var_id, double d) {
	gml_rvalue v = real_rv(d);
	var_set_rv(vwobble, var_id, ARRAY_NONE, &v);
}

static int icons_skipped_pm; // verify: native used canthear_is_empty() fast path

static int native_draw_enemy_icons(void *self, void *other, gml_rvalue *result) {
	if (!self || *(uint32_t *)((char *)self + 0x50) != 1 || !*global_obj_ptr)
		return 0;
	int fpm = fn_place_meeting[1];
	if (fpm < 0)
		return 0;
	gml_rvalue *vshow = read_inst_var(self, id_of(V_SHOW_ICONS));
	if (!truth_kind(vshow))
		return 0;

	if (!fast_bool(vshow)) {
		uint32_t zero = 0;
		memcpy(&result->val, &zero, 4);
		result->kind = 5;
		icons_skipped_pm = 0;
		return 1;
	}

	gml_rvalue *vfollow = read_inst_var(self, id_of(V_FOLLOWING_PLAYER));
	gml_rvalue *vactive = read_inst_var(self, id_of(V_ACTIVE));
	gml_rvalue *vexclaim = read_inst_var(self, id_of(V_EXCLAIM_OVERRIDE));
	gml_rvalue *valert = read_inst_var(self, id_of(V_ALERT_TIMER));
	if (!truth_kind(vfollow) || !truth_kind(vactive) || !truth_kind(vexclaim) || !finite_real(valert))
		return 0;

	float fx, fy;
	memcpy(&fx, (char *)self + 0xb8, 4);
	memcpy(&fy, (char *)self + 0xbc, 4);
	if (!isfinite(fx) || !isfinite(fy))
		return 0;

	int follow = fast_bool(vfollow);
	int active = fast_bool(vactive);
	int exclaim = fast_bool(vexclaim);
	int do_exclaim = (active && !follow) || exclaim;
	int do_alert = (cmp_real(valert->val, 0.0) >= 1) && !active && !follow && !exclaim;
	int empty_canthear = canthear_is_empty();

	// Idle fast path: no obj_canthear in room and no icon active — zero wobble/prev_icon lookups and zero draws!
	if (empty_canthear && !do_exclaim && !follow && !do_alert) {
		icons_skipped_pm = 1;
		uint32_t zero = 0;
		memcpy(&result->val, &zero, 4);
		result->kind = 5;
		return 1;
	}

	// Only resolve prev_icon / wobble when we might draw an icon or test obj_canthear.
	gml_rvalue *vprev = read_inst_var(self, id_of(V_PREV_ICON));
	gml_rvalue *vwobble = read_inst_var(self, id_of(V_WOBBLE));
	if (!finite_real(vprev) || !vwobble)
		return 0;
	void *winst = NULL;
	int w_by_id = 0;
	if (resolve_instance(vwobble, &winst, &w_by_id) != 1)
		return 0;

	int canthear = 0;
	if (empty_canthear) {
		icons_skipped_pm = 1;
	} else {
		icons_skipped_pm = 0;
		gml_rvalue pm_a[3] = { real_rv((double)fx), real_rv((double)fy), obj_ref(OBJ_CANTHEAR) };
		gml_rvalue *pm_argv[3] = { &pm_a[0], &pm_a[1], &pm_a[2] };
		gml_rvalue pm_res = { 0.0, 0, 5 };
		canthear = yy_bool(legacy(self, other, &pm_res, 3, fpm, pm_argv));
		if (REFCOUNTED(pm_res.kind))
			yy_free(&pm_res);
	}

	float dy = (float)((double)fy - 100.0);

	if (canthear && !follow) {
		gml_rvalue *gfr = gml_vget(*global_obj_ptr, id_of(V_FR));
		gml_rvalue *vear = read_inst_var(self, id_of(V_EAR_INDEX));
		if (!finite_real(gfr) || !finite_real(vear))
			return 0;
		vear->val = vear->val + (0.05 * gfr->val);
		float wx, wy;
		memcpy(&wx, (char *)winst + 0xb8, 4);
		memcpy(&wy, (char *)winst + 0xbc, 4);
		if (w_by_id)
			*instance_not_found = 0;
		float draw_x = dx_fault ? fx + 0.5f : fx;
		draw_ext(self, SPR_CANTHEAR, (float)vear->val, draw_x, dy,
			(float)((double)wx * 2.0), (float)((double)wy * 2.0), 0.0f, 0xffffff, 1.0f);
		uint32_t zero = 0;
		memcpy(&result->val, &zero, 4);
		result->kind = 5;
		return 1;
	}

	if (do_exclaim) {
		if (cmp_real(vprev->val, 0.0) != 0) {
			vprev->val = 0.0;
			vprev->kind = 0;
			set_wobble_real(vwobble, id_of(V_X), 1.5);
			set_wobble_real(vwobble, id_of(V_Y), 1.0);
			set_wobble_real(vwobble, id_of(V_HSPEED), 0.0);
			set_wobble_real(vwobble, id_of(V_VSPEED), 0.3);
		}
		float wx, wy;
		memcpy(&wx, (char *)winst + 0xb8, 4);
		memcpy(&wy, (char *)winst + 0xbc, 4);
		if (w_by_id)
			*instance_not_found = 0;
		float sub = (cmp_real((double)wx, 1.0) == 0 && cmp_real((double)wy, 1.0) == 0) ? 1.0f : 0.0f;
		float draw_x = dx_fault ? fx + 0.5f : fx;
		draw_ext(self, SPR_EXCLAIM, sub, draw_x, dy,
			(float)((double)wx * 2.0), (float)((double)wy * 2.0), 0.0f, 0xffffff, 1.0f);
	}

	if (follow) {
		if (cmp_real(vprev->val, 1.0) != 0) {
			vprev->val = 1.0;
			vprev->kind = 0;
			set_wobble_real(vwobble, id_of(V_X), 1.5);
			set_wobble_real(vwobble, id_of(V_VSPEED), 0.3);
		}
		float wx, wy;
		memcpy(&wx, (char *)winst + 0xb8, 4);
		memcpy(&wy, (char *)winst + 0xbc, 4);
		if (w_by_id)
			*instance_not_found = 0;
		float sub = (cmp_real((double)wx, 1.0) == 0 && cmp_real((double)wy, 1.0) == 0) ? 1.0f : 0.0f;
		float draw_x = dx_fault ? fx + 0.5f : fx;
		draw_ext(self, SPR_FOLLOW, sub, draw_x, dy,
			(float)((double)wx * 2.0), (float)((double)wy * 2.0), 0.0f, 0xffffff, 1.0f);
	}

	if (do_alert) {
		if (cmp_real(vprev->val, 2.0) != 0) {
			vprev->val = 2.0;
			vprev->kind = 0;
			set_wobble_real(vwobble, id_of(V_X), 1.5);
			set_wobble_real(vwobble, id_of(V_VSPEED), 0.3);
		}
		float wx, wy;
		memcpy(&wx, (char *)winst + 0xb8, 4);
		memcpy(&wy, (char *)winst + 0xbc, 4);
		if (w_by_id)
			*instance_not_found = 0;
		float sub = (cmp_real((double)wx, 1.0) == 0 && cmp_real((double)wy, 1.0) == 0) ? 1.0f : 0.0f;
		float draw_x = dx_fault ? fx + 0.5f : fx;
		draw_ext(self, SPR_QUESTION, sub, draw_x, dy,
			(float)((double)wx * 2.0), (float)((double)wy * 2.0), 0.0f, 0xffffff, 1.0f);
	}

	uint32_t zero = 0;
	memcpy(&result->val, &zero, 4);
	result->kind = 5;
	return 1;
}

static gml_rvalue *icons_inner(void *self, void *other, gml_rvalue *result, int argc, gml_rvalue **argv) {
	if (dx_ab_off) {
		c_ico_orig++;
		return orig_icons(self, other, result, argc, argv);
	}
	if (!dx_verify || !orig_draw_ext_hook || !rf_place_meeting) {
		if (native_draw_enemy_icons(self, other, result)) {
			c_ico_nat++;
			return result;
		}
		c_ico_fb++;
		return orig_icons(self, other, result, argc, argv);
	}

	// Verify: snapshot prev_icon, ear_index, wobble motion/flags; run native (suppressed), restore, run original
	gml_rvalue *vprev = (self && *(uint32_t *)((char *)self + 0x50) == 1) ? read_inst_var(self, id_of(V_PREV_ICON)) : NULL;
	gml_rvalue *vear = (self && *(uint32_t *)((char *)self + 0x50) == 1) ? read_inst_var(self, id_of(V_EAR_INDEX)) : NULL;
	gml_rvalue *vwobble = (self && *(uint32_t *)((char *)self + 0x50) == 1) ? read_inst_var(self, id_of(V_WOBBLE)) : NULL;
	void *winst = NULL;
	int w_by_id = 0;
	if (!vprev || !vwobble || resolve_instance(vwobble, &winst, &w_by_id) != 1) {
		c_ico_fb++;
		return orig_icons(self, other, result, argc, argv);
	}

	gml_rvalue pre_prev = *vprev;
	gml_rvalue pre_ear = vear ? *vear : (gml_rvalue){ 0.0, 0, 5 };
	uint32_t pre_wflags;
	uint8_t pre_wmotion[0x38];
	memcpy(&pre_wflags, (char *)winst + 0x7c, 4);
	memcpy(pre_wmotion, (char *)winst + 0xb8, sizeof(pre_wmotion));

	reset_log(&vlogs[0]);
	reset_log(&vlogs[1]);
	rf_place_meeting->func = (void *)rec_place_meeting;
	cur_log = &vlogs[0];
	suppress_draw = 1;
	gml_rvalue nat_res = *result;
	int ok = native_draw_enemy_icons(self, other, &nat_res);
	suppress_draw = 0;
	cur_log = NULL;
	if (!ok) {
		rf_place_meeting->func = (void *)real_place_meeting;
		c_ico_fb++;
		return orig_icons(self, other, result, argc, argv);
	}
	c_ico_nat++;

	gml_rvalue nat_prev = *vprev;
	gml_rvalue nat_ear = vear ? *vear : (gml_rvalue){ 0.0, 0, 5 };
	uint32_t nat_wflags;
	uint8_t nat_wmotion[0x38];
	memcpy(&nat_wflags, (char *)winst + 0x7c, 4);
	memcpy(nat_wmotion, (char *)winst + 0xb8, sizeof(nat_wmotion));

	*vprev = pre_prev;
	if (vear)
		*vear = pre_ear;
	memcpy((char *)winst + 0x7c, &pre_wflags, 4);
	memcpy((char *)winst + 0xb8, pre_wmotion, sizeof(pre_wmotion));

	cur_log = &vlogs[1];
	gml_rvalue *ret = orig_icons(self, other, result, argc, argv);
	cur_log = NULL;
	rf_place_meeting->func = (void *)real_place_meeting;

	int bad = compare_draws("icons", &vlogs[0], &vlogs[1]);
	if (icons_skipped_pm) {
		v_ico_sk++;
		// Native skipped place_meeting because obj_canthear has 0 instances; confirm original returned false!
		if (vlogs[1].nmeet != 1 || vlogs[1].meets[0].res != 0) {
			if (v_mismatch_logged++ < 20)
				debugPrintf("[DRAWEXTRAS] icons verify: skipped pm but orig nmeet=%d res=%d\n",
					vlogs[1].nmeet, vlogs[1].nmeet ? vlogs[1].meets[0].res : -1);
			bad++;
		}
	} else if (vlogs[0].nmeet != vlogs[1].nmeet) {
		if (v_mismatch_logged++ < 20)
			debugPrintf("[DRAWEXTRAS] icons verify: place_meeting count nat=%d orig=%d\n",
				vlogs[0].nmeet, vlogs[1].nmeet);
		bad++;
	} else {
		for (int i = 0; i < vlogs[0].nmeet; i++) {
			meet_rec *a = &vlogs[0].meets[i], *b = &vlogs[1].meets[i];
			if (a->res != b->res || !same_rv(&a->args[0], &b->args[0]) ||
				!same_rv(&a->args[1], &b->args[1]) || !same_rv(&a->args[2], &b->args[2])) {
				if (v_mismatch_logged++ < 20)
					debugPrintf("[DRAWEXTRAS] icons verify: place_meeting[%d] differs (res %d/%d)\n",
						i, a->res, b->res);
				bad++;
			}
		}
	}
	uint32_t orig_wflags;
	uint8_t orig_wmotion[0x38];
	memcpy(&orig_wflags, (char *)winst + 0x7c, 4);
	memcpy(orig_wmotion, (char *)winst + 0xb8, sizeof(orig_wmotion));
	if (!same_rv(&nat_prev, vprev) || (vear && !same_rv(&nat_ear, vear)) ||
		nat_wflags != orig_wflags || memcmp(nat_wmotion, orig_wmotion, sizeof(orig_wmotion)) ||
		KIND(&nat_res) != KIND(result)) {
		if (v_mismatch_logged++ < 20)
			debugPrintf("[DRAWEXTRAS] icons verify: state differs (prev %.17g/%.17g wflags %x/%x)\n",
				nat_prev.val, vprev->val, (unsigned)nat_wflags, (unsigned)orig_wflags);
		bad++;
	}
	if (bad)
		v_ico_bad++;
	else
		v_ico_ok++;
	v_ico_draws += (unsigned)vlogs[0].ndraw;
	return ret;
}

static gml_rvalue *ABI icons_wrapper(void *self, void *other, gml_rvalue *result, int argc, gml_rvalue **argv) {
	if (!dx_ab)
		return icons_inner(self, other, result, argc, argv);
	uint32_t t0 = sceKernelGetProcessTimeLow();
	gml_rvalue *r = icons_inner(self, other, result, argc, argv);
	us_ico += sceKernelGetProcessTimeLow() - t0;
	return r;
}

// ---------------------------------------------------------------------------------------------------------------
// Install, late install, report

void draw_extras_install(gml_func_entry *table) {
	if (exp_flag("drawextras0")) {
		debugPrintf("draw extras natives: disabled (exp_drawextras0)\n");
		return;
	}
	dx_verify = debugMode && exp_flag("drawextrasverify");
	dx_fault = 0;
	dx_ab = debugMode && !dx_verify && exp_flag("drawextrasab");

	for (int i = 0; i < NVARS; i++) {
		vars[i] = (const int *)so_symbol(&yoyoloader_mod, var_names[i]);
		if (!vars[i]) {
			debugPrintf("draw extras natives: NOT installed (missing %s)\n", var_names[i]);
			return;
		}
	}
	fn_instance_exists = (const int *)so_symbol(&yoyoloader_mod, "g_FUNC_instance_exists");
	fn_place_meeting = (const int *)so_symbol(&yoyoloader_mod, "g_FUNC_place_meeting");
	epsilon = (const double *)so_symbol(&yoyoloader_mod, "g_GMLMathEpsilon");
	id_hash = (const uint32_t *)so_symbol(&yoyoloader_mod, "_ZN9CInstance14ms_ID2InstanceE");
	object_hash_ptr = (void **)so_symbol(&yoyoloader_mod, "g_ObjectHash");
	instance_not_found = (uint8_t *)so_symbol(&yoyoloader_mod, "g_fInstanceNotFound");
	managed_objects = (const uint8_t *)so_symbol(&yoyoloader_mod, "g_enableManagedObjects");
	const_true = (const gml_rvalue *)so_symbol(&yoyoloader_mod, "gs_constTrue");

	yy_bool = (bool_fn)so_symbol(&yoyoloader_mod, "_Z11BOOL_RValuePK6RValue");
	yy_int32 = (int32_fn)so_symbol(&yoyoloader_mod, "_Z12INT32_RValuePK6RValue");
	yy_free = (free_rv_fn)so_symbol(&yoyoloader_mod, "_Z16FREE_RValue__PreP6RValue");
	get_value = (get_value_fn)so_symbol(&yoyoloader_mod, "_Z23YYGML_Variable_GetValueRK8YYRValueiiP6RValuebb");
	var_set_rv = (var_set_rv_fn)so_symbol(&yoyoloader_mod, "_Z17Variable_SetValueRK8YYRValueiiP6RValue");
	legacy = (legacy_fn)so_symbol(&yoyoloader_mod, "_Z24YYGML_CallLegacyFunctionP9CInstanceS0_R8YYRValueiiPPS1_");
	uintptr_t draw_ext_addr = so_symbol(&yoyoloader_mod, "_Z21YYGML_draw_sprite_extP9CInstanceiffffffif");
	uintptr_t recolored_addr = so_symbol(&yoyoloader_mod,
		"_Z32gml_Script_draw_sprite_recoloredP9CInstanceS0_R8YYRValueiPPS1_");
	uintptr_t icons_addr = so_symbol(&yoyoloader_mod,
		"_Z27gml_Script_draw_enemy_iconsP9CInstanceS0_R8YYRValueiPPS1_");

	if (!fn_instance_exists || !fn_place_meeting || !epsilon || !id_hash || !instance_not_found ||
		!managed_objects || !const_true || !yy_bool || !yy_int32 || !yy_free ||
		!get_value || !var_set_rv || !legacy || !draw_ext_addr || !recolored_addr || !icons_addr) {
		debugPrintf("draw extras natives: NOT installed (missing runner symbol)\n");
		return;
	}
	draw_ext = (draw_ext_fn)draw_ext_addr;
	draw_recolored = (script_fn)recolored_addr;

	orig_osc = gml_replace(table, "gml_Object_obj_spaceoscillator_Draw_0", osc_draw_wrapper);
	orig_tunnel = gml_replace(table, "gml_Object_obj_lighttunnel_Draw_0", tunnel_draw_wrapper);
	int enemy_ok = 0;
	for (int i = 0; i < N_ENEMY_SIBLINGS; i++) {
		orig_enemy[i] = gml_replace(table, enemy_names[i], enemy_wrappers[i]);
		if (orig_enemy[i])
			enemy_ok++;
	}
	orig_icons = (script_fn)entry_hook(icons_addr, icons_wrapper);

	if (!orig_osc || !orig_tunnel || enemy_ok != N_ENEMY_SIBLINGS || !orig_icons) {
		debugPrintf("draw extras natives: NOT installed (osc=%d tun=%d enm=%d/%d ico=%d)\n",
			!!orig_osc, !!orig_tunnel, enemy_ok, N_ENEMY_SIBLINGS, !!orig_icons);
		return;
	}

	if (dx_verify) {
		uint32_t w_ext = *(const uint32_t *)draw_ext_addr;
		uint32_t w_rec = *(const uint32_t *)recolored_addr;
		int ext_hooked = (w_ext == 0xe51ff004u || (w_ext & 0xff000000u) == 0xea000000u);
		int rec_hooked = (w_rec == 0xe51ff004u || (w_rec & 0xff000000u) == 0xea000000u);
		if (exp_flag("drawctrlverify") || exp_flag("hzlaserdrawverify") || ext_hooked || rec_hooked) {
			debugPrintf("[DRAWEXTRAS] verify disabled (conflicting verify hook: ext=%d recol=%d)\n",
				ext_hooked, rec_hooked);
			dx_verify = 0;
			dx_fault = 0;
		} else {
			orig_draw_ext_hook = (draw_ext_fn)entry_hook(draw_ext_addr, rec_draw_ext);
			orig_recolored_hook = orig_draw_ext_hook ?
				(script_fn)entry_hook(recolored_addr, rec_recolored) : NULL;
			if (!orig_draw_ext_hook || !orig_recolored_hook) {
				debugPrintf("[DRAWEXTRAS] verify hooks NOT installed (draw=%d recol=%d)\n",
					!!orig_draw_ext_hook, !!orig_recolored_hook);
				dx_verify = 0;
				dx_fault = 0;
			} else {
				dx_fault = exp_flag("drawextrasfault");
			}
		}
	}

	dx_installed = 1;
	debugPrintf("draw extras natives: installed (7 events, 1 script%s%s%s)\n",
		dx_verify ? ", verify" : "", dx_fault ? "+fault" : "", dx_ab ? ", A/B" : "");
}

void draw_extras_late_install(void) {
	if (!dx_installed)
		return;
	canthear_obj = lookup_object_by_id(OBJ_CANTHEAR);
	if (!dx_verify)
		return;
	runner_function **functions = (runner_function **)so_symbol(&yoyoloader_mod, "the_functions");
	int *count = (int *)so_symbol(&yoyoloader_mod, "the_numb");
	if (!functions || !*functions || !count)
		return;
	for (int i = 0; i < *count; i++) {
		runner_function *f = &(*functions)[i];
		if (f->name && !strcmp(f->name, "place_meeting")) {
			rf_place_meeting = f;
			real_place_meeting = (builtin_fn)f->func;
			break;
		}
	}
}

void draw_extras_report(int frames) {
	if (!dx_installed || !debugMode || frames <= 0)
		return;
	unsigned total_calls = c_osc_nat + c_osc_fb + c_tun_nat + c_tun_fb +
		c_enm_nat + c_enm_fb + c_ico_nat + c_ico_fb;
	if (dx_ab) {
		float f = (float)frames;
		float m_osc = us_osc / (1000.0f * f);
		float m_tun = us_tun / (1000.0f * f);
		float m_enm = us_enm / (1000.0f * f);
		float m_ico = us_ico / (1000.0f * f);
		debugPrintf("[DRAWEXTRAS] A/B=%s osc=%.3fms tun=%.3fms enm=%.3fms ico=%.3fms tot=%.3fms "
			"(calls/f: osc=%.1f tun=%.1f enm=%.1f ico=%.1f fb=%u/%u/%u/%u)\n",
			dx_ab_off ? "ORIG" : "NATIVE", m_osc, m_tun, m_enm, m_ico, m_osc + m_tun + m_enm + m_ico,
			(c_osc_nat + c_osc_fb + c_osc_orig) / f, (c_tun_nat + c_tun_fb + c_tun_orig) / f,
			(c_enm_nat + c_enm_fb + c_enm_orig) / f, (c_ico_nat + c_ico_fb + c_ico_orig) / f,
			c_osc_fb, c_tun_fb, c_enm_fb, c_ico_fb);
		dx_ab_off = !dx_ab_off;
		us_osc = us_tun = us_enm = us_ico = 0;
	} else if (total_calls) {
		float f = (float)frames;
		debugPrintf("[DRAWEXTRAS] /f: osc=%.1f(fb%u) tun=%.1f(fb%u) enm=%.1f(fb%u) ico=%.1f(fb%u)\n",
			c_osc_nat / f, c_osc_fb, c_tun_nat / f, c_tun_fb,
			c_enm_nat / f, c_enm_fb, c_ico_nat / f, c_ico_fb);
	}
	if (dx_verify && (v_osc_ok + v_osc_bad + v_tun_ok + v_tun_bad +
		v_enm_ok + v_enm_bad + v_ico_ok + v_ico_bad)) {
		debugPrintf("[DRAWEXTRAS] verify%s: osc=%u/%u(d%u) tun=%u/%u(d%u) enm=%u/%u(d%u,rc%u) ico=%u/%u(d%u,sk%u)\n",
			dx_fault ? "(FAULT)" : "",
			v_osc_ok, v_osc_bad, v_osc_draws,
			v_tun_ok, v_tun_bad, v_tun_draws,
			v_enm_ok, v_enm_bad, v_enm_draws, v_enm_recol,
			v_ico_ok, v_ico_bad, v_ico_draws, v_ico_sk);
	}
	c_osc_nat = c_osc_fb = c_osc_orig = 0;
	c_tun_nat = c_tun_fb = c_tun_orig = 0;
	c_enm_nat = c_enm_fb = c_enm_orig = 0;
	c_ico_nat = c_ico_fb = c_ico_orig = 0;
}
