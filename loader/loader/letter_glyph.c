/* Native single-glyph text for dialogue letters (libyoyo.so SHA256 ab7014c1...; the PLT-patched runner).
 *
 * Every dialogue letter (obj_letter) draws its one character with draw_text_transformed. The runner's path for that
 * is F_DrawTextTransformed -> GR_Text_Draw_Transformed (0xea9e60) -> CFontGM::Draw_String_Transformed. Around the
 * glyph quad it spends most of its time on Split_TextBlock: utf8 decoding into a fresh heap buffer, a heap line
 * node, then both freed again; plus the argument getters, the font lookup and an "M" line height.
 *
 * letter_glyph_draw does what GR_Text_Draw_Transformed does for a one-character string, in the same float operations
 * (this file is built with -ffp-contract=off; VFP vmla/vmls round twice, like separate C multiply and add). For
 * unrotated sprite fonts (all normal dialogue letters), it bypasses CFontGM::Draw_String_Transformed, CSprite::Draw
 * and GR_Texture_Draw altogether: it reads the float/string arguments, font, sprite, glyph, frustum cull, texture
 * page and colour directly, caches the font's "M" line height and ASCII glyph pointers, skips sincosf when
 * angle == +0.0f, and emits the 6-vertex quad straight into Graphics::AllocVerts in the runner's exact vertex order
 * (TL, TR, BR, BR, BL, TL), rounding order and batching. Anything else (non-sprite bitmap fonts, rotated letters,
 * FreeType LRU fonts, non-identity world matrix, SWF/skeleton/9-slice sprites, runner profiler active) falls back to
 * the runner's Draw_String_Transformed (still skipping Split_TextBlock). SDF fonts fall back to the runner builtin.
 *
 * Admission (anything else -> the runner's builtin): a string argument of exactly one code point (the runner's
 * utf8_strlen / utf8_extract_char) that isn't \n or \r (those make Split_TextBlock produce no line), five real
 * arguments, the current font existing (Font_Exists), and not SDF.
 *
 * Cost on the Vita (500 MHz, club_4_2):
 * - Runner builtin (exp_lettertime): ~32 us/letter (Split_TextBlock 5.8 us, two MemoryManager::Free 4.9 us each,
 *   Draw_String_Transformed 9.6 us).
 * - Native Draw_String_Transformed path (exp_letterquad0): text(native) 8.85 +- 0.63 us/letter (8.01 us at 126 L/f).
 * - Direct sprite-font quad path (default, exp_letterquadab in-run A/B): text(native) 3.96 +- 0.30 us/letter (3.61 us
 *   at 97 L/f), saving -4.89 us/letter (-55.3%; -0.62 ms/frame at peak 126 letters/frame). Un-instrumented game-thread
 *   [PROF] process A/B across 35 windows: -5.65 +- 3.53 us/letter (-0.71 +- 0.45 ms/frame at 126 letters/frame).
 *
 * exp_letterglyph0: off. exp_letterquad0: direct-quad fast path off (uses Draw_String_Transformed).
 * exp_letterquadab: in-run A/B of the direct-quad path vs Draw_String_Transformed per report window.
 * exp_letterab (letter_native.c): cache and glyphs off in every other report window. exp_letterglyphverify:
 * every call runs the native path with the vertex submissions (Graphics::AllocVerts) captured into scratch memory,
 * then the original for real, and compares the submissions (type, texture, format, count, every vertex byte) and the
 * font global. exp_letterglyphverifyfault: the native x coordinate one float step off (negative control).
 * exp_lettertime (debug timing) also times the runner's text internals during letter text calls. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <math.h>
#include <psp2/kernel/processmgr.h>
#include "main.h"
#include "so_util.h"

#define ABI __attribute__((pcs("aapcs")))
typedef struct { double value; uint32_t flags, kind; } RV;
typedef const char *ABI (*getstr_fn)(const RV *, int);
typedef float ABI (*getfloat_fn)(const RV *, int);
typedef int ABI (*strlen8_fn)(const char *);
typedef unsigned ABI (*extract_fn)(const char **);
typedef int ABI (*int_int_fn)(int);
typedef void *ABI (*fontdata_fn)(int);
typedef void ABI (*sincos_fn)(float, float *, float *);
typedef int ABI (*height_fn)(void *, const unsigned *);
typedef int ABI (*width_fn)(void *, const unsigned *, float);
typedef unsigned ABI (*colour_fn)(void);
typedef float ABI (*alpha_get_fn)(void);
typedef void ABI (*dst_fn)(void *, float, float, const unsigned *, float, float, float, unsigned, float);
typedef void *ABI (*alloc_verts_fn)(int, void *, int, int);
typedef void ABI (*split_fn)(const char *, int, void *);
typedef void *ABI (*glyph_fn)(void *, int, int);
typedef void ABI (*free_fn)(const void *, int);
typedef void ABI (*void_fn)(void);
typedef const float *ABI (*frustum_fn)(void);
typedef uint8_t *ABI (*tex_get_fn)(int, int, int, int, int);
typedef const uint32_t *ABI (*col_array_fn)(uint32_t, float);

typedef struct { uint32_t pad; uint8_t **items; } PtrArray;
#define VSTRIDE 0x18
typedef struct { float x, y, z; uint32_t c; float u, v; } Vert;
_Static_assert(sizeof(Vert) == VSTRIDE, "Vert size");

static getstr_fn get_string;
static getfloat_fn get_float;
static strlen8_fn utf8_length;
static extract_fn utf8_char;
static int_int_fn font_exists;
static fontdata_fn font_data;
static uintptr_t *sincos_slot;
static height_fn text_height;
static width_fn text_width;
static colour_fn get_colour;
static alpha_get_fn get_alpha;
static dst_fn draw_string;
static alloc_verts_fn alloc_verts;
static int *fontid, *halign, *valign;
static void **thefont;
static const unsigned *letter_m; /* the "M" the runner measures the line height with */

/* Direct sprite-font quad symbols (resolved in quad_install) */
static const int *font_number, *num_sprites, *tex_numb, *num_tex_groups;
static const PtrArray *font_items, *sprite_items, *tex_textures;
static const uint8_t *runner_profile, *ignore_cull, *view_frustum_dirty, *mark_verts;
static const uint8_t *const *tex_load_man, *const *tex_groups;
static const float *gr_depth, *current_matrix;
static const float *const *view_frustum;
static frustum_fn get_view_frustum;
static tex_get_fn gr_texture_get;
static col_array_fn get_colour_array;
static float *col_array_alpha;
static uint32_t *unmarked_col_array, *marked_col_array;
static const uint32_t *draw_color, *draw_alpha;

int letter_glyph = 1, letter_glyph_verify, letter_glyph_fault;
extern int letter_ab, letter_ab_off; /* letter_native.c: exp_letterab */
extern unsigned letter_draw_window, letter_line_fills, letter_line_hits;
unsigned letter_glyph_native, letter_glyph_fallback, letter_glyph_reject[8];
unsigned letter_glyph_verified, letter_glyph_mismatch, letter_glyph_quads, letter_glyph_unverified;
static int installed, quad_installed, letter_quad_ab, letter_quad_ab_off;
enum { Q_ROT, Q_NONSPRITE, Q_FT, Q_PROF, Q_SUB, Q_TYPE, Q_NS, Q_TPE, Q_MAT, Q_TEX, NQ };
static unsigned quad_hits, quad_ds, quad_culled, quad_space, quad_texcall, quad_verify_hits, quad_reject[NQ];

/* Per-font cache: "M" line height and ASCII glyph pointers (valid while font/glyphs/count match). */
#define FONT_CACHE_N 4
typedef struct {
	const uint8_t *font;
	const void *glyphs;
	int32_t count;
	int32_t height_d4;
	uint32_t scaley_e4;
	int line_height;
	int has_line_height;
	uint8_t *ascii[128];
	uint8_t ascii_valid[128];
} FontCache;
static FontCache font_cache[FONT_CACHE_N];
static unsigned font_cache_next;

static inline uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline int32_t rd_i32(const uint8_t *p, size_t o) { int32_t v; memcpy(&v, p + o, 4); return v; }
static inline uint32_t rd_u32(const uint8_t *p, size_t o) { uint32_t v; memcpy(&v, p + o, 4); return v; }
static inline int16_t rd_i16(const uint8_t *p, size_t o) { int16_t v; memcpy(&v, p + o, 2); return v; }
static inline uint16_t rd_u16(const uint8_t *p, size_t o) { uint16_t v; memcpy(&v, p + o, 2); return v; }
static inline float rd_f32(const uint8_t *p, size_t o) { float v; memcpy(&v, p + o, 4); return v; }
static inline void *rd_ptr(const uint8_t *p, size_t o) { void *v; memcpy(&v, p + o, 4); return v; }
static inline int32_t vcvt_s32(float f) {
	float r;
	__asm__("vcvt.s32.f32 %0, %1" : "=t"(r) : "t"(f));
	int32_t i;
	memcpy(&i, &r, 4);
	return i;
}

/* ---- exp_lettertime: the runner's text internals, timed only inside letter text calls ---- */
extern int letter_timing;
static int in_text;
enum { R_SPLIT, R_DRAWSTRING, R_ALLOCVERTS, R_GETGLYPH, R_FREE, R_FLUSH, R_TEXT, R_NATIVE, NR };
uint64_t letter_glyph_time[NR]; unsigned letter_glyph_time_n[NR];
static split_fn orig_split;
static dst_fn orig_draw_string;
static alloc_verts_fn orig_alloc_verts;
static glyph_fn orig_get_glyph;
static free_fn orig_free;
static void_fn orig_flush;
#define NOW() sceKernelGetProcessTimeWide()
#define TIMED(i, call) do { if (in_text) { uint64_t t0_ = NOW(); call; letter_glyph_time[i] += NOW() - t0_; \
	letter_glyph_time_n[i]++; } else { call; } } while (0)
static void ABI split_timed(const char *s, int w, void *list) { TIMED(R_SPLIT, orig_split(s, w, list)); }
static void ABI draw_string_timed(void *f, float x, float y, const unsigned *s, float xs, float ys, float a, unsigned c,
		float al) { TIMED(R_DRAWSTRING, orig_draw_string(f, x, y, s, xs, ys, a, c, al)); }
static void *ABI glyph_timed(void *f, int c, int b) { void *r; TIMED(R_GETGLYPH, r = orig_get_glyph(f, c, b)); return r; }
static void ABI free_timed(const void *p, int b) { TIMED(R_FREE, orig_free(p, b)); }
static void ABI flush_timed(void) { TIMED(R_FLUSH, orig_flush()); }

/* ---- exp_letterglyphverify / exp_letterglowverify: capture of the vertex submissions ---- */
#define MAX_QUADS 16
#define MAX_BYTES (72 * 0x18) /* one submission: the glow's 66-vertex batch fits */
#define SCRATCH_QUADS 16
#define SCRATCH_BYTES (6 * 0x18)
typedef struct { int prim, stride, count; void *tex; uint8_t *at; uint8_t bytes[MAX_BYTES]; } Submit;
typedef struct { Submit s[MAX_QUADS]; int n, overflow; } Capture;
static Capture *capturing; static int capture_scratch; /* 1: native pass, verts go to scratch, nothing drawn */
static uint8_t scratch[SCRATCH_QUADS][SCRATCH_BYTES + 64] __attribute__((aligned(8)));
static Capture capture_a, capture_b;
static void capture_close(Capture *c) {
	if (c->n > 0 && c->s[c->n - 1].at) {
		Submit *s = &c->s[c->n - 1];
		int bytes = s->stride * s->count;
		memcpy(s->bytes, s->at, bytes > MAX_BYTES ? MAX_BYTES : bytes);
		s->at = NULL;
	}
}
static void *ABI alloc_verts_hook(int prim, void *tex, int stride, int count) {
	void *r;
	Capture *c = capturing;
	if (c) {
		capture_close(c); /* the previous quad is complete; a flush in this call may reuse its memory */
		int limit = capture_scratch ? SCRATCH_BYTES : MAX_BYTES;
		if (c->n >= (capture_scratch ? SCRATCH_QUADS : MAX_QUADS) || stride * count > limit || stride * count < 0) {
			c->overflow = 1;
			if (capture_scratch)
				return scratch[0];
			return orig_alloc_verts(prim, tex, stride, count);
		}
		Submit *s = &c->s[c->n];
		s->prim = prim; s->tex = tex; s->stride = stride; s->count = count;
		r = capture_scratch ? (void *)scratch[c->n] : orig_alloc_verts(prim, tex, stride, count);
		s->at = r; c->n++;
		return r;
	}
	TIMED(R_ALLOCVERTS, r = orig_alloc_verts(prim, tex, stride, count));
	return r;
}

static FontCache *font_cache_get(const uint8_t *font) {
	const void *glyphs = rd_ptr(font, 0x14);
	int32_t count = rd_i32(font, 0xdc);
	for (int i = 0; i < FONT_CACHE_N; i++) {
		FontCache *fc = &font_cache[i];
		if (fc->font == font && fc->glyphs == glyphs && fc->count == count)
			return fc;
	}
	FontCache *fc = &font_cache[font_cache_next++ & (FONT_CACHE_N - 1)];
	fc->font = font;
	fc->glyphs = glyphs;
	fc->count = count;
	fc->has_line_height = 0;
	memset(fc->ascii_valid, 0, sizeof(fc->ascii_valid));
	return fc;
}

static int cached_line_height(FontCache *fc, uint8_t *font) {
	int32_t hd4 = rd_i32(font, 0xd4);
	uint32_t se4 = rd_u32(font, 0xe4);
	if (fc->has_line_height && fc->height_d4 == hd4 && fc->scaley_e4 == se4)
		return fc->line_height;
	int h = text_height(font, letter_m);
	fc->height_d4 = hd4;
	fc->scaley_e4 = se4;
	fc->line_height = h;
	fc->has_line_height = 1;
	return h;
}

/* Exact CFontGM::GetGlyph (0xd716b0) for fonts with no FreeType LRU cache (font+0x54 == NULL). */
static uint8_t *glyph_bsearch(const uint8_t *const *glyphs, int32_t count, int32_t ch) {
	if (count < 1 || !glyphs)
		return NULL;
	int32_t lo = 0, hi = count - 1;
	while (lo <= hi) {
		int32_t mid = lo + (hi - lo) / 2;
		const uint8_t *g = glyphs[mid];
		int32_t gc = (int32_t)rd_u16(g, 0);
		if (gc == ch)
			return (uint8_t *)g;
		if (gc > ch)
			hi = mid - 1;
		else
			lo = mid + 1;
	}
	return NULL;
}

static uint8_t *glyph_lookup(const uint8_t *font, unsigned ch) {
	const uint8_t *const *glyphs = (const uint8_t *const *)rd_ptr(font, 0x14);
	int32_t count = rd_i32(font, 0xdc);
	uint8_t *g = glyph_bsearch(glyphs, count, (int32_t)ch);
	if (!g && ch != 0x25afu)
		g = glyph_bsearch(glyphs, count, 0x25af);
	return g;
}

static uint8_t *cached_glyph(FontCache *fc, const uint8_t *font, unsigned ch) {
	if (ch < 128u) {
		if (fc->ascii_valid[ch])
			return fc->ascii[ch];
		uint8_t *g = glyph_lookup(font, ch);
		fc->ascii[ch] = g;
		fc->ascii_valid[ch] = 1;
		return g;
	}
	return glyph_lookup(font, ch);
}

static inline int world_matrix_is_identity(void) {
	uint32_t m[16];
	memcpy(m, current_matrix + 32, sizeof(m));
	uint32_t diff = (m[0] ^ 0x3f800000u) | m[1] | m[2]
		| m[4] | (m[5] ^ 0x3f800000u) | m[6]
		| m[8] | m[9] | (m[10] ^ 0x3f800000u)
		| m[12] | m[13] | m[14];
	return diff == 0;
}

/* Direct single-glyph quad emission for unrotated sprite fonts: reproduces CFontGM::Draw_String_Transformed
 * (0xd7466c) -> CSprite::Draw (0xd615b0) -> GR_Texture_Draw (0xeb03e8) -> Graphics::AllocVerts bit-for-bit.
 * Returns 1 if handled (quad emitted, or space / missing glyph / culled), 0 to fall back to draw_string. */
static int try_sprite_quad(FontCache *fc, uint8_t *font, float dx, float dy, unsigned ch, float fx, float fy,
		float angle, unsigned colour, float alpha) {
	if (!(fabsf(angle) < 0.001f)) { quad_reject[Q_ROT]++; return 0; }
	int32_t sprite_id = rd_i32(font, 0xc8);
	if (sprite_id < 0) { quad_reject[Q_NONSPRITE]++; return 0; }
	if (rd_ptr(font, 0x54) != NULL) { quad_reject[Q_FT]++; return 0; }
	if (*runner_profile) { quad_reject[Q_PROF]++; return 0; }
	/* Sprite_Exists / Sprite_Data */
	if (sprite_id >= *num_sprites) { quad_hits++; return 1; }
	const uint8_t *spr = sprite_items->items[sprite_id];
	if (!spr) { quad_hits++; return 1; }
	/* CFontGM::GetGlyph(font, ch, 1) */
	uint8_t *g = cached_glyph(fc, font, ch);
	if (!g) { quad_hits++; return 1; }
	if (ch == 0x20u) { quad_hits++; quad_space++; return 1; }
	/* CSprite::Draw admission */
	int32_t sub_count = rd_i32(spr, 0x58);
	if (sub_count < 1) { quad_hits++; return 1; }
	int16_t raw_idx = rd_i16(g, 6);
	if (raw_idx < 0 || raw_idx >= sub_count) { quad_reject[Q_SUB]++; return 0; }
	int32_t spr_type = rd_i32(spr, 0x84);
	if (spr_type == 1 || spr_type == 2) { quad_reject[Q_TYPE]++; return 0; }
	const uint8_t *nineslice = (const uint8_t *)rd_ptr(spr, 0x38);
	if (nineslice && nineslice[0x6c]) { quad_reject[Q_NS]++; return 0; }
	uint8_t *const *tpe_arr = (uint8_t *const *)rd_ptr(spr, 0x1c);
	if (!tpe_arr) { quad_reject[Q_TPE]++; return 0; }
	const uint8_t *tpe = tpe_arr[raw_idx];
	if (!tpe) { quad_reject[Q_TPE]++; return 0; }
	/* Draw_String_Transformed coordinates */
	float sy = dy - (float)rd_i32(font, 0x60) * fy;
	float sx = dx + fx * (float)rd_i16(g, 12);
	/* CSprite::Draw frustum cull */
	float depth = *gr_depth;
	if (!*ignore_cull) {
		if (!world_matrix_is_identity() || !isfinite(sx) || !isfinite(sy) || !isfinite(depth)) {
			quad_reject[Q_MAT]++;
			return 0;
		}
		float r0 = (float)rd_i32(spr, 0x6c);
		float rx = fabsf(r0 * fx);
		float ry = fabsf(r0 * fy);
		float rad = (rx > ry) ? rx : ry;
		const float *fr = *view_frustum_dirty ? get_view_frustum() : *view_frustum;
		float cx = sx + 0.0f, cy = sy + 0.0f, cz = depth + 0.0f;
		uint32_t nrb = fbits(rad) ^ 0x80000000u;
		float neg_r;
		memcpy(&neg_r, &nrb, 4);
		for (int i = 0; i < 6; i++) {
			const float *p = fr + i * 4;
			float d = cy * p[1];
			d = d + cx * p[0];
			d = d + cz * p[2];
			d = d + p[3];
			if (d < neg_r) {
				quad_hits++;
				quad_culled++;
				return 1;
			}
		}
	}
	/* GR_Texture_Draw: check TPE crop dims (zero dims would mutate tpe) and resolve loaded texture */
	uint16_t crop_w_u = rd_u16(tpe, 0x0c), crop_h_u = rd_u16(tpe, 0x0e);
	if (!crop_w_u || !crop_h_u) { quad_reject[Q_TPE]++; return 0; }
	int16_t tp = rd_i16(tpe, 0x14);
	const uint8_t *tex_entry = NULL;
	if (tp >= 0 && tp < *tex_numb) {
		const uint8_t *te = tex_textures->items[tp];
		if (te && te[0x28] && rd_ptr(te, 0) && !te[0x29]) {
			int loaded_ok = !te[0x2a] && (!*tex_load_man || !(*tex_load_man)[0x30]);
			if (!loaded_ok) {
				int32_t grp = rd_i32(te, 0x20);
				const uint8_t *groups = *tex_groups;
				if (grp < 0 || grp >= *num_tex_groups || !groups) {
					loaded_ok = 1;
				} else {
					const uint8_t *gi = groups + (size_t)grp * 0x34;
					if (rd_i32(gi, 0x0c) != 1 || gi[0x10] != 0)
						loaded_ok = 1;
				}
			}
			if (loaded_ok)
				tex_entry = te;
		}
	}
	if (!tex_entry) {
		quad_texcall++;
		tex_entry = gr_texture_get(tp, 0, 0, 0, 1);
		if (!tex_entry) { quad_reject[Q_TEX]++; return 0; }
	}
	void *gl_tex = rd_ptr(tex_entry, 0);
	/* Graphics::GetColourArray(colour, alpha) */
	uint32_t c0, c1, c2, c3;
	uint32_t c24 = colour & 0x00ffffffu;
	if (!*mark_verts) {
		if (c24 == 0x00ffffffu) {
			if (fabsf(alpha - *col_array_alpha) <= 9.999999747378752e-05f) {
				c0 = c1 = c2 = c3 = unmarked_col_array[0];
			} else {
				const uint32_t *ca = get_colour_array(colour, alpha);
				c0 = ca[0]; c1 = ca[1]; c2 = ca[2]; c3 = ca[3];
			}
		} else {
			int a = vcvt_s32(alpha * 255.0f);
			uint32_t ab = a < 0 ? 0u : (a > 255 ? 0xff000000u : ((uint32_t)a << 24));
			c0 = c1 = c2 = c3 = ab | c24;
		}
	} else {
		const uint32_t *ca = get_colour_array(colour, alpha);
		c0 = ca[0]; c1 = ca[1]; c2 = ca[2]; c3 = ca[3];
	}
	/* GR_Texture_Draw geometry & UVs (unrotated: fabsf(angle) < 0.001f -> fabsf(rad_angle) < 0.001f) */
	float xorig = (float)rd_i32(spr, 0x64);
	float yorig = (float)rd_i32(spr, 0x68);
	float y0_rel = -(fy * (yorig - (float)rd_i16(tpe, 0x0a)));
	float x0_rel = -(fx * (xorig - (float)rd_i16(tpe, 0x08)));
	Vert *v = (Vert *)alloc_verts(4, gl_tex, VSTRIDE, 6);
	if (!v) { quad_hits++; return 1; }
	float y1_rel = y0_rel + fy * (float)(int16_t)crop_h_u;
	float x1_rel = x0_rel + fx * (float)(int16_t)crop_w_u;
	float vx0 = x0_rel + sx;
	float vy0 = y0_rel + sy;
	float vx1 = x1_rel + sx;
	float vy1 = y1_rel + sy;
	int16_t src_x = rd_i16(tpe, 0x00), src_y = rd_i16(tpe, 0x02);
	int16_t src_w = rd_i16(tpe, 0x04), src_h = rd_i16(tpe, 0x06);
	float inv_w = rd_f32(tex_entry, 8), inv_h = rd_f32(tex_entry, 12);
	float u0 = inv_w * (float)src_x;
	float v0 = inv_h * (float)src_y;
	float u1 = inv_w * (float)((int32_t)src_x + (int32_t)src_w);
	float v1 = inv_h * (float)((int32_t)src_y + (int32_t)src_h);
	/* Vertex order in GR_Texture_Draw: TL, TR, BR, BR, BL, TL */
	Vert tl = { vx0, vy0, depth, c0, u0, v0 };
	Vert tr = { vx1, vy0, depth, c1, u1, v0 };
	Vert br = { vx1, vy1, depth, c2, u1, v1 };
	Vert bl = { vx0, vy1, depth, c3, u0, v1 };
	v[0] = tl;
	v[1] = tr;
	v[2] = br;
	v[3] = br;
	v[4] = bl;
	v[5] = tl;
	quad_hits++;
	return 1;
}

/* GR_Text_Draw_Transformed (0xea9e60) for one line holding one character, called with line separation -1 and
 * width -1 by F_DrawTextTransformed. 0: not handled, nothing done. */
static int glyph(const RV *args, int fault) {
	if ((args[2].kind & 0x00ffffff) != 1) { letter_glyph_reject[5]++; return 0; }
	for (int i = 0; i < 6; i++)
		if (i != 2 && (args[i].kind & 0x00ffffff) != 0) { letter_glyph_reject[6]++; return 0; }
	int use_quad = quad_installed && !letter_quad_ab_off;
	unsigned line[2];
	uint8_t *font;
	float x, y, xs, ys, angle;
	if (use_quad) {
		uintptr_t ref_ptr;
		memcpy(&ref_ptr, &args[2].value, 4);
		const char *text = ref_ptr ? *(const char *const *)ref_ptr : NULL;
		if (!text || !text[0]) { letter_glyph_reject[0]++; return 0; }
		unsigned ch;
		if ((uint8_t)text[0] < 0x80u) {
			if (text[1] != '\0') { letter_glyph_reject[0]++; return 0; }
			ch = (unsigned)(uint8_t)text[0];
		} else {
			if (utf8_length(text) != 1) { letter_glyph_reject[0]++; return 0; }
			const char *p = text;
			ch = utf8_char(&p);
		}
		line[0] = ch; line[1] = 0;
		if (!ch || ch == '\n' || ch == '\r') { letter_glyph_reject[1]++; return 0; }
		int fid = *fontid;
		if (fid < 0 || fid >= *font_number) { letter_glyph_reject[2]++; return 0; }
		font = font_items->items[fid];
		if (!font) { letter_glyph_reject[2]++; return 0; }
		if (font[0xef]) { letter_glyph_reject[3]++; return 0; } /* SDF: Font_Start_Rendering_SDF, shadows */
		x = (float)args[0].value; y = (float)args[1].value;
		xs = (float)args[3].value; ys = (float)args[4].value;
		angle = (float)args[5].value;
		*thefont = font;
		FontCache *fc = font_cache_get(font);
		float sn, cs;
		int angle_zero = fbits(angle) == 0;
		if (angle_zero) {
			sn = 0.0f;
			cs = 1.0f;
		} else {
			float a = angle * 3.1415927410125732f;
			a = a / 180.0f;
			((sincos_fn)*sincos_slot)(a, &sn, &cs);
		}
		int va = *valign;
		if (va == 2 || va == 1) {
			int sep = cached_line_height(fc, font);
			float h = (float)sep, cy = cs * ys, sy = sn * ys;
			float down_y = cy * h, down_x = sy * h; /* s26, s28 */
			if (va == 2) {
				float n = 1.0f;
				x = x - n * down_x;
				y = y - n * down_y;
			} else {
				float n = 1.0f, hx = down_x * n, hy = down_y * n;
				x = x - hx * 0.5f;
				y = y - hy * 0.5f;
			}
		}
		float fx = rd_f32(font, 0xe0) * xs, fy = rd_f32(font, 0xe4) * ys;
		float off = 0.0f;
		int ha = *halign;
		if (ha == 1) {
			float w = (float)text_width(font, line, 0.0f);
			w = w * xs;
			off = w * -0.5f;
		} else if (ha == 2) {
			float w = (float)text_width(font, line, 0.0f);
			off = -(w * xs);
		}
		unsigned colour = *draw_color;
		float alpha = (float)(*draw_alpha) / 255.0f;
		float dx, dy;
		if (angle_zero && ha == 0) {
			dx = x + 0.0f;
			dy = y + 0.0f;
		} else {
			dx = x + cs * off;
			dy = y + (-sn) * off;
			dx = dx + sn * 0.0f;
			dy = dy + cs * 0.0f;
		}
		if (fault)
			dx = nextafterf(dx, INFINITY);
		if (try_sprite_quad(fc, font, dx, dy, ch, fx, fy, angle, colour, alpha))
			return 1;
		quad_ds++;
		draw_string(font, dx, dy, line, fx, fy, angle, colour, alpha);
		return 1;
	}
	/* F_DrawTextTransformed's argument order: the string first, then x, y, xscale, yscale, angle */
	const char *text = get_string(args, 2);
	if (!text || utf8_length(text) != 1) { letter_glyph_reject[0]++; return 0; }
	const char *p = text;
	line[0] = utf8_char(&p); line[1] = 0;
	if (!line[0] || line[0] == '\n' || line[0] == '\r') { letter_glyph_reject[1]++; return 0; }
	if (!font_exists(*fontid)) { letter_glyph_reject[2]++; return 0; }
	font = font_data(*fontid);
	if (!font || font[0xef]) { letter_glyph_reject[3]++; return 0; } /* SDF: Font_Start_Rendering_SDF, shadows */
	x = get_float(args, 0); y = get_float(args, 1); xs = get_float(args, 3); ys = get_float(args, 4);
	angle = get_float(args, 5);
	*thefont = font;
	float a = angle * 3.1415927410125732f;
	a = a / 180.0f;
	float sn, cs;
	((sincos_fn)*sincos_slot)(a, &sn, &cs);
	int sep = text_height(font, letter_m);
	float h = (float)sep, cy = cs * ys, sy = sn * ys;
	float down_y = cy * h, down_x = sy * h; /* s26, s28 */
	int va = *valign;
	if (va == 2) {
		float n = 1.0f;
		x = x - n * down_x;
		y = y - n * down_y;
	} else if (va == 1) {
		float n = 1.0f, hx = down_x * n, hy = down_y * n;
		x = x - hx * 0.5f;
		y = y - hy * 0.5f;
	}
	float fx = *(float *)(font + 0xe0) * xs, fy = *(float *)(font + 0xe4) * ys;
	float off = 0.0f;
	int ha = *halign;
	if (ha == 1) {
		float w = (float)text_width(font, line, 0.0f);
		w = w * xs;
		off = w * -0.5f;
	} else if (ha == 2) {
		float w = (float)text_width(font, line, 0.0f);
		off = -(w * xs);
	}
	unsigned colour = get_colour();
	float alpha = get_alpha();
	float dx = x + cs * off, dy = y + (-sn) * off;
	dx = dx + sn * 0.0f;
	dy = dy + cs * 0.0f;
	if (fault)
		dx = nextafterf(dx, INFINITY);
	quad_ds++;
	draw_string(font, dx, dy, line, fx, fy, angle, colour, alpha);
	return 1;
}

static int same_capture(const Capture *a, const Capture *b) {
	if (a->overflow || b->overflow || a->n != b->n)
		return 0;
	for (int i = 0; i < a->n; i++) {
		const Submit *x = &a->s[i], *y = &b->s[i];
		if (x->prim != y->prim || x->tex != y->tex || x->stride != y->stride || x->count != y->count ||
				memcmp(x->bytes, y->bytes, x->stride * x->count))
			return 0;
	}
	return 1;
}

static void verify(const RV *args, void (*original)(void *), void *ctx) {
	Capture *native = &capture_a, *gml = &capture_b;
	void *font_before = *thefont;
	float col_alpha_before = col_array_alpha ? *col_array_alpha : 0.0f;
	uint32_t unmarked_before[4], marked_before[4];
	if (unmarked_col_array) memcpy(unmarked_before, unmarked_col_array, sizeof(unmarked_before));
	if (marked_col_array) memcpy(marked_before, marked_col_array, sizeof(marked_before));
	unsigned qh_before = quad_hits;
	memset(native, 0, sizeof(*native)); memset(gml, 0, sizeof(*gml));
	capturing = native; capture_scratch = 1;
	int handled = glyph(args, letter_glyph_fault);
	capture_close(native);
	void *font_native = *thefont;
	*thefont = font_before;
	if (col_array_alpha) *col_array_alpha = col_alpha_before;
	if (unmarked_col_array) memcpy(unmarked_col_array, unmarked_before, sizeof(unmarked_before));
	if (marked_col_array) memcpy(marked_col_array, marked_before, sizeof(marked_before));
	capturing = gml; capture_scratch = 0;
	original(ctx);
	capture_close(gml);
	capturing = NULL;
	if (!handled) { letter_glyph_unverified++; return; }
	letter_glyph_verified++;
	if (quad_hits != qh_before) quad_verify_hits++;
	letter_glyph_quads += gml->n;
	if (font_native != *thefont || !same_capture(native, gml)) {
		if (letter_glyph_mismatch++ < 8) {
			debugPrintf("[LETTERGLYPH] mismatch: %d/%d quads, font %p/%p, text kind %u\n", native->n, gml->n,
				font_native, *thefont, args[2].kind);
			for (int i = 0; i < native->n && i < gml->n; i++)
				for (int k = 0; k < native->s[i].stride * native->s[i].count && k < MAX_BYTES; k += 4)
					if (memcmp(native->s[i].bytes + k, gml->s[i].bytes + k, 4)) {
						uint32_t u, v; memcpy(&u, native->s[i].bytes + k, 4); memcpy(&v, gml->s[i].bytes + k, 4);
						debugPrintf("[LETTERGLYPH]   quad %d byte %d: %08x vs %08x\n", i, k, u, v);
						break;
					}
		}
	}
}

/* 1: drawn (natively, or by `original` in verify mode). 0: the caller runs the original. */
int letter_glyph_draw(const RV *args, void (*original)(void *), void *ctx) {
	if (!installed || !letter_glyph || letter_ab_off)
		return 0;
	if (letter_glyph_verify) {
		verify(args, original, ctx);
		return 1;
	}
	uint64_t t0 = letter_timing ? NOW() : 0;
	int r = glyph(args, 0);
	if (letter_timing && r) { letter_glyph_time[R_NATIVE] += NOW() - t0; letter_glyph_time_n[R_NATIVE]++; }
	if (r) letter_glyph_native++; else letter_glyph_fallback++;
	return r;
}

/* ---- letterGlow=2: the glow of highlighted dialogue letters in one batch ----
 *
 * The game's glow is draw_text_scaled_glow_ext(x, y, letter, 2, 2, c_purple, alpha) -> draw_text_glow_ext(x,
 * y + font_yoffset * font_scale * 2, letter, 2, 2 * font_scale, c_purple, alpha): it saves the draw colour and alpha,
 * sets c_purple (0x800080) and the alpha, draws the letter 12 times with draw_text_transformed at scale
 * 2 * font_scale, angle 0, offset lengthdir(r, a) for r = 1 (a = 0, 45, ... 315) and r = 2 (a = 0, 90, 180, 270), and
 * restores colour and alpha. All 12 quads already land in one vertex batch (same glyph texture), so the GPU side is
 * one draw; the ~300 us per letter are the 12 runner text calls (argument getters, Split_TextBlock's heap buffer and
 * line node, the font lookup, Draw_String_Transformed, CSprite::Draw).
 *
 * Here: the same colour/alpha handling and the same 12 positions (the runner's lengthdir, the same double adds), but
 * only the first copy goes through the text path (glyph(), the native single-glyph call). Its 6 vertices are read
 * back from the runner's vertex buffer, and the other 11 copies are written as translated copies of them with one
 * Graphics::AllocVerts, in the game's order. Texture, UVs, colour, depth and blending are the runner's; positions
 * can differ from the game's own computation by float rounding (exp_letterglowverify measures it). If the first
 * copy's vertices can't be identified (nothing drawn, or the count check is ambiguous) the other copies go through
 * glyph() one by one. At draw alpha 0 (a fading highlight's fx_scale reaching 0) nothing is drawn: 12 fully
 * transparent quads. No variable is written and no random is called: the script didn't either.
 *
 * exp_letterglowverify: every glow is drawn the cheap way and also run through the game's script with its vertex
 * submissions captured into scratch memory (not drawn); the vertex streams are compared (texture, primitive, format,
 * count; colour, depth and UVs byte for byte; positions within 1/1024 px). exp_letterglowverifyfault: copy 5 drawn
 * 1/64 px off (negative control). */
static int *cur_count, *last_prim, *last_vsize;
static void **last_tex;
static uint8_t **src_verts;
typedef void ABI (*set_int_fn)(int);
typedef void ABI (*set_float_fn)(float);
static set_int_fn set_colour;
static set_float_fn set_alpha;
static double glow_dx[12], glow_dy[12];
static int glow_installed;
int letter_glow_verify, letter_glow_fault;
unsigned letter_glow_cheap_n, letter_glow_cheap_slow, letter_glow_cheap_zero, letter_glow_cheap_fallback;
unsigned letter_glow_verified, letter_glow_vmismatch, letter_glow_vunverified;
float letter_glow_vmaxerr;

static RV real_rv(double v) { RV r = { v, 0, 0 }; return r; }

/* 0: not handled, nothing drawn and the draw state unchanged. */
static int glow_cheap(const RV *a, const RV *fs, const RV *yo, int skip_zero) {
	for (int i = 0; i < 7; i++)
		if (i != 2 && (a[i].kind & 0x00ffffff) != 0) return 0;
	if ((a[2].kind & 0x00ffffff) != 1 || (fs->kind & 0x00ffffff) != 0 || (yo->kind & 0x00ffffff) != 0) return 0;
	if (a[3].value != 2.0) return 0; /* the repeat count the offsets were computed for */
	double c = a[5].value;
	if (!(c >= 0 && c <= 0xffffff) || c != (double)(int)c) return 0;
	/* draw_text_scaled_glow_ext's arguments to draw_text_glow_ext, in GML evaluation order */
	double y = a[1].value + (yo->value * fs->value) * a[4].value;
	double s = a[4].value * fs->value;
	RV g[6] = { real_rv(a[0].value + glow_dx[0]), real_rv(y + glow_dy[0]), a[2], real_rv(s), real_rv(s), real_rv(0) };
	unsigned old_colour = get_colour();
	float old_alpha = get_alpha();
	set_colour((int)c);
	set_alpha((float)a[6].value);
	if (skip_zero && get_alpha() == 0.0f) {
		set_alpha(old_alpha); set_colour((int)old_colour);
		letter_glow_cheap_zero++;
		return 1;
	}
	int c0 = *cur_count;
	if (!glyph(g, 0)) {
		set_alpha(old_alpha); set_colour((int)old_colour);
		return 0;
	}
	int c1 = *cur_count;
	float x0 = (float)g[0].value, y0 = (float)g[1].value;
	if (*last_prim == 4 && *last_vsize == VSTRIDE && c1 >= 6 && (c1 == c0 + 6 || (c1 == 6 && c0 != 6))) {
		uint8_t quad[6 * VSTRIDE];
		memcpy(quad, *src_verts + (c1 - 6) * VSTRIDE, sizeof(quad));
		uint8_t *p = alloc_verts(4, *last_tex, VSTRIDE, 66);
		for (int k = 1; k < 12; k++) {
			float dx = (float)(a[0].value + glow_dx[k]) - x0, dy = (float)(y + glow_dy[k]) - y0;
			if (letter_glow_fault && k == 5) dx += 1.0f / 64;
			for (int v = 0; v < 6; v++, p += VSTRIDE) {
				const uint8_t *q = quad + v * VSTRIDE;
				float vx, vy;
				memcpy(&vx, q, 4); memcpy(&vy, q + 4, 4);
				vx += dx; vy += dy;
				memcpy(p, &vx, 4); memcpy(p + 4, &vy, 4);
				memcpy(p + 8, q + 8, VSTRIDE - 8);
			}
		}
	} else {
		for (int k = 1; k < 12; k++) {
			g[0] = real_rv(a[0].value + glow_dx[k]); g[1] = real_rv(y + glow_dy[k]);
			glyph(g, 0);
		}
		letter_glow_cheap_slow++;
	}
	set_alpha(old_alpha);
	set_colour((int)old_colour);
	letter_glow_cheap_n++;
	return 1;
}

static int glow_compare(const Capture *a, const Capture *b, float *maxerr) {
	if (a->overflow || b->overflow) return 0;
	int ia = 0, ib = 0, va = 0, vb = 0;
	for (;;) {
		while (ia < a->n && va >= a->s[ia].count) { ia++; va = 0; }
		while (ib < b->n && vb >= b->s[ib].count) { ib++; vb = 0; }
		if (ia >= a->n || ib >= b->n) return ia >= a->n && ib >= b->n;
		const Submit *x = &a->s[ia], *y = &b->s[ib];
		if (x->prim != y->prim || x->tex != y->tex || x->stride != VSTRIDE || y->stride != VSTRIDE) return 0;
		const uint8_t *p = x->bytes + va * VSTRIDE, *q = y->bytes + vb * VSTRIDE;
		for (int i = 0; i < 2; i++) {
			float u, v; memcpy(&u, p + 4 * i, 4); memcpy(&v, q + 4 * i, 4);
			float e = fabsf(u - v);
			if (!(e <= 1.0f / 1024)) return 0;
			if (e > *maxerr) *maxerr = e;
		}
		if (memcmp(p + 8, q + 8, VSTRIDE - 8)) return 0;
		va++; vb++;
	}
}

/* letterGlow=2, called with draw_text_scaled_glow_ext's 7 arguments and global.font_scale / font_yoffset. 1: drawn
 * (in verify mode: drawn the cheap way, and `original` run into scratch for the comparison). 0: the caller runs the
 * game's script. */
int letter_glow_cheap(const RV *args, const RV *font_scale, const RV *font_yoffset, void (*original)(void *), void *ctx) {
	if (!installed || !glow_installed)
		return 0;
	if (!letter_glow_verify) {
		if (glow_cheap(args, font_scale, font_yoffset, 1)) return 1;
		letter_glow_cheap_fallback++;
		return 0;
	}
	Capture *cheap = &capture_a, *gml = &capture_b;
	memset(cheap, 0, sizeof(*cheap)); memset(gml, 0, sizeof(*gml));
	void *font_before = *thefont;
	unsigned colour_before = get_colour();
	float alpha_before = get_alpha();
	capturing = cheap; capture_scratch = 0;
	int handled = glow_cheap(args, font_scale, font_yoffset, 0);
	capture_close(cheap);
	void *font_cheap = *thefont;
	unsigned colour_cheap = get_colour();
	float alpha_cheap = get_alpha();
	*thefont = font_before;
	capturing = gml; capture_scratch = 1;
	original(ctx);
	capture_close(gml);
	capturing = NULL;
	if (!handled) {
		/* the original ran into scratch only: draw it for real */
		original(ctx);
		letter_glow_vunverified++;
		return 1;
	}
	letter_glow_verified++;
	float err = 0;
	int same = glow_compare(cheap, gml, &err) && font_cheap == *thefont && colour_cheap == get_colour() &&
		alpha_cheap == get_alpha() && colour_cheap == colour_before && alpha_cheap == alpha_before;
	if (same) {
		if (err > letter_glow_vmaxerr) letter_glow_vmaxerr = err;
	} else if (letter_glow_vmismatch++ < 8) {
		int na = 0, nb = 0;
		for (int i = 0; i < cheap->n; i++) na += cheap->s[i].count;
		for (int i = 0; i < gml->n; i++) nb += gml->s[i].count;
		debugPrintf("[LETTERGLOW] verify mismatch: %d/%d submissions, %d/%d vertices, overflow %d/%d, colour %08x/%08x, "
			"alpha %.3f/%.3f, font %p/%p\n", cheap->n, gml->n, na, nb, cheap->overflow, gml->overflow, colour_cheap,
			get_colour(), alpha_cheap, get_alpha(), font_cheap, *thefont);
	}
	return 1;
}

static int glow_install(void) {
#define GRESOLVE(v, t, n) do { v = (t)so_symbol(&yoyoloader_mod, n); if (!v) return 0; } while (0)
	typedef float ABI (*lengthdir_fn)(float, float);
	lengthdir_fn ldx, ldy;
	GRESOLVE(ldx, lengthdir_fn, "_Z17YYGML_lengthdir_xff");
	GRESOLVE(ldy, lengthdir_fn, "_Z17YYGML_lengthdir_yff");
	GRESOLVE(set_colour, set_int_fn, "_Z21YYGML_draw_set_colouri");
	GRESOLVE(set_alpha, set_float_fn, "_Z20YYGML_draw_set_alphaf");
	GRESOLVE(alloc_verts, alloc_verts_fn, "_ZN8Graphics10AllocVertsE9ePrimTypePvii");
	GRESOLVE(cur_count, int *, "g_CurrentVertexCount");
	GRESOLVE(last_prim, int *, "g_LastPrimType");
	GRESOLVE(last_vsize, int *, "g_LastVertexSize");
	GRESOLVE(last_tex, void **, "g_pLastTexture");
	GRESOLVE(src_verts, uint8_t **, "SrcVerts");
#undef GRESOLVE
	/* draw_text_glow_ext's loops: radius r = 1, 2; angle from 0 while < 360, step 45 * r */
	int k = 0;
	for (int r = 1; r <= 2; r++)
		for (int angle = 0; angle < 360; angle += 45 * r, k++) {
			glow_dx[k] = (double)ldx((float)r, (float)angle);
			glow_dy[k] = (double)ldy((float)r, (float)angle);
		}
	letter_glow_verify = exp_flag("letterglowverify");
	letter_glow_fault = letter_glow_verify && exp_flag("letterglowverifyfault");
	glow_installed = k == 12;
	return glow_installed;
}

/* exp_lettertime around the original text call */
void letter_glyph_text_begin(void) { in_text = letter_timing; }
void letter_glyph_text_end(uint64_t us) {
	if (in_text) { letter_glyph_time[R_TEXT] += us; letter_glyph_time_n[R_TEXT]++; }
	in_text = 0;
}

static int quad_install(uintptr_t f_text) {
#define QRESOLVE(v, t, n) do { v = (t)so_symbol(&yoyoloader_mod, n); if (!v) return 0; } while (0)
	uintptr_t ds = (uintptr_t)draw_string, cs_draw, tex_draw, get_glyph;
	QRESOLVE(cs_draw, uintptr_t, "_ZN7CSprite4DrawEffffffjf");
	QRESOLVE(tex_draw, uintptr_t, "_Z15GR_Texture_DrawP12YYTPageEntryfffffffjf");
	QRESOLVE(get_glyph, uintptr_t, "_ZN7CFontGM8GetGlyphEib");
	/* Confirm the exact analyzed runner functions and unhooked prologues before bypassing them. */
	if (f_text - ds != 0xddddf8 - 0xd7466c || *(uint32_t *)ds != 0xe92d4ff0)
		return 0;
	if (f_text - cs_draw != 0xddddf8 - 0xd615b0 || *(uint32_t *)cs_draw != 0xe92d4ff0)
		return 0;
	if (tex_draw - f_text != 0xeb03e8 - 0xddddf8 || *(uint32_t *)tex_draw != 0xe92d4ff0)
		return 0;
	if (f_text - get_glyph != 0xddddf8 - 0xd716b0 || *(uint32_t *)get_glyph != 0xe92d4bf0)
		return 0;
	QRESOLVE(alloc_verts, alloc_verts_fn, "_ZN8Graphics10AllocVertsE9ePrimTypePvii");
	QRESOLVE(font_number, const int *, "_ZN9Font_Main6numberE");
	QRESOLVE(font_items, const PtrArray *, "_ZN9Font_Main5itemsE");
	QRESOLVE(num_sprites, const int *, "g_NumberOfSprites");
	QRESOLVE(sprite_items, const PtrArray *, "g_SpriteItems");
	QRESOLVE(runner_profile, const uint8_t *, "g_bProfile");
	QRESOLVE(ignore_cull, const uint8_t *, "_ZN7CSprite13ms_ignoreCullE");
	QRESOLVE(gr_depth, const float *, "GR_Depth");
	QRESOLVE(current_matrix, const float *, "m_CurrentMatrix");
	QRESOLVE(view_frustum_dirty, const uint8_t *, "_ZN8Graphics18m_ViewFrustumDirtyE");
	QRESOLVE(view_frustum, const float *const *, "_ZN8Graphics13m_ViewFrustumE");
	QRESOLVE(get_view_frustum, frustum_fn, "_ZN8Graphics14GetViewFrustumEv");
	QRESOLVE(tex_numb, const int *, "tex_numb");
	QRESOLVE(tex_textures, const PtrArray *, "tex_textures");
	QRESOLVE(tex_load_man, const uint8_t *const *, "g_pTexLoadMan");
	QRESOLVE(num_tex_groups, const int *, "g_NumTextureGroupInfo");
	QRESOLVE(tex_groups, const uint8_t *const *, "g_TextureGroupInfo");
	QRESOLVE(gr_texture_get, tex_get_fn, "_Z14GR_Texture_Getibbbb");
	QRESOLVE(get_colour_array, col_array_fn, "_ZN8Graphics14GetColourArrayEjf");
	QRESOLVE(col_array_alpha, float *, "ColArrayAlpha");
	QRESOLVE(unmarked_col_array, uint32_t *, "UnMarkedColArray");
	QRESOLVE(marked_col_array, uint32_t *, "MarkedColArray");
	QRESOLVE(mark_verts, const uint8_t *, "g_MarkVerts");
	QRESOLVE(draw_color, const uint32_t *, "Draw_Color");
	QRESOLVE(draw_alpha, const uint32_t *, "Draw_Alpha");
#undef QRESOLVE
	letter_quad_ab = exp_flag("letterquadab");
	quad_installed = 1;
	return 1;
}

void letter_glyph_report(int frames) {
	if (!installed || frames <= 0)
		return;
	if (letter_ab && letter_draw_window)
		debugPrintf("[LETTERAB] %.1f per frame letter Draws, lines %u filled %u hits | A/B: %s\n",
			(float)letter_draw_window / frames, letter_line_fills, letter_line_hits, letter_ab_off ? "off" : "on");
	letter_draw_window = letter_line_fills = letter_line_hits = 0;
	extern int letter_cache_verify;
	extern unsigned letter_cache_checked, letter_cache_mismatch;
	if (letter_cache_verify)
		debugPrintf("[LETTERCACHE] verify: %u cached lookups checked, %u mismatches (totals)\n", letter_cache_checked,
			letter_cache_mismatch);
	if (letter_glyph_native || letter_glyph_fallback)
		debugPrintf("[LETTERGLYPH] native %.1f (quad %.1f ds %.1f cull %u sp %u tex %u) fallback %.1f per frame "
			"(rejects len %u nl %u font %u sdf %u sprite %u; qrej %u %u %u %u %u %u %u %u %u %u)%s%s\n",
			(float)letter_glyph_native / frames, (float)quad_hits / frames, (float)quad_ds / frames, quad_culled,
			quad_space, quad_texcall, (float)letter_glyph_fallback / frames, letter_glyph_reject[0],
			letter_glyph_reject[1], letter_glyph_reject[2], letter_glyph_reject[3], letter_glyph_reject[4],
			quad_reject[0], quad_reject[1], quad_reject[2], quad_reject[3], quad_reject[4], quad_reject[5],
			quad_reject[6], quad_reject[7], quad_reject[8], quad_reject[9],
			letter_ab_off ? " (A/B: off)" : "",
			letter_quad_ab ? (letter_quad_ab_off ? " | quad A/B: off" : " | quad A/B: on") : "");
	if (letter_glyph_verify)
		debugPrintf("[LETTERGLYPH] verify: %u calls compared (%u direct-quad, %u quads), %u mismatches, %u not handled "
			"(totals; rejects %u %u %u %u %u %u %u; qrej %u %u %u %u %u %u %u %u %u %u)%s\n",
			letter_glyph_verified, quad_verify_hits, letter_glyph_quads, letter_glyph_mismatch, letter_glyph_unverified,
			letter_glyph_reject[0], letter_glyph_reject[1], letter_glyph_reject[2], letter_glyph_reject[3],
			letter_glyph_reject[4], letter_glyph_reject[5], letter_glyph_reject[6],
			quad_reject[0], quad_reject[1], quad_reject[2], quad_reject[3], quad_reject[4], quad_reject[5],
			quad_reject[6], quad_reject[7], quad_reject[8], quad_reject[9],
			letter_glyph_fault ? " | fault on" : "");
	if (letter_timing) {
		static const char *const names[NR] = { "split", "drawstring", "allocverts", "getglyph", "free", "flush",
			"text(orig)", "text(native)" };
		for (int i = 0; i < NR; i++)
			if (letter_glyph_time_n[i])
				debugPrintf("[LETTERTIME] %-12s %7.1f calls/frame %6.2f us each %6.3f ms/frame\n", names[i],
					(float)letter_glyph_time_n[i] / frames, (double)letter_glyph_time[i] / letter_glyph_time_n[i],
					letter_glyph_time[i] / 1000.0 / frames);
		memset(letter_glyph_time, 0, sizeof(letter_glyph_time));
		memset(letter_glyph_time_n, 0, sizeof(letter_glyph_time_n));
	}
	letter_glyph_native = letter_glyph_fallback = 0;
	quad_hits = quad_ds = quad_culled = quad_space = quad_texcall = 0;
	memset(letter_glyph_reject, 0, sizeof(letter_glyph_reject));
	memset(quad_reject, 0, sizeof(quad_reject));
	if (letter_ab)
		letter_ab_off = !letter_ab_off;
	if (letter_quad_ab)
		letter_quad_ab_off = !letter_quad_ab_off;
}

int letter_glyph_install(void *(*entry_hook)(uintptr_t entry, void *replacement)) {
	if (installed)
		return 1;
#define RESOLVE(v, t, n) do { v = (t)so_symbol(&yoyoloader_mod, n); if (!v) return 0; } while (0)
	uintptr_t f_text, gr_text;
	RESOLVE(f_text, uintptr_t, "_Z21F_DrawTextTransformedR6RValueP9CInstanceS2_iPS_");
	RESOLVE(gr_text, uintptr_t, "_Z24GR_Text_Draw_TransformedffPKciifff");
	/* the runner this was read from: both entries at their offsets, the same prologues */
	if (f_text < 0xddddf8 || gr_text - f_text != 0xea9e60 - 0xddddf8 || *(uint32_t *)f_text != 0xe92d4bf0 ||
			*(uint32_t *)gr_text != 0xe92d4ff0 || *(uint32_t *)(gr_text + 0x10) != 0xe24dd038)
		return 0;
	uintptr_t bias = f_text - 0xddddf8;
	/* the "M" literal GR_Text_Draw_Transformed passes to TextHeight (ldr r1, [pc, #0x358]; add r1, pc, r1) */
	uint32_t ldr = *(uint32_t *)(gr_text + 0xf0), add = *(uint32_t *)(gr_text + 0xf4);
	if (ldr != 0xe59f1358 || add != 0xe08f1001)
		return 0;
	letter_m = (const unsigned *)(gr_text + 0xf4 + 8 + *(uint32_t *)(gr_text + 0xf0 + 8 + 0x358));
	/* a char "M" passed as unsigned * (unaligned); TextHeight only reads the font's fields */
	if (((const char *)letter_m)[0] != 'M' || ((const char *)letter_m)[1] != 0)
		return 0;
	RESOLVE(get_string, getstr_fn, "_Z11YYGetStringPK6RValuei");
	RESOLVE(get_float, getfloat_fn, "_Z10YYGetFloatPK6RValuei");
	RESOLVE(utf8_length, strlen8_fn, "utf8_strlen");
	RESOLVE(utf8_char, extract_fn, "utf8_extract_char");
	RESOLVE(font_exists, int_int_fn, "_Z11Font_Existsi");
	RESOLVE(font_data, fontdata_fn, "_Z9Font_Datai");
	RESOLVE(text_height, height_fn, "_ZN7CFontGM10TextHeightEPj");
	RESOLVE(text_width, width_fn, "_ZN7CFontGM9TextWidthEPjf");
	RESOLVE(get_colour, colour_fn, "_Z17GR_Draw_Get_Colorv");
	RESOLVE(get_alpha, alpha_get_fn, "_Z17GR_Draw_Get_Alphav");
	RESOLVE(draw_string, dst_fn, "_ZN7CFontGM23Draw_String_TransformedEffPjfffjf");
	RESOLVE(fontid, int *, "_ZN13Graphics_Text6fontidE");
	RESOLVE(halign, int *, "_ZN13Graphics_Text6halignE");
	RESOLVE(valign, int *, "_ZN13Graphics_Text6valignE");
	RESOLVE(thefont, void **, "_ZN13Graphics_Text7thefontE");
	if (!(sincos_slot = so_got_slot(&yoyoloader_mod, "sincosf")) || !*sincos_slot)
		return 0;
	(void)bias;
	letter_glyph_verify = exp_flag("letterglyphverify");
	letter_glyph_fault = letter_glyph_verify && exp_flag("letterglyphverifyfault");
	int timing = exp_flag("lettertime"); // letter_timing itself is set later in the boot
	if (!exp_flag("letterquad0") && !quad_install(f_text))
		debugPrintf("letter quad: direct quad NOT installed\n");
	if (!glow_install())
		debugPrintf("letter glow: cheap glow NOT installed\n");
	if (letter_glyph_verify || timing || letter_glow_verify) {
		uintptr_t av;
		RESOLVE(av, uintptr_t, "_ZN8Graphics10AllocVertsE9ePrimTypePvii");
		if (!(orig_alloc_verts = entry_hook(av, alloc_verts_hook))) {
			letter_glyph_verify = letter_glow_verify = 0;
			return 0;
		}
	}
	if (timing) {
		uintptr_t s, d, g, f, fl;
		RESOLVE(s, uintptr_t, "_Z15Split_TextBlockPKciP11TStringList");
		RESOLVE(g, uintptr_t, "_ZN7CFontGM8GetGlyphEib");
		RESOLVE(f, uintptr_t, "_ZN13MemoryManager4FreeEPKvb");
		RESOLVE(fl, uintptr_t, "_ZN8Graphics5FlushEv");
		d = (uintptr_t)draw_string;
		orig_split = entry_hook(s, split_timed);
		orig_get_glyph = entry_hook(g, glyph_timed);
		orig_free = entry_hook(f, free_timed);
		orig_flush = entry_hook(fl, flush_timed);
		orig_draw_string = entry_hook(d, draw_string_timed);
		debugPrintf("letter glyph timers: split %p drawstring %p getglyph %p free %p flush %p\n", orig_split,
			orig_draw_string, orig_get_glyph, orig_free, orig_flush);
	}
#undef RESOLVE
	installed = 1;
	return 1;
}
