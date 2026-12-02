/*
 * spritedraw_native.c: exact fast path for CSprite::Draw (APK 1.1.10 at 0xd615b0, 1200 bytes).
 *
 * Every draw_sprite_ext / draw_sprite / draw_self call enters CSprite::Draw. Even when the
 * world matrix is identity (nearly every 2D sprite in Katana Zero), the runner's CSprite::Draw
 * calls floorf@LIBC, __aeabi_idivmod, Graphics::GetMatrix (64B copy), Graphics::GetViewFrustum,
 * 3x vsqrt.f32 + 2x fmaxf@LIBC, a full 4x4 matrix-vector transform, and yyFrustum::IntersectsSphere
 * before calling GR_Texture_Draw.
 *
 * This exact fast path (compiled with -ffp-contract=off in exact_sources.cmake) admits ordinary
 * bitmap sprites when g_bProfile == 0, non-nine-slice, m_ppTPE != NULL, world matrix is exact
 * identity (1.0f on diagonal, +0.0f off-diagonal), and finite coordinates/scales:
 *   - skips floorf + integer division when count == 1 or 0 <= subimg < count;
 *   - skips GetMatrix, 3x vsqrt.f32, 2x fmaxf, and 4x4 transform under identity world matrix;
 *   - reads Graphics::m_ViewFrustum directly when !Graphics::m_ViewFrustumDirty (calling
 *     Graphics::GetViewFrustum only when dirty) and inlines yyFrustum::IntersectsSphere in the
 *     exact same float operation order ((y*p1 + x*p0) + z*p2) + p3 < -r;
 *   - skips the rot*pi/180 vdiv.f32 when rot == 0.0f;
 *   - calls GR_Texture_Draw directly (preserving Graphics::AllocVerts return address for
 *     virtual_capture.c).
 *
 * Anything outside the fast path (SWF/skeleton/nine-slice, non-identity world matrix, profiler on,
 * negative/huge/NaN subimg when count > 1, NULL tpe, or GR_Texture_Draw returning 0) falls back to
 * the original CSprite::Draw.
 *
 * exp_spritedraw0: disable fast path.
 * exp_spritedrawverify: compare fast-path decision and all 10 GR_Texture_Draw arguments bit-for-bit
 *   against the original CSprite::Draw (drawing once via original).
 * exp_spritedrawfault: negative control (under verify, perturbs rot_rad / cull decision).
 * exp_spritedrawab: toggle fast path on/off every report window (debug mode).
 * exp_spritedrawprof: report time spent in CSprite::Draw per frame.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <math.h>
#include <psp2/kernel/processmgr.h>
#include "main.h"
#include "so_util.h"

#define ABI __attribute__((pcs("aapcs")))

extern int debugMode;
extern int exp_flag(const char *name);
extern void *entry_hook(uintptr_t entry, void *replacement);
extern int virtual_capture_in_target(void);

typedef void ABI (*sprite_draw_fn)(void *self, float subimg, float x, float y,
                                   float xscale, float yscale, float rot, uint32_t col, float alpha);
typedef int ABI (*gr_tex_draw_fn)(void *tpe, float ox, float oy, float x, float y,
                                  float xscale, float yscale, float rot_rad, uint32_t col, float alpha);
typedef const float *ABI (*get_frustum_fn)(void);

static sprite_draw_fn orig_sprite_draw;
static gr_tex_draw_fn fn_gr_tex_draw;
static gr_tex_draw_fn orig_gr_tex_draw;
static get_frustum_fn fn_get_frustum;

static const uint8_t *g_profile;
static const uint8_t *g_ignore_cull;
static const float *g_gr_depth;
static const uint32_t *g_world_mat_u32;
static const uint8_t *g_frustum_dirty;
static const float *const *g_view_frustum;

static int installed, verify_on, fault_on, ab_on, ab_off, prof_on;
static unsigned sd_nat, sd_cull, sd_fb;
static unsigned sd_v_ok, sd_v_mis, sd_v_skip;
static uint32_t sd_us;

typedef struct {
	void *tpe;
	float ox, oy, x, y, xscale, yscale, rot_rad;
	uint32_t col;
	float alpha;
} DrawArgs;

/* Recorder state used only under exp_spritedrawverify (single-threaded game loop). */
static int rec_active, rec_called;
static DrawArgs rec_args;

static int ABI record_gr_tex_draw(void *tpe, float ox, float oy, float x, float y,
                                  float xscale, float yscale, float rot_rad, uint32_t col, float alpha) {
	if (rec_active) {
		rec_called++;
		rec_args.tpe = tpe;
		rec_args.ox = ox;
		rec_args.oy = oy;
		rec_args.x = x;
		rec_args.y = y;
		rec_args.xscale = xscale;
		rec_args.yscale = yscale;
		rec_args.rot_rad = rot_rad;
		rec_args.col = col;
		rec_args.alpha = alpha;
	}
	return orig_gr_tex_draw(tpe, ox, oy, x, y, xscale, yscale, rot_rad, col, alpha);
}

static inline uint32_t f32_bits(float v) {
	uint32_t b;
	memcpy(&b, &v, 4);
	return b;
}

static inline int world_is_identity(void) {
	const uint32_t *w = g_world_mat_u32;
	uint32_t diff =
		(w[0] ^ 0x3f800000u) | w[1] | w[2] | w[3] |
		w[4] | (w[5] ^ 0x3f800000u) | w[6] | w[7] |
		w[8] | w[9] | (w[10] ^ 0x3f800000u) | w[11] |
		w[12] | w[13] | w[14] | (w[15] ^ 0x3f800000u);
	return diff == 0u;
}

/* Returns -1 = fallback to original, 0 = early return (empty/culled), 1 = draw with *out. */
static int sprite_draw_compute(void *self, float subimg, float x, float y,
                               float xscale, float yscale, float rot, uint32_t col, float alpha,
                               DrawArgs *out) {
	if (!self || *g_profile)
		return -1;
	const uint8_t *sp = (const uint8_t *)self;
	int count;
	memcpy(&count, sp + 0x58, 4);
	if (count < 1)
		return 0;
	if (subimg < 0.0f) {
		uint32_t seq;
		memcpy(&seq, sp + 0x34, 4);
		if (seq != 0)
			return 0;
	}
	uint32_t type;
	memcpy(&type, sp + 0x84, 4);
	if (type != 0)
		return -1;
	const uint8_t *ns;
	memcpy(&ns, sp + 0x38, 4);
	if (ns && ns[0x6c] != 0)
		return -1;
	void *const *tpe_arr;
	memcpy(&tpe_arr, sp + 0x1c, 4);
	if (!tpe_arr)
		return -1;

	int idx;
	if (count == 1) {
		idx = 0;
	} else if (subimg >= 0.0f && subimg < 16777216.0f) {
		idx = (int)subimg;
		if (idx >= count)
			idx %= count;
	} else {
		return -1;
	}

	if (!*g_ignore_cull) {
		if (virtual_capture_in_target() || !world_is_identity())
			return -1;
		float z = *g_gr_depth;
		if (!isfinite(x) || !isfinite(y) || !isfinite(z) || !isfinite(xscale) || !isfinite(yscale))
			return -1;
		const float *frustum = *g_frustum_dirty ? fn_get_frustum() : *g_view_frustum;
		if (!frustum)
			return -1;

		int rad_i;
		memcpy(&rad_i, sp + 0x6c, 4);
		float r0 = (float)rad_i;
		float rx = fabsf(r0 * xscale);
		float ry = fabsf(r0 * yscale);
		float r = (rx > ry) ? rx : ry;

		/* Identity world transform adds m[12..14] (+0.0f) last; match -0.0f -> +0.0f. */
		float px = x + 0.0f;
		float py = y + 0.0f;
		float pz = z + 0.0f;
		float neg_r = -r;
		for (int i = 0; i < 6; i++) {
			const float *p = frustum + i * 4;
			float d = ((py * p[1] + px * p[0]) + pz * p[2]) + p[3];
			if (d < neg_r)
				return 0;
		}
	}

	void *tpe = tpe_arr[idx];
	if (!tpe)
		return -1;

	int ox_i, oy_i;
	memcpy(&ox_i, sp + 0x64, 4);
	memcpy(&oy_i, sp + 0x68, 4);
	out->tpe = tpe;
	out->ox = (float)ox_i;
	out->oy = (float)oy_i;
	out->x = x;
	out->y = y;
	out->xscale = xscale;
	out->yscale = yscale;
	out->rot_rad = (rot == 0.0f) ? rot : (rot * 3.1415927410125732421875f) / 180.0f;
	out->col = col;
	out->alpha = alpha;
	return 1;
}

static int args_equal(const DrawArgs *a, const DrawArgs *b) {
	return a->tpe == b->tpe &&
	       f32_bits(a->ox) == f32_bits(b->ox) &&
	       f32_bits(a->oy) == f32_bits(b->oy) &&
	       f32_bits(a->x) == f32_bits(b->x) &&
	       f32_bits(a->y) == f32_bits(b->y) &&
	       f32_bits(a->xscale) == f32_bits(b->xscale) &&
	       f32_bits(a->yscale) == f32_bits(b->yscale) &&
	       f32_bits(a->rot_rad) == f32_bits(b->rot_rad) &&
	       a->col == b->col &&
	       f32_bits(a->alpha) == f32_bits(b->alpha);
}

static void ABI sprite_draw_hook(void *self, float subimg, float x, float y,
                                 float xscale, float yscale, float rot, uint32_t col, float alpha) {
	if (ab_off) {
		orig_sprite_draw(self, subimg, x, y, xscale, yscale, rot, col, alpha);
		return;
	}
	uint32_t t0 = prof_on ? sceKernelGetProcessTimeLow() : 0;
	DrawArgs a;
	if (verify_on) {
		int rc = sprite_draw_compute(self, subimg, x, y, xscale, yscale, rot, col, alpha, &a);
		if (rc < 0) {
			sd_v_skip++;
			orig_sprite_draw(self, subimg, x, y, xscale, yscale, rot, col, alpha);
			if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
			return;
		}
		if (fault_on) {
			if (rc == 1)
				a.rot_rad += 0.001f;
			else
				rc = 1;
		}
		rec_called = 0;
		rec_active = 1;
		orig_sprite_draw(self, subimg, x, y, xscale, yscale, rot, col, alpha);
		rec_active = 0;
		int match = (rc == 0) ? (rec_called == 0) : (rec_called == 1 && args_equal(&a, &rec_args));
		if (match) {
			sd_v_ok++;
		} else {
			sd_v_mis++;
			if (sd_v_mis <= 8)
				debugPrintf("[SPRITEDRAW] MISMATCH rc=%d rec=%d tpe=%p/%p rot=%08x/%08x\n",
					rc, rec_called, a.tpe, rec_args.tpe, f32_bits(a.rot_rad), f32_bits(rec_args.rot_rad));
		}
		if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
		return;
	}

	int rc = sprite_draw_compute(self, subimg, x, y, xscale, yscale, rot, col, alpha, &a);
	if (rc == 1) {
		sd_nat++;
		if (!fn_gr_tex_draw(a.tpe, a.ox, a.oy, a.x, a.y, a.xscale, a.yscale, a.rot_rad, a.col, a.alpha))
			orig_sprite_draw(self, subimg, x, y, xscale, yscale, rot, col, alpha);
	} else if (rc == 0) {
		sd_cull++;
	} else {
		sd_fb++;
		orig_sprite_draw(self, subimg, x, y, xscale, yscale, rot, col, alpha);
	}
	if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
}

void spritedraw_native_install(void) {
	if (installed || exp_flag("spritedraw0"))
		return;
	uintptr_t cs_draw = (uintptr_t)so_symbol(&yoyoloader_mod, "_ZN7CSprite4DrawEffffffjf");
	uintptr_t tex_draw = (uintptr_t)so_symbol(&yoyoloader_mod, "_Z15GR_Texture_DrawP12YYTPageEntryfffffffjf");
	uintptr_t get_frustum = (uintptr_t)so_symbol(&yoyoloader_mod, "_ZN8Graphics14GetViewFrustumEv");
	g_profile = (const uint8_t *)so_symbol(&yoyoloader_mod, "g_bProfile");
	g_ignore_cull = (const uint8_t *)so_symbol(&yoyoloader_mod, "_ZN7CSprite13ms_ignoreCullE");
	g_gr_depth = (const float *)so_symbol(&yoyoloader_mod, "GR_Depth");
	const float *matrices = (const float *)so_symbol(&yoyoloader_mod, "m_CurrentMatrix");
	g_frustum_dirty = (const uint8_t *)so_symbol(&yoyoloader_mod, "_ZN8Graphics18m_ViewFrustumDirtyE");
	g_view_frustum = (const float *const *)so_symbol(&yoyoloader_mod, "_ZN8Graphics13m_ViewFrustumE");
	if (!cs_draw || !tex_draw || !get_frustum || !g_profile || !g_ignore_cull ||
	    !g_gr_depth || !matrices || !g_frustum_dirty || !g_view_frustum) {
		debugPrintf("native CSprite::Draw: NOT installed (missing symbols)\n");
		return;
	}
	uint32_t w0, w1;
	memcpy(&w0, (const void *)cs_draw, 4);
	memcpy(&w1, (const void *)(cs_draw + 4), 4);
	if ((cs_draw & 3) || w0 != 0xe92d4ff0 || w1 != 0xe28db01c ||
	    tex_draw - cs_draw != 0xeb03e8 - 0xd615b0 ||
	    get_frustum - cs_draw != 0xe9afb0 - 0xd615b0) {
		debugPrintf("native CSprite::Draw: NOT installed (fingerprint mismatch)\n");
		return;
	}
	g_world_mat_u32 = (const uint32_t *)(matrices + 32);
	fn_gr_tex_draw = (gr_tex_draw_fn)tex_draw;
	fn_get_frustum = (get_frustum_fn)get_frustum;
	verify_on = exp_flag("spritedrawverify");
	fault_on = verify_on && exp_flag("spritedrawfault");
	ab_on = debugMode && exp_flag("spritedrawab");
	prof_on = debugMode && exp_flag("spritedrawprof");

	if (verify_on) {
		orig_gr_tex_draw = (gr_tex_draw_fn)entry_hook(tex_draw, (void *)record_gr_tex_draw);
		if (!orig_gr_tex_draw) {
			debugPrintf("native CSprite::Draw: verify failed to hook GR_Texture_Draw\n");
			return;
		}
	}
	orig_sprite_draw = (sprite_draw_fn)entry_hook(cs_draw, (void *)sprite_draw_hook);
	if (!orig_sprite_draw) {
		debugPrintf("native CSprite::Draw: NOT installed (hook failed)\n");
		return;
	}
	installed = 1;
	debugPrintf("native CSprite::Draw: installed%s%s\n",
		verify_on ? " (verify)" : "", fault_on ? " (fault)" : "");
}

void spritedraw_native_report(int frames) {
	if (!installed || frames <= 0)
		return;
	float f = (float)frames;
	if (verify_on)
		debugPrintf("[SPRITEDRAW] verify: ok %u mismatch %u skip %u (session)\n", sd_v_ok, sd_v_mis, sd_v_skip);
	if (sd_nat || sd_cull || sd_fb || prof_on) {
		debugPrintf("[SPRITEDRAW] /f: nat %.1f cull %.1f fb %.1f%s%s",
			sd_nat / f, sd_cull / f, sd_fb / f,
			ab_on ? (ab_off ? " | A/B: off" : " | A/B: on") : "",
			prof_on ? "" : "\n");
		if (prof_on)
			debugPrintf(" | %.3f ms/f\n", sd_us / 1000.0f / f);
	}
	sd_nat = sd_cull = sd_fb = 0;
	sd_us = 0;
	if (ab_on)
		ab_off = !ab_off;
}
