/*
 * katana_prof.c
 *
 * Debug-mode profiling: main loop stages, layer and per-object draws, scripts, user events and
 * builtins, and the periodic report (katana_prof_report).
 */

#include <vitasdk.h>
#include <vitaGL.h>
#include <kubridge.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#include "main.h"
#include "so_util.h"
#include "lz4/lz4.h"
#include "dialog.h"

#include "katana_internal.h"

/*
 * Debug-mode stage profiler: redirects the PLT slots of the runner's main loop stages
 * to timing wrappers. Times are inclusive (DoAStep contains DoAStep_Update, etc).
 */
enum {
	S_MAINLOOP,
	S_DOASTEP,
	S_UPDATE,
	S_DRAW,
	S_HANDLE_STEP,
	S_ACTIVE_LISTS,
	S_DRAW_ROOM,
	S_GFX_FLUSH,
	S_AUDIO,
	S_MESSAGES,
	S_GC,
	S_LAYER_TILEMAP,
	S_LAYER_INSTANCE,
	S_LAYER_BACKGROUND,
	S_LAYER_SPRITE,
	S_LAYER_TILE,
	S_COUNT
};

static const char *stage_names[S_COUNT] = {
	"MainLoop_Process", "DoAStep", "DoAStep_Update", "DoAStep_Draw", "HandleStep",
	"UpdateActiveLists", "Draw_Room", "Graphics::Flush", "Audio_Tick", "ProcessMessages",
	"MarkAndSweepGen", "DrawLayerTilemap", "DrawLayerInstance", "DrawLayerBackground", "DrawLayerSprite",
	"DrawLayerTile"
};

// The generation this frame's collection worked on (-1: none), for the spike log
static int gc_frame_gen = -1;
static uint32_t stage_time[S_COUNT];
static uint32_t stage_calls[S_COUNT];

// Called once per frame by the main loop: with log set (a slow frame under exp_spikes) prints the stages that took
// over 0.3 ms in that frame. The totals are reset at each report, so a total below the previous one restarts.
static void katana_spike_scripts(int log);
void katana_stage_frame(int log) {
	static uint32_t prev[S_COUNT];
	if (log) {
		char line[512];
		int n = 0;
		for (int i = 0; i < S_COUNT && n < (int)sizeof(line) - 48; i++) {
			uint32_t d = stage_time[i] >= prev[i] ? stage_time[i] - prev[i] : stage_time[i];
			if (d >= 300)
				n += snprintf(line + n, sizeof(line) - n, " %s %.1f", stage_names[i], d / 1000.0f);
		}
		debugPrintf("[SPIKE]   stages:%s | gc generation %d\n", n ? line : " (none over 0.3 ms)", gc_frame_gen);
	}
	gc_frame_gen = -1;
	memcpy(prev, stage_time, sizeof(prev));
	katana_spike_scripts(log);
}

#define STAGE_BEGIN uint32_t stage_start = sceKernelGetProcessTimeLow()
#define STAGE_END(id) stage_time[id] += sceKernelGetProcessTimeLow() - stage_start; stage_calls[id]++

#define STAGE_VOID(id, name) \
	static void (*orig_##name)(void); \
	static void prof_##name(void) { STAGE_BEGIN; orig_##name(); STAGE_END(id); }

STAGE_VOID(S_MAINLOOP, MainLoop_Process)
STAGE_VOID(S_DOASTEP, DoAStep)
STAGE_VOID(S_UPDATE, DoAStep_Update)
STAGE_VOID(S_DRAW, DoAStep_Draw)
STAGE_VOID(S_ACTIVE_LISTS, UpdateActiveLists)
STAGE_VOID(S_DRAW_ROOM, Draw_Room)
STAGE_VOID(S_GFX_FLUSH, Graphics_Flush)
STAGE_VOID(S_AUDIO, Audio_Tick)
STAGE_VOID(S_MESSAGES, ProcessMessages)

static void (*orig_HandleStep)(int type);
static void prof_HandleStep(int type) { STAGE_BEGIN; orig_HandleStep(type); STAGE_END(S_HANDLE_STEP); }

// Room layer element drawing (inside Draw_Room); up to six argument words, floats passed as words (softfp)
#define STAGE_LAYER(id, name) 	static void (*orig_##name)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t); 	static void prof_##name(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f) { 		STAGE_BEGIN; orig_##name(a, b, c, d, e, f); STAGE_END(id); }
STAGE_LAYER(S_LAYER_TILEMAP, DrawLayerTilemap)
// Per-object breakdown of the instance draws (heavy profiling only)
#define LAYER_OBJ_MAX 1500
static uint32_t layer_obj_time[LAYER_OBJ_MAX], layer_obj_calls[LAYER_OBJ_MAX];
static void (*orig_DrawLayerInstance)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
static void prof_DrawLayerInstance(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f) {
	STAGE_BEGIN;
	orig_DrawLayerInstance(a, b, c, d, e, f);
	STAGE_END(S_LAYER_INSTANCE);
	char *inst = c ? *(char **)(c + 0x20) : NULL;
	int obj = inst ? *(int *)(inst + 0x84) : -1;
	if (obj >= 0 && obj < LAYER_OBJ_MAX) {
		layer_obj_time[obj] += sceKernelGetProcessTimeLow() - stage_start;
		layer_obj_calls[obj]++;
	}
}
STAGE_LAYER(S_LAYER_BACKGROUND, DrawLayerBackground)
STAGE_LAYER(S_LAYER_SPRITE, DrawLayerSprite)
STAGE_LAYER(S_LAYER_TILE, DrawLayerTile)

static int (*orig_MarkAndSweepGen)(int a, int b, int c);
static int prof_MarkAndSweepGen(int a, int b, int c) {
	STAGE_BEGIN;
	int r = orig_MarkAndSweepGen(a, b, c);
	STAGE_END(S_GC);
	gc_frame_gen = a;
	return r;
}

// Script timing: YYC scripts are called through the PLT with this signature
typedef void *(*gml_script_func)(void *self, void *other, void *result, int argc, void **args);

#define SCRIPT_PROF(idx, name) \
	static gml_script_func orig_script_##name; \
	static void *prof_script_##name(void *self, void *other, void *result, int argc, void **args) { \
		uint32_t start = sceKernelGetProcessTimeLow(); \
		void *r = orig_script_##name(self, other, result, argc, args); \
		script_time[idx] += sceKernelGetProcessTimeLow() - start; \
		script_calls[idx]++; \
		return r; \
	}

#define SCRIPT_PROF_NUM 6
static uint32_t script_time[SCRIPT_PROF_NUM], script_calls[SCRIPT_PROF_NUM];
static const char *script_names[SCRIPT_PROF_NUM] = {
	"draw_fastline_width_col", "softbody_constraint_strong", "block_meeting",
	"inside_screen", "update_light_array", "instance_create"
};
SCRIPT_PROF(0, draw_fastline)
SCRIPT_PROF(1, softbody_strong)
SCRIPT_PROF(2, block_meeting)
SCRIPT_PROF(3, inside_screen)
SCRIPT_PROF(4, update_light_array)
SCRIPT_PROF(5, instance_create)

// Generic timed pass-through for runner functions of up to 12 word-sized arguments
// (softfp passes floats in core registers/stack slots, so this forwards them unchanged)
typedef uint64_t (*passthru_func)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
#define PASSTHRU_MAX 32
static const char *passthru_names[PASSTHRU_MAX];
static passthru_func passthru_orig[PASSTHRU_MAX];
static uint32_t passthru_time[PASSTHRU_MAX], passthru_calls[PASSTHRU_MAX], passthru_max[PASSTHRU_MAX];
static int passthru_num = 0;

#define PASSTHRU_WRAPPER(i) 	static uint64_t passthru_##i(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g, uint32_t h, uint32_t j, uint32_t k, uint32_t l, uint32_t m) { 		uint32_t start = sceKernelGetProcessTimeLow(); 		uint64_t r = passthru_orig[i](a, b, c, d, e, f, g, h, j, k, l, m); 		uint32_t dt = sceKernelGetProcessTimeLow() - start; 		passthru_time[i] += dt; 		if (dt > passthru_max[i]) passthru_max[i] = dt; 		passthru_calls[i]++; 		return r; 	}
PASSTHRU_WRAPPER(0) PASSTHRU_WRAPPER(1) PASSTHRU_WRAPPER(2) PASSTHRU_WRAPPER(3)
PASSTHRU_WRAPPER(4) PASSTHRU_WRAPPER(5) PASSTHRU_WRAPPER(6) PASSTHRU_WRAPPER(7)
PASSTHRU_WRAPPER(8) PASSTHRU_WRAPPER(9) PASSTHRU_WRAPPER(10) PASSTHRU_WRAPPER(11)
PASSTHRU_WRAPPER(12) PASSTHRU_WRAPPER(13) PASSTHRU_WRAPPER(14) PASSTHRU_WRAPPER(15)
PASSTHRU_WRAPPER(16) PASSTHRU_WRAPPER(17) PASSTHRU_WRAPPER(18) PASSTHRU_WRAPPER(19)
PASSTHRU_WRAPPER(20) PASSTHRU_WRAPPER(21) PASSTHRU_WRAPPER(22) PASSTHRU_WRAPPER(23)
PASSTHRU_WRAPPER(24) PASSTHRU_WRAPPER(25) PASSTHRU_WRAPPER(26) PASSTHRU_WRAPPER(27)
PASSTHRU_WRAPPER(28) PASSTHRU_WRAPPER(29) PASSTHRU_WRAPPER(30) PASSTHRU_WRAPPER(31)
static void *passthru_wrappers[PASSTHRU_MAX] = {
	passthru_0, passthru_1, passthru_2, passthru_3, passthru_4, passthru_5,
	passthru_6, passthru_7, passthru_8, passthru_9, passthru_10, passthru_11,
	passthru_12, passthru_13, passthru_14, passthru_15, passthru_16, passthru_17,
	passthru_18, passthru_19, passthru_20, passthru_21, passthru_22, passthru_23,
	passthru_24, passthru_25, passthru_26, passthru_27, passthru_28, passthru_29,
	passthru_30, passthru_31
};

static void passthru_hook(const char *label, const char *symbol) {
	if (passthru_num >= PASSTHRU_MAX)
		return;
	uintptr_t *slot = so_got_slot(&yoyoloader_mod, symbol);
	if (!slot)
		return;
	int i = passthru_num++;
	passthru_names[i] = label;
	passthru_orig[i] = (passthru_func)got_write(slot, (uintptr_t)passthru_wrappers[i]);
}


// Times the GML scripts listed (by name, whitespace separated) in ux0:data/gms/shared/scriptprof.txt.
// Hooked at their entries, so this works with direct-call runners too.
static void scriptprof_hooks(void) {
	static char names[1024];
	SceUID fd = sceIoOpen("ux0:data/gms/shared/scriptprof.txt", SCE_O_RDONLY, 0);
	if (fd < 0)
		return;
	int len = sceIoRead(fd, names, sizeof(names) - 1);
	sceIoClose(fd);
	names[len > 0 ? len : 0] = 0;
	char *save, *name = strtok_r(names, " \t\r\n", &save);
	while (name) {
		char sym[256];
		if (!strncmp(name, "_Z", 2)) // raw symbol (runner internals)
			snprintf(sym, sizeof(sym), "%s", name);
		else
			snprintf(sym, sizeof(sym), "_Z%dgml_Script_%sP9CInstanceS0_R8YYRValueiPPS1_", (int)strlen(name) + 11, name);
		// Entry hooks also see direct calls (runners from patch_plt_calls.py)
		if (passthru_num < PASSTHRU_MAX) {
			int i = passthru_num;
			void *tramp = entry_hook(so_symbol(&yoyoloader_mod, sym), passthru_wrappers[i]);
			if (tramp) {
				passthru_num++;
				passthru_names[i] = strdup(name);
				passthru_orig[i] = (passthru_func)tramp;
			} else
				debugPrintf("scriptprof: can't hook %s\n", sym);
		}
		name = strtok_r(NULL, " \t\r\n", &save);
	}
}

// Times the object events listed in ux0:data/gms/shared/userprof.txt (full names, e.g.
// gml_Object_obj_lightmaster_Other_10) with entry hooks. evprof can't stub user events in
// g_GMLFuncs (actors drawn through event_user vanish), but entry hooks leave the table alone.
#define USERPROF_MAX 48
typedef void (*userprof_event)(void *self, void *other);
static userprof_event userprof_orig[USERPROF_MAX];
static const char *userprof_names[USERPROF_MAX];
static uint32_t userprof_time[USERPROF_MAX], userprof_calls[USERPROF_MAX];
static int userprof_num;

static void userprof_call(void *self, void *other, int idx) {
	uint32_t start = sceKernelGetProcessTimeLow();
	userprof_orig[idx](self, other);
	userprof_time[idx] += sceKernelGetProcessTimeLow() - start;
	userprof_calls[idx]++;
}

static void userprof_hooks(void) {
	static char names[4096];
	SceUID fd = sceIoOpen("ux0:data/gms/shared/userprof.txt", SCE_O_RDONLY, 0);
	if (fd < 0)
		return;
	int len = sceIoRead(fd, names, sizeof(names) - 1);
	sceIoClose(fd);
	names[len > 0 ? len : 0] = 0;
	char *save, *name = strtok_r(names, " \t\r\n", &save);
	for (; name && userprof_num < USERPROF_MAX; name = strtok_r(NULL, " \t\r\n", &save)) {
		char sym[256];
		snprintf(sym, sizeof(sym), "_Z%d%sP9CInstanceS0_", (int)strlen(name), name);
		uintptr_t entry = so_symbol(&yoyoloader_mod, sym);
		uint32_t *w = (uint32_t *)entry;
		// Only relocate a push {..., lr} followed by add fp, sp, #imm (PC-independent)
		if (!entry || (entry & 3) || (w[0] & 0xffff4000) != 0xe92d4000 || (w[1] & 0xfffff000) != 0xe28db000) {
			debugPrintf("userprof: can't hook %s\n", name);
			continue;
		}
		uint32_t *rx = katana_rx_alloc(32);
		if (!rx)
			return;
		int idx = userprof_num++;
		uint32_t code[7] = {
			0xE3002000 | ((idx >> 12) << 16) | (idx & 0xfff), 0xe51ff004, (uint32_t)&userprof_call, // stub
			w[0], w[1], 0xe51ff004, (uint32_t)(entry + 8), // trampoline to the original
		};
		kuKernelCpuUnrestrictedMemcpy(rx, code, sizeof(code));
		kuKernelFlushCaches(rx, sizeof(code));
		userprof_orig[idx] = (userprof_event)&rx[3];
		userprof_names[idx] = strdup(name);
		hook_raw(entry, (uintptr_t)rx);
		kuKernelFlushCaches((void *)entry, 8);
	}
	debugPrintf("userprof: timing %d events\n", userprof_num);
}

// Slow frame (exp_spikes): this frame's time and calls of each scriptprof/runner pass-through and userprof event
// over 0.2 ms, next to the stage and event lines
static void katana_spike_scripts(int log) {
	static uint32_t prev_pt[PASSTHRU_MAX], prev_pc[PASSTHRU_MAX], prev_ut[USERPROF_MAX], prev_uc[USERPROF_MAX];
	if (log && (passthru_num || userprof_num)) {
		char line[768];
		int n = 0;
		for (int i = 0; i < passthru_num && n < (int)sizeof(line) - 64; i++) {
			uint32_t d = passthru_time[i] >= prev_pt[i] ? passthru_time[i] - prev_pt[i] : passthru_time[i];
			uint32_t c = passthru_calls[i] >= prev_pc[i] ? passthru_calls[i] - prev_pc[i] : passthru_calls[i];
			if (d >= 200)
				n += snprintf(line + n, sizeof(line) - n, " %s %.2f x%u", passthru_names[i], d / 1000.0f, c);
		}
		for (int i = 0; i < userprof_num && n < (int)sizeof(line) - 80; i++) {
			uint32_t d = userprof_time[i] >= prev_ut[i] ? userprof_time[i] - prev_ut[i] : userprof_time[i];
			uint32_t c = userprof_calls[i] >= prev_uc[i] ? userprof_calls[i] - prev_uc[i] : userprof_calls[i];
			if (d >= 200)
				n += snprintf(line + n, sizeof(line) - n, " %s %.2f x%u", userprof_names[i] + 11, d / 1000.0f, c);
		}
		if (n)
			debugPrintf("[SPIKE]   scripts:%s\n", line);
	}
	memcpy(prev_pt, passthru_time, sizeof(prev_pt));
	memcpy(prev_pc, passthru_calls, sizeof(prev_pc));
	memcpy(prev_ut, userprof_time, sizeof(prev_ut));
	memcpy(prev_uc, userprof_calls, sizeof(prev_uc));
}

static void stage_hook(const char *symbol, void **orig, void *wrapper) {
	// Entry hook first: the deployed runner calls most functions directly (patch_plt_calls.py), past the GOT
	void *tramp = entry_hook(so_symbol(&yoyoloader_mod, symbol), wrapper);
	if (tramp) {
		*orig = tramp;
		return;
	}
	uintptr_t *slot = so_got_slot(&yoyoloader_mod, symbol);
	if (!slot) {
		debugPrintf("Stage profiler: no PLT slot for %s\n", symbol);
		return;
	}
	*orig = (void *)got_write(slot, (uintptr_t)wrapper);
}

// Times the runtime builtins listed in ux0:data/gms/shared/builtinprof.txt (GML names, e.g.
// place_meeting) by swapping their entries in the runner's function registry. The registry is
// filled during runner init, so this runs from the first profiling report.

static void builtinprof_hooks(void) {
	static char names[1024];
	runner_function **functions = (runner_function **)so_symbol(&yoyoloader_mod, "the_functions");
	int *count = (int *)so_symbol(&yoyoloader_mod, "the_numb");
	SceUID fd = sceIoOpen("ux0:data/gms/shared/builtinprof.txt", SCE_O_RDONLY, 0);
	if (fd < 0 || !functions || !*functions || !count)
		return;
	int len = sceIoRead(fd, names, sizeof(names) - 1);
	sceIoClose(fd);
	names[len > 0 ? len : 0] = 0;
	char *save, *name = strtok_r(names, " \t\r\n", &save);
	while (name && passthru_num < PASSTHRU_MAX) {
		for (int i = 0; i < *count; i++) {
			runner_function *f = &(*functions)[i];
			if (f->name && !strcmp(f->name, name)) {
				int slot = passthru_num++;
				passthru_names[slot] = name;
				passthru_orig[slot] = (passthru_func)builtin_chain((void **)&f->func, passthru_wrappers[slot]);
				// (chained: the profiler times whatever the entry holds)
				break;
			}
		}
		name = strtok_r(NULL, " \t\r\n", &save);
	}
}

// light_fast_inline.c: 0 = original events, 2 = installed (1 was the removed hand native light_fast.c)
int light_fast_mode;

// Admission counters of light_fast_inline.c, per report window (event 0 = obj_orangelight Step, 1 = obj_lightback
// Step). Reject lines are source lines of light_fast_inline.c, counts are totals.
static void light_fast_report(int frames) {
	extern unsigned light_fast_inline_hits[2], light_fast_inline_fallbacks[2];
	extern unsigned light_fast_inline_reject_line[48], light_fast_inline_reject_count[2][48];
	static const char *const events[2] = { "orangelight", "lightback" };
	static unsigned last_hits[2], last_fallbacks[2];
	const unsigned *hits = light_fast_inline_hits;
	const unsigned *fallbacks = light_fast_inline_fallbacks;
	if (hits[0] == last_hits[0] && fallbacks[0] == last_fallbacks[0] && hits[1] == last_hits[1] && fallbacks[1] == last_fallbacks[1])
		return;
	debugPrintf("[LIGHTFAST] %s: orangelight %.1f native %.1f fallback | lightback %.1f native %.1f fallback (per frame)\n",
		"inline", (float)(hits[0] - last_hits[0]) / frames, (float)(fallbacks[0] - last_fallbacks[0]) / frames,
		(float)(hits[1] - last_hits[1]) / frames, (float)(fallbacks[1] - last_fallbacks[1]) / frames);
	for (int e = 0; e < 2; e++) {
		last_hits[e] = hits[e];
		last_fallbacks[e] = fallbacks[e];
		for (int i = 0; i < 48; i++) {
			unsigned line = light_fast_inline_reject_line[i];
			unsigned count = light_fast_inline_reject_count[e][i];
			if (line && count)
				debugPrintf("[LIGHTFAST] %s reject at %s:%u x%u\n", events[e], "light_fast_inline.c", line, count);
		}
	}
}

void katana_prof_report(int frames) {
	extern void combat30_report(int frames);
	combat30_report(frames);
	{
		// Half-rate enemies, per frame of this report window
		extern unsigned enemyhalf_runs, enemyhalf_doubled, enemyhalf_skips, enemyhalf_forced, enemyhalf_probes,
			enemyhalf_search_ticks, enemyhalf_kills[4];
		static unsigned last[5];
		unsigned now[5] = { enemyhalf_runs, enemyhalf_doubled, enemyhalf_skips, enemyhalf_forced, enemyhalf_probes };
		if (debugMode && frames > 0 && (now[0] != last[0] || now[2] != last[2]))
			debugPrintf("[ENEMYHALF] half-rate enemies per tick: %.1f steps run (%.1f covering 2 ticks), %.1f skipped, %.2f run "
				"for a hurt source near (%.2f probed) | search ticks added %u | deaths: other event %u, near run %u, 2-tick %u, "
				"1-tick %u\n",
				(float)(now[0] - last[0]) / frames, (float)(now[1] - last[1]) / frames, (float)(now[2] - last[2]) / frames,
				(float)(now[3] - last[3]) / frames, (float)(now[4] - last[4]) / frames, enemyhalf_search_ticks, enemyhalf_kills[0],
				enemyhalf_kills[1], enemyhalf_kills[2], enemyhalf_kills[3]);
		memcpy(last, now, sizeof(last));
	}
	extern uint32_t sound_limit_skipped;
	if (sound_limit_skipped)
		debugPrintf("[AUDIO] same-sound copies skipped: %u\n", sound_limit_skipped);
	{
		extern unsigned letter_native_hits[5], letter_native_fallbacks[5], letter_native_reject_line[64], letter_native_reject_count[64];
		if (letter_native_hits[0] || letter_native_fallbacks[0] || letter_native_hits[1] || letter_native_fallbacks[1])
			debugPrintf("[LETTER] hits %u %u %u %u %u fallbacks %u %u %u %u %u\n", letter_native_hits[0], letter_native_hits[1],
				letter_native_hits[2], letter_native_hits[3], letter_native_hits[4], letter_native_fallbacks[0],
				letter_native_fallbacks[1], letter_native_fallbacks[2], letter_native_fallbacks[3], letter_native_fallbacks[4]);
		{
			extern int letter_glow, letter_glow_ab, letter_glow_ab_on;
			extern unsigned letter_glow_calls, letter_glow_zero, letter_glow_skipped;
			extern uint64_t letter_glow_us;
			extern unsigned letter_glow_cheap_n, letter_glow_cheap_slow, letter_glow_cheap_zero, letter_glow_cheap_fallback;
			extern int letter_glow_verify, letter_glow_fault;
			extern unsigned letter_glow_verified, letter_glow_vmismatch, letter_glow_vunverified;
			extern float letter_glow_vmaxerr;
			static const char *const glow_modes[3] = { "off", "game", "cheap" };
			if (frames > 0 && letter_glow_calls)
				debugPrintf("[LETTERGLOW] glow passes %.1f per frame (%.1f at alpha 0, %.1f skipped), %.3f ms/frame | "
					"cheap %.1f (slow %u, zero %u, fallback %u) | letterGlow %d | A/B: %s\n",
					(float)letter_glow_calls / frames, (float)letter_glow_zero / frames,
					(float)letter_glow_skipped / frames, letter_glow_us / 1000.0f / frames,
					(float)letter_glow_cheap_n / frames, letter_glow_cheap_slow, letter_glow_cheap_zero,
					letter_glow_cheap_fallback, letter_glow, letter_glow_ab ? glow_modes[letter_glow_ab_on % 3] : "-");
			if (letter_glow_verify)
				debugPrintf("[LETTERGLOW] verify: %u glows compared, %u mismatches, %u not handled, max position error "
					"%.6f px (totals)%s\n", letter_glow_verified, letter_glow_vmismatch, letter_glow_vunverified,
					(double)letter_glow_vmaxerr, letter_glow_fault ? " | fault on" : "");
			letter_glow_calls = letter_glow_zero = letter_glow_skipped = 0;
			letter_glow_cheap_n = letter_glow_cheap_slow = letter_glow_cheap_zero = letter_glow_cheap_fallback = 0;
			letter_glow_us = 0;
			// exp_letterglowab: letterGlow 0 (off), 1 (game), 2 (cheap) in turn, one report window each
			if (letter_glow_ab)
				letter_glow_ab_on = (letter_glow_ab_on + 1) % 3;
		}
		extern unsigned letter_native_direct_user, letter_native_cached_slots;
		if (letter_native_direct_user || letter_native_cached_slots)
			debugPrintf("[LETTER] direct user events %u, cached lookups %u\n", letter_native_direct_user, letter_native_cached_slots);
		extern unsigned letter_slot_miss[5];
		extern int letter_timing;
		if (letter_timing)
			debugPrintf("[LETTER] slot misses: empty %u other %u id %u entries %u mask %u\n", letter_slot_miss[0], letter_slot_miss[1],
			letter_slot_miss[2], letter_slot_miss[3], letter_slot_miss[4]);
		for (int i = 0; i < 64 && letter_native_reject_line[i]; i++)
			debugPrintf("[LETTER] reject at letter_native.c:%u x%u\n", letter_native_reject_line[i], letter_native_reject_count[i]);
		extern unsigned minecart_native_hits, minecart_native_fallbacks, minecart_native_fastline_hits, minecart_native_fastline_fallbacks;
		extern unsigned minecart_rail_native_hits, minecart_rail_native_fallbacks, minecart_native_reject_line[64], minecart_native_reject_count[64];
		extern unsigned minecart_verify_ok, minecart_verify_mismatch;
		extern unsigned minecart_verify_node, minecart_verify_inside, minecart_verify_dist, minecart_verify_angle;
		if (minecart_native_hits || minecart_native_fallbacks)
			debugPrintf("[MINECART] master %u/%u fastline %u/%u rail %u/%u (native/fallback)\n", minecart_native_hits,
				minecart_native_fallbacks, minecart_native_fastline_hits, minecart_native_fastline_fallbacks,
				minecart_rail_native_hits, minecart_rail_native_fallbacks);
		if (minecart_verify_ok || minecart_verify_mismatch)
			debugPrintf("[MINECART] verify: ok %u mismatch %u (node %u inside %u dist %u angle %u)\n",
				minecart_verify_ok, minecart_verify_mismatch, minecart_verify_node,
				minecart_verify_inside, minecart_verify_dist, minecart_verify_angle);
		for (int i = 0; i < 64 && minecart_native_reject_line[i]; i++)
			debugPrintf("[MINECART] reject at minecart_native.c:%u x%u\n", minecart_native_reject_line[i], minecart_native_reject_count[i]);
		extern unsigned dossier_circle_fast, dossier_circle_slow, dossier_spawner_fast, dossier_spawner_slow;
		extern unsigned dossier_spd_cached, dossier_spd_looked_up;
		if (dossier_circle_fast || dossier_circle_slow || dossier_spawner_fast || dossier_spawner_slow)
			debugPrintf("[DOSSIER] circle steps %u/%u spawner steps %u/%u (native/original), fire_spd %u cached %u looked up (totals)\n",
				dossier_circle_fast, dossier_circle_slow, dossier_spawner_fast, dossier_spawner_slow, dossier_spd_cached,
				dossier_spd_looked_up);
		extern int dossier_fire_spd(double *out);
		double spd;
		if (dossier_fire_spd(&spd)) {
			static int *fr;
			if (!fr)
				fr = (int *)so_symbol(&yoyoloader_mod, "g_VAR_fr");
			debugPrintf("[DOSSIER] fire_spd %.4f global.fr %.4f\n", spd, fr ? global_real(fr, -1.0) : -1.0);
		}
		extern unsigned dossier_children_dropped, dossier_children_kept;
		if (dossier_children_dropped || dossier_children_kept)
			debugPrintf("[DOSSIER] decorative circles dropped %u kept %u (totals)\n", dossier_children_dropped, dossier_children_kept);
		extern void dossier_report(int frames);
		dossier_report(frames);
		extern uint64_t letter_time[6];
		extern unsigned letter_time_n[6];
		if (letter_time_n[0] || letter_time_n[5]) {
			static const char *names[6] = {"draw", "admit", "text", "font", "user", "step"};
			for (int i = 0; i < 6; i++)
				debugPrintf("[LETTERTIME] %-5s %8u calls %6.2f us each %6.3f ms/frame\n", names[i], letter_time_n[i],
					letter_time_n[i] ? (double)letter_time[i] / letter_time_n[i] : 0.0,
					frames > 0 ? letter_time[i] / 1000.0 / frames : 0.0);
			memset(letter_time, 0, sizeof(letter_time));
			memset(letter_time_n, 0, sizeof(letter_time_n));
		}
		extern unsigned wavy_native_fast, wavy_native_slow, wavy_native_strips;
		extern int wave_strips, wave_ab, wave_ab_k, wave_prof;
		extern uint32_t wave_prof_us, wave_prof_calls;
		static unsigned wave_last_strips;
		if (wavy_native_fast || wavy_native_slow)
			debugPrintf("[WAVY] calls %u/%u (native/original), strips %u (totals), %.1f per frame | waveStrips %d | A/B: k%d\n",
				wavy_native_fast, wavy_native_slow, wavy_native_strips,
				frames > 0 ? (float)(wavy_native_strips - wave_last_strips) / frames : 0.0f, wave_strips, wave_ab_k);
		wave_last_strips = wavy_native_strips;
		if (wave_prof && frames > 0 && wave_prof_calls)
			debugPrintf("[WAVYPROF] draw_sprite_wavy %.3f ms/frame in %.1f calls\n", wave_prof_us / 1000.0f / frames,
				(float)wave_prof_calls / frames);
		wave_prof_us = wave_prof_calls = 0;
		if (wave_ab)
			wave_ab_k = wave_ab_k >= 4 ? 1 : wave_ab_k * 2;
		extern unsigned wavy_reject[16], wavy_reject_kind;
		for (int i = 0; i < 14; i++)
			if (wavy_reject[i])
				debugPrintf("[WAVY] reject %d x%u (kind %u)\n", i, wavy_reject[i], wavy_reject_kind);
		extern unsigned wavy_verify_calls, wavy_verify_mismatch;
		if (wavy_verify_calls)
			debugPrintf("[WAVY] verify: %u strips compared, %u mismatches\n", wavy_verify_calls, wavy_verify_mismatch);
		{
			static unsigned last_calls, last_native, last_fallback;
			static uint32_t last_us;
			extern unsigned light_array_calls, light_array_native, light_array_fallback, light_array_verified,
				light_array_mismatch, light_array_reject_line[16], light_array_reject_count[16];
			extern uint32_t light_array_us, light_array_max_us;
			unsigned calls = light_array_calls - last_calls;
			if (frames > 0 && calls)
				debugPrintf("[LIGHTARRAY] %.1f calls/frame %.1f us each (max %u) | lights %.1f native %.1f original per "
					"frame | verify ok %u mismatch %u\n", (float)calls / frames,
					(float)(light_array_us - last_us) / calls, (unsigned)light_array_max_us,
					(float)(light_array_native - last_native) / frames, (float)(light_array_fallback - last_fallback) / frames,
					light_array_verified, light_array_mismatch);
			extern unsigned light_array_cross_region, light_array_door_blocked, light_array_door_clear,
				light_array_rejected_checked, light_array_entries_checked;
			if (frames > 0 && calls && light_array_verified)
				debugPrintf("[LIGHTARRAY] verify coverage (totals): %u array entries, %u rejected lights' rdist | other "
					"region %u: door ray blocked %u, clear %u\n", light_array_entries_checked, light_array_rejected_checked,
					light_array_cross_region, light_array_door_blocked, light_array_door_clear);
			for (int k = 0; k < 16 && light_array_reject_line[k] && calls; k++)
				debugPrintf("[LIGHTARRAY] native body fell back at light_array_native.c:%u x%u\n", light_array_reject_line[k],
					light_array_reject_count[k]);
			last_calls = light_array_calls;
			last_native = light_array_native;
			last_fallback = light_array_fallback;
			last_us = light_array_us;
			light_array_max_us = 0;
			extern void light_array_fast_report(int frames);
			light_array_fast_report(frames);
			extern void light_array_sorted_report(int frames);
			light_array_sorted_report(frames);
			extern void draw_control_report(int frames);
			draw_control_report(frames);
		}
		extern unsigned shadow_native_fast, shadow_native_slow, shadow_native_rows;
		if (shadow_native_fast || shadow_native_slow)
			debugPrintf("[SHADOW] calls %u/%u (native/original), rows %u (totals)\n", shadow_native_fast, shadow_native_slow,
				shadow_native_rows);
		extern unsigned shadow_reject[9], shadow_reject_kind;
		for (int i = 0; i < 9; i++)
			if (shadow_reject[i])
				debugPrintf("[SHADOW] reject %d x%u (kind %u)\n", i, shadow_reject[i], shadow_reject_kind);
		extern unsigned shadow_verify_calls, shadow_verify_mismatch, shadow_verify_overflow, shadow_verify_results;
		if (shadow_verify_calls || shadow_verify_overflow)
			debugPrintf("[SHADOW] verify: %u rows and %u result slots compared, %u mismatches, %u calls over the record "
				"(not compared)\n", shadow_verify_calls, shadow_verify_results, shadow_verify_mismatch, shadow_verify_overflow);

		extern unsigned dustspawner_loop_native_calls, dustspawner_loop_native_hits, dustspawner_loop_native_loops;
		extern unsigned dustspawner_loop_native_passes, dustspawner_loop_native_draws, dustspawner_loop_native_paused;
		extern unsigned dustspawner_loop_native_whole_fallbacks, dustspawner_loop_native_particle_fallbacks;
		if (dustspawner_loop_native_calls)
			debugPrintf("[DUST] calls %u hits %u loops %u passes %u draws %u paused %u | fallbacks whole %u particle %u\n",
				dustspawner_loop_native_calls, dustspawner_loop_native_hits, dustspawner_loop_native_loops,
				dustspawner_loop_native_passes, dustspawner_loop_native_draws, dustspawner_loop_native_paused,
				dustspawner_loop_native_whole_fallbacks, dustspawner_loop_native_particle_fallbacks);
		// Order of the reason enum in dustspawner_native.c
		static const char *const dust_reasons[] = {"profile", "helper", "table", "ids", "missing", "kind", "builtin",
			"instance", "child", "registry", "alias", "managed", "range", "paused", "event_state", "room", "depth", "tail"};
		extern unsigned dustspawner_loop_native_reject_count[18];
		for (int i = 0; i < 18; i++)
			if (dustspawner_loop_native_reject_count[i])
				debugPrintf("[DUST] reject %s x%u\n", dust_reasons[i], dustspawner_loop_native_reject_count[i]);
		extern unsigned flash_mask_hits, flash_mask_fallbacks, flash_mask_culled, flash_mask_draws;
		extern unsigned flash_mask_fail_line[32], flash_mask_fail_count[32];
		if (flash_mask_hits || flash_mask_fallbacks)
			debugPrintf("[FLASHMASK] native %u fallback %u | drawn %u culled %u\n", flash_mask_hits,
				flash_mask_fallbacks, flash_mask_draws, flash_mask_culled);
		for (int i = 0; i < 32 && flash_mask_fail_line[i]; i++)
			debugPrintf("[FLASHMASK] reject at flash_mask.c:%u x%u\n", flash_mask_fail_line[i], flash_mask_fail_count[i]);
	}
	{
		extern unsigned virtual_capture_virtual_captures, virtual_capture_direct_replays, virtual_capture_materializations;
		extern unsigned virtual_capture_materializations_by_reason[11], virtual_capture_rejections_used;
		extern struct { unsigned line, count; } virtual_capture_rejections[128];
		if (virtual_capture_virtual_captures || virtual_capture_materializations || virtual_capture_rejections_used) {
			extern unsigned virtual_capture_relaxed_replays, virtual_capture_clipped_quads, virtual_capture_rotclipped_quads;
			debugPrintf("[VCAP] relaxed replays %u clipped quads %u (rotated %u)\n",
				virtual_capture_relaxed_replays, virtual_capture_clipped_quads, virtual_capture_rotclipped_quads);
			debugPrintf("[VCAP] virtual %u direct %u materialized %u | reasons %u %u %u %u %u %u %u %u %u %u %u\n",
				virtual_capture_virtual_captures, virtual_capture_direct_replays, virtual_capture_materializations,
				virtual_capture_materializations_by_reason[0], virtual_capture_materializations_by_reason[1],
				virtual_capture_materializations_by_reason[2], virtual_capture_materializations_by_reason[3],
				virtual_capture_materializations_by_reason[4], virtual_capture_materializations_by_reason[5],
				virtual_capture_materializations_by_reason[6], virtual_capture_materializations_by_reason[7],
				virtual_capture_materializations_by_reason[8], virtual_capture_materializations_by_reason[9],
				virtual_capture_materializations_by_reason[10]);
			extern unsigned virtual_capture_materializations_by_hook[];
			extern int virtual_capture_hook_count(void);
			extern const char *virtual_capture_hook_name(int i);
			extern unsigned virtual_capture_armed_hits[];
			for (int i = 0; i < virtual_capture_hook_count(); i++)
				if (virtual_capture_armed_hits[i] > 20)
					debugPrintf("[VCAP] barrier entries %s x%u\n", virtual_capture_hook_name(i), virtual_capture_armed_hits[i]);
			for (int i = 0; i < virtual_capture_hook_count(); i++)
				if (virtual_capture_materializations_by_hook[i])
					debugPrintf("[VCAP] materialized by %s x%u\n", virtual_capture_hook_name(i),
						virtual_capture_materializations_by_hook[i]);
			extern struct { unsigned offset, hook, count; } virtual_capture_callers[64];
			extern unsigned virtual_capture_callers_used;
			for (unsigned i = 0; i < virtual_capture_callers_used && i < 64; i++)
				debugPrintf("[VCAP] caller runner+0x%x -> %s x%u\n", virtual_capture_callers[i].offset,
					virtual_capture_hook_name(virtual_capture_callers[i].hook), virtual_capture_callers[i].count);
			for (unsigned i = 0; i < virtual_capture_rejections_used && i < 128; i++)
				debugPrintf("[VCAP] reject at virtual_capture.c:%u x%u\n", virtual_capture_rejections[i].line,
					virtual_capture_rejections[i].count);
		}
		// exp_vcapab: no new virtual captures in every other window (one already virtual finishes as usual)
		extern int virtual_capture_ab, virtual_capture_ab_off;
		if (virtual_capture_ab) {
			debugPrintf("[VCAPAB] this window: virtual captures %s\n", virtual_capture_ab_off ? "off" : "on");
			virtual_capture_ab_off = !virtual_capture_ab_off;
		}
	}
	{
		extern unsigned trail_lights_kept, trail_lights_skipped, trail_lights_violations;
		extern unsigned trail_lights_native, trail_lights_fallback, trail_lights_verified, trail_lights_mismatch;
		static unsigned last_kept, last_skipped, last_native, last_fallback;
		extern unsigned trail_lights_reject_line[8], trail_lights_reject_count[8];
		if (frames > 0 && (trail_lights_kept != last_kept || trail_lights_skipped != last_skipped || trail_lights_violations)) {
			debugPrintf("[TRAILLIGHTS] lights per frame: %.1f near, %.1f skipped | near: %.1f native, %.1f original | "
				"check violations %u | verify ok %u mismatch %u\n",
				(float)(trail_lights_kept - last_kept) / frames, (float)(trail_lights_skipped - last_skipped) / frames,
				(float)(trail_lights_native - last_native) / frames, (float)(trail_lights_fallback - last_fallback) / frames,
				trail_lights_violations, trail_lights_verified, trail_lights_mismatch);
			for (int k = 0; k < 8 && trail_lights_reject_line[k]; k++)
				debugPrintf("[TRAILLIGHTS] native body fell back at trail_lights.c:%u x%u\n", trail_lights_reject_line[k],
					trail_lights_reject_count[k]);
		}
		last_kept = trail_lights_kept;
		last_skipped = trail_lights_skipped;
		last_native = trail_lights_native;
		last_fallback = trail_lights_fallback;
	}
	{
		// obj_drawactors' ember loops (ember_draw.c): embers run by the original body / stepped over, and the loops'
		// time; exp_emberdrawverify: step-overs checked in recording loops, whole lists and drawn embers checked per cached
		// loop; exp_emberdrawab: stepping over off in every other window
		extern unsigned ember_draw_loops, ember_draw_kept, ember_draw_skipped, ember_draw_odd, ember_draw_nested;
		extern unsigned ember_draw_cmp_ok, ember_draw_cmp_bad, ember_draw_list_ok, ember_draw_list_bad, ember_draw_drawn_ok,
			ember_draw_drawn_bad;
		extern uint32_t ember_draw_us, ember_draw_set_gen;
		extern unsigned ember_draw_cached_loops, ember_draw_recorded_loops;
		extern int ember_draw_ab, ember_draw_ab_off;
		static unsigned last_loops, last_kept, last_skipped, last_cached, last_recorded;
		unsigned bad = ember_draw_cmp_bad + ember_draw_list_bad + ember_draw_drawn_bad;
		if (frames > 0 && (ember_draw_kept != last_kept || ember_draw_skipped != last_skipped || bad))
			debugPrintf("[EMBERDRAW] per frame: %.1f loops (%.1f from the ember list, %.1f recording it) %.3f ms, embers "
				"%.1f run %.1f stepped over | other kinds %u, nested %u, set changes %u | verify: step-overs ok %u "
				"mismatch %u, lists ok %u mismatch %u, drawn ok %u mismatch %u%s\n",
				(float)(ember_draw_loops - last_loops) / frames, (float)(ember_draw_cached_loops - last_cached) / frames,
				(float)(ember_draw_recorded_loops - last_recorded) / frames,
				ember_draw_us / 1000.0f / frames, (float)(ember_draw_kept - last_kept) / frames,
				(float)(ember_draw_skipped - last_skipped) / frames, ember_draw_odd, ember_draw_nested,
				(unsigned)ember_draw_set_gen, ember_draw_cmp_ok, ember_draw_cmp_bad, ember_draw_list_ok, ember_draw_list_bad,
				ember_draw_drawn_ok, ember_draw_drawn_bad,
				ember_draw_ab ? (ember_draw_ab_off ? " | A/B: off" : " | A/B: on") : "");
		last_loops = ember_draw_loops;
		last_cached = ember_draw_cached_loops;
		last_recorded = ember_draw_recorded_loops;
		last_kept = ember_draw_kept;
		last_skipped = ember_draw_skipped;
		ember_draw_us = 0;
		if (ember_draw_ab)
			ember_draw_ab_off = !ember_draw_ab_off;
	}
	{
		extern unsigned explosion_particles_created, explosion_particles_skipped, explosion_regions_skipped;
		static unsigned last_c, last_s, last_r;
		if (frames > 0 && (explosion_particles_created != last_c || explosion_particles_skipped != last_s))
			debugPrintf("[EXPLOSION] particles per frame: %.1f created, %.1f skipped | %.1f update_region skipped%c",
				(float)(explosion_particles_created - last_c) / frames, (float)(explosion_particles_skipped - last_s) / frames,
				(float)(explosion_regions_skipped - last_r) / frames, 10);
		extern unsigned loop_draws_explosions, loop_draws_bad;
		if (frames > 0 && loop_draws_explosions && explosion_particles_created != last_c)
			debugPrintf("[EXPLORNG] explosion loops checked %u, with a draw count other than 120: %u%c", loop_draws_explosions,
				loop_draws_bad, 10);
		last_c = explosion_particles_created;
		last_s = explosion_particles_skipped;
		last_r = explosion_regions_skipped;
	}
	{
		extern unsigned cone_shadows_skipped, cone_shadows_drawn;
		static unsigned last_s, last_d;
		if (frames > 0 && (cone_shadows_skipped != last_s || cone_shadows_drawn != last_d))
			debugPrintf("[CONESHADOW] per frame: %.1f cone shadows skipped, %.1f other obstacle shadows drawn%c",
				(float)(cone_shadows_skipped - last_s) / frames, (float)(cone_shadows_drawn - last_d) / frames, 10);
		last_s = cone_shadows_skipped;
		last_d = cone_shadows_drawn;
	}
	{
		extern unsigned region_native_calls, region_native_fallback, region_verify_ok, region_verify_mismatch,
			region_verify_skipped, region_fallback_reason[8];
		static unsigned last_c, last_f;
		if (frames > 0 && region_native_calls != last_c)
			debugPrintf("[REGION] update_region %.1f calls/frame, %.1f original | verify ok %u mismatch %u not native %u | "
				"reasons %u %u %u %u %u %u %u\n", (float)(region_native_calls - last_c) / frames,
				(float)(region_native_fallback - last_f) / frames, region_verify_ok, region_verify_mismatch,
				region_verify_skipped, region_fallback_reason[0], region_fallback_reason[1], region_fallback_reason[2],
				region_fallback_reason[3], region_fallback_reason[4], region_fallback_reason[5], region_fallback_reason[6]);
		extern unsigned region_verify_paths[32];
		if (frames > 0 && region_verify_ok + region_verify_mismatch && region_native_calls != last_c) {
			char line[400];
			int n = 0;
			for (int k = 0; k < 32 && n < (int)sizeof(line) - 24; k++)
				if (region_verify_paths[k])
					n += snprintf(line + n, sizeof(line) - n, " %02x:%u", k, region_verify_paths[k]);
			debugPrintf("[REGION] verify paths (written slots: oth_x 1 oth_y 2 chq 4 region 8 timer 10):%s%c", line, 10);
		}
		extern unsigned region_native_us, region_fast_seed;
		if (frames > 0 && region_native_us && region_native_calls != last_c)
			debugPrintf("[REGION] %.2f ms per frame, %.1f us per call, seed read directly %u (total)%c", region_native_us / 1000.0f / frames,
				(float)region_native_us / (region_native_calls - last_c), region_fast_seed, 10);
		region_native_us = 0;
		last_c = region_native_calls;
		last_f = region_native_fallback;
	}
	{
		extern unsigned particle_lights_skipped, particle_lights_run, particle_lights_reader_hits, particle_lights_reader_calls;
		static unsigned last_s, last_r;
		if (frames > 0 && (particle_lights_skipped != last_s || particle_lights_run != last_r || particle_lights_reader_calls))
			debugPrintf("[PARTLIGHTS] particle Create light lists per frame: %.1f skipped, %.1f run | verify: readers on "
				"explosion particles %u of %u calls (total)\n", (float)(particle_lights_skipped - last_s) / frames,
				(float)(particle_lights_run - last_r) / frames, particle_lights_reader_hits, particle_lights_reader_calls);
		last_s = particle_lights_skipped;
		last_r = particle_lights_run;
	}
	{
		extern unsigned far_rocket_skipped, far_rocket_original, far_rocket_would_skip;
		static unsigned last_s, last_o, last_w;
		if (frames > 0 && (far_rocket_skipped != last_s || far_rocket_original != last_o || far_rocket_would_skip != last_w))
			debugPrintf("[FARROCKET] light calls per frame: %.1f skipped, %.1f original | verify would skip %u (total)\n",
				(float)(far_rocket_skipped - last_s) / frames, (float)(far_rocket_original - last_o) / frames,
				far_rocket_would_skip);
		last_s = far_rocket_skipped;
		last_o = far_rocket_original;
		last_w = far_rocket_would_skip;
	}
	{
		static unsigned last_kept, last_skipped;
		extern unsigned bike_draw_kept, bike_draw_skipped, bike_draw_verified, bike_draw_mismatch, bike_draw_odd;
		if (frames > 0 && (bike_draw_kept != last_kept || bike_draw_skipped != last_skipped))
			debugPrintf("[BIKEDRAW] particle/trail loop instances per frame: %.1f run, %.1f stepped over | other kinds %u "
				"| verify ok %u mismatch %u\n", (float)(bike_draw_kept - last_kept) / frames,
				(float)(bike_draw_skipped - last_skipped) / frames, bike_draw_odd, bike_draw_verified, bike_draw_mismatch);
		extern unsigned bike_pcache_hits, bike_pcache_reads, bike_pcache_odd, bike_pcache_verified, bike_pcache_mismatch,
			bike_pcache_conservative;
		static unsigned last_hits, last_reads;
		if (frames > 0 && (bike_pcache_hits != last_hits || bike_pcache_reads != last_reads))
			debugPrintf("[BIKEDRAW] particle parents per frame: %.1f cached, %.1f read | undecided kinds %u | verify ok %u "
				"mismatch %u kept-extra %u\n", (float)(bike_pcache_hits - last_hits) / frames,
				(float)(bike_pcache_reads - last_reads) / frames, bike_pcache_odd, bike_pcache_verified,
				bike_pcache_mismatch, bike_pcache_conservative);
		last_hits = bike_pcache_hits;
		last_reads = bike_pcache_reads;
		extern unsigned bike_draw_skip_us, bike_draw_newwith_us, bike_sort_us;
		if (frames > 0 && bike_sort_us)
			debugPrintf("[BIKEDRAW] actor sort %.2f ms per frame%c", bike_sort_us / 1000.0f / frames, 10);
		bike_sort_us = 0;
		if (frames > 0 && bike_draw_newwith_us)
			debugPrintf("[BIKEDRAW] particle loop NewWithIterator %.2f ms per frame%c", bike_draw_newwith_us / 1000.0f / frames, 10);
		bike_draw_newwith_us = 0;
		if (frames > 0 && bike_draw_skip_us)
			debugPrintf("[BIKEDRAW] stepping %.2f ms per frame\n", bike_draw_skip_us / 1000.0f / frames);
		bike_draw_skip_us = 0;
		last_kept = bike_draw_kept;
		last_skipped = bike_draw_skipped;
		static unsigned last_native, last_layer, last_fallback;
		extern unsigned bike_sort_native, bike_sort_layer, bike_sort_fallback, bike_sort_verified, bike_sort_mismatch;
		if (frames > 0 && (bike_sort_native != last_native || bike_sort_fallback != last_fallback || bike_sort_verified))
			debugPrintf("[BIKEDRAW] actor sort per frame: %.1f inserted natively, %.1f other layers, %.1f original body | "
				"verify ok %u mismatch %u\n", (float)(bike_sort_native - last_native) / frames,
				(float)(bike_sort_layer - last_layer) / frames, (float)(bike_sort_fallback - last_fallback) / frames,
				bike_sort_verified, bike_sort_mismatch);
		extern unsigned bike_sort_reject_line[8], bike_sort_reject_count[8], bike_sort_reject_kind;
		for (int k = 0; k < 8 && bike_sort_reject_line[k] && frames > 0 &&
				(bike_sort_native != last_native || bike_sort_fallback != last_fallback); k++)
			debugPrintf("[BIKEDRAW] sort stopped at bike_draw.c:%u x%u (last value %u)\n", bike_sort_reject_line[k],
				bike_sort_reject_count[k], bike_sort_reject_kind);
		last_native = bike_sort_native;
		last_layer = bike_sort_layer;
		last_fallback = bike_sort_fallback;
	}
	{
		// draw_sprite_recolored's light loop (recolor_lights.c): with loops entered, lights run natively (of them in
		// batches past the first with) and by the original body; exp_recolorlightsab: off in every other window
		extern unsigned recolor_lights_loops, recolor_lights_native, recolor_lights_fallback, recolor_lights_inside;
		extern unsigned recolor_lights_batched, recolor_lights_verified, recolor_lights_ids_verified, recolor_lights_mismatch;
		extern unsigned recolor_lights_reject_line[16], recolor_lights_reject_count[16];
		extern int recolor_lights_ab, recolor_lights_ab_off;
		static unsigned last_loops, last_native, last_fallback, last_batched, last_inside;
		if (frames > 0 && (recolor_lights_loops != last_loops || recolor_lights_mismatch)) {
			debugPrintf("[RECOLORLIGHTS] per frame: %.1f loops, lights %.1f native (%.1f batched, %.1f in radius), %.1f original | "
				"verify ok %u ids %u mismatch %u%s\n",
				(float)(recolor_lights_loops - last_loops) / frames, (float)(recolor_lights_native - last_native) / frames,
				(float)(recolor_lights_batched - last_batched) / frames, (float)(recolor_lights_inside - last_inside) / frames,
				(float)(recolor_lights_fallback - last_fallback) / frames,
				recolor_lights_verified, recolor_lights_ids_verified, recolor_lights_mismatch,
				recolor_lights_ab ? (recolor_lights_ab_off ? " | A/B: off" : " | A/B: on") : "");
			for (int k = 0; k < 16 && recolor_lights_reject_line[k]; k++)
				debugPrintf("[RECOLORLIGHTS] fell back at recolor_lights.c:%u x%u\n", recolor_lights_reject_line[k],
					recolor_lights_reject_count[k]);
		}
		// Fog rooms: roll dust clouds drawn without lighting (fog_trail.c) or lit (fogTrailLights=1); with
		// exp_fogtrailsample, the clouds' average lit layer (colour weighted by light_alpha, light_alpha / raised alpha)
		extern unsigned fog_trail_native, fog_trail_original, fog_trail_samples;
		extern double fog_trail_sum[5];
		extern unsigned trail_lights_tints_skipped;
		static unsigned last_fog_native, last_fog_original, last_tints;
		if (frames > 0 && (fog_trail_native != last_fog_native || fog_trail_original != last_fog_original ||
				trail_lights_tints_skipped != last_tints)) {
			char sampled[160] = "";
			if (fog_trail_samples && fog_trail_sum[3] > 0)
				snprintf(sampled, sizeof(sampled), " | lit layer: rgb %.0f %.0f %.0f, light_alpha %.3f, light_alpha / raised alpha %.3f (%u samples)",
					fog_trail_sum[0] / fog_trail_sum[3], fog_trail_sum[1] / fog_trail_sum[3], fog_trail_sum[2] / fog_trail_sum[3],
					fog_trail_sum[3] / fog_trail_samples, fog_trail_sum[4] / fog_trail_samples, fog_trail_samples);
			debugPrintf("[FOGTRAIL] dust cloud draws per frame: %.1f unlit, %.1f lit | afterimage tints not drawn %.1f%s\n",
				(float)(fog_trail_native - last_fog_native) / frames, (float)(fog_trail_original - last_fog_original) / frames,
				(float)(trail_lights_tints_skipped - last_tints) / frames, sampled);
		}
		last_fog_native = fog_trail_native;
		last_fog_original = fog_trail_original;
		last_tints = trail_lights_tints_skipped;
		extern int fog_trail_ab, fog_trail_ab_off;
		static unsigned fog_ab_windows;
		if (fog_trail_ab && ++fog_ab_windows % 2 == 0)
			fog_trail_ab_off = !fog_trail_ab_off;
		// obj_particle user event 15 natively (particle_native.c): calls run natively / by the original; verify results
		extern unsigned particle_native_calls, particle_native_fallbacks, particle_verified, particle_mismatch;
		static unsigned last_particle_native, last_particle_fallbacks;
		if (frames > 0 && (particle_native_calls != last_particle_native || particle_native_fallbacks != last_particle_fallbacks))
			debugPrintf("[PARTICLE] user event 15 per frame: %.1f native, %.1f original | verify ok %u mismatch %u\n",
				(float)(particle_native_calls - last_particle_native) / frames,
				(float)(particle_native_fallbacks - last_particle_fallbacks) / frames, particle_verified, particle_mismatch);
		last_particle_native = particle_native_calls;
		last_particle_fallbacks = particle_native_fallbacks;
		extern int particle_ab, particle_ab_off;
		static unsigned particle_ab_windows;
		if (particle_ab && ++particle_ab_windows % 2 == 0)
			particle_ab_off = !particle_ab_off;
		// exp_recolorlightsprof: draw_sprite_recolored's own time (all calls, the cheap cached ones too)
		extern uint32_t recolor_lights_prof_us, recolor_lights_prof_calls;
		if (frames > 0 && recolor_lights_prof_calls) {
			debugPrintf("[RECOLORPROF] draw_sprite_recolored %.3f ms/frame in %.1f calls (%.1f us each)%s\n",
				recolor_lights_prof_us / 1000.0f / frames, (float)recolor_lights_prof_calls / frames,
				(float)recolor_lights_prof_us / recolor_lights_prof_calls,
				recolor_lights_ab ? (recolor_lights_ab_off ? " | A/B: off" : " | A/B: on") : "");
			recolor_lights_prof_us = recolor_lights_prof_calls = 0;
		}
		last_loops = recolor_lights_loops;
		last_native = recolor_lights_native;
		last_fallback = recolor_lights_fallback;
		last_batched = recolor_lights_batched;
		last_inside = recolor_lights_inside;
		if (recolor_lights_ab)
			recolor_lights_ab_off = !recolor_lights_ab_off;
	}
	{
		extern unsigned input_native_calls, input_native_hits, input_native_fallbacks, input_native_rejection_used;
		extern struct { uint32_t line, count; } input_native_rejections[512];
		if (input_native_calls)
			debugPrintf("[INPUT] calls %u native %u fallback %u\n", input_native_calls, input_native_hits, input_native_fallbacks);
		for (unsigned i = 0; i < input_native_rejection_used && i < 16; i++)
			debugPrintf("[INPUT] reject at input_native.c:%u x%u\n", (unsigned)input_native_rejections[i].line,
				(unsigned)input_native_rejections[i].count);
		extern unsigned laser_native_hits, laser_native_fallbacks, laser_native_probe_hits, laser_native_probe_fallbacks;
		extern unsigned laser_native_reject_line[64], laser_native_reject_count[64];
		if (laser_native_hits || laser_native_fallbacks || laser_native_probe_hits || laser_native_probe_fallbacks)
			debugPrintf("[LASER] draw %u/%u probe %u/%u (native/fallback)\n", laser_native_hits, laser_native_fallbacks,
				laser_native_probe_hits, laser_native_probe_fallbacks);
		for (int i = 0; i < 64 && laser_native_reject_line[i]; i++)
			debugPrintf("[LASER] reject at laser_native.c:%u x%u\n", laser_native_reject_line[i], laser_native_reject_count[i]);
		// exp_laserprof: the native draw's time, and how much of it is draw_sprite_ext; exp_laserab: its fast path is
		// off in every other report window (in-run A/B)
		extern int laser_prof, laser_ab, laser_ab_off;
		extern unsigned laser_prof_us, laser_prof_sprite_us, laser_prof_calls, laser_prof_segments;
		if (laser_prof && frames > 0) {
			debugPrintf("[LASERPROF] native draw_laser %.3f ms/frame in %.2f calls, draw_sprite_ext %.3f ms in %.1f segments%s\n",
				laser_prof_us / 1000.0f / frames, (float)laser_prof_calls / frames, laser_prof_sprite_us / 1000.0f / frames,
				(float)laser_prof_segments / frames, laser_ab ? (laser_ab_off ? " | A/B: off" : " | A/B: on") : "");
			laser_prof_us = laser_prof_sprite_us = laser_prof_calls = laser_prof_segments = 0;
		}
		if (laser_ab)
			laser_ab_off = !laser_ab_off;
	}
	{
		// move_contact_native.c, per frame: tested positions (steps); searches run/skipped; UpdateTree's tree update of
		// the player run/skipped; tested boxes the tree move was deferred for, and flushes. Totals: candidate lists
		// unusable (overflow / count mismatch); exp_mcverify checks of skipped work and of the insertion model;
		// exp_mcdiff calls whose native result (on a copy of the tree) matched the original's.
		// exp_mcab: native off in every other window.
		extern int mc_ab, mc_ab_off, mc_prof;
		extern unsigned mc_calls, mc_fallbacks, mc_steps, mc_search_real, mc_search_skipped, mc_tree_skipped, mc_tree_real;
		extern unsigned mc_verify_ok, mc_verify_bad, mc_prof_us, mc_cand_overflow, mc_cand_mismatch;
		extern unsigned mc_deferred_steps, mc_flushes, mc_model_ok, mc_model_bad, mc_diff_ok, mc_diff_bad, mc_diff_skipped;
		if ((mc_calls || mc_fallbacks) && frames > 0) {
			float f = (float)frames;
			debugPrintf("[MOVECONTACT] native %.1f fallback %.1f calls, %.1f steps | search %.1f run %.1f skipped | tree "
				"update %.1f run %.1f skipped | deferred %.1f flushes %.1f | candidates overflow %u mismatch %u | verify "
				"ok %u mismatch %u, model ok %u mismatch %u, diff ok %u mismatch %u skipped %u%s\n",
				mc_calls / f, mc_fallbacks / f, mc_steps / f, mc_search_real / f, mc_search_skipped / f, mc_tree_real / f,
				mc_tree_skipped / f, mc_deferred_steps / f, mc_flushes / f, mc_cand_overflow, mc_cand_mismatch,
				mc_verify_ok, mc_verify_bad, mc_model_ok, mc_model_bad, mc_diff_ok, mc_diff_bad, mc_diff_skipped,
				mc_ab ? (mc_ab_off ? " | A/B: off" : " | A/B: on") : "");
			if (mc_prof)
				debugPrintf("[MOVECONTACT] native time %.3f ms/frame\n", mc_prof_us / 1000.0f / f);
		}
		mc_calls = mc_fallbacks = mc_steps = mc_search_real = mc_search_skipped = mc_tree_skipped = mc_tree_real = 0;
		mc_deferred_steps = mc_flushes = 0;
		mc_prof_us = 0;
		if (mc_ab)
			mc_ab_off = !mc_ab_off;
	}
	{
		// collision_round_trip.c: CollisionUpdate calls that would remove + insert, no-op ones, skipped ones
		extern void crt_report(int frames);
		crt_report(frames);
	}
	if (debugMode && light_fast_mode)
		light_fast_report(frames);
	if (debugMode && light_fast_mode == 2) {
		extern void lamp_sway_report(int frames);
		lamp_sway_report(frames);
	}
	{
		extern unsigned rope_fast_hits, rope_fast_fallbacks;
		extern unsigned rf_fail_line[16], rf_fail_count[16];
		for (int i = 0; i < 16 && rf_fail_line[i]; i++)
			debugPrintf("[ROPE] reject at rope_fast.c:%u x%u\n", rf_fail_line[i], rf_fail_count[i]);
		if (rope_fast_hits || rope_fast_fallbacks)
			debugPrintf("[ROPE] fast %u fallback %u\n", rope_fast_hits, rope_fast_fallbacks);
		extern unsigned collision_fast_hits, collision_fallback_hits;
		if (collision_fast_hits || collision_fallback_hits)
			debugPrintf("[BBOX] fast %u fallback %u\n", collision_fast_hits, collision_fallback_hits);
		extern void collision_native_report(int frames);
		collision_native_report(frames);
	}
	katana_cloth_report(frames);
	extern void fx_rate_report(int frames);
	fx_rate_report(frames);
	extern void rain_cheap_report(int frames);
	rain_cheap_report(frames);
	extern void touch_controls_report(int frames);
	touch_controls_report(frames);
	extern void letter_freeze_report(int frames);
	letter_freeze_report(frames);
	extern void psych_fix_report(int frames);
	psych_fix_report(frames);
	extern void dancer_glow_report(int frames);
	dancer_glow_report(frames);
	extern void glow_rest_report(int frames);
	glow_rest_report(frames);
	extern void crt_native_report(int frames);
	crt_native_report(frames);
	extern void pause_bg_report(int frames);
	pause_bg_report(frames);
	extern void tilemap_native_report(int frames);
	tilemap_native_report(frames);
	extern void pause_stack_report(int frames);
	pause_stack_report(frames);
	extern void rim_shader_report(int frames);
	rim_shader_report(frames);
	extern void corpse_rest_report(int frames);
	corpse_rest_report(frames);
	extern void wobble_rest_report(int frames);
	wobble_rest_report(frames);
	extern void blood_drops_report(int frames);
	blood_drops_report(frames);
	extern void visibility_native_report(int frames);
	visibility_native_report(frames);
	extern void lightback_native_report(int frames), lightback_native_late(void);
	lightback_native_late();
	lightback_native_report(frames);
	extern void held_native_report(int frames);
	held_native_report(frames);
	extern void pressed_native_report(int frames);
	pressed_native_report(frames);
	extern void letter_glyph_report(int frames);
	letter_glyph_report(frames);
	extern void smokedraw_native_report(int frames);
	smokedraw_native_report(frames);
	extern void smoke_create_report(int frames);
	smoke_create_report(frames);
	extern void fog_skip_report(int frames);
	fog_skip_report(frames);
	extern void rain_skip_report(int frames);
	rain_skip_report(frames);
	extern void hud_sparks_report(int frames), flame_lights_report(int frames);
	hud_sparks_report(frames);
	extern void lag_latch_report(int frames);
	lag_latch_report(frames);
	extern void draw_extras_report(int frames);
	draw_extras_report(frames);
	flame_lights_report(frames);
	extern void flashlight_native_report(int frames);
	flashlight_native_report(frames);
	extern void runner_fast_report(int frames);
	runner_fast_report(frames);
	extern void gc_idle_report(int frames);
	gc_idle_report(frames);
	extern void exists_native_report(int frames);
	exists_native_report(frames);
	extern void with_native_report(int frames);
	with_native_report(frames);
	extern void hazard_native_report(int frames);
	hazard_native_report(frames);
	extern void place_native_report(int frames);
	place_native_report(frames);
	extern void meeting_native_report(int frames);
	meeting_native_report(frames);
	extern void smokestep_native_report(int frames);
	smokestep_native_report(frames);
	extern void idle_step_native_report(int frames);
	idle_step_native_report(frames);
	extern void anim_native_report(int frames);
	anim_native_report(frames);
	extern void spritedraw_native_report(int frames);
	spritedraw_native_report(frames);
	extern void option_defaults_report(int frames);
	option_defaults_report(frames);
	extern void replay_native_report(int frames);
	replay_native_report(frames);
	static int builtins_hooked = 0;
	if (!builtins_hooked) {
		builtins_hooked = 1;
		if (exp_flag("builtinprof"))
			builtinprof_hooks();
	}
	if (recolor_frames) {
		debugPrintf("[RECOLOR] global.recolor_timer changed %u times in %u sampled frames (now %.2f)\n", recolor_changes, recolor_frames, last_recolor_timer);
		recolor_changes = recolor_frames = 0;
	}
	{
		// Top objects by instance-draw time
		static const char *(*object_name)(int);
		if (!object_name)
			object_name = (void *)so_symbol(&yoyoloader_mod, "_Z11Object_Namei");
		for (int n = 0; n < 10; n++) {
			int best = -1;
			for (int o = 0; o < LAYER_OBJ_MAX; o++)
				if (layer_obj_calls[o] && (best < 0 || layer_obj_time[o] > layer_obj_time[best]))
					best = o;
			if (best < 0)
				break;
			debugPrintf("[LAYERDRAW] %-28s %6.1f draws %6.2fms\n", object_name ? object_name(best) : "?",
				(float)layer_obj_calls[best] / frames, layer_obj_time[best] / 1000.0f / frames);
			layer_obj_calls[best] = 0;
		}
		memset(layer_obj_time, 0, sizeof(layer_obj_time));
		memset(layer_obj_calls, 0, sizeof(layer_obj_calls));
	}
	for (int i = 0; i < S_COUNT; i++) {
		if (stage_calls[i])
			debugPrintf("[STAGE]  %-18s %5.1f calls %6.2fms\n", stage_names[i], (float)stage_calls[i] / frames, stage_time[i] / 1000.0f / frames);
	}
		for (int i = 0; i < SCRIPT_PROF_NUM; i++) {
		if (script_calls[i])
			debugPrintf("[SCRIPT] %-26s %6.1f calls %6.2fms\n", script_names[i], (float)script_calls[i] / frames, script_time[i] / 1000.0f / frames);
	}
	for (int i = 0; i < passthru_num; i++) {
		if (passthru_calls[i])
			debugPrintf("[RUNNER] %-24s %7.1f calls %6.2fms (max %.2fms)\n", passthru_names[i], (float)passthru_calls[i] / frames,
				passthru_time[i] / 1000.0f / frames, passthru_max[i] / 1000.0f);
	}
	for (int i = 0; i < userprof_num; i++) {
		if (userprof_calls[i])
			debugPrintf("[USEREV] %6.2fms %6.1f calls %s\n", userprof_time[i] / 1000.0f / frames,
				(float)userprof_calls[i] / frames, userprof_names[i]);
	}
	memset(userprof_time, 0, sizeof(userprof_time));
	memset(userprof_calls, 0, sizeof(userprof_calls));
	memset(passthru_time, 0, sizeof(passthru_time));
	memset(passthru_max, 0, sizeof(passthru_max));
	memset(passthru_calls, 0, sizeof(passthru_calls));
	memset(script_time, 0, sizeof(script_time));
	memset(script_calls, 0, sizeof(script_calls));
	memset(stage_time, 0, sizeof(stage_time));
	memset(stage_calls, 0, sizeof(stage_calls));
}


// Called from patch_katana
void katana_prof_install(void) {
	extern int heavy_profiling;
	if (heavy_profiling) {
		stage_hook("_Z16MainLoop_Processv", (void **)&orig_MainLoop_Process, prof_MainLoop_Process);
		stage_hook("_Z7DoAStepv", (void **)&orig_DoAStep, prof_DoAStep);
		stage_hook("_Z14DoAStep_Updatev", (void **)&orig_DoAStep_Update, prof_DoAStep_Update);
		stage_hook("_Z12DoAStep_Drawv", (void **)&orig_DoAStep_Draw, prof_DoAStep_Draw);
		stage_hook("_Z10HandleStepi", (void **)&orig_HandleStep, prof_HandleStep);
		stage_hook("_Z17UpdateActiveListsv", (void **)&orig_UpdateActiveLists, prof_UpdateActiveLists);
		stage_hook("_Z9Draw_Roomv", (void **)&orig_Draw_Room, prof_Draw_Room);
		stage_hook("_ZN8Graphics5FlushEv", (void **)&orig_Graphics_Flush, prof_Graphics_Flush);
		stage_hook("_Z10Audio_Tickv", (void **)&orig_Audio_Tick, prof_Audio_Tick);
		stage_hook("_Z15ProcessMessagesv", (void **)&orig_ProcessMessages, prof_ProcessMessages);
		stage_hook("_Z15MarkAndSweepGeniib", (void **)&orig_MarkAndSweepGen, prof_MarkAndSweepGen);
		stage_hook("_Z23DrawLayerTilemapElementP9tagYYRECTP6CLayerP20CLayerTilemapElementfff", (void **)&orig_DrawLayerTilemap, prof_DrawLayerTilemap);
		stage_hook("_Z24DrawLayerInstanceElementP9tagYYRECTP6CLayerP21CLayerInstanceElement", (void **)&orig_DrawLayerInstance, prof_DrawLayerInstance);
		stage_hook("_Z26DrawLayerBackgroundElementP9tagYYRECTP6CLayerP23CLayerBackgroundElement", (void **)&orig_DrawLayerBackground, prof_DrawLayerBackground);
		stage_hook("_Z22DrawLayerSpriteElementP9tagYYRECTP6CLayerP19CLayerSpriteElement", (void **)&orig_DrawLayerSprite, prof_DrawLayerSprite);
		stage_hook("_Z20DrawLayerTileElementP9tagYYRECTP6CLayerP17CLayerTileElement", (void **)&orig_DrawLayerTile, prof_DrawLayerTile);
		passthru_hook("DrawRoomLayers", "_Z14DrawRoomLayersP9tagYYRECTi");
		passthru_hook("DrawLayerTilemap", "_Z23DrawLayerTilemapElementP9tagYYRECTP6CLayerP20CLayerTilemapElementfff");
		passthru_hook("DrawLayerBackground", "_Z26DrawLayerBackgroundElementP9tagYYRECTP6CLayerP23CLayerBackgroundElement");
		passthru_hook("DrawLayerInstance", "_Z24DrawLayerInstanceElementP9tagYYRECTP6CLayerP21CLayerInstanceElement");
		passthru_hook("DrawLayerParticle", "_Z24DrawLayerParticleElementP9tagYYRECTP6CLayerP21CLayerParticleElement");
		passthru_hook("DrawLayerSequence", "_Z24DrawLayerSequenceElementP9tagYYRECTP6CLayerP21CLayerSequenceElement");
		passthru_hook("DrawTile", "_Z8DrawTileP9tagYYRECTP8CTilesetjifff");
		passthru_hook("CRoom::UpdateLayers", "_ZN5CRoom12UpdateLayersEv");
		passthru_hook("FilterHost::LayerBegin", "_ZN10FilterHost10LayerBeginEi");
		passthru_hook("FilterHost::LayerEnd", "_ZN10FilterHost8LayerEndEi");
		passthru_hook("draw_self", "_Z15YYGML_draw_selfP9CInstance");
		passthru_hook("draw_sprite_ext", "_Z21YYGML_draw_sprite_extP9CInstanceiffffffif");
		passthru_hook("draw_sprite_recolored", "_Z32gml_Script_draw_sprite_recoloredP9CInstanceS0_R8YYRValueiPPS1_");
		passthru_hook("update_region", "_Z24gml_Script_update_regionP9CInstanceS0_R8YYRValueiPPS1_");
		if (exp_flag("scriptprof"))
			scriptprof_hooks();
		if (exp_flag("userprof"))
			userprof_hooks();
		stage_hook("_Z34gml_Script_draw_fastline_width_colP9CInstanceS0_R8YYRValueiPPS1_", (void **)&orig_script_draw_fastline, prof_script_draw_fastline);
		stage_hook("_Z37gml_Script_softbody_constraint_strongP9CInstanceS0_R8YYRValueiPPS1_", (void **)&orig_script_softbody_strong, prof_script_softbody_strong);
		stage_hook("_Z24gml_Script_block_meetingP9CInstanceS0_R8YYRValueiPPS1_", (void **)&orig_script_block_meeting, prof_script_block_meeting);
		stage_hook("_Z24gml_Script_inside_screenP9CInstanceS0_R8YYRValueiPPS1_", (void **)&orig_script_inside_screen, prof_script_inside_screen);
		stage_hook("_Z29gml_Script_update_light_arrayP9CInstanceS0_R8YYRValueiPPS1_", (void **)&orig_script_update_light_array, prof_script_update_light_array);
		stage_hook("_Z26gml_Script_instance_createP9CInstanceS0_R8YYRValueiPPS1_", (void **)&orig_script_instance_create, prof_script_instance_create);
		evprof_install(&yoyoloader_mod);

		// Call counting slows the game noticeably, so it's opt-in via a flag file
		SceIoStat st;
		if (sceIoGetstat("ux0:data/gms/shared/callprof", &st) >= 0)
			callprof_install(&yoyoloader_mod);
	}
}
