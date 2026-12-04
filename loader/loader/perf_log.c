/*
 * perf_log.c
 *
 * Performance lines for the default log (logging=1, also with debugMode), so a player's yyl.log shows where and how
 * the game slowed down without debugMode's 2-second report:
 *  - [ROOMPERF] once per room, when it's left: time there, fps, process (runner Process) and swap ms per frame,
 *    worst frame, frames over 20/40/100 ms, the room's entry frame (its loading), GML GC passes and time, texture
 *    page loads and time, vitaGL forced GCs, GPU allocations outside VRAM or failed, CPU clock.
 *  - [SLOWFRAME] each frame shown over SLOWFRAME_US after the previous one (not a room's entry frame): its process
 *    and swap time and what else happened in it (GML GC, page loads, forced GC). At most SLOWFRAME_MAX a room.
 *  - [SLOW] every SLOW_WINDOW_US while the game ran under SLOW_FPS: that window's fps, times and worst frame.
 *  - page_evict.c logs each texture page load ([PAGE]).
 * The per-frame work is a few additions on timestamps main_loop already takes; lines are written only on these
 * events. A frame interval over GAP_US (the Vita suspended, a system dialog, a freeze) is logged as [PERF] and left out
 * of the numbers, except a room's entry frame, which is always its loading.
 */

#include <vitasdk.h>
#include <stdint.h>

#include "main.h"
#include "so_util.h"

#define SLOWFRAME_US 50000
#define SLOWFRAME_MAX 20
#define SLOW_WINDOW_US 10000000
#define SLOW_FPS 57.0f
#define GAP_US 5000000

extern int log_enabled;
// Counted by gc_idle.c (the game thread's DoGenerationalGC calls that ran) and page_evict.c (texture page loads)
uint32_t perf_gc_runs, perf_gc_us, perf_page_loads, perf_page_load_us;
extern volatile int vgl_forced_gc_runs;
extern int vgl_failed_allocs;
extern unsigned vgl_gpu_fallback_allocs;

typedef struct {
	uint32_t gc_runs, gc_us, page_loads, page_load_us, failed_allocs, spills;
	int forced_gc;
} counters;

static void read_counters(counters *c) {
	c->gc_runs = perf_gc_runs;
	c->gc_us = perf_gc_us;
	c->page_loads = perf_page_loads;
	c->page_load_us = perf_page_load_us;
	c->forced_gc = vgl_forced_gc_runs;
	c->failed_allocs = vgl_failed_allocs;
	c->spills = vgl_gpu_fallback_allocs;
}

typedef struct {
	uint32_t frames, over20, over40, over100;
	uint64_t shown_us, process_us, swap_us, worst_us;
} span;

static void span_add(span *s, uint64_t interval, uint64_t process, uint64_t swap) {
	s->frames++;
	s->shown_us += interval;
	s->process_us += process;
	s->swap_us += swap;
	if (interval > s->worst_us)
		s->worst_us = interval;
	s->over20 += interval > 20000;
	s->over40 += interval > 40000;
	s->over100 += interval > 100000;
}

static float span_fps(const span *s) {
	return s->shown_us ? s->frames * 1000000.0f / s->shown_us : 0.0f;
}

static int *current_room;
static const char *(*room_name_fn)(int);
static int room = -2;
static span room_span, window;
static counters room_start, window_start, frame_start;
static uint64_t room_entry_us, window_begin, last_swap;
static uint32_t room_slowframes;

static const char *name_of(int r) {
	const char *n = room_name_fn && r >= 0 ? room_name_fn(r) : NULL;
	return n ? n : "?";
}

// The room's report; end = the counters when its last frame ended (the next room's entry frame not included)
static void room_report(const counters *end) {
	const counters now = *end;
	const span *s = &room_span;
	if (!s->frames) {
		debugPrintf("[ROOMPERF] %s (%d): entry frame %.1f ms, no other frames\n", name_of(room), room,
			room_entry_us / 1000.0f);
		return;
	}
	debugPrintf("[ROOMPERF] %s (%d): %.1f s, %.1f fps | process %.2f ms, swap %.2f ms per frame | worst %.1f ms, "
		"frames over 20/40/100 ms: %u/%u/%u%s | entry frame %.1f ms | GML GC %u runs %.1f ms | pages loaded %u, "
		"%.1f ms | forced GC %d | GPU allocs outside VRAM %u, failed %u | %d MHz\n",
		name_of(room), room, s->shown_us / 1000000.0f, span_fps(s), s->process_us / 1000.0f / s->frames,
		s->swap_us / 1000.0f / s->frames, s->worst_us / 1000.0f, s->over20, s->over40, s->over100,
		room_slowframes > SLOWFRAME_MAX ? " (some [SLOWFRAME] lines left out)" : "", room_entry_us / 1000.0f,
		now.gc_runs - room_start.gc_runs, (now.gc_us - room_start.gc_us) / 1000.0f,
		now.page_loads - room_start.page_loads, (now.page_load_us - room_start.page_load_us) / 1000.0f,
		now.forced_gc - room_start.forced_gc, now.spills - room_start.spills,
		now.failed_allocs - room_start.failed_allocs, scePowerGetArmClockFrequency());
}

// Once a frame from main_loop: start of the runner's Process, its end (= start of the swap), end of the swap
void perf_log_frame(uint64_t start, uint64_t processed, uint64_t swapped) {
	if (!log_enabled)
		return;
	if (!current_room) {
		current_room = (int *)so_symbol(&yoyoloader_mod, "Current_Room");
		room_name_fn = (void *)so_symbol(&yoyoloader_mod, "_Z9Room_Namei");
		if (!current_room)
			return;
		read_counters(&frame_start);
		window_start = frame_start;
	}
	uint64_t interval = last_swap ? swapped - last_swap : swapped - start;
	last_swap = swapped;
	uint64_t process = processed - start, swap = swapped - processed;
	counters before = frame_start;
	read_counters(&frame_start); // also the next frame's start

	// A room change first, however long its frame took: that frame is the new room's loading
	if (*current_room != room) {
		if (room != -2)
			room_report(&before);
		room = *current_room;
		room_span = (span){0};
		room_slowframes = 0;
		room_entry_us = interval;
		room_start = before; // the entry frame's loading counts for the new room only
		return;
	}

	if (interval > GAP_US) {
		debugPrintf("[PERF] %.1f s frame in %s (process %.1f ms, swap %.1f ms): the Vita was suspended or the game "
			"froze; left out of the numbers\n", interval / 1000000.0f, name_of(room), process / 1000.0f,
			swap / 1000.0f);
		window_begin = swapped;
		window = (span){0};
		window_start = frame_start;
		return;
	}
	span_add(&room_span, interval, process, swap);

	if (interval > SLOWFRAME_US && ++room_slowframes <= SLOWFRAME_MAX) {
		debugPrintf("[SLOWFRAME] %.1f ms in %s: process %.1f ms, swap %.1f ms | GML GC %u runs %.1f ms, pages loaded %u "
			"%.1f ms, forced GC %d\n", interval / 1000.0f, name_of(room), process / 1000.0f, swap / 1000.0f,
			frame_start.gc_runs - before.gc_runs, (frame_start.gc_us - before.gc_us) / 1000.0f,
			frame_start.page_loads - before.page_loads, (frame_start.page_load_us - before.page_load_us) / 1000.0f,
			frame_start.forced_gc - before.forced_gc);
	}

	if (!window_begin)
		window_begin = swapped;
	span_add(&window, interval, process, swap);
	if (swapped - window_begin >= SLOW_WINDOW_US) {
		float fps = span_fps(&window);
		if (fps < SLOW_FPS) {
			debugPrintf("[SLOW] %s: %.1f fps over %.1f s | process %.2f ms, swap %.2f ms per frame | worst %.1f ms, "
				"frames over 20/40 ms: %u/%u | GML GC %u runs %.1f ms, pages loaded %u\n", name_of(room), fps,
				window.shown_us / 1000000.0f, window.process_us / 1000.0f / window.frames,
				window.swap_us / 1000.0f / window.frames, window.worst_us / 1000.0f, window.over20, window.over40,
				frame_start.gc_runs - window_start.gc_runs, (frame_start.gc_us - window_start.gc_us) / 1000.0f,
				frame_start.page_loads - window_start.page_loads);
		}
		window_begin = swapped;
		window = (span){0};
		window_start = frame_start;
	}
}
