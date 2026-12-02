/*
 * anim_native.c: exact native gml_Script_animation_code (APK 1.1.10 at 0x1533718, 1992 bytes).
 *
 * Called every frame on every animated instance (player, enemies, corpses, smoke clouds up to 131x/f,
 * oil drums, ceiling lasers, bullets, doors, particles). The compiled script does ~10 hash lookups,
 * 13 YYRValue free checks, 5 YYCompareVal calls and stack trace push/pop to update 6 scalar instance vars:
 *   animation_finished = false;
 *   animation_float += animation_speed * global.fr;
 *   if (global.fr == 0 && animation_float == 0) animation_float = 0.000001;
 *   if (animation_float > 1) {
 *       animation_float = 0;
 *       animation_index += 1;
 *       if (animation_index > animation_max) {
 *           animation_finished = true;
 *           animation_index = 0;
 *           if (animation_loop == false) animation_index = animation_max;
 *       }
 *   }
 *
 * Composes inside fx_rate.c (fx_animation_code repeat) and combat30.c (combat30_animation_code fr x2) via
 * anim_native_call() with zero extra entry hooks; if neither hooked animation_code, installs its own entry hook.
 *
 * Compiled with -ffp-contract=off (exact_sources.cmake).
 *
 * Switches (exp_*, read at boot): animcode0 (off); animcodeverify (differential verify against the original
 * script on every admitted call, comparing all 6 instance vars and result bit-for-bit); animcodefault (negative
 * control for verify); animcodeab (off in every other debug report window); animcodeprof (time per frame).
 * Report line: [ANIMCODE].
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <math.h>
#include <psp2/kernel/processmgr.h>

#include "main.h"
#include "so_util.h"
#include "hooks.h"
#include "katana_internal.h"

#define ABI __attribute__((pcs("aapcs")))

typedef struct {
	union {
		double d;
		uint32_t w[2];
	} v;
	uint32_t flags, kind;
} RV;

enum {
	A_ANIM_CODE = 0x1533718,
	V_FR = 0,
	V_FIN, V_FLT, V_SPD, V_IDX, V_MAX, V_LOOP,
	NVARS
};

static const char *const var_names[NVARS] = {
	"g_VAR_fr",
	"g_VAR_animation_finished", "g_VAR_animation_float", "g_VAR_animation_speed",
	"g_VAR_animation_index", "g_VAR_animation_max", "g_VAR_animation_loop",
};

static inline uint32_t rd_u32(const void *p, size_t off) {
	uint32_t v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}
static inline void *rd_ptr(const void *p, size_t off) {
	void *v;
	memcpy(&v, (const uint8_t *)p + off, sizeof(v));
	return v;
}

static const int32_t *var_desc[NVARS];
static void **g_global_obj;
static uintptr_t std_get_fn, std_ref_fn;
static const double *g_epsilon;
static const uint8_t *g_profile_mode;
static const uint8_t *g_managed_objects;
static gml_script_fn orig_direct;

static int installed, an_verify, an_fault, an_ab, an_prof, ab_off;
static unsigned st_native, st_fb, v_ok, v_bad;
static uint32_t prof_us, prof_calls;

static inline RV *hash_peek(const void *entries, uint32_t mask, int32_t var_id) {
	uint32_t key = ((uint32_t)var_id + 1u) & 0x7fffffffu;
	if (!key)
		return NULL;
	uint32_t i = key & mask;
	for (uint32_t d = 0; d <= mask; d++, i = (i + 1u) & mask) {
		const uint8_t *e = (const uint8_t *)entries + 12u * i;
		uint32_t k = rd_u32(e, 8);
		if (k == key)
			return (RV *)rd_ptr(e, 0);
		if (!k || d > ((i - (k & mask)) & mask))
			break;
	}
	return NULL;
}

static inline int is_real(const RV *v) {
	/* Raw kind == 0 matches YYRValue::operator+=(int) (0xbae4b4), which switches on raw kind. */
	return v->kind == 0u;
}
static inline int is_bool_or_real(const RV *v) {
	return v->kind == 0u || v->kind == 13u;
}
static inline int cmp_real(double a, double b, double eps) {
	double d = a - b;
	if (fabs(d) <= eps)
		return 0;
	return d < 0.0 ? -1 : 1;
}

static int admit_and_load(void *self, void *result, RV **v, double *out_fr, double *out_af) {
	if (!self || !result || *g_profile_mode)
		return 0;
	if (*g_managed_objects && (rd_u32(self, 0x7c) & 0x200000u))
		return 0;
	const void *vt = rd_ptr(self, 0);
	if (!vt || (uintptr_t)rd_ptr(vt, 8) != std_get_fn || (uintptr_t)rd_ptr(vt, 12) != std_ref_fn)
		return 0;
	void *gobj = *g_global_obj;
	if (!gobj)
		return 0;
	const void *gvt = rd_ptr(gobj, 0);
	if (!gvt || (uintptr_t)rd_ptr(gvt, 8) != std_get_fn)
		return 0;
	const void *ght = rd_ptr(gobj, 0x24);
	if (!ght)
		return 0;
	uint32_t gmask = rd_u32(ght, 8);
	const void *gent = rd_ptr(ght, 16);
	if (!gent || gmask > 65535u || (gmask & (gmask + 1u)))
		return 0;
	RV *fr_rv = hash_peek(gent, gmask, var_desc[V_FR][1]);
	if (!fr_rv || !is_real(fr_rv) || !isfinite(fr_rv->v.d))
		return 0;

	const void *ht = rd_ptr(self, 0x24);
	if (!ht)
		return 0;
	uint32_t mask = rd_u32(ht, 8);
	const void *ent = rd_ptr(ht, 16);
	if (!ent || mask > 65535u || (mask & (mask + 1u)))
		return 0;
	v[V_FR] = fr_rv;
	for (int i = V_FIN; i < NVARS; i++) {
		RV *rv = hash_peek(ent, mask, var_desc[i][1]);
		if (!rv || (void *)rv == result)
			return 0;
		v[i] = rv;
	}
	if (!is_bool_or_real(v[V_FIN]) || !is_real(v[V_FLT]) || !is_real(v[V_SPD]) ||
			!is_real(v[V_IDX]) || !is_real(v[V_MAX]) || !is_bool_or_real(v[V_LOOP]))
		return 0;
	if (!isfinite(v[V_FLT]->v.d) || !isfinite(v[V_SPD]->v.d) ||
			!isfinite(v[V_IDX]->v.d) || !isfinite(v[V_MAX]->v.d) || !isfinite(v[V_LOOP]->v.d))
		return 0;
	double fr = fr_rv->v.d;
	double delta = v[V_SPD]->v.d * fr;
	double af = v[V_FLT]->v.d + delta;
	if (!isfinite(af) || !isfinite(v[V_IDX]->v.d + 1.0))
		return 0;
	*out_fr = fr;
	*out_af = af;
	return 1;
}

static void run_native(RV **v, RV *res, double fr, double af) {
	double eps = *g_epsilon;
	static const uint64_t k1e6_bits = 0x3eb0c6f7a0b5ed8dull; // 0.000001
	/* The compiled script copies animation_finished from a stack temporary whose flags word is
	 * never initialized (sp+16 at 0x15337cc / 0x1533bc4), so its original flags are indeterminate
	 * stack residue. Writing flags=0 is clean and deterministic; kind and value match bit-for-bit. */
	v[V_FIN]->v.d = 0.0;
	v[V_FIN]->flags = 0;
	v[V_FIN]->kind = 13u;

	v[V_FLT]->v.d = af;
	v[V_FLT]->kind = 0u;
	if (cmp_real(fr, 0.0, eps) == 0 && cmp_real(af, 0.0, eps) == 0) {
		memcpy(&af, &k1e6_bits, 8);
		v[V_FLT]->v.d = af;
		v[V_FLT]->kind = 0u;
	}
	if (cmp_real(af, 1.0, eps) > 0) {
		v[V_FLT]->v.d = 0.0;
		v[V_FLT]->kind = 0u;
		double ai = v[V_IDX]->v.d + 1.0;
		v[V_IDX]->v.d = ai;
		v[V_IDX]->kind = 0u;
		if (cmp_real(ai, v[V_MAX]->v.d, eps) > 0) {
			v[V_FIN]->v.d = 1.0;
			v[V_FIN]->flags = 0;
			v[V_FIN]->kind = 13u;
			v[V_IDX]->v.d = 0.0;
			v[V_IDX]->kind = 0u;
			if (cmp_real(v[V_LOOP]->v.d, 0.0, eps) == 0) {
				v[V_IDX]->v.d = v[V_MAX]->v.d;
				v[V_IDX]->flags = v[V_MAX]->flags;
				v[V_IDX]->kind = v[V_MAX]->kind;
			}
		}
	}
	res->v.w[0] = 0;
	res->kind = 5u;
}

void *anim_native_call(gml_script_fn orig, void *self, void *other, void *result, int argc, void **args) {
	if (!installed || ab_off)
		return orig(self, other, result, argc, args);
	uint32_t t0 = an_prof ? sceKernelGetProcessTimeLow() : 0;
	RV *v[NVARS];
	double fr = 0.0, af = 0.0;
	void *ret;
	if (!admit_and_load(self, result, v, &fr, &af)) {
		st_fb++;
		ret = orig(self, other, result, argc, args);
		goto done;
	}
	if (an_verify) {
		RV s0[NVARS], sa[NVARS], sb[NVARS];
		RV r0 = *(RV *)result, ra, rb;
		for (int i = V_FIN; i < NVARS; i++)
			s0[i] = *v[i];
		run_native(v, (RV *)result, fr, af);
		if (an_fault)
			v[V_FLT]->v.d += 0.1;
		for (int i = V_FIN; i < NVARS; i++)
			sa[i] = *v[i];
		ra = *(RV *)result;
		for (int i = V_FIN; i < NVARS; i++)
			*v[i] = s0[i];
		*(RV *)result = r0;
		ret = orig(self, other, result, argc, args);
		for (int i = V_FIN; i < NVARS; i++)
			sb[i] = *v[i];
		rb = *(RV *)result;
		int ok = (ra.v.w[0] == rb.v.w[0] && (ra.kind & 0xffffffu) == (rb.kind & 0xffffffu) && ret == result);
		int bad_i = -1;
		for (int i = V_FIN; i < NVARS && ok; i++) {
			if ((sa[i].kind & 0xffffffu) != (sb[i].kind & 0xffffffu) ||
					memcmp(&sa[i].v, &sb[i].v, 8) != 0) {
				ok = 0;
				bad_i = i;
			}
		}
		if (ok) {
			v_ok++;
		} else {
			if (v_bad < 8)
				debugPrintf("[ANIMCODE] MISMATCH var=%d (%s)\n", bad_i, bad_i >= 0 ? var_names[bad_i] : "result");
			v_bad++;
		}
		goto done;
	}
	run_native(v, (RV *)result, fr, af);
	st_native++;
	ret = result;
done:
	if (an_prof) {
		prof_us += sceKernelGetProcessTimeLow() - t0;
		prof_calls++;
	}
	return ret;
}

static void *ABI anim_direct_hook(void *self, void *other, void *result, int argc, void **args) {
	return anim_native_call(orig_direct, self, other, result, argc, args);
}

void anim_native_install(void) {
	if (installed || exp_flag("animcode0"))
		return;
	uintptr_t fn = so_symbol(&yoyoloader_mod, "_Z25gml_Script_animation_codeP9CInstanceS0_R8YYRValueiPPS1_");
	if (!fn)
		return;
	uintptr_t bias = fn - A_ANIM_CODE;
	// Fingerprint compiled animation_code (check an interior instruction so fx_rate/combat30 entry hooks don't interfere)
	if (rd_u32((void *)(bias + 0x1533a38), 0) != 0xe30c16f7u ||
			rd_u32((void *)(bias + 0x1533a40), 0) != 0xe3431eb0u) {
		debugPrintf("native animation_code: NOT installed (code mismatch)\n");
		return;
	}
	for (int i = 0; i < NVARS; i++) {
		var_desc[i] = (const int32_t *)so_symbol(&yoyoloader_mod, var_names[i]);
		if (!var_desc[i])
			return;
	}
	g_global_obj = (void **)so_symbol(&yoyoloader_mod, "g_pGlobal");
	std_get_fn = so_symbol(&yoyoloader_mod, "_ZN12YYObjectBase19InternalGetYYVarRefEi");
	std_ref_fn = so_symbol(&yoyoloader_mod, "_ZN12YYObjectBase20InternalGetYYVarRefLEi");
	g_epsilon = (const double *)so_symbol(&yoyoloader_mod, "g_GMLMathEpsilon");
	g_profile_mode = (const uint8_t *)so_symbol(&yoyoloader_mod, "g_bProfile");
	g_managed_objects = (const uint8_t *)so_symbol(&yoyoloader_mod, "g_enableManagedObjects");
	if (!g_global_obj || !std_get_fn || !std_ref_fn || !g_epsilon || !g_profile_mode || !g_managed_objects) {
		debugPrintf("native animation_code: NOT installed (symbols)\n");
		return;
	}
	extern int fx_animation_code_hooked, c30_animation_code_hooked;
	if (!fx_animation_code_hooked && !c30_animation_code_hooked) {
		orig_direct = (gml_script_fn)entry_hook(fn, anim_direct_hook);
		if (!orig_direct)
			return;
	}
	if (debugMode) {
		an_verify = exp_flag("animcodeverify");
		an_fault = exp_flag("animcodefault");
		an_ab = exp_flag("animcodeab");
		an_prof = exp_flag("animcodeprof");
	}
	installed = 1;
	debugPrintf("native animation_code: installed%s%s%s%s\n",
		orig_direct ? " (direct)" : " (chained)",
		an_verify ? " [verify]" : "", an_fault ? " [FAULT]" : "", an_ab ? " [ab]" : "");
}

void anim_native_report(int frames) {
	if (!installed || !frames)
		return;
	if (an_verify || an_ab || an_prof || st_native || st_fb) {
		float f = (float)frames;
		if (an_verify)
			debugPrintf("[ANIMCODE] /f: nat %.1f fb %.1f%s | verify ok %u mismatch %u\n",
				st_native / f, st_fb / f, an_ab ? (ab_off ? " | A/B off" : " | A/B on") : "", v_ok, v_bad);
		else
			debugPrintf("[ANIMCODE] /f: nat %.1f fb %.1f%s\n",
				st_native / f, st_fb / f, an_ab ? (ab_off ? " | A/B off" : " | A/B on") : "");
		if (an_prof)
			debugPrintf("[ANIMCODE] prof: %.3fms/f (%.1f calls/f)\n", (prof_us / 1000.0f) / f, prof_calls / f);
	}
	st_native = st_fb = 0;
	prof_us = prof_calls = 0;
	if (an_ab)
		ab_off = !ab_off;
}
