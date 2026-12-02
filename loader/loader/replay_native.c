/*
 * replay_native.c
 *
 * Native compact C replay engine for Katana ZERO (APK 1.1.10).
 *
 * Replaces the stock GML replay recorder / player (obj_record Create_0/Step_2/Draw_0,
 * obj_bunker_replaymaster Other_10/Other_4, obj_recordsmoke Create_0/Draw_0, and
 * obj_smokecloud Step_1) with a fixed-pool Structure-of-Arrays + LZ4 engine (replay_store.h):
 * - Zero GML GC heap allocations during gameplay (eliminates the ~15-30 MB/min OOM growth
 *   and 6-8 ms MarkAndSweepGen pauses that forced replays off on PS Vita).
 * - Direct CObjectGM->+0x44 instance traversal with inline inside_camera() culling instead of
 *   35 YYGML_NewWithIterator passes + gml_Script_record_me per-object array allocations
 *   (~0.1 ms/frame vs 1.5-7.5 ms/frame).
 * - Fixed 4 MB LZ4 compressed byte pool holds ~4.5+ minutes of 60 fps gameplay (or ~9 min in
 *   combat30) and all 11 bunker montage rooms; gracefully clamps like global.max_record_frames
 *   if full.
 * - Fixed C smoke-cloud record array (~72 KB) eliminates the 18-28 ms smoke vial burst hitch.
 * - On playback start (level complete or bunker montage), populates exact-length 1D GML
 *   camera_x / camera_y arrays so obj_replay_controller_Other_15 and all ~45 other objects
 *   (trackers, HUD, shaders, cutscenes) work unmodified.
 *
 * Config: replays=1 (default) enables native replay; replays=0 disables replays (katana.c
 * skip path); replays=2 or exp_replaynative0 runs the stock GML replay. exp_replayprof logs
 * per-window timing and compression stats ([REPLAY] line).
 */

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <stdbool.h>

#ifdef REPLAY_NATIVE_TEST
#include "collision_stub.h"
#ifndef KATANA_INTERNAL_H
typedef struct { double val; uint32_t flags; uint32_t kind; } gml_rvalue;
typedef void (*event_func)(void *self, void *other);
typedef struct { const char *name; event_func func; void *unk; } gml_func_entry;
#endif
static inline uint32_t sceKernelGetProcessTimeLow(void) { return 0; }
static inline event_func gml_replace(gml_func_entry *t, const char *n, event_func fn) { (void)t; (void)n; (void)fn; return NULL; }
static int c30_active_stub = 0;
#define c30_active c30_active_stub
static int debugMode_stub = 0;
#define debugMode debugMode_stub
static void *global_obj_stub = NULL;
static void **global_obj_ptr_stub = &global_obj_stub;
#define global_obj_ptr global_obj_ptr_stub
static int current_room_stub = 0;
static int *current_room_ptr_stub = &current_room_stub;
#define current_room current_room_ptr_stub
#else
#include <vitasdk.h>
#include "main.h"
#include "so_util.h"
#include "katana_internal.h"
extern int c30_active;
#endif

#include "replay_store.h"

#define ABI __attribute__((pcs("aapcs")))

/* Verified APK 1.1.10 asset IDs */
enum {
	OBJ_ACTOR                   = 1,
	OBJ_BLOOD                   = 59,
	OBJ_BUNKER_REPLAYMASTER     = 85,
	OBJ_CAMERA                  = 97,
	OBJ_CAT                     = 104,
	OBJ_CEILING_LASER_BULLETS   = 109,
	OBJ_CEILING_LASER           = 111,
	OBJ_CEILING_TILE_DEAD       = 112,
	OBJ_CEILING_TILE            = 114,
	OBJ_CLUBBER                 = 141,
	OBJ_DISCARD                 = 336,
	OBJ_DOOR                    = 343,
	OBJ_DOORDEAD                = 346,
	OBJ_ELEVATOR_DOORS          = 377,
	OBJ_ELEVATOR_GANGSTER       = 378,
	OBJ_ELEVATOR_HAUNTED        = 379,
	OBJ_ELEVATOR_WIDE           = 380,
	OBJ_ENEMY_SLASH             = 405,
	OBJ_ENEMY                   = 407,
	OBJ_ENEMYCORPSE             = 412,
	OBJ_FLAMETHROWER_EXPLOSION  = 437,
	OBJ_FLOOR_TURRET_DEAD       = 446,
	OBJ_FLOOR_TURRET            = 447,
	OBJ_LEVEL_COMPLETE          = 608,
	OBJ_MASTER                  = 648,
	OBJ_MINECART                = 654,
	OBJ_MOTEL_DOOROPEN          = 661,
	OBJ_ONSCREEN_KEYBOARD       = 703,
	OBJ_PANIC_SWITCH            = 715,
	OBJ_PARTICLE                = 717,
	OBJ_PAUSE                   = 720,
	OBJ_PENTHOUSE_DOOR          = 726,
	OBJ_PICKUP                  = 732,
	OBJ_PLAYER                  = 745,
	OBJ_PROJECTILE              = 802,
	OBJ_RECORD                  = 850,
	OBJ_RECORDSMOKE             = 851,
	OBJ_REPLAY_CONTROLLER       = 852,
	OBJ_REPLAY                  = 853,
	OBJ_REWIND                  = 856,
	OBJ_SLASH                   = 909,
	OBJ_SLIDINGDOOR_BASE        = 915,
	OBJ_SPACEMONSTER            = 937,
	OBJ_STOMPER                 = 969,
	OBJ_SWATVAN                 = 986,
	OBJ_WALL_CAM                = 1050,
};

enum {
	SPR_CEILING_GUN             = 283,
	SPR_ELEVATOR_CALL_HAUNTED   = 557,
	SPR_ELEVATOR_CALL           = 558,
	SPR_ELEVATOR_NUMBS_HAUNTED  = 569,
	SPR_ELEVATOR_NUMBS_WIDE     = 571,
	SPR_ELEVATOR_WIDE           = 577,
	SPR_FLOOR_TURRET_TOP        = 635,
	SPR_GANGSTERHURTFLY         = 691,
	SPR_HAUNTED_ELEVATOR        = 816,
	SPR_SLIDING_DOOR            = 1843,
	SPR_SMOKE_APPEAR            = 1848,
	SPR_SMOKE_DISSOLVE          = 1849,
	SPR_SMOKE_LOOP              = 1850,
	SPR_STOMPER_BOTTOM          = 1906,
	SPR_STOMPER_MIDDLE          = 1907,
	SPR_STOMPER_TOP             = 1908,
};

/* spr_hair1..spr_hair11 sprite IDs in APK 1.1.10 (note alphabetical ordering in WAD) */
static const int16_t k_hair_sprites[12] = {
	-1,  /* 0 unused */
	798, /* spr_hair1 */
	801, /* spr_hair2 */
	802, /* spr_hair3 */
	803, /* spr_hair4 */
	804, /* spr_hair5 */
	805, /* spr_hair6 */
	806, /* spr_hair7 */
	807, /* spr_hair8 */
	808, /* spr_hair9 */
	799, /* spr_hair10 */
	800, /* spr_hair11 */
};

enum {
	ROOM_FACTORY_0          = 7,
	ROOM_MOTEL_6            = 20,
	ROOM_PRISON_0_RETURN    = 33,
	ROOM_PRISON_1_RETURN    = 35,
	ROOM_PRISON_2_RETURN    = 37,
	ROOM_PRISON_3_RETURN    = 39,
	ROOM_PRISON_4_RETURN    = 41,
};

enum {
	SND_REWIND = 782, /* 0x30e */
};

/* Exported flag checked by katana.c and fx_rate.c */
int replay_native_active = 0;

/* Runner ABI function pointer types */
typedef gml_rvalue *ABI (*vref_fn)(void *inst, int var_id);
typedef void ABI (*call_legacy_fn)(void *self, void *other, gml_rvalue *res, int argc, int func_id, gml_rvalue **args);
typedef gml_rvalue *ABI (*script_fn)(void *self, void *other, gml_rvalue *res, int argc, gml_rvalue **args);
typedef void ABI (*draw_sprite_ext_fn)(void *self, int sprite, float subimg, float x, float y,
                                       float xs, float ys, float rot, int col, float alpha);
typedef void ABI (*draw_set_colour_fn)(int col);
typedef double ABI (*random_fn)(double range);
typedef void ABI (*free_rvalue_fn)(gml_rvalue *v);
typedef gml_rvalue *ABI (*array_lval_fn)(gml_rvalue *arr, int idx);
typedef void ABI (*var_set_val_fn)(const gml_rvalue *target, int var_id, int idx, gml_rvalue *val);
typedef void ABI (*var_set_direct_fn)(void *inst, int var_id, int idx, gml_rvalue *val);
typedef void ABI (*var_get_val_fn)(const gml_rvalue *target, int var_id, int idx, gml_rvalue *out, int, int);
typedef void ABI (*var_get_builtin_fn)(void *inst, int var_id, int idx, gml_rvalue *out);
typedef int ABI (*bool_rvalue_fn)(const gml_rvalue *v);
typedef int ABI (*object_find_fn)(const char *name);

/* Dynamic object IDs resolved lazily on first room (after game.droid loads) */
static int obj_ids_resolved = 0;
static int obj_id_blink = -1;
static int obj_id_pause = OBJ_PAUSE;
static int obj_id_onscreen_kb = OBJ_ONSCREEN_KEYBOARD;
static object_find_fn fn_object_find;

/* Runner pointers */
static void **g_object_hash;
static const uint32_t *g_inst_change_arr;
static const uint32_t *g_inst_act_deact;
static call_legacy_fn fn_call_legacy;
static draw_sprite_ext_fn fn_draw_sprite_ext;
static draw_set_colour_fn fn_draw_set_colour;
static random_fn fn_random;
static free_rvalue_fn fn_free_rvalue;
static array_lval_fn fn_array_lval;
static var_set_val_fn fn_var_set_val;
static var_set_direct_fn fn_var_set_direct;
static var_get_val_fn fn_var_get_val;
static var_get_builtin_fn fn_var_get_builtin;
static bool_rvalue_fn fn_bool_rvalue;
static script_fn sc_instance_create;
static script_fn sc_draw_minecart;
static script_fn sc_draw_laser;
static script_fn sc_draw_fastline;
static script_fn sc_ai_set_hair;
static script_fn sc_play_sound_basic;
static script_fn sc_ctrl_check_pressed_ext;

/* Original event pointers (used for Destroy/Other_5/Other_4 chaining and fallback) */
static event_func orig_record_create;
static event_func orig_record_step2;
static event_func orig_record_draw;
static event_func orig_recordsmoke_create;
static event_func orig_recordsmoke_draw;
static event_func orig_smokecloud_step1;
static event_func orig_bunker_other10;
static event_func orig_bunker_other4;

/* GML variable descriptors (g_VAR_*, id lives at desc[1]) */
enum {
	V_FRAME, V_FRAME_COUNTER, V_PLAY, V_PLAYBACK_FRAME, V_PLAYBACK_SPD,
	V_REWIND_ACCEL, V_PLAYBACK_COUNTER, V_SKIP_TIMER, V_SKIP, V_PLAYBACK_START,
	V_REWIND, V_LEVEL_COMPLETE, V_COMPLETE_OBJECT_CREATED, V_COMPLETE_OBJECT,
	V_RECORD, V_CURRENT_STATE, V_OBJECT_BUFFER, V_FRAME_BUFFER,
	V_OBJECT_COUNT, V_CAMERA_X, V_CAMERA_Y, V_OBJECT_DATA,
	V_QUEUE_CLEAR_SCREEN, V_BLACKOUT_START_FRAME, V_BLACKOUT_END_FRAME, V_SET,
	V_DRAW_BLEND, V_BLEND_COL, V_CONTROLLER, V_REPLAY_SHADER, V_NO_FOOTAGE,
	V_DEAD_LAYER, V_OVERRIDE_KEY, V_PARENT, V_SLOWDOWN_ALPHA,
	/* Global / external object vars */
	V_BLACKOUT, V_REPLAY_ENABLED, V_NON_TIMED, V_MAX_RECORD_FRAMES, V_FR,
	V_SHOW_BLOOD, V_SLOWDOWN, V_SKIP_REWIND, V_WVIEW, V_HVIEW,
	V_ROUND_CLAMP_CX, V_ROUND_CLAMP_CY, V_CX, V_CY, V_SHAKE_X, V_SHAKE_Y,
	V_GAMEOVER_TIMER, V_IS_DRAGON, V_DRAGON_DASH_STATE, V_INVINCIBLE,
	V_BULLETTIME_TIMER, V_BULLETTIME_MAX, V_CONTROL, V_SCREEN_TAPPED,
	V_VIEW_CURRENT, V_ROOM_WIDTH, V_ROOM_HEIGHT,
	/* Per-recorded-instance vars */
	V_DIR, V_ANIMATION_INDEX, V_ANIMATION_INDEX2, V_DRAW_LAYER,
	V_TIMER, V_MY_FLOOR, V_LIGHT_CALL, V_OFFSET, V_CHANGE, V_ACTIVE,
	V_STRONG, V_ANGLE, V_LENGTH, V_WIDTH, V_FLY_SPRITE, V_HAIR_NB,
	V_RECORDME, V_IN_RECORDING,
	/* Hair drawing vars on obj_record */
	V_HAIR_INDEX, V_HAIR_FRAME, V_HAIR_X, V_HAIR_Y, V_HAIR_DIR, V_HAIR_ANGLE,
	/* Smoke vars */
	V_SMOKE_COUNTER, V_RECORDED, V_RECORDED_SET, V_RECORDED_DEATH,
	V_IN_PLACE, V_DIE, V_RECORD_ID, V_DEST_X, V_DEST_Y,
	/* Bunker replaymaster vars */
	V_LEVEL, V_PLAYBACK, V_LEVEL_LENGTH, V_CAMERA_X_ALL, V_CAMERA_Y_ALL,
	/* Skip keys (global) */
	V_KEY_CONFIRM, V_KEY_ROLL, V_KEY_BACK, V_KEY_INTERACT, V_KEY_JUMP,
	V_KEY_WALK, V_KEY_ATTACK, V_KEY_ITEM, V_KEY_BULLETTIME, V_KEY_ITEMSWAP,
	V_KEY_BLOCK, V_KEY_PAUSE, V_KEY_NEXTITEM, V_KEY_PREVITEM,
	V_KEY_REPLAY_FORWARD, V_KEY_REPLAY_PAUSE, V_KEY_REPLAY_REWIND, V_KEY_REPLAY_EJECT,
	NVARS
};

static const char *const k_var_names[NVARS] = {
	"g_VAR_frame", "g_VAR_frame_counter", "g_VAR_play", "g_VAR_playback_frame", "g_VAR_playback_spd",
	"g_VAR_rewind_accel", "g_VAR_playback_counter", "g_VAR_skip_timer", "g_VAR_skip", "g_VAR_playback_start",
	"g_VAR_rewind", "g_VAR_level_complete", "g_VAR_complete_object_created", "g_VAR_complete_object",
	"g_VAR_record", "g_VAR_current_state", "g_VAR_object_buffer", "g_VAR_frame_buffer",
	"g_VAR_object_count", "g_VAR_camera_x", "g_VAR_camera_y", "g_VAR_object_data",
	"g_VAR_queue_clear_screen", "g_VAR_blackout_start_frame", "g_VAR_blackout_end_frame", "g_VAR_set",
	"g_VAR_draw_blend", "g_VAR_blend_col", "g_VAR_controller", "g_VAR_replay_shader", "g_VAR_no_footage",
	"g_VAR_dead_layer", "g_VAR_override_key", "g_VAR_parent", "g_VAR_slowdown_alpha",
	"g_VAR_blackout", "g_VAR_replay_enabled", "g_VAR_non_timed", "g_VAR_max_record_frames", "g_VAR_fr",
	"g_VAR_show_blood", "g_VAR_slowdown", "g_VAR_skip_rewind", "g_VAR_wview", "g_VAR_hview",
	"g_VAR_round_clamp_cx", "g_VAR_round_clamp_cy", "g_VAR_cx", "g_VAR_cy", "g_VAR_shake_x", "g_VAR_shake_y",
	"g_VAR_gameover_timer", "g_VAR_is_dragon", "g_VAR_dragon_dash_state", "g_VAR_invincible",
	"g_VAR_bullettime_timer", "g_VAR_bullettime_max", "g_VAR_control", "g_VAR_screenTapped",
	"g_VAR_view_current", "g_VAR_room_width", "g_VAR_room_height",
	"g_VAR_dir", "g_VAR_animation_index", "g_VAR_animation_index2", "g_VAR_draw_layer",
	"g_VAR_timer", "g_VAR_my_floor", "g_VAR_light_call", "g_VAR_offset", "g_VAR_change", "g_VAR_active",
	"g_VAR_strong", "g_VAR_angle", "g_VAR_length", "g_VAR_width", "g_VAR_fly_sprite", "g_VAR_hairNb",
	"g_VAR_recordme", "g_VAR_in_recording",
	"g_VAR_hair_index", "g_VAR_hair_frame", "g_VAR_hair_x", "g_VAR_hair_y", "g_VAR_hair_dir", "g_VAR_hair_angle",
	"g_VAR_smoke_counter", "g_VAR_recorded", "g_VAR_recorded_set", "g_VAR_recorded_death",
	"g_VAR_in_place", "g_VAR_die", "g_VAR_record_id", "g_VAR_dest_x", "g_VAR_dest_y",
	"g_VAR_level", "g_VAR_playback", "g_VAR_level_length", "g_VAR_camera_x_all", "g_VAR_camera_y_all",
	"g_VAR_key_confirm", "g_VAR_key_roll", "g_VAR_key_back", "g_VAR_key_interact", "g_VAR_key_jump",
	"g_VAR_key_walk", "g_VAR_key_attack", "g_VAR_key_item", "g_VAR_key_bullettime", "g_VAR_key_itemswap",
	"g_VAR_key_block", "g_VAR_key_pause", "g_VAR_key_nextitem", "g_VAR_key_previtem",
	"g_VAR_key_replay_forward", "g_VAR_key_replay_pause", "g_VAR_key_replay_rewind", "g_VAR_key_replay_eject",
};

static const int *g_vars[NVARS];

/* GML builtin descriptors (g_FUNC_*, id lives at desc[1]) */
enum {
	F_SPRITE_GET_WIDTH, F_SPRITE_GET_HEIGHT, F_SPRITE_GET_NUMBER,
	F_DRAW_SPRITE_PART_EXT, F_GPU_SET_BLENDMODE, F_DRAW_GET_COLOUR,
	F_LAYER_GET_ID_AT_DEPTH, F_LAYER_EXISTS, F_LAYER_DESTROY,
	F_RANDOM_SET_SEED, F_ROOM_GOTO, F_KEYBOARD_CHECK_PRESSED,
	F_VIEW_GET_CAMERA, F_CAMERA_GET_VIEW_WIDTH, F_CAMERA_GET_VIEW_HEIGHT,
	F_CAMERA_SET_VIEW_POS, F_ARRAY_CREATE, F_INSTANCE_EXISTS,
	NFUNCS
};

static const char *const k_func_names[NFUNCS] = {
	"g_FUNC_sprite_get_width", "g_FUNC_sprite_get_height", "g_FUNC_sprite_get_number",
	"g_FUNC_draw_sprite_part_ext", "g_FUNC_gpu_set_blendmode", "g_FUNC_draw_get_colour",
	"g_FUNC_layer_get_id_at_depth", "g_FUNC_layer_exists", "g_FUNC_layer_destroy",
	"g_FUNC_random_set_seed", "g_FUNC_room_goto", "g_FUNC_keyboard_check_pressed",
	"g_FUNC_view_get_camera", "g_FUNC_camera_get_view_width", "g_FUNC_camera_get_view_height",
	"g_FUNC_camera_set_view_pos", "g_FUNC_array_create", "g_FUNC_instance_exists",
};

static const int *g_funcs[NFUNCS];

/* Backing store (allocated lazily on first obj_record_Create_0) */
static replay_store_t *g_store;
static uint8_t *g_pool;
static uint8_t *g_soa_scratch;
static int g_store_failed;

/* Active playback state */
static int g_playback_slot = 0;         /* 0 = current room, 1..11 = bunker slot */
static int g_playback_c30_doubled = 0;  /* 1 when playing a 30 Hz bunker slot at 60 Hz */
static int g_last_bunker_cam_slot = -1; /* last bunker slot whose GML camera_x_all/y_all was populated */
static int g_camera_arrays_populated = 0;

/* Sprite dimension cache (2237 sprites max) */
#define SPR_CACHE_MAX 2560
static int16_t g_spr_w[SPR_CACHE_MAX];
static int16_t g_spr_h[SPR_CACHE_MAX];
static int16_t g_spr_n[SPR_CACHE_MAX];

/* Profiling counters */
static int g_replay_prof;
static uint32_t g_prof_rec_us, g_prof_rec_frames, g_prof_rec_objs;
static uint32_t g_prof_draw_us, g_prof_draw_frames;

/* ---------------- Low-level memory / RValue helpers ---------------- */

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

static inline void wr_i32(void *p, size_t off, int32_t v) {
	memcpy((uint8_t *)p + off, &v, 4);
}

static inline gml_rvalue rv_real(double v) {
	gml_rvalue r = { v, 0, 0 };
	return r;
}

static inline gml_rvalue rv_bool(int b) {
	gml_rvalue r = { b ? 1.0 : 0.0, 0, 13 };
	return r;
}

static inline gml_rvalue rv_undef(void) {
	gml_rvalue r = { 0.0, 0, 5 };
	return r;
}

static inline gml_rvalue rv_ref(int id, uint32_t ref_type) {
	gml_rvalue r = { 0.0, 0, 15 };
	uint32_t u[2] = { (uint32_t)id, ref_type };
	memcpy(&r.val, u, 8);
	return r;
}

static inline void rv_free(gml_rvalue *v) {
	if (v && ((1u << (v->kind & 31)) & 0x46u)) {
		if (fn_free_rvalue)
			fn_free_rvalue(v);
	}
	if (v) {
		v->val = 0.0;
		v->flags = 0;
		v->kind = 5;
	}
}

static inline gml_rvalue *vget_r(void *obj, int vidx) {
	if (!obj || !g_vars[vidx])
		return NULL;
	vref_fn fn = (*(vref_fn **)obj)[2];
	return fn(obj, g_vars[vidx][1]);
}

static inline gml_rvalue *vget_w(void *obj, int vidx) {
	if (!obj || !g_vars[vidx])
		return NULL;
	vref_fn fn = (*(vref_fn **)obj)[3];
	return fn(obj, g_vars[vidx][1]);
}

static inline double rv_as_double(const gml_rvalue *v, double def) {
	if (!v)
		return def;
	uint32_t k = v->kind & 0xffffffu;
	if (k == 0 || k == 13)
		return v->val;
	if (k == 7) {
		int32_t iv;
		memcpy(&iv, &v->val, 4);
		return (double)iv;
	}
	if (k == 10) {
		int64_t iv;
		memcpy(&iv, &v->val, 8);
		return (double)iv;
	}
	if (k == 15) {
		int32_t iv;
		memcpy(&iv, &v->val, 4);
		return (double)iv;
	}
	return def;
}

static inline int rv_as_bool(const gml_rvalue *v) {
	if (!v)
		return 0;
	uint32_t k = v->kind & 0xffffffu;
	if (k == 0 || k == 13)
		return v->val > 0.5;
	if (k == 5 || k == 0xffffffu)
		return 0;
	return fn_bool_rvalue ? fn_bool_rvalue(v) : 0;
}

static inline double inst_num(void *obj, int vidx, double def) {
	return rv_as_double(vget_r(obj, vidx), def);
}

static inline int inst_bool(void *obj, int vidx) {
	return rv_as_bool(vget_r(obj, vidx));
}

static inline double glob_num(int vidx, double def) {
	return (global_obj_ptr && *global_obj_ptr) ? inst_num(*global_obj_ptr, vidx, def) : def;
}

static inline int glob_bool(int vidx) {
	return (global_obj_ptr && *global_obj_ptr) ? inst_bool(*global_obj_ptr, vidx) : 0;
}

static inline void inst_set_real(void *obj, int vidx, double val) {
	gml_rvalue *slot = vget_w(obj, vidx);
	if (!slot)
		return;
	if ((1u << (slot->kind & 31)) & 0x46u)
		rv_free(slot);
	slot->val = val;
	slot->flags = 0;
	slot->kind = 0;
}

static inline void inst_set_bool(void *obj, int vidx, int b) {
	gml_rvalue *slot = vget_w(obj, vidx);
	if (!slot)
		return;
	if ((1u << (slot->kind & 31)) & 0x46u)
		rv_free(slot);
	slot->val = b ? 1.0 : 0.0;
	slot->flags = 0;
	slot->kind = 13;
}

static inline void inst_set_rv(void *obj, int vidx, const gml_rvalue *src) {
	if (!obj || !g_vars[vidx] || !src)
		return;
	if (fn_var_set_direct) {
		gml_rvalue copy = *src;
		fn_var_set_direct(obj, g_vars[vidx][1], (int)0x80000000, &copy);
		return;
	}
	gml_rvalue *slot = vget_w(obj, vidx);
	if (!slot)
		return;
	if ((1u << (slot->kind & 31)) & 0x46u)
		rv_free(slot);
	*slot = *src;
}

static inline gml_rvalue call_func(void *self, void *other, int fidx, int argc, gml_rvalue *args) {
	gml_rvalue res = rv_undef();
	if (!fn_call_legacy || !g_funcs[fidx])
		return res;
	gml_rvalue *ptrs[16];
	for (int i = 0; i < argc && i < 16; i++)
		ptrs[i] = &args[i];
	fn_call_legacy(self, other, &res, argc, g_funcs[fidx][1], ptrs);
	return res;
}

static inline gml_rvalue call_script(script_fn sc, void *self, void *other, int argc, gml_rvalue *args) {
	gml_rvalue res = rv_undef();
	if (!sc)
		return res;
	gml_rvalue *ptrs[8];
	for (int i = 0; i < argc && i < 8; i++)
		ptrs[i] = &args[i];
	sc(self, other, &res, argc, ptrs);
	return res;
}

/* ---------------- CObjectGM direct instance lookup ---------------- */

static void *find_cobject(int obj_id) {
	if (!g_object_hash || !*g_object_hash || obj_id < 0)
		return NULL;
	const void *h = *g_object_hash;
	uintptr_t buckets = (uintptr_t)rd_u32(h, 0);
	if (!buckets)
		return NULL;
	uint32_t mask = rd_u32(h, 4);
	uintptr_t node = (uintptr_t)rd_u32((const void *)buckets, ((uint32_t)obj_id & mask) * 8u);
	for (unsigned trips = 0; node && trips < 4096; trips++) {
		if ((int)rd_u32((const void *)node, 8) == obj_id)
			return (void *)(uintptr_t)rd_u32((const void *)node, 12);
		node = (uintptr_t)rd_u32((const void *)node, 4);
	}
	return NULL;
}

/* Check if a CInstance* is a descendant of CObjectGM* target_obj (via CInstance+0x68 CObjectGM*, parent at +0x64? Wait:
 * YYGML_NewWithIteratorEx reads obj->+0x64 as id and checks parent chain via CObjectGM->+0x68; for safety we check
 * exact object_index match or walk CObjectGM list which already includes all children). */
static inline int inst_is_active(const void *inst) {
	return (rd_u32(inst, 0x7c) & 0x100007u) == 4u;
}

static void *first_active_instance(int obj_id) {
	void *cobj = find_cobject(obj_id);
	if (!cobj)
		return NULL;
	uintptr_t node = (uintptr_t)rd_u32(cobj, 0x44);
	for (unsigned trips = 0; node && trips < 8192; trips++) {
		void *inst = (void *)(uintptr_t)rd_u32((const void *)node, 8);
		if (!inst)
			break;
		if (inst_is_active(inst))
			return inst;
		node = (uintptr_t)rd_u32((const void *)node, 0);
	}
	return NULL;
}

static inline int obj_exists(int obj_id) {
	return obj_id >= 0 && first_active_instance(obj_id) != NULL;
}

/* ---------------- Lazy pool allocation ---------------- */

static int ensure_store(void) {
	if (!obj_ids_resolved && fn_object_find) {
		obj_ids_resolved = 1;
		int id = fn_object_find("obj_blink");
		if (id >= 0) obj_id_blink = id;
		id = fn_object_find("obj_pause");
		if (id >= 0) obj_id_pause = id;
		id = fn_object_find("obj_onScreenKeyboard");
		if (id >= 0) obj_id_onscreen_kb = id;
	}
	if (g_store)
		return 1;
	if (g_store_failed)
		return 0;
	uint32_t soa_cap = replay_max_soa_size() + 64u;
	replay_store_t *st = (replay_store_t *)calloc(1, sizeof(replay_store_t));
	uint8_t *pool = (uint8_t *)malloc(REPLAY_POOL_DEFAULT_SIZE);
	uint8_t *scratch = (uint8_t *)malloc(soa_cap);
	if (!st || !pool || !scratch) {
		free(st);
		free(pool);
		free(scratch);
		g_store_failed = 1;
		debugPrintf("replay_native: pool allocation failed (%u + %u + %u bytes)\n",
			(unsigned)sizeof(replay_store_t), (unsigned)REPLAY_POOL_DEFAULT_SIZE, (unsigned)soa_cap);
		return 0;
	}
	g_store = st;
	g_pool = pool;
	g_soa_scratch = scratch;
	replay_store_init(g_store, g_pool, REPLAY_POOL_DEFAULT_SIZE, g_soa_scratch, soa_cap);
	debugPrintf("replay_native: allocated %.2f MB fixed pool (+%.1f KB staging/cache)\n",
		REPLAY_POOL_DEFAULT_SIZE / (1024.0f * 1024.0f),
		(sizeof(replay_store_t) + soa_cap) / 1024.0f);
	return 1;
}

/* ---------------- Sprite metric cache ---------------- */

static int cached_sprite_w(void *self, void *other, int spr) {
	if (spr < 0)
		return 0;
	if (spr < SPR_CACHE_MAX && g_spr_w[spr] > 0)
		return g_spr_w[spr];
	gml_rvalue a = rv_real((double)spr);
	gml_rvalue r = call_func(self, other, F_SPRITE_GET_WIDTH, 1, &a);
	int w = (int)rv_as_double(&r, 0.0);
	if (spr < SPR_CACHE_MAX && w > 0)
		g_spr_w[spr] = (int16_t)w;
	return w;
}

static int cached_sprite_h(void *self, void *other, int spr) {
	if (spr < 0)
		return 0;
	if (spr < SPR_CACHE_MAX && g_spr_h[spr] > 0)
		return g_spr_h[spr];
	gml_rvalue a = rv_real((double)spr);
	gml_rvalue r = call_func(self, other, F_SPRITE_GET_HEIGHT, 1, &a);
	int h = (int)rv_as_double(&r, 0.0);
	if (spr < SPR_CACHE_MAX && h > 0)
		g_spr_h[spr] = (int16_t)h;
	return h;
}

static int cached_sprite_n(void *self, void *other, int spr) {
	if (spr < 0)
		return 0;
	if (spr < SPR_CACHE_MAX && g_spr_n[spr] > 0)
		return g_spr_n[spr];
	gml_rvalue a = rv_real((double)spr);
	gml_rvalue r = call_func(self, other, F_SPRITE_GET_NUMBER, 1, &a);
	int n = (int)rv_as_double(&r, 0.0);
	if (spr < SPR_CACHE_MAX && n > 0)
		g_spr_n[spr] = (int16_t)n;
	return n;
}

/* ---------------- GML 1D camera array population ---------------- */

/* Build a 1D GML array of length `len` via F_ArrayCreate and fill it with doubles from slot's camera track.
 * If `double_c30` is set, exposes length `2 * raw_len` with entry k = raw[k/2]. */
static gml_rvalue build_camera_gml_array(void *self, void *other, int slot, int is_y, int double_c30) {
	int raw_len = g_store->slots[slot].frame_count;
	int out_len = double_c30 ? raw_len * 2 : raw_len;
	if (out_len <= 0)
		out_len = 1;
	gml_rvalue args[2] = { rv_real((double)out_len), rv_real(0.0) };
	gml_rvalue arr = call_func(self, other, F_ARRAY_CREATE, 2, args);
	if (!fn_array_lval || raw_len <= 0)
		return arr;
	for (int f = 0; f < raw_len; f++) {
		float cx = 0.0f, cy = 0.0f;
		replay_store_get_camera(g_store, slot, f, &cx, &cy);
		double val = is_y ? (double)cy : (double)cx;
		if (double_c30) {
			gml_rvalue *e0 = fn_array_lval(&arr, f * 2);
			gml_rvalue *e1 = fn_array_lval(&arr, f * 2 + 1);
			if (e0) { e0->val = val; e0->flags = 0; e0->kind = 0; }
			if (e1) { e1->val = val; e1->flags = 0; e1->kind = 0; }
		} else {
			gml_rvalue *e = fn_array_lval(&arr, f);
			if (e) { e->val = val; e->flags = 0; e->kind = 0; }
		}
	}
	return arr;
}

static void populate_record_camera_arrays(void *self, void *other, int slot, int double_c30) {
	int raw_len = g_store->slots[slot].frame_count;
	int out_len = double_c30 ? raw_len * 2 : raw_len;
	if (fn_var_set_direct && g_vars[V_CAMERA_X] && g_vars[V_CAMERA_Y] && out_len > 0) {
		/* Fill from highest index down to 0 so Variable_SetValue_Direct allocates once
		 * and registers the runner's GC write barrier on self->camera_x / camera_y. */
		int vid_x = g_vars[V_CAMERA_X][1];
		int vid_y = g_vars[V_CAMERA_Y][1];
		for (int f = raw_len - 1; f >= 0; f--) {
			float cx = 0.0f, cy = 0.0f;
			replay_store_get_camera(g_store, slot, f, &cx, &cy);
			gml_rvalue rx = rv_real((double)cx);
			gml_rvalue ry = rv_real((double)cy);
			if (double_c30) {
				fn_var_set_direct(self, vid_x, f * 2 + 1, &rx);
				fn_var_set_direct(self, vid_x, f * 2, &rx);
				fn_var_set_direct(self, vid_y, f * 2 + 1, &ry);
				fn_var_set_direct(self, vid_y, f * 2, &ry);
			} else {
				fn_var_set_direct(self, vid_x, f, &rx);
				fn_var_set_direct(self, vid_y, f, &ry);
			}
		}
	} else {
		gml_rvalue cx_arr = build_camera_gml_array(self, other, slot, 0, double_c30);
		gml_rvalue cy_arr = build_camera_gml_array(self, other, slot, 1, double_c30);
		inst_set_rv(self, V_CAMERA_X, &cx_arr);
		inst_set_rv(self, V_CAMERA_Y, &cy_arr);
		rv_free(&cx_arr);
		rv_free(&cy_arr);
	}
	g_camera_arrays_populated = 1;
}

/* ---------------- Recording (obj_record Create_0 & Step_2) ---------------- */

static void native_record_create(void *self, void *other) {
	(void)other;
	if (!ensure_store()) {
		orig_record_create(self, other);
		return;
	}
	/* If bunker replaymaster is no longer alive, reclaim any leftover bunker slots */
	if (g_store->bunker_pool_used > 0 && !obj_exists(OBJ_BUNKER_REPLAYMASTER))
		replay_store_reset_all(g_store);
	else
		replay_store_reset_room(g_store);

	g_playback_slot = 0;
	g_playback_c30_doubled = 0;
	g_camera_arrays_populated = 0;

	/* Exact scalar initializations of obj_record_Create_0 (without allocating 400 KB GML arrays) */
	inst_set_real(self, V_FRAME, 0.0);
	inst_set_real(self, V_FRAME_COUNTER, 0.0);
	inst_set_bool(self, V_PLAY, 0);
	inst_set_real(self, V_PLAYBACK_FRAME, 0.0);
	inst_set_real(self, V_PLAYBACK_SPD, 1.0);
	inst_set_real(self, V_REWIND_ACCEL, 0.0);
	inst_set_real(self, V_PLAYBACK_COUNTER, 0.0);
	inst_set_real(self, V_SKIP_TIMER, 0.0);
	inst_set_real(self, V_SKIP, 0.0);
	inst_set_bool(self, V_PLAYBACK_START, 0);
	inst_set_bool(self, V_REWIND, 1);
	inst_set_bool(self, V_LEVEL_COMPLETE, 0);
	inst_set_bool(self, V_COMPLETE_OBJECT_CREATED, 0);
	inst_set_real(self, V_COMPLETE_OBJECT, -1.0);
	inst_set_bool(self, V_RECORD, 1);
	inst_set_real(self, V_CURRENT_STATE, 0.0);
	inst_set_real(self, V_OBJECT_BUFFER, 100.0);
	inst_set_real(self, V_FRAME_BUFFER, 10000.0);
	inst_set_real(self, V_OBJECT_COUNT, 0.0);
	inst_set_real(self, V_CAMERA_X, 0.0);
	inst_set_real(self, V_CAMERA_Y, 0.0);
	inst_set_real(self, V_OBJECT_DATA, 0.0);
	inst_set_bool(self, V_QUEUE_CLEAR_SCREEN, 0);
	inst_set_real(self, V_BLACKOUT_START_FRAME, -1.0);
	inst_set_real(self, V_BLACKOUT_END_FRAME, -1.0);
	inst_set_bool(self, V_SET, 0);
}

/* Inline inside_camera(margin): matches gml_Script_inside_camera */
typedef struct {
	int has_cam;
	double cx, cy, wv, hv;
} cam_bounds_t;

static inline int inside_cam(const cam_bounds_t *cb, double x, double y, double margin) {
	if (!cb->has_cam)
		return 0;
	return x >= cb->cx - margin && x <= cb->cx + cb->wv + margin &&
	       y >= cb->cy - margin && y <= cb->cy + cb->hv + margin;
}

/* Capture one instance into frame buffer, matching gml_Script_record_me(type) */
static inline void capture_instance(void *inst, int type, int room_id, replay_obj_t *buf, int *count) {
	if (*count >= REPLAY_MAX_FRAME_OBJS)
		return;
	float x = rd_f32(inst, 0xb8);
	float y = rd_f32(inst, 0xbc);
	float dir = (float)inst_num(inst, V_DIR, 1.0);
	float angle = rd_f32(inst, 0xac); /* image_angle */
	int16_t sprite = (int16_t)rd_i32(inst, 0x88); /* sprite_index */
	float anim = (float)inst_num(inst, V_ANIMATION_INDEX, 0.0);

	if (room_id == ROOM_MOTEL_6 && (int)inst_num(inst, V_DRAW_LAYER, 0.0) == 1)
		y -= 14.0f;

	switch (type) {
	case 4:
	case 99: {
		double t = inst_num(inst, V_TIMER, 999.0);
		dir = (t < 24.0) ? (float)inst_num(inst, V_MY_FLOOR, 0.0) : 0.0f;
		angle = (float)inst_num(inst, V_LIGHT_CALL, 0.0);
		break;
	}
	case 5:
		dir = (float)inst_num(inst, V_OFFSET, 0.0);
		break;
	case 2:
	case 7:
		if (inst_bool(inst, V_CHANGE))
			angle -= 180.0f;
		break;
	case 6:
		anim = inst_bool(inst, V_ACTIVE) ? 1.0f : 0.0f;
		dir = rd_f32(inst, 0xa8); /* image_yscale */
		angle = inst_bool(inst, V_STRONG) ? 1.0f : 0.0f;
		break;
	case 3:
		angle = (float)inst_num(inst, V_ANGLE, 0.0);
		break;
	case 11:
		angle = (float)inst_num(inst, V_OFFSET, 0.0);
		break;
	case 13:
		angle = (float)inst_num(inst, V_ANIMATION_INDEX2, 0.0);
		dir = (float)inst_num(inst, V_LENGTH, 1.0);
		break;
	case 15:
	case 16:
		angle = (float)inst_num(inst, V_ANGLE, 0.0);
		sprite = (int16_t)inst_num(inst, V_WIDTH, 0.0);
		break;
	default:
		break;
	}

	replay_obj_t *o = &buf[(*count)++];
	o->x = x;
	o->y = y;
	o->dir = dir;
	o->angle = angle;
	o->anim = anim;
	o->sprite = sprite;
	o->type = (uint16_t)type;
}

/* Record pass descriptor matching the exact 35 with-loops of obj_record_Step_2 */
enum {
	PASS_NORMAL = 0,
	PASS_STOMPER,
	PASS_ELEV_DOOR_BACK,   /* depth == 4 */
	PASS_ELEV_DOOR_FRONT,  /* depth == -12 */
	PASS_GANGSTER_HAIR,    /* fly_sprite == 691 ? 200 + hairNb : 9 */
	PASS_NO_CULL,
	PASS_LASER_RECORDME,   /* if (recordme) */
	PASS_FLAME_IN_REC,     /* if (in_recording) */
};

typedef struct {
	int16_t obj_id;
	uint8_t type;
	uint8_t mode;
	int16_t margin;
	int8_t  cond; /* 0=always, 1=room!=7, 2=global.show_blood */
} rec_pass_t;

static const rec_pass_t k_rec_passes[] = {
	{ OBJ_STOMPER,                13, PASS_STOMPER,         0,   0 },
	{ OBJ_MINECART,               15, PASS_NORMAL,          50,  0 },
	{ OBJ_PENTHOUSE_DOOR,         10, PASS_NORMAL,          50,  0 },
	{ OBJ_PANIC_SWITCH,            9, PASS_NORMAL,          50,  0 },
	{ OBJ_DOOR,                    9, PASS_NORMAL,          50,  0 },
	{ OBJ_DOORDEAD,                9, PASS_NORMAL,          50,  0 },
	{ OBJ_CAT,                     9, PASS_NORMAL,          50,  0 },
	{ OBJ_MOTEL_DOOROPEN,          9, PASS_NORMAL,          50,  0 },
	{ OBJ_ELEVATOR_WIDE,           4, PASS_NORMAL,          150, 0 },
	{ OBJ_ELEVATOR_HAUNTED,       99, PASS_NORMAL,          150, 0 },
	{ OBJ_ELEVATOR_GANGSTER,       9, PASS_NORMAL,          50,  0 },
	{ OBJ_ELEVATOR_DOORS,          5, PASS_ELEV_DOOR_BACK,  150, 0 },
	{ OBJ_PARTICLE,                9, PASS_NORMAL,          50,  1 },
	{ OBJ_WALL_CAM,                9, PASS_NORMAL,          50,  0 },
	{ OBJ_SLIDINGDOOR_BASE,       11, PASS_NORMAL,          50,  0 },
	{ OBJ_CEILING_TILE,            9, PASS_NORMAL,          50,  0 },
	{ OBJ_CEILING_TILE_DEAD,       9, PASS_NORMAL,          50,  0 },
	{ OBJ_ENEMYCORPSE,             9, PASS_GANGSTER_HAIR,   50,  0 },
	{ OBJ_BLOOD,                   1, PASS_NORMAL,          50,  2 },
	{ OBJ_PROJECTILE,              8, PASS_NORMAL,          50,  0 },
	{ OBJ_DISCARD,                 8, PASS_NORMAL,          50,  0 },
	{ OBJ_PICKUP,                  8, PASS_NORMAL,          50,  0 },
	{ OBJ_FLOOR_TURRET,            3, PASS_NO_CULL,         0,   0 },
	{ OBJ_FLOOR_TURRET_DEAD,       9, PASS_NORMAL,          50,  0 },
	{ OBJ_SWATVAN,                 9, PASS_NORMAL,          100, 0 },
	{ OBJ_ACTOR,                   9, PASS_NORMAL,          50,  0 },
	{ OBJ_SPACEMONSTER,            9, PASS_NORMAL,          50,  0 },
	{ OBJ_CLUBBER,                 9, PASS_NORMAL,          50,  0 },
	{ OBJ_ENEMY,                   9, PASS_GANGSTER_HAIR,   50,  0 },
	{ OBJ_PLAYER,                  0, PASS_NORMAL,          50,  0 },
	{ OBJ_SLASH,                   2, PASS_NORMAL,          50,  0 },
	{ OBJ_ENEMY_SLASH,             7, PASS_NORMAL,          50,  0 },
	{ OBJ_CEILING_LASER,           6, PASS_LASER_RECORDME,  0,   0 },
	{ OBJ_CEILING_LASER_BULLETS,   6, PASS_LASER_RECORDME,  0,   0 },
	{ OBJ_FLAMETHROWER_EXPLOSION, 17, PASS_FLAME_IN_REC,    0,   0 },
	{ OBJ_ELEVATOR_DOORS,          5, PASS_ELEV_DOOR_FRONT, 150, 0 },
	{ OBJ_MINECART,               16, PASS_NORMAL,          50,  0 },
};
#define N_REC_PASSES ((int)(sizeof(k_rec_passes) / sizeof(k_rec_passes[0])))

static void run_rec_pass(const rec_pass_t *p, const cam_bounds_t *cb, int room_id, replay_obj_t *buf, int *count) {
	void *cobj = find_cobject(p->obj_id);
	if (!cobj)
		return;
	uintptr_t node = (uintptr_t)rd_u32(cobj, 0x44);
	if (!node)
		return;

	for (unsigned trips = 0; node && trips < 4096 && *count < REPLAY_MAX_FRAME_OBJS; trips++) {
		void *inst = (void *)(uintptr_t)rd_u32((const void *)node, 8);
		node = (uintptr_t)rd_u32((const void *)node, 0);
		if (!inst || !inst_is_active(inst))
			continue;

		float x = rd_f32(inst, 0xb8);
		float y = rd_f32(inst, 0xbc);

		switch (p->mode) {
		case PASS_NORMAL:
			if (inside_cam(cb, x, y, (double)p->margin))
				capture_instance(inst, p->type, room_id, buf, count);
			break;
		case PASS_STOMPER:
			if ((rd_u32(inst, 0x7c) & 0x10u) != 0) {
				double m = (double)rd_f32(inst, 0xa8) * 32.0;
				if (inside_cam(cb, x, y, m))
					capture_instance(inst, p->type, room_id, buf, count);
			}
			break;
		case PASS_ELEV_DOOR_BACK:
			if (rd_f32(inst, 0x180) == 4.0f && inside_cam(cb, x, y, (double)p->margin))
				capture_instance(inst, p->type, room_id, buf, count);
			break;
		case PASS_ELEV_DOOR_FRONT:
			if (rd_f32(inst, 0x180) == -12.0f && inside_cam(cb, x, y, (double)p->margin))
				capture_instance(inst, p->type, room_id, buf, count);
			break;
		case PASS_GANGSTER_HAIR:
			if (inside_cam(cb, x, y, (double)p->margin)) {
				int t = p->type;
				if ((int)inst_num(inst, V_FLY_SPRITE, -1.0) == SPR_GANGSTERHURTFLY) {
					int h = (int)inst_num(inst, V_HAIR_NB, 1.0);
					t = 200 + h;
				}
				capture_instance(inst, t, room_id, buf, count);
			}
			break;
		case PASS_NO_CULL:
			capture_instance(inst, p->type, room_id, buf, count);
			break;
		case PASS_LASER_RECORDME:
			if (inst_bool(inst, V_RECORDME))
				capture_instance(inst, p->type, room_id, buf, count);
			break;
		case PASS_FLAME_IN_REC:
			if (inst_bool(inst, V_IN_RECORDING))
				capture_instance(inst, p->type, room_id, buf, count);
			break;
		}
	}
}

static void native_record_step2(void *self, void *other) {
	if (!g_store) {
		orig_record_step2(self, other);
		return;
	}
	/* L1: if (play == 0 && obj_master.gameover_timer < 60 && record) */
	if (inst_num(self, V_PLAY, 1.0) != 0.0)
		return;
	void *master = first_active_instance(OBJ_MASTER);
	if (master && inst_num(master, V_GAMEOVER_TIMER, 0.0) >= 60.0)
		return;
	if (!inst_bool(self, V_RECORD))
		return;

	/* L3-9: first-tick blackout check */
	if (!inst_bool(self, V_SET)) {
		if (glob_bool(V_BLACKOUT))
			inst_set_real(self, V_BLACKOUT_START_FRAME, 0.0);
		inst_set_bool(self, V_SET, 1);
	}

	/* L12: if (global.replay_enabled && !global.non_timed) */
	if (!glob_bool(V_REPLAY_ENABLED) || glob_bool(V_NON_TIMED))
		return;

	double max_frames = glob_num(V_MAX_RECORD_FRAMES, 20000.0);
	int cur_frame = (int)inst_num(self, V_FRAME, 0.0);
	if (cur_frame > (int)max_frames) {
		cur_frame = (int)max_frames;
		inst_set_real(self, V_FRAME, (double)cur_frame);
	}

	double fr = glob_num(V_FR, 1.0);
	double fc = inst_num(self, V_FRAME_COUNTER, 0.0);
	int room_id = current_room ? *current_room : -1;

	if (fr == 0.0) {
		if (!obj_exists(obj_id_blink) && !obj_exists(obj_id_pause) && room_id != ROOM_FACTORY_0)
			fc += 1.0;
	} else {
		fc += fr;
	}

	if (fc < 1.0) {
		fc += fr;
		inst_set_real(self, V_FRAME_COUNTER, fc);
		return;
	}
	fc -= 1.0;
	inst_set_real(self, V_FRAME_COUNTER, fc);

	/* If pool is full or at max_record_frames, clamp cleanly without overwriting */
	if (g_store->slots[0].full || g_store->slots[0].frame_count >= (int)max_frames)
		return;

	uint32_t t0 = g_replay_prof ? sceKernelGetProcessTimeLow() : 0;

	/* Prepare camera bounds once for all 35 passes */
	void *cam_inst = first_active_instance(OBJ_CAMERA);
	cam_bounds_t cb;
	cb.has_cam = (cam_inst != NULL);
	if (cam_inst) {
		cb.cx = inst_num(cam_inst, V_ROUND_CLAMP_CX, 0.0);
		cb.cy = inst_num(cam_inst, V_ROUND_CLAMP_CY, 0.0);
		cb.wv = glob_num(V_WVIEW, 640.0);
		cb.hv = glob_num(V_HVIEW, 360.0);
	} else {
		cb.cx = cb.cy = 0.0;
		cb.wv = 640.0;
		cb.hv = 360.0;
	}

	int show_blood = glob_bool(V_SHOW_BLOOD);
	static replay_obj_t frame_objs[REPLAY_MAX_FRAME_OBJS];
	int n_objs = 0;

	for (int i = 0; i < N_REC_PASSES; i++) {
		const rec_pass_t *p = &k_rec_passes[i];
		if (p->cond == 1 && room_id == ROOM_FACTORY_0)
			continue;
		if (p->cond == 2 && !show_blood)
			continue;
		run_rec_pass(p, &cb, room_id, frame_objs, &n_objs);
	}

	/* Compute camera_x / camera_y for this frame (L292-305) */
	float cam_x = 0.0f, cam_y = 0.0f;
	int dragon_freeze = 0;
	void *player = first_active_instance(OBJ_PLAYER);
	if (player && cur_frame > 0 && inst_bool(player, V_IS_DRAGON) &&
	    inst_num(player, V_DRAGON_DASH_STATE, 0.0) == 1.0 && !inst_bool(player, V_INVINCIBLE)) {
		dragon_freeze = replay_store_get_camera(g_store, 0, g_store->slots[0].frame_count - 1, &cam_x, &cam_y);
	}

	if (!dragon_freeze && cam_inst) {
		double vw = cb.wv, vh = cb.hv;
		gml_rvalue vc = rv_real(0.0);
		gml_rvalue cam_rv = call_func(self, other, F_VIEW_GET_CAMERA, 1, &vc);
		gml_rvalue vw_rv = call_func(self, other, F_CAMERA_GET_VIEW_WIDTH, 1, &cam_rv);
		gml_rvalue vh_rv = call_func(self, other, F_CAMERA_GET_VIEW_HEIGHT, 1, &cam_rv);
		double gv_w = rv_as_double(&vw_rv, 0.0);
		double gv_h = rv_as_double(&vh_rv, 0.0);
		if (gv_w > 0.0) vw = gv_w;
		if (gv_h > 0.0) vh = gv_h;

		/* Read room_width / room_height via Variable_GetBuiltIn_Direct (matching record_step2 L6644) */
		gml_rvalue rw_rv = rv_undef(), rh_rv = rv_undef();
		if (fn_var_get_builtin && g_vars[V_ROOM_WIDTH] && g_vars[V_ROOM_HEIGHT]) {
			fn_var_get_builtin(self, g_vars[V_ROOM_WIDTH][1], (int)0x80000000, &rw_rv);
			fn_var_get_builtin(self, g_vars[V_ROOM_HEIGHT][1], (int)0x80000000, &rh_rv);
		}
		double rw = rv_as_double(&rw_rv, vw + 32.0);
		double rh = rv_as_double(&rh_rv, vh + 32.0);

		double rx = floor(inst_num(cam_inst, V_CX, 0.0) + 0.5);
		double ry = floor(inst_num(cam_inst, V_CY, 0.0) + 0.5) - 50.0;
		double min_x = vw * 0.5 + 16.0;
		double max_x = rw - vw * 0.5 - 16.0;
		double min_y = vh * 0.5 + 16.0;
		double max_y = rh - vh * 0.5 - 16.0;
		if (max_x < min_x) max_x = min_x;
		if (max_y < min_y) max_y = min_y;
		if (rx < min_x) rx = min_x; else if (rx > max_x) rx = max_x;
		if (ry < min_y) ry = min_y; else if (ry > max_y) ry = max_y;
		cam_x = (float)(rx + inst_num(cam_inst, V_SHAKE_X, 0.0));
		cam_y = (float)(ry + inst_num(cam_inst, V_SHAKE_Y, 0.0));
	}

	if (c30_active)
		g_store->slots[0].was_c30 = 1;

	int fidx = replay_store_append_frame(g_store, frame_objs, n_objs, cam_x, cam_y);
	if (fidx >= 0) {
		int next_f = g_store->slots[0].frame_count;
		inst_set_real(self, V_FRAME, (double)next_f);
		inst_set_real(self, V_PLAYBACK_FRAME, (double)(next_f - 1));
		inst_set_real(self, V_PLAYBACK_COUNTER, (double)(next_f - 1));
	}

	if (g_replay_prof) {
		g_prof_rec_us += sceKernelGetProcessTimeLow() - t0;
		g_prof_rec_frames++;
		g_prof_rec_objs += (uint32_t)n_objs;
	}
}

/* ---------------- Playback Drawing (obj_record Draw_0) ---------------- */

static void draw_sprite_part_ext_call(void *self, void *other, int spr, int subimg,
                                      double left, double top, double w, double h,
                                      double x, double y, double xs, double ys, int col, double alpha) {
	gml_rvalue a[12] = {
		rv_real((double)spr), rv_real((double)subimg),
		rv_real(left), rv_real(top), rv_real(w), rv_real(h),
		rv_real(x), rv_real(y), rv_real(xs), rv_real(ys),
		rv_real((double)col), rv_real(alpha),
	};
	call_func(self, other, F_DRAW_SPRITE_PART_EXT, 12, a);
}

static void set_blendmode(void *self, void *other, int bm) {
	gml_rvalue a = rv_real((double)bm);
	call_func(self, other, F_GPU_SET_BLENDMODE, 1, &a);
}

/* Draw every recorded sprite in `slot` at `frame_idx`, matching all 12 draw cases of obj_record_Draw_0 */
static void replay_draw_frame(void *self, void *other, int slot, int frame_idx, int draw_blend) {
	const replay_obj_t *objs = NULL;
	int n = replay_store_get_frame(g_store, slot, frame_idx, &objs, NULL, NULL);
	if (n <= 0 || !objs)
		return;

	for (int i = 0; i < n; i++) {
		const replay_obj_t *o = &objs[i];
		int type = (int)o->type;
		float x = o->x, y = o->y, dir = o->dir, angle = o->angle, anim = o->anim;
		int spr = (int)o->sprite;

		if (type == 1) {
			/* obj_blood: always drawn in c_red (0x0000ff) */
			fn_draw_sprite_ext(self, spr, anim, x, y, 2.0f * dir, 2.0f, angle, 0x0000ff, 1.0f);
		} else if (type == 3) {
			/* obj_floor_turret */
			fn_draw_sprite_ext(self, spr, 1.0f, x, y, 2.0f * dir, 2.0f, 0.0f, draw_blend, 1.0f);
			float top_ang = (dir == 1.0f) ? angle : (angle + 180.0f);
			fn_draw_sprite_ext(self, SPR_FLOOR_TURRET_TOP, anim, x, y, 2.0f * dir, 2.0f, top_ang, draw_blend, 1.0f);
			fn_draw_sprite_ext(self, spr, 0.0f, x, y, 2.0f * dir, 2.0f, 0.0f, draw_blend, 1.0f);
		} else if (type == 8) {
			/* obj_projectile, obj_discard, obj_pickup: scale 1 */
			fn_draw_sprite_ext(self, spr, anim, x, y, dir, 1.0f, angle, draw_blend, 1.0f);
		} else if (type == 4) {
			/* obj_elevator_wide */
			fn_draw_sprite_ext(self, SPR_ELEVATOR_WIDE, 0.0f, x, y, 2.0f, 2.0f, 0.0f, draw_blend, 1.0f);
			fn_draw_sprite_ext(self, SPR_ELEVATOR_NUMBS_WIDE, dir, x, y - 32.0f, 2.0f, 2.0f, 0.0f, draw_blend, 1.0f);
			fn_draw_sprite_ext(self, SPR_ELEVATOR_CALL, angle, x - 32.0f, y + 54.0f, 2.0f, 2.0f, 0.0f, draw_blend, 1.0f);
		} else if (type == 99) {
			/* obj_elevator_haunted */
			fn_draw_sprite_ext(self, SPR_HAUNTED_ELEVATOR, 0.0f, x, y, 2.0f, 2.0f, 0.0f, draw_blend, 1.0f);
			fn_draw_sprite_ext(self, SPR_ELEVATOR_NUMBS_HAUNTED, dir, x + 64.0f, y - 22.0f, 2.0f, 2.0f, 0.0f, draw_blend, 1.0f);
			fn_draw_sprite_ext(self, SPR_ELEVATOR_CALL_HAUNTED, angle, x - 48.0f, y + 54.0f, 2.0f, 2.0f, 0.0f, draw_blend, 1.0f);
		} else if (type == 5) {
			/* obj_elevator_doors */
			int w = cached_sprite_w(self, other, spr);
			if (dir < (float)(w - 2)) {
				int h = cached_sprite_h(self, other, spr);
				double part_w = (double)w - (double)dir;
				draw_sprite_part_ext_call(self, other, spr, 0, 0.0, 0.0, part_w, (double)h,
					(double)x, (double)y, 2.0, 2.0, draw_blend, 1.0);
				draw_sprite_part_ext_call(self, other, spr, 1, 0.0, 0.0, part_w, (double)h,
					(double)x + (double)w * 4.0, (double)y, -2.0, 2.0, draw_blend, 1.0);
			}
		} else if (type == 6) {
			/* obj_ceiling_laser / obj_ceiling_laser_bullets */
			if (anim > 0.5f) {
				if (spr == SPR_CEILING_GUN) {
					if (fn_draw_set_colour)
						fn_draw_set_colour(angle > 0.5f ? 0x0000ff : 0x40a0ff);
					gml_rvalue la[3] = { rv_real((double)x), rv_real((double)y), rv_real((double)dir) };
					call_script(sc_draw_laser, self, other, 3, la);
				} else if (angle > 0.5f) {
					/* strong laser beam */
					int col = (fn_random && fn_random(2.0) >= 1.0) ? 0xffffff : 0xffff00;
					if (fn_draw_set_colour)
						fn_draw_set_colour(col);
					double width = 3.0 + (fn_random ? fn_random(6.0) : 0.0);
					gml_rvalue fa[6] = {
						rv_real((double)x), rv_real((double)y),
						rv_real((double)x), rv_real((double)y + (double)dir * 32.0),
						rv_real(width), rv_real((double)col),
					};
					call_script(sc_draw_fastline, self, other, 6, fa);
				} else {
					if (fn_draw_set_colour)
						fn_draw_set_colour(0x0000ff);
					gml_rvalue la[3] = { rv_real((double)x), rv_real((double)y), rv_real((double)dir) };
					call_script(sc_draw_laser, self, other, 3, la);
				}
			}
			if (fn_draw_set_colour)
				fn_draw_set_colour(0xffffff);
			fn_draw_sprite_ext(self, spr, 0.0f, x, y, 2.0f, 2.0f, 0.0f, draw_blend, 1.0f);
		} else if (type == 11) {
			/* obj_slidingdoor_base */
			int sw = cached_sprite_w(self, other, SPR_SLIDING_DOOR);
			int sh = cached_sprite_h(self, other, SPR_SLIDING_DOOR);
			draw_sprite_part_ext_call(self, other, SPR_SLIDING_DOOR, 0, 0.0, 0.0,
				(double)sw, (double)sh - (double)angle, (double)x, (double)y + 32.0,
				2.0, 2.0, draw_blend, 1.0);
			fn_draw_sprite_ext(self, spr, anim, x, y, 2.0f * dir, 2.0f, 0.0f, draw_blend, 1.0f);
		} else if (type == 13) {
			/* obj_stomper */
			fn_draw_sprite_ext(self, SPR_STOMPER_TOP, anim, x, y, 2.0f, 2.0f, 0.0f, draw_blend, 1.0f);
			fn_draw_sprite_ext(self, SPR_STOMPER_MIDDLE, 0.0f, x + 32.0f, y + 64.0f,
				2.0f, (dir - 1.0f) * 64.0f, 0.0f, draw_blend, 1.0f);
			fn_draw_sprite_ext(self, SPR_STOMPER_BOTTOM, angle, x, y + dir * 64.0f,
				2.0f, 2.0f, 0.0f, draw_blend, 1.0f);
		} else if (type == 15) {
			/* obj_minecart back */
			gml_rvalue ma[6] = {
				rv_real((double)x), rv_real((double)y), rv_real((double)angle),
				rv_real((double)spr), rv_bool(0), rv_real(0.0),
			};
			call_script(sc_draw_minecart, self, other, 6, ma);
		} else if (type == 16) {
			/* obj_minecart front */
			gml_rvalue ma[6] = {
				rv_real((double)x), rv_real((double)y), rv_real((double)angle),
				rv_real((double)spr), rv_bool(1), rv_real((double)draw_blend),
			};
			call_script(sc_draw_minecart, self, other, 6, ma);
		} else if (type == 17) {
			/* obj_flamethrower_explosion */
			set_blendmode(self, other, 1); /* bm_add */
			fn_draw_sprite_ext(self, spr, anim, x, y, 2.0f * dir, 2.0f, angle, draw_blend, 1.0f);
			set_blendmode(self, other, 0); /* bm_normal */
		} else if (type >= 200) {
			/* Gangster / corpse with hair */
			fn_draw_sprite_ext(self, spr, anim, x, y, 2.0f * dir, 2.0f, angle, draw_blend, 1.0f);
			int hnum = type - 200;
			int hspr = (hnum >= 1 && hnum <= 11) ? k_hair_sprites[hnum] : -1;
			if (hspr >= 0 && sc_ai_set_hair) {
				int32_t saved_spr = rd_i32(self, 0x88);
				wr_i32(self, 0x88, spr);
				inst_set_real(self, V_HAIR_INDEX, (double)hspr);
				inst_set_real(self, V_ANIMATION_INDEX, (double)anim);
				inst_set_real(self, V_DIR, (double)dir);
				call_script(sc_ai_set_hair, self, other, 0, NULL);
				wr_i32(self, 0x88, saved_spr);

				float hframe = (float)inst_num(self, V_HAIR_FRAME, 0.0);
				float hx = (float)inst_num(self, V_HAIR_X, 0.0);
				float hy = (float)inst_num(self, V_HAIR_Y, 0.0);
				float hdir = (float)inst_num(self, V_HAIR_DIR, 1.0);
				float hang = (float)inst_num(self, V_HAIR_ANGLE, 0.0);
				fn_draw_sprite_ext(self, hspr, hframe,
					x + 2.0f * dir * hx, y + 2.0f * hy,
					2.0f * dir * hdir, 2.0f, hang, draw_blend, 1.0f);
			}
		} else {
			/* Default (types 0, 2, 7, 9, 10) */
			fn_draw_sprite_ext(self, spr, anim, x, y, 2.0f * dir, 2.0f, angle, draw_blend, 1.0f);
		}
	}
}

/* Destroy dead_layer tile/decor layers at depth 255 and 195 (matching obj_record_Draw_0) */
static void destroy_dead_layers(void *self, void *other) {
	static const double depths[2] = { 255.0, 195.0 };
	for (int d = 0; d < 2; d++) {
		gml_rvalue da = rv_real(depths[d]);
		gml_rvalue arr = call_func(self, other, F_LAYER_GET_ID_AT_DEPTH, 1, &da);
		if (fn_array_lval && (arr.kind & 0xffffffu) == 2u) {
			gml_rvalue *e0 = fn_array_lval(&arr, 0);
			if (e0 && rv_as_double(e0, -1.0) >= 0.0) {
				gml_rvalue lid = *e0;
				gml_rvalue ex = call_func(self, other, F_LAYER_EXISTS, 1, &lid);
				if (rv_as_bool(&ex))
					call_func(self, other, F_LAYER_DESTROY, 1, &lid);
			}
		}
		rv_free(&arr);
	}
}

static void sync_blend_col(int obj_id, int col) {
	void *cobj = find_cobject(obj_id);
	if (!cobj)
		return;
	uintptr_t node = (uintptr_t)rd_u32(cobj, 0x44);
	for (unsigned trips = 0; node && trips < 1024; trips++) {
		void *inst = (void *)(uintptr_t)rd_u32((const void *)node, 8);
		node = (uintptr_t)rd_u32((const void *)node, 0);
		if (inst && inst_is_active(inst))
			inst_set_real(inst, V_BLEND_COL, (double)col);
	}
}

static int check_rewind_skip_input(void *self, void *other) {
	gml_rvalue vk = rv_real(1.0); /* vk_anykey = 1 */
	gml_rvalue kp = call_func(self, other, F_KEYBOARD_CHECK_PRESSED, 1, &vk);
	if (rv_as_bool(&kp))
		return 1;
	void *kb = first_active_instance(obj_id_onscreen_kb);
	if (kb && inst_bool(kb, V_SCREEN_TAPPED))
		return 1;
	if (!sc_ctrl_check_pressed_ext || !global_obj_ptr || !*global_obj_ptr)
		return 0;
	for (int k = V_KEY_CONFIRM; k <= V_KEY_REPLAY_EJECT; k++) {
		gml_rvalue *kv = vget_r(*global_obj_ptr, k);
		if (!kv)
			continue;
		gml_rvalue arg = *kv;
		gml_rvalue r = call_script(sc_ctrl_check_pressed_ext, self, other, 1, &arg);
		if (rv_as_bool(&r))
			return 1;
	}
	return 0;
}

static void native_record_draw(void *self, void *other) {
	if (!g_store) {
		orig_record_draw(self, other);
		return;
	}
	double play = inst_num(self, V_PLAY, 0.0);

	/* -------- Live gameplay (play == 0): slow-mo Chronos ghost echoes -------- */
	if (play == 0.0) {
		if (!glob_bool(V_REPLAY_ENABLED) || glob_bool(V_NON_TIMED))
			return;
		double slowdown = glob_num(V_SLOWDOWN, 1.0);
		if (slowdown >= 1.0)
			return;
		void *player = first_active_instance(OBJ_PLAYER);
		if (!player)
			return;
		double bt = inst_num(player, V_BULLETTIME_TIMER, 0.0);
		double bt_max = inst_num(player, V_BULLETTIME_MAX, 1.0);
		double alpha = (bt_max > 0.0) ? (bt / (bt_max / 3.0)) : 0.0;
		if (alpha > 1.0) alpha = 1.0;
		if (alpha <= 0.0)
			return;
		inst_set_real(self, V_SLOWDOWN_ALPHA, alpha);

		int cur = g_store->slots[0].frame_count;
		if (cur <= 1)
			return;

		double slow_scale = (1.0 - slowdown) / 0.9;
		if (slow_scale > 1.0) slow_scale = 1.0;
		if (slow_scale <= 0.0)
			return;

		set_blendmode(self, other, 1); /* bm_add */
		for (int delta = 2; delta <= 10; delta += 2) {
			int f = cur - delta;
			if (f < 0)
				break;
			const replay_obj_t *objs = NULL;
			int n = replay_store_get_frame(g_store, 0, f, &objs, NULL, NULL);
			if (n <= 0 || !objs)
				continue;
			float fade = (float)((1.0 - (double)delta / 10.0) * slow_scale * alpha);
			if (fade <= 0.01f)
				continue;
			for (int i = 0; i < n; i++) {
				const replay_obj_t *o = &objs[i];
				int col;
				if (o->type == 0) col = 0xffff00;      /* player: c_aqua */
				else if (o->type == 1) col = 0x0000ff; /* blood: c_red */
				else if (o->type == 2) col = 0x40a0ff; /* slash: c_orange */
				else continue;
				fn_draw_sprite_ext(self, o->sprite, o->anim, o->x, o->y,
					2.0f * o->dir, 2.0f, o->angle, col, fade);
			}
		}
		set_blendmode(self, other, 0); /* bm_normal */
		return;
	}

	/* -------- Playback (play == 1): death rewind OR level-complete VHS replay -------- */
	uint32_t t0 = g_replay_prof ? sceKernelGetProcessTimeLow() : 0;

	int pf = (int)inst_num(self, V_PLAYBACK_FRAME, 0.0);
	int b_start = (int)inst_num(self, V_BLACKOUT_START_FRAME, -1.0);
	int b_end = (int)inst_num(self, V_BLACKOUT_END_FRAME, -1.0);
	int draw_blend = 0xffffff;
	if (b_start != -1 && pf >= b_start && (b_end == -1 || pf < b_end))
		draw_blend = 0x808080;
	inst_set_real(self, V_DRAW_BLEND, (double)draw_blend);
	sync_blend_col(OBJ_SLIDINGDOOR_BASE, draw_blend);
	sync_blend_col(OBJ_PLAYER, draw_blend);
	sync_blend_col(OBJ_WALL_CAM, draw_blend);

	int room_id = current_room ? *current_room : -1;

	/* ---- Branch A: Death Rewind ---- */
	if (inst_bool(self, V_REWIND)) {
		if (glob_bool(V_SKIP_REWIND)) {
			gml_rvalue ra = rv_real((double)room_id);
			call_func(self, other, F_ROOM_GOTO, 1, &ra);
			return;
		}
		if (!inst_bool(self, V_PLAYBACK_START)) {
			destroy_dead_layers(self, other);
			gml_rvalue ca[3] = { rv_real(0.0), rv_real(0.0), rv_ref(OBJ_REWIND, 0x01000000u) };
			gml_rvalue rw_inst = call_script(sc_instance_create, self, other, 3, ca);
			if (fn_var_set_val && g_vars[V_PARENT]) {
				gml_rvalue self_id = rv_real((double)rd_i32(self, 0x80));
				fn_var_set_val(&rw_inst, g_vars[V_PARENT][1], (int)0x80000000, &self_id);
			}
			inst_set_real(self, V_CURRENT_STATE, 2.0);
			inst_set_bool(self, V_PLAYBACK_START, 1);
			gml_rvalue sa[3] = { rv_ref(SND_REWIND, 0x01000002u), rv_real(20.0), rv_bool(0) };
			call_script(sc_play_sound_basic, self, other, 3, sa);
		}

		double skip_t = inst_num(self, V_SKIP_TIMER, 0.0) + 1.0;
		inst_set_real(self, V_SKIP_TIMER, skip_t);
		if (skip_t > 2.0 && check_rewind_skip_input(self, other))
			inst_set_real(self, V_SKIP, 1.0);

		if (inst_bool(self, V_SKIP) || pf <= 0) {
			gml_rvalue ra = rv_real((double)room_id);
			call_func(self, other, F_ROOM_GOTO, 1, &ra);
			return;
		}

		int slot = 0;
		int max_f = g_store->slots[slot].frame_count - 1;
		int draw_f = pf;
		if (draw_f > max_f) draw_f = max_f;
		if (draw_f < 0) draw_f = 0;

		replay_draw_frame(self, other, slot, draw_f, draw_blend);

		/* Move camera to recorded position */
		float cx = 0.0f, cy = 0.0f;
		if (replay_store_get_camera(g_store, slot, draw_f, &cx, &cy)) {
			gml_rvalue vc = rv_real(0.0);
			gml_rvalue cam_rv = call_func(self, other, F_VIEW_GET_CAMERA, 1, &vc);
			gml_rvalue vw_rv = call_func(self, other, F_CAMERA_GET_VIEW_WIDTH, 1, &cam_rv);
			gml_rvalue vh_rv = call_func(self, other, F_CAMERA_GET_VIEW_HEIGHT, 1, &cam_rv);
			double vx = (double)cx - rv_as_double(&vw_rv, 640.0) * 0.5;
			double vy = (double)cy - rv_as_double(&vh_rv, 360.0) * 0.5;
			gml_rvalue pa[3] = { cam_rv, rv_real(vx), rv_real(vy) };
			call_func(self, other, F_CAMERA_SET_VIEW_POS, 3, pa);
		}

		double accel = inst_num(self, V_REWIND_ACCEL, 0.0) + 0.007;
		double spd = inst_num(self, V_PLAYBACK_SPD, 1.0) + (accel > 0.1 ? accel : 0.1);
		double cnt = inst_num(self, V_PLAYBACK_COUNTER, (double)pf) - spd;
		inst_set_real(self, V_REWIND_ACCEL, accel);
		inst_set_real(self, V_PLAYBACK_SPD, spd);
		inst_set_real(self, V_PLAYBACK_COUNTER, cnt);
		inst_set_real(self, V_PLAYBACK_FRAME, floor(cnt + 0.5));

		if (g_replay_prof) {
			g_prof_draw_us += sceKernelGetProcessTimeLow() - t0;
			g_prof_draw_frames++;
		}
		return;
	}

	/* ---- Branch B: End-of-Level VHS Replay (and Bunker Montage) ---- */
	if (inst_bool(self, V_LEVEL_COMPLETE)) {
		if (!inst_bool(self, V_PLAYBACK_START)) {
			destroy_dead_layers(self, other);
			inst_set_real(self, V_PLAYBACK_FRAME, 0.0);
			pf = 0;

			/* Populate GML camera_x / camera_y for obj_replay_controller_Other_15 */
			if (!g_camera_arrays_populated)
				populate_record_camera_arrays(self, other, g_playback_slot, g_playback_c30_doubled);

			gml_rvalue ctrl_rv = rv_undef();
			void *ctrl_inst = first_active_instance(OBJ_REPLAY_CONTROLLER);
			if (!ctrl_inst) {
				gml_rvalue ca[3] = { rv_real(0.0), rv_real(0.0), rv_ref(OBJ_REPLAY_CONTROLLER, 0x01000000u) };
				ctrl_rv = call_script(sc_instance_create, self, other, 3, ca);
				inst_set_rv(self, V_CONTROLLER, &ctrl_rv);
				if (fn_var_set_val && g_vars[V_PARENT]) {
					gml_rvalue self_id = rv_real((double)rd_i32(self, 0x80));
					fn_var_set_val(&ctrl_rv, g_vars[V_PARENT][1], (int)0x80000000, &self_id);
				}
			} else {
				ctrl_rv = rv_real((double)rd_i32(ctrl_inst, 0x80));
				inst_set_rv(self, V_CONTROLLER, &ctrl_rv);
			}

			/* Prison return rooms show NO FOOTAGE */
			if (room_id == ROOM_PRISON_0_RETURN || room_id == ROOM_PRISON_1_RETURN ||
			    room_id == ROOM_PRISON_2_RETURN || room_id == ROOM_PRISON_3_RETURN ||
			    room_id == ROOM_PRISON_4_RETURN) {
				if (fn_var_set_val && g_vars[V_NO_FOOTAGE]) {
					gml_rvalue tr = rv_bool(1);
					fn_var_set_val(&ctrl_rv, g_vars[V_NO_FOOTAGE][1], (int)0x80000000, &tr);
				}
			}

			/* Create obj_replay visual overlay (if not already present from bunker master) */
			if (!obj_exists(OBJ_REPLAY)) {
				gml_rvalue ra[3] = { rv_real(0.0), rv_real(0.0), rv_ref(OBJ_REPLAY, 0x01000000u) };
				gml_rvalue rep = call_script(sc_instance_create, self, other, 3, ra);
				inst_set_rv(self, V_REPLAY_SHADER, &rep);
				if (fn_var_set_val && g_vars[V_PARENT])
					fn_var_set_val(&rep, g_vars[V_PARENT][1], (int)0x80000000, &ctrl_rv);
			}

			inst_set_bool(self, V_PLAYBACK_START, 1);
		}

		/* Deterministic seed per playback frame */
		gml_rvalue seed = rv_real((double)pf);
		call_func(self, other, F_RANDOM_SET_SEED, 1, &seed);

		/* Skip drawing sprites if controller.no_footage is set */
		int no_footage = 0;
		void *ctrl_inst = first_active_instance(OBJ_REPLAY_CONTROLLER);
		if (ctrl_inst && inst_bool(ctrl_inst, V_NO_FOOTAGE))
			no_footage = 1;

		if (!no_footage) {
			int slot = g_playback_slot;
			int raw_f = g_playback_c30_doubled ? (pf / 2) : pf;
			int max_f = g_store->slots[slot].frame_count - 1;
			if (max_f >= 0) {
				if (raw_f < 0) raw_f = 0;
				if (raw_f > max_f) raw_f = max_f;
				replay_draw_frame(self, other, slot, raw_f, draw_blend);
			}
		}

		if (g_replay_prof) {
			g_prof_draw_us += sceKernelGetProcessTimeLow() - t0;
			g_prof_draw_frames++;
		}
		return;
	}

	/* ---- Branch C: Waiting for obj_level_complete ("YES, THAT SHOULD WORK") before VHS replay ---- */
	if (!inst_bool(self, V_COMPLETE_OBJECT_CREATED)) {
		gml_rvalue ca[3] = { rv_real(0.0), rv_real(0.0), rv_ref(OBJ_LEVEL_COMPLETE, 0x01000000u) };
		gml_rvalue lc = call_script(sc_instance_create, self, other, 3, ca);
		inst_set_rv(self, V_COMPLETE_OBJECT, &lc);
		/* GML L736: complete_object.override_key = obj_player.override_key */
		void *player = first_active_instance(OBJ_PLAYER);
		if (player && fn_var_set_val && g_vars[V_OVERRIDE_KEY]) {
			gml_rvalue *ok = vget_r(player, V_OVERRIDE_KEY);
			if (ok && (ok->kind & 0xffffffu) != 5u) {
				gml_rvalue ok_val = *ok;
				fn_var_set_val(&lc, g_vars[V_OVERRIDE_KEY][1], (int)0x80000000, &ok_val);
			}
		}
		inst_set_bool(self, V_COMPLETE_OBJECT_CREATED, 1);
	}
	/* GML L739-741: once complete_object finishes (or is destroyed), enter VHS replay (level_complete = true) */
	gml_rvalue *co = vget_r(self, V_COMPLETE_OBJECT);
	if (co) {
		gml_rvalue co_val = *co;
		gml_rvalue ex = call_func(self, other, F_INSTANCE_EXISTS, 1, &co_val);
		if (!rv_as_bool(&ex)) {
			inst_set_bool(self, V_LEVEL_COMPLETE, 1);
		} else if (fn_var_get_val && g_vars[V_DIE]) {
			gml_rvalue die_rv = rv_undef();
			fn_var_get_val(&co_val, g_vars[V_DIE][1], (int)0x80000000, &die_rv, 0, 0);
			if (rv_as_bool(&die_rv))
				inst_set_bool(self, V_LEVEL_COMPLETE, 1);
		}
	}
}

/* ---------------- Smoke Recorder (obj_recordsmoke + obj_smokecloud Step_1) ---------------- */

static void native_recordsmoke_create(void *self, void *other) {
	(void)other;
	if (g_store)
		replay_store_reset_smoke(g_store);
	inst_set_real(self, V_SMOKE_COUNTER, 0.0);
}

static void native_smokecloud_step1(void *self, void *other) {
	if (!g_store) {
		if (orig_smokecloud_step1)
			orig_smokecloud_step1(self, other);
		return;
	}
	int rec = inst_bool(self, V_RECORDED);
	int in_pl = inst_bool(self, V_IN_PLACE);
	int rec_set = inst_bool(self, V_RECORDED_SET);
	int die = inst_bool(self, V_DIE);
	int rec_die = inst_bool(self, V_RECORDED_DEATH);

	if (!rec) {
		int32_t cur_f = g_store->slots[0].frame_count;
		float x = rd_f32(self, 0xb8);
		float y = rd_f32(self, 0xbc);
		float dx = (float)inst_num(self, V_DEST_X, (double)x);
		float dy = (float)inst_num(self, V_DEST_Y, (double)y);
		float sc = rd_f32(self, 0xa4); /* image_xscale */
		float ang = (float)inst_num(self, V_ANGLE, 0.0);
		int id = replay_smoke_add(g_store, x, y, dx, dy, sc, ang, cur_f);
		inst_set_real(self, V_RECORD_ID, (double)id);
		inst_set_bool(self, V_RECORDED, 1);
	}
	if (in_pl && !rec_set) {
		int id = (int)inst_num(self, V_RECORD_ID, -1.0);
		replay_smoke_set_settled(g_store, id, g_store->slots[0].frame_count);
		inst_set_bool(self, V_RECORDED_SET, 1);
	}
	if (die && !rec_die) {
		int id = (int)inst_num(self, V_RECORD_ID, -1.0);
		replay_smoke_set_death(g_store, id, g_store->slots[0].frame_count);
		inst_set_bool(self, V_RECORDED_DEATH, 1);
	}
}

static void native_recordsmoke_draw(void *self, void *other) {
	if (!g_store || g_store->smoke_count <= 0)
		return;
	/* Smoke is only recorded for live room (slot 0) */
	if (g_playback_slot != 0)
		return;
	void *rec = first_active_instance(OBJ_RECORD);
	if (!rec)
		return;
	if (inst_num(rec, V_PLAY, 0.0) != 1.0)
		return;
	if (!inst_bool(rec, V_LEVEL_COMPLETE) && !inst_bool(rec, V_REWIND))
		return;

	int frame = (int)inst_num(rec, V_PLAYBACK_FRAME, 0.0);
	int draw_blend = (int)inst_num(rec, V_DRAW_BLEND, (double)0xffffff);
	int n_appear = cached_sprite_n(self, other, SPR_SMOKE_APPEAR);
	int n_dissolve = cached_sprite_n(self, other, SPR_SMOKE_DISSOLVE);
	int n_loop = cached_sprite_n(self, other, SPR_SMOKE_LOOP);
	if (n_appear <= 0) n_appear = 1;
	if (n_dissolve <= 0) n_dissolve = 1;
	if (n_loop <= 0) n_loop = 1;

	for (int i = 0; i < g_store->smoke_count; i++) {
		const replay_smoke_entry_t *e = &g_store->smoke[i];
		if (frame < e->create_frame)
			continue;

		int spr;
		float anim;
		if (frame >= e->death_frame) {
			spr = SPR_SMOKE_DISSOLVE;
			anim = (float)((frame - e->death_frame) * 0.2);
			if (anim >= (float)n_dissolve)
				continue;
		} else {
			anim = (float)((frame - e->create_frame) * 0.3);
			if ((int)floor((double)anim + 0.5) < n_appear) {
				spr = SPR_SMOKE_APPEAR;
			} else {
				spr = SPR_SMOKE_LOOP;
				anim = fmodf(anim - (float)n_appear, (float)n_loop);
				if (anim < 0.0f) anim = 0.0f;
			}
		}

		float x = 0.0f, y = 0.0f;
		replay_smoke_pos_at(e, frame, &x, &y);
		fn_draw_sprite_ext(self, spr, anim, x, y, e->scale, e->scale, e->angle, draw_blend, 0.7f);
	}
}

/* ---------------- Bunker Chapter Montage (obj_bunker_replaymaster Other_10 & Other_4) ---------------- */

static void set_gml_array_slot(void *self, int var_idx, int elem_idx, const gml_rvalue *val) {
	if (!self || !g_vars[var_idx] || !val || elem_idx < 0)
		return;
	if (fn_var_set_direct) {
		gml_rvalue copy = *val;
		fn_var_set_direct(self, g_vars[var_idx][1], elem_idx, &copy);
		return;
	}
	if (!fn_array_lval)
		return;
	gml_rvalue *arr = vget_w(self, var_idx);
	if (!arr)
		return;
	gml_rvalue *elem = fn_array_lval(arr, elem_idx);
	if (!elem)
		return;
	if ((1u << (elem->kind & 31)) & 0x46u)
		rv_free(elem);
	*elem = *val;
}

static void native_bunker_other10(void *self, void *other) {
	if (!g_store) {
		orig_bunker_other10(self, other);
		return;
	}
	int lvl = (int)inst_num(self, V_LEVEL, 1.0);
	if (lvl < 1 || lvl >= REPLAY_MAX_SLOTS) {
		orig_bunker_other10(self, other);
		return;
	}

	int was_c30 = g_store->slots[0].was_c30;
	int saved_frames = replay_store_save_bunker_slot(g_store, lvl);
	int eff_frames = was_c30 ? saved_frames * 2 : saved_frames;

	gml_rvalue len_rv = rv_real((double)eff_frames);
	gml_rvalue zero_rv = rv_real(0.0);
	set_gml_array_slot(self, V_LEVEL_LENGTH, lvl, &len_rv);
	set_gml_array_slot(self, V_OBJECT_COUNT, lvl, &zero_rv);
	set_gml_array_slot(self, V_OBJECT_DATA, lvl, &zero_rv);
	set_gml_array_slot(self, V_CAMERA_X_ALL, lvl, &zero_rv);
	set_gml_array_slot(self, V_CAMERA_Y_ALL, lvl, &zero_rv);

	debugPrintf("replay_native: saved bunker slot %d (%d frames%s, pool %.1f/%.1f KB)\n",
		lvl, saved_frames, was_c30 ? ", 30Hz->60Hz" : "",
		g_store->bunker_pool_used / 1024.0f, g_store->pool_cap / 1024.0f);
}

static void native_bunker_other4(void *self, void *other) {
	if (!g_store) {
		orig_bunker_other4(self, other);
		return;
	}
	int playing = inst_bool(self, V_PLAYBACK);
	int lvl = (int)inst_num(self, V_LEVEL, 1.0);

	if (playing && lvl >= 1 && lvl < REPLAY_MAX_SLOTS) {
		/* Free previous bunker slot's GML camera arrays so GC reclaims them */
		if (g_last_bunker_cam_slot >= 1 && g_last_bunker_cam_slot < REPLAY_MAX_SLOTS &&
		    g_last_bunker_cam_slot != lvl) {
			gml_rvalue z = rv_real(0.0);
			set_gml_array_slot(self, V_CAMERA_X_ALL, g_last_bunker_cam_slot, &z);
			set_gml_array_slot(self, V_CAMERA_Y_ALL, g_last_bunker_cam_slot, &z);
		}
		int dbl = g_store->slots[lvl].was_c30 && !c30_active;
		gml_rvalue cx = build_camera_gml_array(self, other, lvl, 0, dbl);
		gml_rvalue cy = build_camera_gml_array(self, other, lvl, 1, dbl);
		set_gml_array_slot(self, V_CAMERA_X_ALL, lvl, &cx);
		set_gml_array_slot(self, V_CAMERA_Y_ALL, lvl, &cy);
		rv_free(&cx);
		rv_free(&cy);
		g_last_bunker_cam_slot = lvl;

		/* Run stock Room Start: handles clear_screen, elevator fade, obj_record setup, etc. */
		orig_bunker_other4(self, other);

		/* Bind active playback to native bunker slot `lvl` */
		g_playback_slot = lvl;
		g_playback_c30_doubled = dbl;
		g_camera_arrays_populated = 1; /* orig_bunker_other4 already copied camera_x/y to obj_record */
		return;
	}

	orig_bunker_other4(self, other);
}

/* ---------------- Profiling Report ---------------- */

void replay_native_report(int frames) {
	if (!replay_native_active || !g_store || frames <= 0)
		return;
	if (!g_replay_prof && !debugMode)
		return;
	if (!g_prof_rec_frames && !g_prof_draw_frames && !g_replay_prof)
		return;
	float ratio = g_store->stat_comp_bytes ? (float)g_store->stat_raw_bytes / (float)g_store->stat_comp_bytes : 0.0f;
	debugPrintf("[REPLAY] rec %.2f ms/f (%.1f objs/f) | draw %.2f ms/f | frames %d | pool %.1f/%.1f KB (%.2fx LZ4, %u comp/%u dec, full %u) | smoke %d\n",
		g_prof_rec_frames ? g_prof_rec_us / 1000.0f / g_prof_rec_frames : 0.0f,
		g_prof_rec_frames ? (float)g_prof_rec_objs / g_prof_rec_frames : 0.0f,
		g_prof_draw_frames ? g_prof_draw_us / 1000.0f / g_prof_draw_frames : 0.0f,
		g_store->slots[0].frame_count,
		g_store->pool_used / 1024.0f, g_store->pool_cap / 1024.0f, ratio,
		g_store->stat_chunks_compressed, g_store->stat_chunks_decompressed,
		g_store->stat_pool_full_hits, g_store->smoke_count);
	g_prof_rec_us = g_prof_rec_frames = g_prof_rec_objs = 0;
	g_prof_draw_us = g_prof_draw_frames = 0;
}

/* ---------------- Installation ---------------- */

int replay_native_install(gml_func_entry *table) {
	if (exp_flag("replaynative0")) {
		debugPrintf("native replay: off (exp_replaynative0)\n");
		return 0;
	}
	g_replay_prof = debugMode && exp_flag("replayprof");

	g_object_hash = (void **)so_symbol(&yoyoloader_mod, "g_ObjectHash");
	g_inst_change_arr = (const uint32_t *)so_symbol(&yoyoloader_mod, "g_InstanceChangeArray");
	g_inst_act_deact = (const uint32_t *)so_symbol(&yoyoloader_mod, "g_InstanceActivateDeactive");
	fn_call_legacy = (call_legacy_fn)so_symbol(&yoyoloader_mod, "_Z24YYGML_CallLegacyFunctionP9CInstanceS0_R8YYRValueiiPPS1_");
	fn_draw_sprite_ext = (draw_sprite_ext_fn)so_symbol(&yoyoloader_mod, "_Z21YYGML_draw_sprite_extP9CInstanceiffffffif");
	fn_draw_set_colour = (draw_set_colour_fn)so_symbol(&yoyoloader_mod, "_Z21YYGML_draw_set_colouri");
	fn_random = (random_fn)so_symbol(&yoyoloader_mod, "_Z12YYGML_randomd");
	fn_free_rvalue = (free_rvalue_fn)so_symbol(&yoyoloader_mod, "_Z16FREE_RValue__PreP6RValue");
	fn_array_lval = (array_lval_fn)so_symbol(&yoyoloader_mod, "_Z17ARRAY_LVAL_RValueP8YYRValuei");
	fn_var_set_val = (var_set_val_fn)so_symbol(&yoyoloader_mod, "_Z23YYGML_Variable_SetValueRK8YYRValueiiP6RValue");
	fn_var_set_direct = (var_set_direct_fn)so_symbol(&yoyoloader_mod, "_Z24Variable_SetValue_DirectP12YYObjectBaseiiP6RValue");
	fn_var_get_val = (var_get_val_fn)so_symbol(&yoyoloader_mod, "_Z23YYGML_Variable_GetValueRK8YYRValueiiP6RValuebb");
	fn_var_get_builtin = (var_get_builtin_fn)so_symbol(&yoyoloader_mod, "_Z26Variable_GetBuiltIn_DirectP12YYObjectBaseiiP6RValue");
	fn_bool_rvalue = (bool_rvalue_fn)so_symbol(&yoyoloader_mod, "_Z11BOOL_RValuePK6RValue");

	sc_instance_create = (script_fn)so_symbol(&yoyoloader_mod, "_Z26gml_Script_instance_createP9CInstanceS0_R8YYRValueiPPS1_");
	sc_draw_minecart = (script_fn)so_symbol(&yoyoloader_mod, "_Z24gml_Script_draw_minecartP9CInstanceS0_R8YYRValueiPPS1_");
	sc_draw_laser = (script_fn)so_symbol(&yoyoloader_mod, "_Z21gml_Script_draw_laserP9CInstanceS0_R8YYRValueiPPS1_");
	sc_draw_fastline = (script_fn)so_symbol(&yoyoloader_mod, "_Z34gml_Script_draw_fastline_width_colP9CInstanceS0_R8YYRValueiPPS1_");
	sc_ai_set_hair = (script_fn)so_symbol(&yoyoloader_mod, "_Z22gml_Script_ai_set_hairP9CInstanceS0_R8YYRValueiPPS1_");
	sc_play_sound_basic = (script_fn)so_symbol(&yoyoloader_mod, "_Z27gml_Script_play_sound_basicP9CInstanceS0_R8YYRValueiPPS1_");
	sc_ctrl_check_pressed_ext = (script_fn)so_symbol(&yoyoloader_mod, "_Z39gml_Script_controller_check_pressed_extP9CInstanceS0_R8YYRValueiPPS1_");

	if (!g_object_hash || !fn_call_legacy || !fn_draw_sprite_ext || !fn_array_lval ||
	    !fn_var_set_val || !sc_instance_create || !global_obj_ptr) {
		debugPrintf("native replay: missing core runner symbols, not installed\n");
		return 0;
	}

	for (int i = 0; i < NVARS; i++) {
		g_vars[i] = (const int *)so_symbol(&yoyoloader_mod, k_var_names[i]);
		if (!g_vars[i]) {
			debugPrintf("native replay: missing %s, not installed\n", k_var_names[i]);
			return 0;
		}
	}
	for (int i = 0; i < NFUNCS; i++) {
		g_funcs[i] = (const int *)so_symbol(&yoyoloader_mod, k_func_names[i]);
		if (!g_funcs[i]) {
			debugPrintf("native replay: missing %s, not installed\n", k_func_names[i]);
			return 0;
		}
	}

	/* Defer Object_Find calls until first room (g_ObjectHash is NULL during patch_performance) */
	fn_object_find = (object_find_fn)so_symbol(&yoyoloader_mod, "_Z11Object_FindPKc");

	orig_record_create = gml_replace(table, "gml_Object_obj_record_Create_0", native_record_create);
	orig_record_step2  = gml_replace(table, "gml_Object_obj_record_Step_2", native_record_step2);
	orig_record_draw   = gml_replace(table, "gml_Object_obj_record_Draw_0", native_record_draw);
	if (!orig_record_create || !orig_record_step2 || !orig_record_draw) {
		debugPrintf("native replay: failed to hook obj_record events\n");
		return 0;
	}

	orig_recordsmoke_create = gml_replace(table, "gml_Object_obj_recordsmoke_Create_0", native_recordsmoke_create);
	orig_recordsmoke_draw   = gml_replace(table, "gml_Object_obj_recordsmoke_Draw_0", native_recordsmoke_draw);
	orig_smokecloud_step1   = gml_replace(table, "gml_Object_obj_smokecloud_Step_1", native_smokecloud_step1);
	orig_bunker_other10     = gml_replace(table, "gml_Object_obj_bunker_replaymaster_Other_10", native_bunker_other10);
	orig_bunker_other4      = gml_replace(table, "gml_Object_obj_bunker_replaymaster_Other_4", native_bunker_other4);

	replay_native_active = 1;
	debugPrintf("native replay: installed (smoke %s, bunker %s)\n",
		(orig_recordsmoke_create && orig_recordsmoke_draw && orig_smokecloud_step1) ? "hooked" : "partial",
		(orig_bunker_other10 && orig_bunker_other4) ? "hooked" : "partial");
	return 1;
}
