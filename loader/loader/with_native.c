/*
 * with_native.c: exact native YYGML_NewWithIterator, YYGML_NewWithIteratorEx and YYGML_DeleteWithIterator
 * (APK 1.1.10 runner, ELF addresses below).
 *
 * Every GML `with (obj)` / `with (inst_id)` calls YYGML_NewWithIterator (+ YYGML_NewWithIteratorEx for object IDs
 * 0..99999) and YYGML_DeleteWithIterator. The runner:
 *  - hashes obj_id in g_ObjectHash on every call, even for empty objects (15-25+ empty with-loops per frame in
 *    obj_drawactors, obj_timeMaster, obj_draw_static_objects, obj_smokescreen_master);
 *  - for any non-empty object, links every active instance into a global circular scratch list (inst+0x174..0x17c),
 *    walks that list a second time to count it, calls MemoryManager::Alloc(count * 4), walks it a third time to
 *    unlink and copy pointers, and frees the block in YYGML_DeleteWithIterator via MemoryManager::Free;
 *  - for any single-instance `with (inst_id)` (id >= 100000), calls MemoryManager::Alloc(4) just to store one NULL
 *    terminator word and MemoryManager::Free on exit.
 *
 * Fast path (100% exact):
 *  - Caches obj_id -> CObjectGM* in an O(1) array (g_ObjectHash is populated once at Object_Load).
 *  - When g_InstanceChangeArray and g_InstanceActivateDeactive are both empty (the common case):
 *    - 0 active instances: returns 0 immediately without touching the global scratch list or allocator.
 *    - 1 active instance (or any `with (inst_id)` for id >= 100000): points m_pArray at a read-only static NULL
 *      sentinel (WithIteratorNext only reads m_pArray[0] == NULL and returns 0; DeleteWithIterator recognizes the
 *      sentinel and skips MemoryManager::Free). Zero heap traffic, reentrant to arbitrary depth.
 *    - 2..512 active instances: scans obj->m_pInstances once directly into a static bitmask-managed slab slot (64x64
 *      and 16x512 pointer slots) in the exact reverse-pop order YYGML_NewWithIteratorEx produces, skipping the 3-pass
 *      scratch list and MemoryManager::Alloc/Free. DeleteWithIterator returns pooled pointers to the bitmask in O(1)
 *      and delegates any non-pooled pointer to the original DeleteWithIterator.
 *  - Any non-empty pending array, special/negative selector, non-numeric RValue kind, >512 instances or full slab
 *    falls back cleanly to the runner's original functions.
 *
 * Switches (exp_*, read at boot): with0 (nothing installed); withverify (differential verify against the runner's
 * original iterator on every fast-path call); withfault (negative control for verify); withab (fast path off in every
 * other debug report window); withprof (total time spent in NewWithIterator / Ex / DeleteWithIterator). Report line:
 * [WITHNATIVE].
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <kubridge.h>
#include <psp2/kernel/processmgr.h>

#include "main.h"
#include "so_util.h"
#include "hooks.h"

#define ABI __attribute__((pcs("aapcs")))

typedef struct {
	void *saved_self;
	void *saved_other;
	void **m_pArray;
	void **m_pCur;
} SWithIterator;

typedef struct {
	union {
		double d;
		uint32_t w[2];
	} v;
	uint32_t flags, kind;
} RV;

typedef int ABI (*new_fn)(SWithIterator *iter, void **pSelf, void **pOther, const RV *rv);
typedef int ABI (*new_ex_fn)(SWithIterator *iter, void **pSelf, void **pOther, int obj_id);
typedef void ABI (*del_fn)(SWithIterator *iter, void **pSelf, void **pOther);

enum {
	A_NEW = 0xee0188,
	A_NEW_EX = 0xedfcb8,
	A_DELETE = 0xee04ec,
	OBJ_TABLE_MAX = 2048,
	SMALL_SLOTS = 64,
	SMALL_CAP = 64,
	LARGE_SLOTS = 16,
	LARGE_CAP = 512,
};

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
static inline void *rd_ptr(const void *p, size_t off) {
	void *v;
	memcpy(&v, (const uint8_t *)p + off, sizeof(v));
	return v;
}

static new_fn orig_new;
static new_ex_fn orig_new_ex;
static del_fn orig_del;
static uintptr_t addr_new, addr_new_ex, addr_del;

static void **g_object_hash;
static const uint8_t *g_id2inst;
static const uint8_t *g_change_arr;
static const uint8_t *g_act_arr;

static void *obj_table[OBJ_TABLE_MAX]; // NULL = uncached, (void *)1 = absent, else CObjectGM*
static void *const s_single_sentinel = NULL;
static void *small_pool[SMALL_SLOTS][SMALL_CAP];
static void *large_pool[LARGE_SLOTS][LARGE_CAP];
static uint64_t small_used;
static uint32_t large_used;

static int installed;
static int with_verify, with_fault, with_ab, with_prof, ab_off;
static int in_orig; // prevents orig_new's tail call to NewWithIteratorEx from re-entering our hook

static unsigned st_empty, st_single_obj, st_single_id, st_multi_small, st_multi_large, st_fallback;
static unsigned st_del_fast, st_del_orig;
static unsigned v_ok, v_bad;
static uint32_t prof_us, prof_calls;

static void **pool_alloc(int count) {
	if (count <= SMALL_CAP) {
		uint64_t free_bits = ~small_used;
		if (free_bits) {
			int idx = __builtin_ctzll(free_bits);
			small_used |= (1ULL << idx);
			st_multi_small++;
			return small_pool[idx];
		}
	}
	if (count <= LARGE_CAP) {
		uint32_t free_bits = (~large_used) & ((1u << LARGE_SLOTS) - 1u);
		if (free_bits) {
			int idx = __builtin_ctz(free_bits);
			large_used |= (1u << idx);
			st_multi_large++;
			return large_pool[idx];
		}
	}
	return NULL;
}

static int pool_free(void **arr) {
	uintptr_t p = (uintptr_t)arr;
	uintptr_t sb = (uintptr_t)small_pool;
	if (p >= sb && p < sb + sizeof(small_pool)) {
		size_t idx = (size_t)(p - sb) / sizeof(small_pool[0]);
		small_used &= ~(1ULL << idx);
		return 1;
	}
	uintptr_t lb = (uintptr_t)large_pool;
	if (p >= lb && p < lb + sizeof(large_pool)) {
		size_t idx = (size_t)(p - lb) / sizeof(large_pool[0]);
		large_used &= ~(1u << idx);
		return 1;
	}
	return 0;
}

static void *lookup_object(int obj_id) {
	if ((unsigned)obj_id < OBJ_TABLE_MAX) {
		void *cached = obj_table[obj_id];
		if (cached)
			return cached == (void *)1 ? NULL : cached;
	}
	void *map = *g_object_hash;
	if (!map)
		return NULL;
	void *buckets = rd_ptr(map, 0);
	uint32_t mask = rd_u32(map, 4);
	void *entry = rd_ptr(buckets, (size_t)((uint32_t)obj_id & mask) * 8u);
	void *found = NULL;
	while (entry) {
		if (rd_i32(entry, 8) == obj_id) {
			found = rd_ptr(entry, 12);
			break;
		}
		entry = rd_ptr(entry, 4);
	}
	if ((unsigned)obj_id < OBJ_TABLE_MAX)
		obj_table[obj_id] = found ? found : (void *)1;
	return found;
}

static void *lookup_instance(int inst_id) {
	void *buckets = rd_ptr(g_id2inst, 0);
	uint32_t mask = rd_u32(g_id2inst, 4);
	void *entry = rd_ptr(buckets, (size_t)((uint32_t)inst_id & mask) * 8u);
	while (entry) {
		if (rd_i32(entry, 8) == inst_id)
			return rd_ptr(entry, 12);
		entry = rd_ptr(entry, 4);
	}
	return NULL;
}

// Returns >= 0 if handled natively, -1 to fall back to runner.
static int fast_new_ex(SWithIterator *iter, void **pSelf, void **pOther, int obj_id) {
	if (rd_i32(g_change_arr, 8) > 0 || rd_i32(g_act_arr, 8) > 0)
		return -1;
	void *obj = lookup_object(obj_id);
	if (!obj) {
		st_empty++;
		return 0;
	}
	void *node = rd_ptr(obj, 0x44); // CObjectGM::m_pInstances
	if (!node) {
		st_empty++;
		return 0;
	}
	void *tmp[LARGE_CAP];
	int count = 0;
	while (node) {
		void *inst = rd_ptr(node, 8);
		if (!inst)
			break;
		node = rd_ptr(node, 0);
		if ((rd_u32(inst, 0x7c) & 0x100007u) == 4u) {
			if (count == LARGE_CAP)
				return -1;
			tmp[count++] = inst;
		}
	}
	if (count == 0) {
		st_empty++;
		return 0;
	}
	if (count == 1) {
		st_single_obj++;
		iter->m_pArray = (void **)&s_single_sentinel;
		iter->m_pCur = (void **)&s_single_sentinel + 1;
		*pOther = iter->saved_self;
		*pSelf = tmp[0];
		return 1;
	}
	void **arr = pool_alloc(count);
	if (!arr)
		return -1;
	arr[0] = NULL;
	memcpy(&arr[1], tmp, (size_t)(count - 1) * sizeof(void *));
	iter->m_pArray = arr;
	iter->m_pCur = arr + count;
	*pOther = iter->saved_self;
	*pSelf = tmp[count - 1];
	return count;
}

static void check_verify(const char *tag, int id, int nat_rc, const SWithIterator *nat_it, void *nat_self,
	void *nat_other, int orig_rc, const SWithIterator *orig_it, void *orig_self, void *orig_other) {
	int ok = (nat_rc == orig_rc) && (nat_self == orig_self) && (nat_other == orig_other) &&
		(nat_it->saved_self == orig_it->saved_self) && (nat_it->saved_other == orig_it->saved_other);
	if (ok && orig_rc > 0) {
		ptrdiff_t nat_off = nat_it->m_pCur - nat_it->m_pArray;
		ptrdiff_t orig_off = orig_it->m_pCur - orig_it->m_pArray;
		if (nat_off != orig_off || !nat_it->m_pArray || !orig_it->m_pArray)
			ok = 0;
		else if (memcmp(nat_it->m_pArray, orig_it->m_pArray, (size_t)orig_rc * sizeof(void *)) != 0)
			ok = 0;
	} else if (ok && orig_rc <= 0) {
		if ((nat_it->m_pArray != NULL) != (orig_it->m_pArray != NULL) ||
			(nat_it->m_pCur != NULL) != (orig_it->m_pCur != NULL))
			ok = 0;
	}
	if (ok) {
		v_ok++;
	} else {
		if (v_bad < 8)
			debugPrintf("[WITHNATIVE] MISMATCH %s id=%d rc=%d/%d self=%p/%p other=%p/%p\n",
				tag, id, nat_rc, orig_rc, nat_self, orig_self, nat_other, orig_other);
		v_bad++;
	}
}

static void release_temp_iter(SWithIterator *it) {
	if (it->m_pArray && it->m_pArray != (void **)&s_single_sentinel)
		pool_free(it->m_pArray);
	it->m_pArray = NULL;
}

static int ABI with_new_ex(SWithIterator *iter, void **pSelf, void **pOther, int obj_id) {
	if (in_orig || ab_off)
		return orig_new_ex(iter, pSelf, pOther, obj_id);
	uint32_t t0 = with_prof ? sceKernelGetProcessTimeLow() : 0;
	if (with_verify) {
		SWithIterator nat_it = *iter;
		void *nat_self = *pSelf, *nat_other = *pOther;
		int nat_rc = fast_new_ex(&nat_it, &nat_self, &nat_other, obj_id);
		if (nat_rc >= 0) {
			if (with_fault && nat_rc > 0)
				nat_rc--;
			in_orig++;
			int orig_rc = orig_new_ex(iter, pSelf, pOther, obj_id);
			in_orig--;
			check_verify("ex", obj_id, nat_rc, &nat_it, nat_self, nat_other, orig_rc, iter, *pSelf, *pOther);
			release_temp_iter(&nat_it);
			return orig_rc;
		}
		st_fallback++;
		in_orig++;
		int orig_rc = orig_new_ex(iter, pSelf, pOther, obj_id);
		in_orig--;
		return orig_rc;
	}
	int rc = fast_new_ex(iter, pSelf, pOther, obj_id);
	if (rc < 0) {
		st_fallback++;
		in_orig++;
		rc = orig_new_ex(iter, pSelf, pOther, obj_id);
		in_orig--;
	}
	if (with_prof) {
		prof_us += sceKernelGetProcessTimeLow() - t0;
		prof_calls++;
	}
	return rc;
}

static int fast_new(SWithIterator *iter, void **pSelf, void **pOther, const RV *rv, int *out_id) {
	uint32_t kind = rv->kind & 0xffffffu;
	int id;
	if (kind == 15u || kind == 7u || kind == 10u) {
		id = (int32_t)rv->v.w[0];
	} else if (kind == 0u) {
		double d = rv->v.d;
		if (!(d >= 0.0 && d < 2147483647.0))
			return -1;
		id = (int32_t)d;
	} else {
		return -1;
	}
	if (id < 0)
		return -1;
	*out_id = id;
	iter->saved_self = *pSelf;
	iter->saved_other = *pOther;
	iter->m_pArray = NULL;
	iter->m_pCur = NULL;
	if (id <= 99999)
		return fast_new_ex(iter, pSelf, pOther, id);
	void *inst = lookup_instance(id);
	if (!inst || (rd_u32(inst, 0x7c) & 0x100007u) != 4u) {
		st_empty++;
		return 0;
	}
	st_single_id++;
	iter->m_pArray = (void **)&s_single_sentinel;
	iter->m_pCur = (void **)&s_single_sentinel + 1;
	*pOther = iter->saved_self;
	*pSelf = inst;
	return 1;
}

static int ABI with_new(SWithIterator *iter, void **pSelf, void **pOther, const RV *rv) {
	if (ab_off) {
		in_orig++;
		int rc = orig_new(iter, pSelf, pOther, rv);
		in_orig--;
		return rc;
	}
	uint32_t t0 = with_prof ? sceKernelGetProcessTimeLow() : 0;
	if (with_verify) {
		SWithIterator nat_it = *iter;
		void *nat_self = *pSelf, *nat_other = *pOther;
		int id = -1;
		int nat_rc = fast_new(&nat_it, &nat_self, &nat_other, rv, &id);
		if (nat_rc >= 0) {
			if (with_fault && nat_rc > 0)
				nat_rc--;
			in_orig++;
			int orig_rc = orig_new(iter, pSelf, pOther, rv);
			in_orig--;
			check_verify("rv", id, nat_rc, &nat_it, nat_self, nat_other, orig_rc, iter, *pSelf, *pOther);
			release_temp_iter(&nat_it);
			return orig_rc;
		}
		st_fallback++;
		in_orig++;
		int orig_rc = orig_new(iter, pSelf, pOther, rv);
		in_orig--;
		return orig_rc;
	}
	int id = -1;
	int rc = fast_new(iter, pSelf, pOther, rv, &id);
	if (rc < 0) {
		st_fallback++;
		in_orig++;
		rc = orig_new(iter, pSelf, pOther, rv);
		in_orig--;
	}
	if (with_prof) {
		prof_us += sceKernelGetProcessTimeLow() - t0;
		prof_calls++;
	}
	return rc;
}

static void ABI with_delete(SWithIterator *iter, void **pSelf, void **pOther) {
	uint32_t t0 = with_prof ? sceKernelGetProcessTimeLow() : 0;
	void **arr = iter->m_pArray;
	if (arr) {
		if (arr == (void **)&s_single_sentinel) {
			iter->m_pArray = NULL;
			st_del_fast++;
		} else if (pool_free(arr)) {
			iter->m_pArray = NULL;
			st_del_fast++;
		} else {
			st_del_orig++;
			orig_del(iter, pSelf, pOther);
			if (with_prof) {
				prof_us += sceKernelGetProcessTimeLow() - t0;
				prof_calls++;
			}
			return;
		}
	} else {
		st_del_fast++;
	}
	*pSelf = iter->saved_self;
	*pOther = iter->saved_other;
	if (with_prof) {
		prof_us += sceKernelGetProcessTimeLow() - t0;
		prof_calls++;
	}
}

int with_native_known_hook(uintptr_t addr, uint32_t w0, uint32_t w1) {
	if (!installed || w0 != 0xe51ff004u)
		return 0;
	if (addr == addr_new && w1 == (uint32_t)(uintptr_t)with_new)
		return 1;
	if (addr == addr_new_ex && w1 == (uint32_t)(uintptr_t)with_new_ex)
		return 1;
	if (addr == addr_del && w1 == (uint32_t)(uintptr_t)with_delete)
		return 1;
	return 0;
}

void with_native_install(void) {
	if (installed || exp_flag("with0"))
		return;
	uintptr_t a_new = so_symbol(&yoyoloader_mod,
		"_Z21YYGML_NewWithIteratorP13SWithIteratorPP12YYObjectBaseS3_RK8YYRValue");
	uintptr_t a_new_ex = so_symbol(&yoyoloader_mod,
		"_Z23YYGML_NewWithIteratorExP13SWithIteratorPP12YYObjectBaseS3_i");
	uintptr_t a_del = so_symbol(&yoyoloader_mod,
		"_Z24YYGML_DeleteWithIteratorP13SWithIteratorPP12YYObjectBaseS3_");
	if (!a_new || !a_new_ex || !a_del)
		return;
	uintptr_t bias = a_new - A_NEW;
	if (a_new_ex != bias + A_NEW_EX || a_del != bias + A_DELETE)
		return;
	// Verify entry words (also detects if fog_skip's exp_fogskipverify already hooked NewWithIterator).
	if (rd_u32((void *)a_new, 0) != 0xe92d4bf0u || rd_u32((void *)a_new, 4) != 0xe28db018u ||
		rd_u32((void *)a_new_ex, 0) != 0xe92d4ff0u || rd_u32((void *)a_new_ex, 4) != 0xe28db01cu ||
		rd_u32((void *)a_del, 0) != 0xe92d48f0u || rd_u32((void *)a_del, 4) != 0xe28db010u) {
		debugPrintf("native with iterator: skipped (entry modified)\n");
		return;
	}
	// Verify key structure words of DeleteWithIterator and NewWithIteratorEx (literal-safe check).
	if (rd_u32((void *)(a_del + 0x0c), 0) != 0xe5900008u || // ldr r0, [r0, #8]
		rd_u32((void *)(a_del + 0x2c), 0) != 0xe5857008u || // str r7, [r5, #8]
		rd_u32((void *)(a_new_ex + 0xa0), 0) != 0xe5992044u || // ldr r2, [r9, #0x44]
		rd_u32((void *)(a_new_ex + 0x17c), 0) != 0xe5995064u) {
		debugPrintf("native with iterator: NOT installed (code mismatch)\n");
		return;
	}
	g_object_hash = (void **)so_symbol(&yoyoloader_mod, "g_ObjectHash");
	g_id2inst = (const uint8_t *)so_symbol(&yoyoloader_mod, "_ZN9CInstance14ms_ID2InstanceE");
	g_change_arr = (const uint8_t *)so_symbol(&yoyoloader_mod, "g_InstanceChangeArray");
	g_act_arr = (const uint8_t *)so_symbol(&yoyoloader_mod, "g_InstanceActivateDeactive");
	if (!g_object_hash || !g_id2inst || !g_change_arr || !g_act_arr) {
		debugPrintf("native with iterator: NOT installed (missing symbols)\n");
		return;
	}

	orig_del = (del_fn)entry_hook(a_del, with_delete);
	if (!orig_del)
		return;
	orig_new_ex = (new_ex_fn)entry_hook(a_new_ex, with_new_ex);
	orig_new = (new_fn)entry_hook(a_new, with_new);
	if (!orig_new_ex || !orig_new) {
		debugPrintf("native with iterator: partial hook failure\n");
		return;
	}
	addr_new = a_new;
	addr_new_ex = a_new_ex;
	addr_del = a_del;
	if (debugMode) {
		with_verify = exp_flag("withverify");
		with_fault = exp_flag("withfault");
		with_ab = exp_flag("withab");
		with_prof = exp_flag("withprof");
	}
	installed = 1;
	debugPrintf("native with iterator: installed%s%s%s\n",
		with_verify ? " [verify]" : "", with_fault ? " [FAULT]" : "", with_ab ? " [ab]" : "");
}

void with_native_report(int frames) {
	if (!installed || !frames)
		return;
	if (with_verify || with_ab || with_prof) {
		float f = (float)frames;
		if (with_verify)
			debugPrintf("[WITHNATIVE] /f: empty %.1f single_obj %.1f single_id %.1f small %.1f large %.1f fb %.1f"
				" | del fast %.1f orig %.1f%s | verify ok %u mismatch %u\n",
				st_empty / f, st_single_obj / f, st_single_id / f, st_multi_small / f, st_multi_large / f, st_fallback / f,
				st_del_fast / f, st_del_orig / f,
				with_ab ? (ab_off ? " | A/B off" : " | A/B on") : "",
				v_ok, v_bad);
		else
			debugPrintf("[WITHNATIVE] /f: empty %.1f single_obj %.1f single_id %.1f small %.1f large %.1f fb %.1f"
				" | del fast %.1f orig %.1f%s\n",
				st_empty / f, st_single_obj / f, st_single_id / f, st_multi_small / f, st_multi_large / f, st_fallback / f,
				st_del_fast / f, st_del_orig / f,
				with_ab ? (ab_off ? " | A/B off" : " | A/B on") : "");
		if (with_prof)
			debugPrintf("[WITHNATIVE] prof: %.3fms/f (%.1f calls/f)\n", (prof_us / 1000.0f) / f, prof_calls / f);
	}
	st_empty = st_single_obj = st_single_id = st_multi_small = st_multi_large = st_fallback = 0;
	st_del_fast = st_del_orig = 0;
	prof_us = prof_calls = 0;
	if (with_ab)
		ab_off = !ab_off;
}
