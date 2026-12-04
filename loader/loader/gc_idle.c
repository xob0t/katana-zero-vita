/*
 * gc_idle.c
 *
 * Exact idle GC gate (work/cpu_recon/REPORT.md Rank #3): in steady-state gameplay Katana ZERO allocates
 * 0.0-0.1 GC arrays/frame and 0.0 objects/frame, and has zero weak_ref_* or gc_* calls in GML. Yet DoAStep
 * (0xf7c708) unconditionally calls DoGenerationalGC(-1) (0xed1ad8) every frame, burning ~0.37-0.46 ms/frame
 * clearing g_pGCMap, resetting dynamic roots, and scanning live roots even when nothing new was allocated.
 *
 * Design:
 * - Entry-hooks _ZN6YYSlotI12YYObjectBaseE9allocSlotEPS0_ (0xd578cc), the single slot allocator called by all
 *   19 GC-managed object/array constructors (GCArrayThing, YYObjectBase::Alloc, CScriptRef, CWeakRef, proxies,
 *   CInstance, etc.). Does not hook ARRAY_RefAlloc or YYObjectBase::Alloc, so it composes cleanly with
 *   exp_gcalloc (gcalloc.c). CInstance objects (identified by their vtable _ZTV9CInstance + 8, already written
 *   before allocSlot) free their own slots directly in CInstance::~CInstance (CRoom::RemoveMarked) rather than
 *   through MarkAndSweepGen, so only non-CInstance GC allocations increment allocs_since_gc.
 * - Entry-hooks _Z16DoGenerationalGCi (0xed1ad8). When gen == -1, g_GCstate == 0 (no in-progress incremental
 *   mark or disposal retry), g_fForceSingleGC == 0, g_fGarbageCollection != 0, g_fDoGC != 0, New_Room == -1,
 *   and Current_Room == last_room: skips calling the original (and clears g_fDidGC = 0 as DoGenerationalGC's
 *   prologue does) unless allocs_since_gc >= 64 or frames_since_gc >= 60.
 * - Always runs immediately for explicit collections (gen >= 0, e.g. DoFullGC(4)), g_GCstate != 0,
 *   g_fForceSingleGC != 0, room transitions (Current_Room != last_room), or >= 64 GC allocations / 60 frames.
 *
 * Switches:
 * - exp_gcidle0: off (original DoGenerationalGC every frame)
 * - exp_gcidleab: in-run A/B (toggles gate on/off every 2-second profiling report window; debugMode)
 */

#include <vitasdk.h>
#include <stdint.h>
#include <string.h>

#include "main.h"
#include "so_util.h"
#include "hooks.h"

extern int debugMode;
extern int replays;
extern int replay_native_active;
extern size_t newlib_heap_used(void);

#define GC_IDLE_ALLOC_THRESH 64u
#define GC_IDLE_FRAME_CADENCE 30u
#define GC_IDLE_SLOT_DELTA 32u
#define GC_IDLE_HEAP_THRESH (128u * 1024u)

static void (*orig_do_gc)(int gen);
static int (*orig_alloc_slot)(void *slot_mgr, void *obj);
static int (*find_local_slot)(const char *name);
static int (*is_gc_thread_done)(void);

static int32_t *gc_state;
static uint8_t *f_force_single;
static uint8_t *f_garbage_collection;
static uint8_t *f_do_gc;
static uint8_t *f_did_gc;
static int32_t *gc_current_room;
static int32_t *gc_new_room;
static uint32_t *slot_objects; // g_slotObjects: [0]=array, [1]=extent, [2]=occupied
static int32_t *objects_to_dispose_size;
static void **p_gc_thread;
static const void *cinstance_vtable;

static int gc_idle_on;
static int gc_idle_ab;
static int gc_idle_ab_off;
static int dispose_slot_checked;
static int dispose_slot = -1;

static uint32_t allocs_since_gc;
static uint32_t frames_since_gc;
static int32_t last_room = -0x7fffffff;
static uint32_t last_occupied;
static size_t last_heap_used;

// Per-window stats for [GCIDLE]
static uint32_t stat_skipped;
static uint32_t stat_ran;
static uint32_t stat_ran_alloc;
static uint32_t stat_ran_cadence;
static uint32_t stat_ran_room;
static uint32_t stat_ran_slot;
static uint32_t stat_ran_heap;
static uint32_t stat_ran_cont;
static uint32_t stat_ran_explicit;
static uint32_t stat_gc_allocs;
static uint32_t stat_inst_allocs;

static int alloc_slot_hook(void *slot_mgr, void *obj) {
	if (slot_mgr == (void *)slot_objects) {
		const void *vptr = NULL;
		if (obj)
			memcpy(&vptr, obj, sizeof(vptr));
		if (vptr == cinstance_vtable) {
			stat_inst_allocs++;
		} else {
			allocs_since_gc++;
			stat_gc_allocs++;
		}
	}
	return orig_alloc_slot(slot_mgr, obj);
}

// The collections that ran, for perf_log.c ([ROOMPERF], [SLOWFRAME])
extern uint32_t perf_gc_runs, perf_gc_us;
static void timed_do_gc(int gen) {
	uint32_t t0 = sceKernelGetProcessTimeLow();
	orig_do_gc(gen);
	perf_gc_us += sceKernelGetProcessTimeLow() - t0;
	perf_gc_runs++;
}

static void do_generational_gc_hook(int gen) {
	int32_t state = *gc_state;
	int32_t room = *gc_current_room;
	uint32_t occupied = slot_objects[2];
	size_t heap_now = newlib_heap_used();

	if (!dispose_slot_checked && room >= 0) {
		dispose_slot = find_local_slot("@@Dispose@@");
		dispose_slot_checked = 1;
		if (debugMode)
			debugPrintf("[GCIDLE] dispose_slot=%d dispose_size=%d gc_thread=%p\n",
				dispose_slot, (int)*objects_to_dispose_size, *p_gc_thread);
	}

	if (gc_idle_ab && gc_idle_ab_off) {
		if (state == 0) {
			allocs_since_gc = 0;
			frames_since_gc = 0;
			last_room = room;
		}
		timed_do_gc(gen);
		if (*gc_state == 0) {
			frames_since_gc = 0;
			last_room = *gc_current_room;
			last_occupied = slot_objects[2];
			last_heap_used = newlib_heap_used();
		}
		stat_ran++;
		return;
	}

	int worker_busy = (*p_gc_thread != NULL && !is_gc_thread_done());
	int dispose_pending = (*objects_to_dispose_size != 0 || !dispose_slot_checked || dispose_slot >= 0);

	if (gen == -1 && state == 0 && !*f_force_single && *f_garbage_collection && *f_do_gc &&
		*gc_new_room == -1 && !worker_busy && !dispose_pending) {
		int room_changed = (room != last_room);
		int slot_changed = (occupied + GC_IDLE_SLOT_DELTA <= last_occupied) ||
			(occupied >= last_occupied + GC_IDLE_SLOT_DELTA);
		int heap_grew = (heap_now > last_heap_used + GC_IDLE_HEAP_THRESH);
		if (!room_changed && !slot_changed && !heap_grew &&
			allocs_since_gc < GC_IDLE_ALLOC_THRESH && frames_since_gc < GC_IDLE_FRAME_CADENCE) {
			*f_did_gc = 0;
			frames_since_gc++;
			stat_skipped++;
			return;
		}
		if (room_changed)
			stat_ran_room++;
		else if (heap_grew)
			stat_ran_heap++;
		else if (slot_changed)
			stat_ran_slot++;
		else if (allocs_since_gc >= GC_IDLE_ALLOC_THRESH)
			stat_ran_alloc++;
		else
			stat_ran_cadence++;
		allocs_since_gc = 0;
		frames_since_gc = 0;
		last_room = room;
	} else if (state != 0) {
		stat_ran_cont++;
	} else {
		stat_ran_explicit++;
		if (gen >= 0 || *f_force_single) {
			allocs_since_gc = 0;
			frames_since_gc = 0;
			last_room = room;
		}
	}

	timed_do_gc(gen);
	if (*gc_state == 0) {
		frames_since_gc = 0;
		last_room = *gc_current_room;
		last_occupied = slot_objects[2];
		last_heap_used = newlib_heap_used();
	}
	stat_ran++;
}

void gc_idle_install(void) {
	if (exp_flag("gcidle0")) {
		debugPrintf("idle GC gate: off (exp_gcidle0)\n");
		return;
	}
	if (replays && !replay_native_active) {
		debugPrintf("idle GC gate: off (stock GML replays)\n");
		return;
	}
	uintptr_t do_gc_addr = so_symbol(&yoyoloader_mod, "_Z16DoGenerationalGCi");
	uintptr_t alloc_addr = so_symbol(&yoyoloader_mod, "_ZN6YYSlotI12YYObjectBaseE9allocSlotEPS0_");
	uintptr_t cinst_vtv = so_symbol(&yoyoloader_mod, "_ZTV9CInstance");
	find_local_slot = (int (*)(const char *))so_symbol(&yoyoloader_mod, "_Z39Code_Variable_Find_Slot_From_Local_NamePKc");
	is_gc_thread_done = (int (*)(void))so_symbol(&yoyoloader_mod, "_Z14IsGCThreadDonev");
	gc_state = (int32_t *)so_symbol(&yoyoloader_mod, "g_GCstate");
	f_force_single = (uint8_t *)so_symbol(&yoyoloader_mod, "g_fForceSingleGC");
	f_garbage_collection = (uint8_t *)so_symbol(&yoyoloader_mod, "g_fGarbageCollection");
	f_do_gc = (uint8_t *)so_symbol(&yoyoloader_mod, "g_fDoGC");
	f_did_gc = (uint8_t *)so_symbol(&yoyoloader_mod, "g_fDidGC");
	gc_current_room = (int32_t *)so_symbol(&yoyoloader_mod, "Current_Room");
	gc_new_room = (int32_t *)so_symbol(&yoyoloader_mod, "New_Room");
	slot_objects = (uint32_t *)so_symbol(&yoyoloader_mod, "g_slotObjects");
	objects_to_dispose_size = (int32_t *)so_symbol(&yoyoloader_mod, "g_ObjectsToDisposeSize");
	p_gc_thread = (void **)so_symbol(&yoyoloader_mod, "g_pGCThread");

	if (!do_gc_addr || !alloc_addr || !cinst_vtv || !find_local_slot || !is_gc_thread_done || !gc_state ||
		!f_force_single || !f_garbage_collection || !f_do_gc || !f_did_gc || !gc_current_room || !gc_new_room ||
		!slot_objects || !objects_to_dispose_size || !p_gc_thread) {
		debugPrintf("idle GC gate: NOT installed (missing symbols)\n");
		return;
	}
	cinstance_vtable = (const void *)(cinst_vtv + 8);
	last_room = *gc_current_room;
	last_occupied = slot_objects[2];
	last_heap_used = newlib_heap_used();

	orig_alloc_slot = entry_hook(alloc_addr, alloc_slot_hook);
	if (!orig_alloc_slot) {
		debugPrintf("idle GC gate: NOT installed (allocSlot hook failed)\n");
		return;
	}
	orig_do_gc = entry_hook(do_gc_addr, do_generational_gc_hook);
	if (!orig_do_gc) {
		debugPrintf("idle GC gate: NOT installed (DoGenerationalGC hook failed)\n");
		return;
	}

	gc_idle_ab = debugMode && exp_flag("gcidleab");
	gc_idle_on = 1;
	debugPrintf("idle GC gate: installed (thresh %u allocs / %u frames / %u slots / %uKB heap%s)\n",
		GC_IDLE_ALLOC_THRESH, GC_IDLE_FRAME_CADENCE, GC_IDLE_SLOT_DELTA, GC_IDLE_HEAP_THRESH / 1024u,
		gc_idle_ab ? ", A/B" : "");
}

void gc_idle_report(int frames) {
	if (!gc_idle_on || frames <= 0)
		return;
	uint32_t extent = slot_objects[1];
	uint32_t occupied = slot_objects[2];
	debugPrintf("[GCIDLE] skipped %u ran %u (alloc %u cadence %u room %u slot %u heap %u cont %u explicit %u) | "
		"gc_allocs %u inst_allocs %u | slots %u/%u%s\n",
		stat_skipped, stat_ran, stat_ran_alloc, stat_ran_cadence, stat_ran_room, stat_ran_slot, stat_ran_heap,
		stat_ran_cont, stat_ran_explicit, stat_gc_allocs, stat_inst_allocs, occupied, extent,
		gc_idle_ab ? (gc_idle_ab_off ? " | A/B: off" : " | A/B: on") : "");
	stat_skipped = stat_ran = 0;
	stat_ran_alloc = stat_ran_cadence = stat_ran_room = stat_ran_slot = stat_ran_heap = 0;
	stat_ran_cont = stat_ran_explicit = 0;
	stat_gc_allocs = stat_inst_allocs = 0;
	if (gc_idle_ab) {
		gc_idle_ab_off = !gc_idle_ab_off;
		frames_since_gc = 0;
	}
}
