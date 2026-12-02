/*
 * draw_control_native.c
 *
 * Exact native for gml_Script_draw_control (APK 1.1.10 @ 0x18d3e9c, 35.1 KB) with inlined
 * gml_Script_get_face_button_sprite (APK 1.1.10 @ 0x19c6ea4, 8.6 KB).
 *
 * Called 4-5 times per frame from obj_hud:Draw_0 (31-44% of the HUD's CPU time: 0.15-0.27 ms/frame across rooms,
 * ~45-66 us/call). The compiled script copies 5 arguments, indexes key = arg2[0] (or arg2[1] when arg2[0] == -99999),
 * checks instance_exists(obj_options) && obj_options.control_menu, checks obj_501.control == 1 || global.gamepadMode,
 * linear-scans a 24-entry YYRValue switch table with YYCompareVal, optionally calls get_face_button_sprite(key)
 * (another 16-entry YYCompareVal linear scan keyed by global.controller_skin in {0, 1, 2}), runs REAL_RValue_Ex on the
 * sprite and draw arguments, issues a single YYGML_draw_sprite_ext(self, spr, sub, x, y, 2, 2, 0, c_white, alpha),
 * and returns bool true (or false if nothing matched). Zero RNG, zero collision, zero state writes.
 *
 * This replaces the gamepad path with static O(1) lookup tables (checking both scripts' 1.1.10 fingerprints at install
 * and falling back to the original script for keyboard mode, non-standard argument types, or anything unexpected).
 *
 * Switches:
 * - exp_drawctrl0: off-switch (original script runs).
 * - exp_drawctrlverify: runs native (recording its draw call without submitting) and then original (recording its
 *   YYGML_draw_sprite_ext call via an entry hook active only in verify mode), comparing draw count, all 10 draw
 *   arguments bit-for-bit, and the returned RValue ([DRAWCTRL] report; mismatches must stay 0).
 * - exp_drawctrlfault: negative control (with verify), perturbs alpha by +0.001f (or flips bool return when no draw).
 * - exp_drawctrlab: in-run A/B, toggles native on/off every report window.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <math.h>
#include <psp2/kernel/processmgr.h>

#include "main.h"
#include "so_util.h"
#include "hooks.h"

extern uint32_t code_fingerprint(uintptr_t entry, uint32_t size); // fog_skip.c

#define ABI __attribute__((pcs("aapcs")))
typedef struct { double value; uint32_t flags, kind; } RV;
typedef RV *ABI (*script_fn)(void *self, void *other, RV *result, int argc, RV **args);
typedef RV *ABI (*ref_fn)(void *instance, int id);
typedef void ABI (*draw_ext_fn)(void *self, int sprite, float image, float x, float y, float xs, float ys, float rot,
	int col, float alpha);

static script_fn orig_draw_control;
static draw_ext_fn draw_ext, orig_draw_ext;
static ref_fn standard_get, standard_ref;
static void **global_obj;
static void **object_hash;
static const uint32_t *change_array, *activate_array;
static const double *epsilon;
static const int *var_gamepad_mode, *var_controller_skin, *var_control_menu, *var_control;

static int verify, fault, ab, ab_off;
static unsigned calls, native_ok, fallback, verified, mismatch, draws_compared;
static unsigned reject_line[16], reject_count[16];
static uint32_t total_us;

static inline uint32_t word(const void *p, size_t o) { uint32_t v; memcpy(&v, (const uint8_t *)p + o, 4); return v; }
static inline int plain(const RV *v) { return v && (v->kind & 0xffffff) == 0 && isfinite(v->value); }
static inline int real_or_bool(const RV *v) {
	if (!v)
		return 0;
	uint32_t k = v->kind & 0xffffff;
	return (k == 0 || k == 13) && isfinite(v->value);
}

static int reject(unsigned line) {
	for (int k = 0; k < 16; k++)
		if (!reject_line[k] || reject_line[k] == line) {
			reject_line[k] = line;
			reject_count[k]++;
			break;
		}
	return 0;
}
#define REQUIRE(c) do { if (!(c)) return reject(__LINE__); } while (0)

typedef struct { const uint8_t *entries; uint32_t mask; } Table;
static int table(void *owner, Table *t) {
	if (!owner)
		return 0;
	const void *vt = (const void *)(uintptr_t)word(owner, 0);
	if (!vt || word(vt, 8) != (uintptr_t)standard_get || word(vt, 12) != (uintptr_t)standard_ref)
		return 0;
	const void *ht = (const void *)(uintptr_t)word(owner, 0x24);
	if (!ht)
		return 0;
	t->mask = word(ht, 8);
	t->entries = (const uint8_t *)(uintptr_t)word(ht, 16);
	return t->entries && t->mask <= 65535 && !(t->mask & (t->mask + 1));
}

static RV *peek_id(const Table *t, int var_id) {
	uint32_t key = ((uint32_t)var_id + 1) & 0x7fffffff, i = key & t->mask;
	if (!key)
		return NULL;
	for (uint32_t d = 0; d <= t->mask; ++d, i = (i + 1) & t->mask) {
		const uint8_t *e = t->entries + 12 * i;
		uint32_t k = word(e, 8);
		if (k == key)
			return (RV *)(uintptr_t)word(e, 0);
		if (!k || d > ((i - (k & t->mask)) & t->mask))
			return NULL;
	}
	return NULL;
}

static void *object_by_index(int index) {
	const uint8_t *hash = *(const uint8_t **)object_hash;
	if (!hash)
		return NULL;
	const uint8_t *buckets = (const uint8_t *)(uintptr_t)word(hash, 0);
	uint32_t mask = word(hash, 4);
	for (const uint8_t *node = (const uint8_t *)(uintptr_t)word(buckets, 8 * ((uint32_t)index & mask)); node;
			node = (const uint8_t *)(uintptr_t)word(node, 4))
		if ((int)word(node, 8) == index)
			return (void *)(uintptr_t)word(node, 0xc);
	return NULL;
}

// Finds active instances of object `obj_id`: returns count (capped at 2) and writes first active instance to *first.
static int active_instances(int obj_id, void **first) {
	*first = NULL;
	void *obj = object_by_index(obj_id);
	if (!obj)
		return 0;
	int n = 0;
	for (const uint8_t *node = (const uint8_t *)(uintptr_t)word(obj, 0x44); node;
			node = (const uint8_t *)(uintptr_t)word(node, 0)) {
		void *inst = (void *)(uintptr_t)word(node, 8);
		if (!inst)
			break;
		if (word(inst, 0x7c) & 0x100003u)
			continue;
		if (!*first)
			*first = inst;
		if (++n >= 2)
			break;
	}
	return n;
}

// Exact sprite lookup tables extracted from APK 1.1.10 libyoyo.so:
// face_sprites[controller_skin][key - 32769] for skin in {0, 1, 2}, key in [32769..32784]
static const uint16_t face_sprites[3][16] = {
	{2187, 2193, 2206, 2207, 2199, 2202, 2200, 2203, 2204, 2205, 2198, 2201, 2197, 2194, 2195, 2196},
	{1405, 1406, 1415, 1416, 1407, 1410, 1408, 1411, 1413, 1414, 1409, 1412, 2197, 2194, 2195, 2196},
	{1963, 1954, 1973, 1972, 1968, 1969, 1974, 1975, 1970, 1971, 2198, 2201, 1967, 1964, 1965, 1966},
};
// stick_sprites[in_menu][key - 9990] for key in [9990..9996]
static const uint16_t stick_sprites[2][7] = {
	{2189, 2189, 2191, 2188, 2189, 2189, 2191},
	{1957, 1959, 1961, 1955, 1958, 1960, 1962},
};

// Verify recorder (active only when exp_drawctrlverify is set)
typedef struct { void *self; int sprite; float f[6]; int col; float alpha; } DrawCall;
typedef struct { DrawCall c[4]; int n; } CallList;
static CallList *cur_rec;
static int submit_draw = 1;

static void record_call(void *self, int sprite, float image, float x, float y, float xs, float ys, float rot,
		int col, float alpha) {
	if (cur_rec && cur_rec->n < 4) {
		DrawCall *d = &cur_rec->c[cur_rec->n++];
		d->self = self;
		d->sprite = sprite;
		d->f[0] = image; d->f[1] = x; d->f[2] = y; d->f[3] = xs; d->f[4] = ys; d->f[5] = rot;
		d->col = col;
		d->alpha = alpha;
	} else if (cur_rec)
		cur_rec->n++;
}

static void ABI draw_ext_hook(void *self, int sprite, float image, float x, float y, float xs, float ys, float rot,
		int col, float alpha) {
	record_call(self, sprite, image, x, y, xs, ys, rot, col, alpha);
	orig_draw_ext(self, sprite, image, x, y, xs, ys, rot, col, alpha);
}

static inline void emit_draw(void *self, int sprite, float image, float x, float y, float alpha) {
	if (cur_rec)
		record_call(self, sprite, image, x, y, 2.0f, 2.0f, 0.0f, 0xffffff, alpha);
	if (submit_draw)
		draw_ext(self, sprite, image, x, y, 2.0f, 2.0f, 0.0f, 0xffffff, alpha);
}

static int same_call(const DrawCall *a, const DrawCall *b) {
	return a->self == b->self && a->sprite == b->sprite && !memcmp(a->f, b->f, sizeof(a->f)) && a->col == b->col &&
		!memcmp(&a->alpha, &b->alpha, sizeof(float));
}

static int draw_control_native(void *self, RV *result, int argc, RV **args) {
	REQUIRE(argc >= 5 && args && args[0] && args[1] && args[2] && args[3] && args[4]);
	REQUIRE(global_obj && *global_obj && object_hash && *object_hash && isfinite(*epsilon) && *epsilon >= 0);
	REQUIRE(change_array && activate_array && change_array[2] == 0 && activate_array[2] == 0);
	const double eps = *epsilon;

	// Global variables: gamepadMode and controller_skin
	Table tg;
	REQUIRE(table(*global_obj, &tg));
	RV *gp_rv = peek_id(&tg, var_gamepad_mode[1]);
	REQUIRE(real_or_bool(gp_rv));
	int gp_mode = gp_rv->value > 0.5;

	// Extract key from arg2 array: key = arg2[0]; if (key == -99999) key = arg2[1];
	const RV *arr_rv = args[2];
	REQUIRE((arr_rv->kind & 0xffffff) == 2);
	const uint8_t *arr;
	memcpy(&arr, &arr_rv->value, sizeof(arr));
	REQUIRE(arr != NULL);
	int32_t arr_len = (int32_t)word(arr, 0x1c);
	REQUIRE(arr_len > 0);
	const RV *data;
	memcpy(&data, arr + 4, sizeof(data));
	REQUIRE(data != NULL);
	const RV *key_rv = &data[0];
	REQUIRE(plain(key_rv));
	if (fabs(key_rv->value - (-99999.0)) <= eps) {
		REQUIRE(arr_len > 1);
		key_rv = &data[1];
		REQUIRE(plain(key_rv));
	}

	// Check arg0 (x), arg1 (y), arg3 (subimage), arg4 (alpha) are plain reals
	REQUIRE(plain(args[0]) && plain(args[1]) && plain(args[3]) && plain(args[4]));

	// Check in_menu: instance_exists(0x2c1) && obj_705.control_menu
	void *opt_inst = NULL;
	int opt_n = active_instances(0x2c1, &opt_inst);
	int in_menu = 0;
	if (opt_n == 1) {
		Table to;
		REQUIRE(table(opt_inst, &to));
		RV *cm = peek_id(&to, var_control_menu[1]);
		REQUIRE(real_or_bool(cm));
		in_menu = cm->value > 0.5;
	} else if (opt_n > 1) {
		REQUIRE(0);
	}

	// Determine whether we take the gamepad branch: obj_501.control == 1 || global.gamepadMode
	int have_ctrl = 0;
	double ctrl_val = 0.0;
	if (!gp_mode) {
		void *ctrl_inst = NULL;
		int cn = active_instances(0x1f5, &ctrl_inst);
		REQUIRE(cn == 1);
		Table tc;
		REQUIRE(table(ctrl_inst, &tc));
		RV *cv = peek_id(&tc, var_control[1]);
		REQUIRE(plain(cv));
		have_ctrl = 1;
		ctrl_val = cv->value;
		REQUIRE(fabs(ctrl_val - 1.0) <= eps); // keyboard mode (control == 0) falls back to original
	}

	// Look up key in the 24-entry gamepad switch
	double kv = key_rv->value;
	int sprite = -1;
	if (kv >= 9989.5 && kv <= 99970.5) {
		int ki = (int)(kv + 0.5);
		if (fabs(kv - (double)ki) <= eps) {
			if (ki >= 32769 && ki <= 32784) {
				RV *skin_rv = peek_id(&tg, var_controller_skin[1]);
				REQUIRE(plain(skin_rv));
				double sv = skin_rv->value;
				if (fabs(sv - 0.0) <= eps)
					sprite = face_sprites[0][ki - 32769];
				else if (fabs(sv - 1.0) <= eps)
					sprite = face_sprites[1][ki - 32769];
				else if (fabs(sv - 2.0) <= eps)
					sprite = face_sprites[2][ki - 32769];
				else
					sprite = 0x4ac;
			} else if (ki >= 9990 && ki <= 9996) {
				sprite = stick_sprites[in_menu][ki - 9990];
			} else if (ki == 99970) {
				sprite = in_menu ? 1956 : 2188;
			}
		}
	}

	if (sprite < 0) {
		// Key didn't match gamepad switch: original falls through to `if (obj_501.control == 0)`.
		// If obj_501.control != 0 (non-keyboard), original returns bool false with 0 draws.
		if (!have_ctrl) {
			void *ctrl_inst = NULL;
			int cn = active_instances(0x1f5, &ctrl_inst);
			REQUIRE(cn == 1);
			Table tc;
			REQUIRE(table(ctrl_inst, &tc));
			RV *cv = peek_id(&tc, var_control[1]);
			REQUIRE(plain(cv));
			ctrl_val = cv->value;
		}
		REQUIRE(fabs(ctrl_val - 0.0) > eps);
		result->value = (verify && fault) ? 1.0 : 0.0;
		result->kind = 13;
		return 1;
	}

	float sub = (float)args[3]->value;
	float x = (float)args[0]->value;
	float y = (float)args[1]->value;
	float alpha = (float)args[4]->value;
	if (verify && fault)
		alpha += 0.001f;
	emit_draw(self, sprite, sub, x, y, alpha);
	result->value = 1.0;
	result->kind = 13;
	return 1;
}

static RV *ABI draw_control_entry(void *self, void *other, RV *result, int argc, RV **args) {
	uint32_t start = sceKernelGetProcessTimeLow();
	calls++;
	if (ab_off) {
		RV *r = orig_draw_control(self, other, result, argc, args);
		total_us += sceKernelGetProcessTimeLow() - start;
		return r;
	}
	if (!verify) {
		if (draw_control_native(self, result, argc, args)) {
			native_ok++;
			total_us += sceKernelGetProcessTimeLow() - start;
			return result;
		}
		fallback++;
		RV *r = orig_draw_control(self, other, result, argc, args);
		total_us += sceKernelGetProcessTimeLow() - start;
		return r;
	}
	// Verify mode: record native without submitting, then run original with draw hook active and compare
	CallList a = {0}, b = {0};
	RV res_nat = *result;
	cur_rec = &a;
	submit_draw = 0;
	int ok = draw_control_native(self, &res_nat, argc, args);
	submit_draw = 1;
	cur_rec = ok ? &b : NULL;
	RV *r = orig_draw_control(self, other, result, argc, args);
	cur_rec = NULL;
	if (!ok) {
		fallback++;
		total_us += sceKernelGetProcessTimeLow() - start;
		return r;
	}
	native_ok++;
	verified++;
	draws_compared += (unsigned)a.n;
	int bad = a.n != b.n || a.n > 4;
	for (int k = 0; !bad && k < a.n; k++)
		bad = !same_call(&a.c[k], &b.c[k]);
	if (!bad) {
		if ((res_nat.kind & 0xffffff) != (result->kind & 0xffffff) || memcmp(&res_nat.value, &result->value, 8))
			bad = 1;
	}
	if (bad) {
		if (mismatch < 10)
			debugPrintf("[DRAWCTRL] verify mismatch: draws %d/%d, spr %d/%d, ret %.1f(k%u)/%.1f(k%u)\n",
				a.n, b.n, a.n ? a.c[0].sprite : -1, b.n ? b.c[0].sprite : -1,
				res_nat.value, res_nat.kind & 0xffffff, result->value, result->kind & 0xffffff);
		mismatch++;
	}
	total_us += sceKernelGetProcessTimeLow() - start;
	return r;
}

void draw_control_install(void) {
	if (exp_flag("drawctrl0")) {
		debugPrintf("native draw_control: off (exp_drawctrl0)\n");
		return;
	}
#define SYM(n) so_symbol(&yoyoloader_mod, n)
	uintptr_t dc_sym = SYM("_Z23gml_Script_draw_controlP9CInstanceS0_R8YYRValueiPPS1_");
	uintptr_t fb_sym = SYM("_Z33gml_Script_get_face_button_spriteP9CInstanceS0_R8YYRValueiPPS1_");
	draw_ext = (draw_ext_fn)SYM("_Z21YYGML_draw_sprite_extP9CInstanceiffffffif");
	standard_get = (ref_fn)SYM("_ZN12YYObjectBase19InternalGetYYVarRefEi");
	standard_ref = (ref_fn)SYM("_ZN12YYObjectBase20InternalGetYYVarRefLEi");
	global_obj = (void **)SYM("g_pGlobal");
	object_hash = (void **)SYM("g_ObjectHash");
	change_array = (const uint32_t *)SYM("g_InstanceChangeArray");
	activate_array = (const uint32_t *)SYM("g_InstanceActivateDeactive");
	epsilon = (const double *)SYM("g_GMLMathEpsilon");
	var_gamepad_mode = (const int *)SYM("g_VAR_gamepadMode");
	var_controller_skin = (const int *)SYM("g_VAR_controller_skin");
	var_control_menu = (const int *)SYM("g_VAR_control_menu");
	var_control = (const int *)SYM("g_VAR_control");
#undef SYM
	if (!dc_sym || !fb_sym || !draw_ext || !standard_get || !standard_ref || !global_obj || !object_hash ||
			!change_array || !activate_array || !epsilon || !var_gamepad_mode || !var_controller_skin ||
			!var_control_menu || !var_control) {
		debugPrintf("native draw_control: NOT installed (missing symbols)\n");
		return;
	}
	if (code_fingerprint(dc_sym, 35116) != 0x1ef1afe1u || code_fingerprint(fb_sym, 8616) != 0xd70b79bcu) {
		debugPrintf("native draw_control: NOT installed (fingerprint dc %08x fb %08x)\n",
			code_fingerprint(dc_sym, 35116), code_fingerprint(fb_sym, 8616));
		return;
	}
	verify = exp_flag("drawctrlverify");
	if (verify) {
		orig_draw_ext = (draw_ext_fn)entry_hook((uintptr_t)draw_ext, (void *)&draw_ext_hook);
		if (!orig_draw_ext) {
			debugPrintf("native draw_control: verify draw hook NOT installed\n");
			verify = 0;
			fault = 0;
		} else {
			draw_ext = orig_draw_ext;
			fault = exp_flag("drawctrlfault");
		}
	}
	ab = !verify && exp_flag("drawctrlab");
	orig_draw_control = (script_fn)entry_hook(dc_sym, (void *)&draw_control_entry);
	if (!orig_draw_control) {
		debugPrintf("native draw_control: NOT installed (entry hook failed)\n");
		return;
	}
	debugPrintf("native draw_control: installed%s%s\n", verify ? " (verify mode)" : "", ab ? " (A/B)" : "");
}

void draw_control_report(int frames) {
	static unsigned last_c, last_n, last_f;
	static uint32_t last_us;
	unsigned c = calls - last_c, n = native_ok - last_n, f = fallback - last_f;
	uint32_t us = total_us - last_us;
	if (frames > 0 && (c || ab || verify)) {
		if (verify)
			debugPrintf("[DRAWCTRL] %.1f/f %.1f us (nat %.1f fb %.1f) | verify %u calls (%u draws), %u mismatches%s\n",
				(float)c / frames, c ? (float)us / c : 0.0f, (float)n / frames, (float)f / frames,
				verified, draws_compared, mismatch, fault ? " FAULT INJECTED" : "");
		else
			debugPrintf("[DRAWCTRL] %.1f/f %.1f us (nat %.1f fb %.1f)%s\n",
				(float)c / frames, c ? (float)us / c : 0.0f, (float)n / frames, (float)f / frames,
				ab ? (ab_off ? " | A/B: off" : " | A/B: on") : "");
		for (int k = 0; k < 16 && reject_line[k]; k++)
			debugPrintf("[DRAWCTRL] fell back at draw_control_native.c:%u x%u\n", reject_line[k], reject_count[k]);
	}
	last_c = calls; last_n = native_ok; last_f = fallback; last_us = total_us;
	if (ab)
		ab_off = !ab_off;
}
