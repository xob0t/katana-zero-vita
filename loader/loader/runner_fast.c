/*
 * runner_fast.c: exact fast paths for the runner's per-instance work (APK 1.1.10 runner, ELF addresses below).
 *
 * The Nov 25 frame audit put the runner's own per-instance overhead at ~2 ms/frame in the heavy rooms: event dispatch
 * (HandleStep, ExecuteDrawEvent, DrawLayerInstanceElement: ~1.2 ms) and Instance_Animate + HandleInstanceMovement
 * (~0.8 ms, ~430 instances/frame). Three fast paths, each with its own switch:
 *
 * 1. Dispatch (exp_rfdispatch0 off). Every Perform_Event(inst, inst, type, number) goes Perform_Event -> the object
 *    hash -> Perform_Event_Object_ASync -> CObjectGM::GetEventRecursive (a hashed probe of the object's event map)
 *    -> CEvent::Execute -> Code_Execute -> ExecuteIt -> the compiled event. The hot call sites (HandleStep's loop,
 *    DrawLayerInstanceElement, ExecuteDrawEvent's two instance paths, HandleInstanceMovement's path end, Instance_Animate's
 *    animation end, plus YYGML_event_user's tail call at 0xdfe968, F_EventUser at 0xdfe99c, and YYGML_event_perform at
 *    0xdfe8d0) are redirected through veneers to fast_perform, and YYGML_event_inherited (0xdfe758) is entry-hooked with
 *    an O(1) parent_cache[OBJ_TABLE_MAX] -> fast_perform_index. fast_perform keeps Perform_Event's checks, takes the
 *    CEvent from a cache keyed on (object_index, type, number) and runs ASync's and CEvent::Execute's bookkeeping
 *    inline (event depth counter at 0x4e5f520 with its limit of 32, Current_Object/Type/Number saved, set and restored,
 *    Argument_Relative cleared and restored, Code_Error_Occured cleared) before it calls the compiled event the way
 *    ExecuteIt does for compiled code (code kind 1 or 2 with a function entry at +0x64: f(self, other, &result, 0, 0)
 *    when +0x6c is 1, else f(self, other, +0x6c, &result), as ExecuteIt's two calls). Other code (the VM, constants)
 *    goes through the runner's CEvent::Execute. A pending room change (New_Room != -1), a non-instance,
 *    the cleanup event (12), numbers outside 0..255 and a full depth counter take the runner's Perform_Event. The
 *    same sites' CObjectGM::HasEventRecursive calls answer from a cache keyed on (object, type, number). Objects' event
 *    maps are written only while the game loads (CHashMap<.., CEvent*>::Insert and DeleteCheckKey are called from
 *    Object_Load, PatchParents and the CObjectGM helpers they call; this runner has no object_event_add); both caches
 *    are still cleared when the room changes. The A/B "off" state still enters fast_perform, which calls Perform_Event. GML exceptions are caught where they are thrown (the loader's __cxa_throw
 *    hook), so skipping Perform_Event's catch frame changes nothing.
 * 2. Movement (exp_rfmove0 off). HandleInstanceMovement runs Adapt_Speed, Adapt_Path, a path-end event and
 *    SetPosition(x + hspeed, y + vspeed) on every active instance. With friction and gravity 0 Adapt_Speed returns at
 *    once, without a path Adapt_Path returns 0, and SetPosition stores nothing when the new position compares equal and
 *    the instance has no skeleton (CInstance::SkeletonAnimation would only create or delete one): such instances are
 *    skipped, and one that moves gets only its SetPosition. Anything else runs the original sequence. A physics world
 *    or the runner's profiler runs the original function.
 * 3. Animation (exp_rfanim0 off). Instance_Animate natively for an instance without a skeleton whose sprite isn't a
 *    sequence or skeleton sprite: the same float operations in the same order (vmla = multiply, round, add), GetFPS's
 *    cached value read directly (the runner's GetFPS when there is none), the wrap into [0, image_number) with the
 *    animation end event. Sprite lookups are Sprite_Data's (checked against it for every sprite at the first call).
 * 4. Draw dispatch (exp_rfdraw0 off). Native ExecuteDrawEvent + DrawLayerInstanceElement:
 *    - ExecuteDrawEvent walks all layers and all ~400+ active instances on every draw sub-event pass (Draw Begin 72,
 *      Draw End 73, Draw GUI 64, etc.) whenever obj_numb_event > 1, even though only ~1-15 instances have handlers.
 *      The native caches the CObjectGM* and compiled CEvent for each object in obj_has_event[type][number], collects
 *      only the active instances of those objects, skips empty passes and empty layers completely, fires solo-layer
 *      candidates directly, and uses a direct 1-byte table lookup on multi-candidate layers (re-scanning candidates
 *      after any fired event so live depth/visibility/activation mutations stay exact). Layer scripts, shaders,
 *      effects, custom views and single-object passes fall back to the runner.
 *    - DrawLayerInstanceElement uses a direct object_index-indexed table for Draw_0 (no has_cache/ev_cache hashing or
 *      collisions), dispatches compiled Draw_0 inline, and uses verified inline sprite_data for default sprite draws.
 * 5. Step dispatch (exp_rfstep0 off). Native HandleStep caches the CObjectGM* and compiled CEvent for every object in
 *    obj_has_event[3][step_num] (avoiding ~700+ g_ObjectHash probes and ~400 ev_cache lookups per frame), with
 *    software prefetching on obj->m_pInstances, while preserving exact object/instance order and created_before checks.
 *
 * Switches: exp_runnerfast0 (all off), exp_rfdispatch0, exp_rfmove0, exp_rfanim0, exp_rfdraw0, exp_rfstep0.
 * exp_runnerfastverify: the caches are compared with fresh lookups on every call, skipped movement runs the original
 * calls and is compared byte for byte, animation is compared with the original, ExecuteDrawEvent and HandleStep are
 * checked in lockstep against reference shadow cursors (exact (instance, type, number) order and GR_Depth), and
 * DrawLayerInstanceElement checks its table against fresh HasEventRecursive/GetEventRecursive/Sprite_Data;
 * [RUNNERFAST] verify counts must stay 0 mismatches. exp_rfdrawfault: negative control that skips one candidate in
 * ExecuteDrawEvent so verify must report mismatches. exp_rfab (all five) or exp_rfabdispatch / exp_rfabmove /
 * exp_rfabanim / exp_rfabdraw / exp_rfabstep: in-run A/B, the fast paths off in every other report window. exp_rfprof:
 * time spent in HandleInstanceMovement, Instance_Animate, ExecuteDrawEvent, DrawLayerInstanceElement and HandleStep
 * per window. Report line [RUNNERFAST] (debugMode).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <kubridge.h>
#include <psp2/kernel/processmgr.h>

#include "main.h"
#include "so_util.h"
#include "hooks.h"

#define ABI __attribute__((pcs("aapcs")))
#define I32(p, o) (*(int32_t *)((char *)(p) + (o)))
#define U32(p, o) (*(uint32_t *)((char *)(p) + (o)))
#define PTR(p, o) (*(char **)((char *)(p) + (o)))
#define F32(p, o) (*(float *)((char *)(p) + (o)))

typedef struct { double v; uint32_t flags, kind; } RV;
typedef void ABI (*perform_fn)(void *self, void *other, int type, int number);
typedef void ABI (*inherited_fn)(void *self, void *other);
typedef void *ABI (*get_event_fn)(void *object, int type, int number);
typedef int ABI (*has_event_fn)(void *object, int type, int number);
typedef void ABI (*execute_fn)(void *event, void *self, void *other);
typedef void ABI (*code_fn)(void *self, void *other, void *result, int a, int b);
typedef void ABI (*code2_fn)(void *self, void *other, int32_t form, void *result);
typedef void ABI (*inst_fn)(void *inst);
typedef int ABI (*inst_int_fn)(void *inst);
typedef void ABI (*setpos_fn)(void *inst, float x, float y);
typedef int ABI (*move_fn)(int arg);
typedef double ABI (*fps_fn)(void *timer);
typedef void *ABI (*sprite_fn)(int index);
typedef void ABI (*exec_draw_fn)(void *rect, int type, int number, uint32_t layer_mask);
typedef int ABI (*draw_inst_fn)(void *rect, void *layer, void *el);
typedef void ABI (*handle_step_fn)(int step_num);
typedef void ABI (*void_fn)(void);
typedef void ABI (*float_fn)(float v);
typedef void *ABI (*get_layer_fn)(void *room, int id);
typedef void ABI (*spr_draw_fn)(void *spr, void *inst);

// ELF addresses in APK 1.1.10
enum {
	A_HANDLE_STEP = 0xf74e5c,
	A_EXEC_DRAW = 0xeefd98,
	A_DRAW_INST = 0xef1074,
	A_DEPTH = 0x4e5f520,
	VENEER_PERFORM = 0x19f1160,   // linker veneers the original call sites branch to (patch_plt_calls.py makes most
	VENEER_HAS_EVENT = 0x19fb770, // of them direct calls)
};

static perform_fn orig_perform;
static inherited_fn orig_inherited;
static get_event_fn get_event;
static has_event_fn orig_has;
static execute_fn event_execute;
static inst_fn adapt_speed;
static inst_int_fn adapt_path;
static setpos_fn set_position;
static fps_fn get_fps_fn;
static sprite_fn sprite_data_fn, sprite_exists_fn;
static inst_fn orig_animate;
static move_fn orig_move;
static exec_draw_fn orig_exec_draw;
static draw_inst_fn orig_draw_inst;
static handle_step_fn orig_handle_step;
static void_fn dirty_room_extents;
static float_fn gr_3d_set_depth;
static get_layer_fn get_layer_from_id;
static spr_draw_fn sprite_draw_fn, sprite_draw_simple_fn;

static void **object_hash, **run_room, **script_instance, **ms_draw_instance;
static int *new_room, *cur_object, *cur_type, *cur_number, *depth, *n_sprites;
static int32_t *obj_numb_event;
static uint8_t *argument_relative, *code_error, *profile_flag, *force_depth;
static float *forced_depth, *gr_depth;
static char *game_timer, *sprite_items, *g_room_extents, *obj_has_event;
static int64_t *create_counter;

int rf_verify, rf_ab_dispatch, rf_ab_move, rf_ab_anim, rf_prof;
static int rf_ab_draw, rf_ab_step, rf_draw_fault;
static uint32_t rf_move_us, rf_anim_us, rf_move_frames, rf_anim_calls;
static uint32_t rf_draw_us, rf_draw_calls, rf_drawinst_us, rf_drawinst_calls, rf_step_us, rf_step_calls;
static int disp_on, inherited_on, move_on, anim_on, draw_on, draw_inst_on, step_on, bypass_ok; // installed
int runner_fast_anim_on;                   // combat30.c: the native animation runs twice at 30 ticks/s
static volatile int disp_off, move_off, anim_off, draw_off, step_off; // A/B windows
static int anim_checked;                  // sprite lookup self-check: 0 not yet, 1 passed, -1 failed

unsigned rf_disp_fast, rf_disp_none, rf_disp_slow, rf_disp_fallback, rf_disp_inherited, rf_has_hit, rf_has_miss;
unsigned rf_move_skip, rf_move_setpos, rf_move_full, rf_move_orig;
unsigned rf_anim_native, rf_anim_fallback;
static unsigned rf_draw_skip_empty, rf_draw_skip_none, rf_draw_layers_skip, rf_draw_layers_walk,
	rf_draw_ev_direct, rf_draw_ev_walk, rf_draw_fallback, rf_draw_orig;
static unsigned rf_drawinst_ev, rf_drawinst_spr, rf_drawinst_orig;
static unsigned rf_step_fast, rf_step_orig;
unsigned rf_v_event, rf_v_event_bad, rf_v_has, rf_v_has_bad, rf_v_move, rf_v_move_bad, rf_v_anim, rf_v_anim_bad,
	rf_v_anim_skipped;
static unsigned rf_v_draw_passes, rf_v_draw, rf_v_draw_bad, rf_v_drawinst, rf_v_drawinst_bad,
	rf_v_step_passes, rf_v_step, rf_v_step_bad;
static unsigned rf_v_first_bad_line;

// --- caches ---

#define EV_SLOTS 4096
#define HAS_SLOTS 4096
#define OBJ_TABLE_MAX 2048
#define DRAW_LIST_MAX 16
#define DRAW_CAND_MAX 64
typedef struct { uint32_t key; void *event; } ev_slot;
typedef struct { void *object; uint32_t tn; int has; } has_slot;
typedef struct {
	char *obj;
	void **event;
	void *fn;
	int32_t form;
	int32_t ev_obj;
	int32_t obj_id;
} rf_obj_ev;
typedef struct {
	char *obj;
	void **event;
	void *fn;
	int32_t form;
	int32_t ev_obj;
	uint8_t has;
} rf_draw0_slot;
typedef struct {
	int key;
	int valid;
	int count;
	int cap;
	int slot_valid;
	rf_obj_ev *objs;
	uint8_t slot_plus1[OBJ_TABLE_MAX];
} rf_draw_list;
typedef struct {
	int valid;
	int count;
	int cap;
	rf_obj_ev *objs;
} rf_step_list;

static ev_slot ev_cache[EV_SLOTS];
static has_slot has_cache[HAS_SLOTS];
static int32_t parent_cache[OBJ_TABLE_MAX]; // 0 uncached, 1 missing obj, 2 parent==-1, >=3 parent_id+3
static rf_draw0_slot draw0_table[OBJ_TABLE_MAX];
static rf_draw_list draw_lists[DRAW_LIST_MAX];
static rf_step_list step_lists[3];
static void *cache_room;

static inline void cache_check_room(void) {
	void *room = *run_room;
	if (room != cache_room) {
		memset(ev_cache, 0, sizeof(ev_cache));
		memset(has_cache, 0, sizeof(has_cache));
		memset(parent_cache, 0, sizeof(parent_cache));
		memset(draw0_table, 0, sizeof(draw0_table));
		for (int i = 0; i < DRAW_LIST_MAX; i++)
			draw_lists[i].valid = 0;
		for (int i = 0; i < 3; i++)
			step_lists[i].valid = 0;
		cache_room = room;
	}
}

static inline int32_t *obj_has_event_ids(int type, int number) {
	int32_t *p;
	memcpy(&p, obj_has_event + ((uint32_t)type << 11) + ((uint32_t)number << 3) + 4, sizeof(p));
	return p;
}

// The runner's g_ObjectHash lookup (HandleStep, Perform_Event_Object_ASync): buckets of 8 bytes, chained nodes
// {?, next, key, value}
static void *object_by_index(int index) {
	const char *hash = *(const char **)object_hash;
	if (!hash)
		return NULL;
	const char *buckets = PTR(hash, 0);
	uint32_t mask = U32(hash, 4);
	for (const char *node = PTR(buckets, 8 * ((uint32_t)index & mask)); node; node = PTR(node, 4))
		if (I32(node, 8) == index)
			return PTR(node, 0xc);
	return NULL;
}

// ASync's lookup: the object's CEvent for (type, number), NULL when the object or the event doesn't exist
static inline void *event_fresh(int index, int type, int number) {
	void *object = object_by_index(index);
	return object ? get_event(object, type, number) : NULL;
}

static inline void *event_lookup(int index, int type, int number) {
	uint32_t key = ((uint32_t)(index + 1) << 12) | ((uint32_t)type << 8) | (uint32_t)number;
	ev_slot *s = &ev_cache[(key * 2654435761u) >> 20];
	if (s->key != key) {
		s->event = event_fresh(index, type, number);
		s->key = key;
	} else if (rf_verify) {
		rf_v_event++;
		if (s->event != event_fresh(index, type, number)) {
			rf_v_event_bad++;
			if (!rf_v_first_bad_line)
				rf_v_first_bad_line = __LINE__;
		}
	}
	return s->event;
}

// --- 1. dispatch ---

static inline int fast_perform_index(char *self, char *other, int index, int type, int number) {
	if (I32(self, 0x50) != 1 || !*run_room || *new_room != -1 || type == 12 || (unsigned)type > 15 ||
			(unsigned)number > 255 || (unsigned)index >= (1u << 19)) {
		return 0;
	}
	void **event = event_lookup(index, type, number);
	if (!event) {
		rf_disp_none++;
		return 1;
	}
	int d = *depth;
	if (d >= 0x20)
		return 0;
	*depth = d + 1;
	int saved_object = *cur_object, saved_type = *cur_type, saved_number = *cur_number;
	*cur_type = type;
	*cur_object = (int)(intptr_t)event[1];
	*cur_number = number;
	char *code = event[0];
	if (code) {
		char *entry = PTR(code, 0x64);
		if (U32(code, 8) - 1 < 2 && entry) {
			// ExecuteIt's two call forms for compiled code, with the same arguments (compiled events read only
			// self and other)
			rf_disp_fast++;
			uint8_t relative = *argument_relative;
			*argument_relative = 0;
			*code_error = 0;
			RV result = {0, 0, 0};
			int32_t form = I32(code, 0x6c);
			if (form == 1)
				((code_fn)PTR(entry, 4))(self, other, &result, 0, 0);
			else
				((code2_fn)PTR(entry, 4))(self, other, form, &result);
			*argument_relative = relative;
		} else {
			rf_disp_slow++;
			event_execute(event, self, other);
		}
	}
	*cur_type = saved_type;
	*cur_object = saved_object;
	*cur_number = saved_number;
	*depth = *depth - 1;
	return 1;
}

static void ABI fast_perform(char *self, char *other, int type, int number) {
	if (disp_off) {
		orig_perform(self, other, type, number);
		return;
	}
	if (!self)
		return;
	cache_check_room();
	if (!fast_perform_index(self, other, I32(self, 0x84), type, number)) {
		rf_disp_fallback++;
		orig_perform(self, other, type, number);
	}
}

static void ABI fast_inherited(char *self, char *other) {
	if (disp_off || !self) {
		orig_inherited(self, other);
		return;
	}
	cache_check_room();
	int obj_id = *cur_object;
	int type = *cur_type;
	int number = *cur_number;
	if ((unsigned)obj_id >= OBJ_TABLE_MAX) {
		rf_disp_fallback++;
		orig_inherited(self, other);
		return;
	}
	int32_t p = parent_cache[obj_id];
	if (!p) {
		void *obj = object_by_index(obj_id);
		if (!obj) {
			p = 1;
		} else {
			int32_t pid = I32(obj, 0x5c);
			p = pid < 0 ? 2 : (pid + 3);
		}
		parent_cache[obj_id] = p;
	} else if (rf_verify) {
		void *obj = object_by_index(obj_id);
		int32_t fresh = !obj ? 1 : (I32(obj, 0x5c) < 0 ? 2 : (I32(obj, 0x5c) + 3));
		rf_v_event++;
		if (p != fresh) {
			rf_v_event_bad++;
			if (!rf_v_first_bad_line)
				rf_v_first_bad_line = __LINE__;
		}
	}
	if (p == 1) {
		rf_disp_fallback++;
		orig_inherited(self, other);
		return;
	}
	if (p == 2) {
		// Parent is -1: Perform_Event_Object checks self->kind==1, Run_Room, New_Room then looks up -1 -> NULL.
		if (I32(self, 0x50) != 1 || !*run_room || *new_room != -1) {
			rf_disp_fallback++;
			orig_inherited(self, other);
			return;
		}
		rf_disp_inherited++;
		rf_disp_none++;
		return;
	}
	if (!fast_perform_index(self, other, p - 3, type, number)) {
		rf_disp_fallback++;
		orig_inherited(self, other);
		return;
	}
	rf_disp_inherited++;
}

static int ABI fast_has(void *object, int type, int number) {
	if (disp_off || !object || (unsigned)type > 15 || (unsigned)number > 255)
		return orig_has(object, type, number);
	cache_check_room();
	uint32_t tn = ((uint32_t)type << 8) | (uint32_t)number;
	uint32_t h = (((uint32_t)(uintptr_t)object >> 3) ^ (tn * 0x9e3779b1u)) * 2654435761u;
	has_slot *s = &has_cache[h >> 20];
	if (s->object != object || s->tn != tn) {
		rf_has_miss++;
		s->has = orig_has(object, type, number);
		s->object = object;
		s->tn = tn;
	} else {
		rf_has_hit++;
		if (rf_verify) {
			rf_v_has++;
			if (s->has != orig_has(object, type, number)) {
				rf_v_has_bad++;
				if (!rf_v_first_bad_line)
					rf_v_first_bad_line = __LINE__;
			}
		}
	}
	return s->has;
}

static void perform(char *inst, int type, int number) {
	if (disp_on)
		fast_perform(inst, inst, type, number);
	else
		orig_perform(inst, inst, type, number);
}

// --- sprites ---

static inline char *sprite_data(int index) {
	if (index < 0 || index >= *n_sprites)
		return NULL;
	return (*(char ***)(sprite_items + 4))[index];
}

static int sprite_check(void) {
	int n = *n_sprites;
	for (int i = -2; i < n + 2; i++)
		if (sprite_data(i) != sprite_data_fn(i) || (sprite_data(i) != NULL) != (sprite_exists_fn(i) != 0))
			return -1;
	return 1;
}

// CInstance::SkeletonAnimation returns 0 without side effects: no skeleton instance and no skeleton sprite
static inline int no_skeleton(char *inst) {
	if (PTR(inst, 0x70))
		return 0;
	char *sprite = sprite_data(I32(inst, 0x88));
	return !sprite || I32(sprite, 0x84) != 2;
}

// --- 2. movement ---

// HandleInstanceMovement's "created before this pass" test (subs/sbcs/blt: a signed 64-bit compare)
static inline int created_before(char *inst, int64_t before) {
	return before >= *(int64_t *)(inst + 0x60);
}

static int fast_move_body(int arg) {
	if (move_off || *profile_flag) {
		rf_move_orig++;
		return orig_move(arg);
	}
	char *room = *run_room;
	if (!room || PTR(room, 0x94)) {
		rf_move_orig++;
		return orig_move(arg);
	}
	int64_t before = *create_counter;
	*create_counter = before + 1;
	char *inst = PTR(room, 0x5c);
	while (inst) {
		char *next = PTR(inst, 0x154);
		if (F32(inst, 0xd8) == 0.0f && F32(inst, 0xe0) == 0.0f && !PTR(inst, 0x138)) {
			float x = F32(inst, 0xb8), y = F32(inst, 0xbc);
			float nx = x + F32(inst, 0xe4), ny = y + F32(inst, 0xe8);
			int skip = no_skeleton(inst) && x == nx && y == ny;
			if (rf_verify) {
				// The original calls, compared with what the fast path assumes they do
				static uint8_t snap[0x190];
				memcpy(snap, inst, sizeof(snap));
				adapt_speed(inst);
				int ended = adapt_path(inst);
				int same = !ended && !memcmp(snap, inst, sizeof(snap));
				set_position(inst, F32(inst, 0xb8) + F32(inst, 0xe4), F32(inst, 0xbc) + F32(inst, 0xe8));
				if (skip)
					same = same && !memcmp(snap, inst, sizeof(snap));
				rf_v_move++;
				if (!same) {
					rf_v_move_bad++;
					if (!rf_v_first_bad_line)
						rf_v_first_bad_line = __LINE__;
				}
			} else if (!skip) {
				set_position(inst, nx, ny);
			}
			if (skip)
				rf_move_skip++;
			else
				rf_move_setpos++;
		} else {
			rf_move_full++;
			adapt_speed(inst);
			if (adapt_path(inst) && created_before(inst, before))
				perform(inst, 7, 8);
			set_position(inst, F32(inst, 0xb8) + F32(inst, 0xe4), F32(inst, 0xbc) + F32(inst, 0xe8));
		}
		inst = next;
	}
	return 0;
}

// --- 3. animation ---

typedef struct { float index, wrapped; int fire; } anim_out;

// GetFPS: the cached rate when there is one (read without the barriers: written on this thread), else the runner's
static inline double fps_now(void) {
	double v = *(volatile double *)(game_timer + 0x18);
	return v > 0.0 ? v : get_fps_fn(game_timer);
}

// Instance_Animate's result for an instance without a skeleton whose sprite is missing or a plain sprite. 0: the
// original must run. Nothing is written.
static int anim_compute(char *inst, anim_out *o) {
	if (I32(inst, 0x50) != 1 || PTR(inst, 0x70))
		return 0;
	char *sprite = sprite_data(I32(inst, 0x88));
	float index = F32(inst, 0x98);
	if (!sprite) {
		index = index + F32(inst, 0xa0);
	} else {
		if (PTR(sprite, 0x34) || I32(sprite, 0x84) == 2)
			return 0;
		if (I32(sprite, 0x80) == 1) {
			index = index + F32(inst, 0xa0) * F32(sprite, 0x7c);
		} else {
			float speed = F32(sprite, 0x7c);
			double fps = fps_now();
			if (fps != 0.0) {
				speed = speed / (float)fps;
				index = index + speed * F32(inst, 0xa0);
			}
		}
	}
	float frames = sprite ? (float)I32(sprite, 0x58) : 0.0f;
	float wrapped = F32(inst, 0x9c);
	o->fire = 0;
	if (index >= frames) {
		wrapped = frames + wrapped;
		index = index - frames;
		o->fire = 1;
	} else if (index < 0.0f) {
		wrapped = wrapped - frames;
		index = frames + index;
		o->fire = 1;
	}
	o->index = index;
	o->wrapped = wrapped;
	return 1;
}

static void fast_animate_body(char *inst) {
	if (anim_off || anim_checked < 0) {
		orig_animate(inst);
		return;
	}
	if (!anim_checked) {
		anim_checked = sprite_check();
		debugPrintf("[RUNNERFAST] sprite lookup check: %s\n", anim_checked > 0 ? "passed" : "FAILED, animation fast path off");
		if (anim_checked < 0) {
			orig_animate(inst);
			return;
		}
	}
	anim_out o;
	if (!anim_compute(inst, &o)) {
		rf_anim_fallback++;
		orig_animate(inst);
		return;
	}
	if (rf_verify) {
		// An animation end event could change what is compared: only compare when the object has none
		int event = o.fire && event_fresh(I32(inst, 0x84), 7, 7) != NULL;
		orig_animate(inst);
		if (event) {
			rf_v_anim_skipped++;
			return;
		}
		rf_v_anim++;
		if (memcmp(&o.index, inst + 0x98, 4) || memcmp(&o.wrapped, inst + 0x9c, 4)) {
			rf_v_anim_bad++;
			if (!rf_v_first_bad_line)
				rf_v_first_bad_line = __LINE__;
		}
		return;
	}
	rf_anim_native++;
	F32(inst, 0x98) = o.index;
	F32(inst, 0x9c) = o.wrapped;
	if (o.fire)
		perform(inst, 7, 7);
}

// exp_rfprof: the time spent in HandleInstanceMovement and Instance_Animate, fast or not (the A/B state)
static int ABI fast_move(int arg) {
	if (!rf_prof)
		return fast_move_body(arg);
	uint32_t t0 = sceKernelGetProcessTimeLow();
	int r = fast_move_body(arg);
	rf_move_us += sceKernelGetProcessTimeLow() - t0;
	rf_move_frames++;
	return r;
}

// At 30 ticks/s (combat30.c) the sprite animation runs twice per tick, as two 60 Hz ticks would; not again for an
// instance its animation end event destroyed or deactivated (flags +0x7c)
extern int c30_active, c30_anim;
#define C30_AGAIN(inst) (c30_active && c30_anim && !(U32(inst, 0x7c) & 3))
static void ABI fast_animate(char *inst) {
	if (!rf_prof) {
		fast_animate_body(inst);
		if (C30_AGAIN(inst))
			fast_animate_body(inst);
		return;
	}
	uint32_t t0 = sceKernelGetProcessTimeLow();
	fast_animate_body(inst);
	if (C30_AGAIN(inst))
		fast_animate_body(inst);
	rf_anim_us += sceKernelGetProcessTimeLow() - t0;
	rf_anim_calls++;
}

// --- 4. draw dispatch (ExecuteDrawEvent + DrawLayerInstanceElement) ---

static void fill_obj_ev(rf_obj_ev *e, int32_t obj_id, char *obj, int type, int number) {
	e->obj = obj;
	e->obj_id = obj_id;
	e->event = NULL;
	e->fn = NULL;
	e->form = 0;
	e->ev_obj = 0;
	if (!obj)
		return;
	void **ev = (void **)get_event(obj, type, number);
	e->event = ev;
	if (!ev)
		return;
	e->ev_obj = (int)(intptr_t)ev[1];
	char *code = (char *)ev[0];
	if (code) {
		char *entry = PTR(code, 0x64);
		if (U32(code, 8) - 1 < 2 && entry) {
			e->fn = PTR(entry, 4);
			e->form = I32(code, 0x6c);
		}
	}
}

static inline void dispatch_known(char *inst, int type, int number, const rf_obj_ev *e) {
	if (!bypass_ok || !disp_on || disp_off || !e->fn || I32(inst, 0x50) != 1 || !*run_room || *new_room != -1 ||
			*depth >= 0x20 || I32(inst, 0x84) != e->obj_id) {
		orig_perform(inst, inst, type, number);
		return;
	}
	int d = *depth;
	*depth = d + 1;
	int saved_object = *cur_object, saved_type = *cur_type, saved_number = *cur_number;
	*cur_type = type;
	*cur_object = e->ev_obj;
	*cur_number = number;
	uint8_t relative = *argument_relative;
	*argument_relative = 0;
	*code_error = 0;
	RV result = {0, 0, 0};
	if (e->form == 1)
		((code_fn)e->fn)(inst, inst, &result, 0, 0);
	else
		((code2_fn)e->fn)(inst, inst, e->form, &result);
	*argument_relative = relative;
	*cur_type = saved_type;
	*cur_object = saved_object;
	*cur_number = saved_number;
	*depth = *depth - 1;
}

static inline int layer_is_special(const char *layer) {
	if (U32(layer, 0x44) == 2 || I32(layer, 0x84) != -1)
		return 1;
	return ((U32(layer, 0x7c) & 0xffffffu) != 5u) && (*(const uint8_t *)(layer + 0x6c) != 0);
}

static inline void set_layer_depth(const char *layer) {
	if (*force_depth)
		*gr_depth = *forced_depth;
	else
		gr_3d_set_depth((float)I32(layer, 4));
}

static inline float shadow_layer_depth(const char *layer) {
	if (*force_depth)
		return *forced_depth;
	float d = (float)I32(layer, 4);
	if (d < -16000.0f)
		d = -16000.0f;
	if (d > 16000.0f)
		d = 16000.0f;
	return d;
}

static rf_draw_list *get_draw_list(int type, int number, int n) {
	int key = (type << 8) | number;
	rf_draw_list *dl = NULL;
	for (int i = 0; i < DRAW_LIST_MAX; i++) {
		if (draw_lists[i].key == key) {
			dl = &draw_lists[i];
			break;
		}
		if (!draw_lists[i].key && !dl)
			dl = &draw_lists[i];
	}
	if (!dl)
		return NULL;
	if (dl->key == key && dl->valid && dl->count == n)
		return dl;
	if (dl->cap < n) {
		rf_obj_ev *buf = (rf_obj_ev *)realloc(dl->objs, (size_t)n * sizeof(rf_obj_ev));
		if (!buf)
			return NULL;
		dl->objs = buf;
		dl->cap = n;
	}
	int32_t *ids = obj_has_event_ids(type, number);
	if (!ids)
		return NULL;
	int slot_ok = (n <= 254);
	if (slot_ok)
		memset(dl->slot_plus1, 0, sizeof(dl->slot_plus1));
	for (int i = 0; i < n; i++) {
		int32_t id = ids[i];
		char *obj = (char *)object_by_index(id);
		fill_obj_ev(&dl->objs[i], id, obj, type, number);
		if (slot_ok && (unsigned)id < OBJ_TABLE_MAX) {
			if (dl->slot_plus1[id])
				slot_ok = 0;
			else
				dl->slot_plus1[id] = (uint8_t)(i + 1);
		}
	}
	dl->key = key;
	dl->count = n;
	dl->slot_valid = slot_ok;
	dl->valid = 1;
	return dl;
}

static void collect_draw_cands(const rf_draw_list *dl, char **cands, int32_t *cand_layers,
		const rf_obj_ev **cand_evs, int *n_cands, int *cand_overflow,
		int *any_head_active, char **single_inst) {
	int nc = 0, ov = 0, active = 0;
	char *single = NULL;
	int n = dl->count;
	const rf_obj_ev *objs = dl->objs;
	for (int i = 0; i < n; i++) {
		char *obj = objs[i].obj;
		if (!obj)
			continue;
		char *node = PTR(obj, 0x38);
		if (!node)
			continue;
		char *head = PTR(node, 8);
		if (!head)
			continue;
		if ((U32(head, 0x7c) & 0x100001u) == 0) {
			active = 1;
			if (n == 1) {
				char *nxt = PTR(node, 0);
				if (!nxt || !PTR(nxt, 8))
					single = head;
			}
		}
		for (; node; node = PTR(node, 0)) {
			char *inst = PTR(node, 8);
			if (!inst)
				break;
			if ((U32(inst, 0x7c) & 0x100003u) == 0 && PTR(inst, 0x68)) {
				if (nc < DRAW_CAND_MAX) {
					cands[nc] = inst;
					cand_layers[nc] = I32(inst, 0x148);
					cand_evs[nc] = &objs[i];
					nc++;
				} else {
					ov = 1;
				}
			}
		}
	}
	*n_cands = nc;
	*cand_overflow = ov;
	*any_head_active = active;
	*single_inst = single;
}

// Lockstep reference cursor mirroring ExecuteDrawEvent (0xeefd98) instruction-for-instruction
typedef struct {
	int stage; // 1 = single_inst, 2 = layer_loop, 3 = done
	int type, number;
	uint32_t layer_mask;
	char *single_inst;
	char *layer;
	char *cur_layer;
	char *el;
	char *prev_el;
	int in_layer;
	float expected_depth;
	int depth_written;
	int layer_fired;
} draw_shadow_t;

static void draw_shadow_init(draw_shadow_t *sh, int type, int number, uint32_t layer_mask) {
	memset(sh, 0, sizeof(*sh));
	sh->type = type;
	sh->number = number;
	sh->layer_mask = layer_mask;
	sh->expected_depth = *gr_depth;
	if (!*script_instance) {
		int n = obj_numb_event[(type << 8) + number];
		if (n < 1) {
			sh->stage = 3;
			return;
		}
		int32_t *ids = obj_has_event_ids(type, number);
		int any_active = 0;
		char *single = NULL;
		for (int i = 0; i < n; i++) {
			char *obj = (char *)object_by_index(ids[i]);
			if (!obj)
				continue;
			char *node = PTR(obj, 0x38);
			if (!node)
				continue;
			char *inst = PTR(node, 8);
			if (!inst)
				continue;
			if ((U32(inst, 0x7c) & 0x100001u) != 0)
				continue;
			if (n == 1) {
				char *nxt = PTR(node, 0);
				any_active = 1;
				if (!nxt || !PTR(nxt, 8)) {
					single = inst;
					continue;
				}
			}
			any_active = 1;
			if (!single) {
				sh->stage = 2;
				sh->layer = *run_room ? PTR(*run_room, 0xa8) : NULL;
				return;
			}
		}
		if (!any_active) {
			sh->stage = 3;
			return;
		}
		if (single) {
			sh->stage = 1;
			sh->single_inst = single;
			return;
		}
	}
	sh->stage = 2;
	sh->layer = *run_room ? PTR(*run_room, 0xa8) : NULL;
}

static int draw_shadow_next(draw_shadow_t *sh, char **out_inst, float *out_depth, int *check_depth) {
	if (sh->stage == 3)
		return 0;
	if (sh->stage == 1) {
		sh->stage = 3;
		char *inst = sh->single_inst;
		char *layer = *run_room ? (char *)get_layer_from_id(*run_room, I32(inst, 0x148)) : NULL;
		if (!layer || !*(uint8_t *)(layer + 0x18) || !(U32(layer, 0x44) & sh->layer_mask))
			return 0;
		if ((U32(inst, 0x7c) & 0x100013u) == 0x10u && PTR(inst, 0x68) &&
				orig_has(PTR(inst, 0x68), sh->type, sh->number)) {
			sh->expected_depth = shadow_layer_depth(layer);
			sh->depth_written = 1;
			sh->layer_fired = 1;
			*out_inst = inst;
			*out_depth = sh->expected_depth;
			*check_depth = 1;
			return 1;
		}
		return 0;
	}
	for (;;) {
		if (!sh->in_layer) {
			while (sh->layer) {
				char *l = sh->layer;
				if (*(uint8_t *)(l + 0x18) && (U32(l, 0x44) & sh->layer_mask)) {
					sh->cur_layer = l;
					sh->expected_depth = shadow_layer_depth(l);
					sh->depth_written = 1;
					sh->layer_fired = 0;
					sh->el = PTR(l, 0x8c);
					sh->prev_el = NULL;
					sh->in_layer = 1;
					break;
				}
				sh->layer = PTR(l, 0xa0);
			}
			if (!sh->in_layer) {
				sh->stage = 3;
				return 0;
			}
		}
		if (sh->prev_el) {
			sh->el = PTR(sh->prev_el, 0x14);
			sh->prev_el = NULL;
		}
		while (sh->el) {
			char *el = sh->el;
			if (I32(el, 0) != 2) {
				sh->el = NULL;
				break;
			}
			char *inst = PTR(el, 0x20);
			if (!inst) {
				sh->el = PTR(el, 0x14);
				continue;
			}
			uint32_t flags = U32(inst, 0x7c);
			if (flags & 2u) {
				sh->el = NULL;
				break;
			}
			if ((flags & 0x100011u) != 0x10u) {
				sh->el = PTR(el, 0x14);
				continue;
			}
			char *obj = PTR(inst, 0x68);
			if (!obj || !orig_has(obj, sh->type, sh->number)) {
				sh->el = PTR(el, 0x14);
				continue;
			}
			sh->prev_el = el;
			*out_inst = inst;
			*out_depth = sh->expected_depth;
			*check_depth = !sh->layer_fired;
			sh->layer_fired = 1;
			return 1;
		}
		sh->in_layer = 0;
		sh->layer = PTR(sh->cur_layer, 0xa0);
	}
}

static void verify_draw_fire(draw_shadow_t *sh, char *inst, float cur_depth, unsigned line) {
	rf_v_draw++;
	char *ref_inst = NULL;
	float ref_depth = 0.0f;
	int check_depth = 0;
	if (!draw_shadow_next(sh, &ref_inst, &ref_depth, &check_depth)) {
		rf_v_draw_bad++;
		if (!rf_v_first_bad_line)
			rf_v_first_bad_line = line;
		return;
	}
	if (ref_inst != inst || (check_depth && memcmp(&cur_depth, &ref_depth, 4) != 0)) {
		rf_v_draw_bad++;
		if (!rf_v_first_bad_line)
			rf_v_first_bad_line = line;
		if (rf_draw_fault) {
			while (ref_inst && ref_inst != inst) {
				orig_perform(ref_inst, ref_inst, sh->type, sh->number);
				if (!draw_shadow_next(sh, &ref_inst, &ref_depth, &check_depth))
					break;
			}
		}
	}
}

static void verify_draw_end(draw_shadow_t *sh, float cur_depth, unsigned line) {
	char *ref_inst = NULL;
	float ref_depth = 0.0f;
	int check_depth = 0;
	while (draw_shadow_next(sh, &ref_inst, &ref_depth, &check_depth)) {
		rf_v_draw_bad++;
		if (!rf_v_first_bad_line)
			rf_v_first_bad_line = line;
		if (rf_draw_fault)
			orig_perform(ref_inst, ref_inst, sh->type, sh->number);
		else
			break;
	}
	if (!rf_draw_fault && sh->depth_written && !sh->layer_fired &&
			memcmp(&cur_depth, &sh->expected_depth, 4) != 0) {
		rf_v_draw_bad++;
		if (!rf_v_first_bad_line)
			rf_v_first_bad_line = line;
	}
}

static void fast_exec_draw_body(void *rect, int type, int number, uint32_t layer_mask) {
	if (draw_off || !bypass_ok) {
		rf_draw_orig++;
		orig_exec_draw(rect, type, number, layer_mask);
		return;
	}
	memcpy(g_room_extents, rect, 16);
	dirty_room_extents();
	if (*script_instance || (unsigned)type > 15 || (unsigned)number > 255) {
		rf_draw_fallback++;
		orig_exec_draw(rect, type, number, layer_mask);
		return;
	}
	int n = obj_numb_event[(type << 8) + number];
	if (n < 1) {
		if (rf_verify)
			rf_v_draw_passes++;
		rf_draw_skip_empty++;
		return;
	}
	cache_check_room();
	rf_draw_list *dl = get_draw_list(type, number, n);
	if (!dl) {
		rf_draw_fallback++;
		orig_exec_draw(rect, type, number, layer_mask);
		return;
	}
	char *cands[DRAW_CAND_MAX];
	int32_t cand_layers[DRAW_CAND_MAX];
	const rf_obj_ev *cand_evs[DRAW_CAND_MAX];
	int n_cands = 0, cand_overflow = 0, any_head_active = 0;
	char *single_inst = NULL;
	collect_draw_cands(dl, cands, cand_layers, cand_evs, &n_cands, &cand_overflow, &any_head_active, &single_inst);
	if (!any_head_active) {
		if (rf_verify) {
			draw_shadow_t sh;
			rf_v_draw_passes++;
			draw_shadow_init(&sh, type, number, layer_mask);
			if (sh.stage != 3) {
				rf_v_draw_bad++;
				if (!rf_v_first_bad_line)
					rf_v_first_bad_line = __LINE__;
			}
		}
		rf_draw_skip_none++;
		return;
	}
	if (single_inst) {
		rf_draw_fallback++;
		orig_exec_draw(rect, type, number, layer_mask);
		return;
	}
	char *room = *run_room;
	if (!room)
		return;
	char *first_layer = PTR(room, 0xa8);
	if (!first_layer)
		return;

	draw_shadow_t sh;
	if (rf_verify) {
		rf_v_draw_passes++;
		draw_shadow_init(&sh, type, number, layer_mask);
	}
	// Negative fault control: deliberately omit the first candidate on Draw GUI (64) or Draw End (73)
	char *fault_skip = NULL;
	if (rf_draw_fault && type == 8 && (number == 64 || number == 73) && n_cands > 0) {
		fault_skip = cands[0];
		cand_layers[0] = (int32_t)0x7fffffff;
	}

	char *last_vis_layer = NULL;
	char *last_depth_layer = NULL;
	int fired_any = 0;
	int need_refresh = 0;

	for (char *layer = first_layer; layer; layer = PTR(layer, 0xa0)) {
		if (!*(uint8_t *)(layer + 0x18) || !(U32(layer, 0x44) & layer_mask))
			continue;
		if (layer_is_special(layer)) {
			if (!fired_any) {
				rf_draw_fallback++;
				orig_exec_draw(rect, type, number, layer_mask);
				return;
			}
		}
		last_vis_layer = layer;
		if (need_refresh) {
			int dummy_active = 0;
			char *dummy_single = NULL;
			collect_draw_cands(dl, cands, cand_layers, cand_evs, &n_cands, &cand_overflow, &dummy_active, &dummy_single);
			if (fault_skip) {
				for (int j = 0; j < n_cands; j++)
					if (cands[j] == fault_skip)
						cand_layers[j] = (int32_t)0x7fffffff;
			}
			need_refresh = 0;
		}
		int32_t lid = I32(layer, 0);
		int hits = 0, hit_idx = -1;
		if (!cand_overflow) {
			for (int j = 0; j < n_cands; j++) {
				if (cand_layers[j] == lid) {
					hits++;
					hit_idx = j;
				}
			}
			if (hits == 0) {
				rf_draw_layers_skip++;
				continue;
			}
		}
		// Before firing the first event, confirm no remaining visible matching layer has a shader/effect/view
		if (!fired_any) {
			int later_special = 0;
			for (char *nl = PTR(layer, 0xa0); nl; nl = PTR(nl, 0xa0)) {
				if (*(uint8_t *)(nl + 0x18) && (U32(nl, 0x44) & layer_mask) && layer_is_special(nl)) {
					later_special = 1;
					break;
				}
			}
			if (later_special) {
				rf_draw_fallback++;
				orig_exec_draw(rect, type, number, layer_mask);
				return;
			}
		}
		char *el = PTR(layer, 0x8c);
		if (!cand_overflow && hits == 1 && el && I32(el, 0) == 2 && PTR(el, 0x20) == cands[hit_idx]) {
			char *inst = cands[hit_idx];
			uint32_t flags = U32(inst, 0x7c);
			if (!(flags & 2u) && (flags & 0x100011u) == 0x10u && PTR(inst, 0x68)) {
				set_layer_depth(layer);
				last_depth_layer = layer;
				if (rf_verify)
					verify_draw_fire(&sh, inst, *gr_depth, __LINE__);
				rf_draw_ev_direct++;
				fired_any = 1;
				dispatch_known(inst, type, number, cand_evs[hit_idx]);
				need_refresh = 1;
			}
			if (!need_refresh || !PTR(el, 0x14))
				continue;
			el = PTR(el, 0x14);
		}
		rf_draw_layers_walk++;
		for (; el; el = PTR(el, 0x14)) {
			if (I32(el, 0) != 2)
				break;
			char *inst = PTR(el, 0x20);
			if (!inst)
				continue;
			uint32_t flags = U32(inst, 0x7c);
			if (flags & 2u)
				break;
			if ((flags & 0x100011u) != 0x10u)
				continue;
			if (inst == fault_skip)
				continue;
			char *obj = PTR(inst, 0x68);
			if (!obj)
				continue;
			int idx = I32(inst, 0x84);
			const rf_obj_ev *ev = NULL;
			if (dl->slot_valid && (unsigned)idx < OBJ_TABLE_MAX) {
				uint8_t sp1 = dl->slot_plus1[idx];
				if (!sp1)
					continue;
				ev = &dl->objs[sp1 - 1];
				if (ev->obj != obj) {
					if (!orig_has(obj, type, number))
						continue;
					ev = NULL;
				}
			} else {
				if (!orig_has(obj, type, number))
					continue;
			}
			if (last_depth_layer != layer) {
				set_layer_depth(layer);
				last_depth_layer = layer;
			}
			if (rf_verify)
				verify_draw_fire(&sh, inst, *gr_depth, __LINE__);
			rf_draw_ev_walk++;
			fired_any = 1;
			if (ev)
				dispatch_known(inst, type, number, ev);
			else
				orig_perform(inst, inst, type, number);
			need_refresh = 1;
		}
	}
	if (last_vis_layer && last_depth_layer != last_vis_layer)
		set_layer_depth(last_vis_layer);
	if (rf_verify)
		verify_draw_end(&sh, *gr_depth, __LINE__);
}

static void ABI fast_exec_draw(void *rect, int type, int number, uint32_t layer_mask) {
	if (!rf_prof) {
		fast_exec_draw_body(rect, type, number, layer_mask);
		return;
	}
	uint32_t t0 = sceKernelGetProcessTimeLow();
	fast_exec_draw_body(rect, type, number, layer_mask);
	rf_draw_us += sceKernelGetProcessTimeLow() - t0;
	rf_draw_calls++;
}

static int fast_draw_inst_body(void *rect, void *layer, void *el) {
	if (draw_off || !bypass_ok) {
		rf_drawinst_orig++;
		return orig_draw_inst(rect, layer, el);
	}
	char *inst = PTR(el, 0x20);
	if (!inst)
		return 0;
	uint32_t flags = U32(inst, 0x7c);
	if ((flags & 0x100013u) != 0x10u || (flags & 0x1800000u) == 0x1800000u)
		return (flags & 2u) ? 1 : 0;
	char *obj = PTR(inst, 0x68);
	if (!obj)
		return 0;
	cache_check_room();
	int idx = I32(inst, 0x84);
	if ((unsigned)idx >= OBJ_TABLE_MAX) {
		rf_drawinst_orig++;
		return orig_draw_inst(rect, layer, el);
	}
	rf_draw0_slot *s = &draw0_table[idx];
	if (s->obj != obj) {
		s->has = orig_has(obj, 8, 0) != 0;
		s->event = NULL;
		s->fn = NULL;
		s->form = 0;
		s->ev_obj = 0;
		if (s->has) {
			void **ev = (void **)get_event(obj, 8, 0);
			s->event = ev;
			if (ev) {
				s->ev_obj = (int)(intptr_t)ev[1];
				char *code = (char *)ev[0];
				if (code) {
					char *entry = PTR(code, 0x64);
					if (U32(code, 8) - 1 < 2 && entry) {
						s->fn = PTR(entry, 4);
						s->form = I32(code, 0x6c);
					}
				}
			}
		}
		s->obj = obj;
	}
	if (rf_verify) {
		rf_v_drawinst++;
		int ref_has = orig_has(obj, 8, 0) != 0;
		int bad = (s->has != ref_has);
		if (!bad && s->has)
			bad = (s->event != event_fresh(idx, 8, 0));
		if (!bad && !s->has) {
			if (!anim_checked) {
				anim_checked = sprite_check();
				debugPrintf("[RUNNERFAST] sprite lookup check: %s\n",
					anim_checked > 0 ? "passed" : "FAILED, animation fast path off");
			}
			if (anim_checked > 0) {
				int spr_idx = I32(inst, 0x88);
				bad = (sprite_data(spr_idx) != (char *)sprite_data_fn(spr_idx));
			}
		}
		if (bad) {
			rf_v_drawinst_bad++;
			if (!rf_v_first_bad_line)
				rf_v_first_bad_line = __LINE__;
		}
	}
	if (s->has) {
		rf_drawinst_ev++;
		*ms_draw_instance = inst;
		rf_obj_ev tmp = {obj, s->event, s->fn, s->form, s->ev_obj, idx};
		dispatch_known(inst, 8, 0, &tmp);
		*ms_draw_instance = NULL;
		return 0;
	}
	rf_drawinst_spr++;
	if (!anim_checked) {
		anim_checked = sprite_check();
		debugPrintf("[RUNNERFAST] sprite lookup check: %s\n",
			anim_checked > 0 ? "passed" : "FAILED, animation fast path off");
	}
	int spr_idx = I32(inst, 0x88);
	char *spr = (anim_checked > 0) ? sprite_data(spr_idx) : (char *)sprite_data_fn(spr_idx);
	if (spr) {
		if (flags & 0x4000u)
			sprite_draw_simple_fn(spr, inst);
		else
			sprite_draw_fn(spr, inst);
	}
	return 0;
}

static int ABI fast_draw_inst(void *rect, void *layer, void *el) {
	if (!rf_prof)
		return fast_draw_inst_body(rect, layer, el);
	uint32_t t0 = sceKernelGetProcessTimeLow();
	int r = fast_draw_inst_body(rect, layer, el);
	rf_drawinst_us += sceKernelGetProcessTimeLow() - t0;
	rf_drawinst_calls++;
	return r;
}

// --- 5. step dispatch (HandleStep) ---

static rf_step_list *get_step_list(int step_num, int n) {
	rf_step_list *sl = &step_lists[step_num];
	if (sl->valid && sl->count == n)
		return sl;
	if (sl->cap < n) {
		rf_obj_ev *buf = (rf_obj_ev *)realloc(sl->objs, (size_t)n * sizeof(rf_obj_ev));
		if (!buf)
			return NULL;
		sl->objs = buf;
		sl->cap = n;
	}
	int32_t *ids = obj_has_event_ids(3, step_num);
	if (!ids)
		return NULL;
	for (int i = 0; i < n; i++) {
		int32_t id = ids[i];
		char *obj = (char *)object_by_index(id);
		fill_obj_ev(&sl->objs[i], id, obj, 3, step_num);
	}
	sl->count = n;
	sl->valid = 1;
	return sl;
}

typedef struct {
	int step_num;
	int n;
	int idx;
	int64_t before;
	int32_t *ids;
	char *node;
} step_shadow_t;

static void step_shadow_init(step_shadow_t *sh, int step_num, int n, int64_t before) {
	sh->step_num = step_num;
	sh->n = n;
	sh->idx = 0;
	sh->before = before;
	sh->ids = obj_has_event_ids(3, step_num);
	sh->node = NULL;
}

static int step_shadow_next(step_shadow_t *sh, char **out_inst) {
	for (;;) {
		while (sh->node) {
			char *inst = PTR(sh->node, 8);
			if (!inst) {
				sh->node = NULL;
				break;
			}
			sh->node = PTR(sh->node, 0);
			if ((U32(inst, 0x7c) & 0x100003u) == 0 && created_before(inst, sh->before)) {
				*out_inst = inst;
				return 1;
			}
		}
		while (sh->idx < sh->n) {
			int32_t id = sh->ids[sh->idx++];
			char *obj = (char *)object_by_index(id);
			if (!obj)
				continue;
			char *node = PTR(obj, 0x38);
			if (node) {
				sh->node = node;
				break;
			}
		}
		if (!sh->node)
			return 0;
	}
}

static void fast_handle_step_body(int step_num) {
	if (step_off || !bypass_ok || *profile_flag || (unsigned)step_num > 2) {
		rf_step_orig++;
		orig_handle_step(step_num);
		return;
	}
	cache_check_room();
	int n = obj_numb_event[(3 << 8) + step_num];
	if (n < 1) {
		int64_t before = *create_counter;
		*create_counter = before + 1;
		if (rf_verify)
			rf_v_step_passes++;
		return;
	}
	rf_step_list *sl = get_step_list(step_num, n);
	if (!sl) {
		rf_step_orig++;
		orig_handle_step(step_num);
		return;
	}
	int64_t before = *create_counter;
	*create_counter = before + 1;

	step_shadow_t sh;
	if (rf_verify) {
		rf_v_step_passes++;
		step_shadow_init(&sh, step_num, n, before);
	}
	const rf_obj_ev *objs = sl->objs;
	for (int i = 0; i < n; i++) {
		if (i + 4 < n && objs[i + 4].obj)
			__builtin_prefetch(objs[i + 4].obj + 0x38, 0, 0);
		char *obj = objs[i].obj;
		if (!obj)
			continue;
		char *node = PTR(obj, 0x38);
		if (!node)
			continue;
		while (node) {
			char *inst = PTR(node, 8);
			if (!inst)
				break;
			node = PTR(node, 0);
			if ((U32(inst, 0x7c) & 0x100003u) == 0 && created_before(inst, before)) {
				if (rf_verify) {
					rf_v_step++;
					char *ref_inst = NULL;
					int ok = step_shadow_next(&sh, &ref_inst) && ref_inst == inst &&
						objs[i].event == event_fresh(I32(inst, 0x84), 3, step_num);
					if (!ok) {
						rf_v_step_bad++;
						if (!rf_v_first_bad_line)
							rf_v_first_bad_line = __LINE__;
					}
				}
				rf_step_fast++;
				if (I32(inst, 0x84) == objs[i].obj_id && PTR(inst, 0x68) == obj)
					dispatch_known(inst, 3, step_num, &objs[i]);
				else
					orig_perform(inst, inst, 3, step_num);
			}
		}
	}
	if (rf_verify) {
		char *ref_inst = NULL;
		if (step_shadow_next(&sh, &ref_inst)) {
			rf_v_step_bad++;
			if (!rf_v_first_bad_line)
				rf_v_first_bad_line = __LINE__;
		}
	}
}

static void ABI fast_handle_step(int step_num) {
	if (!rf_prof) {
		fast_handle_step_body(step_num);
		return;
	}
	uint32_t t0 = sceKernelGetProcessTimeLow();
	fast_handle_step_body(step_num);
	rf_step_us += sceKernelGetProcessTimeLow() - t0;
	rf_step_calls++;
}

// --- install ---

// got: the helper's PLT GOT slot, looked up once (got_done). so_got_slot walks the PLT relocations with strcmp and bumps
// so_hook_generation, so a lookup in every report re-armed the report's check below and cost ~7 ms per report.
typedef struct { const char *name; uint32_t elf, w0, w1; uintptr_t addr; uintptr_t *got; int got_done; } helper;
// The runner functions dispatch bypasses: they must be the 1.1.10 code and not hooked by anyone
static helper bypassed[] = {
	{"_Z13Perform_EventP9CInstanceS0_ii", 0xf363f8, 0xe92d4df0, 0xe28db018, 0},
	{"_Z20Perform_Event_ObjectP9CInstanceS0_iii", 0xf3631c, 0xe92d4df0, 0xe28db018, 0},
	{"_Z26Perform_Event_Object_ASyncP9CInstanceS0_iii", 0xf361c8, 0xe92d4ff0, 0xe28db01c, 0},
	{"_ZN9CObjectGM17GetEventRecursiveEii", 0xd447e8, 0xe92d4ff0, 0xe28db01c, 0},
	{"_ZN9CObjectGM17HasEventRecursiveEii", 0xd448d4, 0xe92d4ff0, 0xe28db01c, 0},
	{"_ZN6CEvent7ExecuteEP9CInstanceS1_", 0xf35f44, 0xe92d4830, 0xe28db008, 0},
	{"_Z12Code_ExecuteP9CInstanceS0_P5CCodeP6RValuei", 0xeca178, 0xe92d4800, 0xe1a0b00d, 0},
	{"_Z9ExecuteItP9CInstanceS0_P5CCodeP6RValuei", 0xec9fcc, 0xe92d4bf0, 0xe28db018, 0},
};
#define N_BYPASSED (sizeof(bypassed) / sizeof(bypassed[0]))

static int bypassed_intact(uintptr_t bias) {
	for (unsigned i = 0; i < N_BYPASSED; i++) {
		helper *h = &bypassed[i];
		if (!h->addr)
			h->addr = so_symbol(&yoyoloader_mod, h->name);
		if (!h->addr || h->addr != bias + h->elf || U32(h->addr, 0) != h->w0 || U32(h->addr, 4) != h->w1)
			return 0;
		if (!h->got_done) {
			h->got = so_got_slot(&yoyoloader_mod, h->name);
			h->got_done = 1;
		}
		if (h->got && *h->got != h->addr)
			return 0;
	}
	return 1;
}

// Points one bl/b at `site` (to the linker veneer or straight to `func`) at replacement through an 8-byte veneer
static int patch_call(uintptr_t bias, uint32_t site_elf, uint32_t veneer_elf, uintptr_t func, void *replacement) {
	uintptr_t site = bias + site_elf;
	uint32_t ins = U32(site, 0);
	if ((ins >> 24) != 0xeb && (ins >> 24) != 0xea)
		return 0;
	uintptr_t target = site + 8 + (uintptr_t)((int32_t)(ins << 8) >> 6);
	if (target != bias + veneer_elf && target != func)
		return 0;
	uint32_t *veneer = (uint32_t *)so_alloc_near(&yoyoloader_mod, site, 8);
	if (!veneer)
		return 0;
	int64_t delta = (int64_t)(uintptr_t)veneer - (int64_t)site - 8;
	if (delta < -(1 << 25) || delta >= (1 << 25))
		return 0;
	uint32_t code[2] = {0xe51ff004, (uint32_t)replacement}; // ldr pc, [pc, #-4]; .word replacement
	kuKernelCpuUnrestrictedMemcpy(veneer, code, sizeof(code));
	kuKernelFlushCaches(veneer, sizeof(code));
	uint32_t branch = (ins & 0xff000000) | (((uint32_t)delta >> 2) & 0xffffff);
	kuKernelCpuUnrestrictedMemcpy((void *)site, &branch, 4);
	kuKernelFlushCaches((void *)site, 4);
	return 1;
}

#define SYM(name) so_symbol(&yoyoloader_mod, name)

void runner_fast_install(void) {
	if (exp_flag("runnerfast0")) {
		debugPrintf("runner fast paths: off (exp_runnerfast0)\n");
		return;
	}
	uintptr_t handle_step = SYM("_Z10HandleStepi");
	uintptr_t bias = handle_step - A_HANDLE_STEP;
	object_hash = (void **)SYM("g_ObjectHash");
	run_room = (void **)SYM("Run_Room");
	new_room = (int *)SYM("New_Room");
	cur_object = (int *)SYM("Current_Object");
	cur_type = (int *)SYM("Current_Event_Type");
	cur_number = (int *)SYM("Current_Event_Number");
	argument_relative = (uint8_t *)SYM("Argument_Relative");
	code_error = (uint8_t *)SYM("Code_Error_Occured");
	profile_flag = (uint8_t *)SYM("g_bProfile");
	game_timer = (char *)SYM("g_GameTimer");
	sprite_items = (char *)SYM("g_SpriteItems");
	n_sprites = (int *)SYM("g_NumberOfSprites");
	create_counter = (int64_t *)SYM("_ZN9CInstance23ms_CurrentCreateCounterE");
	orig_perform = (perform_fn)SYM("_Z13Perform_EventP9CInstanceS0_ii");
	get_event = (get_event_fn)SYM("_ZN9CObjectGM17GetEventRecursiveEii");
	orig_has = (has_event_fn)SYM("_ZN9CObjectGM17HasEventRecursiveEii");
	event_execute = (execute_fn)SYM("_ZN6CEvent7ExecuteEP9CInstanceS1_");
	adapt_speed = (inst_fn)SYM("_ZN9CInstance11Adapt_SpeedEv");
	adapt_path = (inst_int_fn)SYM("_ZN9CInstance10Adapt_PathEv");
	set_position = (setpos_fn)SYM("_ZN9CInstance11SetPositionEff");
	get_fps_fn = (fps_fn)SYM("_ZN13CTimingSource6GetFPSEv");
	sprite_data_fn = (sprite_fn)SYM("_Z11Sprite_Datai");
	sprite_exists_fn = (sprite_fn)SYM("_Z13Sprite_Existsi");
	uintptr_t animate = SYM("_Z16Instance_AnimateP9CInstance");
	uintptr_t move = SYM("_Z22HandleInstanceMovementb");
	uintptr_t exec_draw = SYM("_Z16ExecuteDrawEventP9tagYYRECTiii");
	uintptr_t draw_inst = SYM("_Z24DrawLayerInstanceElementP9tagYYRECTP6CLayerP21CLayerInstanceElement");
	dirty_room_extents = (void_fn)SYM("_Z16DirtyRoomExtentsv");
	gr_3d_set_depth = (float_fn)SYM("_Z15GR_3D_Set_Depthf");
	get_layer_from_id = (get_layer_fn)SYM("_ZN13CLayerManager14GetLayerFromIDEP5CRoomi");
	sprite_draw_fn = (spr_draw_fn)SYM("_ZN7CSprite4DrawEP9CInstance");
	sprite_draw_simple_fn = (spr_draw_fn)SYM("_ZN7CSprite10DrawSimpleEP9CInstance");
	g_room_extents = (char *)SYM("g_roomExtents");
	script_instance = (void **)SYM("_ZN13CLayerManager17m_pScriptInstanceE");
	force_depth = (uint8_t *)SYM("_ZN13CLayerManager12m_ForceDepthE");
	forced_depth = (float *)SYM("_ZN13CLayerManager13m_ForcedDepthE");
	gr_depth = (float *)SYM("GR_Depth");
	ms_draw_instance = (void **)SYM("_ZN15CSkeletonSprite15ms_drawInstanceE");
	obj_numb_event = (int32_t *)SYM("obj_numb_event");
	obj_has_event = (char *)SYM("obj_has_event");
	if (!handle_step || !object_hash || !run_room || !new_room || !cur_object || !cur_type || !cur_number ||
			!argument_relative || !code_error || !profile_flag || !game_timer || !sprite_items || !n_sprites ||
			!create_counter || !orig_perform || !get_event || !orig_has || !event_execute || !adapt_speed ||
			!adapt_path || !set_position || !get_fps_fn || !sprite_data_fn || !sprite_exists_fn || !animate || !move ||
			animate != bias + 0xf7bd84 || move != bias + 0xf7ae28) {
		debugPrintf("runner fast paths: NOT installed (symbols)\n");
		return;
	}
	depth = (int *)(bias + A_DEPTH);
	rf_verify = exp_flag("runnerfastverify");
	rf_draw_fault = exp_flag("rfdrawfault");
	rf_prof = exp_flag("rfprof");
	int ab = exp_flag("rfab");
	rf_ab_dispatch = ab || exp_flag("rfabdispatch");
	rf_ab_move = ab || exp_flag("rfabmove");
	rf_ab_anim = ab || exp_flag("rfabanim");
	rf_ab_draw = ab || exp_flag("rfabdraw");
	rf_ab_step = ab || exp_flag("rfabstep");
	bypass_ok = bypassed_intact(bias);

	if (!exp_flag("rfdispatch0")) {
		if (!bypass_ok) {
			debugPrintf("runner fast paths: dispatch NOT installed (Perform_Event chain not the 1.1.10 code or hooked)\n");
		} else {
			static const struct { uint32_t site, plt; int has; } sites[] = {
				{0xf74fa4, VENEER_PERFORM, 0},    // HandleStep
				{0xef10c8, VENEER_HAS_EVENT, 1}, // DrawLayerInstanceElement
				{0xef10f0, VENEER_PERFORM, 0},
				{0xeeff5c, VENEER_HAS_EVENT, 1}, // ExecuteDrawEvent, layer loop
				{0xeeff78, VENEER_PERFORM, 0},
				{0xef0318, VENEER_HAS_EVENT, 1}, // ExecuteDrawEvent, single instance
				{0xef0374, VENEER_PERFORM, 0},
				{0xf7af88, VENEER_PERFORM, 0},   // HandleInstanceMovement, path end
				{0xf7bfc0, VENEER_PERFORM, 0},   // Instance_Animate, animation end (tail call)
				{0xdfe968, VENEER_PERFORM, 0},   // YYGML_event_user (tail call, leaves entry intact)
				{0xdfe99c, VENEER_PERFORM, 0},   // F_EventUser (tail call)
				{0xdfe8d0, VENEER_PERFORM, 0},   // YYGML_event_perform (tail call)
			};
			int patched = 0;
			for (unsigned i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
				int ok = sites[i].has ? patch_call(bias, sites[i].site, sites[i].plt, (uintptr_t)orig_has, fast_has)
					: patch_call(bias, sites[i].site, sites[i].plt, (uintptr_t)orig_perform, fast_perform);
				if (ok)
					patched++;
				else
					debugPrintf("runner fast paths: call site 0x%08X not patched\n", sites[i].site);
			}
			uintptr_t inh = SYM("_Z21YYGML_event_inheritedP9CInstanceS0_");
			if (inh && inh == bias + 0xdfe758)
				inherited_on = (orig_inherited = (inherited_fn)entry_hook(inh, fast_inherited)) != NULL;
			disp_on = patched > 0 || inherited_on;
			debugPrintf("runner fast paths: dispatch %s (%d of %u call sites, inherited %s)\n",
				disp_on ? "installed" : "NOT installed",
				patched, (unsigned)(sizeof(sites) / sizeof(sites[0])), inherited_on ? "ok" : "no");
		}
	}
	if (!exp_flag("rfmove0")) {
		move_on = (orig_move = (move_fn)entry_hook(move, fast_move)) != NULL;
		debugPrintf("runner fast paths: movement %s\n", move_on ? "installed" : "NOT installed");
	}
	if (!exp_flag("rfanim0")) {
		anim_on = (orig_animate = (inst_fn)entry_hook(animate, fast_animate)) != NULL;
		runner_fast_anim_on = anim_on;
		debugPrintf("runner fast paths: animation %s\n", anim_on ? "installed" : "NOT installed");
	}
	if (!exp_flag("rfdraw0")) {
		int draw_syms = bypass_ok && exec_draw == bias + A_EXEC_DRAW && draw_inst == bias + A_DRAW_INST &&
			dirty_room_extents && gr_3d_set_depth && get_layer_from_id && sprite_draw_fn && sprite_draw_simple_fn &&
			g_room_extents && script_instance && force_depth && forced_depth && gr_depth && ms_draw_instance &&
			obj_numb_event && obj_has_event;
		if (!draw_syms) {
			debugPrintf("runner fast paths: draw NOT installed (symbols or bypassed helper)\n");
		} else {
			draw_on = (orig_exec_draw = (exec_draw_fn)entry_hook(exec_draw, fast_exec_draw)) != NULL;
			draw_inst_on = (orig_draw_inst = (draw_inst_fn)entry_hook(draw_inst, fast_draw_inst)) != NULL;
			debugPrintf("runner fast paths: draw %s (exec_draw %s, draw_inst %s)\n",
				(draw_on || draw_inst_on) ? "installed" : "NOT installed",
				draw_on ? "ok" : "no", draw_inst_on ? "ok" : "no");
		}
	}
	if (!exp_flag("rfstep0")) {
		if (!bypass_ok || !obj_numb_event || !obj_has_event) {
			debugPrintf("runner fast paths: step NOT installed (symbols or bypassed helper)\n");
		} else {
			step_on = (orig_handle_step = (handle_step_fn)entry_hook(handle_step, fast_handle_step)) != NULL;
			debugPrintf("runner fast paths: step %s\n", step_on ? "installed" : "NOT installed");
		}
	}
	if (rf_verify)
		debugPrintf("runner fast paths: verify on (exp_runnerfastverify%s)\n",
			rf_draw_fault ? ", exp_rfdrawfault" : "");
}

void runner_fast_report(int frames) {
	if ((!disp_on && !move_on && !anim_on && !draw_on && !draw_inst_on && !step_on) || frames <= 0)
		return;
	// A hook added on a bypassed helper since install (profilers): bypassed fast paths stay off from then on
	static unsigned generation;
	if (bypass_ok && generation != so_hook_generation) {
		generation = so_hook_generation;
		if (!bypassed_intact((uintptr_t)orig_perform - 0xf363f8)) {
			bypass_ok = 0;
			disp_on = 0;
			disp_off = 1;
			draw_off = 1;
			step_off = 1;
			rf_ab_dispatch = rf_ab_draw = rf_ab_step = 0;
			debugPrintf("[RUNNERFAST] dispatch off: a bypassed helper was hooked\n");
		}
	}
	float f = (float)frames;
	debugPrintf("[RUNNERFAST] dispatch: fast %.1f (inh %.1f), runner %.1f, no event %.1f, fallback %.1f; has-event hit %.1f miss "
		"%.1f | move: skipped %.1f, setpos %.1f, full %.1f, original %.1f | anim: native %.1f, fallback %.1f (per frame) | "
		"A/B dispatch %s move %s anim %s draw %s step %s\n",
		rf_disp_fast / f, rf_disp_inherited / f, rf_disp_slow / f, rf_disp_none / f, rf_disp_fallback / f, rf_has_hit / f, rf_has_miss / f,
		rf_move_skip / f, rf_move_setpos / f, rf_move_full / f, rf_move_orig / f, rf_anim_native / f,
		rf_anim_fallback / f,
		!disp_on ? "-" : disp_off ? "off" : "on", !move_on ? "-" : move_off ? "off" : "on",
		!anim_on ? "-" : anim_off ? "off" : "on",
		!(draw_on || draw_inst_on) ? "-" : draw_off ? "off" : "on",
		!step_on ? "-" : step_off ? "off" : "on");
	if (draw_on || draw_inst_on || step_on)
		debugPrintf("[RUNNERFAST] draw: skip_empty %.1f skip_none %.1f layers_skip %.1f walk %.1f direct %.1f "
			"walk_ev %.1f fb %.1f orig %.1f | draw_inst: ev %.1f spr %.1f orig %.1f | step: fast %.1f orig %.1f (per frame)\n",
			rf_draw_skip_empty / f, rf_draw_skip_none / f, rf_draw_layers_skip / f, rf_draw_layers_walk / f,
			rf_draw_ev_direct / f, rf_draw_ev_walk / f, rf_draw_fallback / f, rf_draw_orig / f,
			rf_drawinst_ev / f, rf_drawinst_spr / f, rf_drawinst_orig / f,
			rf_step_fast / f, rf_step_orig / f);
	if (rf_verify) {
		debugPrintf("[RUNNERFAST] verify: events %u (%u mismatches), has-event %u (%u), movement %u (%u), animation %u "
			"(%u; %u not compared: end event) (session)\n",
			rf_v_event, rf_v_event_bad, rf_v_has, rf_v_has_bad, rf_v_move, rf_v_move_bad, rf_v_anim, rf_v_anim_bad,
			rf_v_anim_skipped);
		debugPrintf("[RUNNERFAST] verify2: exec_draw %u passes %u events (%u mismatches), draw_inst %u (%u), "
			"handle_step %u passes %u events (%u) (session)\n",
			rf_v_draw_passes, rf_v_draw, rf_v_draw_bad, rf_v_drawinst, rf_v_drawinst_bad,
			rf_v_step_passes, rf_v_step, rf_v_step_bad);
	}
	if (rf_v_first_bad_line)
		debugPrintf("[RUNNERFAST] first mismatch: runner_fast.c:%u\n", rf_v_first_bad_line);
	rf_disp_fast = rf_disp_inherited = rf_disp_slow = rf_disp_none = rf_disp_fallback = rf_has_hit = rf_has_miss = 0;
	rf_move_skip = rf_move_setpos = rf_move_full = rf_move_orig = 0;
	rf_anim_native = rf_anim_fallback = 0;
	rf_draw_skip_empty = rf_draw_skip_none = rf_draw_layers_skip = rf_draw_layers_walk = 0;
	rf_draw_ev_direct = rf_draw_ev_walk = rf_draw_fallback = rf_draw_orig = 0;
	rf_drawinst_ev = rf_drawinst_spr = rf_drawinst_orig = 0;
	rf_step_fast = rf_step_orig = 0;
	if (rf_prof) {
		debugPrintf("[RUNNERFAST] time: movement %.3f ms/frame, animation %.3f ms/frame (%.1f instances, %.3f us each) | "
			"exec_draw %.3f (%.1f) draw_inst %.3f (%.1f) handle_step %.3f (%.1f)\n",
			rf_move_us / 1000.0f / f, rf_anim_us / 1000.0f / f, rf_anim_calls / f,
			rf_anim_calls ? (float)rf_anim_us / rf_anim_calls : 0.0f,
			rf_draw_us / 1000.0f / f, rf_draw_calls / f,
			rf_drawinst_us / 1000.0f / f, rf_drawinst_calls / f,
			rf_step_us / 1000.0f / f, rf_step_calls / f);
		rf_move_us = rf_anim_us = rf_move_frames = rf_anim_calls = 0;
		rf_draw_us = rf_draw_calls = rf_drawinst_us = rf_drawinst_calls = rf_step_us = rf_step_calls = 0;
	}
	if (rf_ab_dispatch)
		disp_off = !disp_off;
	if (rf_ab_move)
		move_off = !move_off;
	if (rf_ab_anim)
		anim_off = !anim_off;
	if (rf_ab_draw)
		draw_off = !draw_off;
	if (rf_ab_step)
		step_off = !step_off;
}
