/*
 * exists_native.c
 *
 * Exact native F_InstanceExists (_Z16F_InstanceExistsR6RValueP9CInstanceS2_iPS_ @ 0xdd172c, work/cpu_recon/REPORT.md
 * Rank #4): called 259-264 times/frame across every room (~0.40 ms/frame) because the runner constructs a
 * WithObjIterator on every call.
 *
 * Hook strategy:
 * - Entry-hooks _Z16F_InstanceExistsR6RValueP9CInstanceS2_iPS_ directly instead of swapping the_functions.
 *   This accelerates BOTH registry callers (after katana.c's cloth_instance_exists / instance_exists_no_trackers
 *   wrappers pass through) AND direct symbol callers (corpse_rest.c, crt_native.c, glow_rest.c, hazard_native.c,
 *   region_native.c, wobble_rest.c) without disturbing the_functions or any native's registry checks.
 *
 * Exactness (verified against libyoyo.so disassembly of F_InstanceExists @ 0xdd172c, YYGetInt32 @ 0xec5288,
 * and WithObjIterator @ 0xd42b70..0xd43074):
 * - Preserves result->flags untouched and writes double 0.0 / 1.0 with kind = 0 (VALUE_REAL), matching F_InstanceExists.
 * - Typed VALUE_REF ((kind & 0xffffff) == 15) with high word != 0x04000001 and != 0x01000000 returns 0.0 immediately.
 * - Full 32-bit kind == 2 (VALUE_ARRAY) or kind == 5 (VALUE_UNDEFINED) returns 0.0 immediately.
 * - Converts VALUE_REAL / VALUE_BOOL (finite in int32 range) via (int32_t)d, matching YYGetInt32's __aeabi_d2lz
 *   truncation toward zero, and VALUE_INT32 / VALUE_INT64 / VALUE_REF via low 32 bits. All other kinds fall back.
 * - id >= 100000: direct hash lookup in CInstance::ms_ID2Instance; true iff found and (flags & 0x100003) == 0.
 * - 0 <= id < 100000: cached CObjectGM* lookup (populated from *g_ObjectHash at late install, fallback to hash);
 *   walks CObjectGM::m_instances (+0x44, which already includes descendant instances) until a node with NULL inst
 *   or an active instance ((flags & 0x100003) == 0). If no active instance is found in m_instances and
 *   g_InstanceChangeArray / g_InstanceActivateDeactive are both empty (count at +8 == 0), returns 0.0; otherwise
 *   falls back to the original trampoline for states 1 and 2.
 * - id == -4 (noone): returns 0.0. id == -1 (self) / id == -2 (other): checks pointer and (flags & 0x100003) == 0.
 * - id == -3 (all), id == -5 (global), id < -5, or result == args aliasing: falls back to original trampoline.
 *
 * Switches:
 * - exp_existsnative0: off (original F_InstanceExists)
 * - exp_existsverify: runs both native and original on every call and compares all 16 bytes of result (debugMode)
 * - exp_existsfault: negative control (with exp_existsverify, flips 1 in 64 handled answers)
 * - exp_existsab: in-run A/B (toggles native on/off every 2-second profiling report window; debugMode)
 */

#include <vitasdk.h>
#include <stdint.h>
#include <string.h>

#include "main.h"
#include "so_util.h"
#include "hooks.h"

extern int debugMode;

typedef struct {
	union {
		double d;
		uint32_t w[2];
	} v;
	uint32_t flags;
	uint32_t kind;
} RV;

typedef void (*exists_fn)(RV *result, void *self, void *other, int argc, RV *args);

static exists_fn orig_exists;
static void **object_hash;       // g_ObjectHash (pointer to CHashMap)
static uint32_t *id_hash;        // _ZN9CInstance14ms_ID2InstanceE (CHashMap directly)
static uint32_t *change_array;   // g_InstanceChangeArray ([2] = count)
static uint32_t *activate_array; // g_InstanceActivateDeactive ([2] = count)
static int32_t *object_number;   // g_ObjectNumber

#define OBJ_CACHE_MAX 2048
static uint8_t *obj_cache[OBJ_CACHE_MAX];
static int32_t obj_cache_limit;

static int exists_on;
static int exists_verify;
static int exists_fault;
static int exists_ab;
static int exists_ab_off;

// Per-window stats
static uint32_t stat_hits;
static uint32_t stat_fallbacks;
static uint32_t stat_obj_hits;
static uint32_t stat_inst_hits;
static uint32_t stat_special_hits;

// Session verify stats
static uint32_t verify_calls;
static uint32_t verify_mismatches;
static uint32_t verify_logged;

static inline uint32_t rd32(const void *p, unsigned off) {
	uint32_t v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}

static inline void *rdptr(const void *p, unsigned off) {
	void *v;
	memcpy(&v, (const uint8_t *)p + off, sizeof(v));
	return v;
}

static uint8_t *hash_find(const uint32_t *h, int32_t key) {
	if (!h)
		return NULL;
	const uint8_t *buckets = (const uint8_t *)(uintptr_t)rd32(h, 0);
	if (!buckets)
		return NULL;
	uint32_t mask = rd32(h, 4);
	const uint8_t *node = (const uint8_t *)rdptr(buckets, (((uint32_t)key & mask) << 3));
	while (node) {
		if ((int32_t)rd32(node, 8) == key)
			return (uint8_t *)rdptr(node, 12);
		node = (const uint8_t *)rdptr(node, 4);
	}
	return NULL;
}

static int exists_fast(const RV *arg, void *self, void *other, double *out_val) {
	uint32_t full_kind = arg->kind;
	uint32_t kind = full_kind & 0x00ffffffu;

	// Typed VALUE_REF: only 0x04000001 (instance ref) and 0x01000000 (object ref) can exist
	if (kind == 15) {
		uint32_t hi = arg->v.w[1];
		if (hi != 0x04000001u && hi != 0x01000000u) {
			stat_special_hits++;
			*out_val = 0.0;
			return 1;
		}
	}

	// Full 32-bit kind == 2 (array) or 5 (undefined) returns 0.0 immediately
	if (full_kind == 2 || full_kind == 5) {
		stat_special_hits++;
		*out_val = 0.0;
		return 1;
	}

	int32_t id;
	if (kind == 0 || kind == 13) {
		double d = arg->v.d;
		if (!(d >= -2147483648.0 && d <= 2147483647.0))
			return 0;
		id = (int32_t)d;
	} else if (kind == 7 || kind == 10 || kind == 15) {
		id = (int32_t)arg->v.w[0];
	} else {
		return 0;
	}

	if (id >= 100000) {
		stat_inst_hits++;
		uint8_t *inst = hash_find(id_hash, id);
		*out_val = (inst && (rd32(inst, 0x7c) & 0x100003u) == 0) ? 1.0 : 0.0;
		return 1;
	}

	if (id >= 0) {
		uint8_t *obj = (id < obj_cache_limit) ? obj_cache[id] : NULL;
		if (!obj) {
			const uint32_t *oh = (const uint32_t *)*object_hash;
			if (!oh)
				return 0;
			obj = hash_find(oh, id);
			if (!obj) {
				// Not in g_ObjectHash: WithObjIterator stays in state 0 with node=NULL -> 0.0
				stat_obj_hits++;
				*out_val = 0.0;
				return 1;
			}
			if (id < obj_cache_limit)
				obj_cache[id] = obj;
		}
		const uint8_t *node = (const uint8_t *)rdptr(obj, 0x44);
		while (node) {
			const uint8_t *inst = (const uint8_t *)rdptr(node, 8);
			if (!inst)
				break;
			if ((rd32(inst, 0x7c) & 0x100003u) == 0) {
				stat_obj_hits++;
				*out_val = 1.0;
				return 1;
			}
			node = (const uint8_t *)rdptr(node, 0);
		}
		if (rd32(change_array, 8) || rd32(activate_array, 8))
			return 0;
		stat_obj_hits++;
		*out_val = 0.0;
		return 1;
	}

	if (id == -4) {
		stat_special_hits++;
		*out_val = 0.0;
		return 1;
	}
	if (id == -1) {
		stat_special_hits++;
		*out_val = (self && (rd32(self, 0x7c) & 0x100003u) == 0) ? 1.0 : 0.0;
		return 1;
	}
	if (id == -2) {
		stat_special_hits++;
		*out_val = (other && (rd32(other, 0x7c) & 0x100003u) == 0) ? 1.0 : 0.0;
		return 1;
	}

	// id == -3 (all), -5 (global), or < -5: fallback to original
	return 0;
}

static void exists_native_hook(RV *result, void *self, void *other, int argc, RV *args) {
	if (exists_ab && exists_ab_off) {
		orig_exists(result, self, other, argc, args);
		return;
	}

	if (exists_verify) {
		if (!result || !args || result == args) {
			stat_fallbacks++;
			orig_exists(result, self, other, argc, args);
			return;
		}
		RV orig_res = *result;
		RV native_res = *result;
		double out_val = 0.0;
		int handled = exists_fast(args, self, other, &out_val);
		orig_exists(&orig_res, self, other, argc, args);
		if (handled) {
			stat_hits++;
			verify_calls++;
			if (exists_fault && (verify_calls & 63u) == 7u)
				out_val = (out_val == 0.0) ? 1.0 : 0.0;
			native_res.v.d = out_val;
			native_res.kind = 0;
			if (memcmp(&native_res, &orig_res, sizeof(RV)) != 0) {
				verify_mismatches++;
				if (verify_logged < 12) {
					verify_logged++;
					debugPrintf("[EXISTS] MISMATCH #%u: arg kind=0x%x w0=0x%x w1=0x%x | "
						"native=%.1f kind=0x%x vs orig=%.1f kind=0x%x\n",
						verify_mismatches, args->kind, args->v.w[0], args->v.w[1],
						native_res.v.d, native_res.kind, orig_res.v.d, orig_res.kind);
				}
			}
		} else {
			stat_fallbacks++;
		}
		*result = orig_res;
		return;
	}

	double out_val;
	if (args && result != args && exists_fast(args, self, other, &out_val)) {
		stat_hits++;
		result->v.d = out_val;
		result->kind = 0;
		return;
	}
	stat_fallbacks++;
	orig_exists(result, self, other, argc, args);
}

void exists_native_install(void) {
	if (exp_flag("existsnative0")) {
		debugPrintf("native instance_exists: off (exp_existsnative0)\n");
		return;
	}
	uintptr_t entry = so_symbol(&yoyoloader_mod, "_Z16F_InstanceExistsR6RValueP9CInstanceS2_iPS_");
	object_hash = (void **)so_symbol(&yoyoloader_mod, "g_ObjectHash");
	id_hash = (uint32_t *)so_symbol(&yoyoloader_mod, "_ZN9CInstance14ms_ID2InstanceE");
	change_array = (uint32_t *)so_symbol(&yoyoloader_mod, "g_InstanceChangeArray");
	activate_array = (uint32_t *)so_symbol(&yoyoloader_mod, "g_InstanceActivateDeactive");
	object_number = (int32_t *)so_symbol(&yoyoloader_mod, "g_ObjectNumber");

	if (!entry || !object_hash || !*object_hash || !id_hash || !change_array || !activate_array) {
		debugPrintf("native instance_exists: NOT installed (missing symbols)\n");
		return;
	}

	// Pre-populate flat object index cache from *g_ObjectHash (all static objects are loaded by late install)
	int32_t nobj = object_number ? *object_number : 0;
	if (nobj < 0)
		nobj = 0;
	if (nobj > OBJ_CACHE_MAX)
		nobj = OBJ_CACHE_MAX;
	obj_cache_limit = nobj;
	int32_t cached = 0;
	const uint32_t *oh = (const uint32_t *)*object_hash;
	for (int32_t i = 0; i < obj_cache_limit; i++) {
		obj_cache[i] = hash_find(oh, i);
		if (obj_cache[i])
			cached++;
	}

	orig_exists = (exists_fn)entry_hook(entry, exists_native_hook);
	if (!orig_exists) {
		debugPrintf("native instance_exists: NOT installed (entry_hook failed)\n");
		return;
	}

	exists_verify = debugMode && exp_flag("existsverify");
	exists_fault = exists_verify && exp_flag("existsfault");
	exists_ab = debugMode && !exists_verify && exp_flag("existsab");
	exists_on = 1;
	debugPrintf("native instance_exists: installed (cached %d/%d objects%s%s%s)\n",
		cached, obj_cache_limit,
		exists_verify ? ", verify" : "",
		exists_fault ? "+fault" : "",
		exists_ab ? ", A/B" : "");
}

void exists_native_report(int frames) {
	if (!exists_on || frames <= 0)
		return;
	float f = (float)frames;
	debugPrintf("[EXISTS] native %.1f/f (obj %.1f inst %.1f spec %.1f) fallback %.1f/f%s\n",
		stat_hits / f, stat_obj_hits / f, stat_inst_hits / f, stat_special_hits / f,
		stat_fallbacks / f,
		exists_ab ? (exists_ab_off ? " | A/B: off" : " | A/B: on") : "");
	if (exists_verify)
		debugPrintf("[EXISTS] verify: %u calls, %u mismatches (session%s)\n",
			verify_calls, verify_mismatches, exists_fault ? ", fault" : "");
	stat_hits = stat_fallbacks = stat_obj_hits = stat_inst_hits = stat_special_hits = 0;
	if (exists_ab)
		exists_ab_off = !exists_ab_off;
}
