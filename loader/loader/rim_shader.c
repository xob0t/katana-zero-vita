/*
 * rim_shader.c
 *
 * Exact 1-pass fragment shader replacement for gml_Script_draw_rim_shading_surface (APK 1.1.10) when
 * shading_type == 1 (standard single-sprite actors and props: obj_player, obj_receptionist, furniture,
 * enemies, etc.).
 *
 * The game's draw_rim_shading_surface renders rim lighting in three passes per object:
 *   1. surface_set_target(global.my_shader[_big]), clear (0, 0, cell_w*4, cell_h) to opaque black
 *      (spr_whitepixel, c_black, alpha 1), then draw the sprite into one slot per light (bm_normal; plus
 *      a second pass with light_col/light_alpha if light_alpha > 0 && !light.darklight).
 *   2. gpu_set_blendmode(bm_subtract, which in GMS2 APK 1.1.10 is GL_ZERO / GL_ONE_MINUS_SRC_COLOR
 *      RGB and GL_ZERO / GL_ONE_MINUS_SRC_ALPHA alpha with GL_FUNC_ADD): for each light, loop
 *      dist = rim_width down to 0 (inclusive) multiplying the surface by (1 - src) with the sprite
 *      shifted by lengthdir(dist, point_direction(l.x, l.y, orig_x, orig_y - 32)) and alpha stepping
 *      down by batch_rim_alpha[i] / rim_width.
 *   3. surface_reset_target(), gpu_set_blendmode(bm_add): for each light, repeat int(5 * arg1) times
 *      draw_surface_part_ext(surf, i * cell_w, 0, cell_w, cell_h, draw_x, draw_y, 2, 2, light.color,
 *      out_alpha).
 *
 * On Vita, surface_set_target + surface_reset_target breaks the libgxm scene twice per lit object:
 * room_motel_0 with 8 lit objects submits 18 GPU scenes/frame, holding idle FPS at 55-57 (52-54 in
 * dialogue) despite 10 ms CPU.
 *
 * This hook evaluates Pass 1 + Pass 2 + Pass 3 directly in one fragment shader per light onto the
 * current render target with GL_ONE, GL_ONE additive blending (0 extra GPU scenes, 0 extra VRAM,
 * 0 surface switches, and folding the repeat(5) additive blits into one quad per light). Every 8-bit
 * RGBA8 blend step and pre-blend fragment output matches the offscreen surface's rounding
 * (floor(v * 255 + 0.5) / 255), Pass 2 offsets snap to SGX543's 1/16-pixel subpixel grid with
 * top-left fill-rule bounds, and the sprite is sampled at logical 1x pixel centers to match the 1x
 * surface + 2x GL_NEAREST blit bit-for-bit.
 *
 * Falls back to the original script whenever shading_type != 1, image_angle != 0, |dir| != 1,
 * batch_count > 4, rim_width outside (0, 8], non-plain or cropped-scaled TPE, sprite larger than its
 * cell, surface missing, or non-default render state (active user shader, non-normal blend, etc.).
 *
 * Switches:
 *   exp_rimshader0      - disable (original draw_rim_shading_surface)
 *   exp_rimshaderab     - alternate shader / original every report window (debugMode)
 *   exp_rimshaderverify - every 60th handled call, compare original vs shader delta into an RGBA8
 *                         FBO pixel-by-pixel on the sprite's screen box ([RIMSHADER] verify)
 */

#include <vitasdk.h>
#include <vitaGL.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main.h"
#include "so_util.h"
#include "hooks.h"
#include "katana_internal.h"

#define ABI __attribute__((pcs("aapcs")))
#define SYM(name) so_symbol(&yoyoloader_mod, name)
#define KIND(v) ((v)->kind & 0xffffffu)

typedef gml_rvalue RV;
typedef RV *ABI (*script_fn)(void *self, void *other, RV *result, int argc, RV **args);
typedef RV *ABI (*var_ref_fn)(void *inst, int id);
typedef void ABI (*var_get_fn)(const RV *inst, int id, int index, RV *out, int a, int b);
typedef void ABI (*var_set_fn)(void *inst, int id, int index, RV *val);
typedef void ABI (*free_rv_fn)(RV *v);
typedef int ABI (*bool_rv_fn)(const RV *v);
typedef double ABI (*real_rv_fn)(const RV *v);
typedef float ABI (*pdir_fn)(float x1, float y1, float x2, float y2);
typedef float ABI (*ldir_fn)(float len, float dir);
typedef void *ABI (*tex_get_fn)(int tp, int a, int b, int c, int d);
typedef void *(*surf_get_fn)(int id);
typedef int (*surf_int_fn)(int id);
typedef void (*void_fn)(void);

typedef struct {
	uint32_t pad;
	uint8_t **items;
} PtrArray;

extern int debugMode;

static script_fn orig_rim;
static var_get_fn var_get;
static var_set_fn var_set;
static free_rv_fn free_rv;
static bool_rv_fn bool_rv;
static real_rv_fn real_rv;
static pdir_fn yygml_point_dir;
static ldir_fn yygml_ldir_x, yygml_ldir_y;
static tex_get_fn gr_texture_get;
static surf_get_fn gr_surface_get;
static surf_int_fn surf_width, surf_height;
static void_fn graphics_flush;

static void **g_global;
static const double *g_epsilon;
static const uint32_t *id_hash;
static const int *num_sprites;
static const PtrArray *sprite_items;
static const int *tex_numb;
static const PtrArray *tex_textures;
static const uint8_t *const *tex_load_man;
static const int *num_tex_groups;
static const uint8_t *const *tex_groups;
static const float *current_matrix;
static const float *gr_depth;
static const int *app_surface;
static const int *current_targets;
static const uint8_t *render_states;
static void **active_shader, **next_shader;
static const int *native_shader, *next_native_shader, *texture_stage;
static const uint8_t *mark_vertices;

// Default render state (RenderStateManager::Reset in APK 1.1.10; same table as pause_bg.c)
static const uint32_t normal_states[38] = {
	0,0,3,2,1,0,5,6,0,4,0,5,1,0,0,0,1,0,0x3f800000,
	0,0,0,0,3,15,0,1,1,1,8,0,0xffffffff,0xffffffff,0,5,6,0,0
};

static const int *v_rim_shading, *v_slowdown, *v_light_power, *v_rimshadingFade;
static const int *v_my_shader, *v_my_shader_big;
static const int *v_close_lights, *v_close_light_array, *v_shading_type;
static const int *v_animation_index, *v_dir, *v_width, *v_height, *v_shading;
static const int *v_light_alpha, *v_light_col;
static const int *v_x, *v_y, *v_sprite_index, *v_image_angle, *v_image_blend, *v_image_alpha;
static const int *v_alpha, *v_radius, *v_darklight, *v_color;

static int installed, ab_mode, ab_off, verify;
static unsigned stat_shader, stat_empty, stat_orig;
static unsigned reason[16];
static unsigned v_calls, v_bad_calls, v_bad_px, v_max_diff[3], v_tick;
static unsigned v_true_bad_px, v_true_max[3];

// --- GL shader (single program compiled once; tight TPE quad + early discard on transparent & interior pixels) ---
static GLuint prog;
static int prog_state; // 0: not built, 1: ok, -1: failed
static GLint loc_mvp, loc_depth, loc_tex;
static GLint loc_tpe_rect, loc_tpe_uv, loc_base, loc_tint, loc_dir, loc_rim_params, loc_col, loc_misc;

static const char *vsrc =
	"attribute vec4 a_pos_pix;\n"
	"uniform mat4 u_mvp;\n"
	"uniform float u_depth;\n"
	"varying vec2 v_pix;\n"
	"void main() {\n"
	"  gl_Position = u_mvp * vec4(a_pos_pix.xy, u_depth, 1.0);\n"
	"  v_pix = a_pos_pix.zw;\n"
	"}\n";

static const char *fsrc =
	"precision highp float;\n"
	"uniform sampler2D u_tex;\n"
	"uniform vec4 u_tpe_rect;\n"   // (qx0, tpe_yoff, tpe_w, tpe_h)
	"uniform vec4 u_tpe_uv;\n"     // (tpe_src_x, tpe_src_y, inv_w, inv_h)
	"uniform vec4 u_base;\n"
	"uniform vec4 u_tint;\n"
	"uniform vec2 u_dir;\n"
	"uniform vec4 u_rim_params;\n" // (rim_width, steps, step_alpha, repeats)
	"uniform vec4 u_col;\n"        // (light_col.rgb, quantized out_alpha)
	"uniform vec4 u_misc;\n"       // (flip, off0_x, off0_y, zero_last)
	"varying vec2 v_pix;\n"
	"vec4 sample_spr(vec2 sp) {\n"
	"  float dx = sp.x - u_tpe_rect.x;\n"
	"  float dy = sp.y - u_tpe_rect.y;\n"
	"  if (dx < 0.0 || dx >= u_tpe_rect.z || dy < 0.0 || dy >= u_tpe_rect.w)\n"
	"    return vec4(0.0);\n"
	"  float tx = (u_misc.x > 0.0) ? max(dx - 0.001, 0.0) : min(u_tpe_rect.z - dx + 0.001, u_tpe_rect.z - 0.5);\n"
	"  vec2 uv = (u_tpe_uv.xy + floor(vec2(tx, dy)) + 0.5) * u_tpe_uv.zw;\n"
	"  return texture2D(u_tex, uv);\n"
	"}\n"
	"void main() {\n"
	"  vec2 p = floor(v_pix - 0.004) + 0.5;\n"
	"  vec4 t0 = sample_spr(p);\n"
	"  if (t0.a <= 0.0) discard;\n"
	"  vec4 tk0 = sample_spr(p - u_misc.yz);\n"
	"  if (tk0.a >= 1.0) discard;\n"
	"  vec4 d = vec4(0.0, 0.0, 0.0, 1.0);\n"
	"  vec4 s0 = vec4(t0.rgb * u_base.rgb, t0.a * u_base.a);\n"
	"  d = floor((s0 * s0.a + d * (1.0 - s0.a)) * 255.0 + 0.5) / 255.0;\n"
	"  if (u_tint.a > 0.0) {\n"
	"    vec4 s1 = vec4(t0.rgb * u_tint.rgb, t0.a * u_tint.a);\n"
	"    d = floor((s1 * s1.a + d * (1.0 - s1.a)) * 255.0 + 0.5) / 255.0;\n"
	"  }\n"
	"  d = floor((d * (1.0 - tk0)) * 255.0 + 0.5) / 255.0;\n"
	"  float loop_end = u_rim_params.y - u_misc.w;\n"
	"  float step_a = u_rim_params.z;\n"
	"  float a = 1.0 - step_a;\n"
	"  for (int k = 1; k < 9; k++) {\n"
	"    float fk = float(k);\n"
	"    if (fk >= loop_end) break;\n"
	"    vec2 off = floor(u_dir * (u_rim_params.x - fk) * 16.0 + 0.5) / 16.0;\n"
	"    vec4 tk = sample_spr(p - off);\n"
	"    float aq = floor(clamp(a, 0.0, 1.0) * 255.0) / 255.0;\n"
	"    vec4 sk = vec4(tk.rgb, tk.a * aq);\n"
	"    d = floor((d * (1.0 - sk)) * 255.0 + 0.5) / 255.0;\n"
	"    a -= step_a;\n"
	"  }\n"
	"  if (u_misc.w > 0.5) {\n"
	"    float aq = floor(clamp(a, 0.0, 1.0) * 255.0) / 255.0;\n"
	"    vec4 sk = vec4(t0.rgb, t0.a * aq);\n"
	"    d = floor((d * (1.0 - sk)) * 255.0 + 0.5) / 255.0;\n"
	"  }\n"
	"  vec4 src = floor(vec4(d.rgb * u_col.rgb, d.a * u_col.a) * 255.0 + 0.5) / 255.0;\n"
	"  vec4 add1 = floor((src * src.a) * 255.0 + 0.5) / 255.0;\n"
	"  gl_FragColor = min(add1 * u_rim_params.w, vec4(1.0));\n"
	"}\n";

static GLuint compile_sh(GLenum type, const char *src) {
	GLuint sh = glCreateShader(type);
	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	GLint ok = 0;
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[256] = "";
		glGetShaderInfoLog(sh, sizeof(log), NULL, log);
		debugPrintf("[RIMSHADER] shader compile failed: %s\n", log);
		return 0;
	}
	return sh;
}

static int build_program(void) {
	if (prog_state)
		return prog_state > 0;
	prog_state = -1;
	GLint old = 0;
	glGetIntegerv(GL_CURRENT_PROGRAM, &old);
	GLuint v = compile_sh(GL_VERTEX_SHADER, vsrc);
	GLuint f = compile_sh(GL_FRAGMENT_SHADER, fsrc);
	if (!v || !f)
		return 0;
	prog = glCreateProgram();
	glAttachShader(prog, v);
	glAttachShader(prog, f);
	glBindAttribLocation(prog, 0, "a_pos_pix");
	glLinkProgram(prog);
	GLint ok = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		debugPrintf("[RIMSHADER] shader link failed\n");
		return 0;
	}
	loc_mvp = glGetUniformLocation(prog, "u_mvp");
	loc_depth = glGetUniformLocation(prog, "u_depth");
	loc_tex = glGetUniformLocation(prog, "u_tex");
	loc_tpe_rect = glGetUniformLocation(prog, "u_tpe_rect");
	loc_tpe_uv = glGetUniformLocation(prog, "u_tpe_uv");
	loc_base = glGetUniformLocation(prog, "u_base");
	loc_tint = glGetUniformLocation(prog, "u_tint");
	loc_dir = glGetUniformLocation(prog, "u_dir");
	loc_rim_params = glGetUniformLocation(prog, "u_rim_params");
	loc_col = glGetUniformLocation(prog, "u_col");
	loc_misc = glGetUniformLocation(prog, "u_misc");
	glUseProgram(prog);
	glUniform1i(loc_tex, 0);
	glUseProgram(old);
	prog_state = 1;
	debugPrintf("[RIMSHADER] shader ready\n");
	return 1;
}

// --- Runner memory / RValue helpers ---
static inline uint32_t rd_u32(const void *p, unsigned off) {
	uint32_t v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}
static inline int32_t rd_i32(const void *p, unsigned off) {
	int32_t v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}
static inline uint16_t rd_u16(const void *p, unsigned off) {
	uint16_t v;
	memcpy(&v, (const uint8_t *)p + off, 2);
	return v;
}
static inline int16_t rd_i16(const void *p, unsigned off) {
	int16_t v;
	memcpy(&v, (const uint8_t *)p + off, 2);
	return v;
}
static inline float rd_f32(const void *p, unsigned off) {
	float v;
	memcpy(&v, (const uint8_t *)p + off, 4);
	return v;
}
static inline void *rd_ptr(const void *p, unsigned off) {
	void *v;
	memcpy(&v, (const uint8_t *)p + off, sizeof(v));
	return v;
}

static inline int need_free(const RV *v) {
	uint32_t k = v->kind & 31u;
	return ((0x46u >> k) & 1u) != 0;
}

static inline void rv_free(RV *v) {
	if (need_free(v))
		free_rv(v);
}

static inline RV *inst_var_ref(void *obj, const int *desc) {
	if (!obj || !desc || desc[1] < 0)
		return NULL;
	var_ref_fn fn = *(var_ref_fn *)(*(uint8_t **)obj + 8);
	return fn(obj, desc[1]);
}

static inline RV *inst_var_ref_write(void *obj, const int *desc) {
	if (!obj || !desc || desc[1] < 0)
		return NULL;
	var_ref_fn fn = *(var_ref_fn *)(*(uint8_t **)obj + 12);
	return fn(obj, desc[1]);
}

static inline void set_custom_real(void *obj, const int *desc, double val) {
	RV *r = inst_var_ref_write(obj, desc);
	if (!r)
		return;
	rv_free(r);
	r->val = val;
	r->flags = 0;
	r->kind = 0;
}

static inline int read_num(const RV *v, double *out) {
	if (!v)
		return 0;
	uint32_t k = KIND(v);
	if (k == 0 || k == 13) {
		if (!isfinite(v->val))
			return 0;
		*out = v->val;
		return 1;
	}
	if (k == 7) {
		int32_t iv;
		memcpy(&iv, &v->val, 4);
		*out = (double)iv;
		return 1;
	}
	if (k == 10) {
		int64_t iv;
		memcpy(&iv, &v->val, 8);
		*out = (double)iv;
		return 1;
	}
	return 0;
}

static inline int read_builtin_num(void *inst, const int *desc, double *out) {
	RV iv = {0, 0, 6}, rv = {0, 0, 5};
	memcpy(&iv.val, &inst, sizeof(inst));
	var_get(&iv, desc[1], (int)0x80000000, &rv, 0, 0);
	int ok = read_num(&rv, out);
	rv_free(&rv);
	return ok;
}

static inline void set_builtin_real(void *inst, const int *desc, double val) {
	RV rv = {val, 0, 0};
	var_set(inst, desc[1], (int)0x80000000, &rv);
}

static int state_ok(void) {
	if (*active_shader || *next_shader || *native_shader != -1 || *next_native_shader != -1 || *texture_stage != 0 ||
			*mark_vertices)
		return 0;
	for (int i = 0; i < 38; i++)
		if (rd_u32(render_states, 0x210 + i * 4) != normal_states[i])
			return 0;
	for (int i = 0; i < 16; i++)
		if (current_matrix[32 + i] != (i % 5 == 0 ? 1.0f : 0.0f))
			return 0;
	return 1;
}

static inline int read_asset_id(const RV *v, int *out) {
	if (!v)
		return 0;
	uint32_t k = KIND(v);
	if (k == 0) {
		if (!isfinite(v->val) || v->val < 0.0 || v->val > 1e6)
			return 0;
		*out = (int)v->val;
		return 1;
	}
	if (k == 15) {
		uint32_t w[2];
		memcpy(w, &v->val, 8);
		*out = (int)w[0];
		return *out >= 0;
	}
	if (k == 7) {
		int32_t iv;
		memcpy(&iv, &v->val, 4);
		*out = iv;
		return iv >= 0;
	}
	return 0;
}

static inline int read_builtin_asset(void *inst, const int *desc, int *out) {
	RV iv = {0, 0, 6}, rv = {0, 0, 5};
	memcpy(&iv.val, &inst, sizeof(inst));
	var_get(&iv, desc[1], (int)0x80000000, &rv, 0, 0);
	int ok = read_asset_id(&rv, out);
	rv_free(&rv);
	return ok;
}

static inline int read_global_num(const int *desc, double *out) {
	if (!g_global || !*g_global)
		return 0;
	return read_num(inst_var_ref(*g_global, desc), out);
}

static void *find_active_instance(const RV *id_rv) {
	uint32_t k = KIND(id_rv);
	int32_t id;
	if (k == 0) {
		if (!isfinite(id_rv->val) || id_rv->val < 100000.0 || id_rv->val > 2147483647.0)
			return NULL;
		id = (int32_t)id_rv->val;
	} else if (k == 15) {
		uint32_t w[2];
		memcpy(w, &id_rv->val, 8);
		if (w[1] != 0x04000001u)
			return NULL;
		id = (int32_t)w[0];
	} else if (k == 7) {
		memcpy(&id, &id_rv->val, 4);
	} else
		return NULL;
	if (id < 100000)
		return NULL;
	const uint8_t *buckets = (const uint8_t *)(uintptr_t)rd_u32(id_hash, 0);
	if (!buckets)
		return NULL;
	uint32_t mask = rd_u32(id_hash, 4);
	const uint8_t *node = (const uint8_t *)rd_ptr(buckets, (((uint32_t)id & mask) << 3));
	while (node) {
		if ((int32_t)rd_u32(node, 8) == id) {
			uint8_t *inst = (uint8_t *)rd_ptr(node, 12);
			return (inst && (rd_u32(inst, 0x7c) & 0x100003u) == 0) ? inst : NULL;
		}
		node = (const uint8_t *)rd_ptr(node, 4);
	}
	return NULL;
}

static inline float quant8(double a) {
	if (a <= 0.0)
		return 0.0f;
	if (a >= 1.0)
		return 1.0f;
	int q = (int)(a * 255.0);
	if (q < 0) q = 0;
	if (q > 255) q = 255;
	return (float)q / 255.0f;
}

typedef struct {
	float dir_x, dir_y;
	float step_alpha;
	float col_r, col_g, col_b;
	int darklight;
} RimLight;

typedef struct {
	GLuint tex_id;
	float draw_x, draw_y;
	float sw, sh, cell_w, cell_h;
	float tpe_xoff, tpe_yoff, tpe_src_x, tpe_src_y, tpe_w, tpe_h;
	float inv_w, inv_h;
	float flip;
	float base_r, base_g, base_b, base_a;
	float tint_r, tint_g, tint_b, tint_a;
	float rim_width, steps, repeats, out_alpha;
	int nlights;
	RimLight lights[4];
} RimDraw;

static void draw_rim_quads(const RimDraw *rd) {
	float qx0 = (rd->flip > 0.0f) ? rd->tpe_xoff : (rd->sw - rd->tpe_xoff - rd->tpe_w);
	float vx0 = qx0;
	float vx1 = qx0 + rd->tpe_w + 0.5f;
	float vy0 = rd->tpe_yoff;
	float vy1 = rd->tpe_yoff + rd->tpe_h + 0.5f;
	if (vx0 < 0.0f) vx0 = 0.0f;
	if (vy0 < 0.0f) vy0 = 0.0f;
	if (vx1 > rd->cell_w) vx1 = rd->cell_w;
	if (vy1 > rd->cell_h) vy1 = rd->cell_h;
	float x0 = rd->draw_x + vx0 * 2.0f, y0 = rd->draw_y + vy0 * 2.0f;
	float x1 = rd->draw_x + vx1 * 2.0f, y1 = rd->draw_y + vy1 * 2.0f;
	float verts[16] = {
		x0, y0, vx0, vy0,
		x1, y0, vx1, vy0,
		x0, y1, vx0, vy1,
		x1, y1, vx1, vy1,
	};
	float zero_last = (rd->steps >= 2.0f && fabsf(rd->rim_width - (rd->steps - 1.0f)) < 1e-4f) ? 1.0f : 0.0f;

	GLint old_prog = 0, old_active = 0, old_tex = 0, old_abuf = 0, old_en = 0;
	GLboolean blend = glIsEnabled(GL_BLEND);
	glGetIntegerv(GL_CURRENT_PROGRAM, &old_prog);
	glGetIntegerv(GL_ACTIVE_TEXTURE, &old_active);
	glActiveTexture(GL_TEXTURE0);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_tex);
	glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &old_abuf);
	glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &old_en);

	glUseProgram(prog);
	glUniformMatrix4fv(loc_mvp, 1, GL_FALSE, current_matrix + 64);
	glUniform1f(loc_depth, *gr_depth);
	glUniform4f(loc_tpe_rect, qx0, rd->tpe_yoff, rd->tpe_w, rd->tpe_h);
	glUniform4f(loc_tpe_uv, rd->tpe_src_x, rd->tpe_src_y, rd->inv_w, rd->inv_h);
	glUniform4f(loc_base, rd->base_r, rd->base_g, rd->base_b, rd->base_a);

	glBindTexture(GL_TEXTURE_2D, rd->tex_id);
	glEnable(GL_BLEND);
	glBlendEquation(GL_FUNC_ADD);
	glBlendFunc(GL_ONE, GL_ONE);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, verts);

	for (int i = 0; i < rd->nlights; i++) {
		const RimLight *l = &rd->lights[i];
		float ta = l->darklight ? 0.0f : rd->tint_a;
		float ox0 = floorf(l->dir_x * rd->rim_width * 16.0f + 0.5f) / 16.0f;
		float oy0 = floorf(l->dir_y * rd->rim_width * 16.0f + 0.5f) / 16.0f;
		glUniform4f(loc_tint, rd->tint_r, rd->tint_g, rd->tint_b, ta);
		glUniform2f(loc_dir, l->dir_x, l->dir_y);
		glUniform4f(loc_rim_params, rd->rim_width, rd->steps, l->step_alpha, rd->repeats);
		glUniform4f(loc_col, l->col_r, l->col_g, l->col_b, rd->out_alpha);
		glUniform4f(loc_misc, rd->flip, ox0, oy0, zero_last);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	}

	if (!old_en)
		glDisableVertexAttribArray(0);
	glBindBuffer(GL_ARRAY_BUFFER, old_abuf);
	glBlendEquation(GL_FUNC_ADD);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	if (!blend)
		glDisable(GL_BLEND);
	glBindTexture(GL_TEXTURE_2D, old_tex);
	glActiveTexture(old_active);
	glUseProgram(old_prog);
}

// --- Verify mode (exp_rimshaderverify): pixel-exact comparison on the sprite's screen box ---
static GLuint vfbo, vtex;
static int vtex_w, vtex_h;
static uint8_t *vbuf_before, *vbuf_after, *vbuf_delta;
static size_t vbuf_cap;

static void verify_compare(void *self, void *other, RV *result, int argc, RV **args, const RimDraw *rd) {
	int aw = (app_surface && surf_width) ? surf_width(*app_surface) : 0;
	int ah = (app_surface && surf_height) ? surf_height(*app_surface) : 0;
	if (!app_surface || !current_targets || current_targets[0] != *app_surface || aw <= 0 || ah <= 0) {
		orig_rim(self, other, result, argc, args);
		return;
	}
	// Project the 4 quad corners through MVP to find the pixel bounding box on the application surface
	const float *m = current_matrix + 64;
	float xs[2] = {rd->draw_x, rd->draw_x + rd->sw * 2.0f};
	float ys[2] = {rd->draw_y, rd->draw_y + rd->sh * 2.0f};
	float z = *gr_depth;
	float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
	for (int iy = 0; iy < 2; iy++)
		for (int ix = 0; ix < 2; ix++) {
			float cx = m[0] * xs[ix] + m[4] * ys[iy] + m[8] * z + m[12];
			float cy = m[1] * xs[ix] + m[5] * ys[iy] + m[9] * z + m[13];
			float cw = m[3] * xs[ix] + m[7] * ys[iy] + m[11] * z + m[15];
			if (fabsf(cw) < 1e-6f) {
				orig_rim(self, other, result, argc, args);
				return;
			}
			float sx = (cx / cw * 0.5f + 0.5f) * (float)aw;
			float sy = (cy / cw * 0.5f + 0.5f) * (float)ah;
			if (sx < minx) minx = sx;
			if (sx > maxx) maxx = sx;
			if (sy < miny) miny = sy;
			if (sy > maxy) maxy = sy;
		}
	int x0 = (int)floorf(minx) - 2, y0 = (int)floorf(miny) - 2;
	int x1 = (int)ceilf(maxx) + 2,  y1 = (int)ceilf(maxy) + 2;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > aw) x1 = aw;
	if (y1 > ah) y1 = ah;
	int rw = x1 - x0, rh = y1 - y0;
	if (rw <= 0 || rh <= 0) {
		orig_rim(self, other, result, argc, args);
		return;
	}
	size_t need = (size_t)rw * (size_t)rh * 4;
	if (need > vbuf_cap) {
		free(vbuf_before); free(vbuf_after); free(vbuf_delta);
		vbuf_before = (uint8_t *)malloc(need);
		vbuf_after  = (uint8_t *)malloc(need);
		vbuf_delta  = (uint8_t *)malloc(need);
		vbuf_cap = (vbuf_before && vbuf_after && vbuf_delta) ? need : 0;
	}
	if (!vbuf_cap) {
		orig_rim(self, other, result, argc, args);
		return;
	}
	if (!vfbo || vtex_w != aw || vtex_h != ah) {
		if (!vfbo) glGenFramebuffers(1, &vfbo);
		if (!vtex) glGenTextures(1, &vtex);
		GLint ot = 0, of = 0;
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &ot);
		glGetIntegerv(GL_FRAMEBUFFER_BINDING, &of);
		glBindTexture(GL_TEXTURE_2D, vtex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, aw, ah, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glBindFramebuffer(GL_FRAMEBUFFER, vfbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, vtex, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, of);
		glBindTexture(GL_TEXTURE_2D, ot);
		vtex_w = aw;
		vtex_h = ah;
	}
	graphics_flush();
	glReadPixels(x0, y0, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, vbuf_before);
	orig_rim(self, other, result, argc, args);
	graphics_flush();
	glReadPixels(x0, y0, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, vbuf_after);

	// Render shader delta onto the clear black debug FBO using the exact same viewport and MVP
	GLint old_fbo = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, vfbo);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	draw_rim_quads(rd);
	glReadPixels(x0, y0, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, vbuf_delta);
	glBindFramebuffer(GL_FRAMEBUFFER, old_fbo);

	unsigned bad = 0, bad_true = 0;
	for (int i = 0; i < rw * rh; i++) {
		int p = i * 4;
		int diff = 0;
		for (int c = 0; c < 3; c++) {
			int exp_c = (int)vbuf_before[p + c] + (int)vbuf_delta[p + c];
			if (exp_c > 255) exp_c = 255;
			int d = abs(exp_c - (int)vbuf_after[p + c]);
			if (d) {
				diff = 1;
				if ((unsigned)d > v_max_diff[c])
					v_max_diff[c] = (unsigned)d;
			}
		}
		if (diff) {
			// Check if this pixel's shader delta matches any 3x3 neighbor's orig delta (0.75x nearest tie-break)
			int ix = i % rw, iy = i / rw, nb_match = 0;
			for (int dy = -1; dy <= 1 && !nb_match; dy++)
				for (int dx = -1; dx <= 1 && !nb_match; dx++) {
					int nx = ix + dx, ny = iy + dy;
					if (nx < 0 || ny < 0 || nx >= rw || ny >= rh) continue;
					int q = (ny * rw + nx) * 4;
					int ok = 1;
					for (int c = 0; c < 3; c++) {
						int ec = (int)vbuf_before[p + c] + (int)vbuf_delta[q + c];
						if (ec > 255) ec = 255;
						if (ec != (int)vbuf_after[p + c]) ok = 0;
					}
					if (ok) nb_match = 1;
				}
			if (!nb_match) {
				bad_true++;
				for (int c = 0; c < 3; c++) {
					int ec = (int)vbuf_before[p + c] + (int)vbuf_delta[p + c];
					if (ec > 255) ec = 255;
					unsigned d = (unsigned)abs(ec - (int)vbuf_after[p + c]);
					if (d > v_true_max[c]) v_true_max[c] = d;
				}
			}
		}
		bad += (unsigned)diff;
	}
	v_true_bad_px += bad_true;
	v_calls++;
	if (bad) {
		v_bad_calls++;
		v_bad_px += bad;
	}
}

// Returns: 1 = handled (drawn or empty), 0 = fall back to orig_rim
static int try_rim_shader(void *self, void *other, RV *result, int argc, RV **args) {
	if (!self || !g_global || !*g_global) { reason[0]++; return 0; }
	// 1. global.rim_shading
	RV *r_rim = inst_var_ref(*g_global, v_rim_shading);
	if (!r_rim || !bool_rv(r_rim)) {
		stat_empty++;
		return 1;
	}
	// 2. close_lights <= 0 -> early exit
	double close_lights_d = 0.0;
	if (!read_num(inst_var_ref(self, v_close_lights), &close_lights_d)) { reason[1]++; return 0; }
	double eps = *g_epsilon;
	if (close_lights_d <= eps) {
		stat_empty++;
		return 1;
	}
	int n_close = (int)close_lights_d;
	if (n_close <= 0 || n_close > 256) { reason[1]++; return 0; }

	// 3. shading_type == 1
	double shading_type = 0.0;
	if (!read_num(inst_var_ref(self, v_shading_type), &shading_type) || fabs(shading_type - 1.0) > eps) {
		reason[2]++;
		return 0;
	}

	// 4. Arguments: rim_width (arg0), passes_mult (arg1)
	if (argc < 2 || !args || !args[0] || !args[1]) { reason[3]++; return 0; }
	double rim_width = 0.0, passes_mult = 0.0;
	if (!read_num(args[0], &rim_width) || !read_num(args[1], &passes_mult)) { reason[3]++; return 0; }
	if (rim_width <= eps || rim_width > 8.0 + eps) { reason[3]++; return 0; }
	int steps = 0;
	for (double d = rim_width; d >= -eps; d -= 1.0) {
		steps++;
		if (steps > 9) { reason[3]++; return 0; }
	}
	int repeats = (int)(5.0 * passes_mult);
	if (repeats < 0 || repeats > 32) { reason[3]++; return 0; }

	// 5. Render state must be default (bm_normal, no user shader, no fog/alpha test, identity world matrix)
	if (!state_ok()) { reason[4]++; return 0; }

	// 6. Read self transform & appearance
	double orig_x, orig_y, anim_d, dir_d, angle_d, blend_d, alpha_d;
	double lalpha_d = 0.0, lcol_d = 16777215.0;
	int spr_idx = -1;
	if (!read_builtin_num(self, v_x, &orig_x) || !read_builtin_num(self, v_y, &orig_y) ||
			!read_builtin_asset(self, v_sprite_index, &spr_idx) ||
			!read_num(inst_var_ref(self, v_animation_index), &anim_d) ||
			!read_num(inst_var_ref(self, v_dir), &dir_d) ||
			!read_builtin_num(self, v_image_angle, &angle_d) ||
			!read_builtin_num(self, v_image_blend, &blend_d) ||
			!read_builtin_num(self, v_image_alpha, &alpha_d) ||
			!read_num(inst_var_ref(self, v_light_alpha), &lalpha_d) ||
			!read_num(inst_var_ref(self, v_light_col), &lcol_d)) {
		reason[5]++;
		return 0;
	}
	if (fabs(angle_d) > 1e-4) { reason[6]++; return 0; }
	if (fabs(dir_d - 1.0) > eps && fabs(dir_d + 1.0) > eps) { reason[7]++; return 0; }

	// 7. Build light batch (matching L20..L36)
	RV *cla = inst_var_ref(self, v_close_light_array);
	if (!cla || KIND(cla) != 2) { reason[8]++; return 0; }
	const uint8_t *arr = (const uint8_t *)rd_ptr(cla, 0);
	if (!arr) { reason[8]++; return 0; }
	int arr_len = rd_i32(arr, 28);
	const RV *elems = (const RV *)rd_ptr(arr, 4);
	if (!elems || n_close > arr_len) { reason[8]++; return 0; }

	double slowdown = 1.0, light_power = 1.0, rim_fade = 1.0;
	if (!read_global_num(v_slowdown, &slowdown) || !read_global_num(v_light_power, &light_power) ||
			!read_global_num(v_rimshadingFade, &rim_fade)) {
		reason[8]++;
		return 0;
	}

	RimDraw rd;
	memset(&rd, 0, sizeof(rd));
	int batch_count = 0;
	for (int i = 0; i < n_close; i++) {
		void *linst = find_active_instance(&elems[i]);
		if (!linst)
			continue;
		double la = 0.0;
		if (!read_num(inst_var_ref(linst, v_alpha), &la) || la <= eps)
			continue;
		double lx = 0.0, ly = 0.0, lrad = 0.0, lcol = 16777215.0;
		if (!read_builtin_num(linst, v_x, &lx) || !read_builtin_num(linst, v_y, &ly) ||
				!read_num(inst_var_ref(linst, v_radius), &lrad) ||
				!read_num(inst_var_ref(linst, v_color), &lcol)) {
			reason[8]++;
			return 0;
		}
		if (fabs(lrad) < 1e-12) { reason[8]++; return 0; }
		double dx = lx - orig_x;
		double dy = ly - (orig_y - 32.0);
		double dist = sqrt(dx * dx + dy * dy);
		double r = (1.0 - dist / lrad) * la * 4.0;
		if (slowdown < 1.0 - eps)
			r *= (1.0 - slowdown) / 0.9 + 1.0;
		if (r > eps) {
			if (batch_count >= 4) {
				// 5th light exceeds the cell_w * 4 clear rect in the original: fall back
				reason[9]++;
				return 0;
			}
			RV *dl_rv = inst_var_ref(linst, v_darklight);
			int dl = dl_rv ? bool_rv(dl_rv) : 0;
			float ang = yygml_point_dir((float)lx, (float)ly, (float)orig_x, (float)(orig_y - 32.0));
			RimLight *rl = &rd.lights[batch_count++];
			rl->dir_x = yygml_ldir_x(1.0f, ang);
			rl->dir_y = yygml_ldir_y(1.0f, ang);
			rl->step_alpha = (float)(r / rim_width);
			uint32_t c = (uint32_t)(int64_t)lcol;
			rl->col_r = (float)(c & 0xffu) / 255.0f;
			rl->col_g = (float)((c >> 8) & 0xffu) / 255.0f;
			rl->col_b = (float)((c >> 16) & 0xffu) / 255.0f;
			rl->darklight = dl;
		}
	}
	if (batch_count == 0) {
		stat_empty++;
		return 1;
	}

	// 8. Sprite & TPE lookup
	if (spr_idx < 0 || spr_idx >= *num_sprites) { reason[10]++; return 0; }
	const uint8_t *spr = (const uint8_t *)sprite_items->items[spr_idx];
	if (!spr) { reason[10]++; return 0; }
	if (rd_i32(spr, 0x84) != 0) { reason[10]++; return 0; } // not plain bitmap
	const uint8_t *ns = (const uint8_t *)rd_ptr(spr, 0x38);
	if (ns && ns[0x6c]) { reason[10]++; return 0; }
	int sub_count = rd_i32(spr, 0x58);
	if (sub_count < 1) { reason[10]++; return 0; }
	int sw = rd_i32(spr, 0x5c), sh = rd_i32(spr, 0x60);
	int xoff = rd_i32(spr, 0x64), yoff = rd_i32(spr, 0x68);
	if (sw <= 0 || sh <= 0) { reason[10]++; return 0; }

	// Match original surface_exists check & cell bounds (70x70 small, 143x84 big)
	int big = (sw > 70 || sh > 70);
	int cell_w = big ? 143 : 70, cell_h = big ? 84 : 70;
	if (sw > cell_w || sh > cell_h) { reason[11]++; return 0; }
	int surf_id = -1;
	RV *surf_rv = inst_var_ref(*g_global, big ? v_my_shader_big : v_my_shader);
	if (!read_asset_id(surf_rv, &surf_id) || !gr_surface_get(surf_id)) {
		stat_empty++;
		return 1;
	}

	if (anim_d < 0.0 || anim_d >= 16777216.0) { reason[10]++; return 0; }
	int sub = (sub_count == 1) ? 0 : ((int)anim_d % sub_count);
	const uint8_t *const *tpe_arr = (const uint8_t *const *)rd_ptr(spr, 0x1c);
	if (!tpe_arr || !tpe_arr[sub]) { reason[10]++; return 0; }
	const uint8_t *tpe = tpe_arr[sub];
	int16_t src_x = rd_i16(tpe, 0x00), src_y = rd_i16(tpe, 0x02);
	int16_t src_w = rd_i16(tpe, 0x04), src_h = rd_i16(tpe, 0x06);
	int16_t txoff = rd_i16(tpe, 0x08), tyoff = rd_i16(tpe, 0x0a);
	uint16_t crop_w = rd_u16(tpe, 0x0c), crop_h = rd_u16(tpe, 0x0e);
	if (src_w <= 0 || src_h <= 0 || crop_w != (uint16_t)src_w || crop_h != (uint16_t)src_h) {
		reason[12]++;
		return 0;
	}

	// Resolve texture page
	int16_t tp = rd_i16(tpe, 0x14);
	const uint8_t *tex_entry = NULL;
	if (tp >= 0 && tp < *tex_numb) {
		const uint8_t *te = (const uint8_t *)tex_textures->items[tp];
		if (te && te[0x28] && rd_ptr(te, 0) && !te[0x29]) {
			int loaded_ok = !te[0x2a] && (!*tex_load_man || !(*tex_load_man)[0x30]);
			if (!loaded_ok) {
				int32_t grp = rd_i32(te, 0x20);
				const uint8_t *groups = *tex_groups;
				if (grp < 0 || grp >= *num_tex_groups || !groups)
					loaded_ok = 1;
				else {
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
		tex_entry = (const uint8_t *)gr_texture_get(tp, 0, 0, 0, 1);
		if (!tex_entry) { reason[13]++; return 0; }
	}
	const uint8_t *gl_tex = (const uint8_t *)rd_ptr(tex_entry, 0);
	if (!gl_tex) { reason[13]++; return 0; }
	uint32_t gl_id = rd_u32(gl_tex, 0x1c);
	if (gl_id == 0xffffffffu) { reason[13]++; return 0; }

	if (!build_program()) { reason[14]++; return 0; }

	// 9. Fill draw parameters
	rd.tex_id = (GLuint)gl_id;
	double draw_x_d = (dir_d > 0.0)
		? nearbyint(orig_x - (double)xoff * 2.0)
		: nearbyint(orig_x - (double)xoff * 2.0 * dir_d - (double)sw * 2.0);
	double draw_y_d = nearbyint(orig_y - (double)yoff * 2.0);
	rd.draw_x = (float)draw_x_d;
	rd.draw_y = (float)draw_y_d;
	rd.sw = (float)sw;
	rd.sh = (float)sh;
	rd.cell_w = (float)cell_w;
	rd.cell_h = (float)cell_h;
	rd.tpe_xoff = (float)txoff;
	rd.tpe_yoff = (float)tyoff;
	rd.tpe_src_x = (float)src_x;
	rd.tpe_src_y = (float)src_y;
	rd.tpe_w = (float)src_w;
	rd.tpe_h = (float)src_h;
	rd.inv_w = rd_f32(tex_entry, 8);
	rd.inv_h = rd_f32(tex_entry, 12);
	rd.flip = (dir_d > 0.0) ? 1.0f : -1.0f;

	uint32_t bc = (uint32_t)(int64_t)blend_d;
	rd.base_r = (float)(bc & 0xffu) / 255.0f;
	rd.base_g = (float)((bc >> 8) & 0xffu) / 255.0f;
	rd.base_b = (float)((bc >> 16) & 0xffu) / 255.0f;
	rd.base_a = quant8(alpha_d);

	uint32_t tc = (uint32_t)(int64_t)lcol_d;
	rd.tint_r = (float)(tc & 0xffu) / 255.0f;
	rd.tint_g = (float)((tc >> 8) & 0xffu) / 255.0f;
	rd.tint_b = (float)((tc >> 16) & 0xffu) / 255.0f;
	rd.tint_a = (lalpha_d > eps) ? quant8(lalpha_d) : 0.0f;

	rd.rim_width = (float)rim_width;
	rd.steps = (float)steps;
	rd.repeats = (float)repeats;
	rd.out_alpha = quant8(light_power * rim_fade * 1.35);
	rd.nlights = batch_count;

	if (verify && (v_tick++ % 60 == 30)) {
		verify_compare(self, other, result, argc, args, &rd);
		stat_shader++;
		return 1;
	}

	// Execute shader draw (if repeats > 0 && out_alpha > 0)
	if (repeats > 0 && rd.out_alpha > 0.0f) {
		graphics_flush();
		draw_rim_quads(&rd);
	}

	// Exact scalar put-backs matching draw_rim_shading_surface L172..L182
	set_custom_real(self, v_width, 2.0);
	set_custom_real(self, v_height, 2.0);
	set_custom_real(self, v_shading, 0.0);
	set_builtin_real(self, v_image_alpha, 1.0);
	set_builtin_real(self, v_image_blend, 16777215.0);

	stat_shader++;
	return 1;
}

static RV *ABI hook_rim(void *self, void *other, RV *result, int argc, RV **args) {
	if (installed && !(ab_mode && ab_off)) {
		if (try_rim_shader(self, other, result, argc, args)) {
			if (result) {
				result->val = 0.0;
				result->flags = 0;
				result->kind = 5; // VALUE_UNDEFINED
			}
			return result;
		}
	}
	stat_orig++;
	return orig_rim(self, other, result, argc, args);
}

void rim_shader_report(int frames) {
	if (!installed || frames <= 0)
		return;
	if (stat_shader || stat_empty || stat_orig)
		debugPrintf("[RIMSHADER] shader %.2f empty %.2f orig %.2f /f%s | reasons %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u\n",
			(float)stat_shader / frames, (float)stat_empty / frames, (float)stat_orig / frames,
			ab_mode && ab_off ? " (A/B: original)" : "",
			reason[0], reason[1], reason[2], reason[3], reason[4], reason[5], reason[6], reason[7],
			reason[8], reason[9], reason[10], reason[11], reason[12], reason[13], reason[14]);
	if (verify && v_calls)
		debugPrintf("[RIMSHADER] verify: %u calls, %u bad, %u bad px (max %u,%u,%u) | non-edge %u px (max %u,%u,%u)\n",
			v_calls, v_bad_calls, v_bad_px, v_max_diff[0], v_max_diff[1], v_max_diff[2],
			v_true_bad_px, v_true_max[0], v_true_max[1], v_true_max[2]);
	stat_shader = stat_empty = stat_orig = 0;
	if (ab_mode)
		ab_off = !ab_off;
}

void rim_shader_late_install(void) {
	if (exp_flag("rimshader0")) {
		debugPrintf("rim shading shader: off (exp_rimshader0)\n");
		return;
	}
	if (exp_flag("particlelightsverify")) {
		debugPrintf("rim shading shader: off (exp_particlelightsverify hooks the same script)\n");
		return;
	}
	uintptr_t target = SYM("_Z35gml_Script_draw_rim_shading_surfaceP9CInstanceS0_R8YYRValueiPPS1_");
	var_get = (var_get_fn)SYM("_Z23YYGML_Variable_GetValueRK8YYRValueiiP6RValuebb");
	var_set = (var_set_fn)SYM("_Z24Variable_SetValue_DirectP12YYObjectBaseiiP6RValue");
	free_rv = (free_rv_fn)SYM("_Z16FREE_RValue__PreP6RValue");
	bool_rv = (bool_rv_fn)SYM("_Z11BOOL_RValuePK6RValue");
	real_rv = (real_rv_fn)SYM("_Z14REAL_RValue_ExPK6RValue");
	yygml_point_dir = (pdir_fn)SYM("_Z21YYGML_point_directionffff");
	yygml_ldir_x = (ldir_fn)SYM("_Z17YYGML_lengthdir_xff");
	yygml_ldir_y = (ldir_fn)SYM("_Z17YYGML_lengthdir_yff");
	gr_texture_get = (tex_get_fn)SYM("_Z14GR_Texture_Getibbbb");
	gr_surface_get = (surf_get_fn)SYM("_Z14GR_Surface_Geti");
	surf_width = (surf_int_fn)SYM("_Z20GR_Surface_Get_Widthi");
	surf_height = (surf_int_fn)SYM("_Z21GR_Surface_Get_Heighti");
	graphics_flush = (void_fn)SYM("_ZN8Graphics5FlushEv");

	g_global = (void **)SYM("g_pGlobal");
	g_epsilon = (const double *)SYM("g_GMLMathEpsilon");
	id_hash = (const uint32_t *)SYM("_ZN9CInstance14ms_ID2InstanceE");
	num_sprites = (const int *)SYM("g_NumberOfSprites");
	sprite_items = (const PtrArray *)SYM("g_SpriteItems");
	tex_numb = (const int *)SYM("tex_numb");
	tex_textures = (const PtrArray *)SYM("tex_textures");
	tex_load_man = (const uint8_t *const *)SYM("g_pTexLoadMan");
	num_tex_groups = (const int *)SYM("g_NumTextureGroupInfo");
	tex_groups = (const uint8_t *const *)SYM("g_TextureGroupInfo");
	current_matrix = (const float *)SYM("m_CurrentMatrix");
	gr_depth = (const float *)SYM("GR_Depth");
	app_surface = (const int *)SYM("g_ApplicationSurface");
	current_targets = (const int *)SYM("currenttargets");
	render_states = (const uint8_t *)SYM("g_States");
	active_shader = (void **)SYM("g_ActiveUserShader");
	next_shader = (void **)SYM("g_NextActiveUserShader");
	native_shader = (const int *)SYM("g_ActiveUserShaderM");
	next_native_shader = (const int *)SYM("g_NextActiveUserShaderM");
	texture_stage = (const int *)SYM("g_DefaultTextureStage");
	mark_vertices = (const uint8_t *)SYM("g_MarkVerts");

	v_rim_shading = (const int *)SYM("g_VAR_rim_shading");
	v_slowdown = (const int *)SYM("g_VAR_slowdown");
	v_light_power = (const int *)SYM("g_VAR_light_power");
	v_rimshadingFade = (const int *)SYM("g_VAR_rimshadingFade");
	v_my_shader = (const int *)SYM("g_VAR_my_shader");
	v_my_shader_big = (const int *)SYM("g_VAR_my_shader_big");
	v_close_lights = (const int *)SYM("g_VAR_close_lights");
	v_close_light_array = (const int *)SYM("g_VAR_close_light_array");
	v_shading_type = (const int *)SYM("g_VAR_shading_type");
	v_animation_index = (const int *)SYM("g_VAR_animation_index");
	v_dir = (const int *)SYM("g_VAR_dir");
	v_width = (const int *)SYM("g_VAR_width");
	v_height = (const int *)SYM("g_VAR_height");
	v_shading = (const int *)SYM("g_VAR_shading");
	v_light_alpha = (const int *)SYM("g_VAR_light_alpha");
	v_light_col = (const int *)SYM("g_VAR_light_col");
	v_x = (const int *)SYM("g_VAR_x");
	v_y = (const int *)SYM("g_VAR_y");
	v_sprite_index = (const int *)SYM("g_VAR_sprite_index");
	v_image_angle = (const int *)SYM("g_VAR_image_angle");
	v_image_blend = (const int *)SYM("g_VAR_image_blend");
	v_image_alpha = (const int *)SYM("g_VAR_image_alpha");
	v_alpha = (const int *)SYM("g_VAR_alpha");
	v_radius = (const int *)SYM("g_VAR_radius");
	v_darklight = (const int *)SYM("g_VAR_darklight");
	v_color = (const int *)SYM("g_VAR_color");

	if (!target || !var_get || !var_set || !free_rv || !bool_rv || !real_rv ||
			!yygml_point_dir || !yygml_ldir_x || !yygml_ldir_y || !gr_texture_get ||
			!gr_surface_get || !graphics_flush || !g_global || !g_epsilon || !id_hash ||
			!num_sprites || !sprite_items || !tex_numb || !tex_textures || !tex_load_man ||
			!num_tex_groups || !tex_groups || !current_matrix || !gr_depth ||
			!render_states || !active_shader || !next_shader || !native_shader ||
			!next_native_shader || !texture_stage || !mark_vertices ||
			!v_rim_shading || !v_slowdown || !v_light_power || !v_rimshadingFade ||
			!v_my_shader || !v_my_shader_big || !v_close_lights || !v_close_light_array ||
			!v_shading_type || !v_animation_index || !v_dir || !v_width || !v_height ||
			!v_shading || !v_light_alpha || !v_light_col || !v_x || !v_y || !v_sprite_index ||
			!v_image_angle || !v_image_blend || !v_image_alpha || !v_alpha || !v_radius ||
			!v_darklight || !v_color) {
		debugPrintf("rim shading shader: NOT installed (missing symbols)\n");
		return;
	}
	extern void *virtual_capture_chain_rim(void *replacement);
	orig_rim = (script_fn)virtual_capture_chain_rim((void *)hook_rim);
	if (!orig_rim)
		orig_rim = (script_fn)entry_hook(target, (void *)hook_rim);
	if (!orig_rim) {
		debugPrintf("rim shading shader: NOT installed (hook failed)\n");
		return;
	}
	ab_mode = debugMode && exp_flag("rimshaderab");
	verify = debugMode && exp_flag("rimshaderverify");
	installed = 1;
	debugPrintf("rim shading shader: on%s%s\n", ab_mode ? " (A/B)" : "", verify ? " (verify)" : "");
}
