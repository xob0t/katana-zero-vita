/*
 * spritedraw_native.c: exact identity-world-matrix fast paths for the four hot CSprite::Draw*
 * entry points (APK 1.1.10):
 *   - CSprite::Draw(float, float, float, float, float, float, uint32_t, float)  0xd615b0 (1188 B)
 *   - CSprite::Draw(CInstance *)                                                0xd6396c (1200 B)
 *   - CSprite::DrawSimple(float, float, float)                                  0xd63f60 (1080 B)
 *   - CSprite::DrawSimple(CInstance *)                                          0xd64398 (1164 B)
 *
 * Every draw_sprite_ext / draw_sprite / draw_self / default-draw layer instance enters one of
 * these four functions. Even when MATRIX_WORLD is identity (nearly every 2D sprite in Katana
 * Zero), each runner function calls floorf/fmodf, __aeabi_idivmod, Graphics::GetMatrix (64B copy),
 * Graphics::GetViewFrustum, 3x vsqrt.f32 + 2x fmaxf@LIBC, a full 4x4 matrix-vector transform, and
 * yyFrustum::IntersectsSphere before calling GR_Texture_Draw / GR_Texture_Draw_Simple.
 *
 * This exact fast path (compiled with -ffp-contract=off in exact_sources.cmake) admits ordinary
 * bitmap sprites when g_bProfile == 0, non-nine-slice, m_ppTPE != NULL, world matrix is exact
 * identity (1.0f on diagonal, +0.0f off-diagonal), virtual_capture_in_target() == 0 (when culling
 * is enabled), and finite coordinates/scales:
 *   - skips floorf + integer division when count == 1 or 0 <= subimg < count;
 *   - inlines CInstance::GetImageIndex for plain non-skeleton instances (+0x50 == 1, +0x70 == NULL);
 *   - skips GetMatrix, 3x vsqrt.f32, 2x fmaxf, and 4x4 transform under identity world matrix;
 *   - reads Graphics::m_ViewFrustum directly when !Graphics::m_ViewFrustumDirty (calling
 *     Graphics::GetViewFrustum only when dirty) and inlines yyFrustum::IntersectsSphere in the
 *     exact same float operation order ((y*p1 + x*p0) + z*p2) + p3 < -r;
 *   - skips the rot*pi/180 vdiv.f32 when rot == 0.0f;
 *   - calls GR_Texture_Draw / GR_Texture_Draw_Simple directly (preserving Graphics::AllocVerts
 *     return address inside GR_Texture_Draw* for virtual_capture.c).
 *
 * Anything outside the fast path falls back to the original CSprite::Draw* function.
 *
 * exp_spritedraw0: disable fast paths.
 * exp_spritedrawverify: compare fast-path decision and all GR_Texture_Draw / GR_Texture_Draw_Simple
 *   arguments bit-for-bit against the originals (drawing once via original).
 * exp_spritedrawfault: negative control (under verify, perturbs output / cull decision).
 * exp_spritedrawab: toggle fast paths on/off every report window (debug mode).
 * exp_spritedrawprof: report time spent in CSprite::Draw* per frame.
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
typedef void ABI (*sprite_draw_inst_fn)(void *self, void *inst);
typedef void ABI (*sprite_draw_simple_fn)(void *self, float subimg, float x, float y);
typedef int ABI (*gr_tex_draw_fn)(void *tpe, float ox, float oy, float x, float y,
                                  float xscale, float yscale, float rot_rad, uint32_t col, float alpha);
typedef int ABI (*gr_tex_simple_fn)(void *tpe, float dx, float dy);
typedef const float *ABI (*get_frustum_fn)(void);

static sprite_draw_fn orig_sprite_draw;
static sprite_draw_inst_fn orig_sprite_draw_inst;
static sprite_draw_simple_fn orig_sprite_draw_simple;
static sprite_draw_inst_fn orig_sprite_draw_simple_inst;
static gr_tex_draw_fn fn_gr_tex_draw, orig_gr_tex_draw;
static gr_tex_simple_fn fn_gr_tex_simple, orig_gr_tex_simple;
static get_frustum_fn fn_get_frustum;

static const uint8_t *g_profile;
static const uint8_t *g_ignore_cull;
static const float *g_gr_depth;
static const uint32_t *g_world_mat_u32;
static const uint8_t *g_frustum_dirty;
static const float *const *g_view_frustum;
static void **g_dbg_csol;
static uintptr_t addr_cs_draw;

static void log_draw_error(void *self) {
	if (!g_dbg_csol || !*g_dbg_csol)
		return;
	void *csol = *g_dbg_csol;
	const char *name;
	memcpy(&name, (const uint8_t *)self + 0x28, 4);
	typedef void ABI (*csol_printf_fn)(void *, const char *, const char *);
	void *const *vt = *(void *const *const *)csol;
	((csol_printf_fn)vt[3])(csol, "Error attempting to draw sprite %s\n", name);
}

static int installed, verify_on, fault_on, ab_on, ab_off, prof_on;
static unsigned sd_nat, sd_cull, sd_fb;
static unsigned sd_inst_nat, sd_inst_cull, sd_inst_fb;
static unsigned sd_simp_nat, sd_simp_cull, sd_simp_fb;
static unsigned sd_v_ok, sd_v_mis, sd_v_skip;
static uint32_t sd_us;

typedef struct {
	void *tpe;
	float ox, oy, x, y, xscale, yscale, rot_rad;
	uint32_t col;
	float alpha;
} DrawArgs;

typedef struct {
	void *tpe;
	float dx, dy;
} SimpleArgs;

/* Recorder state used only under exp_spritedrawverify (single-threaded game loop). */
static int rec_active, rec_called, rec_simple_called;
static DrawArgs rec_args;
static SimpleArgs rec_simple_args;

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

static int ABI record_gr_tex_simple(void *tpe, float dx, float dy) {
	if (rec_active) {
		rec_simple_called++;
		rec_simple_args.tpe = tpe;
		rec_simple_args.dx = dx;
		rec_simple_args.dy = dy;
	}
	return orig_gr_tex_simple(tpe, dx, dy);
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

/* Returns -1 = fallback, 0 = culled, 1 = visible (or culling disabled). */
static inline int check_frustum_identity(float x, float y, float r) {
	if (*g_ignore_cull)
		return 1;
	if (virtual_capture_in_target() || !world_is_identity())
		return -1;
	float z = *g_gr_depth;
	if (!isfinite(x) || !isfinite(y) || !isfinite(z))
		return -1;
	const float *frustum = *g_frustum_dirty ? fn_get_frustum() : *g_view_frustum;
	if (!frustum)
		return -1;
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
	return 1;
}

static inline int wrap_subimg_fast(float subimg, int count) {
	if (count == 1)
		return 0;
	if (subimg >= 0.0f && subimg < 16777216.0f) {
		int idx = (int)subimg;
		if (idx >= count)
			idx %= count;
		return idx;
	}
	return -1;
}

static inline int read_inst_subimg(const uint8_t *in, float *out) {
	uint32_t kind, skel;
	memcpy(&kind, in + 0x50, 4);
	memcpy(&skel, in + 0x70, 4);
	if (kind != 1 || skel != 0)
		return 0;
	memcpy(out, in + 0x98, 4);
	return 1;
}

static inline int sprite_is_plain_tpe(const uint8_t *sp, void *const **out_tpe_arr) {
	uint32_t type;
	memcpy(&type, sp + 0x84, 4);
	if (type != 0)
		return 0;
	const uint8_t *ns;
	memcpy(&ns, sp + 0x38, 4);
	if (ns && ns[0x6c] != 0)
		return 0;
	void *const *tpe_arr;
	memcpy(&tpe_arr, sp + 0x1c, 4);
	if (!tpe_arr)
		return 0;
	*out_tpe_arr = tpe_arr;
	return 1;
}

/* 1. CSprite::Draw(float subimg, float x, float y, float xs, float ys, float rot, uint32_t col, float alpha) */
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
	void *const *tpe_arr;
	if (!sprite_is_plain_tpe(sp, &tpe_arr))
		return -1;
	int idx = wrap_subimg_fast(subimg, count);
	if (idx < 0)
		return -1;
	if (!*g_ignore_cull) {
		if (!isfinite(xscale) || !isfinite(yscale))
			return -1;
		int rad_i;
		memcpy(&rad_i, sp + 0x6c, 4);
		float r0 = (float)rad_i;
		float rx = fabsf(r0 * xscale);
		float ry = fabsf(r0 * yscale);
		float r = (rx > ry) ? rx : ry;
		int f = check_frustum_identity(x, y, r);
		if (f <= 0)
			return f;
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

/* 2. CSprite::Draw(CInstance *) */
static int sprite_draw_inst_compute(void *self, void *inst, DrawArgs *out) {
	if (!self || !inst || *g_profile)
		return -1;
	const uint8_t *sp = (const uint8_t *)self;
	const uint8_t *in = (const uint8_t *)inst;
	int count;
	memcpy(&count, sp + 0x58, 4);
	if (count < 1)
		return 0;
	void *const *tpe_arr;
	if (!sprite_is_plain_tpe(sp, &tpe_arr))
		return -1;
	float xscale, yscale, x, y;
	memcpy(&xscale, in + 0xa4, 4);
	memcpy(&yscale, in + 0xa8, 4);
	memcpy(&x, in + 0xb8, 4);
	memcpy(&y, in + 0xbc, 4);
	if (!*g_ignore_cull) {
		if (!isfinite(xscale) || !isfinite(yscale))
			return -1;
		int rad_i;
		memcpy(&rad_i, sp + 0x6c, 4);
		float r0 = (float)rad_i;
		float rx = fabsf(xscale * r0);
		float ry = fabsf(yscale * r0);
		float r = (rx > ry) ? rx : ry;
		int f = check_frustum_identity(x, y, r);
		if (f <= 0)
			return f;
	}
	float subimg;
	if (!read_inst_subimg(in, &subimg))
		return -1;
	int idx = wrap_subimg_fast(subimg, count);
	if (idx < 0)
		return -1;
	void *tpe = tpe_arr[idx];
	if (!tpe)
		return -1;
	float rot, alpha;
	uint32_t col;
	int ox_i, oy_i;
	memcpy(&rot, in + 0xac, 4);
	memcpy(&alpha, in + 0xb0, 4);
	memcpy(&col, in + 0xb4, 4);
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

/* 3. CSprite::DrawSimple(float subimg, float x, float y) */
static int sprite_draw_simple_compute(void *self, float subimg, float x, float y, SimpleArgs *out) {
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
	void *const *tpe_arr;
	if (!sprite_is_plain_tpe(sp, &tpe_arr))
		return -1;
	int idx = wrap_subimg_fast(subimg, count);
	if (idx < 0)
		return -1;
	if (!*g_ignore_cull) {
		int rad_i;
		memcpy(&rad_i, sp + 0x6c, 4);
		int f = check_frustum_identity(x, y, (float)rad_i);
		if (f <= 0)
			return f;
	}
	void *tpe = tpe_arr[idx];
	if (!tpe)
		return -1;
	int ox_i, oy_i;
	memcpy(&ox_i, sp + 0x64, 4);
	memcpy(&oy_i, sp + 0x68, 4);
	out->tpe = tpe;
	out->dx = x - (float)ox_i;
	out->dy = y - (float)oy_i;
	return 1;
}

/* 4. CSprite::DrawSimple(CInstance *) */
static int sprite_draw_simple_inst_compute(void *self, void *inst, SimpleArgs *out) {
	if (!self || !inst || *g_profile)
		return -1;
	const uint8_t *sp = (const uint8_t *)self;
	const uint8_t *in = (const uint8_t *)inst;
	void *const *tpe_arr;
	if (!sprite_is_plain_tpe(sp, &tpe_arr))
		return -1;
	float x, y;
	memcpy(&x, in + 0xb8, 4);
	memcpy(&y, in + 0xbc, 4);
	/* Original runs frustum cull before count < 1 check (preserving dirty frustum refresh). */
	if (!*g_ignore_cull) {
		int rad_i;
		memcpy(&rad_i, sp + 0x6c, 4);
		int f = check_frustum_identity(x, y, (float)rad_i);
		if (f <= 0)
			return f;
	}
	int count;
	memcpy(&count, sp + 0x58, 4);
	if (count < 1)
		return 0;
	float subimg;
	if (!read_inst_subimg(in, &subimg))
		return -1;
	int idx = wrap_subimg_fast(subimg, count);
	if (idx < 0)
		return -1;
	void *tpe = tpe_arr[idx];
	if (!tpe)
		return -1;
	int ox_i, oy_i;
	memcpy(&ox_i, sp + 0x64, 4);
	memcpy(&oy_i, sp + 0x68, 4);
	out->tpe = tpe;
	out->dx = x - (float)ox_i;
	out->dy = y - (float)oy_i;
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

static int simple_args_equal(const SimpleArgs *a, const SimpleArgs *b) {
	return a->tpe == b->tpe &&
	       f32_bits(a->dx) == f32_bits(b->dx) &&
	       f32_bits(a->dy) == f32_bits(b->dy);
}

static void ABI sprite_draw_hook(void *self, float subimg, float x, float y,
                                 float xscale, float yscale, float rot, uint32_t col, float alpha) {
	if (ab_off) {
		orig_sprite_draw(self, subimg, x, y, xscale, yscale, rot, col, alpha);
		return;
	}
	uint32_t t0 = prof_on ? sceKernelGetProcessTimeLow() : 0;
	DrawArgs a;
	int rc = sprite_draw_compute(self, subimg, x, y, xscale, yscale, rot, col, alpha, &a);
	if (verify_on) {
		if (rc < 0) {
			sd_v_skip++;
			orig_sprite_draw(self, subimg, x, y, xscale, yscale, rot, col, alpha);
			if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
			return;
		}
		if (fault_on) {
			if (rc == 1) a.rot_rad += 0.001f;
			else { memset(&a, 0, sizeof(a)); rc = 1; }
		}
		rec_called = 0; rec_simple_called = 0; rec_active = 1;
		orig_sprite_draw(self, subimg, x, y, xscale, yscale, rot, col, alpha);
		rec_active = 0;
		int match = (rec_simple_called == 0) &&
		            ((rc == 0) ? (rec_called == 0) : (rec_called == 1 && args_equal(&a, &rec_args)));
		if (match) sd_v_ok++;
		else if (++sd_v_mis <= 8)
			debugPrintf("[SPRITEDRAW] MISMATCH(ext) rc=%d rec=%d tpe=%p/%p rot=%08x/%08x\n",
				rc, rec_called, a.tpe, rec_args.tpe, f32_bits(a.rot_rad), f32_bits(rec_args.rot_rad));
		if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
		return;
	}
	if (rc == 1) {
		sd_nat++;
		if (!fn_gr_tex_draw(a.tpe, a.ox, a.oy, a.x, a.y, a.xscale, a.yscale, a.rot_rad, a.col, a.alpha))
			log_draw_error(self);
	} else if (rc == 0) {
		sd_cull++;
	} else {
		sd_fb++;
		orig_sprite_draw(self, subimg, x, y, xscale, yscale, rot, col, alpha);
	}
	if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
}

static void ABI sprite_draw_inst_hook(void *self, void *inst) {
	if (ab_off) {
		orig_sprite_draw_inst(self, inst);
		return;
	}
	uint32_t t0 = prof_on ? sceKernelGetProcessTimeLow() : 0;
	DrawArgs a;
	int rc = sprite_draw_inst_compute(self, inst, &a);
	if (verify_on) {
		if (rc < 0) {
			sd_v_skip++;
			orig_sprite_draw_inst(self, inst);
			if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
			return;
		}
		if (fault_on) {
			if (rc == 1) a.rot_rad += 0.001f;
			else { memset(&a, 0, sizeof(a)); rc = 1; }
		}
		rec_called = 0; rec_simple_called = 0; rec_active = 1;
		orig_sprite_draw_inst(self, inst);
		rec_active = 0;
		int match = (rec_simple_called == 0) &&
		            ((rc == 0) ? (rec_called == 0) : (rec_called == 1 && args_equal(&a, &rec_args)));
		if (match) sd_v_ok++;
		else if (++sd_v_mis <= 8)
			debugPrintf("[SPRITEDRAW] MISMATCH(inst) rc=%d rec=%d tpe=%p/%p\n",
				rc, rec_called, a.tpe, rec_args.tpe);
		if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
		return;
	}
	if (rc == 1) {
		sd_inst_nat++;
		if (!fn_gr_tex_draw(a.tpe, a.ox, a.oy, a.x, a.y, a.xscale, a.yscale, a.rot_rad, a.col, a.alpha))
			log_draw_error(self);
	} else if (rc == 0) {
		sd_inst_cull++;
	} else {
		sd_inst_fb++;
		orig_sprite_draw_inst(self, inst);
	}
	if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
}

static void ABI sprite_draw_simple_hook(void *self, float subimg, float x, float y) {
	if (ab_off) {
		orig_sprite_draw_simple(self, subimg, x, y);
		return;
	}
	uint32_t t0 = prof_on ? sceKernelGetProcessTimeLow() : 0;
	SimpleArgs a;
	int rc = sprite_draw_simple_compute(self, subimg, x, y, &a);
	if (verify_on) {
		if (rc < 0) {
			sd_v_skip++;
			orig_sprite_draw_simple(self, subimg, x, y);
			if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
			return;
		}
		if (fault_on) {
			if (rc == 1) a.dx += 1.0f;
			else { memset(&a, 0, sizeof(a)); rc = 1; }
		}
		rec_called = 0; rec_simple_called = 0; rec_active = 1;
		orig_sprite_draw_simple(self, subimg, x, y);
		rec_active = 0;
		int match = (rec_called == 0) &&
		            ((rc == 0) ? (rec_simple_called == 0) : (rec_simple_called == 1 && simple_args_equal(&a, &rec_simple_args)));
		if (match) sd_v_ok++;
		else if (++sd_v_mis <= 8)
			debugPrintf("[SPRITEDRAW] MISMATCH(simp) rc=%d rec=%d tpe=%p/%p dx=%08x/%08x\n",
				rc, rec_simple_called, a.tpe, rec_simple_args.tpe, f32_bits(a.dx), f32_bits(rec_simple_args.dx));
		if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
		return;
	}
	if (rc == 1) {
		sd_simp_nat++;
		if (!fn_gr_tex_simple(a.tpe, a.dx, a.dy))
			log_draw_error(self);
	} else if (rc == 0) {
		sd_simp_cull++;
	} else {
		sd_simp_fb++;
		orig_sprite_draw_simple(self, subimg, x, y);
	}
	if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
}

static void ABI sprite_draw_simple_inst_hook(void *self, void *inst) {
	if (ab_off) {
		orig_sprite_draw_simple_inst(self, inst);
		return;
	}
	uint32_t t0 = prof_on ? sceKernelGetProcessTimeLow() : 0;
	SimpleArgs a;
	int rc = sprite_draw_simple_inst_compute(self, inst, &a);
	if (verify_on) {
		if (rc < 0) {
			sd_v_skip++;
			orig_sprite_draw_simple_inst(self, inst);
			if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
			return;
		}
		if (fault_on) {
			if (rc == 1) a.dx += 1.0f;
			else { memset(&a, 0, sizeof(a)); rc = 1; }
		}
		rec_called = 0; rec_simple_called = 0; rec_active = 1;
		orig_sprite_draw_simple_inst(self, inst);
		rec_active = 0;
		int match = (rec_called == 0) &&
		            ((rc == 0) ? (rec_simple_called == 0) : (rec_simple_called == 1 && simple_args_equal(&a, &rec_simple_args)));
		if (match) sd_v_ok++;
		else if (++sd_v_mis <= 8)
			debugPrintf("[SPRITEDRAW] MISMATCH(simp_inst) rc=%d rec=%d tpe=%p/%p dx=%08x/%08x\n",
				rc, rec_simple_called, a.tpe, rec_simple_args.tpe, f32_bits(a.dx), f32_bits(rec_simple_args.dx));
		if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
		return;
	}
	if (rc == 1) {
		sd_simp_nat++;
		if (!fn_gr_tex_simple(a.tpe, a.dx, a.dy))
			log_draw_error(self);
	} else if (rc == 0) {
		sd_simp_cull++;
	} else {
		sd_simp_fb++;
		orig_sprite_draw_simple_inst(self, inst);
	}
	if (prof_on) sd_us += sceKernelGetProcessTimeLow() - t0;
}

static int check_prolog(uintptr_t addr, uint32_t exp0, uint32_t exp1) {
	if (!addr || (addr & 3))
		return 0;
	uint32_t w0, w1;
	memcpy(&w0, (const void *)addr, 4);
	memcpy(&w1, (const void *)(addr + 4), 4);
	return w0 == exp0 && w1 == exp1;
}

void spritedraw_native_install(void) {
	if (installed || exp_flag("spritedraw0"))
		return;
	uintptr_t cs_draw = (uintptr_t)so_symbol(&yoyoloader_mod, "_ZN7CSprite4DrawEffffffjf");
	uintptr_t cs_draw_inst = (uintptr_t)so_symbol(&yoyoloader_mod, "_ZN7CSprite4DrawEP9CInstance");
	uintptr_t cs_simp = (uintptr_t)so_symbol(&yoyoloader_mod, "_ZN7CSprite10DrawSimpleEfff");
	uintptr_t cs_simp_inst = (uintptr_t)so_symbol(&yoyoloader_mod, "_ZN7CSprite10DrawSimpleEP9CInstance");
	uintptr_t tex_draw = (uintptr_t)so_symbol(&yoyoloader_mod, "_Z15GR_Texture_DrawP12YYTPageEntryfffffffjf");
	uintptr_t tex_simp = (uintptr_t)so_symbol(&yoyoloader_mod, "_Z22GR_Texture_Draw_SimpleP12YYTPageEntryff");
	uintptr_t get_frustum = (uintptr_t)so_symbol(&yoyoloader_mod, "_ZN8Graphics14GetViewFrustumEv");
	g_profile = (const uint8_t *)so_symbol(&yoyoloader_mod, "g_bProfile");
	g_ignore_cull = (const uint8_t *)so_symbol(&yoyoloader_mod, "_ZN7CSprite13ms_ignoreCullE");
	g_gr_depth = (const float *)so_symbol(&yoyoloader_mod, "GR_Depth");
	const float *matrices = (const float *)so_symbol(&yoyoloader_mod, "m_CurrentMatrix");
	g_frustum_dirty = (const uint8_t *)so_symbol(&yoyoloader_mod, "_ZN8Graphics18m_ViewFrustumDirtyE");
	g_view_frustum = (const float *const *)so_symbol(&yoyoloader_mod, "_ZN8Graphics13m_ViewFrustumE");
	g_dbg_csol = (void **)so_symbol(&yoyoloader_mod, "dbg_csol");
	if (!cs_draw || !tex_draw || !get_frustum || !g_profile || !g_ignore_cull ||
	    !g_gr_depth || !matrices || !g_frustum_dirty || !g_view_frustum) {
		debugPrintf("native CSprite::Draw: NOT installed (missing symbols)\n");
		return;
	}
	if (!check_prolog(cs_draw, 0xe92d4ff0, 0xe28db01c) ||
	    tex_draw - cs_draw != 0xeb03e8 - 0xd615b0 ||
	    get_frustum - cs_draw != 0xe9afb0 - 0xd615b0) {
		debugPrintf("native CSprite::Draw: NOT installed (fingerprint mismatch)\n");
		return;
	}
	g_world_mat_u32 = (const uint32_t *)(matrices + 32);
	fn_gr_tex_draw = (gr_tex_draw_fn)tex_draw;
	fn_gr_tex_simple = (gr_tex_simple_fn)tex_simp;
	fn_get_frustum = (get_frustum_fn)get_frustum;
	verify_on = exp_flag("spritedrawverify");
	fault_on = verify_on && exp_flag("spritedrawfault");
	ab_on = debugMode && exp_flag("spritedrawab");
	prof_on = debugMode && exp_flag("spritedrawprof");

	int have_simple_tex = tex_simp && (tex_simp - cs_draw == 0xeafd74 - 0xd615b0);
	if (verify_on) {
		orig_gr_tex_draw = (gr_tex_draw_fn)entry_hook(tex_draw, (void *)record_gr_tex_draw);
		if (!orig_gr_tex_draw) {
			debugPrintf("native CSprite::Draw: verify failed to hook GR_Texture_Draw\n");
			return;
		}
		if (have_simple_tex) {
			orig_gr_tex_simple = (gr_tex_simple_fn)entry_hook(tex_simp, (void *)record_gr_tex_simple);
			if (!orig_gr_tex_simple)
				have_simple_tex = 0;
		}
	}

	orig_sprite_draw = (sprite_draw_fn)entry_hook(cs_draw, (void *)sprite_draw_hook);
	if (!orig_sprite_draw) {
		debugPrintf("native CSprite::Draw: NOT installed (hook failed)\n");
		return;
	}
	int n_hooked = 1;
	if (cs_draw_inst && cs_draw_inst - cs_draw == 0xd6396c - 0xd615b0 &&
	    check_prolog(cs_draw_inst, 0xe92d4ff0, 0xe28db01c)) {
		orig_sprite_draw_inst = (sprite_draw_inst_fn)entry_hook(cs_draw_inst, (void *)sprite_draw_inst_hook);
		if (orig_sprite_draw_inst) n_hooked++;
	}
	if (have_simple_tex && cs_simp && cs_simp - cs_draw == 0xd63f60 - 0xd615b0 &&
	    check_prolog(cs_simp, 0xe92d4ff0, 0xe28db01c)) {
		orig_sprite_draw_simple = (sprite_draw_simple_fn)entry_hook(cs_simp, (void *)sprite_draw_simple_hook);
		if (orig_sprite_draw_simple) n_hooked++;
	}
	if (have_simple_tex && cs_simp_inst && cs_simp_inst - cs_draw == 0xd64398 - 0xd615b0 &&
	    check_prolog(cs_simp_inst, 0xe92d4bf0, 0xe28db018)) {
		orig_sprite_draw_simple_inst = (sprite_draw_inst_fn)entry_hook(cs_simp_inst, (void *)sprite_draw_simple_inst_hook);
		if (orig_sprite_draw_simple_inst) n_hooked++;
	}

	addr_cs_draw = cs_draw;
	installed = 1;
	debugPrintf("native CSprite::Draw: installed (%d/4 entry points%s%s)\n",
		n_hooked, verify_on ? ", verify" : "", fault_on ? ", fault" : "");
}

int spritedraw_known_hook(uintptr_t addr, uint32_t w0, uint32_t w1) {
	return installed && w0 == 0xe51ff004u && addr == addr_cs_draw &&
	       w1 == (uint32_t)(uintptr_t)sprite_draw_hook;
}

void spritedraw_native_report(int frames) {
	if (!installed || frames <= 0)
		return;
	float f = (float)frames;
	if (verify_on)
		debugPrintf("[SPRITEDRAW] verify: ok %u mismatch %u skip %u (session)\n", sd_v_ok, sd_v_mis, sd_v_skip);
	if (sd_nat || sd_cull || sd_fb || sd_inst_nat || sd_inst_cull || sd_inst_fb ||
	    sd_simp_nat || sd_simp_cull || sd_simp_fb || prof_on) {
		debugPrintf("[SPRITEDRAW] /f: ext %.1f/%.1f/%.1f inst %.1f/%.1f/%.1f simp %.1f/%.1f/%.1f%s%s",
			sd_nat / f, sd_cull / f, sd_fb / f,
			sd_inst_nat / f, sd_inst_cull / f, sd_inst_fb / f,
			sd_simp_nat / f, sd_simp_cull / f, sd_simp_fb / f,
			ab_on ? (ab_off ? " | A/B: off" : " | A/B: on") : "",
			prof_on ? "" : "\n");
		if (prof_on)
			debugPrintf(" | %.3f ms/f\n", sd_us / 1000.0f / f);
	}
	sd_nat = sd_cull = sd_fb = 0;
	sd_inst_nat = sd_inst_cull = sd_inst_fb = 0;
	sd_simp_nat = sd_simp_cull = sd_simp_fb = 0;
	sd_us = 0;
	if (ab_on)
		ab_off = !ab_off;
}
