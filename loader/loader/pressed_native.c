/*
 * pressed_native.c: exact native gml_Script_controller_check_pressed (pressed input), APK 1.1.10 runner, ARM AAPCS.
 *
 * The script runs ~4-10 times per frame in every gameplay room (player_input, obj_pickup:Step_0) and cost
 * ~120 us/call (~0.50-1.05 ms/frame): for each binding it scans the on-screen keyboard's key list (~13 entries)
 * through generic variable getters (array length, element, assignedKey, isPressed per key).
 * Measured on real Vita (exp_pressedab, paired adjacent windows): ~122 -> ~23 us/call (~5.0-5.3x faster),
 * room_bunker2_3 script 0.664 -> 0.133 ms/frame (-0.517 ms, process -0.76 ms mean / -1.02 ms median),
 * room_club_4_2 script 0.532 -> 0.108 ms/frame (-0.424 ms active) and 0.485 -> 0.091 ms/frame (-0.391 ms idle).
 * Disassembly: _Z35gml_Script_controller_check_pressedP9CInstanceS0_R8YYRValueiPPS1_ @ 0x1592908 (13,908 bytes).
 *
 * The native reads the same state once per call (global.mode, global.controller_threshold, obj_global_controller's
 * control_override / control / controller_slot / analogue_* flags, obj_onScreenKeyboard's vKeyList with each key's
 * isPressed and assignedKey, and obj_screenJoystick's posValueX/Y if needed) and then runs the original decision order:
 *  - the original builtins through YYGML_CallLegacyFunction (instance_exists, angle_difference,
 *    mouse_check_button_pressed, keyboard_check_pressed, gamepad_button_check_pressed), in the original order,
 *    with the original arguments and stack-trace lines; YYGML_point_direction and YYGML_abs directly, like the original;
 *  - YYCompareVal semantics for every comparison (inlined only for two finite reals: d = a - b, 0 if |d| <= eps),
 *    the original flag (equality 0, ordering 1), and the original double arithmetic for
 *    `abs(posValueY) - threshold <= eps` and `abs(angle_difference(270, dir)) + (-100.0) <= eps`;
 *  - the vKeyList array reads that can assign the array's copy-on-write owner, at their original points: the
 *    element read of vKeyList[0] for key 32776, and once per call when scanning vKeyList one whole-array read
 *    (freed again) and one element read.
 * The result is written like the original (kind 13, 1.0 or 0.0, flags kept; or direct copy for key == -100000).
 *
 * Hook chaining: combat30.c takes the entry hook on gml_Script_controller_check_pressed during patch_performance().
 * During katana_late_install() (after runner Startup fills the_functions and g_FUNC_*), pressed_native_install()
 * chains behind combat30.c's entry hook via combat30_wrap_controller_check_pressed(), or takes its own entry_hook
 * if combat30 did not hook it (e.g. exp_c30slowmo0). Both combat30=0 and combat30=1 work cleanly with zero hook
 * conflicts.
 *
 * Anything unusual runs the original script from the start (nothing written yet): global.mode == 1 (player-local
 * controller), control_override set, missing controller / keyboard / needed joystick, value kinds other than
 * real / int32 / bool, list or binding counts outside 1..64 / 0..64, pending instance changes, a result slot that
 * overlaps an input, a managed result value.
 *
 * Switches:
 *  - exp_pressednative0: keep the original script.
 *  - exp_pressedverify (debugMode=1): run the original after every native call and count results that differ.
 *  - exp_pressedfault (with exp_pressedverify): negative control that flips 1 in 64 native results (then restores
 *    the original result after counting the mismatch) to confirm mismatches are caught.
 *  - exp_pressedab (debugMode=1): in-run A/B, switching native off and on every report window with timing.
 */
#include <string.h>
#include "main.h"
#include "hooks.h"
#include <stdint.h>
#include <math.h>
#include <psp2/kernel/processmgr.h>

#define ABI __attribute__((pcs("aapcs")))
typedef struct CInstance CInstance;
typedef struct __attribute__((packed, aligned(4))) {
	union { double d; uint64_t bits; uint32_t w[2]; } v;
	uint32_t flags, kind;
} RV;
typedef RV *ABI (*Script)(CInstance *, CInstance *, RV *, int, RV **);
typedef RV *ABI (*Read)(void *, int);
typedef int ABI (*Compare)(const RV *, const RV *, double, int);
typedef int ABI (*Bool)(const RV *);
typedef RV *ABI (*Legacy)(CInstance *, CInstance *, RV *, int, int, RV **);
typedef int ABI (*Get)(const RV *, int, int, RV *, int, int);
typedef void ABI (*Free)(RV *);
typedef float ABI (*Direction)(float, float, float, float);
typedef double ABI (*Real)(const RV *);
typedef double ABI (*Abs)(double);
typedef struct Trace { struct Trace *previous; const char *name; int line; } Trace;
typedef struct { const char *name; void *call; int argc; } Function;

unsigned pressed_native_calls, pressed_native_hits, pressed_native_fallbacks;
unsigned pressed_verify_calls, pressed_verify_mismatch, pressed_fault_injected;
unsigned pressed_stat_true, pressed_stat_vkey, pressed_stat_button, pressed_stat_analog, pressed_stat_kb, pressed_stat_mouse;
uint32_t pressed_native_us, pressed_orig_us;
unsigned pressed_orig_calls;
int pressed_verify, pressed_fault, pressed_ab, pressed_ab_off, pressed_timing;
static unsigned reject_line[16], reject_count[16];

static Script original;
static Read read_var;
static Compare compare;
static Bool truth;
static Legacy legacy;
static Get get;
static Free free_value;
static Direction direction;
static Real real_value;
static Abs yyabs;
static void **global, **object_hash;
static uint32_t *id_hash, *changes, *activation;
static Trace **trace_start;
static double *epsilon;
static Function **functions;
static const RV *const_270, *const_1;
static const char *script_name;
static int installed;

enum {
	MODE, THRESHOLD, OVERRIDE, LIST, PRESSED, ASSIGNED, POSX, POSY, CONTROL, SLOT,
	LL, LR, LU, LD, RL, RR, RU, RD, NV
};
static const char *const variable_names[NV] = {
	"mode", "controller_threshold", "control_override", "vKeyList", "isPressed", "assignedKey",
	"posValueX", "posValueY", "control", "controller_slot",
	"analogue_left_left", "analogue_left_right", "analogue_left_up", "analogue_left_down",
	"analogue_right_left", "analogue_right_right", "analogue_right_up", "analogue_right_down"
};
static const uint32_t *variables[NV];

enum { EXISTS, ANGLE, MOUSE, KEYBOARD, GAMEPAD, NF };
static const char *const function_names[NF] = {
	"instance_exists", "angle_difference", "mouse_check_button_pressed",
	"keyboard_check_pressed", "gamepad_button_check_pressed"
};
static const uint32_t *descriptors[NF];
enum { OBJ_CONTROLLER = 501, OBJ_KEYBOARD = 703, OBJ_JOYSTICK = 880 };

static uint32_t word(const void *p, unsigned offset) {
	uint32_t v;
	memcpy(&v, (const char *)p + offset, 4);
	return v;
}

static void reject(unsigned line) {
	pressed_native_fallbacks++;
	for (int i = 0; i < 16; i++)
		if (reject_line[i] == line || !reject_line[i]) {
			reject_line[i] = line;
			reject_count[i]++;
			return;
		}
}

static RV number(double d) { RV v; v.v.d = d; v.flags = 0; v.kind = 0; return v; }
static RV reference(unsigned id) { RV v; v.v.bits = UINT64_C(0x0100000000000000) | id; v.flags = 0; v.kind = 15; return v; }
static int scalar(const RV *v) {
	return v && (v->kind == 0 || v->kind == 7 || v->kind == 13) && (v->kind == 7 || isfinite(v->v.d));
}
static int disjoint(const void *a, size_t n, const RV *b) {
	uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
	return x >= y + 16 || y >= x + n;
}
static RV *slot(void *owner, int n) { return read_var(owner, (int)variables[n][1]); }
static double realv(const RV *v) { return (v->kind & 0xffffff) ? real_value(v) : v->v.d; }

// YYCompareVal(a, b, eps, flag). Two finite reals: d = a - b; 0 if |d| <= eps, else -1/1.
static int cmp(const RV *a, const RV *b, int flag) {
	if (a->kind == 0 && b->kind == 0) {
		double d = a->v.d - b->v.d, eps = *epsilon;
		if (d == d)
			return fabs(d) <= eps ? 0 : d < 0 ? -1 : 1;
	}
	return compare(a, b, *epsilon, flag);
}
static int eq(const RV *a, double b) { RV v = number(b); return cmp(a, &v, 0) == 0; }

static void *hash_find(const void *h, int id) {
	uintptr_t node;
	unsigned trips = 0;
	if (!h || !word(h, 0))
		return NULL;
	node = word((void *)(uintptr_t)word(h, 0), ((unsigned)id & word(h, 4)) * 8);
	while (node && trips++ < 4096) {
		if ((int)word((void *)node, 8) == id)
			return (void *)(uintptr_t)word((void *)node, 12);
		node = word((void *)node, 4);
	}
	return NULL;
}
static int ordinary(void *p) { return p && word(p, 0x50) == 1 && !(word(p, 0x7c) & 0x100003); }
static void *object_first(int id) {
	void *obj = hash_find(*object_hash, id);
	uintptr_t node;
	unsigned trips = 0;
	if (!obj)
		return NULL;
	node = word(obj, 0x44);
	while (node && trips++ < 4096) {
		void *p = (void *)(uintptr_t)word((void *)node, 8);
		if (!p)
			return NULL;
		if (!(word(p, 0x7c) & 0x100003))
			return ordinary(p) ? p : NULL;
		node = word((void *)node, 0);
	}
	return NULL;
}
static RV *array(const RV *v, unsigned *length) {
	void *h;
	int n;
	if (!v || v->kind != 2 || !v->v.w[0])
		return NULL;
	h = (void *)(uintptr_t)v->v.w[0];
	n = (int)word(h, 28);
	if (n < 0 || n > 64 || (n && !word(h, 4)))
		return NULL;
	*length = (unsigned)n;
	return (RV *)(uintptr_t)word(h, 4);
}

typedef struct {
	CInstance *self, *other;
	Trace *trace;
	RV out;
} Ctx;

static RV *call(Ctx *c, int line, int f, int n, const RV *a, const RV *b) {
	RV x, y, *argv[2] = { &x, &y };
	if (a)
		x = *a;
	if (b)
		y = *b;
	c->trace->line = line;
	c->out.v.w[0] = 0;
	c->out.v.w[1] = 0;
	c->out.flags = 0;
	c->out.kind = 5;
	return legacy(c->self, c->other, &c->out, n, (int)descriptors[f][1], argv);
}

static RV *ABI pressed_native(CInstance *self, CInstance *other, RV *result, int argc, RV **argv) {
	unsigned n = UINT32_MAX, m = UINT32_MAX, n_pressed = 0, analog_mask = 0, i, j, line = 0;
	RV *bindings, *list, *mode, *threshold_p, *override, *control_p, *slot_p;
	RV pressed_assigned[64], keys[64], analog[8];
	int8_t key_analog[64];
	RV threshold, control, padslot, pressed0 = number(0), px = number(0), py = number(0);
	RV kb = reference(OBJ_KEYBOARD), ctl = reference(OBJ_CONTROLLER), tmp;
	void *keyboard, *controller, *joystick;
	Trace trace;
	Ctx c;
	int yes = 0, direct_result = 0, mode0, vkey_touched = 0;
	pressed_native_calls++;
#define CHECK(x) do { if (!(x)) { line = __LINE__; goto fallback; } } while (0)
	CHECK(self && result && !((uintptr_t)result & 3));
	CHECK(argc == 1 && argv && argv[0]);
	CHECK(disjoint(argv[0], 16, result));
	CHECK(result->kind == 0 || result->kind == 7 || result->kind == 13 || result->kind == 5 || result->kind == 0xffffff);
	CHECK(*global && *functions && isfinite(*epsilon) && *epsilon >= 0 && *epsilon < 0.01);
	CHECK(changes[2] == 0 && activation[2] == 0);
	{
		// The original's two global reads, in its order, through g_pGlobal's vtable getter
		Read global_get = (*(Read **)*global)[2];
		mode = global_get(*global, (int)variables[MODE][1]);
		threshold_p = global_get(*global, (int)variables[THRESHOLD][1]);
	}
	CHECK(scalar(mode) && scalar(threshold_p));
	CHECK(disjoint(mode, 16, result) && disjoint(threshold_p, 16, result));
	CHECK(!eq(mode, 1)); // global.mode 1: player-local controller (object_get_name)
	threshold = *threshold_p;
	bindings = array(argv[0], &n);
	CHECK(bindings || (argv[0]->kind == 2 && argv[0]->v.w[0] && n == 0));
	CHECK(disjoint((void *)(uintptr_t)argv[0]->v.w[0], 32, result));
	CHECK(!n || disjoint(bindings, 16 * n, result));
	for (i = 0; i < n; i++) {
		CHECK(scalar(&bindings[i]));
		keys[i] = bindings[i];
	}
	controller = object_first(OBJ_CONTROLLER);
	CHECK(controller);
	override = slot(controller, OVERRIDE);
	CHECK(scalar(override) && !truth(override) && disjoint(override, 16, result));
	control_p = slot(controller, CONTROL);
	slot_p = slot(controller, SLOT);
	CHECK(scalar(control_p) && scalar(slot_p) && disjoint(control_p, 16, result) && disjoint(slot_p, 16, result));
	control = *control_p;
	padslot = *slot_p;
	mode0 = eq(&control, 0);
	if (!mode0) {
		for (i = 0; i < n; i++) {
			int8_t a = -1;
			for (j = 0; j < 8; j++) {
				if (eq(&keys[i], j == 7 ? 99970.0 : 9990.0 + (double)j)) {
					a = (int8_t)j;
					analog_mask |= 1u << j;
					break;
				}
			}
			key_analog[i] = a;
		}
		for (j = 0; j < 8; j++) {
			if (analog_mask & (1u << j)) {
				RV *v = slot(controller, LL + (int)j);
				CHECK(scalar(v) && disjoint(v, 16, result));
				analog[j] = *v;
			}
		}
	}
	keyboard = object_first(OBJ_KEYBOARD);
	CHECK(keyboard);
	CHECK(slot(keyboard, LIST) && disjoint(slot(keyboard, LIST), 16, result));
	list = array(slot(keyboard, LIST), &m);
	CHECK(list && m >= 1 && disjoint(list, 16 * m, result));
	CHECK(disjoint((void *)(uintptr_t)slot(keyboard, LIST)->v.w[0], 32, result));
	for (j = 0; j < m; j++) {
		int id;
		void *key;
		RV *p;
		CHECK(list[j].kind == 15 || list[j].kind == 7 || list[j].kind == 0);
		if (list[j].kind == 0) {
			CHECK(isfinite(list[j].v.d) && list[j].v.d >= 100000 && list[j].v.d <= 2147483647);
			id = (int)list[j].v.d;
		} else
			id = (int)list[j].v.w[0];
		CHECK(id >= 100000);
		key = hash_find(id_hash, id);
		CHECK(ordinary(key));
		RV *a = slot(key, ASSIGNED);
		CHECK(scalar(a) && disjoint(a, 16, result));
		p = slot(key, PRESSED);
		CHECK(scalar(p) && disjoint(p, 16, result));
		if (j == 0)
			pressed0 = *p;
		if (truth(p))
			pressed_assigned[n_pressed++] = *a;
	}
	if (truth(&pressed0)) {
		for (i = 0; i < n; i++) {
			if (eq(&keys[i], 32776)) {
				joystick = object_first(OBJ_JOYSTICK);
				CHECK(joystick && scalar(slot(joystick, POSX)) && scalar(slot(joystick, POSY)));
				CHECK(disjoint(slot(joystick, POSX), 16, result) && disjoint(slot(joystick, POSY), 16, result));
				px = *slot(joystick, POSX);
				py = *slot(joystick, POSY);
				break;
			}
		}
	}
#undef CHECK

	pressed_native_hits++;
	trace.previous = *trace_start;
	trace.name = script_name;
	trace.line = 5;
	*trace_start = &trace;
	c.self = self;
	c.other = other;
	c.trace = &trace;
	tmp.v.bits = 0;
	tmp.flags = 0;
	tmp.kind = 5; // a GET frees what its destination held
	call(&c, 5, EXISTS, 1, &ctl, NULL);
	if (!truth(&c.out))
		goto done;
	for (i = 0; i < n; i++) {
		const RV *key = &keys[i];
		call(&c, 27, EXISTS, 1, &kb, NULL);
		if (truth(&c.out)) {
			trace.line = 30;
			if (eq(key, 32776)) {
				trace.line = 32;
				get(&kb, (int)variables[LIST][1], 0, &tmp, 0, 0);
				if (truth(&pressed0)) {
					RV delta, eps_rv, dir;
					trace.line = 36;
					dir = number((double)direction(0, 0, (float)realv(&px), (float)realv(&py)));
					trace.line = 37;
					delta = number(yyabs(realv(&py)) - realv(&threshold));
					eps_rv = number(*epsilon);
					if (cmp(&delta, &eps_rv, 1) < 1) {
						pressed_stat_vkey++;
						yes = 1;
						break;
					}
					call(&c, 37, ANGLE, 2, const_270, &dir);
					if (yyabs(realv(&c.out)) + (-100.0) <= *epsilon) {
						pressed_stat_vkey++;
						yes = 1;
						break;
					}
				}
			}
			// Whole-array read (length test) and element read: copy-on-write owner, balanced references.
			// Once set for this call, vKeyList is not modified by any builtin below.
			if (!vkey_touched) {
				vkey_touched = 1;
				trace.line = 49;
				get(&kb, (int)variables[LIST][1], (int)0x80000000u, &tmp, 0, 0);
				free_value(&tmp);
				tmp.flags = 0;
				tmp.kind = 5; // FREE_RValue__Pre leaves the array tag
				trace.line = 51;
				get(&kb, (int)variables[LIST][1], 0, &tmp, 0, 0);
			}
			for (j = 0; j < n_pressed; j++) {
				if (cmp(&pressed_assigned[j], key, 0) == 0) {
					pressed_stat_vkey++;
					yes = 1;
					break;
				}
			}
			if (yes)
				break;
		}
		trace.line = 58;
		if (mode0) {
			trace.line = 60;
			if (eq(key, 1) || eq(key, 2) || eq(key, 3)) {
				pressed_stat_mouse++;
				call(&c, 62, MOUSE, 1, key, NULL);
				if (truth(&c.out)) {
					yes = 1;
					break;
				}
			} else {
				trace.line = 67;
				if (eq(key, -100000)) {
					pressed_stat_kb++;
					call(&c, 69, KEYBOARD, 1, const_1, NULL);
					direct_result = 1;
					break;
				}
				pressed_stat_kb++;
				call(&c, 71, KEYBOARD, 1, key, NULL);
				if (truth(&c.out)) {
					yes = 1;
					break;
				}
			}
		} else {
			int8_t a = key_analog[i];
			trace.line = 104;
			if (a >= 0) {
				pressed_stat_analog++;
				trace.line = 106;
				if (eq(&analog[a], 1.0)) {
					yes = 1;
					break;
				}
			} else {
				pressed_stat_button++;
				call(&c, 117, GAMEPAD, 2, &padslot, key);
				if (truth(&c.out)) {
					yes = 1;
					break;
				}
			}
		}
	}
done:
	if (direct_result) {
		*result = c.out;
		if (truth(result))
			pressed_stat_true++;
	} else {
		result->v.d = yes ? 1.0 : 0.0;
		result->kind = 13;
		if (yes)
			pressed_stat_true++;
	}
	*trace_start = trace.previous;
	return result;
fallback:
	reject(line);
	return original(self, other, result, argc, argv);
}

// Entry wrapper: A/B switch, timing, and differential verify around the native.
static RV *ABI pressed_entry(CInstance *self, CInstance *other, RV *result, int argc, RV **argv) {
	if (pressed_ab_off) {
		if (!pressed_timing)
			return original(self, other, result, argc, argv);
		uint32_t t0 = sceKernelGetProcessTimeLow();
		RV *r = original(self, other, result, argc, argv);
		pressed_orig_us += sceKernelGetProcessTimeLow() - t0;
		pressed_orig_calls++;
		return r;
	}
	if (!pressed_verify) {
		if (!pressed_timing)
			return pressed_native(self, other, result, argc, argv);
		uint32_t t0 = sceKernelGetProcessTimeLow();
		RV *r = pressed_native(self, other, result, argc, argv);
		pressed_native_us += sceKernelGetProcessTimeLow() - t0;
		return r;
	}
	RV before = result ? *result : number(0);
	unsigned fallbacks = pressed_native_fallbacks;
	RV *r = pressed_native(self, other, result, argc, argv);
	if (pressed_native_fallbacks == fallbacks) {
		RV check = before;
		int faulted = 0;
		if (pressed_fault && (pressed_verify_calls & 63) == 0) {
			result->v.d = (result->v.d == 0.0) ? 1.0 : 0.0;
			pressed_fault_injected++;
			faulted = 1;
		}
		original(self, other, &check, argc, argv);
		pressed_verify_calls++;
		if (check.kind != result->kind || check.v.bits != result->v.bits || check.flags != result->flags) {
			if (pressed_verify_mismatch < 10)
				debugPrintf("[PRESSED] verify mismatch #%u%s: native (kind=%u flags=%u val=%.17g) != orig (kind=%u flags=%u val=%.17g)\n",
					pressed_verify_mismatch + 1, faulted ? " (injected fault)" : "",
					result->kind, result->flags, result->v.d, check.kind, check.flags, check.v.d);
			pressed_verify_mismatch++;
			if (faulted)
				*result = check;
		}
	}
	return r;
}

void pressed_native_report(int frames) {
	if (!installed || frames <= 0)
		return;
	debugPrintf("[PRESSED] controller_check_pressed native %.1f fallback %.1f per frame (true %u, vkey %u, button %u, "
		"analog %u, kb %u, mouse %u)%s\n", (float)pressed_native_hits / frames, (float)pressed_native_fallbacks / frames,
		pressed_stat_true, pressed_stat_vkey, pressed_stat_button, pressed_stat_analog, pressed_stat_kb,
		pressed_stat_mouse, pressed_ab ? (pressed_ab_off ? " | A/B: off" : " | A/B: on") : "");
	if (pressed_timing) {
		if (pressed_ab_off)
			debugPrintf("[PRESSED] time original %.3f ms per frame (%u calls)\n",
				pressed_orig_us / 1000.0f / frames, pressed_orig_calls);
		else
			debugPrintf("[PRESSED] time native %.3f ms per frame (%u calls)\n",
				pressed_native_us / 1000.0f / frames, pressed_native_calls);
	}
	if (pressed_verify)
		debugPrintf("[PRESSED] verify: %u calls, %u mismatches (session)%s%u\n", pressed_verify_calls,
			pressed_verify_mismatch, pressed_fault ? " | faults injected: " : " | faults: ", pressed_fault_injected);
	for (int i = 0; i < 16 && reject_line[i]; i++)
		debugPrintf("[PRESSED] fallback at pressed_native.c:%u x%u (session)\n", reject_line[i], reject_count[i]);
	pressed_native_calls = pressed_native_hits = pressed_native_fallbacks = 0;
	pressed_stat_true = pressed_stat_vkey = pressed_stat_button = pressed_stat_analog = 0;
	pressed_stat_kb = pressed_stat_mouse = 0;
	pressed_native_us = pressed_orig_us = 0;
	pressed_orig_calls = 0;
	if (pressed_ab)
		pressed_ab_off = !pressed_ab_off;
}

static uintptr_t script_entry(void) {
	return so_symbol(&yoyoloader_mod, "_Z35gml_Script_controller_check_pressedP9CInstanceS0_R8YYRValueiPPS1_");
}

static int prepare(uintptr_t entry) {
	unsigned i;
	char name[96];
	if (!entry || (entry & 3))
		return 0;
#define RESOLVE(t, n) ((t)so_symbol(&yoyoloader_mod, n))
	read_var = RESOLVE(Read, "_ZN12YYObjectBase17InternalReadYYVarEi");
	compare = RESOLVE(Compare, "_Z12YYCompareValRK6RValueS1_db");
	truth = RESOLVE(Bool, "_Z11BOOL_RValuePK6RValue");
	legacy = RESOLVE(Legacy, "_Z24YYGML_CallLegacyFunctionP9CInstanceS0_R8YYRValueiiPPS1_");
	get = RESOLVE(Get, "_Z23YYGML_Variable_GetValueRK8YYRValueiiP6RValuebb");
	free_value = RESOLVE(Free, "_Z16FREE_RValue__PreP6RValue");
	direction = RESOLVE(Direction, "_Z21YYGML_point_directionffff");
	real_value = RESOLVE(Real, "_Z14REAL_RValue_ExPK6RValue");
	yyabs = RESOLVE(Abs, "_Z9YYGML_absd");
	global = RESOLVE(void **, "g_pGlobal");
	object_hash = RESOLVE(void **, "g_ObjectHash");
	id_hash = RESOLVE(uint32_t *, "_ZN9CInstance14ms_ID2InstanceE");
	changes = RESOLVE(uint32_t *, "g_InstanceChangeArray");
	activation = RESOLVE(uint32_t *, "g_InstanceActivateDeactive");
	trace_start = RESOLVE(Trace **, "_ZN13SYYStackTrace8s_pStartE");
	epsilon = RESOLVE(double *, "g_GMLMathEpsilon");
	functions = RESOLVE(Function **, "the_functions");
	const_270 = RESOLVE(const RV *, "gs_constArg0_5F3EE56F");
	const_1 = RESOLVE(const RV *, "gs_constArg1_5F3EE56F");
	for (i = 0; i < NV; i++) {
		strcpy(name, "g_VAR_");
		strcat(name, variable_names[i]);
		variables[i] = RESOLVE(const uint32_t *, name);
		if (!variables[i])
			return 0;
	}
	for (i = 0; i < NF; i++) {
		strcpy(name, "g_FUNC_");
		strcat(name, function_names[i]);
		descriptors[i] = RESOLVE(const uint32_t *, name);
		if (!descriptors[i])
			return 0;
	}
#undef RESOLVE
	if (!read_var || !compare || !truth || !legacy || !get || !free_value || !direction || !real_value || !yyabs ||
		!global || !object_hash || !id_hash || !changes || !activation || !trace_start || !epsilon || !functions ||
		!*functions || !const_270 || !const_1)
		return 0;
	for (i = 0; i < NF; i++)
		if (!(*functions)[descriptors[i][1]].call)
			return 0;
	if (const_270->kind != 0 || const_270->v.d != 270.0 || const_1->kind != 0 || const_1->v.d != 1.0)
		return 0;
	// Stack-trace literal from the entry's PC-relative ADD (ldr r2, [pc, #4040] at +0x24, add r2, pc, r2 at +0x30).
	// Checked past +0x08 so it works both before and after combat30's entry hook.
	static const char want_name[] = "gml_Script_controller_check_pressed";
	if (word((void *)entry, 0x24) != 0xe59f2fc8 || word((void *)entry, 0x30) != 0xe08f2002)
		return 0;
	uintptr_t name_addr = entry + 0x38 + (int32_t)word((void *)entry, 0xff4);
	int mapped = name_addr >= yoyoloader_mod.text_base &&
		name_addr + sizeof want_name <= yoyoloader_mod.text_base + yoyoloader_mod.text_size;
	for (i = 0; !mapped && i < MAX_DATA_SEG; i++)
		mapped = yoyoloader_mod.data_size[i] && name_addr >= yoyoloader_mod.data_base[i] &&
			name_addr + sizeof want_name <= yoyoloader_mod.data_base[i] + yoyoloader_mod.data_size[i];
	if (!mapped)
		return 0;
	script_name = (const char *)name_addr;
	if (memcmp(script_name, want_name, sizeof want_name))
		return 0;
	extern int debugMode, heavy_profiling;
	pressed_verify = debugMode && exp_flag("pressedverify");
	pressed_fault = pressed_verify && exp_flag("pressedfault");
	pressed_ab = debugMode && exp_flag("pressedab");
	pressed_timing = heavy_profiling || pressed_ab;
	return 1;
}

static void *wrap_cb(void *orig) {
	original = (Script)orig;
	return (void *)pressed_entry;
}

void pressed_native_install(void) {
	if (installed)
		return;
	if (exp_flag("pressednative0")) {
		debugPrintf("native controller_check_pressed: off (exp_pressednative0)\n");
		return;
	}
	uintptr_t entry = script_entry();
	if (!prepare(entry)) {
		debugPrintf("native controller_check_pressed: NOT installed\n");
		return;
	}
	extern int combat30_wrap_controller_check_pressed(void *(*wrap)(void *orig));
	const char *how;
	if (combat30_wrap_controller_check_pressed(wrap_cb)) {
		how = "behind combat30";
	} else {
		original = (Script)entry_hook(entry, pressed_entry);
		if (!original) {
			debugPrintf("native controller_check_pressed: NOT installed (entry hook)\n");
			return;
		}
		how = "own entry hook";
	}
	installed = 1;
	debugPrintf("native controller_check_pressed: installed (%s)%s%s%s\n", how,
		pressed_verify ? ", verify" : "", pressed_fault ? " with fault" : "",
		pressed_ab ? ", A/B by report window" : "");
}
