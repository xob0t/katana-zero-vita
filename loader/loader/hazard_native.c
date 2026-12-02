/*
 * hazard_native.c: exact natives of the room hazards' per-frame events (APK 1.1.10).
 *
 * 1. obj_ceiling_laser Step (0x3699b90, 29.8 KB of YYC).
 *    For a laser that doesn't move (moving false, anim_override false, no beam-length update this frame):
 *      attack = false; image_speed = 0;
 *      if (!active) active_timer = 0;
 *      if (global.fr != 0 && active && !first_frame) {
 *          active_timer += global.fr; image_index = 1;
 *          if (place_meeting(x, y, obj_player/obj_enemy/obj_enemycorpse) && ...) ...
 *      }
 *      if (first_frame) first_frame = false;
 *      if (!anim_override) begin_animation(active ? spr_ceiling_laser_on : spr_ceiling_laser_off, 0.3, true);
 *    Empty-selector queries (CObjectGM::m_InstancesCount == 0, non-physics) short-circuit to false (exact:
 *    ShouldUseFastCollision returns -1 immediately with no side effects; F_InstanceExists returns 0). On any hit,
 *    the native puts back what it wrote and runs the original event.
 *
 * 2. obj_ceiling_tile Step (0x36a9c78, 22.6 KB of YYC).
 *    Every breakable ceiling tile runs, every frame:
 *      if (sprite_index == spr_ceiling_tile) material = 6;
 *      if (sprite_index == spr_ceiling_tile_3) material = 1;
 *      if (sprite_index == spr_ceiling_tile_2) material = 5;
 *      if (place_meeting(x, y, obj_slash)) { ... break ... }
 *      if (place_meeting(x, y, obj_explosion)) { ... break ... }
 *      if (!place_meeting(x + 1, y, obj_block) || !place_meeting(x - 1, y, obj_block)) { ... fall ... }
 *    The native reads sprite_index / x / y directly from the instance fields (verifying builtin_variables still
 *    holds GV_SpriteIndex / GV_X / GV_Y), short-circuits empty obj_slash / obj_explosion selectors, drains the
 *    collision dirty list and stale tile bbox as the first obj_block query does, and checks the two support
 *    witnesses (recorded on the first frame / after any change by temporarily wrapping place_meeting while the
 *    original runs). When both witnesses hold (live instance with identical id and all 19 collision fields, tile
 *    fields identical ignoring flag 8), the tile has no built-in collision events (obj->flags & 8 == 0, so
 *    CollisionMarkDirty never touches s_test_list), obj_block is already in the fast collision tree, and
 *    collisionRoundTrip is on (so the round-trip dirty mark's UpdateTree would be a no-op in the R-tree), both
 *    redundant obj_block searches are skipped. On a slash/explosion hit or an unproven witness, material is put
 *    back and the original runs.
 *
 * 3. obj_ceiling_laser Draw (0x36a12e0, 12.7 KB of YYC).
 *    From the ARM listing:
 *      var fr = global.fr;
 *      if (region == -1) { y += 128; update_region(); y -= 128; }     // falls back to original (first frame only)
 *      if (update_light_timer <= 0 || global.update_lights) {
 *          update_light_array_ext(true, 1.2); update_light_timer = 30;
 *      }
 *      var in_scr = inside_screen(image_yscale * 32);
 *      if (active) {
 *          draw_set_alpha(0.075); aaz = 0;
 *          if (in_scr) draw_sprite_ext(284, 0, x, y, 1, image_yscale * sprite_get_height(mask_index), 0, c_white, 1);
 *          draw_set_alpha(1);
 *          if (fr == 0) random_set_seed(x * y);
 *          offset = 0; draw = choose(true, false);
 *          draw_set_colour(c_red);
 *          if (strong > 0) {
 *              draw_set_colour(choose(4235519, 16776960));
 *              draw_fastline_width_col(x, y, x, y + image_yscale * sprite_get_height(mask_index), 3 + strong * 6, draw_get_colour());
 *          } else if (in_scr) {
 *              draw_laser(x, y, image_yscale);
 *          }
 *          draw_set_colour(c_white); draw_set_alpha(1);
 *          if (strong > 0) strong -= 0.075 * fr; else strong = 0;
 *          if (fr == 0) randomize();
 *      } else {
 *          strong = 0;
 *          if (in_scr) draw_sprite_ext(284, 0, x, y, 0.5, image_yscale * sprite_get_height(mask_index), 0, c_white, 0.5);
 *      }
 *      if (in_scr) {
 *          if (active) update_light_timer -= 1 * fr;
 *          draw_sprite_ext(sprite_index, animation_index, x, y, 2 * dir, 2, 0, c_white, 1);
 *          draw_sprite_recolored(sprite_index, animation_index, x, y, 2 * dir, 2, 0, true);
 *      }
 *
 * Switches (exp_*):
 *   Laser Step: exp_hzlaser0, exp_hzlaserverify, exp_hzlaserfault, exp_hzlaserab, exp_hzlaserprof ([HZLASER]).
 *   Tile Step:  exp_hztile0, exp_hztileverify, exp_hztilefault, exp_hztileab, exp_hztileprof ([HZTILE]).
 *   Laser Draw: exp_hzlaserdraw0, exp_hzlaserdrawverify, exp_hzlaserdrawfault, exp_hzlaserdrawab, exp_hzlaserdrawprof
 *               ([HZLASERDRAW]).
 */
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <psp2/kernel/processmgr.h>

#include "main.h"
#include "so_util.h"
#include "katana_internal.h"

#define ABI __attribute__((pcs("aapcs")))
#define KIND(v) ((v)->kind & 0xffffff)
#define REFCOUNTED(k) ((1u << ((k) & 31)) & 0x46u)
#define ARRAY_NONE ((int)0x80000000)

typedef gml_rvalue *ABI (*ref_fn)(void *, int);
typedef int ABI (*compare_fn)(const gml_rvalue *, const gml_rvalue *, double, int);
typedef int ABI (*bool_fn)(const gml_rvalue *);
typedef int64_t ABI (*int64_fn)(const gml_rvalue *);
typedef int ABI (*set_fn)(void *, int, int, gml_rvalue *);
typedef int ABI (*getter_fn)(void *, int, gml_rvalue *);
typedef void ABI (*free_fn)(gml_rvalue *);
typedef void ABI (*bi_fn)(gml_rvalue *, void *, void *, int, gml_rvalue *);
typedef void *ABI (*script_fn)(void *, void *, gml_rvalue *, int, gml_rvalue **);
typedef void *ABI (*place_fn)(void *, float, float, int, void *);
typedef void *ABI (*sprite_fn)(int);
typedef int ABI (*skel_fn)(void *);
typedef float ABI (*getfloat_fn)(const gml_rvalue *, int);
typedef int ABI (*fast_fn)(int, void **);
typedef void ABI (*void_fn)(void);
typedef void ABI (*bbox_fn)(void *, int);
typedef gml_rvalue *ABI (*choose_fn)(gml_rvalue *, int, gml_rvalue **);
typedef void ABI (*alpha_fn)(float);
typedef void ABI (*colour_fn)(int);
typedef void ABI (*draw_ext_fn)(void *, int, float, float, float, float, float, float, int, float);
typedef struct { const char *name; void *call; int argc; } Function;
typedef struct Trace { struct Trace *previous; const char *name; int line; } Trace;
typedef struct { const char *name; void *get; void *set; int canset; } BuiltinVar;

extern int collision_round_trip;

static ref_fn get_ref, get_ref_l;
static compare_fn yy_compare;
static bool_fn yy_bool;
static int64_fn yy_int64;
static set_fn set_direct;
static free_fn yy_free;
static bi_fn f_instance_exists, f_random_set_seed, f_randomize, f_draw_get_color, f_draw_get_alpha;
static builtin_fn real_place_meeting;
static place_fn instance_place;
static sprite_fn sprite_data;
static skel_fn use_skeleton;
static getfloat_fn yy_get_float;
static fast_fn should_use_fast;
static void_fn update_tree;
static bbox_fn compute_bbox;
static choose_fn yy_choose;
static alpha_fn draw_set_alpha;
static colour_fn draw_set_colour;
static draw_ext_fn draw_sprite_ext;
static script_fn begin_animation, inside_screen, update_light_array_ext, draw_laser, draw_fastline_width_col,
	draw_sprite_recolored;
static void *gv_x, *gv_y, *gv_sprite_index, *gv_mask_index, *gv_image_yscale;
static const int *fid_instance_exists, *fid_place_meeting, *fid_random_set_seed, *fid_randomize,
	*fid_draw_get_color, *fid_draw_get_alpha;
static Function **functions, **current_function;
static Trace **trace_start;
static const uint8_t *profile;
static const double *epsilon;
static void **global;
static void **object_hash_ptr;
static const uint8_t *enable_managed;
static void **collision_trees;
static const BuiltinVar *builtin_vars;
static const int *start_globals;
static const gml_rvalue *const_speed, *const_true, *const_false;
static const gml_rvalue *const_1_2, *const_col1, *const_col2, *const_2, *const_0;
static uint32_t *rng_state, *rng_index;
static int *room_maxid;
static uintptr_t *coll_list[2]; // s_dirty_list, s_test_list
static const uint32_t *id_hash; // CInstance::ms_ID2Instance
static const int *hz_room;

#define LV(X) X(attack) X(image_speed) X(active) X(active_timer) X(first_frame) X(moving) X(image_index) X(x) X(y) \
	X(xprevious) X(bypass_blocks) X(anim_override) X(fr) X(sprite_index) X(animation_speed) X(material) \
	X(update_lights) X(region) X(update_light_timer) X(image_yscale) X(mask_index) X(aaz) X(offset) X(draw) \
	X(strong) X(animation_index) X(dir)
#define LV_ENUM(n) L_##n,
enum { LV(LV_ENUM) NLV };
#define LV_NAME(n) "g_VAR_" #n,
static const char *const lv_names[NLV] = { LV(LV_NAME) };
static const int *lv[NLV];
static inline int lid(int n) { return lv[n][1]; }

enum {
	OBJ_BLOCK = 57, OBJ_ENEMY = 407, OBJ_CORPSE = 412, OBJ_EXPLOSION = 416, OBJ_MOVINGBLOCK = 666,
	OBJ_PLAYER = 745, OBJ_SLASH = 909,
	SPR_LASER_BEAM = 284, SPR_LASER_OFF = 288, SPR_LASER_ON = 289,
	SPR_TILE_2 = 292, SPR_TILE_3 = 293, SPR_TILE = 297,
};

static inline uint32_t word(const void *p, unsigned o) { return *(const uint32_t *)((const char *)p + o); }
static inline float flt(const void *p, unsigned o) { return *(const float *)((const char *)p + o); }
static inline uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

// Cached CObjectGM* pointers for fixed object indices (g_ObjectHash is immutable after Startup)
enum { CO_BLOCK, CO_ENEMY, CO_CORPSE, CO_EXPLOSION, CO_MOVINGBLOCK, CO_PLAYER, CO_SLASH, NCO };
static const int co_ids[NCO] = { OBJ_BLOCK, OBJ_ENEMY, OBJ_CORPSE, OBJ_EXPLOSION, OBJ_MOVINGBLOCK, OBJ_PLAYER, OBJ_SLASH };
static void *co_ptr[NCO];

static void *lookup_object(int id) {
	if (!object_hash_ptr || !*object_hash_ptr)
		return NULL;
	const uint32_t *h = (const uint32_t *)*object_hash_ptr;
	const uint32_t *buckets = (const uint32_t *)(uintptr_t)h[0];
	uint32_t mask = h[1];
	if (!buckets)
		return NULL;
	uintptr_t node = buckets[(mask & (uint32_t)id) * 2];
	for (unsigned trips = 0; node && trips < 4096; trips++) {
		if (*(const int *)(node + 8) == id)
			return *(void **)(node + 12);
		node = *(const uintptr_t *)(node + 4);
	}
	return NULL;
}

static inline void *cached_obj(int idx) {
	if (!co_ptr[idx])
		co_ptr[idx] = lookup_object(co_ids[idx]);
	return co_ptr[idx];
}

static inline int obj_managed(const void *o) {
	return !enable_managed || (*enable_managed && (word(o, 0x50) & 0x80u));
}

// ShouldUseFastCollision returns -1 immediately when CObjectGM exists, not managed, and m_InstancesCount == 0
static inline int selector_empty(int co_idx) {
	void *o = cached_obj(co_idx);
	return o && !obj_managed(o) && word(o, 0x4c) == 0;
}

// Matches ShouldUseFastCollision(id) == 1 without lazy-inserting
static inline int obj_in_fast_tree(const void *o) {
	if (!o || obj_managed(o) || !(word(o, 0x50) & 0x28u) || !collision_trees)
		return 0;
	int cnt = (int)word(o, 0x4c);
	if (cnt <= 0)
		return 0;
	void *t0 = collision_trees[0], *t1 = collision_trees[1];
	if (!t0 || !t1)
		return 0;
	void *p0 = *(void **)((char *)t0 + 20), *p1 = *(void **)((char *)t1 + 20);
	if (!p0 || !p1)
		return 0;
	return cnt >= (int)word(p0, 4) && cnt >= (int)word(p1, 4);
}

// The instance's variable map (YYObjectBase +0x24): open addressing, key id + 1, as laser_native.c reads it
static gml_rvalue *peek(void *self, int id) {
	const uint8_t *ht = *(const uint8_t **)((char *)self + 0x24);
	if (!ht)
		return NULL;
	uint32_t mask = *(const uint32_t *)(ht + 8);
	const uint8_t *e = *(const uint8_t **)(ht + 16);
	if (!e || mask > 65535 || (mask & (mask + 1)))
		return NULL;
	uint32_t key = ((uint32_t)id + 1) & 0x7fffffff, i = key & mask;
	if (!key)
		return NULL;
	for (uint32_t d = 0; d <= mask; d++, i = (i + 1) & mask) {
		uint32_t k = *(const uint32_t *)(e + 12 * i + 8);
		if (k == key)
			return *(gml_rvalue **)(e + 12 * i);
		if (!k || d > ((i - (k & mask)) & mask))
			return NULL;
	}
	return NULL;
}

static inline int truth_kind(const gml_rvalue *v) {
	unsigned k = KIND(v);
	return k == 0 || k == 7 || k == 10 || k == 13;
}

// YYCompareVal for two reals: d = a - b; 0 if |d| <= epsilon, else -1 / 1; a NaN difference takes the runner's path
static int compare_real(double a, double b) {
	double d = a - b, eps = *epsilon;
	if (d != d) {
		gml_rvalue x = { a, 0, 0 }, y = { b, 0, 0 };
		return yy_compare(&x, &y, eps, 0);
	}
	int r = d < 0 ? -1 : 1;
	return fabs(d) <= eps ? 0 : r;
}

// A builtin called as YYGML_CallLegacyFunction calls it: result undefined, g_pFunction the function's entry
static void call_builtin(bi_fn fn, const int *fid, gml_rvalue *out, void *self, void *other, int argc, gml_rvalue *args) {
	Function *saved = *current_function;
	memset(&out->val, 0, 4);
	out->flags = 0;
	out->kind = 5;
	*current_function = *functions + fid[1];
	fn(out, self, other, argc, args);
	*current_function = saved;
}

static int builtin_get(void *self, int id, gml_rvalue *out) {
	out->val = 0;
	out->flags = 0;
	out->kind = 0;
	return ((getter_fn)builtin_vars[id].get)(self, ARRAY_NONE, out);
}

static void set_real(void *self, int id, double v) {
	gml_rvalue r = { v, 0, 0 };
	set_direct(self, id, ARRAY_NONE, &r);
}

static int same_value(const gml_rvalue *a, const gml_rvalue *b) {
	if (KIND(a) != KIND(b))
		return 0;
	if (KIND(a) == 0 || KIND(a) == 13)
		return !memcmp(&a->val, &b->val, 8);
	return !memcmp(a, b, sizeof(*a));
}

// ===============================================================================================================
// 1. obj_ceiling_laser Step
// ===============================================================================================================

static event_func laser_orig;
static int laser_on, l_verify, l_fault, l_ab, l_ab_off, l_prof;
static unsigned n_native, n_hit, n_orig, n_inactive, n_anim_inline, n_l_empty_skip;
static uint32_t ev_us, ev_n, sec_us[3];
static unsigned why_line[16], why_count[16];
static unsigned v_rbcmp, v_rb, v_rb_bad, v_calls, v_bad, v_skipped, v_bad_vars, v_bad_fields, v_bad_rng, v_bad_maxid,
	v_bad_fr, v_bad_dirty;

static void why(unsigned line) {
	for (int i = 0; i < 16; i++) {
		if (why_line[i] == line || !why_line[i]) {
			why_line[i] = line;
			why_count[i]++;
			return;
		}
	}
}
#define NO(cond) do { if (cond) { why(__LINE__); return 0; } } while (0)

static void call_begin_animation(void *self, void *other, int sprite) {
	gml_rvalue a0 = { 0, 0, 15 }, a1 = *const_speed, a2 = *const_true;
	uint32_t ref[2] = { (uint32_t)sprite, 0x1000001 };
	memcpy(&a0.val, ref, 8);
	gml_rvalue cur;
	builtin_get(self, lid(L_sprite_index), &cur);
	gml_rvalue *speed = peek(self, lid(L_animation_speed));
	if (!REFCOUNTED(KIND(&cur)) && speed && !REFCOUNTED(KIND(speed)) && yy_compare(&cur, &a0, *epsilon, 0) == 0) {
		*speed = a1;
		n_anim_inline++;
		return;
	}
	gml_rvalue *argv[3] = { &a0, &a1, &a2 };
	gml_rvalue result = { 0, 0, 5 };
	begin_animation(self, other, &result, 3, argv);
	if (REFCOUNTED(KIND(&result)))
		yy_free(&result);
}

typedef struct { gml_rvalue *attack, *timer; gml_rvalue attack_v, timer_v; uint8_t fields[12]; } LaserUndo;

static int laser_step(void *self, void *other) {
	NO(!self || word(self, 0x50) != 1 || *profile);
	void *g = *global;
	NO(!g);
	for (int n = L_image_speed; n <= L_y; n++)
		if (n == L_image_speed || n == L_image_index || n == L_x || n == L_y)
			NO(lid(n) >= *start_globals);
	NO(lid(L_xprevious) >= *start_globals || lid(L_sprite_index) >= *start_globals);
	gml_rvalue *attack = peek(self, lid(L_attack)), *active = peek(self, lid(L_active));
	gml_rvalue *timer = peek(self, lid(L_active_timer)), *first = peek(self, lid(L_first_frame));
	gml_rvalue *moving = peek(self, lid(L_moving)), *bypass = peek(self, lid(L_bypass_blocks));
	gml_rvalue *anim = peek(self, lid(L_anim_override));
	NO(!attack || !active || !timer || !first || !moving || !bypass || !anim);
	NO(REFCOUNTED(KIND(attack)) || !truth_kind(active) || (KIND(timer) != 0 && KIND(timer) != 13));
	NO(!truth_kind(first) || !truth_kind(moving) || !truth_kind(bypass) || !truth_kind(anim));
	NO(yy_bool(moving) || yy_bool(anim));
	gml_rvalue *fr = (*(ref_fn *)(*(void ***)g + 2))(g, lid(L_fr));
	NO(!fr || KIND(fr) != 0);
	int on_blocks = !yy_bool(bypass);
	gml_rvalue gx, gy;
	if (on_blocks) {
		gml_rvalue gxp;
		builtin_get(self, lid(L_x), &gx);
		builtin_get(self, lid(L_xprevious), &gxp);
		NO(KIND(&gx) != 0 || KIND(&gxp) != 0);
		NO(compare_real(gx.val, gxp.val) != 0);
		void *omb = cached_obj(CO_MOVINGBLOCK);
		if (!omb || word(omb, 0x4c) != 0) {
			gml_rvalue arg = { 0, 0, 15 }, out;
			uint32_t ref[2] = { OBJ_MOVINGBLOCK, 0x1000000 };
			memcpy(&arg.val, ref, 8);
			uint32_t te = l_prof ? sceKernelGetProcessTimeLow() : 0;
			call_builtin(f_instance_exists, fid_instance_exists, &out, self, other, 1, &arg);
			if (l_prof)
				sec_us[0] += sceKernelGetProcessTimeLow() - te;
			NO(yy_bool(&out));
		}
	}
	LaserUndo u = { attack, timer, *attack, *timer };
	memcpy(u.fields, (char *)self + 0x98, 12);
	Trace trace = { *trace_start, "gml_Object_obj_ceiling_laser_Step_0", 1 };
	*trace_start = &trace;
	memset(&attack->val, 0, 8);
	attack->kind = 13;
	trace.line = 2;
	set_real(self, lid(L_image_speed), 0);
	trace.line = 3;
	int is_active = yy_bool(active);
	if (!is_active) {
		memset(&timer->val, 0, 8);
		timer->kind = 0;
	}
	trace.line = 8;
	if (compare_real(fr->val, 0) != 0 && is_active && !yy_bool(first)) {
		trace.line = 10;
		timer->kind = 0;
		timer->val = fr->val + timer->val;
		if (l_fault && (v_calls & 63) == 7)
			timer->val += 1e-9;
		trace.line = 73;
		set_real(self, lid(L_image_index), 1);
		builtin_get(self, lid(L_x), &gx);
		builtin_get(self, lid(L_y), &gy);
		static const int objects[3] = { OBJ_PLAYER, OBJ_ENEMY, OBJ_CORPSE };
		static const int co_map[3] = { CO_PLAYER, CO_ENEMY, CO_CORPSE };
		static const int lines[3] = { 74, 107, 122 };
		float fx = (float)gx.val, fy = (float)gy.val;
		for (int k = 0; k < 3; k++) {
			trace.line = lines[k];
			if (selector_empty(co_map[k])) {
				n_l_empty_skip++;
				continue;
			}
			uint32_t tq = l_prof ? sceKernelGetProcessTimeLow() : 0;
			int hit = instance_place(self, fx, fy, objects[k], NULL) != NULL;
			if (l_prof)
				sec_us[1] += sceKernelGetProcessTimeLow() - tq;
			if (hit) {
				*trace_start = trace.previous;
				*u.attack = u.attack_v;
				if (!(l_fault && (v_rb & 3) == 1))
					*u.timer = u.timer_v;
				memcpy((char *)self + 0x98, u.fields, 12);
				return 2;
			}
		}
	}
	trace.line = 154;
	if (yy_bool(first)) {
		trace.line = 156;
		memset(&first->val, 0, 8);
		first->kind = 13;
	}
	trace.line = 174;
	int on = yy_bool(active);
	trace.line = on ? 195 : 184;
	uint32_t ta = l_prof ? sceKernelGetProcessTimeLow() : 0;
	call_begin_animation(self, other, on ? SPR_LASER_ON : SPR_LASER_OFF);
	if (l_prof)
		sec_us[2] += sceKernelGetProcessTimeLow() - ta;
	*trace_start = trace.previous;
	n_inactive += !is_active;
	return 1;
}

#define SNAP_VARS 256
typedef struct { gml_rvalue *v; int key; uint32_t hash; } var_elem;
typedef struct { int size, used, mask, grow; var_elem *elems; } var_map;
typedef struct {
	int n, overflow;
	int key[SNAP_VARS];
	gml_rvalue *ptr[SNAP_VARS];
	gml_rvalue val[SNAP_VARS];
	uint8_t fields[0x150 - 0x7c];
	uint32_t rng[16], rng_i, dirty[3];
	int maxid;
	double fr;
} Snap;
static Snap s_before, s_native, s_orig;

static void take(void *self, Snap *s) {
	var_map *m = *(var_map **)((char *)self + 0x24);
	s->n = s->overflow = 0;
	for (int i = 0; m && i < m->size; i++) {
		if (!m->elems[i].hash)
			continue;
		if (s->n == SNAP_VARS) {
			s->overflow = 1;
			break;
		}
		s->key[s->n] = m->elems[i].key;
		s->ptr[s->n] = m->elems[i].v;
		s->val[s->n] = *m->elems[i].v;
		s->n++;
	}
	memcpy(s->fields, (char *)self + 0x7c, sizeof(s->fields));
	memcpy(s->rng, rng_state, sizeof(s->rng));
	s->rng_i = *rng_index;
	s->maxid = *room_maxid;
	if (coll_list[0])
		memcpy(s->dirty, coll_list[0], sizeof(s->dirty));
	void *g = *global;
	gml_rvalue *fr = g ? (*(ref_fn *)(*(void ***)g + 2))(g, lid(L_fr)) : NULL;
	s->fr = fr && KIND(fr) == 0 ? fr->val : -12345.0;
}

static int put_back(void *self, const Snap *s) {
	for (int i = 0; i < s->n; i++) {
		gml_rvalue *v = s->ptr[i];
		if (REFCOUNTED(KIND(v)) || REFCOUNTED(KIND(&s->val[i]))) {
			if (memcmp(v, &s->val[i], sizeof(*v)))
				return 0;
			continue;
		}
		*v = s->val[i];
	}
	memcpy((char *)self + 0x7c, s->fields, sizeof(s->fields));
	return 1;
}

static int same(const Snap *a, const Snap *b) {
	int ok = 1;
	if (a->n != b->n || a->overflow || b->overflow) {
		v_bad_vars++;
		ok = 0;
	} else {
		for (int i = 0; i < a->n; i++) {
			if (a->key[i] != b->key[i] || !same_value(&a->val[i], &b->val[i])) {
				if (v_bad_vars < 8)
					debugPrintf("[HZLASER] verify: variable %d kind %u/%u\n", a->key[i], KIND(&a->val[i]), KIND(&b->val[i]));
				v_bad_vars++;
				ok = 0;
				break;
			}
		}
	}
	if (memcmp(a->fields, b->fields, sizeof(a->fields))) {
		if (v_bad_fields < 8)
			for (unsigned o = 0; o < sizeof(a->fields); o += 4)
				if (memcmp(a->fields + o, b->fields + o, 4)) {
					debugPrintf("[HZLASER] verify: field +0x%x\n", 0x7c + o);
					break;
				}
		v_bad_fields++;
		ok = 0;
	}
	if (memcmp(a->rng, b->rng, sizeof(a->rng)) || a->rng_i != b->rng_i)
		v_bad_rng++, ok = 0;
	if (a->maxid != b->maxid)
		v_bad_maxid++, ok = 0;
	if (memcmp(&a->fr, &b->fr, 8))
		v_bad_fr++, ok = 0;
	if (memcmp(a->dirty, b->dirty, sizeof(a->dirty)))
		v_bad_dirty++, ok = 0;
	return ok;
}

static void ABI laser_event(void *self, void *other) {
	if (l_ab_off) {
		laser_orig(self, other);
		return;
	}
	if (!l_verify) {
		int r = laser_step(self, other);
		if (r == 1) {
			n_native++;
			return;
		}
		n_hit += r == 2;
		n_orig += r == 0;
		laser_orig(self, other);
		return;
	}
	take(self, &s_before);
	int r = laser_step(self, other);
	if (r == 2) {
		take(self, &s_native);
		v_rb++;
		int bad = s_native.n != s_before.n ||
			memcmp(s_native.fields + (0x98 - 0x7c), s_before.fields + (0x98 - 0x7c), 12);
		for (int i = 0; !bad && i < s_before.n; i++)
			bad = s_native.key[i] != s_before.key[i] || !same_value(&s_native.val[i], &s_before.val[i]);
		v_rb_bad += bad;
	}
	if (r != 1) {
		n_hit += r == 2;
		n_orig += r == 0;
		laser_orig(self, other);
		if (r == 2 && *room_maxid == s_before.maxid && !memcmp(rng_state, s_before.rng, sizeof(s_before.rng)) &&
				*rng_index == s_before.rng_i) {
			take(self, &s_native);
			if (!put_back(self, &s_before)) {
				v_skipped++;
				return;
			}
			laser_orig(self, other);
			take(self, &s_orig);
			v_rbcmp++;
			v_calls++;
			if (!same(&s_native, &s_orig))
				v_bad++;
		}
		return;
	}
	n_native++;
	take(self, &s_native);
	if (!put_back(self, &s_before)) {
		v_skipped++;
		laser_orig(self, other);
		return;
	}
	laser_orig(self, other);
	take(self, &s_orig);
	v_calls++;
	if (!same(&s_native, &s_orig))
		v_bad++;
}

static void ABI laser_timed(void *self, void *other) {
	uint32_t t0 = sceKernelGetProcessTimeLow();
	laser_event(self, other);
	ev_us += sceKernelGetProcessTimeLow() - t0;
	ev_n++;
}

// ===============================================================================================================
// 2. obj_ceiling_tile Step (exact native + witness-proven support skip)
// ===============================================================================================================

static event_func tile_orig;
static int tile_on, t_verify, t_fault, t_ab, t_ab_off, t_prof;
static unsigned nt_native, nt_skipped, nt_break, nt_unproven, nt_orig, nt_recorded, nt_empty_skip, nt_bad_predict;
static uint32_t tev_us, tev_n;
static unsigned t_why_line[12], t_why_count[12];

static void t_why(unsigned line) {
	for (int i = 0; i < 12; i++)
		if (t_why_line[i] == line || !t_why_line[i]) {
			t_why_line[i] = line;
			t_why_count[i]++;
			return;
		}
}
#define TNO(cond) do { if (cond) { t_why(__LINE__); return 0; } } while (0)

// The 19 fields read by Command_InstancePlace / RTree::Search callback / Collision_Instance on either instance
#define NSNAP 19
#define FLAGS_AT 4
static const uint16_t snap_off[NSNAP] = { 0x50, 0x68, 0x70, 0x74, 0x7c, 0x80, 0x84, 0x88, 0x98, 0xa4, 0xa8, 0xac,
	0xb8, 0xbc, 0xec, 0xf0, 0xf4, 0xf8, 0x14c };

static void snap_inst(const void *inst, uint32_t *out) {
	for (int i = 0; i < NSNAP; i++)
		out[i] = word(inst, snap_off[i]);
}
static int same_tile_fields(const void *inst, const uint32_t *s) {
	for (int i = 0; i < NSNAP; i++) {
		uint32_t v = word(inst, snap_off[i]);
		if (i == FLAGS_AT ? ((v ^ s[i]) & ~8u) : (v != s[i]))
			return 0;
	}
	return 1;
}
static int same_all_fields(const void *inst, const uint32_t *s) {
	for (int i = 0; i < NSNAP; i++)
		if (word(inst, snap_off[i]) != s[i])
			return 0;
	return 1;
}

static void *live_instance(uint32_t id) {
	const uint32_t *buckets = (const uint32_t *)(uintptr_t)id_hash[0];
	if (!buckets)
		return NULL;
	uintptr_t node = buckets[(id_hash[1] & id) * 2];
	for (unsigned trips = 0; node && trips < 4096; trips++) {
		if (*(const uint32_t *)(node + 8) == id)
			return *(void **)(node + 0xc);
		node = *(const uintptr_t *)(node + 4);
	}
	return NULL;
}

typedef struct { uint32_t fx, fy, wid; void *w; uint32_t tile[NSNAP], wit[NSNAP]; } Side;
typedef struct { void *tile; uint32_t id; Side side[2]; } Slot;
#define SLOTS 256
static Slot t_slots[SLOTS];
static int t_slots_room = -2, t_slots_used;

static Slot *slot_for(void *tile) {
	if (*hz_room != t_slots_room || t_slots_used >= 192) {
		t_slots_room = *hz_room;
		t_slots_used = 0;
		memset(t_slots, 0, sizeof(t_slots));
	}
	uint32_t id = word(tile, 0x80), i = (id * 2654435761u) % SLOTS;
	for (int n = 0; n < SLOTS; n++, i = (i + 1) % SLOTS) {
		if (t_slots[i].tile == tile && t_slots[i].id == id)
			return &t_slots[i];
		if (!t_slots[i].tile) {
			t_slots[i].tile = tile;
			t_slots[i].id = id;
			t_slots_used++;
			return &t_slots[i];
		}
	}
	return NULL;
}

static int side_holds(const Side *s, void *self, float fx, float fy) {
	return s->w && s->fx == fbits(fx) && s->fy == fbits(fy) && same_tile_fields(self, s->tile) &&
		live_instance(s->wid) == s->w && same_all_fields(s->w, s->wit);
}
static void side_fill(Side *s, void *self, float fx, float fy, void *w) {
	s->w = w && !use_skeleton(w) && !use_skeleton(self) ? w : NULL;
	if (!s->w)
		return;
	s->fx = fbits(fx);
	s->fy = fbits(fy);
	s->wid = word(w, 0x80);
	snap_inst(self, s->tile);
	snap_inst(w, s->wit);
}

// Temporary place_meeting wrapper while tile_orig runs: records obj_block witnesses (and answers for verify)
static void *rec_tile;
static Slot *rec_slot;
static int rec_block_cnt, rec_block_ans[2];

static int object_ref_id(const gml_rvalue *v) {
	uint32_t w[2];
	memcpy(w, &v->val, 8);
	return KIND(v) == 15 && w[1] == 0x01000000u ? (int)w[0] : -1;
}
static void ABI tile_pm_recorder(gml_rvalue *result, void *self, void *other, int argc, gml_rvalue *args) {
	if (self != rec_tile || argc != 3 || !rec_slot || object_ref_id(&args[2]) != OBJ_BLOCK ||
			KIND(&args[0]) != 0 || KIND(&args[1]) != 0) {
		real_place_meeting(result, self, other, argc, args);
		return;
	}
	result->kind = 0;
	float fx = yy_get_float(args, 0), fy = yy_get_float(args, 1);
	void *w = instance_place(self, fx, fy, OBJ_BLOCK, NULL);
	result->val = w ? 1.0 : 0.0;
	int side = fx >= flt(self, 0xb8) ? 0 : 1;
	side_fill(&rec_slot->side[side], self, fx, fy, w);
	if (rec_block_cnt < 2)
		rec_block_ans[rec_block_cnt] = w != NULL;
	rec_block_cnt++;
	nt_recorded++;
}

static void run_tile_original(void *self, void *other, Slot *slot) {
	Function *pm = *functions ? (*functions + fid_place_meeting[1]) : NULL;
	rec_block_cnt = 0;
	rec_block_ans[0] = rec_block_ans[1] = 0;
	if (!slot || !pm || pm->call != (void *)real_place_meeting) {
		tile_orig(self, other);
		return;
	}
	pm->call = (void *)tile_pm_recorder;
	rec_tile = self;
	rec_slot = slot;
	tile_orig(self, other);
	pm->call = (void *)real_place_meeting;
	rec_tile = NULL;
	rec_slot = NULL;
}

typedef struct { gml_rvalue *material; gml_rvalue before; } TileUndo;
static unsigned t_fault_n;

static int gv_state; // 0 = unchecked, 1 = ok, -1 = bad
static inline int gv_ok_live(void) {
	if (gv_state)
		return gv_state > 0;
	if (!builtin_vars || !start_globals || *start_globals <= 0)
		return 0;
	int ok = lid(L_x) < *start_globals && lid(L_y) < *start_globals && lid(L_sprite_index) < *start_globals &&
		lid(L_mask_index) < *start_globals && lid(L_image_yscale) < *start_globals &&
		builtin_vars[lid(L_x)].get == gv_x && builtin_vars[lid(L_y)].get == gv_y &&
		builtin_vars[lid(L_sprite_index)].get == gv_sprite_index &&
		builtin_vars[lid(L_mask_index)].get == gv_mask_index &&
		builtin_vars[lid(L_image_yscale)].get == gv_image_yscale;
	gv_state = ok ? 1 : -1;
	return ok;
}

// Returns: 1 = handled natively, 0 = run original (nothing written), 2 = material put back, run original
static int tile_step(void *self, Slot **slot_out, TileUndo *u, int *skipped_out, int *answers) {
	*slot_out = NULL;
	*skipped_out = 0;
	u->material = NULL;
	TNO(!self || word(self, 0x50) != 1 || *profile || word(self, 0x70) || word(self, 0x74) || !gv_ok_live());
	int mask = (int)word(self, 0x14c);
	if (mask >= 0) {
		void *ms = sprite_data(mask);
		TNO(!ms || word(ms, 0x8c) == 3);
	}
	TNO(*epsilon < 0.0 || *epsilon >= 0.5);
	int sp_id = (int)word(self, 0x88);
	int write_mat = 0;
	double mat_val = 0.0;
	if (sp_id == SPR_TILE)
		write_mat = 1, mat_val = 6.0;
	else if (sp_id == SPR_TILE_3)
		write_mat = 1, mat_val = 1.0;
	else if (sp_id == SPR_TILE_2)
		write_mat = 1, mat_val = 5.0;
	gml_rvalue *material = peek(self, lid(L_material));
	TNO(write_mat && (!material || REFCOUNTED(KIND(material))));
	float fx = flt(self, 0xb8), fy = flt(self, 0xbc);
	double gx = (double)fx, gy = (double)fy;
	TNO(!isfinite(gx) || !isfinite(gy));
	Slot *slot = slot_for(self);
	*slot_out = slot;
	if (material) {
		u->material = material;
		u->before = *material;
	}
	if (write_mat) {
		material->val = mat_val;
		material->kind = 0;
	}
	if (selector_empty(CO_SLASH))
		nt_empty_skip++;
	else if (instance_place(self, fx, fy, OBJ_SLASH, NULL)) {
		nt_break++;
		return 2;
	}
	if (selector_empty(CO_EXPLOSION))
		nt_empty_skip++;
	else if (instance_place(self, fx, fy, OBJ_EXPLOSION, NULL)) {
		nt_break++;
		return 2;
	}
	// Match the first obj_block query's step 1: drain dirty list and update stale bbox before checking witnesses
	void *ob = cached_obj(CO_BLOCK);
	int ob_fast = obj_in_fast_tree(ob);
	if (ob_fast) {
		if (coll_list[0][0] != (uintptr_t)coll_list[0])
			update_tree();
		if (word(self, 0x7c) & 8u)
			compute_bbox(self, 1);
	} else {
		void *object = NULL;
		if (should_use_fast(OBJ_BLOCK, &object) == 1) {
			if (coll_list[0][0] != (uintptr_t)coll_list[0])
				update_tree();
			if (word(self, 0x7c) & 8u)
				compute_bbox(self, 1);
		}
	}
	float px = (float)(gx + 1.0), mx = (float)(gx - 1.0);
	if (!slot || !side_holds(&slot->side[0], self, px, fy) || !side_holds(&slot->side[1], self, mx, fy)) {
		nt_unproven++;
		return 2;
	}
	void *self_obj = *(void **)((char *)self + 0x68);
	// Exact skip when both support witnesses hold, tile has no built-in collision events (never enters s_test_list),
	// obj_block is already in the collision tree, and CRT's live cache proves the round-trip UpdateTree is a no-op.
	extern int crt_would_skip(void *inst);
	if (crt_would_skip(self) && ob_fast && self_obj && !(word(self_obj, 0x50) & 8u)) {
		*skipped_out = 1;
		answers[0] = answers[1] = 1;
		nt_skipped++;
	} else {
		void *w0 = instance_place(self, px, fy, OBJ_BLOCK, NULL);
		side_fill(&slot->side[0], self, px, fy, w0);
		void *w1 = w0 ? instance_place(self, mx, fy, OBJ_BLOCK, NULL) : NULL;
		if (w0)
			side_fill(&slot->side[1], self, mx, fy, w1);
		answers[0] = w0 != NULL;
		answers[1] = w1 != NULL;
		if (!w0 || !w1) {
			if (nt_bad_predict++ < 8)
				debugPrintf("[HZTILE] support query false after a held witness (tile %u)\n", word(self, 0x80));
		}
	}
	if (t_fault && material && (t_fault_n++ & 31) == 5)
		material->val += 1e-9;
	return 1;
}

// exp_hztileverify
#define SELF_FROM 0x40
#define SELF_TO 0x174
#define MAX_LIST 512
#define TSNAP_VARS 128
typedef struct { uintptr_t node, w[3]; } ListNode;
typedef struct { uintptr_t head[2]; int n; ListNode nodes[MAX_LIST]; } ListSnap;
typedef struct {
	uint8_t self[SELF_TO - SELF_FROM];
	ListSnap list[2];
	int nv, overflow, key[TSNAP_VARS];
	gml_rvalue *ptr[TSNAP_VARS];
	gml_rvalue val[TSNAP_VARS];
	uint32_t rng[16], rng_i;
	int maxid;
} TileState;
static TileState st_pre, st_native, st_orig;
static unsigned tv_rbcmp, tv_checked, tv_bad, tv_bytes, tv_lists, tv_vars, tv_other, tv_unchecked, tv_rb, tv_rb_bad;

static int list_take(int l, ListSnap *s) {
	const uintptr_t *sentinel = coll_list[l];
	s->head[0] = sentinel[0];
	s->head[1] = sentinel[1];
	s->n = 0;
	uintptr_t n = sentinel[0];
	while (n != (uintptr_t)sentinel) {
		if (!n || s->n == MAX_LIST)
			return 0;
		ListNode *e = &s->nodes[s->n++];
		e->node = n;
		memcpy(e->w, (const void *)n, sizeof(e->w));
		n = e->w[0];
	}
	return 1;
}
static void list_restore(int l, const ListSnap *s) {
	for (int i = 0; i < s->n; i++)
		memcpy((void *)s->nodes[i].node, s->nodes[i].w, sizeof(s->nodes[i].w));
	coll_list[l][0] = s->head[0];
	coll_list[l][1] = s->head[1];
}
static int same_list(const ListSnap *a, const ListSnap *b) {
	return a->head[0] == b->head[0] && a->head[1] == b->head[1] && a->n == b->n &&
		!memcmp(a->nodes, b->nodes, a->n * sizeof(ListNode));
}
static int tstate_take(void *self, TileState *s) {
	memcpy(s->self, (char *)self + SELF_FROM, sizeof(s->self));
	var_map *m = *(var_map **)((char *)self + 0x24);
	s->nv = s->overflow = 0;
	for (int i = 0; m && i < m->size; i++) {
		if (!m->elems[i].hash)
			continue;
		if (s->nv == TSNAP_VARS) {
			s->overflow = 1;
			break;
		}
		s->key[s->nv] = m->elems[i].key;
		s->ptr[s->nv] = m->elems[i].v;
		s->val[s->nv] = *m->elems[i].v;
		s->nv++;
	}
	memcpy(s->rng, rng_state, sizeof(s->rng));
	s->rng_i = *rng_index;
	s->maxid = *room_maxid;
	return !s->overflow && list_take(0, &s->list[0]) && list_take(1, &s->list[1]);
}
static int tstate_restore(void *self, const TileState *s) {
	for (int i = 0; i < s->nv; i++) {
		if (REFCOUNTED(KIND(s->ptr[i])) || REFCOUNTED(KIND(&s->val[i]))) {
			if (memcmp(s->ptr[i], &s->val[i], sizeof(gml_rvalue)))
				return 0;
			continue;
		}
		*s->ptr[i] = s->val[i];
	}
	list_restore(0, &s->list[0]);
	list_restore(1, &s->list[1]);
	memcpy((char *)self + SELF_FROM, s->self, sizeof(s->self));
	return 1;
}
static int same_tvars(const TileState *a, const TileState *b) {
	if (a->nv != b->nv)
		return 0;
	for (int i = 0; i < a->nv; i++)
		if (a->key[i] != b->key[i] || !same_value(&a->val[i], &b->val[i]))
			return 0;
	return 1;
}

static Slot t_dummy_slot;

static void compare_tile_with_original(void *self, void *other, int skipped, int answers_ok) {
	if (!tstate_take(self, &st_native)) {
		tv_unchecked++;
		return;
	}
	if (!tstate_restore(self, &st_pre)) {
		tv_unchecked++;
		return;
	}
	memset(&t_dummy_slot, 0, sizeof(t_dummy_slot));
	run_tile_original(self, other, &t_dummy_slot);
	if (!tstate_take(self, &st_orig)) {
		tv_unchecked++;
		return;
	}
	tv_checked++;
	int bad = 0;
	if (!skipped) {
		if (memcmp(st_native.self, st_orig.self, sizeof(st_orig.self)))
			tv_bytes++, bad = 1;
		if (!same_list(&st_native.list[0], &st_orig.list[0]) || !same_list(&st_native.list[1], &st_orig.list[1]))
			tv_lists++, bad = 1;
	} else {
		// On the witness-skip path, the original's round-trip SetPosition(x+-1, y) leaves self with flag 8 set
		// and linked into s_dirty_list (+0x168..+0x173). Every other byte of self (including bbox +0xec..+0xf8
		// and s_test_list links +0x15c..+0x167) and s_test_list itself must match bit-for-bit, and both real
		// obj_block queries made by tile_orig must have answered true.
		uint8_t a_self[SELF_TO - SELF_FROM], b_self[SELF_TO - SELF_FROM];
		memcpy(a_self, st_native.self, sizeof(a_self));
		memcpy(b_self, st_orig.self, sizeof(b_self));
		uint32_t fa, fb;
		memcpy(&fa, a_self + (0x7c - SELF_FROM), 4);
		memcpy(&fb, b_self + (0x7c - SELF_FROM), 4);
		if ((fa & 8u) != 0 || ((fa ^ fb) & ~8u) != 0)
			tv_bytes++, bad = 1;
		memset(a_self + (0x7c - SELF_FROM), 0, 4);
		memset(b_self + (0x7c - SELF_FROM), 0, 4);
		memset(a_self + (0x168 - SELF_FROM), 0, 12);
		memset(b_self + (0x168 - SELF_FROM), 0, 12);
		if (memcmp(a_self, b_self, sizeof(a_self)))
			tv_bytes++, bad = 1;
		// s_test_list must match identically; s_dirty_list must be empty in native and contain at most self in orig
		int dirty_ok = st_native.list[0].n == 0 && (st_orig.list[0].n == 0 ||
			(st_orig.list[0].n == 1 && st_orig.list[0].nodes[0].node == (uintptr_t)((char *)self + 0x168)));
		if (!dirty_ok || !same_list(&st_native.list[1], &st_orig.list[1]))
			tv_lists++, bad = 1;
		if (rec_block_cnt != 2 || !rec_block_ans[0] || !rec_block_ans[1]) {
			if (tv_other < 8)
				debugPrintf("[HZTILE] verify: skipped support query answered %d/%d (cnt %d)\n",
					rec_block_ans[0], rec_block_ans[1], rec_block_cnt);
			tv_other++, bad = 1;
		}
	}
	if (!same_tvars(&st_native, &st_orig))
		tv_vars++, bad = 1;
	if (memcmp(st_native.rng, st_orig.rng, sizeof(st_orig.rng)) || st_native.rng_i != st_orig.rng_i ||
			st_native.maxid != st_orig.maxid || !answers_ok)
		tv_other++, bad = 1;
	tv_bad += bad;
}

static void ABI tile_event(void *self, void *other) {
	if (t_ab_off) {
		tile_orig(self, other);
		return;
	}
	extern int crt_would_skip(void *inst);
	if (t_verify && (coll_list[0][0] != (uintptr_t)coll_list[0] || !crt_would_skip(self) ||
			!obj_in_fast_tree(cached_obj(CO_BLOCK)) ||
			(!selector_empty(CO_SLASH) && !obj_in_fast_tree(cached_obj(CO_SLASH))) ||
			(!selector_empty(CO_EXPLOSION) && !obj_in_fast_tree(cached_obj(CO_EXPLOSION))))) {
		// Without an empty dirty list, a proven CRT no-op, and fast-tree/empty selectors, a drain or
		// slow-path probe can split/reorder the R-tree, which tstate_restore cannot undo; skip
		// differential verification and let the original event run in its usual order.
		tv_unchecked++;
		run_tile_original(self, other, slot_for(self));
		return;
	}
	Slot *slot;
	TileUndo u;
	int skipped = 0, answers[2] = { 1, 1 };
	int pre_ok = t_verify && tstate_take(self, &st_pre);
	int r = tile_step(self, &slot, &u, &skipped, answers);
	if (r == 2 && u.material)
		*u.material = u.before;
	if (r == 2 && pre_ok) {
		tv_rb++;
		tv_rb_bad += !tstate_take(self, &st_native) || !same_tvars(&st_native, &st_pre);
	}
	if (r != 1) {
		nt_orig += r == 0;
		run_tile_original(self, other, slot);
		if (r == 2 && pre_ok && *room_maxid == st_pre.maxid) {
			tv_rbcmp++;
			compare_tile_with_original(self, other, 0, 1);
		}
		return;
	}
	nt_native++;
	if (!t_verify)
		return;
	if (!pre_ok) {
		tv_unchecked++;
		return;
	}
	compare_tile_with_original(self, other, skipped, answers[0] && answers[1]);
}

static void ABI tile_timed(void *self, void *other) {
	uint32_t t0 = sceKernelGetProcessTimeLow();
	tile_event(self, other);
	tev_us += sceKernelGetProcessTimeLow() - t0;
	tev_n++;
}

// ===============================================================================================================
// 3. obj_ceiling_laser Draw (exact native + full call/state/RNG verifier)
// ===============================================================================================================

static event_func ldraw_orig;
static int ldraw_on, ld_verify, ld_fault, ld_ab, ld_ab_off, ld_prof;
static unsigned nd_native, nd_orig, nd_offscreen, nd_active;
static uint32_t dev_us, dev_n;
static unsigned d_why_line[12], d_why_count[12];
static unsigned dv_calls, dv_bad, dv_bad_log, dv_bad_vars, dv_bad_rng, dv_bad_draw, dv_skipped;

static void d_why(unsigned line) {
	for (int i = 0; i < 12; i++)
		if (d_why_line[i] == line || !d_why_line[i]) {
			d_why_line[i] = line;
			d_why_count[i]++;
			return;
		}
}
#define DNO(cond) do { if (cond) { d_why(__LINE__); return 0; } } while (0)

// Verify call recorder (entry hooks installed ONLY when exp_hzlaserdrawverify is set)
enum { LD_SPRITE, LD_ALPHA, LD_LIGHTARR, LD_RECOLOR };
typedef struct {
	int kind;
	void *self;
	int sprite, col, argc;
	float f[7]; // sprite: image,x,y,xs,ys,rot,alpha; alpha: f[0]
	gml_rvalue args[8];
} LdCall;
#define LD_MAX_CALLS 512
typedef struct { int n, overflow, did_light_arr, did_recolor; LdCall c[LD_MAX_CALLS]; } LdLog;
static LdLog ld_log_nat, ld_log_ori, *ld_cur;
static int ld_submit = 1;
static Snap ld_pre, ld_nat, ld_ori;
static int ld_ori_pre_recolor_taken;

static draw_ext_fn orig_draw_ext_v;
static alpha_fn orig_set_alpha_v;
static script_fn orig_recolored_v, orig_light_arr_v;

static void ABI ld_draw_ext_hook(void *self, int sprite, float image, float x, float y, float xs, float ys, float rot,
		int col, float alpha) {
	if (ld_cur) {
		if (ld_cur->n < LD_MAX_CALLS) {
			LdCall *c = &ld_cur->c[ld_cur->n++];
			memset(c, 0, sizeof(*c));
			c->kind = LD_SPRITE;
			c->self = self;
			c->sprite = sprite;
			c->col = col;
			c->f[0] = image; c->f[1] = x; c->f[2] = y; c->f[3] = xs; c->f[4] = ys; c->f[5] = rot; c->f[6] = alpha;
		} else
			ld_cur->overflow = 1;
		if (!ld_submit)
			return;
	}
	orig_draw_ext_v(self, sprite, image, x, y, xs, ys, rot, col, alpha);
}

static void ABI ld_set_alpha_hook(float alpha) {
	if (ld_cur) {
		if (ld_cur->n < LD_MAX_CALLS) {
			LdCall *c = &ld_cur->c[ld_cur->n++];
			memset(c, 0, sizeof(*c));
			c->kind = LD_ALPHA;
			c->f[0] = alpha;
		} else
			ld_cur->overflow = 1;
	}
	orig_set_alpha_v(alpha);
}

static void *ABI ld_light_arr_hook(void *self, void *other, gml_rvalue *res, int argc, gml_rvalue **argv) {
	if (ld_cur) {
		ld_cur->did_light_arr = 1;
		if (ld_cur->n < LD_MAX_CALLS) {
			LdCall *c = &ld_cur->c[ld_cur->n++];
			memset(c, 0, sizeof(*c));
			c->kind = LD_LIGHTARR;
			c->self = self;
			c->argc = argc;
			for (int i = 0; i < argc && i < 8; i++)
				c->args[i] = *argv[i];
		} else
			ld_cur->overflow = 1;
		if (!ld_submit) {
			memset(&res->val, 0, 4);
			res->kind = 5;
			return res;
		}
		LdLog *saved = ld_cur;
		ld_cur = NULL;
		void *r = orig_light_arr_v(self, other, res, argc, argv);
		ld_cur = saved;
		return r;
	}
	return orig_light_arr_v(self, other, res, argc, argv);
}

static void *ABI ld_recolored_hook(void *self, void *other, gml_rvalue *res, int argc, gml_rvalue **argv) {
	if (ld_cur) {
		ld_cur->did_recolor = 1;
		if (ld_cur->n < LD_MAX_CALLS) {
			LdCall *c = &ld_cur->c[ld_cur->n++];
			memset(c, 0, sizeof(*c));
			c->kind = LD_RECOLOR;
			c->self = self;
			c->argc = argc;
			for (int i = 0; i < argc && i < 8; i++)
				c->args[i] = *argv[i];
		} else
			ld_cur->overflow = 1;
		if (!ld_submit) {
			memset(&res->val, 0, 4);
			res->kind = 5;
			return res;
		}
		// draw_sprite_recolored is the final statement of Draw_0 (L89) and mutates light_* vars on self:
		// capture self's vars right before it runs so native (dry) and original compare identically.
		take(self, &ld_ori);
		ld_ori_pre_recolor_taken = 1;
		LdLog *saved = ld_cur;
		ld_cur = NULL;
		void *r = orig_recolored_v(self, other, res, argc, argv);
		ld_cur = saved;
		return r;
	}
	return orig_recolored_v(self, other, res, argc, argv);
}

static int laser_draw_native(void *self, void *other, int *used_randomize) {
	*used_randomize = 0;
	DNO(!self || word(self, 0x50) != 1 || *profile || !gv_ok_live());
	void *g = *global;
	DNO(!g);
	gml_rvalue *gfr = (*(ref_fn *)(*(void ***)g + 2))(g, lid(L_fr));
	gml_rvalue *gul = (*(ref_fn *)(*(void ***)g + 2))(g, lid(L_update_lights));
	DNO(!gfr || KIND(gfr) != 0 || !isfinite(gfr->val) || !gul || !truth_kind(gul));
	gml_rvalue *region = peek(self, lid(L_region));
	gml_rvalue *ult = peek(self, lid(L_update_light_timer));
	gml_rvalue *active = peek(self, lid(L_active));
	gml_rvalue *strong = peek(self, lid(L_strong));
	gml_rvalue *anim_idx = peek(self, lid(L_animation_index));
	gml_rvalue *dir = peek(self, lid(L_dir));
	DNO(!region || KIND(region) != 0 || !ult || KIND(ult) != 0 || !active || !truth_kind(active));
	DNO(!strong || KIND(strong) != 0 || !anim_idx || KIND(anim_idx) != 0 || !dir || KIND(dir) != 0);
	// L3: region == -1 runs once on the first Draw frame; let the original handle y += 128; update_region(); y -= 128
	DNO(compare_real(region->val, -1.0) == 0);
	int is_active = yy_bool(active);
	gml_rvalue *aaz = NULL, *offset = NULL, *draw = NULL;
	if (is_active) {
		aaz = peek(self, lid(L_aaz));
		offset = peek(self, lid(L_offset));
		draw = peek(self, lid(L_draw));
		DNO(!aaz || REFCOUNTED(KIND(aaz)) || !offset || REFCOUNTED(KIND(offset)) || !draw || REFCOUNTED(KIND(draw)));
	}
	double x = (double)flt(self, 0xb8), y = (double)flt(self, 0xbc), ys = (double)flt(self, 0xa8);
	DNO(!isfinite(x) || !isfinite(y) || !isfinite(ys));

	double local_fr = gfr->val;
	Trace trace = { *trace_start, "gml_Object_obj_ceiling_laser_Draw_0", 10 };
	*trace_start = &trace;

	// L10: if (update_light_timer <= 0 || global.update_lights)
	if (compare_real(ult->val, 0.0) <= 0 || yy_bool(gul)) {
		trace.line = 12;
		gml_rvalue a0 = *const_true, a1 = *const_1_2, res = { 0, 0, 5 };
		gml_rvalue *argv[2] = { &a0, &a1 };
		update_light_array_ext(self, other, &res, 2, argv);
		if (REFCOUNTED(KIND(&res)))
			yy_free(&res);
		trace.line = 13;
		ult->val = 30.0;
		ult->kind = 0;
	}

	// L16: inside_screen(image_yscale * 32)
	trace.line = 16;
	gml_rvalue is_arg = { ys * 32.0, 0, 0 }, is_res = { 0, 0, 5 };
	gml_rvalue *is_argv[1] = { &is_arg };
	inside_screen(self, other, &is_res, 1, is_argv);
	int in_screen = yy_bool(&is_res);
	if (REFCOUNTED(KIND(&is_res)))
		yy_free(&is_res);

	// L17: if (active)
	trace.line = 17;
	if (is_active) {
		nd_active++;
		trace.line = 20;
		draw_set_alpha(0.075f);
		trace.line = 21;
		aaz->val = 0.0;
		aaz->kind = 0;
		trace.line = 23;
		if (in_screen) {
			trace.line = 25;
			int mi = (int)word(self, 0x14c);
			void *msp = sprite_data(mi);
			double mh = msp ? (double)(int)word(msp, 0x60) : -1.0;
			draw_sprite_ext(self, SPR_LASER_BEAM, 0.0f, (float)x, (float)y, 1.0f, (float)(ys * mh), 0.0f, 0xffffff, 1.0f);
		}
		trace.line = 35;
		draw_set_alpha(1.0f);
		trace.line = 36;
		int fr_zero = compare_real(local_fr, 0.0) == 0;
		if (fr_zero) {
			trace.line = 38;
			gml_rvalue sarg = { x * y, 0, 0 }, sout;
			call_builtin(f_random_set_seed, fid_random_set_seed, &sout, self, other, 1, &sarg);
		}
		trace.line = 40;
		offset->val = 0.0;
		offset->kind = 0;
		trace.line = 41;
		{
			gml_rvalue c0 = *const_true, c1 = *const_false, cres = { 0, 0, 5 };
			gml_rvalue *cargv[2] = { &c0, &c1 };
			yy_choose(&cres, 2, cargv);
			*draw = cres;
		}
		trace.line = 42;
		draw_set_colour(255);
		trace.line = 43;
		if (compare_real(strong->val, 0.0) >= 1) {
			trace.line = 45;
			gml_rvalue k0 = *const_col1, k1 = *const_col2, kres = { 0, 0, 5 };
			gml_rvalue *kargv[2] = { &k0, &k1 };
			yy_choose(&kres, 2, kargv);
			draw_set_colour((int)yy_int64(&kres));
			trace.line = 46;
			int mi = (int)word(self, 0x14c);
			void *msp = sprite_data(mi);
			double mh = msp ? (double)(int)word(msp, 0x60) : -1.0;
			gml_rvalue cur_col;
			call_builtin(f_draw_get_color, fid_draw_get_color, &cur_col, self, other, 0, NULL);
			gml_rvalue fa[6] = {
				{ x, 0, 0 }, { y, 0, 0 }, { x, 0, 0 },
				{ y + (ys * mh), 0, 0 },
				{ 3.0 + (strong->val * 6.0), 0, 0 },
				cur_col
			};
			gml_rvalue *fargv[6] = { &fa[0], &fa[1], &fa[2], &fa[3], &fa[4], &fa[5] };
			gml_rvalue fres = { 0, 0, 5 };
			draw_fastline_width_col(self, other, &fres, 6, fargv);
			if (REFCOUNTED(KIND(&fres)))
				yy_free(&fres);
		} else {
			trace.line = 50;
			if (in_screen) {
				trace.line = 52;
				gml_rvalue la[3] = { { x, 0, 0 }, { y, 0, 0 }, { ys, 0, 0 } };
				gml_rvalue *largv[3] = { &la[0], &la[1], &la[2] };
				gml_rvalue lres = { 0, 0, 5 };
				draw_laser(self, other, &lres, 3, largv);
				if (REFCOUNTED(KIND(&lres)))
					yy_free(&lres);
			}
		}
		trace.line = 55;
		draw_set_colour(0xffffff);
		trace.line = 56;
		draw_set_alpha(1.0f);
		trace.line = 57;
		if (compare_real(strong->val, 0.0) >= 1) {
			trace.line = 59;
			strong->val = strong->val - (0.075 * local_fr);
			strong->kind = 0;
		} else {
			trace.line = 63;
			strong->val = 0.0;
			strong->kind = 0;
		}
		trace.line = 66;
		if (fr_zero) {
			trace.line = 69;
			*used_randomize = 1;
			gml_rvalue rout;
			call_builtin(f_randomize, fid_randomize, &rout, self, other, 0, NULL);
		}
	} else {
		trace.line = 74;
		strong->val = 0.0;
		strong->kind = 0;
		trace.line = 77;
		if (in_screen) {
			trace.line = 79;
			int mi = (int)word(self, 0x14c);
			void *msp = sprite_data(mi);
			double mh = msp ? (double)(int)word(msp, 0x60) : -1.0;
			draw_sprite_ext(self, SPR_LASER_BEAM, 0.0f, (float)x, (float)y, 0.5f, (float)(ys * mh), 0.0f, 0xffffff, 0.5f);
		}
	}

	// L82: if (in_screen)
	trace.line = 82;
	if (in_screen) {
		trace.line = 84;
		if (is_active) {
			trace.line = 86;
			ult->val = ult->val - (1.0 * local_fr);
			ult->kind = 0;
		}
		trace.line = 88;
		int sp_id = (int)word(self, 0x88);
		double xs2 = 2.0 * dir->val;
		float draw_x = (float)x;
		if (ld_fault && (dv_calls & 31) == 5)
			draw_x += 0.001f;
		draw_sprite_ext(self, sp_id, (float)anim_idx->val, draw_x, (float)y, (float)xs2, 2.0f, 0.0f, 0xffffff, 1.0f);
		trace.line = 89;
		gml_rvalue rspr = { 0, 0, 15 };
		uint32_t sw[2] = { (uint32_t)sp_id, 0x01000001u };
		memcpy(&rspr.val, sw, 8);
		gml_rvalue ra[8] = {
			rspr, *anim_idx, { x, 0, 0 }, { y, 0, 0 }, { xs2, 0, 0 },
			*const_2, *const_0, *const_true
		};
		gml_rvalue *rargv[8] = { &ra[0], &ra[1], &ra[2], &ra[3], &ra[4], &ra[5], &ra[6], &ra[7] };
		gml_rvalue rres = { 0, 0, 5 };
		draw_sprite_recolored(self, other, &rres, 8, rargv);
		if (REFCOUNTED(KIND(&rres)))
			yy_free(&rres);
	} else {
		nd_offscreen++;
		if (ld_fault && (dv_calls & 31) == 5)
			strong->val += 1e-9;
	}
	*trace_start = trace.previous;
	return 1;
}

static int same_ld_call(const LdCall *a, const LdCall *b) {
	if (a->kind != b->kind || a->self != b->self)
		return 0;
	if (a->kind == LD_SPRITE)
		return a->sprite == b->sprite && a->col == b->col && !memcmp(a->f, b->f, sizeof(a->f));
	if (a->kind == LD_ALPHA)
		return !memcmp(&a->f[0], &b->f[0], sizeof(float));
	if (a->argc != b->argc)
		return 0;
	for (int i = 0; i < a->argc && i < 8; i++)
		if (!same_value(&a->args[i], &b->args[i]))
			return 0;
	return 1;
}

static int same_ld_vars(const Snap *a, const Snap *b, int only_laser_vars) {
	if (!only_laser_vars) {
		if (a->n != b->n || a->overflow || b->overflow)
			return 0;
		for (int i = 0; i < a->n; i++)
			if (a->key[i] != b->key[i] || !same_value(&a->val[i], &b->val[i]))
				return 0;
		return 1;
	}
	// When update_light_array_ext ran on orig, only compare the vars written by Draw_0 itself
	int keys[5] = { lid(L_update_light_timer), lid(L_aaz), lid(L_offset), lid(L_draw), lid(L_strong) };
	for (int k = 0; k < 5; k++) {
		const gml_rvalue *va = NULL, *vb = NULL;
		for (int i = 0; i < a->n; i++)
			if (a->key[i] == keys[k]) { va = &a->val[i]; break; }
		for (int i = 0; i < b->n; i++)
			if (b->key[i] == keys[k]) { vb = &b->val[i]; break; }
		if ((va == NULL) != (vb == NULL))
			return 0;
		if (va && !same_value(va, vb))
			return 0;
	}
	return 1;
}

static int ld_verify_hooks_ready;
static int ld_target_hooked(uintptr_t addr) {
	uint32_t w0 = word((const void *)addr, 0);
	return w0 == 0xe51ff004u || (w0 & 0xff000000u) == 0xea000000u;
}
static int ensure_ld_verify_hooks(void) {
	if (ld_verify_hooks_ready)
		return ld_verify_hooks_ready > 0;
	if (ld_target_hooked((uintptr_t)draw_sprite_ext) || ld_target_hooked((uintptr_t)draw_set_alpha) ||
			ld_target_hooked((uintptr_t)draw_sprite_recolored) ||
			ld_target_hooked((uintptr_t)update_light_array_ext)) {
		debugPrintf("[HZLASERDRAW] verify hooks skipped (target already hooked: ext=%d alpha=%d recol=%d light=%d)\n",
			ld_target_hooked((uintptr_t)draw_sprite_ext), ld_target_hooked((uintptr_t)draw_set_alpha),
			ld_target_hooked((uintptr_t)draw_sprite_recolored),
			ld_target_hooked((uintptr_t)update_light_array_ext));
		ld_verify_hooks_ready = -1;
		ld_verify = 0;
		ld_fault = 0;
		return 0;
	}
	orig_draw_ext_v = (draw_ext_fn)entry_hook((uintptr_t)draw_sprite_ext, (void *)ld_draw_ext_hook);
	orig_set_alpha_v = (alpha_fn)entry_hook((uintptr_t)draw_set_alpha, (void *)ld_set_alpha_hook);
	orig_recolored_v = (script_fn)entry_hook((uintptr_t)draw_sprite_recolored, (void *)ld_recolored_hook);
	orig_light_arr_v = (script_fn)entry_hook((uintptr_t)update_light_array_ext, (void *)ld_light_arr_hook);
	if (!orig_draw_ext_v || !orig_set_alpha_v || !orig_recolored_v || !orig_light_arr_v) {
		debugPrintf("[HZLASERDRAW] verify hooks failed\n");
		ld_verify_hooks_ready = -1;
		ld_verify = 0;
		ld_fault = 0;
		return 0;
	}
	ld_verify_hooks_ready = 1;
	return 1;
}

static void ABI ldraw_event(void *self, void *other) {
	if (ld_ab_off) {
		ldraw_orig(self, other);
		return;
	}
	if (!ld_verify || !ensure_ld_verify_hooks()) {
		int dummy_rand = 0;
		if (laser_draw_native(self, other, &dummy_rand))
			nd_native++;
		else {
			nd_orig++;
			ldraw_orig(self, other);
		}
		return;
	}
	// Save draw colour, alpha, self vars and RNG
	gml_rvalue col0, alpha0;
	call_builtin(f_draw_get_color, fid_draw_get_color, &col0, self, other, 0, NULL);
	call_builtin(f_draw_get_alpha, fid_draw_get_alpha, &alpha0, self, other, 0, NULL);
	take(self, &ld_pre);
	memset(&ld_log_nat, 0, sizeof(ld_log_nat));
	memset(&ld_log_ori, 0, sizeof(ld_log_ori));
	ld_cur = &ld_log_nat;
	ld_submit = 0;
	int used_rand = 0;
	int ok = laser_draw_native(self, other, &used_rand);
	ld_cur = NULL;
	ld_submit = 1;
	if (!ok) {
		nd_orig++;
		ldraw_orig(self, other);
		return;
	}
	nd_native++;
	take(self, &ld_nat);
	gml_rvalue col_nat, alpha_nat;
	call_builtin(f_draw_get_color, fid_draw_get_color, &col_nat, self, other, 0, NULL);
	call_builtin(f_draw_get_alpha, fid_draw_get_alpha, &alpha_nat, self, other, 0, NULL);
	// Restore state before running original
	if (!put_back(self, &ld_pre)) {
		dv_skipped++;
		draw_set_colour((int)col0.val);
		orig_set_alpha_v((float)alpha0.val);
		memcpy(rng_state, ld_pre.rng, sizeof(ld_pre.rng));
		*rng_index = ld_pre.rng_i;
		ldraw_orig(self, other);
		return;
	}
	memcpy(rng_state, ld_pre.rng, sizeof(ld_pre.rng));
	*rng_index = ld_pre.rng_i;
	draw_set_colour((int)col0.val);
	orig_set_alpha_v((float)alpha0.val);

	ld_ori_pre_recolor_taken = 0;
	ld_cur = &ld_log_ori;
	ld_submit = 1;
	ldraw_orig(self, other);
	ld_cur = NULL;
	if (!ld_ori_pre_recolor_taken)
		take(self, &ld_ori);
	gml_rvalue col_ori, alpha_ori;
	call_builtin(f_draw_get_color, fid_draw_get_color, &col_ori, self, other, 0, NULL);
	call_builtin(f_draw_get_alpha, fid_draw_get_alpha, &alpha_ori, self, other, 0, NULL);

	if (ld_log_nat.overflow || ld_log_ori.overflow) {
		dv_skipped++;
		return;
	}
	dv_calls++;
	int bad = 0;
	if (ld_log_nat.n != ld_log_ori.n) {
		if (dv_bad_log < 8)
			debugPrintf("[HZLASERDRAW] verify: call count nat %d ori %d\n", ld_log_nat.n, ld_log_ori.n);
		dv_bad_log++, bad = 1;
	} else {
		for (int i = 0; i < ld_log_nat.n; i++)
			if (!same_ld_call(&ld_log_nat.c[i], &ld_log_ori.c[i])) {
				if (dv_bad_log < 8)
					debugPrintf("[HZLASERDRAW] verify: call %d kind %d/%d differs\n", i, ld_log_nat.c[i].kind,
						ld_log_ori.c[i].kind);
				dv_bad_log++, bad = 1;
				break;
			}
	}
	if (!same_ld_vars(&ld_nat, &ld_ori, ld_log_ori.did_light_arr)) {
		if (dv_bad_vars < 8)
			debugPrintf("[HZLASERDRAW] verify: vars differ (light_arr %d)\n", ld_log_ori.did_light_arr);
		dv_bad_vars++, bad = 1;
	}
	if (!used_rand && (memcmp(ld_nat.rng, ld_ori.rng, sizeof(ld_ori.rng)) || ld_nat.rng_i != ld_ori.rng_i)) {
		if (dv_bad_rng < 8)
			debugPrintf("[HZLASERDRAW] verify: rng differs\n");
		dv_bad_rng++, bad = 1;
	}
	if (!same_value(&col_nat, &col_ori) || !same_value(&alpha_nat, &alpha_ori)) {
		if (dv_bad_draw < 8)
			debugPrintf("[HZLASERDRAW] verify: draw state col %.0f/%.0f alpha %.4f/%.4f\n", col_nat.val, col_ori.val,
				alpha_nat.val, alpha_ori.val);
		dv_bad_draw++, bad = 1;
	}
	dv_bad += bad;
}

static void ABI ldraw_timed(void *self, void *other) {
	uint32_t t0 = sceKernelGetProcessTimeLow();
	ldraw_event(self, other);
	dev_us += sceKernelGetProcessTimeLow() - t0;
	dev_n++;
}

// ===============================================================================================================
// Report & Install
// ===============================================================================================================

void hazard_native_report(int frames) {
	if (frames <= 0)
		return;
	float f = (float)frames;
	if (laser_on) {
		debugPrintf("[HZLASER] native %.1f/frame (inactive %.1f, begin_animation inline %.1f, empty skip %.1f), "
			"hit -> original %.1f, original %.1f%s\n", n_native / f, n_inactive / f, n_anim_inline / f,
			n_l_empty_skip / f, n_hit / f, n_orig / f, l_ab ? (l_ab_off ? " | A/B off" : " | A/B on") : "");
		if ((l_prof || l_ab) && ev_n)
			debugPrintf("[HZLASER] event %.3f ms/frame, %.2f us/call (%s) | instance_exists %.3f, queries %.3f, "
				"begin_animation %.3f ms/frame\n", ev_us / 1000.0f / f, (float)ev_us / ev_n, l_ab_off ? "off" : "on",
				sec_us[0] / 1000.0f / f, sec_us[1] / 1000.0f / f, sec_us[2] / 1000.0f / f);
		if (l_verify)
			debugPrintf("[HZLASER] verify: %u calls, %u mismatches (vars %u, fields %u, rng %u, maxid %u, fr %u, dirty list %u), "
				"%u skipped; hit rollbacks %u, %u not restored, %u of the checks after a rollback (session)%s\n", v_calls,
				v_bad, v_bad_vars, v_bad_fields, v_bad_rng, v_bad_maxid, v_bad_fr, v_bad_dirty, v_skipped, v_rb, v_rb_bad,
				v_rbcmp, l_fault ? " FAULT INJECTED" : "");
		for (int i = 0; i < 16 && why_line[i]; i++)
			debugPrintf("[HZLASER] original at hazard_native.c:%u x%u (session)\n", why_line[i], why_count[i]);
		n_native = n_hit = n_orig = n_inactive = n_anim_inline = n_l_empty_skip = 0;
		ev_us = ev_n = 0;
		memset(sec_us, 0, sizeof(sec_us));
		if (l_ab)
			l_ab_off = !l_ab_off;
	}
	if (tile_on) {
		debugPrintf("[HZTILE] native %.1f/frame (witness skip %.1f, empty skip %.1f), slash/explosion hit %.1f, "
			"supports not proven %.1f (witnesses recorded %.1f), original %.1f, impossible answers %u (session)%s\n",
			nt_native / f, nt_skipped / f, nt_empty_skip / f, nt_break / f, nt_unproven / f, nt_recorded / f,
			nt_orig / f, nt_bad_predict, t_ab ? (t_ab_off ? " | A/B off" : " | A/B on") : "");
		if ((t_prof || t_ab) && tev_n)
			debugPrintf("[HZTILE] event %.3f ms/frame, %.2f us/call (%s)\n", tev_us / 1000.0f / f, (float)tev_us / tev_n,
				t_ab_off ? "off" : "on");
		if (t_verify)
			debugPrintf("[HZTILE] verify: %u steps, %u mismatches (tile bytes %u, lists %u, vars %u, rng/maxid/answers %u), "
				"%u not checked; rollbacks %u, %u not restored, %u of the checks after a rollback (session)%s\n",
				tv_checked, tv_bad, tv_bytes, tv_lists, tv_vars, tv_other, tv_unchecked, tv_rb, tv_rb_bad, tv_rbcmp,
				t_fault ? " FAULT INJECTED" : "");
		for (int i = 0; i < 12 && t_why_line[i]; i++)
			debugPrintf("[HZTILE] original at hazard_native.c:%u x%u (session)\n", t_why_line[i], t_why_count[i]);
		nt_native = nt_skipped = nt_empty_skip = nt_break = nt_unproven = nt_orig = nt_recorded = 0;
		tev_us = tev_n = 0;
		if (t_ab)
			t_ab_off = !t_ab_off;
	}
	if (ldraw_on) {
		debugPrintf("[HZLASERDRAW] native %.1f/frame (active %.1f, off-screen %.1f), original %.1f%s\n", nd_native / f,
			nd_active / f, nd_offscreen / f, nd_orig / f, ld_ab ? (ld_ab_off ? " | A/B off" : " | A/B on") : "");
		if ((ld_prof || ld_ab) && dev_n)
			debugPrintf("[HZLASERDRAW] event %.3f ms/frame, %.2f us/call (%s)\n", dev_us / 1000.0f / f,
				(float)dev_us / dev_n, ld_ab_off ? "off" : "on");
		if (ld_verify)
			debugPrintf("[HZLASERDRAW] verify: %u calls, %u mismatches (log %u, vars %u, rng %u, draw state %u), "
				"%u skipped (session)%s\n", dv_calls, dv_bad, dv_bad_log, dv_bad_vars, dv_bad_rng, dv_bad_draw,
				dv_skipped, ld_fault ? " FAULT INJECTED" : "");
		for (int i = 0; i < 12 && d_why_line[i]; i++)
			debugPrintf("[HZLASERDRAW] original at hazard_native.c:%u x%u (session)\n", d_why_line[i], d_why_count[i]);
		nd_native = nd_orig = nd_offscreen = nd_active = 0;
		dev_us = dev_n = 0;
		if (ld_ab)
			ld_ab_off = !ld_ab_off;
	}
}

int hazard_native_install(gml_func_entry *table) {
	if (!table)
		return 0;
#define SYM(v, t, n) v = (t)so_symbol(&yoyoloader_mod, n)
	SYM(get_ref, ref_fn, "_ZN12YYObjectBase19InternalGetYYVarRefEi");
	SYM(get_ref_l, ref_fn, "_ZN12YYObjectBase20InternalGetYYVarRefLEi");
	SYM(yy_compare, compare_fn, "_Z12YYCompareValRK6RValueS1_db");
	SYM(yy_bool, bool_fn, "_Z11BOOL_RValuePK6RValue");
	SYM(yy_int64, int64_fn, "_Z12INT64_RValuePK6RValue");
	SYM(set_direct, set_fn, "_Z24Variable_SetValue_DirectP12YYObjectBaseiiP6RValue");
	SYM(yy_free, free_fn, "_Z16FREE_RValue__PreP6RValue");
	SYM(f_instance_exists, bi_fn, "_Z16F_InstanceExistsR6RValueP9CInstanceS2_iPS_");
	SYM(f_random_set_seed, bi_fn, "_Z15F_RandomSetSeedR6RValueP9CInstanceS2_iPS_");
	SYM(f_randomize, bi_fn, "_Z11F_RandomizeR6RValueP9CInstanceS2_iPS_");
	SYM(f_draw_get_color, bi_fn, "_Z14F_DrawGetColorR6RValueP9CInstanceS2_iPS_");
	SYM(f_draw_get_alpha, bi_fn, "_Z14F_DrawGetAlphaR6RValueP9CInstanceS2_iPS_");
	SYM(real_place_meeting, builtin_fn, "_Z14F_PlaceMeetingR6RValueP9CInstanceS2_iPS_");
	SYM(instance_place, place_fn, "_Z21Command_InstancePlaceP9CInstanceffiP8CDS_List");
	SYM(sprite_data, sprite_fn, "_Z11Sprite_Datai");
	SYM(use_skeleton, skel_fn, "_ZN9CInstance20UseSkeletonCollisionEv");
	SYM(yy_get_float, getfloat_fn, "_Z10YYGetFloatPK6RValuei");
	SYM(should_use_fast, fast_fn, "_Z22ShouldUseFastCollisioniPP9CObjectGM");
	SYM(update_tree, void_fn, "_Z10UpdateTreev");
	SYM(compute_bbox, bbox_fn, "_ZN9CInstance19Compute_BoundingBoxEb");
	SYM(yy_choose, choose_fn, "_Z12YYGML_chooseR8YYRValueiPPS_");
	SYM(draw_set_alpha, alpha_fn, "_Z20YYGML_draw_set_alphaf");
	SYM(draw_set_colour, colour_fn, "_Z21YYGML_draw_set_colouri");
	SYM(draw_sprite_ext, draw_ext_fn, "_Z21YYGML_draw_sprite_extP9CInstanceiffffffif");
	SYM(begin_animation, script_fn, "_Z26gml_Script_begin_animationP9CInstanceS0_R8YYRValueiPPS1_");
	SYM(inside_screen, script_fn, "_Z24gml_Script_inside_screenP9CInstanceS0_R8YYRValueiPPS1_");
	SYM(update_light_array_ext, script_fn, "_Z33gml_Script_update_light_array_extP9CInstanceS0_R8YYRValueiPPS1_");
	SYM(draw_laser, script_fn, "_Z21gml_Script_draw_laserP9CInstanceS0_R8YYRValueiPPS1_");
	SYM(draw_fastline_width_col, script_fn, "_Z34gml_Script_draw_fastline_width_colP9CInstanceS0_R8YYRValueiPPS1_");
	SYM(draw_sprite_recolored, script_fn, "_Z32gml_Script_draw_sprite_recoloredP9CInstanceS0_R8YYRValueiPPS1_");
	SYM(gv_x, void *, "_Z4GV_XP9CInstanceiP6RValue");
	SYM(gv_y, void *, "_Z4GV_YP9CInstanceiP6RValue");
	SYM(gv_sprite_index, void *, "_Z14GV_SpriteIndexP9CInstanceiP6RValue");
	SYM(gv_mask_index, void *, "_Z12GV_MaskIndexP9CInstanceiP6RValue");
	SYM(gv_image_yscale, void *, "_Z14GV_ImageYScaleP9CInstanceiP6RValue");
	SYM(fid_instance_exists, const int *, "g_FUNC_instance_exists");
	SYM(fid_place_meeting, const int *, "g_FUNC_place_meeting");
	SYM(fid_random_set_seed, const int *, "g_FUNC_random_set_seed");
	SYM(fid_randomize, const int *, "g_FUNC_randomize");
	SYM(fid_draw_get_color, const int *, "g_FUNC_draw_get_colour");
	SYM(fid_draw_get_alpha, const int *, "g_FUNC_draw_get_alpha");
	SYM(functions, Function **, "the_functions");
	SYM(current_function, Function **, "g_pFunction");
	SYM(trace_start, Trace **, "_ZN13SYYStackTrace8s_pStartE");
	SYM(profile, const uint8_t *, "g_bProfile");
	SYM(epsilon, const double *, "g_GMLMathEpsilon");
	SYM(global, void **, "g_pGlobal");
	SYM(object_hash_ptr, void **, "g_ObjectHash");
	SYM(enable_managed, const uint8_t *, "g_enableManagedObjects");
	SYM(collision_trees, void **, "g_collision_trees");
	SYM(builtin_vars, const BuiltinVar *, "builtin_variables");
	SYM(start_globals, const int *, "g_nStartGlobalVariables");
	SYM(const_speed, const gml_rvalue *, "gs_constArg10_12D1E91B");
	SYM(const_true, const gml_rvalue *, "gs_constTrue");
	SYM(const_false, const gml_rvalue *, "gs_constFalse");
	SYM(const_1_2, const gml_rvalue *, "gs_constArg0_A8C10CA9");
	SYM(const_col1, const gml_rvalue *, "gs_constArg1_A8C10CA9");
	SYM(const_col2, const gml_rvalue *, "gs_constArg2_A8C10CA9");
	SYM(const_2, const gml_rvalue *, "gs_constArg3_A8C10CA9");
	SYM(const_0, const gml_rvalue *, "gs_constArg4_A8C10CA9");
	SYM(rng_state, uint32_t *, "state");
	SYM(rng_index, uint32_t *, "g_RndIndex");
	SYM(room_maxid, int *, "room_maxid");
	SYM(coll_list[0], uintptr_t *, "s_dirty_list");
	SYM(coll_list[1], uintptr_t *, "s_test_list");
	SYM(id_hash, const uint32_t *, "_ZN9CInstance14ms_ID2InstanceE");
	SYM(hz_room, const int *, "Current_Room");
#undef SYM

	int vars_ok = 1;
	for (int i = 0; i < NLV; i++) {
		lv[i] = (const int *)so_symbol(&yoyoloader_mod, lv_names[i]);
		if (!lv[i])
			vars_ok = 0;
	}
	int gv_ok = vars_ok && builtin_vars && start_globals && gv_x && gv_y && gv_sprite_index && gv_mask_index &&
		gv_image_yscale;

	// 1. obj_ceiling_laser Step
	if (!exp_flag("hzlaser0")) {
		if (vars_ok && get_ref && get_ref_l && yy_compare && yy_bool && set_direct && yy_free && instance_place &&
				f_instance_exists && fid_instance_exists && begin_animation && functions && current_function &&
				trace_start && profile && epsilon && global && builtin_vars && start_globals && const_speed &&
				const_true && rng_state && rng_index && room_maxid) {
			if (debugMode) {
				l_verify = exp_flag("hzlaserverify") && coll_list[0];
				l_fault = l_verify && exp_flag("hzlaserfault");
				l_ab = exp_flag("hzlaserab");
				l_prof = exp_flag("hzlaserprof");
			}
			event_func o = gml_replace(table, "gml_Object_obj_ceiling_laser_Step_0",
				l_prof || l_ab ? laser_timed : laser_event);
			if (o) {
				laser_orig = o;
				laser_on = 1;
			}
		} else
			debugPrintf("[HZLASER] runner symbols missing\n");
	}

	// 2. obj_ceiling_tile Step
	if (exp_flag("hztile0")) {
		debugPrintf("native ceiling tile Step: off (exp_hztile0)\n");
	} else {
		if (vars_ok && gv_ok && instance_place && should_use_fast && update_tree && compute_bbox && yy_compare &&
				use_skeleton && yy_get_float && sprite_data && profile && epsilon && id_hash && coll_list[0] &&
				coll_list[1] && functions && fid_place_meeting && real_place_meeting && room_maxid && rng_state &&
				rng_index && hz_room) {
			if (debugMode) {
				t_verify = exp_flag("hztileverify");
				t_fault = t_verify && exp_flag("hztilefault");
				t_ab = exp_flag("hztileab");
				t_prof = exp_flag("hztileprof");
			}
			event_func o = gml_replace(table, "gml_Object_obj_ceiling_tile_Step_0",
				t_prof || t_ab ? tile_timed : tile_event);
			if (o) {
				tile_orig = o;
				tile_on = 1;
			}
		}
		debugPrintf("native ceiling tile Step: %s\n", tile_on ? "installed" : "NOT installed");
	}

	// 3. obj_ceiling_laser Draw
	if (exp_flag("hzlaserdraw0")) {
		debugPrintf("native ceiling laser Draw: off (exp_hzlaserdraw0)\n");
	} else {
		if (vars_ok && gv_ok && yy_compare && yy_bool && yy_int64 && yy_free && yy_choose && draw_set_alpha &&
				draw_set_colour && draw_sprite_ext && sprite_data && inside_screen && update_light_array_ext &&
				draw_laser && draw_fastline_width_col && draw_sprite_recolored && f_random_set_seed && f_randomize &&
				f_draw_get_color && f_draw_get_alpha && fid_random_set_seed && fid_randomize && fid_draw_get_color &&
				fid_draw_get_alpha && functions && current_function && trace_start && profile && epsilon && global &&
				const_true && const_false && const_1_2 && const_col1 && const_col2 && const_2 && const_0 &&
				rng_state && rng_index && room_maxid) {
			if (debugMode) {
				ld_verify = exp_flag("hzlaserdrawverify");
				ld_fault = ld_verify && exp_flag("hzlaserdrawfault");
				ld_ab = exp_flag("hzlaserdrawab");
				ld_prof = exp_flag("hzlaserdrawprof");
			}
			event_func o = gml_replace(table, "gml_Object_obj_ceiling_laser_Draw_0",
				ld_prof || ld_ab ? ldraw_timed : ldraw_event);
			if (o) {
				ldraw_orig = o;
				ldraw_on = 1;
			}
		}
		debugPrintf("native ceiling laser Draw: %s\n", ldraw_on ? "installed" : "NOT installed");
	}

	return laser_on;
}
